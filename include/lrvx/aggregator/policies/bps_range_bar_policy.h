/*
 * lrvx Engine — local extension for lrvx-h6 project.
 *
 * BpsRangeBarPolicy: closes a bar when (high - low) / open >= bps_threshold.
 *
 * Same as RangeBarPolicy but the threshold is RELATIVE (basis points of bar
 * open), so it works uniformly across symbols of any nominal price.
 */

#pragma once

#include "lrvx/aggregator/aggregation_policy.h"

namespace lrvx
{

class BpsRangeBarPolicy
{
 public:
  static constexpr BarType kBarType = BarType::BpsRange;

  // bpsThreshold = e.g. 20 means "close when (high - low) / open >= 20bps"
  explicit constexpr BpsRangeBarPolicy(double bpsThreshold) noexcept
      : _bps(bpsThreshold)
  {
  }

  constexpr uint64_t param() const noexcept
  {
    // Encode bps × 100 to keep an int representation if anyone reads it back
    return static_cast<uint64_t>(_bps * 100.0);
  }

  [[nodiscard]] bool shouldClose(const TradeEvent& trade, const Bar& bar) const noexcept
  {
    if (bar.open.raw() <= 0)
    {
      return false;
    }
    // Looks at the bar's own range, as RangeBarPolicy does: the trade that
    // reaches the threshold is already in the bar, and this one opens the next.
    //
    // range / open >= bps / 1e4 without the division, whose rounding misses a
    // threshold that is reached exactly (3 bps, for example).
    const double range = static_cast<double>(bar.high.raw() - bar.low.raw());
    const double openD = static_cast<double>(bar.open.raw());
    return range * 1e4 >= _bps * openD;
  }

  void update(const TradeEvent& trade, Bar& bar) noexcept
  {
    updateOHLCV(trade, bar);
  }

  void initBar(const TradeEvent& trade, Bar& bar) noexcept
  {
    initBarFromTrade(trade, bar);
  }

  double bps() const noexcept { return _bps; }

 private:
  double _bps;
};

static_assert(BarPolicy<BpsRangeBarPolicy>, "BpsRangeBarPolicy must satisfy BarPolicy concept");

}  // namespace lrvx
