/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/log/log.h"
#include "lrvx/run/trace_recorder.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/signal.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <span>
#include <string>

namespace lrvx::run
{

/**
 * The trigger of a conditional order, as the payload of its captured signal.
 * An `OrderEventRecord` has one price field, which holds the order's limit
 * price (0 for a stop or take-profit that fills at market), and no field for
 * a trigger, so capture and reproducibility bundles both write it here, as
 * compact JSON with sorted keys:
 *
 *   stop / take-profit, market or limit   {"trigger_price_raw":N}
 *   trailing stop                         {"trailing_bps":N,"trailing_offset_raw":N}
 *
 * `trigger_price_raw` is the trigger, or the price when the signal names no
 * trigger; raw values are fixed-point at scale 1e8. Every other signal gets
 * an empty payload.
 */
inline std::string conditionalTriggerPayload(const Signal& s)
{
  switch (s.type)
  {
    case SignalType::StopMarket:
    case SignalType::StopLimit:
    case SignalType::TakeProfitMarket:
    case SignalType::TakeProfitLimit:
    {
      const int64_t trigger = s.triggerPrice.raw() > 0 ? s.triggerPrice.raw() : s.price.raw();
      return "{\"trigger_price_raw\":" + std::to_string(trigger) + "}";
    }
    case SignalType::TrailingStop:
      return "{\"trailing_bps\":" + std::to_string(s.trailingCallbackRate) +
             ",\"trailing_offset_raw\":" + std::to_string(s.trailingOffset.raw()) + "}";
    default:
      return {};
  }
}

/// Capture an emitted signal. An order, an OCO included, is flagged Enter and a
/// cancel Exit. A modify keeps the position it already has and the liquidity
/// pair acts on a pool, so those carry neither flag.
inline void writeSignal(TraceRecorder& recorder, const Signal& signal, int64_t feedTsNs)
{
  SignalView view;
  view.run_ts_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  view.feed_ts_ns = feedTsNs;
  view.signal_id = static_cast<uint64_t>(signal.orderId);
  switch (signal.type)
  {
    case SignalType::Market:
    case SignalType::Limit:
    case SignalType::StopMarket:
    case SignalType::StopLimit:
    case SignalType::TakeProfitMarket:
    case SignalType::TakeProfitLimit:
    case SignalType::TrailingStop:
    case SignalType::OCO:
      view.flags = SignalFlags::Enter;
      break;
    case SignalType::Cancel:
    case SignalType::CancelAll:
      view.flags = SignalFlags::Exit;
      break;
    case SignalType::Modify:
    case SignalType::ProvideLiquidity:
    case SignalType::WithdrawLiquidity:
      break;
  }
  view.symbol_ids = {static_cast<uint32_t>(signal.symbol)};
  view.name = signalTypeName(signal.type);
  const std::string payload = conditionalTriggerPayload(signal);
  view.payload = payload;
  recorder.writeSignal(view);
}

/**
 * Writes to a trace from a place where an order or an event has to go on: a
 * record that cannot be written is lost, and nothing else is. Every record
 * after it is lost as well, and `TraceRecorder::close` says so again, so a
 * recorder is reported in the log once.
 */
class TraceWrites
{
 public:
  template <typename Write>
  void operator()(const TraceRecorder& recorder, Write&& write)
  {
    try
    {
      write();
    }
    catch (const std::exception& error)
    {
      if (_failed.exchange(&recorder) != &recorder)
      {
        LRVX_LOG_ERROR(error.what());
      }
    }
  }

  /// Another recorder is attached, or the same one again.
  void attached() noexcept { _failed.store(nullptr); }

 private:
  std::atomic<const TraceRecorder*> _failed{nullptr};
};

/**
 * Thin `ISignalHandler` wrapper that forwards to the inner handler and
 * writes every emitted signal into a `TraceRecorder`. A record that cannot be
 * written is lost and reported in the log; the signal goes on.
 *
 * Usage: attach this in front of the strategy's normal signal handler
 * during the strategy's wiring so signals get captured automatically.
 *
 * The recorder pointer is held by raw pointer; the caller owns its
 * lifetime and must keep it alive for as long as the handler is in
 * use. Setting it to `nullptr` disables capture without losing the
 * inner handler.
 */
class TraceSignalHandler : public ISignalHandler
{
 public:
  TraceSignalHandler(ISignalHandler* inner, TraceRecorder* recorder)
      : _inner(inner), _recorder(recorder) {}

