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
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace lrvx
{

// Market Profile (TPO - Time Price Opportunity) aggregator.
// Tracks price activity across time periods, building a distribution profile.
// Each time period (typically 30 min) gets a letter (A, B, C...).
// Useful for identifying value areas, single prints, poor highs/lows.
// There is no limit on the levels or the periods: ExpectedLevels is how many
// levels get their memory in advance, and a period from ExpectedPeriods on costs
// each of its levels four more bytes.
template <size_t ExpectedLevels = 256, size_t ExpectedPeriods = 26>
class MarketProfile
{
 public:
  struct Level
  {
    Price price{};
    std::bitset<ExpectedPeriods> tpos;  // Which periods traded at this price
    std::vector<uint32_t> laterTpos;    // The same from period ExpectedPeriods on, sorted
    uint32_t tpoCount = 0;              // Number of periods with activity

    bool hasPeriod(size_t period) const noexcept
    {
      return period < ExpectedPeriods ? tpos.test(period)
                                      : std::ranges::binary_search(laterTpos, period);
    }

    bool isSinglePrint() const noexcept { return tpoCount == 1; }
  };

  MarketProfile() = default;

  void setTickSize(Price tickSize) noexcept { _tickSize = tickSize; }

  void setPeriodDuration(std::chrono::minutes duration) noexcept
  {
    _periodDurationNs = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  }

  // Trades before the start are not a part of the session. Zero, the default,
  // is no start: period A is then the one with the first trade in it, counted
  // from the epoch, and takes the trades that are earlier still.
  void setSessionStart(uint64_t sessionStartNs) noexcept
  {
    _hasStart = sessionStartNs != 0;
    if (_hasStart)
    {
      _firstPeriodNs = static_cast<int64_t>(sessionStartNs);
    }
  }

  void addTrade(const TradeEvent& trade)
  {
    const int64_t tradeNs = trade.trade.exchangeTsNs.raw();
    if (_hasStart && tradeNs < _firstPeriodNs)
    {
      return;
    }
    const size_t period = calculatePeriod(tradeNs);

    Level& level = _levels.at(quantize(trade.trade.price));
    if (!level.hasPeriod(period))
    {
      if (period < ExpectedPeriods)
      {
        level.tpos.set(period);
      }
      else
      {
        auto& later = level.laterTpos;
        later.insert(std::ranges::upper_bound(later, period), static_cast<uint32_t>(period));
      }
      ++level.tpoCount;
    }

    _currentPeriod = std::max(_currentPeriod, period);
  }

  // Point of Control - price with most TPOs
  Price poc() const noexcept
  {
    const Level* level = _levels.heaviest(&Level::tpoCount);
    return level ? level->price : Price{};
  }

  // Value Area High - upper bound of 70% TPO concentration
  Price valueAreaHigh() const
  {
    auto [low, high] = calculateValueArea();
    return high;
  }

  // Value Area Low - lower bound of 70% TPO concentration
  Price valueAreaLow() const
  {
    auto [low, high] = calculateValueArea();
    return low;
  }

  // Initial Balance High - high of first two periods (A+B)
  Price initialBalanceHigh() const noexcept
  {
    for (size_t rank = _levels.size(); rank > 0; --rank)
    {
      if (inInitialBalance(_levels.byPrice(rank - 1)))
      {
        return _levels.byPrice(rank - 1).price;
      }
    }
    return Price{};
  }

  // Initial Balance Low - low of first two periods (A+B)
  Price initialBalanceLow() const noexcept
  {
    for (size_t rank = 0; rank < _levels.size(); ++rank)
    {
      if (inInitialBalance(_levels.byPrice(rank)))
      {
        return _levels.byPrice(rank).price;
      }
    }
    return Price{};
  }

  Price highPrice() const noexcept
  {
    return _levels.empty() ? Price{} : _levels.byPrice(_levels.size() - 1).price;
  }
  Price lowPrice() const noexcept
  {
    return _levels.empty() ? Price{} : _levels.byPrice(0).price;
  }

  size_t numLevels() const noexcept { return _levels.size(); }
  size_t currentPeriod() const noexcept { return _currentPeriod; }

  // In the order of the first trade at each price.
  const Level* level(size_t idx) const noexcept { return _levels.get(idx); }

  const Level* levelAt(Price price) const noexcept { return _levels.find(quantize(price)); }

  // Find single prints (potential support/resistance): how many, and their prices
  std::pair<size_t, std::vector<Price>> singlePrints() const
  {
    std::vector<Price> result;
    for (const Level& level : _levels)
    {
      if (level.isSinglePrint())
      {
        result.push_back(level.price);
      }
    }
    return {result.size(), std::move(result)};
  }

  // Check if price is a poor high (single TPO at extreme)
  bool isPoorHigh() const noexcept
  {
    return !_levels.empty() && _levels.byPrice(_levels.size() - 1).isSinglePrint();
  }

  // Check if price is a poor low (single TPO at extreme)
  bool isPoorLow() const noexcept
  {
    return !_levels.empty() && _levels.byPrice(0).isSinglePrint();
  }

  // Get TPO count at a specific price
  uint32_t tpoCountAt(Price price) const noexcept
  {
    const auto* lvl = levelAt(price);
    return lvl ? lvl->tpoCount : 0;
  }

  // Get letter for period (A=0, B=1, etc., after Z come a to z)
  static char periodLetter(size_t period) noexcept
  {
    return period < 26   ? static_cast<char>('A' + period)
           : period < 52 ? static_cast<char>('a' + (period - 26))
                         : '?';
  }

  void clear() noexcept
  {
    _levels.clear();
    _currentPeriod = 0;
  }

 private:
  size_t calculatePeriod(int64_t tradeNs) noexcept
  {
    if (_periodDurationNs == 0)
    {
      return 0;
    }
    if (!_hasStart && _levels.empty())
    {
      _firstPeriodNs = tradeNs - tradeNs % _periodDurationNs;
    }
    if (tradeNs < _firstPeriodNs)
    {
      return 0;
    }
    // Unsigned: the two may be further apart than an int64_t holds.
    const uint64_t sinceStart =
        static_cast<uint64_t>(tradeNs) - static_cast<uint64_t>(_firstPeriodNs);
    return static_cast<size_t>(sinceStart / static_cast<uint64_t>(_periodDurationNs));
  }

  static bool inInitialBalance(const Level& level) noexcept
  {
    return level.hasPeriod(0) || level.hasPeriod(1);
  }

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
    int64_t tpos = 0;
    for (const Level& level : _levels)
    {
      tpos += level.tpoCount;
    }
    return _levels.valueArea([](const Level& level)
                             { return level.tpoCount; }, tpos, 0.70);
  }

  PriceLevels<Level> _levels{ExpectedLevels};
  size_t _currentPeriod = 0;
  Price _tickSize{Price::fromRaw(1)};
  int64_t _periodDurationNs = 30LL * 60 * 1'000'000'000;  // 30 min default
  int64_t _firstPeriodNs = 0;                             // Where period A starts
  bool _hasStart = false;                                 // Whether the caller set it
};

}  // namespace lrvx
