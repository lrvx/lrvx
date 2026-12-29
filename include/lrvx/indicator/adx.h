#pragma once

#include "lrvx/aggregator/bar.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <span>
#include <vector>

namespace lrvx::indicator
{

struct AdxResult
{
  std::vector<double> adx;
  std::vector<double> plus_di;
  std::vector<double> minus_di;
};

class ADX
{
 public:
  explicit ADX(size_t period) noexcept : _period(period) {}

  // Matches TA-Lib ADX/PLUS_DI/MINUS_DI exactly on NaN-free series: DI is
  // valid from index `period` and ADX from index `2*period - 1` (TA-Lib's
  // lookback), and a flat true range (sTr == 0) writes 0, not NaN.
  //
  // NaN contract: any bar with NaN in high, low or close is missing, and the
  // bar after it has no valid previous bar so its directional movement and
  // true range are also unknown. During the DI warm-up a missing bar restarts
  // the DI and ADX warm-up from the next valid bar. Once DI has seeded, a
  // missing bar (and the bar after it) leaves smoothed DM/TR and DI unchanged
  // and repeats the last +DI/-DI; during the ADX warm-up it restarts the ADX
  // seed count, and after ADX has seeded it leaves ADX unchanged and repeats
  // the last ADX (never writing 0 for NaN).
  AdxResult compute(std::span<const double> high, std::span<const double> low,
                    std::span<const double> close) const
  {
    const size_t n = high.size();
    const size_t p = _period;
    const double dp = static_cast<double>(p);
    AdxResult result;
    result.adx.resize(n, std::nan(""));
    result.plus_di.resize(n, std::nan(""));
    result.minus_di.resize(n, std::nan(""));

    if (p == 0 || n < 2 * p)
    {
      return result;
    }

    bool hasPrev = false;
    double prevHigh = 0.0;
    double prevLow = 0.0;
    double prevClose = 0.0;

    size_t dmCount = 0;
    double sPdm = 0.0;
    double sNdm = 0.0;
    double sTr = 0.0;
    bool diSeeded = false;
    double lastPdi = std::nan("");
    double lastNdi = std::nan("");

    size_t dxCount = 0;
    double dxSum = 0.0;
    bool adxSeeded = false;
    double lastAdx = std::nan("");

    for (size_t i = 0; i < n; ++i)
    {
      const double hi = high[i];
      const double lo = low[i];
      const double cl = close[i];
      const bool barValid = !(std::isnan(hi) || std::isnan(lo) || std::isnan(cl));

      if (!barValid)
      {
        hasPrev = false;
        if (!diSeeded)
        {
          dmCount = 0;
          sPdm = 0.0;
          sNdm = 0.0;
          sTr = 0.0;
        }
        if (!adxSeeded)
        {
          dxCount = 0;
          dxSum = 0.0;
        }
        result.plus_di[i] = lastPdi;
        result.minus_di[i] = lastNdi;
        result.adx[i] = lastAdx;
        continue;
      }

      if (!hasPrev)
      {
        prevHigh = hi;
        prevLow = lo;
        prevClose = cl;
        hasPrev = true;
        if (!adxSeeded)
        {
          dxCount = 0;
          dxSum = 0.0;
        }
        result.plus_di[i] = lastPdi;
        result.minus_di[i] = lastNdi;
        result.adx[i] = lastAdx;
        continue;
      }

      const double up = hi - prevHigh;
      const double dn = prevLow - lo;
      const double posDm = (up > dn && up > 0) ? up : 0.0;
      const double negDm = (dn > up && dn > 0) ? dn : 0.0;
      const double tr = std::max({hi - lo, std::abs(hi - prevClose), std::abs(lo - prevClose)});
      prevHigh = hi;
      prevLow = lo;
      prevClose = cl;

      if (!diSeeded)
      {
        ++dmCount;
        if (dmCount < p)
        {
          sPdm += posDm;
          sNdm += negDm;
          sTr += tr;
          continue;
        }
        diSeeded = true;
      }

      sPdm = sPdm - sPdm / dp + posDm;
      sNdm = sNdm - sNdm / dp + negDm;
      sTr = sTr - sTr / dp + tr;

      double dx = 0.0;
      if (sTr > 0)
      {
        const double pdi = 100.0 * sPdm / sTr;
        const double ndi = 100.0 * sNdm / sTr;
        lastPdi = pdi;
        lastNdi = ndi;
        const double s = pdi + ndi;
        dx = s > 0 ? 100.0 * std::abs(pdi - ndi) / s : 0.0;
      }
      else
      {
        // Flat true range (no movement at all): TA-Lib writes 0, not NaN.
        lastPdi = 0.0;
        lastNdi = 0.0;
      }
      result.plus_di[i] = lastPdi;
      result.minus_di[i] = lastNdi;

      if (!adxSeeded)
      {
        dxSum += dx;
        ++dxCount;
        if (dxCount == p)
        {
          adxSeeded = true;
          lastAdx = dxSum / dp;
          result.adx[i] = lastAdx;
        }
      }
      else
      {
        lastAdx = (lastAdx * (dp - 1.0) + dx) / dp;
        result.adx[i] = lastAdx;
      }
    }

    return result;
  }

  AdxResult compute(std::span<const Bar> bars) const
  {
    const size_t n = bars.size();
    std::vector<double> h(n), l(n), c(n);
    for (size_t i = 0; i < n; ++i)
    {
      h[i] = bars[i].high.toDouble();
      l[i] = bars[i].low.toDouble();
      c[i] = bars[i].close.toDouble();
    }
    return compute(h, l, c);
  }

  size_t period() const noexcept { return _period; }

 private:
  size_t _period;
};

}  // namespace lrvx::indicator

#include "lrvx/indicator/indicator.h"
static_assert(lrvx::indicator::BarIndicator<lrvx::indicator::ADX>);