  void setRecorder(TraceRecorder* rec) noexcept
  {
    _recorder = rec;
    _writes.attached();
  }
  TraceRecorder* recorder() const noexcept { return _recorder; }

  void setFeedTsNs(int64_t ts) noexcept { _feed_ts_ns.store(ts, std::memory_order_relaxed); }

  void onSignal(const Signal& signal) override
  {
    record(signal);
    if (_inner)
    {
      _inner->onSignal(signal);
    }
  }

  // A batch is traced signal by signal but handed to the inner handler
  // whole: re-dispatching through onSignal would turn one coalesced submit
  // into N singles downstream, which is exactly what the batch exists to
  // avoid.
  void onSignalBatch(std::span<const Signal> signals) override
  {
    for (const auto& signal : signals)
    {
      record(signal);
    }
    if (_inner)
    {
      _inner->onSignalBatch(signals);
    }
  }

 private:
  ISignalHandler* _inner;
  TraceRecorder* _recorder;
  TraceWrites _writes;
  std::atomic<int64_t> _feed_ts_ns{0};

  void record(const Signal& signal)
  {
    if (_recorder)
    {
      _writes(*_recorder, [&]
              { writeSignal(*_recorder, signal, _feed_ts_ns.load(std::memory_order_relaxed)); });
    }
  }
};

/// The format's code of an order type (`OrderEventRecord::order_type`). Not the
/// value of the enum: there a limit order is 0 and a market order 1. The codes
/// are in recorded traces: append, never renumber.
constexpr uint8_t traceOrderType(OrderType type) noexcept
{
  switch (type)
  {
    case OrderType::MARKET:
      return 0;
    case OrderType::LIMIT:
      return 1;
    case OrderType::STOP_MARKET:
      return 2;
    case OrderType::STOP_LIMIT:
      return 3;
    case OrderType::TAKE_PROFIT_MARKET:
      return 4;
    case OrderType::TAKE_PROFIT_LIMIT:
      return 5;
    case OrderType::TRAILING_STOP:
      return 6;
    case OrderType::ICEBERG:
      return 7;
  }
  return 0;
}

/// The flags of an order event (`OrderEventFlags`). An order that closes the
/// position can only reduce it, so it is reduce-only here.
constexpr uint32_t traceOrderFlags(const Order& o) noexcept
{
  uint32_t flags = 0;
  if (o.flags.postOnly || o.timeInForce == TimeInForce::POST_ONLY)
  {
    flags |= OrderEventFlags::PostOnly;
  }
  if (o.flags.reduceOnly || o.flags.closePosition)
  {
    flags |= OrderEventFlags::ReduceOnly;
  }
  if (o.timeInForce == TimeInForce::IOC)
  {
    flags |= OrderEventFlags::Ioc;
  }
  return flags;
}

/**
 * `IOrderExecutionListener` wrapper that captures order lifecycle
 * events (submit / ack / partial fill / fill / cancel / replace /
 * reject / expire) into a `TraceRecorder`. Every callback of the
 * interface goes on to the inner listener if there is one, those the
 * format has no record for included, so attaching the trace listener
 * does not displace existing behavior. A record that cannot be written
 * is lost and reported in the log; the event goes on. A callback added
 * to the interface has to be passed on here too.
 */
class TraceExecutionListener : public IOrderExecutionListener
{
 public:
  TraceExecutionListener(SubscriberId id, IOrderExecutionListener* inner,
                         TraceRecorder* recorder)
      : IOrderExecutionListener(id), _inner(inner), _recorder(recorder) {}

  void setRecorder(TraceRecorder* rec) noexcept
  {
    _recorder = rec;
    _writes.attached();
  }
  void setFeedTsNs(int64_t ts) noexcept { _feed_ts_ns.store(ts, std::memory_order_relaxed); }

