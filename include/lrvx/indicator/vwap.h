#pragma once

#include <cassert>
#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

// Rolling VWAP: sum(price * volume, window) / sum(volume, window)
class VWAP
{
 public:
  explicit VWAP(size_t window) noexcept : _window(window) {}

  std::vector<double> compute(std::span<const double> close,
                              std::span<const double> volume) const
  {
    assert(close.size() == volume.size());
    const size_t n = close.size();
    std::vector<double> out(n, std::nan(""));

    // A zero window has no well-defined range; treat it like "not enough
    // data yet" instead of underflowing _window - 1 into a huge index below.
    if (_window == 0 || n < _window)
    {
      return out;
    }

    // NaN in the window poisons only that window, not the rest of the
    // series: a NaN close or volume is excluded from the running sums and
    // tracked in nanCount, so the output withholds a value while the
    // window is contaminated and recovers on its own once the NaN slides
    // out (see SMA's NaN handling for the same pattern).
    //
    // The sums are only ever added to. Subtracting the bar that leaves would
    // keep a rounding rest, and a window without volume would divide by it.
    // So the series is cut into blocks of _window bars: a window is the end
    // of one block (tail) plus the start of the next one (head).
    struct Sums
    {
      double pv = 0.0;
      double v = 0.0;
    };
    auto isNanBar = [&](size_t i)
    { return std::isnan(close[i]) || std::isnan(volume[i]); };
    auto addBar = [&](Sums& sums, size_t i)
    {
      if (!isNanBar(i))
      {
        sums.pv += close[i] * volume[i];
        sums.v += volume[i];
      }
    };

    std::vector<Sums> tail(_window);  // tail[k]: bars k.._window-1 of the last full block
    Sums head;
    size_t nanCount = 0;
    for (size_t i = 0; i < n; ++i)
    {
      const size_t pos = i % _window;
      if (pos == 0 && i > 0)
      {
        Sums sums;
        for (size_t k = _window; k-- > 0;)
        {
          addBar(sums, i - _window + k);
          tail[k] = sums;
        }
        head = Sums{};
      }

      addBar(head, i);
      nanCount += isNanBar(i) ? 1 : 0;
      if (i >= _window)
      {
        nanCount -= isNanBar(i - _window) ? 1 : 0;
      }
      if (i + 1 < _window || nanCount > 0)
      {
        continue;
      }

      const Sums older = pos + 1 < _window ? tail[pos + 1] : Sums{};
      const double vSum = older.v + head.v;
      out[i] = vSum > 0 ? (older.pv + head.pv) / vSum : close[i];
    }

    return out;
  }

  size_t period() const noexcept { return _window; }

 private:
  size_t _window;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::HasPeriod<lrvx::indicator::VWAP>);
