/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/indicator/atr.h"
#include "lrvx/indicator/ema.h"

#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

struct KeltnerResult
{
  std::vector<double> upper;
  std::vector<double> middle;
  std::vector<double> lower;
};

namespace detail
{

// Keltner channel step: an EMA of the close, and the ATR times `multiplier`
// on both sides of it. O(1) per step.
//
// All three lines are NaN until both the EMA and the ATR have a value. A NaN
// does what it does in those two: during their warm-up it starts it again, and
// after that the EMA and the ATR repeat their last value. A zero period never
// produces a value.
class KeltnerKernel
{
 public:
  struct Out
  {
    double upper, middle, lower;
  };

  KeltnerKernel(size_t period, size_t atrPeriod, double multiplier)
      : _multiplier(multiplier), _ema(EMA(period).kernel()), _atr(atrPeriod)
  {
  }

  LRVX_INDICATOR_STEP Out step(double high, double low, double close)
  {
    const double middle = _ema.step(close);
    const double atr = _atr.step(high, low, close);
    if (std::isnan(middle) || std::isnan(atr))
    {
      return {std::nan(""), std::nan(""), std::nan("")};
    }
    const double width = _multiplier * atr;
    return {middle + width, middle, middle - width};
  }

  void reset()
  {
    _ema.reset();
    _atr.reset();
  }

 private:
  double _multiplier;
  ExpSmoothingKernel _ema;
  AtrKernel _atr;
};

}  // namespace detail

class Keltner
{
 public:
  Keltner(size_t period = 20, size_t atrPeriod = 10, double multiplier = 2.0)
      : _period(period), _atrPeriod(atrPeriod), _multiplier(multiplier), _kernel(period, atrPeriod, multiplier)
  {
  }

  // ── Streaming API ─────────────────────────────────────────────────
  void update(double high, double low, double close)
  {
    _last = _kernel.step(high, low, close);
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

  KeltnerResult compute(std::span<const double> high, std::span<const double> low,
                        std::span<const double> close) const
  {
    const size_t n = high.size();
    KeltnerResult result;
    result.upper.resize(n, std::nan(""));
    result.middle.resize(n, std::nan(""));
    result.lower.resize(n, std::nan(""));
    detail::KeltnerKernel kernel(_period, _atrPeriod, _multiplier);
    for (size_t i = 0; i < n; ++i)
    {
      const auto o = kernel.step(high[i], low[i], close[i]);
      result.upper[i] = o.upper;
      result.middle[i] = o.middle;
      result.lower[i] = o.lower;
    }
    return result;
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
  size_t _atrPeriod;
  double _multiplier;

  // streaming state
  detail::KeltnerKernel _kernel;
  detail::KeltnerKernel::Out _last{std::nan(""), std::nan(""), std::nan("")};
  size_t _count = 0;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::Keltner>);
