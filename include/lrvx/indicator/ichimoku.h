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

struct IchimokuResult
{
  std::vector<double> tenkan;
  std::vector<double> kijun;
  std::vector<double> spanA;
  std::vector<double> spanB;
};

namespace detail
{

// The middle between the highest high and the lowest low of the last `period`
// bars. NaN until the window is full and while a NaN is in it.
class MiddleKernel
{
 public:
  explicit MiddleKernel(size_t period) : _high(period), _low(period) {}

  LRVX_INDICATOR_STEP double step(double high, double low)
  {
    const double hh = _high.step(high);
    const double ll = _low.step(low);
    return (hh + ll) / 2.0;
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

// Ichimoku step. Each line is the middle between the highest high and the
// lowest low of its window, the current bar included; span A is the mean of
// the first two. O(1) amortized per step.
//
// All four lines are NaN until the longest of the three windows is full and
// while a NaN is in that window, whatever order the periods have. The lines
// belong to the bar they are computed on: drawing the spans 26 bars ahead is
// left to the chart. A zero period never produces a value.
class IchimokuKernel
{
 public:
  struct Out
  {
    double tenkan, kijun, spanA, spanB;
  };

  IchimokuKernel(size_t tenkanPeriod, size_t kijunPeriod, size_t senkouBPeriod)
      : _tenkan(tenkanPeriod), _kijun(kijunPeriod), _senkouB(senkouBPeriod)
  {
  }

  LRVX_INDICATOR_STEP Out step(double high, double low)
  {
    const double tenkan = _tenkan.step(high, low);
    const double kijun = _kijun.step(high, low);
    const double spanB = _senkouB.step(high, low);
    // The longest window holds the two others, so it is the last to fill and
    // the last to lose a NaN.
    if (std::isnan(tenkan) || std::isnan(kijun) || std::isnan(spanB))
    {
      return {std::nan(""), std::nan(""), std::nan(""), std::nan("")};
    }
    return {tenkan, kijun, (tenkan + kijun) / 2.0, spanB};
  }

  void reset()
  {
    _tenkan.reset();
    _kijun.reset();
    _senkouB.reset();
  }

 private:
  MiddleKernel _tenkan;
  MiddleKernel _kijun;
  MiddleKernel _senkouB;
};

}  // namespace detail

class Ichimoku
{
 public:
  Ichimoku(size_t tenkanPeriod = 9, size_t kijunPeriod = 26, size_t senkouBPeriod = 52)
      : _tenkanPeriod(tenkanPeriod), _kijunPeriod(kijunPeriod), _senkouBPeriod(senkouBPeriod), _kernel(tenkanPeriod, kijunPeriod, senkouBPeriod)
  {
  }

  // ── Streaming API ─────────────────────────────────────────────────
  void update(double high, double low)
  {
    _last = _kernel.step(high, low);
    ++_count;
  }
  double value() const noexcept { return _last.spanB; }
  double tenkanValue() const noexcept { return _last.tenkan; }
  double kijunValue() const noexcept { return _last.kijun; }
  double spanAValue() const noexcept { return _last.spanA; }
  double spanBValue() const noexcept { return _last.spanB; }
  bool ready() const noexcept { return std::isfinite(_last.spanB); }
  void reset()
  {
    _kernel.reset();
    _last = {std::nan(""), std::nan(""), std::nan(""), std::nan("")};
    _count = 0;
  }
  size_t count() const noexcept { return _count; }

  IchimokuResult compute(std::span<const double> high, std::span<const double> low) const
  {
    const size_t n = high.size();
    IchimokuResult result;
    result.tenkan.resize(n, std::nan(""));
    result.kijun.resize(n, std::nan(""));
    result.spanA.resize(n, std::nan(""));
    result.spanB.resize(n, std::nan(""));
    detail::IchimokuKernel kernel(_tenkanPeriod, _kijunPeriod, _senkouBPeriod);
    for (size_t i = 0; i < n; ++i)
    {
      const auto o = kernel.step(high[i], low[i]);
      result.tenkan[i] = o.tenkan;
      result.kijun[i] = o.kijun;
      result.spanA[i] = o.spanA;
      result.spanB[i] = o.spanB;
    }
    return result;
  }

  size_t period() const noexcept { return _tenkanPeriod; }

 private:
  size_t _tenkanPeriod;
  size_t _kijunPeriod;
  size_t _senkouBPeriod;

  // streaming state
  detail::IchimokuKernel _kernel;
  detail::IchimokuKernel::Out _last{std::nan(""), std::nan(""), std::nan(""), std::nan("")};
  size_t _count = 0;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::Ichimoku>);
