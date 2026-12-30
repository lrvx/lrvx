#pragma once

#include "lrvx/indicator/streaming.h"
#include "lrvx/indicator/wma.h"

#include <cassert>
#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

namespace detail
{

// HMA = WMA(2*WMA(x, period/2) - WMA(x, period), sqrt(period)), both lengths
// rounded down: three WMA steps, O(period). The last WMA takes the NaN of the
// warm-up as any other NaN, so the first value comes after
// period + sqrt(period) - 1 inputs, and as many after a NaN in the input.
class HmaKernel
{
 public:
  explicit HmaKernel(size_t period)
      : _half(period / 2),
        _full(period),
        _smooth(static_cast<size_t>(std::sqrt(static_cast<double>(period))))
  {
  }

  LRVX_INDICATOR_STEP double step(double x)
  {
    const double half = _half.step(x);
    const double full = _full.step(x);
    return _smooth.step(2.0 * half - full);
  }

  void reset()
  {
    _half.reset();
    _full.reset();
    _smooth.reset();
  }

 private:
  WmaKernel _half, _full, _smooth;
};

}  // namespace detail

class HMA : public StreamingSingle<HMA, detail::HmaKernel>
{
 public:
  explicit HMA(size_t period) : StreamingSingle(detail::HmaKernel(period)), _period(period) {}

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    compute(input, out);
    return out;
  }

  void compute(std::span<const double> input, std::span<double> output) const
  {
    assert(output.size() >= input.size());
    fold(detail::HmaKernel(_period), input, output);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::HMA>);
