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
#include "lrvx/strategy/symbol_state_map.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace lrvx
{

/// Heikin-Ashi bar policy
/// Produces smoothed bars using Heikin-Ashi formula:
/// - HA_Close = (O + H + L + C) / 4
/// - HA_Open = (prev_HA_Open + prev_HA_Close) / 2
/// - HA_High = max(H, HA_Open, HA_Close)
/// - HA_Low = min(L, HA_Open, HA_Close)
///
/// Uses time-based intervals like TimeBarPolicy.
/// Supports multi-symbol with per-symbol state tracking.
class HeikinAshiBarPolicy
{
 public:
  static constexpr BarType kBarType = BarType::HeikinAshi;

  template <typename Rep, typename Period>
  explicit constexpr HeikinAshiBarPolicy(std::chrono::duration<Rep, Period> interval) noexcept
      : _interval(std::chrono::duration_cast<std::chrono::nanoseconds>(interval))
  {
  }

  // Caller-supplied intervals must fit in nanoseconds and be nonzero after
  // conversion, because aligning a trade divides by the interval.
  static HeikinAshiBarPolicy fromCallerSeconds(double intervalSeconds)
  {
    constexpr double kNsPerSecond = 1e9;
    constexpr double kNsLimit = 0x1p63;  // Exclusive int64_t upper bound.
    if (std::isfinite(intervalSeconds) && intervalSeconds >= 1e-9 &&
        intervalSeconds < kNsLimit / kNsPerSecond)
    {
      const double ns = intervalSeconds * kNsPerSecond;
      if (ns >= 1.0 && ns < kNsLimit)
      {
        return HeikinAshiBarPolicy(std::chrono::nanoseconds(static_cast<int64_t>(ns)));
      }
    }

    std::ostringstream message;
    message << "interval_seconds must be finite and fit in positive int64 nanoseconds, got "
            << std::setprecision(std::numeric_limits<double>::max_digits10) << intervalSeconds;
    throw std::invalid_argument(message.str());
  }

  /// Returns interval in nanoseconds
  constexpr uint64_t param() const noexcept { return _interval.count(); }

  [[nodiscard]] bool shouldClose(const TradeEvent& trade, const Bar& bar) const noexcept
  {
    const auto tradeTs = fromUnixNs(trade.trade.exchangeTsNs);
    const auto alignedTradeTs = alignToInterval(tradeTs);
    // See TimeBarPolicy::shouldClose: only a *later* interval
    // closes the current bar. A `!=` comparison also closed on a late
    // (out-of-order) trade aligned to an earlier interval, prematurely
    // closing the live bar and opening a duplicate bucket for an interval
    // that had already been emitted.
    return alignedTradeTs > bar.startTime;
  }

  void update(const TradeEvent& trade, Bar& bar) noexcept
  {
    auto& state = _symbolState[trade.trade.symbol];

    // Update raw OHLC
    state.rawHigh = std::max(state.rawHigh, trade.trade.price);
    state.rawLow = std::min(state.rawLow, trade.trade.price);
    state.rawClose = trade.trade.price;

    // Update volume/trade count in bar
    const auto notional = trade.trade.quantity * trade.trade.price;
    bar.volume += notional;
    bar.tradeCount += Quantity::fromRaw(1);

    if (trade.trade.isBuy)
    {
      bar.buyVolume += notional;
    }

    // Apply Heikin-Ashi transformation
    applyHeikinAshi(state, bar);
  }

  /// Forget every symbol's previous bar, so the next bar of each symbol is
  /// built as the first one. BarAggregator::start() calls this.
  void reset() noexcept { _symbolState.clear(); }

  void initBar(const TradeEvent& trade, Bar& bar) noexcept
  {
    auto& state = _symbolState[trade.trade.symbol];

    // Save current bar's HA values for next bar calculation BEFORE resetting
    // (if bar has valid data from previous session)
    if (bar.open.raw() != 0)
    {
      state.prevHaOpen = bar.open;
      state.prevHaClose = bar.close;
    }

    const auto ts = fromUnixNs(trade.trade.exchangeTsNs);
    const auto notional = trade.trade.quantity * trade.trade.price;

    // Store raw OHLC for this symbol
    state.rawOpen = trade.trade.price;
    state.rawHigh = trade.trade.price;
    state.rawLow = trade.trade.price;
    state.rawClose = trade.trade.price;

    // Initialize bar with raw values first
    bar.open = trade.trade.price;
    bar.high = trade.trade.price;
    bar.low = trade.trade.price;
    bar.close = trade.trade.price;
    bar.volume = notional;
    bar.buyVolume = trade.trade.isBuy ? notional : Volume{};
    bar.tradeCount = Quantity::fromRaw(1);
    bar.startTime = alignToInterval(ts);
    bar.endTime = bar.startTime + _interval;
    bar.reason = BarCloseReason::Threshold;

    // Apply Heikin-Ashi transformation
    applyHeikinAshi(state, bar);
  }

 private:
  /// Per-symbol state for Heikin-Ashi calculation
  struct SymbolHAState
  {
    // Raw OHLC for current bar (before HA transformation)
    Price rawOpen{};
    Price rawHigh{};
    Price rawLow{};
    Price rawClose{};

    // Previous bar's HA values for calculating current HA_Open
    Price prevHaOpen{};
    Price prevHaClose{};
  };

  void applyHeikinAshi(const SymbolHAState& state, Bar& bar) const noexcept
  {
    // HA_Close = (O + H + L + C) / 4
    const auto haClose = Price::fromRaw(
        (state.rawOpen.raw() + state.rawHigh.raw() + state.rawLow.raw() + state.rawClose.raw()) /
        4);

    // HA_Open = (prev_HA_Open + prev_HA_Close) / 2
    // For first bar, use (rawOpen + rawClose) / 2
    Price haOpen;
    if (state.prevHaOpen.raw() == 0 && state.prevHaClose.raw() == 0)
    {
      haOpen = Price::fromRaw((state.rawOpen.raw() + state.rawClose.raw()) / 2);
    }
    else
    {
      haOpen = Price::fromRaw((state.prevHaOpen.raw() + state.prevHaClose.raw()) / 2);
    }

    // HA_High = max(rawHigh, HA_Open, HA_Close)
    const auto haHigh = std::max({state.rawHigh, haOpen, haClose});

    // HA_Low = min(rawLow, HA_Open, HA_Close)
    const auto haLow = std::min({state.rawLow, haOpen, haClose});

    bar.open = haOpen;
    bar.high = haHigh;
    bar.low = haLow;
    bar.close = haClose;
  }

  TimePoint alignToInterval(TimePoint tp) const noexcept
  {
    return alignToUnixInterval(tp, _interval.count());
  }

  std::chrono::nanoseconds _interval;
  mutable SymbolStateMap<SymbolHAState> _symbolState;
};

static_assert(BarPolicy<HeikinAshiBarPolicy>, "HeikinAshiBarPolicy must satisfy BarPolicy concept");

}  // namespace lrvx
