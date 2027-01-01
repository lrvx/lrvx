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

struct AroonResult
{
  std::vector<double> up;
  std::vector<double> down;
  std::vector<double> oscillator;
};

namespace detail
{

// Aroon step over the current bar and the `period` bars before it: how recent
// the highest high and the lowest low of that window are, in percent. All
// three lines are NaN until the window is full and while a NaN is in either of
// its series. A zero period never produces a value.
class AroonKernel
{
 public:
  struct Out
  {
    double up, down, oscillator;
  };

  explicit AroonKernel(size_t period) : _period(period), _high(period + 1), _low(period + 1) {}

  LRVX_INDICATOR_STEP Out step(double high, double low)
  {
    const double hh = _high.step(high);
    const double ll = _low.step(low);
    if (_period == 0 || std::isnan(hh) || std::isnan(ll))
    {
      return {std::nan(""), std::nan(""), std::nan("")};
    }
    const double up = line(_high.stepsAgo());
    const double down = line(_low.stepsAgo());
    return {up, down, up - down};
  }

  void reset()
  {
    _high.reset();
    _low.reset();
  }

 private:
  double line(size_t stepsAgo) const noexcept
  {
    return 100.0 * static_cast<double>(_period - stepsAgo) / static_cast<double>(_period);
  }

  size_t _period;
  RollingExtremeKernel<true> _high;
  RollingExtremeKernel<false> _low;
};

}  // namespace detail

class Aroon
{
 public:
  explicit Aroon(size_t period) : _period(period), _kernel(period) {}

  // ── Streaming API ─────────────────────────────────────────────────
  void update(double high, double low)
  {
    _last = _kernel.step(high, low);
    ++_count;
  }
  double value() const noexcept { return _last.oscillator; }
  double upValue() const noexcept { return _last.up; }
  double downValue() const noexcept { return _last.down; }
  double oscillatorValue() const noexcept { return _last.oscillator; }
  bool ready() const noexcept { return std::isfinite(_last.oscillator); }
  void reset()
  {
    _kernel.reset();
    _last = {std::nan(""), std::nan(""), std::nan("")};
    _count = 0;
  }
  size_t count() const noexcept { return _count; }

  AroonResult compute(std::span<const double> high, std::span<const double> low) const
  {
    const size_t n = high.size();
    AroonResult result;
    result.up.resize(n, std::nan(""));
    result.down.resize(n, std::nan(""));
    result.oscillator.resize(n, std::nan(""));
    detail::AroonKernel kernel(_period);
    for (size_t i = 0; i < n; ++i)
    {
      const auto o = kernel.step(high[i], low[i]);
      result.up[i] = o.up;
      result.down[i] = o.down;
      result.oscillator[i] = o.oscillator;
    }
    return result;
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;

  // streaming state
  detail::AroonKernel _kernel;
  detail::AroonKernel::Out _last{std::nan(""), std::nan(""), std::nan("")};
  size_t _count = 0;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::Aroon>);
