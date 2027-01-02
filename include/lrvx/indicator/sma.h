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

// SMA step. O(1) amortized per step.
//
// The sums are only ever added to. Subtracting the input that leaves would keep
// what its rounding cost: after one input of 1e15 every later mean would be
// wrong. So the inputs are cut into blocks of `period`: a window is the end of
// one block (tail) plus the start of the next one (head). VWAP does the same.
//
// NaN in the window poisons only that window, not the rest of the series:
// the kernel counts how many of the `period` most recent inputs are NaN and
// withholds the output while that count is nonzero, excluding NaN entries
// from the sums so they stay finite. The window recovers on its own
// once the NaN slides out, matching the NaN-tolerant contract EMA/RSI have
// (see NaNInputSkipped / NaNInputHandled). A zero period has no well-defined
// window and never produces a value.
//
// Infinite values are counted and left out of the sums the same way.
class SmaKernel
{
 public:
  explicit SmaKernel(size_t period) : _period(period), _window(period), _tail(period) {}

  LRVX_INDICATOR_STEP double step(double incoming)
  {
    if (_period == 0)
    {
      return std::nan("");
    }
    if (_window.full())
    {
      _nonFinite -= std::isfinite(_window.oldest()) ? 0 : 1;
      if (_inBlock == _period)
      {
        // The window is the block that just ended.
        const auto block = _window.window();
        double sum = 0.0;
        for (size_t k = _period; k-- > 0;)
        {
          sum += std::isfinite(block[k]) ? block[k] : 0.0;
          _tail[k] = sum;
        }
        _head = 0.0;
        _inBlock = 0;
      }
    }

    if (std::isfinite(incoming))
    {
      _head += incoming;
    }
    else
    {
      ++_nonFinite;
    }
    _window.push(incoming);
    ++_inBlock;
    if (!_window.full() || _nonFinite != 0)
    {
      return std::nan("");
    }
    const double older = _inBlock < _period ? _tail[_inBlock] : 0.0;
    return (older + _head) / static_cast<double>(_period);
  }

  // The last `period` inputs, oldest first; complete once the first output
  // has been produced. CCI and Bollinger reuse it for their window loops.
  std::span<const double> window() const noexcept { return _window.window(); }

  void reset()
  {
    _window.clear();
    _head = 0.0;
    _inBlock = 0;
    _nonFinite = 0;
  }

 private:
  size_t _period;
  Ring _window;
  std::vector<double> _tail;  // _tail[k]: inputs k.._period-1 of the last full block
  double _head = 0.0;         // the inputs of the current block
  size_t _inBlock = 0;
  size_t _nonFinite = 0;
};

}  // namespace detail

class SMA : public StreamingSingle<SMA, detail::SmaKernel>
{
 public:
  explicit SMA(size_t period) : StreamingSingle(detail::SmaKernel(period)), _period(period) {}

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    compute(input, out);
    return out;
  }

  void compute(std::span<const double> input, std::span<double> output) const
  {
    assert(output.size() >= input.size());
    fold(detail::SmaKernel(_period), input, output);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::SMA>);
