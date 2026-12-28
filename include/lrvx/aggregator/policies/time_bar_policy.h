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

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>

namespace lrvx
{

class TimeBarPolicy
{
 public:
  static constexpr BarType kBarType = BarType::Time;

  template <typename Rep, typename Period>
  explicit constexpr TimeBarPolicy(std::chrono::duration<Rep, Period> interval) noexcept
      : _interval(std::chrono::duration_cast<std::chrono::nanoseconds>(interval)),
        _farAheadLimit(std::max(_interval, kMinFarAheadLimit))
  {
  }

  // How far past the end of the open bar a trade may be before it is held
  // as a possible wrong timestamp (see isFarAhead). One hour, or the bar
  // interval if that is longer.
  static constexpr std::chrono::nanoseconds kMinFarAheadLimit = std::chrono::hours{1};

  // Sets that distance, for an aggregator built from this policy. A limit
  // below one nanosecond is taken as one nanosecond.
  constexpr void setFarAheadLimit(std::chrono::nanoseconds limit) noexcept
  {
    _farAheadLimit = std::max(limit, std::chrono::nanoseconds{1});
  }

  constexpr std::chrono::nanoseconds farAheadLimit() const noexcept { return _farAheadLimit; }

  // The interval for a caller of the library, in seconds. alignToUnixInterval()
  // divides by it in nanoseconds, so it must be at least one nanosecond after
  // the conversion. NaN and infinity are refused before it, because converting
  // them to nanoseconds is undefined.
  static TimeBarPolicy fromCallerSeconds(double intervalSeconds)
  {
    if (!std::isfinite(intervalSeconds))
    {
      throw std::invalid_argument(intervalMessage("must be finite", intervalSeconds));
    }
    // Converting to int64_t nanoseconds is undefined outside its range, so the
    // range is checked on the double first.
    constexpr double maxSeconds = static_cast<double>(std::numeric_limits<int64_t>::max()) / 1e9;
    if (intervalSeconds >= maxSeconds)
    {
      throw std::invalid_argument(intervalMessage("must be below 9.2e+09", intervalSeconds));
    }
    if (intervalSeconds <= 0.0)
    {
      throw std::invalid_argument(intervalMessage("must be at least 1e-09", intervalSeconds));
    }
    const TimeBarPolicy policy{std::chrono::duration<double>{intervalSeconds}};
    if (policy._interval.count() < 1)
    {
      throw std::invalid_argument(intervalMessage("must be at least 1e-09", intervalSeconds));
    }
    return policy;
  }

  /// Returns interval in nanoseconds
  constexpr uint64_t param() const noexcept { return _interval.count(); }

  [[nodiscard]] bool shouldClose(const TradeEvent& trade, const Bar& bar) const noexcept
  {
    const auto tradeTs = fromUnixNs(trade.trade.exchangeTsNs);
    const auto alignedTradeTs = alignToInterval(tradeTs);
    // Only a trade from a *later* interval closes the current bar. A `!=`
    // comparison also closed on a trade from an *earlier* interval (an
    // out-of-order / late-arriving trade, common when merging feeds from
    // multiple venues): that trade would prematurely close the current bar
    // one event early and then open a duplicate bucket for an interval
    // that had already closed, breaking monotonicity of bar.startTime for
    // any downstream consumer (BarSeries, BarMatrix). Such a trade is not a
    // close at all -- isLate() below says what happens to it instead.
    return alignedTradeTs > bar.startTime;
  }

  // A trade whose bucket precedes the live bar's belongs to an interval that
  // is closed and gone -- or, when the feed started mid-interval, never
  // existed. Folding it into the live bar made its price that bar's close,
  // and possibly its high or low, so the bar published for an interval
  // reported a price that never traded inside it and a trade count that
  // included a trade from another minute. The aggregators drop it and count
  // the drop (BarAggregator::lateTradeCount) rather than silently repairing
  // a bar with foreign data.
  //
  // This is about the *bucket*, not about arrival order: a trade that
  // arrives out of order but still lands in the live bucket is ordinary
  // data and is folded in like any other.
  [[nodiscard]] bool isLate(const TradeEvent& trade, const Bar& bar) const noexcept
  {
    return alignToInterval(fromUnixNs(trade.trade.exchangeTsNs)) < bar.startTime;
  }

  // A trade more than farAheadLimit() past the end of the open bar. One trade
  // with a wrong timestamp, a day ahead, would open a bar a day ahead, and
  // every trade after it would then be late and dropped: no bars for a day.
  // So the aggregators hold such a trade until the next one of its symbol
  // shows whether the market really moved there (see OpenBar::add).
  [[nodiscard]] bool isFarAhead(const TradeEvent& trade, const Bar& bar) const noexcept
  {
    const auto tradeTs = fromUnixNs(trade.trade.exchangeTsNs);
    return tradeTs > bar.endTime && tradeTs - bar.endTime > _farAheadLimit;
  }

  // The start of the interval that `trade` falls in.
  [[nodiscard]] TimePoint bucketOf(const TradeEvent& trade) const noexcept
  {
    return alignToInterval(fromUnixNs(trade.trade.exchangeTsNs));
  }

  void update(const TradeEvent& trade, Bar& bar) noexcept
  {
    // For time bars, endTime is fixed at startTime + interval, don't update it
    bar.high = std::max(bar.high, trade.trade.price);
    bar.low = std::min(bar.low, trade.trade.price);
    bar.close = trade.trade.price;

    const auto notional = trade.trade.quantity * trade.trade.price;
    bar.volume += notional;
    bar.tradeCount += Quantity::fromRaw(1);

    if (trade.trade.isBuy)
    {
      bar.buyVolume += notional;
    }
    // Note: we intentionally don't update endTime here; it's set by initBar
  }

  void initBar(const TradeEvent& trade, Bar& bar) noexcept
  {
    initBarFromTrade(trade, bar);
    bar.startTime = alignToInterval(bar.startTime);
    bar.endTime = bar.startTime + _interval;
  }

 private:
  static std::string intervalMessage(const char* rule, double intervalSeconds)
  {
    std::ostringstream message;
    message << "interval_seconds " << rule << ", got " << intervalSeconds;
    return message.str();
  }

  TimePoint alignToInterval(TimePoint tp) const noexcept
  {
    return alignToUnixInterval(tp, _interval.count());
  }

  std::chrono::nanoseconds _interval;
  std::chrono::nanoseconds _farAheadLimit;
};

static_assert(BarPolicy<TimeBarPolicy>, "TimeBarPolicy must satisfy BarPolicy concept");

}  // namespace lrvx
