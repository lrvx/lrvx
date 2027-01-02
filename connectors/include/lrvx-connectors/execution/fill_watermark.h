/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/common.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace lrvx
{

// Per-order cumulative fill watermark, shared by the connectors. `Key` names the
// order the venue counts: the engine's id where one id is one order at the venue,
// the venue's own id where a modify makes a new order under the same engine id,
// whose total starts at zero again.
//
// Venues report a fill in two incompatible shapes, and some report both for
// the same execution: a cumulative total for the order (Bybit cumExecQty,
// Bitget accBaseVolume) and the size of the single execution (Bybit execQty,
// Bitget baseVolume). What the engine acts on is the delta -- OrderEvent's
// fillQty is what PositionTracker moves a position by -- and a delta published
// twice moves it twice.
//
// Expressing every report as a cumulative total (`addExecution` makes one of
// single executions) and publishing only what it adds answers both at once:
// whichever channel reports an execution first advances the watermark and
// publishes the increment, and anything that repeats that execution (Bybit's
// other private topic, a snapshot re-pushed after a private resubscribe) adds
// nothing and publishes nothing.
//
// An entry deliberately outlives its order's terminal status, because the
// duplicate of the last fill arrives after it; entries are evicted in
// completion order once `historySize` orders have completed, which bounds the
// map without giving up that window.
//
// Not thread-safe by design: a connector touches it only from its own stream
// callback.
template <typename Key>
class BasicFillWatermark
{
 public:
  explicit BasicFillWatermark(size_t historySize = 4096) : _historySize(historySize) {}

  // Quantity already published for this order; zero if the order is unknown.
  Quantity reported(const Key& id) const
  {
    auto it = _entries.find(id);
    return (it != _entries.end()) ? it->second.cumulative : Quantity{};
  }

  // Advances the watermark to `cumulative` and returns what that adds. A zero
  // return means the report brought no new quantity and must not reach the bus
  // as a fill.
  Quantity advance(const Key& id, Quantity cumulative) { return advance(id, cumulative, Price{}); }

  // The same for a report that names the price of what it adds.
  Quantity advance(const Key& id, Quantity cumulative, Price price)
  {
    auto& entry = _entries[id];
    const int64_t increment = cumulative.raw() - entry.cumulative.raw();
    if (increment <= 0)
    {
      return Quantity{};
    }
    entry.cumulative = cumulative;
    entry.notional += Quantity::fromRaw(increment) * price;
    return Quantity::fromRaw(increment);
  }

  struct Increment
  {
    Quantity quantity{};
    Price price{};
  };

  // The same for a report that gives the average price of the whole order (Bybit
  // avgPrice). What is new is priced so that everything published averages
  // `average`: 1 at 100, then a total of 2 at 105, adds 1 at 110. The average
  // itself is the price when nothing was published before, or when the rest
  // would come out at zero or less.
  Increment advanceToAverage(const Key& id, Quantity cumulative, Price average)
  {
    auto& entry = _entries[id];
    const Quantity increment = Quantity::fromRaw(cumulative.raw() - entry.cumulative.raw());
    if (increment.raw() <= 0)
    {
      return {};
    }
    Price price = average;
    if (!entry.cumulative.isZero())
    {
      const Price rest = (cumulative * average - entry.notional) / increment;
      if (rest.raw() > 0)
      {
        price = rest;
      }
    }
    return {advance(id, cumulative, price), price};
  }

  // What the executions of the order add up to with this one, each counted once
  // by the venue's id. While they all have one, that is never more than the
  // order's true total and can go to `advance` next to totals from another
  // channel. One without an id cannot be told from a repeat and always counts.
  Quantity addExecution(const Key& id, std::string_view executionId, Quantity quantity,
                        double coinFee = 0.0)
  {
    auto& entry = _entries[id];
    if (executionId.empty() || entry.executions.emplace(executionId).second)
    {
      entry.executed += quantity;
      entry.executedFee += coinFee;
    }
    return entry.executed;
  }

  // What the fees of those executions add up to.
  double executedFee(const Key& id) const
  {
    auto it = _entries.find(id);
    return it != _entries.end() ? it->second.executedFee : 0.0;
  }

  // The fee the venue has kept of the coin itself, for the order as a whole.
  // Returns what `cumulative` adds to the fee already published. All fees of an
  // order have one sign, so the larger of two totals is the one that knows more.
  // Two channels can round the same total apart by 1e-8, which is no news when
  // there is no fill to go out with it.
  Quantity advanceFee(const Key& id, double cumulative, bool hasFill)
  {
    const int64_t total = Quantity::fromDouble(cumulative).raw();
    if (total == 0)
    {
      return Quantity{};
    }
    auto& published = _entries[id].fee;
    if (std::abs(total) - std::abs(published.raw()) <= (hasFill ? 0 : 1))
    {
      return Quantity{};
    }
    const Quantity added = Quantity::fromRaw(total - published.raw());
    published = Quantity::fromRaw(total);
    return added;
  }

  // The venue has ended the order as filled at this total, and what brings it
  // there has yet to come.
  void expectTotal(const Key& id, Quantity total) { _entries[id].expected = total; }

  bool reachedExpectedTotal(const Key& id) const
  {
    auto it = _entries.find(id);
    return it != _entries.end() && !it->second.expected.isZero() &&
           it->second.cumulative >= it->second.expected;
  }

  // Marks the order terminal, making its entry eligible for eviction. Safe to
  // call more than once; only the first call queues the order and returns true.
  bool complete(const Key& id)
  {
    auto& entry = _entries[id];
    if (entry.completed)
    {
      return false;
    }
    entry.completed = true;
    _completed.push_back(id);
    while (_completed.size() > _historySize)
    {
      _entries.erase(_completed.front());
      _completed.pop_front();
    }
    return true;
  }

 private:
  struct Entry
  {
    Quantity cumulative{};
    Volume notional{};    // of what was published with a price
    Quantity executed{};  // the sum of `executions`
    Quantity expected{};
    Quantity fee{};  // published, in the coin itself
    double executedFee{0.0};
    std::unordered_set<std::string> executions;
    bool completed{false};
  };

  size_t _historySize;
  std::unordered_map<Key, Entry> _entries;
  std::deque<Key> _completed;
};

using FillWatermark = BasicFillWatermark<OrderId>;

}  // namespace lrvx
