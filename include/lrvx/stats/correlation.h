/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// Pearson correlation coefficient. The C++ API (OptimizationStatistics) and the
// Python binding both call this, so the same data gives the same numbers in
// both. The means are subtracted before summing, the standard deviations are
// taken before multiplying them (so data around 1e100 does not overflow), and
// the result is clamped to [-1, 1].

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace lrvx::stats
{

inline double correlation(const double* x, const double* y, std::size_t n)
{
  if (n < 2)
  {
    return 0.0;
  }

  for (std::size_t i = 0; i < n; ++i)
  {
    if (!std::isfinite(x[i]) || !std::isfinite(y[i]))
    {
      return std::numeric_limits<double>::quiet_NaN();
    }
  }
  if (std::all_of(x, x + n, [&](double v)
                  { return v == x[0]; }) ||
      std::all_of(y, y + n, [&](double v)
                  { return v == y[0]; }))
  {
    return 0.0;
  }

  double meanX = 0.0;
  double meanY = 0.0;
  for (std::size_t i = 0; i < n; ++i)
  {
    meanX += x[i];
    meanY += y[i];
  }
  const double nd = static_cast<double>(n);
  meanX /= nd;
  meanY /= nd;

  double num = 0.0;
  double denX = 0.0;
  double denY = 0.0;
  for (std::size_t i = 0; i < n; ++i)
  {
    const double dx = x[i] - meanX;
    const double dy = y[i] - meanY;
    num += dx * dy;
    denX += dx * dx;
    denY += dy * dy;
  }

  if (!(denX > 0.0) || !(denY > 0.0))
  {
    return 0.0;
  }

  double result = num / (std::sqrt(denX) * std::sqrt(denY));
  if (std::isnan(result))
  {
    return result;
  }
  if (result > 1.0)
  {
    return 1.0;
  }
  if (result < -1.0)
  {
    return -1.0;
  }
  return result;
}

inline double correlation(const std::vector<double>& x, const std::vector<double>& y)
{
  if (x.size() != y.size() || x.size() < 2)
  {
    return 0.0;
  }
  return correlation(x.data(), y.data(), x.size());
}

}  // namespace lrvx::stats
