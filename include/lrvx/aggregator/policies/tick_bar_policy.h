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

#include <stdexcept>

namespace lrvx
{

class TickBarPolicy
{
 public:
  static constexpr BarType kBarType = BarType::Tick;

  explicit constexpr TickBarPolicy(uint32_t tickCount) noexcept
      : _tickCount(tickCount)
  {
  }

  // The same for a count that comes from a caller of the library, which must be
  // at least one: with zero, shouldClose() holds on every trade.
  static TickBarPolicy fromCaller(uint32_t tickCount)
  {
    if (tickCount == 0)
    {
      throw std::invalid_argument("tick_count must be at least 1, got 0");
    }
    return TickBarPolicy(tickCount);
  }

  constexpr uint64_t param() const noexcept
  {
    return _tickCount;
  }

  [[nodiscard]] bool shouldClose(const TradeEvent& /*trade*/, const Bar& bar) const noexcept
  {
    // Close when we've accumulated enough trades
    return bar.tradeCount.raw() >= static_cast<int64_t>(_tickCount);
  }

  void update(const TradeEvent& trade, Bar& bar) noexcept
  {
    updateOHLCV(trade, bar);
  }

  void initBar(const TradeEvent& trade, Bar& bar) noexcept
  {
    initBarFromTrade(trade, bar);
  }

 private:
  uint32_t _tickCount;
};

static_assert(BarPolicy<TickBarPolicy>, "TickBarPolicy must satisfy BarPolicy concept");

}  // namespace lrvx
