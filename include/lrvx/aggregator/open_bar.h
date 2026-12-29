/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/aggregation_policy.h"
#include "lrvx/aggregator/bar.h"

#include <concepts>
#include <cstdint>
#include <optional>

namespace lrvx
{

// The trades the steps in OpenBar dropped, for the aggregator to expose.
struct DroppedTradeCounts
{
  // In an interval that is already gone (TimeBarPolicy::isLate).
  std::uint64_t late = 0;
  // Held as too far ahead, then shown to be a wrong timestamp by the next
  // trade (TimeBarPolicy::isFarAhead).
  std::uint64_t farAhead = 0;
};

// The policy can tell a trade that is far ahead of the open bar, and which
// interval a trade falls in. Only TimeBarPolicy has a clock that one wrong
// timestamp can push ahead.
template <typename T>
concept HoldsFarAheadTrades =
    requires(const T& policy, const TradeEvent& trade, const Bar& bar) {
      {
        policy.isFarAhead(trade, bar)
      } noexcept -> std::same_as<bool>;
      {
        policy.bucketOf(trade)
      } noexcept;
    };

// One symbol's open bar, and the steps that fold a trade into it. BarAggregator,
// MultiTimeframeAggregator, the batch functions of Python and the C layer, and
// the bars BacktestRunner builds from a recording all go through these steps,
// so the same trades give the same bars everywhere.
//
// For each trade, in order:
//   1. The first trade opens the bar.
//   2. A trade far ahead of the open bar (HoldsFarAheadTrades) is held, not
//      applied: it waits for the next trade. If that one is in an earlier
//      interval, the held trade had a wrong timestamp: it is dropped and
//      counted, and the next trade is handled as if it had never come. If not,
//      the market really was silent, and both are applied in order.
//   3. A trade in an interval that is already gone is dropped and counted
//      (DetectsLateTrades).
//   4. A trade the policy closes on publishes the bar and opens the next one,
//      or lets the policy do both (ClosesAndReopens).
//   5. Any other trade is folded into the bar.
//
// `emit(const Bar&, InstrumentType)` receives each closed bar. finish() applies
// a trade still held when the input ends or the aggregator stops.
class OpenBar
{
 public:
  bool isOpen() const noexcept { return _open; }
  Bar& bar() noexcept { return _bar; }
  const Bar& bar() const noexcept { return _bar; }
  InstrumentType instrument() const noexcept { return _instrument; }

  template <typename Policy, typename Emit>
  void add(Policy& policy, const TradeEvent& trade, DroppedTradeCounts& dropped, Emit&& emit)
  {
    if (!_open) [[unlikely]]
    {
      policy.initBar(trade, _bar);
      _instrument = trade.trade.instrument;
      _open = true;
      return;
    }

    if constexpr (HoldsFarAheadTrades<Policy>)
    {
      if (_held) [[unlikely]]
      {
        const TradeEvent held = *_held;
        _held.reset();
        if (policy.bucketOf(trade) < policy.bucketOf(held))
        {
          ++dropped.farAhead;
        }
        else
        {
          step(policy, held, dropped, emit);
          step(policy, trade, dropped, emit);
          return;
        }
      }
      if (policy.isFarAhead(trade, _bar)) [[unlikely]]
      {
        _held = trade;
        return;
      }
    }

    step(policy, trade, dropped, emit);
  }

  template <typename Policy, typename Emit>
  void finish(Policy& policy, DroppedTradeCounts& dropped, Emit&& emit)
  {
    if (_held)
    {
      const TradeEvent held = *_held;
      _held.reset();
      step(policy, held, dropped, emit);
    }
  }

  // Forgets the bar, after the owner has published it or decided not to.
  void reset() noexcept
  {
    _open = false;
    _held.reset();
  }

 private:
  template <typename Policy, typename Emit>
  void step(Policy& policy, const TradeEvent& trade, DroppedTradeCounts& dropped, Emit& emit)
  {
    if constexpr (DetectsLateTrades<Policy>)
    {
      // Dropped, not folded in: see TimeBarPolicy::isLate.
      if (policy.isLate(trade, _bar)) [[unlikely]]
      {
        ++dropped.late;
        return;
      }
    }

    if (policy.shouldClose(trade, _bar)) [[unlikely]]
    {
      if constexpr (ClosesAndReopens<Policy>)
      {
        // Renko is the one policy whose close is not "publish the bar as it
        // stands": the brick has to be finished at the boundary and the next
        // one opened there, and a single trade can span several bricks.
        const InstrumentType instrument = _instrument;
        policy.closeAndReopen(trade, _bar, [&](const Bar& bar)
                              { emit(bar, instrument); });
      }
      else
      {
        _bar.reason = BarCloseReason::Threshold;
        emit(static_cast<const Bar&>(_bar), _instrument);
        policy.initBar(trade, _bar);
      }
      _instrument = trade.trade.instrument;
      return;
    }

    policy.update(trade, _bar);
  }

  Bar _bar{};
  InstrumentType _instrument = InstrumentType::Spot;
  bool _open = false;
  std::optional<TradeEvent> _held;
};

}  // namespace lrvx
