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
#include "lrvx/util/memory/pool.h"

#include <memory>
#include <optional>

namespace lrvx
{

/// Runs strategies on threads of their own. The publish*() calls put an event
/// on a bus and return, unless the bus is full; each strategy reads trades,
/// books, bars and order events from four buses, on a thread per bus. Its
/// callbacks may therefore run at the same time.
///
/// stop() ends those threads first, so a strategy's stop() is its last
/// callback unless order events are still being reported. Order events
/// reported by then are delivered; market data still queued is not.
class LiveEngine final : public LiveHost
{
 public:
  LiveEngine();
  /// Stops the threads, the recorder and the executor if stop() was not called.
  /// What was reported about orders by then is still delivered; the strategies
  /// are not told to stop.
  ~LiveEngine();

  /// `onSignal` sees the signals of this strategy that passed the gates, on
  /// the thread that emitted them; may be empty. Before start() or after
  /// stop(): throws std::logic_error in between, and once the buses have no
  /// room for another strategy.
  void addStrategy(IStrategy& strategy, SignalPath::Observer onSignal = {});

  /// What is published while the engine is not running reaches no strategy.
  void publishTrade(const TradeEvent& event);
  void publishBar(const BarEvent& event);

  /// An empty book event to fill in and hand to publishBook(). nullopt when
  /// every event of the pool is on the bus or held by a caller.
  std::optional<pool::Handle<BookUpdateEvent>> acquireBook();
  void publishBook(pool::Handle<BookUpdateEvent> event);

  /// What the venue reported about an order. The strategy hears of it after
  /// the market data published before this call. On the calling thread when
  /// the engine is not running.
  ///
  /// Waits while the bus is full, and the bus empties only once the market
  /// data callback in progress returns: a callback that reports more events
  /// than the bus holds (config::DEFAULT_EVENTBUS_CAPACITY) never does.
  void reportOrderEvent(const OrderEvent& event);

  /// Returns once every strategy has handled everything published so far,
  /// including what its callbacks published in turn. Returns at once when the
  /// engine is not running.
  void drain() const;

 private:
  void startFeed() override;
  void stopFeed() override;
  bool reportsOnItsThreads() const override { return true; }
  void report(const OrderEvent& event) override;

  struct Buses;
  std::unique_ptr<Buses> _buses;
};

}  // namespace lrvx
