/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/indicator/streaming.h"

#include <cassert>
#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

namespace detail
{

// Chande momentum oscillator: over the last `period` changes from one value
// to the next, 100 * (up - down) / (up + down), where `up` is the sum of the
// changes above 0 and `down` the sum of those below 0 without the sign. Plain
// sums, not the smoothed ones of RSI. It needs period + 1 values, so the first
// `period` results are NaN.
//
// O(period) per step: the changes are summed again over the ring, so nothing
// is left of a NaN, an infinity or a rounding error once the value has left
// the window. NaN while a NaN or an infinite value is in the window, 0 when no
// value in it changed. A period of 0 has no change and is always NaN.
class CmoKernel
{
 public:
  explicit CmoKernel(size_t period) : _period(period), _win(period + 1) {}

  LRVX_INDICATOR_STEP double step(double x)
  {
    _win.push(x);
    if (_period == 0 || !_win.full())
    {
      return std::nan("");
    }
    const auto w = _win.window();
    double prev = w[0];
    if (!std::isfinite(prev))
    {
      return std::nan("");
    }
    double up = 0.0, down = 0.0;
    LRVX_INDICATOR_NO_UNROLL
    for (double v : w.subspan(1))
    {
      if (!std::isfinite(v))
      {
        return std::nan("");
      }
      const double change = v - prev;
      if (change > 0.0)
      {
        up += change;
      }
      else
      {
        down -= change;
      }
      prev = v;
    }
    const double total = up + down;
    return total == 0.0 ? 0.0 : 100.0 * (up - down) / total;
  }

  void reset() { _win.clear(); }

 private:
  size_t _period;
  Ring _win;
};

}  // namespace detail

class CMO : public StreamingSingle<CMO, detail::CmoKernel>
{
 public:
  explicit CMO(size_t period) : StreamingSingle(detail::CmoKernel(period)), _period(period) {}

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    compute(input, out);
    return out;
  }

  void compute(std::span<const double> input, std::span<double> output) const
  {
    assert(output.size() >= input.size());
    fold(detail::CmoKernel(_period), input, output);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::CMO>);
