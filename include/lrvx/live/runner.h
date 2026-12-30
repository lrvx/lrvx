/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/live/live_host.h"

#include <atomic>
#include <stdexcept>
#include <utility>

namespace lrvx
{

/// Runs strategies on the thread that feeds it: every on*() call returns once
/// the strategies have handled the event. For a live connector that delivers
/// from one thread, and for paper trading. LiveEngine gives each strategy
/// threads of its own instead.
class Runner final : public LiveHost
{
 public:
  /// `onSignal` sees every signal of every strategy that passed the gates; may
  /// be empty.
  explicit Runner(SignalPath::Observer onSignal = {}) : _onSignal(std::move(onSignal)) {}
  /// Stops the recorder and the executor if stop() was not called; the
  /// strategies are not told to stop.
  ~Runner() { stopSubsystems(); }

  /// Throws std::logic_error between start() and stop().
  void addStrategy(IStrategy& strategy)
  {
    if (_running)
    {
      throw std::logic_error("a strategy is added to a runner before it starts");
    }
    attach(strategy, _onSignal);
  }

  /// An exception from a strategy's start() leaves the runner running, with
  /// that strategy and those after it not started: call stop(). A start() of a
  /// runner that runs does nothing, and so does a stop() of one that does not.
  void start()
  {
    if (beginRun())
    {
      _running = true;
      startParts();
    }
  }
  void stop()
  {
    if (endRun())
    {
      stopParts();
      _running = false;
    }
  }

  void onTrade(const TradeEvent& event);
  void onBookUpdate(const BookUpdateEvent& event);
  void onBar(const BarEvent& event);

  /// What the venue reported about an order.
  void onOrderEvent(const OrderEvent& event);

 private:
  SignalPath::Observer _onSignal;
  std::atomic<bool> _running{false};
};

}  // namespace lrvx
