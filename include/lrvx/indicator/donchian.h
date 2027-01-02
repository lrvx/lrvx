/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/indicator/highest.h"

#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

struct DonchianResult
{
  std::vector<double> upper;
  std::vector<double> middle;
  std::vector<double> lower;
};

namespace detail
{

// Donchian channel step: the highest high and the lowest low of the last
// `period` bars, the current one included, and the middle between them. O(1)
// amortized per step. All three lines are NaN until the window is full and
// while a NaN is in either of its series. A zero period never produces a
// value.
class DonchianKernel
{
 public:
  struct Out
  {
    double upper, middle, lower;
  };

  explicit DonchianKernel(size_t period) : _high(period), _low(period)
  {
  }

  LRVX_INDICATOR_STEP Out step(double high, double low)
  {
    const double upper = _high.step(high);
    const double lower = _low.step(low);
    if (std::isnan(upper) || std::isnan(lower))
    {
      return {std::nan(""), std::nan(""), std::nan("")};
    }
    return {upper, (upper + lower) / 2.0, lower};
  }

  void reset()
  {
    _high.reset();
    _low.reset();
  }

 private:
  RollingExtremeKernel<true> _high;
  RollingExtremeKernel<false> _low;
};

}  // namespace detail

class Donchian
{
 public:
  explicit Donchian(size_t period = 20)
      : _period(period), _kernel(period)
  {
  }

  // ── Streaming API ─────────────────────────────────────────────────
  void update(double high, double low)
  {
    _last = _kernel.step(high, low);
    ++_count;
  }
  double value() const noexcept { return _last.middle; }
  double upperValue() const noexcept { return _last.upper; }
  double middleValue() const noexcept { return _last.middle; }
  double lowerValue() const noexcept { return _last.lower; }
  bool ready() const noexcept { return std::isfinite(_last.middle); }
  void reset()
  {
    _kernel.reset();
    _last = {std::nan(""), std::nan(""), std::nan("")};
    _count = 0;
  }
  size_t count() const noexcept { return _count; }

  DonchianResult compute(std::span<const double> high, std::span<const double> low) const
  {
    const size_t n = high.size();
    DonchianResult result;
    result.upper.resize(n, std::nan(""));
    result.middle.resize(n, std::nan(""));
    result.lower.resize(n, std::nan(""));
    detail::DonchianKernel kernel(_period);
    for (size_t i = 0; i < n; ++i)
    {
      const auto o = kernel.step(high[i], low[i]);
      result.upper[i] = o.upper;
      result.middle[i] = o.middle;
      result.lower[i] = o.lower;
    }
    return result;
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;

  // streaming state
  detail::DonchianKernel _kernel;
  detail::DonchianKernel::Out _last{std::nan(""), std::nan(""), std::nan("")};
  size_t _count = 0;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::Donchian>);