  void onOrderSubmitted(const Order& o) override
  {
    writeOrderEvent(o, OrderEventKind::Submit);
    if (_inner)
    {
      _inner->onOrderSubmitted(o);
    }
  }
  void onOrderAccepted(const Order& o) override
  {
    writeOrderEvent(o, OrderEventKind::Ack);
    if (_inner)
    {
      _inner->onOrderAccepted(o);
    }
  }
  void onOrderPartiallyFilled(const Order& o, Quantity q) override
  {
    // No fill price in this form either.
    writeFill(o, q, o.price);
    if (_inner)
    {
      _inner->onOrderPartiallyFilled(o, q);
    }
  }
  void onOrderFilled(const Order& o) override
  {
    // This form names no fill price: the order's own is all there is.
    writeFill(o, o.quantity, o.price);
    if (_inner)
    {
      _inner->onOrderFilled(o);
    }
  }
  void onOrderPartiallyFilled(const Order& o, Quantity q, Price fillPrice) override
  {
    writeFill(o, q, fillPrice);
    if (_inner)
    {
      _inner->onOrderPartiallyFilled(o, q, fillPrice);
    }
  }
  void onOrderFilled(const Order& o, Quantity q, Price fillPrice) override
  {
    writeFill(o, q, fillPrice);
    if (_inner)
    {
      _inner->onOrderFilled(o, q, fillPrice);
    }
  }
  void onOrderCanceled(const Order& o) override
  {
    writeOrderEvent(o, OrderEventKind::Cancel);
    if (_inner)
    {
      _inner->onOrderCanceled(o);
    }
  }
  void onOrderRejected(const Order& o, const std::string& reason) override
  {
    writeOrderEvent(o, OrderEventKind::Reject, reason);
    if (_inner)
    {
      _inner->onOrderRejected(o, reason);
    }
  }
  void onOrderExpired(const Order& o) override
  {
    writeOrderEvent(o, OrderEventKind::Expire);
    if (_inner)
    {
      _inner->onOrderExpired(o);
    }
  }

  // One replacement is one Modify record, written here, when the new order has
  // taken the old one's place. The replace-in-flight callbacks below are only
  // passed on, and so is everything else the format has no kind for.
  void onOrderReplaced(const Order& oldOrder, const Order& newOrder) override
  {
    writeReplacement(oldOrder, newOrder);
    if (_inner)
    {
      _inner->onOrderReplaced(oldOrder, newOrder);
    }
  }

  void onOrderPendingCancel(const Order& o) override
  {
    if (_inner)
    {
      _inner->onOrderPendingCancel(o);
    }
  }
  void onOrderPendingTrigger(const Order& o) override
  {
    if (_inner)
    {
      _inner->onOrderPendingTrigger(o);
    }
  }
  void onOrderTriggered(const Order& o) override
  {
    if (_inner)
    {
      _inner->onOrderTriggered(o);
    }
  }
  void onTrailingStopUpdated(const Order& o, Price newTriggerPrice) override
  {
    if (_inner)
    {
      _inner->onTrailingStopUpdated(o, newTriggerPrice);
    }
  }
  void onOrderQueuePositionChange(const Order& o, Quantity queueAhead,
                                  Quantity queueTotal) override
  {
    if (_inner)
    {
      _inner->onOrderQueuePositionChange(o, queueAhead, queueTotal);
    }
  }
  void onOrderMarketPositionChange(const Order& o, uint8_t position,
                                   int32_t distanceToBestTicks) override
  {
    if (_inner)
    {
      _inner->onOrderMarketPositionChange(o, position, distanceToBestTicks);
    }
  }
  void onOrderReplaceSubmitted(const Order& oldOrder, const Order& newOrder) override
  {
    if (_inner)
    {
      _inner->onOrderReplaceSubmitted(oldOrder, newOrder);
    }
  }
  void onOrderReplaceAccepted(const Order& oldOrder, const Order& newOrder) override
  {
    if (_inner)
    {
      _inner->onOrderReplaceAccepted(oldOrder, newOrder);
    }
  }
  void onOrderReplaceRejected(const Order& oldOrder, const Order& newOrder,
                              const std::string& reason) override
  {
    if (_inner)
    {
      _inner->onOrderReplaceRejected(oldOrder, newOrder, reason);
    }
  }
  void onOrderPendingOnchain(const Order& o, const std::string& txHash) override
  {
    if (_inner)
    {
      _inner->onOrderPendingOnchain(o, txHash);
    }
  }
  void onOrderReverted(const Order& o, const std::string& reason) override
  {
    if (_inner)
    {
      _inner->onOrderReverted(o, reason);
    }
  }
  void onOrderGasReplaced(const Order& oldOrder, const Order& newOrder) override
  {
    if (_inner)
    {
      _inner->onOrderGasReplaced(oldOrder, newOrder);
    }
  }

