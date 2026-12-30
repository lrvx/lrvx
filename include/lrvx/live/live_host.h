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
class LiveHost
{
 public:
  LiveHost(const LiveHost&) = delete;
  LiveHost& operator=(const LiveHost&) = delete;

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

  /// The positions of an attached strategy; nullptr for any other.
  std::shared_ptr<MultiModePositionTracker> positionsOf(const IStrategy& strategy) const;

  /// The order is no longer at the venue: a later Modify of it is refused. For
  /// a close no order event is reported about, and for one that is: a reported
  /// status alone does not take the order off the record.
  void orderClosed(OrderId id) { _signals.orders().erase(id); }

 protected:
  LiveHost() = default;
  ~LiveHost() = default;

  /// Throws std::invalid_argument when the strategy would issue order ids that
  /// another attached strategy or the host itself issues.
  void attach(IStrategy& strategy, SignalPath::Observer onSignal);

  const std::vector<IStrategy*>& strategies() const noexcept { return _strategies; }

  /// True for the call that begins, or ends, a run: a second start() or stop()
  /// in a row changes nothing.
  bool beginRun() noexcept { return !_inRun.exchange(true); }
  bool endRun() noexcept { return _inRun.exchange(false); }

  /// The executor, then the recorder, then the strategies; stop() in reverse.
  /// An order a strategy emits from its start() or stop() finds the executor
  /// running.
  void startParts();
  void stopParts();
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

  AttachedSubsystem<IMarketDataRecorder> _recorder;

 private:
  SignalPath _signals;
  std::vector<IStrategy*> _strategies;
  std::vector<std::unique_ptr<ISignalHandler>> _handlers;
  struct Positions
  {
    const IStrategy* strategy;
    std::shared_ptr<MultiModePositionTracker> tracker;
  };
  // Written while strategies are attached, before any event is reported.
  std::unordered_map<SubscriberId, Positions> _positions;
  std::atomic<bool> _inRun{false};
};

}  // namespace lrvx
