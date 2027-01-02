/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/live/attached.h"
#include "lrvx/live/market_data_recorder.h"
#include "lrvx/live/signal_path.h"
#include "lrvx/position/multi_mode_position_tracker.h"
#include "lrvx/strategy/abstract_strategy.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace lrvx
{

/// What Runner and LiveEngine have in common: the strategies attached to it,
/// where their signals go, the positions their fills add up to, and a recorder
/// of the market data.
///
/// The host does not own its strategies. They must live until it is stopped or
/// destroyed, and must not emit or read a position once it is destroyed.
///
/// Each strategy has positions of its own, as it has in a backtest: they count
/// the fills of the orders that strategy issued and nothing else, and count a
/// fill before the strategy hears of it.
///
/// A strategy hears of an order that a gate refused, or that the executor has
/// no call for, as it does of one the venue refused: with REJECTED, or with
/// REPLACE_REJECTED for a Modify of an order on record. The event comes after
/// the callback the signal was emitted from has returned, and one for a signal
/// emitted outside a callback with the next event that is fed.
class LiveHost
{
 public:
  LiveHost(const LiveHost&) = delete;
  LiveHost& operator=(const LiveHost&) = delete;

  /// Begins a run: the executor, then the recorder, then the strategies. Does
  /// nothing while the host runs. An exception from a strategy's start() leaves
  /// it running, with that strategy and those after it not started: call
  /// stop().
  ///
  /// Throws std::logic_error from the moment stop() is called until it has
  /// returned, also on another thread or in a strategy's stop(). It does not
  /// wait: the stop() may be waiting for the callback it was called from.
  void start();
  /// Ends the run in reverse order. Does nothing when the host does not run,
  /// and returns at once while another call of it is in progress. Called while
  /// start() is in progress it returns at once too, and that start() ends the
  /// run before it returns.
  void stop();

  /// Where the gates, the executor, the observers and the trace recorder are
  /// attached.
  SignalPath& signals() noexcept { return _signals; }

  /// Started and stopped with the host; nullptr detaches.
  void setMarketDataRecorder(const std::shared_ptr<IMarketDataRecorder>& recorder)
  {
    _recorder.set(recorder);
  }

  /// What the strategy holds before any fill is reported here: the position an
  /// account already has when a host starts or restarts. Signed, and applied
  /// as one opening fill at the average entry price. Throws
  /// std::invalid_argument for a strategy that is not attached or already
  /// holds something of the symbol.
  void seedPosition(const IStrategy& strategy, SymbolId symbol, Quantity position,
                    Price avgEntry);

  /// What the strategy holds after a time in which fills were not reported
  /// here: the position of the account takes the place of the one it has, and
  /// its realized PnL stays. With an average entry price of zero, one of the
  /// same side keeps the entry it had. Throws std::invalid_argument for a
  /// strategy that is not attached.
  void correctPosition(const IStrategy& strategy, SymbolId symbol, Quantity position,
                       Price avgEntry);

  /// The positions of an attached strategy; nullptr for any other.
  std::shared_ptr<MultiModePositionTracker> positionsOf(const IStrategy& strategy) const;

  /// The order is no longer at the venue: a later Modify of it is refused. For
  /// a close no order event is reported about, and for one that is: a reported
  /// status alone does not take the order off the record.
  void orderClosed(OrderId id) { _signals.orders().erase(id); }

 protected:
  LiveHost();
  ~LiveHost() = default;

  /// Throws std::logic_error unless the host is stopped, and
  /// std::invalid_argument when the strategy would issue order ids that another
  /// attached strategy or the host itself issues.
  void attach(IStrategy& strategy, SignalPath::Observer onSignal);

  const std::vector<IStrategy*>& strategies() const noexcept { return _strategies; }

  /// The recorder and the executor only: for a host that is destroyed while it
  /// runs.
  void stopSubsystems();

  /// The strategy that issued the order: it is the one that hears of it and
  /// whose position counts it. The second leg of an OCO belongs to the
  /// strategy of its first leg. nullopt for an id no attached strategy issued
  /// (an order placed by hand): every strategy hears of it and no position
  /// counts it.
  std::optional<SubscriberId> ownerOf(OrderId id) const;

  /// Hands the event to the strategy that owns its order, on this thread.
  void deliverTo(IStrategy& owner, const OrderEvent& event) const;
  /// Finds who is to hear of it first.
  void deliver(const OrderEvent& event) const;

  /// Runs `work`, which calls the strategies on this thread, and then tells
  /// them of the orders refused in it. Not when it is called from inside
  /// another: a strategy still is in its callback then.
  template <typename Work>
  void callStrategies(Work&& work)
  {
    {
      const InCallbacks scope{_callbacks};
      work();
    }
    if (!_refused.empty())
    {
      tellRefused();
    }
  }

  /// Keeps the event until the strategies were called the next time.
  void holdRefused(OrderEvent event) { _refused.add(std::move(event)); }

  /// The wall clock, for a host to read before it does anything else with an
  /// event it was fed and to give to record(). Zero when there is no recorder.
  UnixNanos receiveTime() const { return _recorder.isAttached() ? nowUnixNanos() : UnixNanos{}; }

  void record(const TradeEvent& event, UnixNanos received) const
  {
    if (const auto recorder = _recorder.get())
    {
      recorder->onTrade(event, orNow(received));
    }
  }
  void record(const BookUpdateEvent& event, UnixNanos received) const
  {
    if (const auto recorder = _recorder.get())
    {
      recorder->onBookUpdate(event, orNow(received));
    }
  }

 private:
  // A recorder attached while the event was on its way, by a strategy say.
  static UnixNanos orNow(UnixNanos received) { return received ? received : nowUnixNanos(); }

  AttachedSubsystem<IMarketDataRecorder> _recorder;

  enum class RunState : uint8_t
  {
    STOPPED,
    STARTING,
    // stop() was called while start() was in progress.
    STARTING_TO_STOP,
    RUNNING,
    STOPPING
  };

  /// The threads that feed the strategies, for a host that has them: started
  /// before everything else and stopped before everything else.
  virtual void startFeed() {}
  virtual void stopFeed() {}

  /// Whether an event given to report() while the host runs reaches the
  /// strategy on a thread that is through with the callback in progress.
  virtual bool reportsOnItsThreads() const { return false; }
  virtual void report(const OrderEvent& event) { deliver(event); }

  struct InCallbacks
  {
    std::atomic<int>& depth;
    explicit InCallbacks(std::atomic<int>& callbacks) : depth(callbacks) { ++depth; }
    ~InCallbacks() { --depth; }
    InCallbacks(const InCallbacks&) = delete;
    InCallbacks& operator=(const InCallbacks&) = delete;
  };

  void answerRefused(OrderEvent event);
  void tellRefused();

  struct Positions
  {
    IStrategy* strategy;
    std::shared_ptr<MultiModePositionTracker> tracker;
  };

  /// Throws std::invalid_argument for a strategy that is not attached.
  const Positions& attached(const IStrategy& strategy) const;

  void startParts();
  void started();
  void endRun();

  SignalPath _signals;
  std::vector<IStrategy*> _strategies;
  std::vector<std::unique_ptr<ISignalHandler>> _handlers;
  // Written while strategies are attached, before any event is reported.
  std::unordered_map<SubscriberId, Positions> _positions;
  std::atomic<RunState> _state{RunState::STOPPED};
  HeldOrderEvents _refused;
  // The calls of callStrategies() in progress.
  std::atomic<int> _callbacks{0};
};

}  // namespace lrvx