  // The raw fan-out is a real dispatch path, so a wrapper that swallowed it
  // would displace inner behaviour -- exactly what this class promises not to
  // do. Nothing is recorded here: every kind the recorder knows is already
  // written by the typed callbacks above, and writing again would double each
  // traced event.
  void onOrderEvent(const OrderEvent& ev) override
  {
    if (_inner)
    {
      _inner->onOrderEvent(ev);
    }
  }

 private:
  IOrderExecutionListener* _inner;
  TraceRecorder* _recorder;
  TraceWrites _writes;
  std::atomic<int64_t> _feed_ts_ns{0};
  // Fills heard so far: a fill's id is its number in the run, 1, 2, 3, ...
  std::atomic<uint64_t> _fills{0};

  static int64_t nowNs() noexcept
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  // A captured signal's id is the id of the order it asks for, so the order's
  // events join to it (and to a later cancel or modify of the same order) on
  // parent_signal_id.
  void writeOrderEvent(const Order& o, OrderEventKind kind,
                       const std::string& reason = "")
  {
    write(o, kind, o.price, o.id, reason);
  }

  // The new order, joined to the modify signal, whose id is the id of the
  // order it changes. The price is the one a modify moves: the trigger of an
  // order that fills at market once triggered, the limit of any other.
  void writeReplacement(const Order& oldOrder, const Order& newOrder)
  {
    const bool movesTrigger = newOrder.type == OrderType::STOP_MARKET ||
                              newOrder.type == OrderType::TAKE_PROFIT_MARKET ||
                              newOrder.type == OrderType::TRAILING_STOP;
    write(newOrder, OrderEventKind::Modify,
          movesTrigger ? newOrder.triggerPrice : newOrder.price, oldOrder.id, {});
  }

  void write(const Order& o, OrderEventKind kind, Price price, OrderId signalId,
             const std::string& reason)
  {
    if (!_recorder)
    {
      return;
    }
    OrderEventView e;
    e.run_ts_ns = nowNs();
    e.feed_ts_ns = _feed_ts_ns.load(std::memory_order_relaxed);
    e.order_id = static_cast<uint64_t>(o.id);
    e.parent_signal_id = static_cast<uint64_t>(signalId);
    e.price_raw = price.raw();
    e.qty_raw = o.quantity.raw();
    e.symbol_id = o.symbol;
    e.event_kind = kind;
    e.side = (o.side == Side::BUY) ? 0 : 1;
    e.order_type = traceOrderType(o.type);
    e.flags = traceOrderFlags(o);
    if (!reason.empty())
    {
      e.reason = reason;
    }
    _writes(*_recorder, [&]
            { _recorder->writeOrderEvent(e); });
  }

  void writeFill(const Order& o, Quantity q, Price fillPrice)
  {
    if (!_recorder)
    {
      return;
    }
    FillView f;
    f.run_ts_ns = nowNs();
    f.feed_ts_ns = _feed_ts_ns.load(std::memory_order_relaxed);
    f.order_id = static_cast<uint64_t>(o.id);
    // Its own id, not the order's: two partial fills of one order used to
    // carry the same fill_id, the order id.
    f.fill_id = _fills.fetch_add(1, std::memory_order_relaxed) + 1;
    f.price_raw = fillPrice.raw();
    f.qty_raw = q.raw();
    f.fee_raw = 0;
    f.symbol_id = o.symbol;
    f.side = (o.side == Side::BUY) ? 0 : 1;
    f.liquidity = FillLiquidity::Unknown;
    _writes(*_recorder, [&]
            { _recorder->writeFill(f); });
  }
};

}  // namespace lrvx::run
