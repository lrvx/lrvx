/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/backtest/modified_order.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/abstract_subsystem.h"
#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/abstract_strategy.h"
#include "lrvx/strategy/signal.h"
#include "lrvx/strategy/strategy.h"

#include <cassert>
#include <concepts>
#include <cstdint>
#include <functional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace lrvx
{

// PROTOTYPE. One strategy, one thread, no EventBus between the market data and
// the strategy: the thread that reads the socket calls onTrade() and the order
// has been handed to the executor by the time the call returns. Engine and the
// buses stay the way to host several strategies.

// The pre-trade gate. IRiskManager satisfies it.
template <typename R>
concept InlineRisk = requires(R& risk, const Order& order) {
  { risk.allow(order) } -> std::convertible_to<bool>;
};

// Where orders go. IOrderExecutor satisfies it.
template <typename E>
concept InlineExecutor =
    requires(E& exec, const Order& order, OrderId id, SymbolId symbol) {
      exec.submitOrder(order);
      exec.cancelOrder(id);
      exec.cancelAllOrders(symbol);
      exec.replaceOrder(id, order);
    };

// Turns a strategy's signals into orders, puts them to the gate and hands them
// to the executor. Which signals skip the gate is the rule every runner shares
// (passesPreTradeGatesUnasked, modifyPassesPreTradeGatesUnasked).
//
// Not synchronized: every call comes from one thread.
template <InlineExecutor Executor, InlineRisk Risk>
class InlineSignalGateway final : public ISignalHandler
{
 public:
  // `reason` is "risk" for an order the gate refused and "unsupported" for a
  // signal this prototype does not carry: OCO and the liquidity signals.
  using DropHandler = std::function<void(const Signal&, std::string_view reason)>;

  InlineSignalGateway(Executor& executor, Risk& risk) : _executor(&executor), _risk(&risk) {}

  void setDropHandler(DropHandler handler) { _onDrop = std::move(handler); }
  uint64_t dropped() const noexcept { return _dropped; }
  size_t ordersAtWork() const noexcept { return _working.size(); }

  void onSignal(const Signal& signal) override
  {
    switch (signal.type)
    {
      case SignalType::Market:
        submit(signal, OrderType::MARKET);
        break;
      case SignalType::Limit:
        submit(signal, OrderType::LIMIT);
        break;
      case SignalType::StopMarket:
        submit(signal, OrderType::STOP_MARKET);
        break;
      case SignalType::StopLimit:
        submit(signal, OrderType::STOP_LIMIT);
        break;
      case SignalType::TakeProfitMarket:
        submit(signal, OrderType::TAKE_PROFIT_MARKET);
        break;
      case SignalType::TakeProfitLimit:
        submit(signal, OrderType::TAKE_PROFIT_LIMIT);
        break;
      case SignalType::TrailingStop:
        submit(signal, OrderType::TRAILING_STOP);
        break;
      case SignalType::Cancel:
        // Stays on record until the venue reports it closed: a cancel can lose
        // to a fill, and a Modify in between must still find the order.
        _executor->cancelOrder(signal.orderId);
        break;
      case SignalType::CancelAll:
        _executor->cancelAllOrders(signal.symbol);
        break;
      case SignalType::Modify:
        modify(signal);
        break;
      case SignalType::OCO:
      case SignalType::ProvideLiquidity:
      case SignalType::WithdrawLiquidity:
        drop(signal, "unsupported");
        break;
    }
  }

  // Before the strategy hears of the event, so that a Modify it emits from the
  // hook is judged against what is left.
  void onOrderEvent(const OrderEvent& ev)
  {
    const auto it = _working.find(ev.order.id);
    if (it == _working.end())
    {
      return;
    }
    switch (ev.status)
    {
      case OrderEventStatus::PARTIALLY_FILLED:
        it->second.order.filledQuantity += ev.fillQty;
        break;
      case OrderEventStatus::REPLACE_REJECTED:
        // The record holds the change the venue refused.
        it->second.settled = false;
        break;
      case OrderEventStatus::FILLED:
      case OrderEventStatus::CANCELED:
      case OrderEventStatus::EXPIRED:
      case OrderEventStatus::REJECTED:
      case OrderEventStatus::REJECTED_RATE_LIMIT:
      case OrderEventStatus::REVERTED:
        _working.erase(it);
        break;
      default:
        break;
    }
  }

 private:
  struct Working
  {
    Order order;
    // False once a replace was refused: the record no longer says what the
    // venue holds, so the next Modify is always put to the gate.
    bool settled{true};
  };

  void submit(const Signal& signal, OrderType type)
  {
    const Order order{.id = signal.orderId,
                      .side = signal.side,
                      .price = signal.price,
                      .quantity = signal.quantity,
                      .type = type,
                      .symbol = signal.symbol,
                      .timeInForce = signal.timeInForce,
                      .flags = {.reduceOnly = signal.reduceOnly, .postOnly = signal.postOnly},
                      .triggerPrice = signal.triggerPrice,
                      .trailingOffset = signal.trailingOffset,
                      .trailingCallbackRate = signal.trailingCallbackRate};
    if (!passesPreTradeGatesUnasked(signal) && !_risk->allow(order))
    {
      drop(signal, "risk");
      return;
    }
    // Only an order that can rest can be modified later. Recorded before the
    // submit, because an executor may report the order closed inside the call.
    const bool rests = type != OrderType::MARKET && order.timeInForce != TimeInForce::IOC &&
                       order.timeInForce != TimeInForce::FOK;
    if (rests)
    {
      _working.insert_or_assign(order.id, Working{order});
    }
    _executor->submitOrder(order);
  }

  void modify(const Signal& signal)
  {
    const auto it = _working.find(signal.orderId);
    if (it == _working.end())
    {
      // Nobody holds it: the executor answers, as with every runner.
      Order unknown{.id = signal.orderId, .symbol = signal.symbol};
      applyModify(unknown, signal.newPrice, signal.newQuantity);
      _executor->replaceOrder(signal.orderId, unknown);
      return;
    }
    const Order& held = it->second.order;
    const OrderAtWork atWork{.price = workingPrice(held),
                             .quantity = held.quantity,
                             .filled = held.filledQuantity,
                             .reduceOnly = held.flags.reduceOnly != 0};
    Order changed = held;
    applyModify(changed, signal.newPrice, signal.newQuantity);
    const bool unasked = modifyPassesPreTradeGatesUnasked(signal, atWork) &&
                         (it->second.settled || atWork.reduceOnly);
    if (!unasked && !_risk->allow(changed))
    {
      drop(signal, "risk");
      return;
    }
    it->second = Working{changed};
    _executor->replaceOrder(signal.orderId, changed);
  }

  void drop(const Signal& signal, std::string_view reason)
  {
    ++_dropped;
    if (_onDrop)
    {
      _onDrop(signal, reason);
    }
  }

  Executor* _executor;
  Risk* _risk;
  std::unordered_map<OrderId, Working> _working;
  uint64_t _dropped{0};
  DropHandler _onDrop;
};

// The host. Name the concrete types to have the calls resolved at compile
// time, or the interfaces (InlineEngine<Strategy, IOrderExecutor,
// IRiskManager>) to choose the parts at run time.
//
// Threading: start(), stop() and every on*() call come from one thread. Order
// events the executor learns of on another thread have to be handed to this
// one first. A handler that is slow holds up the socket it was called from.
//
// The strategy's symbol lock is switched off between start() and stop(), so
// the same strategy class runs here, in BacktestRunner and on the buses. The
// strategy, the executor and the risk gate have to outlive the engine.
template <std::derived_from<IStrategy> StrategyT, InlineExecutor Executor, InlineRisk Risk>
class InlineEngine final : public ISubsystem
{
 public:
  using Gateway = InlineSignalGateway<Executor, Risk>;

  InlineEngine(StrategyT& strategy, Executor& executor, Risk& risk)
      : _strategy(&strategy), _gateway(executor, risk)
  {
  }
  ~InlineEngine() override { stop(); }

  InlineEngine(const InlineEngine&) = delete;
  InlineEngine& operator=(const InlineEngine&) = delete;

  // Hears every order event before the strategy does; the place for the
  // position tracker the strategy reads. Set before start().
  void setExecutionListener(IOrderExecutionListener* listener) noexcept { _listener = listener; }

  Gateway& gateway() noexcept { return _gateway; }

  void start() override
  {
    if (_running)
    {
      return;
    }
    _owner = std::this_thread::get_id();
    if constexpr (std::derived_from<StrategyT, Strategy>)
    {
      _strategy->setSymbolLocking(Strategy::SymbolLocking::NONE);
    }
    _strategy->setSignalHandler(&_gateway);
    _running = true;
    _strategy->start();
  }

  void stop() override
  {
    if (!_running)
    {
      return;
    }
    _strategy->stop();
    _running = false;
    _strategy->setSignalHandler(nullptr);
    if constexpr (std::derived_from<StrategyT, Strategy>)
    {
      _strategy->setSymbolLocking(Strategy::SymbolLocking::PER_SYMBOL);
    }
  }

  void onTrade(const TradeEvent& ev)
  {
    assert(onOwnerThread());
    _strategy->onTrade(ev);
  }
  void onBookUpdate(const BookUpdateEvent& ev)
  {
    assert(onOwnerThread());
    _strategy->onBookUpdate(ev);
  }
  void onBar(const BarEvent& ev)
  {
    assert(onOwnerThread());
    _strategy->onBar(ev);
  }
  // An executor that fills synchronously may call this from inside
  // submitOrder().
  void onOrderEvent(const OrderEvent& ev)
  {
    assert(onOwnerThread());
    _gateway.onOrderEvent(ev);
    if (_listener != nullptr)
    {
      ev.dispatchTo(*_listener);
    }
    _strategy->onOrderEvent(ev);
  }

 private:
  bool onOwnerThread() const noexcept
  {
    return _running && _owner == std::this_thread::get_id();
  }

  StrategyT* _strategy;
  Gateway _gateway;
  IOrderExecutionListener* _listener{nullptr};
  std::thread::id _owner{};
  bool _running{false};
};

}  // namespace lrvx
