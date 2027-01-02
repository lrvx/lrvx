#pragma once

#include <cassert>
#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

class OBV
{
 public:
  std::vector<double> compute(std::span<const double> close, std::span<const double> volume) const
  {
    assert(close.size() == volume.size());
    const size_t n = close.size();
    std::vector<double> out(n, std::nan(""));
    if (n == 0)
    {
      return out;
    }
    compute(close, volume, out);
    return out;
  }

  void compute(std::span<const double> close, std::span<const double> volume,
               std::span<double> output) const
  {
    const size_t n = close.size();
    assert(output.size() >= n);

    if (n == 0)
    {
      return;
    }

    // A bar without a volume adds nothing, like one without a close.
    const auto volumeAt = [&](size_t i)
    { return std::isnan(volume[i]) ? 0.0 : volume[i]; };

    double cumulative = volumeAt(0);  // TA-Lib convention
    output[0] = cumulative;
    for (size_t i = 1; i < n; ++i)
    {
      if (std::isnan(close[i]) || std::isnan(close[i - 1]))
      {
        output[i] = cumulative;
        continue;
      }
      if (close[i] > close[i - 1])
      {
        cumulative += volumeAt(i);
      }
      else if (close[i] < close[i - 1])
      {
        cumulative -= volumeAt(i);
      }
      output[i] = cumulative;
    }
  }

  size_t period() const noexcept { return 1; }
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::OBV>);
