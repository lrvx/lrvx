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
#include "lrvx/util/base/scale_check.h"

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
    return static_cast<uint64_t>(roundDoubleToI64(_bps * 100.0));
  }

  [[nodiscard]] bool shouldClose(const TradeEvent& trade, const Bar& bar) const noexcept
  {
    if (bar.open.raw() <= 0)
    {
      return false;
    }
    // Looks at the bar's own range, as RangeBarPolicy does: the trade that
    // reaches the threshold is already in the bar, and this one opens the next.
    const auto range = static_cast<uint64_t>(bar.high.raw()) - static_cast<uint64_t>(bar.low.raw());
    const auto hundredths = param();
    if (_bps != static_cast<double>(hundredths) / 100.0)
    {
      // Preserve thresholds finer than the bar parameter can encode.
      return static_cast<double>(range) * 1e4 >= _bps * static_cast<double>(bar.open.raw());
    }

    // One hundredth of a basis point is one part per million. Compare the
    // full products so neither overflow nor rounding can lose an exact hit.
    uint64_t rangeHi, rangeLo, thresholdHi, thresholdLo;
    detail::umul64(range, 1'000'000, rangeHi, rangeLo);
    detail::umul64(bar.open.raw(), hundredths, thresholdHi, thresholdLo);
    return rangeHi == thresholdHi ? rangeLo >= thresholdLo : rangeHi > thresholdHi;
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
