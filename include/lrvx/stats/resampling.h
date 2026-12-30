/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// The permutation test and the bootstrap confidence interval. The C++ API
// (OptimizationStatistics) and the Python binding both call these, so the same
// data gives the same numbers in both.
//
// A NaN or an infinity in the data makes every number in the result NaN, as
// correlation() does: one such value would otherwise poison the observed
// statistic, and the test would report a result that the data doesn't
// support. No data, no resamples or a NaN confidence level gives NaN too.
//
// Both draw their random indices with indexBelow() rather than
// std::shuffle or std::uniform_int_distribution, whose algorithms differ
// between standard libraries: mt19937's output is fixed by the standard, so
// a seed gives the same numbers with libstdc++, libc++ and MSVC's library.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

namespace lrvx::stats
{

namespace detail
{
inline bool anyNonFinite(const double* data, std::size_t n)
{
  for (std::size_t i = 0; i < n; ++i)
  {
    if (!std::isfinite(data[i]))
    {
      return true;
    }
  }
  return false;
}

// A uniform index in [0, n): the high 32 bits of a 32-bit draw times n.
inline std::uint32_t indexBelow(std::mt19937& gen, std::uint32_t n)
{
  return static_cast<std::uint32_t>((static_cast<std::uint64_t>(gen()) * n) >> 32);
}

inline double meanOf(const double* data, std::size_t n)
{
  double sum = 0.0;
  for (std::size_t i = 0; i < n; ++i)
  {
    sum += data[i];
  }
  return sum / static_cast<double>(n);
}

// Two means that are equal on paper can differ in the last digits, because their
// sums were added up in another order. Differences up to this size are rounding.
// It follows the size of the data, so the unit of the data changes nothing.
inline double meanTolerance(const double* data, std::size_t n)
{
  double largest = 0.0;
  for (std::size_t i = 0; i < n; ++i)
  {
    largest = std::max(largest, std::abs(data[i]));
  }
  return largest * 1e-12;
}
}  // namespace detail

// Two-sided permutation test of the difference in means of two groups.
// Returns the p-value (count + 1) / (numPermutations + 1), where count is the
// number of shuffles whose absolute difference is at least the observed one, or
// below it only by rounding:
// the observed arrangement is one of the numPermutations + 1 possible
// arrangements under the null, so the p-value is never exactly 0.
inline double permutationTest(const double* group1, std::size_t n1, const double* group2,
                              std::size_t n2, std::size_t numPermutations,
                              std::uint64_t seed = 42u)
{
  if (n1 == 0 || n2 == 0 || numPermutations == 0 || detail::anyNonFinite(group1, n1) ||
      detail::anyNonFinite(group2, n2))
  {
    return std::numeric_limits<double>::quiet_NaN();
  }

  const double observed = std::abs(detail::meanOf(group1, n1) - detail::meanOf(group2, n2));

  std::vector<double> combined(n1 + n2);
  std::copy(group1, group1 + n1, combined.begin());
  std::copy(group2, group2 + n2, combined.begin() + static_cast<std::ptrdiff_t>(n1));

  const double atLeast = observed - detail::meanTolerance(combined.data(), combined.size());

  std::mt19937 gen(static_cast<std::mt19937::result_type>(seed));
  std::size_t count = 0;
  for (std::size_t p = 0; p < numPermutations; ++p)
  {
    // Fisher-Yates, drawn with indexBelow() so every library shuffles alike.
    for (std::size_t i = combined.size() - 1; i > 0; --i)
    {
      std::swap(combined[i], combined[detail::indexBelow(gen, static_cast<std::uint32_t>(i + 1))]);
    }
    const double diff =
        std::abs(detail::meanOf(combined.data(), n1) - detail::meanOf(combined.data() + n1, n2));
    if (diff >= atLeast)
    {
      ++count;
    }
  }
  return static_cast<double>(count + 1) / static_cast<double>(numPermutations + 1);
}

// Bootstrap confidence interval of the mean: {lower, median, upper} of
// numSamples resampled means, for the confidenceLevel interval.
// confidenceLevel is clamped to [0, 1]; a NaN one gives NaN.
inline std::array<double, 3> bootstrapCI(const double* data, std::size_t n, double confidenceLevel,
                                         std::size_t numSamples, std::uint64_t seed = 42u)
{
  constexpr double nan = std::numeric_limits<double>::quiet_NaN();
  if (n == 0 || numSamples == 0 || std::isnan(confidenceLevel) || detail::anyNonFinite(data, n))
  {
    return {nan, nan, nan};
  }

  const double level = std::clamp(confidenceLevel, 0.0, 1.0);

  std::mt19937 gen(static_cast<std::mt19937::result_type>(seed));
  const auto count = static_cast<std::uint32_t>(n);

  std::vector<double> means(numSamples);
  for (std::size_t s = 0; s < numSamples; ++s)
  {
    double sum = 0.0;
    for (std::size_t i = 0; i < n; ++i)
    {
      sum += data[detail::indexBelow(gen, count)];
    }
    means[s] = sum / static_cast<double>(n);
  }
  std::sort(means.begin(), means.end());

  // At level == 1.0 the upper index would be numSamples, one past the end.
  const std::size_t last = numSamples - 1;
  const auto samples = static_cast<double>(numSamples);
  const std::size_t lowerIdx =
      std::min(static_cast<std::size_t>((1.0 - level) / 2.0 * samples), last);
  const std::size_t upperIdx =
      std::min(static_cast<std::size_t>((1.0 + level) / 2.0 * samples), last);
  const std::size_t medianIdx = std::min(numSamples / 2, last);

  return {means[lowerIdx], means[medianIdx], means[upperIdx]};
}

}  // namespace lrvx::stats
