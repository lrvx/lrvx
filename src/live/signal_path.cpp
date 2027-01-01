/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/live/signal_path.h"

#include "lrvx/backtest/modified_order.h"
#include "lrvx/log/log.h"
#include "lrvx/strategy/signal_order.h"

#include <utility>

namespace lrvx
{

namespace
{

constexpr std::string_view kUnknownOrder = "unknown_order";

// A strategy's own way into the path: the path is shared, on_signal is not.
class PathHandler : public ISignalHandler
{
 public:
  PathHandler(SignalPath& path, SignalPath::Observer onSignal)
      : _path(path), _onSignal(std::move(onSignal))
  {
  }

  void onSignal(const Signal& signal) override { _path.send(signal, _onSignal); }

 private:
  SignalPath& _path;
  SignalPath::Observer _onSignal;
};

// Market orders and IOC / FOK orders are answered at once and never rest:
// nothing is left of them to modify or cancel, and nothing would ever take
// them off the record.
bool restsOnTheVenue(const Signal& signal) noexcept
{
  return signal.type != SignalType::Market && signal.timeInForce != TimeInForce::IOC &&
         signal.timeInForce != TimeInForce::FOK;
}

template <typename Function>
std::shared_ptr<Function> slotValue(Function function)
{
  return function ? std::make_shared<Function>(std::move(function)) : nullptr;
}

void notify(const Attached<SignalPath::Observer>& slot, const Signal& signal)
{
  if (const auto observer = slot.get())
  {
    (*observer)(signal);
  }
}

}  // namespace

void SignalPath::setGate(ForwardedOrders::Hook hook, Attached<Gate>& slot, Gate gate)
{
  const auto next = slotValue(std::move(gate));
  // Outlives the lock: letting go of a gate may run code that is not ours.
  std::shared_ptr<Gate> previous;
  _orders.changeGate(hook, next != nullptr,
                     [&]
                     { previous = slot.exchange(next); });
}

void SignalPath::setKillSwitch(Gate gate)
{
  setGate(ForwardedOrders::kKillSwitch, _killSwitch, std::move(gate));
}

void SignalPath::setOrderValidator(Gate gate)
{
  setGate(ForwardedOrders::kOrderValidator, _orderValidator, std::move(gate));
}

void SignalPath::setRiskManager(Gate gate)
{
  setGate(ForwardedOrders::kRiskManager, _riskManager, std::move(gate));
}

void SignalPath::setPnLTracker(Observer observer)
{
  _pnlTracker.exchange(slotValue(std::move(observer)));
}

void SignalPath::setStorageSink(Observer observer)
{
  _storageSink.exchange(slotValue(std::move(observer)));
}

void SignalPath::setExecutor(const std::shared_ptr<IOrderExecutor>& executor)
{
  std::shared_ptr<IOrderExecutor> previous = _executor.get();
  // Attached once more, an executor still knows the orders on record.
  if (previous != executor)
  {
    _orders.changeExecutor(executor != nullptr,
                           [&]
                           { previous = _executor.exchange(executor); });
  }
  _executor.settle();
}

void SignalPath::setTraceRecorder(std::shared_ptr<run::TraceRecorder> recorder)
{
  _trace.exchange(std::move(recorder));
  _traceWrites.attached();
}

std::unique_ptr<ISignalHandler> SignalPath::handler(Observer onSignal)
{
  return std::make_unique<PathHandler>(*this, std::move(onSignal));
}

void SignalPath::send(const Signal& signal, const Observer& onSignal)
{
  // Captured first, so the record is there even if a later step does not
  // return. A recorder that cannot write costs the record and not the order.
  if (const auto recorder = _trace.get())
  {
    _traceWrites(*recorder, [&]
                 { run::writeSignal(*recorder, signal, traceFeedTsNs()); });
  }

  // What a Modify makes of the order it names, judged once against the record
  // as it is now. Empty for an id that is not on record: whatever comes under
  // that id later has not been judged.
  std::optional<Order> modified;
  if (signal.type == SignalType::Modify)
  {
    if (!_orders.keepsNothing())
    {
      modified = _orders.find(signal.orderId);
    }
    if (modified && !modify(signal, *modified))
    {
      return;
    }
  }
  else if (!passesPreTradeGatesUnasked(signal))
  {
    if (const std::string_view gate = refusedBy(signal, signal); !gate.empty())
    {
      answerPlacement(signal, gate);
      return;
    }
  }

  // Without an executor orders are worked from on_signal, which may answer
  // from inside the call, so the record is written first.
  if (_orders.servesGatesAlone() && !recordForOnSignal(signal, modified))
  {
    refuse(signal, kUnknownOrder,
           "modify: order " + std::to_string(signal.orderId) +
               " is not on record with this runner (not seen while a gate was attached, not an "
               "order that rests, cancelled, or reported closed); on_signal did not see the "
               "request [unknown_order]");
    return;
  }

  if (onSignal)
  {
    onSignal(signal);
  }

  // After on_signal, which sees the signal whether or not there is an
  // executor. An on_signal that submits orders itself sends them twice if an
  // executor is attached as well.
  if (const auto executor = _executor.get())
  {
    sendToExecutor(signal, modified, *executor);
  }

  notify(_pnlTracker, signal);
  notify(_storageSink, signal);
}

// Turns `order` into what the Modify makes of it and puts that to the gates.
// False when one of them says no.
bool SignalPath::modify(const Signal& signal, Order& order)
{
  const bool unasked = modifyPassesPreTradeGatesUnasked(
      signal, {.price = workingPrice(order),
               .quantity = order.quantity,
               .filled = order.filledQuantity,
               .reduceOnly = order.flags.reduceOnly != 0});
  applyModify(order, signal.newPrice, signal.newQuantity);
  if (unasked)
  {
    return true;
  }
  Signal named = signal;
  named.symbol = order.symbol;
  named.side = order.side;
  const std::string_view gate = refusedBy(named, signalFromOrder(order));
  if (!gate.empty())
  {
    answerChange(order, gate);
  }
  return gate.empty();
}

// Asks the gates in order; the first that says no drops `signal`, and its token
// is returned. `shown` is what they see of the signal.
std::string_view SignalPath::refusedBy(const Signal& signal, const Signal& shown)
{
  const struct
  {
    const Attached<Gate>& slot;
    std::string_view name;
    std::string_view token;
  } gates[] = {{_killSwitch, "kill switch", "kill_switch"},
               {_orderValidator, "order validator", "order_validator"},
               {_riskManager, "risk manager", "risk_manager"}};
  for (const auto& [slot, name, token] : gates)
  {
    if (!passesGate(slot, signal, shown, name, token))
    {
      return token;
    }
  }
  return {};
}

bool SignalPath::passesGate(const Attached<Gate>& slot, const Signal& signal, const Signal& shown,
                            std::string_view gate, std::string_view token)
{
  const auto allows = slot.get();
  if (!allows || (*allows)(shown))
  {
    return true;
  }
  refuse(signal, token,
         droppedSignalReason(signal, gate, token, {},
                             "it reached neither on_signal nor the executor"));
  return false;
}

// Puts what on_signal is about to be shown on the record the gates judge a
// Modify by. False for a Modify of an order that is not there, or left while
// the gates ran: they had nothing to judge, and on_signal must not see it.
bool SignalPath::recordForOnSignal(const Signal& signal, const std::optional<Order>& modified)
{
  constexpr auto kRoute = ForwardedOrders::Route::OnSignal;
  switch (signal.type)
  {
    case SignalType::Market:
    case SignalType::Limit:
    case SignalType::StopMarket:
    case SignalType::StopLimit:
    case SignalType::TakeProfitMarket:
    case SignalType::TakeProfitLimit:
    case SignalType::TrailingStop:
      if (restsOnTheVenue(signal))
      {
        _orders.put(kRoute, orderFromSignal(signal));
      }
      return true;
    case SignalType::OCO:
      // The second leg is placed under an id of the user's own, which no
      // strategy is told: only the first can be named by a Modify.
      if (restsOnTheVenue(signal))
      {
        _orders.put(kRoute, firstOcoLeg(signal));
      }
      return true;
    case SignalType::Cancel:
      _orders.erase(signal.orderId);
      return true;
    case SignalType::CancelAll:
      _orders.eraseSymbol(signal.symbol);
      return true;
    case SignalType::Modify:
      return modified && _orders.replace(*modified);
    case SignalType::ProvideLiquidity:
    case SignalType::WithdrawLiquidity:
      return true;
  }
  return true;
}

void SignalPath::sendToExecutor(const Signal& signal, const std::optional<Order>& modified,
                                IOrderExecutor& executor)
{
  switch (signal.type)
  {
    case SignalType::Market:
    case SignalType::Limit:
    case SignalType::StopMarket:
    case SignalType::StopLimit:
    case SignalType::TakeProfitMarket:
    case SignalType::TakeProfitLimit:
    case SignalType::TrailingStop:
    {
      const Order order = orderFromSignal(signal);
      if (restsOnTheVenue(signal))
      {
        _orders.put(ForwardedOrders::Route::Executor, order);
      }
      executor.submitOrder(order);
      break;
    }
    case SignalType::Cancel:
      if (!canTake(executor, ExecutorCall::Cancel, signal))
      {
        break;
      }
      _orders.erase(signal.orderId);
      executor.cancelOrder(signal.orderId);
      break;
    case SignalType::CancelAll:
      if (executor.implements(ExecutorCall::CancelAll))
      {
        _orders.eraseSymbol(signal.symbol);
        executor.cancelAllOrders(signal.symbol);
      }
      else if (canTake(executor, ExecutorCall::Cancel, signal))
      {
        for (const OrderId id : _orders.idsOf(signal.symbol))
        {
          _orders.erase(id);
          executor.cancelOrder(id);
        }
      }
      break;
    case SignalType::Modify:
      if (!canTake(executor, ExecutorCall::Replace, signal))
      {
        if (modified)
        {
          answerChange(*modified, kUnsupportedByExecutor);
        }
        break;
      }
      // Without the order on record there is no symbol, side or type to send:
      // the request is refused here, not forwarded as a guess.
      if (!modified || !_orders.replace(*modified))
      {
        refuse(signal, kUnknownOrder,
               "modify: order " + std::to_string(signal.orderId) +
                   " is not on record with this executor (never sent to it, not an order that "
                   "rests, cancelled, or reported closed); nothing was sent [unknown_order]");
        break;
      }
      executor.replaceOrder(signal.orderId, *modified);
      break;
    case SignalType::OCO:
    {
      if (!canTake(executor, ExecutorCall::SubmitOco, signal))
      {
        answerPlacement(signal, kUnsupportedByExecutor);
        break;
      }
      // Two limit orders, as in the backtest runner: the first keeps the
      // signal's id and price, the second takes an id from the runner's own
      // block and the signal's second price.
      OCOParams oco{.order1 = firstOcoLeg(signal), .order2 = firstOcoLeg(signal)};
      oco.order2.id = _orders.nextLegId(signal.orderId);
      oco.order2.price = signal.triggerPrice;
      if (restsOnTheVenue(signal))
      {
        _orders.putOco(oco.order1, oco.order2);
      }
      executor.submitOCO(oco);
      break;
    }
    case SignalType::ProvideLiquidity:
    case SignalType::WithdrawLiquidity:
      // Handled by the on-chain connector, not by an order executor.
      break;
  }
}

// Refuses the signal when the executor leaves out the call it needs, before the
// record says the order was changed or taken off.
bool SignalPath::canTake(const IOrderExecutor& executor, ExecutorCall call, const Signal& signal)
{
  if (executor.implements(call))
  {
    return true;
  }
  refuse(signal, kUnsupportedByExecutor,
         droppedSignalReason(signal, "executor", kUnsupportedByExecutor, missingCallDetail(call),
                             "nothing was sent to the venue"));
  return false;
}

void SignalPath::refuse(const Signal& signal, std::string_view token, const std::string& reason)
{
  if (_onRefusal)
  {
    _onRefusal({.signal = signal, .token = token, .reason = reason});
    return;
  }
  LRVX_LOG_WARN(reason);
}

void SignalPath::answerPlacement(const Signal& signal, std::string_view token)
{
  if (!_onAnswer || signal.type == SignalType::ProvideLiquidity ||
      signal.type == SignalType::WithdrawLiquidity)
  {
    return;
  }
  const Order order =
      signal.type == SignalType::OCO ? firstOcoLeg(signal) : orderFromSignal(signal);
  _onAnswer(refusedPlacement(order, refusalReason(token)));
}

// `newOrder` is what the refused Modify would have made of the order on record.
void SignalPath::answerChange(const Order& newOrder, std::string_view token)
{
  if (_onAnswer)
  {
    _onAnswer(refusedChange(_orders.find(newOrder.id).value_or(newOrder), newOrder,
                            refusalReason(token)));
  }
}

}  // namespace lrvx
