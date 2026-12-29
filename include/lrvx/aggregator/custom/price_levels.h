/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace lrvx
{

// The levels of a profile or a footprint, one per price, as many as there are
// prices. `Level` has a member `price`. The levels keep the order they came in,
// and an index beside them keeps the order by price.
template <typename Level>
class PriceLevels
{
 public:
  // Up to `expected` levels nothing is allocated and no level moves. A new
  // level past them ends the pointers to the others.
  explicit PriceLevels(size_t expected)
  {
    _levels.reserve(expected);
    _byPrice.reserve(expected);
  }

  // A copy has as much memory in advance as the original.
  PriceLevels(const PriceLevels& other) : PriceLevels(other._levels.capacity())
  {
    *this = other;
  }
  PriceLevels(PriceLevels&&) noexcept = default;
  PriceLevels& operator=(const PriceLevels&) = default;
  PriceLevels& operator=(PriceLevels&&) noexcept = default;
  ~PriceLevels() = default;

  // A price without a level gets a new one.
  Level& at(Price price)
  {
    // Trades come in runs at one price.
    if (_last < _levels.size() && _levels[_last].price == price)
    {
      return _levels[_last];
    }
    const auto it = lowerBound(price);
    if (it != _byPrice.end() && _levels[*it].price == price)
    {
      _last = *it;
      return _levels[_last];
    }
    // The index gets its memory first: whichever allocation fails, every level
    // is still in the index and nothing else is.
    const auto rank = it - _byPrice.begin();
    if (_byPrice.size() == _byPrice.capacity())
    {
      _byPrice.reserve(std::max<size_t>(8, 2 * _byPrice.size()));
    }
    Level& level = _levels.emplace_back();
    level.price = price;
    _last = static_cast<uint32_t>(_levels.size() - 1);
    _byPrice.insert(_byPrice.begin() + rank, _last);
    return level;
  }

  const Level* find(Price price) const noexcept
  {
    const auto it = lowerBound(price);
    return it != _byPrice.end() && _levels[*it].price == price ? &_levels[*it] : nullptr;
  }

  // In the order they came in.
  const Level* get(size_t idx) const noexcept { return idx < size() ? &_levels[idx] : nullptr; }
  auto begin() const noexcept { return _levels.begin(); }
  auto end() const noexcept { return _levels.end(); }

  // The level with `rank` levels below it.
  const Level& byPrice(size_t rank) const noexcept { return _levels[_byPrice[rank]]; }

  // The first of the levels where `weight` is the largest, null without levels.
  template <typename Weight>
  const Level* heaviest(Weight weight) const noexcept
  {
    const auto it = std::ranges::max_element(_levels, {}, weight);
    return it != _levels.end() ? &*it : nullptr;
  }

  // The range of prices around the heaviest level that holds at least `share`
  // of `total`: it grows by the heavier of the two levels next to it.
  template <typename Weight>
  std::pair<Price, Price> valueArea(Weight weight, int64_t total, double share) const noexcept
  {
    const Level* poc = heaviest(weight);
    if (!poc)
    {
      return {};
    }
    const auto at = [&](size_t rank)
    { return static_cast<int64_t>(weight(byPrice(rank))); };
    const auto target = static_cast<int64_t>(std::ceil(static_cast<double>(total) * share));
    size_t low = static_cast<size_t>(lowerBound(poc->price) - _byPrice.begin());
    size_t high = low;
    int64_t inside = at(low);
    while (inside < target && (low > 0 || high + 1 < size()))
    {
      const bool down = high + 1 == size() || (low > 0 && at(low - 1) >= at(high + 1));
      inside += down ? at(--low) : at(++high);
    }
    return {byPrice(low).price, byPrice(high).price};
  }

  size_t size() const noexcept { return _levels.size(); }
  bool empty() const noexcept { return _levels.empty(); }

  void clear() noexcept
  {
    _levels.clear();
    _byPrice.clear();
  }

 private:
  std::vector<uint32_t>::const_iterator lowerBound(Price price) const noexcept
  {
    return std::ranges::lower_bound(_byPrice, price.raw(), {}, [this](uint32_t idx)
                                    { return _levels[idx].price.raw(); });
  }

  std::vector<Level> _levels;
  std::vector<uint32_t> _byPrice;
  uint32_t _last{0};
};

}  // namespace lrvx
