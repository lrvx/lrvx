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
#include "lrvx/indicator/streaming.h"

#include <algorithm>
#include <cassert>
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

// Ichimoku Kinko Hyo (Tenkan-sen, Kijun-sen, Senkou Span A, Senkou Span B).
// Each midpoint is (highest high + lowest low) / 2 over its rolling window,
// tracked in O(1) amortized time via RollingExtremeKernel with no allocations
// after construction.
//
// No forward cloud shift and no Chikou span: all four lines are emitted on
// the bar where they are known, become ready together once the longest window
// is full, and output NaN while a NaN sits in the longest window.
class IchimokuKernel
{
 public:
  struct Out
  {
    double tenkan, kijun, spanA, spanB;
  };

  IchimokuKernel(size_t tenkanPeriod, size_t kijunPeriod, size_t senkouBPeriod)
      : _tenkanHigh(tenkanPeriod),
        _tenkanLow(tenkanPeriod),
        _kijunHigh(kijunPeriod),
        _kijunLow(kijunPeriod),
        _senkouBHigh(senkouBPeriod),
        _senkouBLow(senkouBPeriod)
  {
  }

  LRVX_INDICATOR_STEP Out step(double high, double low)
  {
    const double th = _tenkanHigh.step(high);
    const double tl = _tenkanLow.step(low);
    const double kh = _kijunHigh.step(high);
    const double kl = _kijunLow.step(low);
    const double sh = _senkouBHigh.step(high);
    const double sl = _senkouBLow.step(low);

    if (std::isnan(th) || std::isnan(tl) || std::isnan(kh) || std::isnan(kl) ||
        std::isnan(sh) || std::isnan(sl))
    {
      return {std::nan(""), std::nan(""), std::nan(""), std::nan("")};
    }

    const double tenkan = (th + tl) * 0.5;
    const double kijun = (kh + kl) * 0.5;
    const double spanA = (tenkan + kijun) * 0.5;
    const double spanB = (sh + sl) * 0.5;
    return {tenkan, kijun, spanA, spanB};
  }

  void reset()
  {
    _tenkanHigh.reset();
    _tenkanLow.reset();
    _kijunHigh.reset();
    _kijunLow.reset();
    _senkouBHigh.reset();
    _senkouBLow.reset();
  }

 private:
  RollingExtremeKernel<true> _tenkanHigh;
  RollingExtremeKernel<false> _tenkanLow;
  RollingExtremeKernel<true> _kijunHigh;
  RollingExtremeKernel<false> _kijunLow;
  RollingExtremeKernel<true> _senkouBHigh;
  RollingExtremeKernel<false> _senkouBLow;
};

}  // namespace detail

class Ichimoku
{
 public:
  Ichimoku(size_t tenkanPeriod = 9, size_t kijunPeriod = 26, size_t senkouBPeriod = 52)
      : _tenkanPeriod(tenkanPeriod),
        _kijunPeriod(kijunPeriod),
        _senkouBPeriod(senkouBPeriod),
        _kernel(tenkanPeriod, kijunPeriod, senkouBPeriod)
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
  bool ready() const noexcept
  {
    return std::isfinite(_last.tenkan) && std::isfinite(_last.kijun) &&
           std::isfinite(_last.spanA) && std::isfinite(_last.spanB);
  }
  void reset()
  {
    _kernel.reset();
    _last = {std::nan(""), std::nan(""), std::nan(""), std::nan("")};
    _count = 0;
  }
  size_t count() const noexcept { return _count; }

  IchimokuResult compute(std::span<const double> high, std::span<const double> low) const
  {
    assert(low.size() >= high.size());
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

  size_t period() const noexcept { return std::max({_tenkanPeriod, _kijunPeriod, _senkouBPeriod}); }
  size_t tenkanPeriod() const noexcept { return _tenkanPeriod; }
  size_t kijunPeriod() const noexcept { return _kijunPeriod; }
  size_t senkouBPeriod() const noexcept { return _senkouBPeriod; }

 private:
  size_t _tenkanPeriod;
  size_t _kijunPeriod;
  size_t _senkouBPeriod;

  detail::IchimokuKernel _kernel;
  detail::IchimokuKernel::Out _last{std::nan(""), std::nan(""), std::nan(""), std::nan("")};
  size_t _count = 0;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::Ichimoku>);
