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

// Rate of change: how far the value is from the one `period` steps ago, in
// percent, 100 * (x[now] - x[now - period]) / x[now - period]. It needs
// period + 1 values, so the first `period` results are NaN. It looks at those
// two values only: the result is NaN when one of them is NaN or infinite, or
// when the old one is 0. A period of 0 has no old value and is always NaN.
class RocKernel
{
 public:
  explicit RocKernel(size_t period) : _period(period), _win(period + 1) {}

  LRVX_INDICATOR_STEP double step(double x)
  {
    _win.push(x);
    if (_period == 0 || !_win.full())
    {
      return std::nan("");
    }
    const double old = _win.oldest();
    if (!std::isfinite(old) || !std::isfinite(x) || old == 0.0)
    {
      return std::nan("");
    }
    return 100.0 * (x - old) / old;
  }

  void reset() { _win.clear(); }

 private:
  size_t _period;
  Ring _win;
};

}  // namespace detail

class ROC : public StreamingSingle<ROC, detail::RocKernel>
{
 public:
  explicit ROC(size_t period) : StreamingSingle(detail::RocKernel(period)), _period(period) {}

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    compute(input, out);
    return out;
  }

  void compute(std::span<const double> input, std::span<double> output) const
  {
    assert(output.size() >= input.size());
    fold(detail::RocKernel(_period), input, output);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::ROC>);
