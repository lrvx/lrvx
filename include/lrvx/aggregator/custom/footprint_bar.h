/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/custom/price_levels.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/common.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace lrvx
{

// Footprint bar for order flow analysis.
// Tracks bid/ask volume at each price level within a bar. There is no limit on
// the levels: ExpectedLevels is how many get their memory in advance.
template <size_t ExpectedLevels = 64>
class FootprintBar
{
 public:
  struct Level
  {
    Price price{};
    Quantity bidVolume{};  // Sell market orders hitting bids (aggressive sellers)
    Quantity askVolume{};  // Buy market orders hitting asks (aggressive buyers)

    Quantity totalVolume() const noexcept
    {
      return Quantity::fromRaw(bidVolume.raw() + askVolume.raw());
    }

    Quantity delta() const noexcept
    {
      return Quantity::fromRaw(askVolume.raw() - bidVolume.raw());
    }

    double imbalanceRatio() const noexcept
    {
      const auto total = totalVolume().raw();
      if (total == 0)
      {
        return 0.0;
      }
      return static_cast<double>(askVolume.raw()) / static_cast<double>(total);
    }
  };

  FootprintBar() = default;

  void setTickSize(Price tickSize) noexcept { _tickSize = tickSize; }

  void addTrade(const TradeEvent& trade)
  {
    const auto quantizedPrice = quantize(trade.trade.price);
    Level& level = _levels.at(quantizedPrice);
    if (trade.trade.isBuy)
    {
      // Buy = aggressive buyer lifting ask
      level.askVolume += trade.trade.quantity;
    }
    else
    {
      // Sell = aggressive seller hitting bid
      level.bidVolume += trade.trade.quantity;
    }
  }

  Quantity totalDelta() const noexcept
  {
    int64_t delta = 0;
    for (const Level& level : _levels)
    {
      delta += level.delta().raw();
    }
    return Quantity::fromRaw(delta);
  }

  Quantity totalVolume() const noexcept
  {
    int64_t vol = 0;
    for (const Level& level : _levels)
    {
      vol += level.totalVolume().raw();
    }
    return Quantity::fromRaw(vol);
  }

  size_t numLevels() const noexcept { return _levels.size(); }

  // In the order of the first trade at each price.
  const Level* level(size_t idx) const noexcept { return _levels.get(idx); }

  const Level* levelAt(Price price) const noexcept { return _levels.find(quantize(price)); }

  Price highestBuyingPressure() const noexcept
  {
    const Level* best = _levels.heaviest([](const Level& level)
                                         { return level.askVolume.raw(); });
    return best ? best->price : Price{};
  }

  Price highestSellingPressure() const noexcept
  {
    const Level* best = _levels.heaviest([](const Level& level)
                                         { return level.bidVolume.raw(); });
    return best ? best->price : Price{};
  }

  // The price where the heavier side has the largest share of the volume, if that
  // share is at least the threshold, or an empty Price. Equal sides never count.
  Price strongestImbalance(double threshold = 0.7) const noexcept
  {
    Price result{};
    double maxShare = 0.5;

    for (const Level& lvl : _levels)
    {
      const auto total = lvl.totalVolume().raw();
      if (total == 0)
      {
        continue;
      }

      const auto heavier = std::max(lvl.askVolume.raw(), lvl.bidVolume.raw());
      const double share = static_cast<double>(heavier) / static_cast<double>(total);
      if (share > maxShare && share >= threshold)
      {
        maxShare = share;
        result = lvl.price;
      }
    }
    return result;
  }

  void clear() noexcept { _levels.clear(); }

 private:
  Price quantize(Price price) const noexcept
  {
    if (_tickSize.raw() == 0)
    {
      return price;
    }
    const auto ticks = price.raw() / _tickSize.raw();
    return Price::fromRaw(ticks * _tickSize.raw());
  }

  PriceLevels<Level> _levels{ExpectedLevels};
  Price _tickSize{Price::fromRaw(1)};
};

}  // namespace lrvx
