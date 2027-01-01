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
// RSI value given the average gain/loss over the window. avgLoss == 0 with
// avgGain > 0 is a genuine "always up" window and reports 100. avgLoss == 0
// with avgGain == 0 too -- a fully flat window -- is the neutral midpoint
// 50, not 100: see the convention note in RsiKernel::step.
inline double flatRsi(double avgGain, double avgLoss) noexcept
{
  if (avgGain == 0.0 && avgLoss == 0.0)
  {
    return 50.0;
  }
  return avgLoss > 0 ? 100.0 - 100.0 / (1.0 + avgGain / avgLoss) : 100.0;
}

// Wilder RSI step. O(1) per step.
//
// The seed averages the gains and losses of the first `period` differences in a
// row that have a value on both sides, so the first output comes after
// period + 1 such inputs. As in EMA, a NaN before that restarts the warm-up, and
// a NaN after it holds the previous output. A zero period never produces a
// value.
class RsiKernel
{
 public:
  explicit RsiKernel(size_t period) noexcept : _period(period) {}

  LRVX_INDICATOR_STEP double step(double x) noexcept
  {
    const double d = x - _prev;
    const bool missing = std::isnan(x) || std::isnan(_prev);
    _prev = x;
    if (_period == 0)
    {
      return std::nan("");
    }

    if (!_seeded)
    {
      if (missing)
      {
        _validCount = 0;
        _avgGain = 0.0;
        _avgLoss = 0.0;
        return std::nan("");
      }
      if (d > 0)
      {
        _avgGain += d;
      }
      else
      {
        _avgLoss -= d;
      }
      if (++_validCount != _period)
      {
        return std::nan("");
      }
      _seeded = true;
      _avgGain /= static_cast<double>(_period);
      _avgLoss /= static_cast<double>(_period);
      // Convention: a fully flat window (avgGain == avgLoss == 0, i.e. the
      // seed has no movement at all) reports the neutral midpoint 50,
      // matching Stochastic's flat-range convention (stochastic.h) instead of
      // the mathematical limit 100 -- which would read as "maximally
      // overbought" on an instrument that has not moved. A pure uptrend
      // (avgLoss == 0, avgGain > 0) is unaffected and still correctly
      // reports 100.
      _last = flatRsi(_avgGain, _avgLoss);
      return _last;
    }

    if (missing)
    {
      return _last;
    }
    const double pm1 = static_cast<double>(_period - 1);
    const double pd = static_cast<double>(_period);
    double gain = d > 0 ? d : 0.0;
    double loss = d < 0 ? -d : 0.0;
    _avgGain = (_avgGain * pm1 + gain) / pd;
    _avgLoss = (_avgLoss * pm1 + loss) / pd;
    _last = flatRsi(_avgGain, _avgLoss);
    return _last;
  }

  void reset() noexcept
  {
    _prev = std::nan("");
    _validCount = 0;
    _seeded = false;
    _avgGain = 0.0;
    _avgLoss = 0.0;
    _last = std::nan("");
  }

 private:
  size_t _period;
  double _prev = std::nan("");
  size_t _validCount = 0;
  bool _seeded = false;
  double _avgGain = 0.0;
  double _avgLoss = 0.0;
  double _last = std::nan("");
};
}  // namespace detail

class RSI : public StreamingSingle<RSI, detail::RsiKernel>
{
 public:
  explicit RSI(size_t period) noexcept : StreamingSingle(detail::RsiKernel(period)), _period(period)
  {
  }

  std::vector<double> compute(std::span<const double> input) const
  {
    std::vector<double> out(input.size(), std::nan(""));
    compute(input, out);
    return out;
  }

  void compute(std::span<const double> input, std::span<double> output) const
  {
    assert(output.size() >= input.size());
    fold(detail::RsiKernel(_period), input, output);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::SingleIndicator<lrvx::indicator::RSI>);
