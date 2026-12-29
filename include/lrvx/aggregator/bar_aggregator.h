/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/aggregation_policy.h"
#include "lrvx/aggregator/bar.h"
#include "lrvx/aggregator/bus/bar_bus.h"
#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/aggregator/open_bar.h"
#include "lrvx/aggregator/policies/bps_range_bar_policy.h"
#include "lrvx/aggregator/policies/heikin_ashi_bar_policy.h"
#include "lrvx/aggregator/policies/range_bar_policy.h"
#include "lrvx/aggregator/policies/renko_bar_policy.h"
#include "lrvx/aggregator/policies/tick_bar_policy.h"
#include "lrvx/aggregator/policies/time_bar_policy.h"
#include "lrvx/aggregator/policies/volume_bar_policy.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/common.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/engine/abstract_subsystem.h"
#include "lrvx/strategy/symbol_state_map.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace lrvx
{

template <typename Policy>
  requires BarPolicy<Policy>
class BarAggregator : public ISubsystem, public IMarketDataSubscriber
{
 public:
  BarAggregator(Policy policy, BarBus* bus) : _policy(std::move(policy)), _bus(bus) {}

  void start() override
  {
    _state.clear();
    _dropped = {};
    // A stateful policy (Heikin-Ashi keeps the previous bar) would otherwise
    // open the first bar of a new run from the last run's prices.
    if constexpr (ResetsState<Policy>)
    {
      _policy.reset();
    }
  }

  void stop() override
  {
    // Apply any trade still held as far ahead, then flush all partial bars.
    _state.forEach(
        [this](SymbolId symbol, OpenBar& state)
        {
          state.finish(_policy, _dropped, publisher(symbol));
          if (state.isOpen())
          {
            state.bar().reason = BarCloseReason::Forced;
            publishBar(symbol, state.instrument(), state.bar());
          }
          state.reset();
        });
    _state.clear();
  }

  SubscriberId id() const override { return reinterpret_cast<SubscriberId>(this); }

  // The steps are in OpenBar::add.
  void onTrade(const TradeEvent& trade) override
  {
    _state[trade.trade.symbol].add(_policy, trade, _dropped, publisher(trade.trade.symbol));
  }

  const Policy& policy() const noexcept { return _policy; }

  // Trades dropped because they belonged to a bar that was already gone.
  // Always 0 for a policy with no notion of a late trade. Losing feed data
  // silently is exactly what a cross-venue merge produces, so the count is
  // readable rather than implicit.
  std::uint64_t lateTradeCount() const noexcept { return _dropped.late; }

  // Trades dropped because their timestamp was far ahead of the open bar and
  // the next trade of the symbol showed it was wrong (TimeBarPolicy::
  // isFarAhead). Always 0 for a policy without a clock.
  std::uint64_t farAheadTradeCount() const noexcept { return _dropped.farAhead; }

 private:
  auto publisher(SymbolId symbol)
  {
    return [this, symbol](const Bar& bar, InstrumentType instrument)
    { publishBar(symbol, instrument, bar); };
  }

  void publishBar(SymbolId symbol, InstrumentType instrument, const Bar& bar)
  {
    BarEvent ev{.symbol = symbol,
                .instrument = instrument,
                .barType = Policy::kBarType,
                .barTypeParam = _policy.param(),
                .bar = bar};

    if (_bus) [[likely]]
    {
      _bus->publish(ev);
    }
  }

  Policy _policy;
  BarBus* _bus;
  SymbolStateMap<OpenBar> _state;
  DroppedTradeCounts _dropped;
};

// Convenient type aliases
using TimeBarAggregator = BarAggregator<TimeBarPolicy>;
using TickBarAggregator = BarAggregator<TickBarPolicy>;
using VolumeBarAggregator = BarAggregator<VolumeBarPolicy>;
using RenkoBarAggregator = BarAggregator<RenkoBarPolicy>;
using RangeBarAggregator = BarAggregator<RangeBarPolicy>;
using BpsRangeBarAggregator = BarAggregator<BpsRangeBarPolicy>;
using HeikinAshiBarAggregator = BarAggregator<HeikinAshiBarPolicy>;

}  // namespace lrvx
