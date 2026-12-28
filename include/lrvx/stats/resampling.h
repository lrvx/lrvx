/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <vector>

namespace lrvx::stats
{

struct BootstrapCIResult
{
  double lower;
  double median;
  double upper;
};

inline double resamplingNaN()
{
  return std::numeric_limits<double>::quiet_NaN();
}

inline bool containsNaN(const double* data, size_t size)
{
  for (size_t i = 0; i < size; ++i)
  {
    if (std::isnan(data[i]))
    {
      return true;
    }
  }
  return false;
}

inline double resamplingMean(const double* data, size_t size)
{
  return std::accumulate(data, data + size, 0.0) /
         static_cast<double>(size);
}

inline double permutationTest(
    const double* group1,
    size_t len1,
    const double* group2,
    size_t len2,
    size_t numPermutations = 10000,
    std::uint64_t seed = 42u)
{
  if (len1 == 0 || len2 == 0 || numPermutations == 0 ||
      containsNaN(group1, len1) || containsNaN(group2, len2))
  {
    return resamplingNaN();
  }

  const double observedDiff =
      std::abs(resamplingMean(group1, len1) -
               resamplingMean(group2, len2));

  std::vector<double> combined;
  combined.reserve(len1 + len2);
  combined.insert(combined.end(), group1, group1 + len1);
  combined.insert(combined.end(), group2, group2 + len2);

  std::mt19937 gen(static_cast<std::mt19937::result_type>(seed));

  size_t extremeCount = 0;

  for (size_t i = 0; i < numPermutations; ++i)
  {
    std::shuffle(combined.begin(), combined.end(), gen);

    const double permDiff =
        std::abs(resamplingMean(combined.data(), len1) -
                 resamplingMean(combined.data() + len1, len2));

    if (permDiff >= observedDiff)
    {
      ++extremeCount;
    }
  }

  return static_cast<double>(extremeCount + 1) /
         static_cast<double>(numPermutations + 1);
}

inline BootstrapCIResult bootstrapCI(
    const double* data,
    size_t len,
    double confidence = 0.95,
    size_t numSamples = 10000,
    std::uint64_t seed = 42u)
{
  const double nan = resamplingNaN();

  if (len == 0 || numSamples == 0 || containsNaN(data, len))
  {
    return {nan, nan, nan};
  }

  const double level = std::clamp(confidence, 0.0, 1.0);

  std::mt19937 gen(static_cast<std::mt19937::result_type>(seed));
  std::uniform_int_distribution<size_t> dist(0, len - 1);

  std::vector<double> bootstrapMeans;
  bootstrapMeans.reserve(numSamples);

  for (size_t i = 0; i < numSamples; ++i)
  {
    double sum = 0.0;

    for (size_t j = 0; j < len; ++j)
    {
      sum += data[dist(gen)];
    }

    bootstrapMeans.push_back(sum / static_cast<double>(len));
  }

  std::sort(bootstrapMeans.begin(), bootstrapMeans.end());

  const size_t lastIdx = numSamples - 1;

  size_t lowerIdx = static_cast<size_t>(
      (1.0 - level) / 2.0 * static_cast<double>(numSamples));

  size_t upperIdx = static_cast<size_t>(
      (1.0 + level) / 2.0 * static_cast<double>(numSamples));

  lowerIdx = std::min(lowerIdx, lastIdx);
  upperIdx = std::min(upperIdx, lastIdx);

  const size_t medianIdx = std::min(numSamples / 2, lastIdx);

  return {
      bootstrapMeans[lowerIdx],
      bootstrapMeans[medianIdx],
      bootstrapMeans[upperIdx]};
}

}  // namespace lrvx::stats
