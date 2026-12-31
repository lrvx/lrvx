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

// Weighted mean of the last `period` inputs: the newest has the weight
// `period`, the oldest the weight 1. O(period) per step: the window is summed
// again every time, so no rounding error stays behind. A NaN or an infinite
// value gives NaN while it is in the window. A zero period never produces a value.
class WmaKernel
{
 public:
  explicit WmaKernel(size_t period)
      : _period(period),
        _window(period),
        _weights(static_cast<double>(period) * (static_cast<double>(period) + 1.0) / 2.0)
  {
  }

  LRVX_INDICATOR_STEP double step(double x)
  {
    _window.push(x);
    if (_period == 0 || !_window.full())
    {
      return std::nan("");
    }
    double sum = 0.0;
    double weight = 0.0;
    LRVX_INDICATOR_NO_UNROLL
    for (double v : _window.window())
    {
      if (!std::isfinite(v))
      {
        return std::nan("");
      }
      weight += 1.0;
      sum += weight * v;
    }
    return sum / _weights;
  }

  void reset() { _window.clear(); }

 private:
  size_t _period;
  Ring _window;
  double _weights;
};

}  // namespace detail

class WMA : public StreamingSingle<WMA, detail::WmaKernel>
{
 public:
  explicit WMA(size_t period) : StreamingSingle(detail::WmaKernel(period)), _period(period) {}

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    compute(input, out);
    return out;
  }

  void compute(std::span<const double> input, std::span<double> output) const
  {
    assert(output.size() >= input.size());
    fold(detail::WmaKernel(_period), input, output);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::WMA>);
