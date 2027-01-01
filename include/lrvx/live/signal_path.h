/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/abstract_executor.h"
#include "lrvx/live/attached.h"
#include "lrvx/live/forwarded_orders.h"
#include "lrvx/run/trace_handlers.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/refused_order.h"
#include "lrvx/strategy/signal.h"
#include "lrvx/strategy/signal_refusal.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace lrvx
{

/// What happens to a signal between the strategy that emits it and the venue,
/// in a live host. In order: it is captured in a trace, put to the pre-trade
/// gates (kill switch, order validator, risk manager), shown to on_signal,
/// sent to the executor and shown to the observers (PnL tracker, storage
/// sink). Every step is optional and all of it runs on the thread that emits.
///
/// The gates are not asked about a Cancel, a CancelAll, a reduce-only order or
/// a Modify that surely adds no risk, as in the backtest runner; any other
/// Modify is put to them as the order it would become. A signal a gate drops
/// goes no further. A signal that is dropped, or a Modify of an order that is
/// not on record, is reported to the refusal handler. Such a Modify reaches no
/// executor; on_signal sees it when an executor is attached and not otherwise.
/// A signal the executor has no call for (IOrderExecutor::implements) is
/// reported too, after on_signal has seen it, and changes nothing on record.
///
/// A host has one of these and every one of its strategies emits into it, each
/// through a handler of its own. The parts can be swapped from any thread
/// while signals are on their way.
class SignalPath
{
 public:
  /// Answers whether the signal may go on.
  using Gate = std::function<bool(const Signal&)>;
  using Observer = std::function<void(const Signal&)>;

  /// An empty function detaches.
  void setKillSwitch(Gate gate);
  void setOrderValidator(Gate gate);
  void setRiskManager(Gate gate);
  /// See every signal that passed the gates, after it went to the executor.
  void setPnLTracker(Observer observer);
  void setStorageSink(Observer observer);
  void setExecutor(const std::shared_ptr<IOrderExecutor>& executor);
  void setTraceRecorder(std::shared_ptr<run::TraceRecorder> recorder);

  /// Set before the first signal. Without one a refusal is logged as a
  /// warning.
  void setRefusalHandler(SignalRefusalHandler handler) { _onRefusal = std::move(handler); }

  using AnswerHandler = std::function<void(OrderEvent)>;
  /// Takes the order event that answers a refused order or change, inside the
  /// emit. Set before the first signal.
  void setAnswerHandler(AnswerHandler handler) { _onAnswer = std::move(handler); }

  /// The executor's start and stop, which follow the host's.
  void startExecutor() { _executor.start(); }
  void stopExecutor() { _executor.stop(); }

  std::shared_ptr<run::TraceRecorder> traceRecorder() const { return _trace.get(); }
  /// The feed time the captured signals carry.
  void setTraceFeedTsNs(int64_t ts) noexcept
  {
    _traceFeedTsNs.store(ts, std::memory_order_relaxed);
  }
  int64_t traceFeedTsNs() const noexcept
  {
    return _traceFeedTsNs.load(std::memory_order_relaxed);
  }

  ForwardedOrders& orders() noexcept { return _orders; }
  const ForwardedOrders& orders() const noexcept { return _orders; }

  /// What a strategy emits into. `onSignal` may be empty. The path must
  /// outlive it.
  std::unique_ptr<ISignalHandler> handler(Observer onSignal);

  void send(const Signal& signal, const Observer& onSignal);

 private:
  void setGate(ForwardedOrders::Hook hook, Attached<Gate>& slot, Gate gate);

  std::string_view refusedBy(const Signal& signal, const Signal& shown);
  bool passesGate(const Attached<Gate>& slot, const Signal& signal, const Signal& shown,
                  std::string_view gate, std::string_view token);
  bool modify(const Signal& signal, Order& order);
  bool recordForOnSignal(const Signal& signal, const std::optional<Order>& modified);
  void sendToExecutor(const Signal& signal, const std::optional<Order>& modified,
                      IOrderExecutor& executor);
  bool canTake(const IOrderExecutor& executor, ExecutorCall call, const Signal& signal);
  void refuse(const Signal& signal, std::string_view token, const std::string& reason);
  void answerPlacement(const Signal& signal, std::string_view token);
  void answerChange(const Order& newOrder, std::string_view token);

  ForwardedOrders _orders;
  Attached<Gate> _killSwitch;
  Attached<Gate> _orderValidator;
  Attached<Gate> _riskManager;
  Attached<Observer> _pnlTracker;
  Attached<Observer> _storageSink;
  AttachedSubsystem<IOrderExecutor> _executor;
  Attached<run::TraceRecorder> _trace;
  run::TraceWrites _traceWrites;
  std::atomic<int64_t> _traceFeedTsNs{0};
  SignalRefusalHandler _onRefusal;
  AnswerHandler _onAnswer;
};

}  // namespace lrvx
