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

#include <cstddef>
#include <cstdint>
#include <utility>

namespace lrvx
{

// Volume Profile aggregator for market analysis.
// Tracks volume distribution across price levels. Provides POC, Value Area, delta.
// There is no limit on the levels: ExpectedLevels is how many get their memory in
// advance.
template <size_t ExpectedLevels = 256>
class VolumeProfile
{
 public:
  static constexpr double kValueAreaPercent = 0.70;

  struct Level
  {
    Price price{};
    Volume volume{};
    Volume buyVolume{};

    Volume sellVolume() const noexcept
    {
      return Volume::fromRaw(volume.raw() - buyVolume.raw());
    }

    Volume delta() const noexcept
    {
      return Volume::fromRaw(buyVolume.raw() - sellVolume().raw());
    }
  };

  VolumeProfile() = default;

  void setTickSize(Price tickSize) noexcept { _tickSize = tickSize; }

  void addTrade(const TradeEvent& trade)
  {
    const auto notional = trade.trade.quantity * trade.trade.price;

    const auto quantizedPrice = quantize(trade.trade.price);
    Level& level = _levels.at(quantizedPrice);
    level.volume += notional;
    if (trade.trade.isBuy)
    {
      level.buyVolume += notional;
    }

    _totalVolume += notional;
  }

  [[nodiscard]] Price poc() const noexcept
  {
    const Level* level = _levels.heaviest(volumeOf);
    return level ? level->price : Price{};
  }

  [[nodiscard]] Price valueAreaHigh() const
  {
    auto [low, high] = calculateValueArea();
    return high;
  }

  [[nodiscard]] Price valueAreaLow() const
  {
    auto [low, high] = calculateValueArea();
    return low;
  }

  Volume totalVolume() const noexcept { return _totalVolume; }

  Volume totalDelta() const noexcept
  {
    int64_t delta = 0;
    for (const Level& level : _levels)
    {
      delta += level.delta().raw();
    }
    return Volume::fromRaw(delta);
  }

  size_t numLevels() const noexcept { return _levels.size(); }

  // In the order of the first trade at each price.
  const Level* level(size_t idx) const noexcept { return _levels.get(idx); }

  Volume volumeAt(Price price) const noexcept
  {
    const Level* level = _levels.find(quantize(price));
    return level ? level->volume : Volume{};
  }

  void clear() noexcept
  {
    _levels.clear();
    _totalVolume = Volume{};
  }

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

  std::pair<Price, Price> calculateValueArea() const
  {
    return _levels.valueArea(volumeOf, _totalVolume.raw(), kValueAreaPercent);
  }

  static int64_t volumeOf(const Level& level) noexcept { return level.volume.raw(); }

  PriceLevels<Level> _levels{ExpectedLevels};
  Volume _totalVolume{};
  Price _tickSize{Price::fromRaw(1)};
};

}  // namespace lrvx
