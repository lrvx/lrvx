/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// Probability of backtest overfitting by combinatorially symmetric
// cross-validation (CSCV).
//
// Reference: Bailey, Borwein, Lopez de Prado, Zhu (2017). "The Probability
// of Backtest Overfitting." Journal of Computational Finance 20(4).
//
// The question it answers: when a sweep over N parameter combinations picks
// the one with the best in-sample performance, how often does that pick land
// in the worse half out of sample? A sweep whose winner is a fluke of the
// period it was fitted on answers "about half the time or more".
//
// Algorithm, with T periods of returns for each of N trials:
//   1. Cut the T periods into S blocks of consecutive periods (S even).
//   2. For every way of choosing S/2 of the blocks (C(S, S/2) of them), the
//      chosen blocks are the in-sample set J and the rest the out-of-sample
//      set J-bar. Every J also appears as somebody else's J-bar.
//   3. On each split, score every trial on J and on J-bar with the Sharpe
//      ratio of its returns there (mean over sample standard deviation; 0
//      when the deviation is 0). n* is the trial with the best in-sample
//      score.
//   4. The relative out-of-sample rank of n* is w = r / (N + 1), where r is
//      1 for the worst out-of-sample score and N for the best, so w is in
//      (0, 1). Its logit is log(w / (1 - w)).
//   5. PBO is the fraction of splits whose logit is below 0: the in-sample
//      winner performed below the out-of-sample median.
//
// Equal scores, which a sweep gets from a parameter that changes nothing:
//   - Trials with the same out-of-sample score share the average of their
//     ranks, so 20 copies of one trial all rank 10.5, the median, and not 20.
//   - When several trials share the best in-sample score, r is the average
//     of their out-of-sample ranks, so the answer does not depend on the
//     order of the rows.
//   - Two Sharpe ratios that differ only by rounding are equal. One strategy
//     traded with several sizes has the same ratio for each of them on paper.
//   - A split whose r lands exactly on the median (logit 0) counts as half a
//     split below it. Without equal scores that happens only for an odd N.
//
// returns is row-major, trials x periods, the layout whitesRealityCheck
// takes. numBlocks is S; 16 gives 12 870 splits. The result is deterministic:
// nothing is sampled. A NaN or an infinite return throws LrvxError E_VAL_002.

#include "lrvx/stats/require_finite.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace lrvx::stats
{

struct PboResult
{
  // Fraction of splits where the in-sample best ranked below the
  // out-of-sample median; NaN when the inputs cannot be split (fewer than 2
  // trials, S odd, S below 2 or above 32, fewer periods than blocks).
  double pbo;
  // C(S, S/2) splits evaluated, 0 when pbo is NaN.
  std::uint64_t splits;
  // Mean relative out-of-sample rank of the in-sample best, in (0, 1).
  double meanOosRank;
  // Mean logit over the splits.
  double meanLogit;
};

namespace detail
{
// True when two Sharpe ratios differ only by rounding. The ratio has no unit, so
// the second limit, for ratios that are 0 on paper, can be a plain number.
inline bool sameSharpe(double a, double b)
{
  return std::abs(a - b) <= std::max(1e-9 * std::max(std::abs(a), std::abs(b)), 1e-14);
}
}  // namespace detail

inline PboResult pboCscv(const double* returns, std::size_t numTrials, std::size_t numPeriods,
                         std::uint32_t numBlocks = 16)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const std::size_t N = numTrials;
  const std::size_t T = numPeriods;
  const std::size_t S = numBlocks;
  requireFinite("pbo_cscv", "returns", returns, N * T, T);
  if (returns == nullptr || N < 2 || S < 2 || S > 32 || (S % 2) != 0 || T < S)
  {
    return {nan, 0, nan, nan};
  }

  // Per trial, per block: count, sum and sum of squares, so a Sharpe ratio
  // over any union of blocks is a few additions.
  std::vector<double> blockSum(N * S, 0.0);
  std::vector<double> blockSumSq(N * S, 0.0);
  std::vector<std::size_t> blockCount(S, 0);
  for (std::size_t b = 0; b < S; ++b)
  {
    const std::size_t from = b * T / S;
    const std::size_t to = (b + 1) * T / S;
    blockCount[b] = to - from;
    for (std::size_t k = 0; k < N; ++k)
    {
      double s = 0.0;
      double q = 0.0;
      for (std::size_t t = from; t < to; ++t)
      {
        const double v = returns[k * T + t];
        s += v;
        q += v * v;
      }
      blockSum[k * S + b] = s;
      blockSumSq[k * S + b] = q;
    }
  }

  auto sharpeOver = [&](std::size_t k, std::uint64_t mask) -> double
  {
    double s = 0.0;
    double q = 0.0;
    std::size_t n = 0;
    for (std::size_t b = 0; b < S; ++b)
    {
      if (mask & (std::uint64_t{1} << b))
      {
        s += blockSum[k * S + b];
        q += blockSumSq[k * S + b];
        n += blockCount[b];
      }
    }
    if (n < 2)
    {
      return 0.0;
    }
    const double mean = s / static_cast<double>(n);
    const double var = (q - static_cast<double>(n) * mean * mean) / static_cast<double>(n - 1);
    if (!(var > 0.0))
    {
      return 0.0;
    }
    return mean / std::sqrt(var);
  };

  std::vector<double> isScore(N);
  std::vector<double> oosScore(N);
  const std::uint64_t all = (S == 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << S) - 1);
  std::uint64_t splits = 0;
  std::uint64_t below = 0;
  double rankSum = 0.0;
  double logitSum = 0.0;

  // Every S-bit mask with exactly S/2 bits set, in increasing order
  // (Gosper's hack).
  std::uint64_t mask = (std::uint64_t{1} << (S / 2)) - 1;
  while (mask <= all)
  {
    const std::uint64_t oos = all & ~mask;
    double bestIs = -std::numeric_limits<double>::infinity();
    for (std::size_t k = 0; k < N; ++k)
    {
      isScore[k] = sharpeOver(k, mask);
      oosScore[k] = sharpeOver(k, oos);
      if (isScore[k] > bestIs)
      {
        bestIs = isScore[k];
      }
    }
    // Twice the rank keeps an average of tied ranks a whole number: a trial
    // with `less` scores below its own and `equal` scores equal to it (itself
    // included) ranks less + (equal + 1) / 2.
    std::uint64_t twiceRankSum = 0;
    std::uint64_t bestCount = 0;
    for (std::size_t k = 0; k < N; ++k)
    {
      if (!detail::sameSharpe(isScore[k], bestIs))
      {
        continue;
      }
      std::uint64_t less = 0;
      std::uint64_t equal = 0;
      for (std::size_t j = 0; j < N; ++j)
      {
        const bool same = detail::sameSharpe(oosScore[j], oosScore[k]);
        equal += same ? 1 : 0;
        less += !same && oosScore[j] < oosScore[k] ? 1 : 0;
      }
      twiceRankSum += 2 * less + equal + 1;
      ++bestCount;
    }
    // r = twiceRankSum / (2 * bestCount); it is the median when 2r = N + 1.
    const std::uint64_t medianTimesTwo = bestCount * (N + 1);
    const double w = static_cast<double>(twiceRankSum) /
                     (2.0 * static_cast<double>(bestCount) * static_cast<double>(N + 1));
    const double logit = twiceRankSum == medianTimesTwo ? 0.0 : std::log(w / (1.0 - w));
    ++splits;
    if (twiceRankSum < medianTimesTwo)
    {
      below += 2;
    }
    else if (twiceRankSum == medianTimesTwo)
    {
      below += 1;
    }
    rankSum += w;
    logitSum += logit;

    const std::uint64_t u = mask & (~mask + 1);
    const std::uint64_t v = mask + u;
    if (v == 0 || v > all)
    {
      break;
    }
    mask = v + (((v ^ mask) / u) >> 2);
  }

  PboResult out;
  out.splits = splits;
  // `below` counts half splits.
  out.pbo = static_cast<double>(below) / (2.0 * static_cast<double>(splits));
  out.meanOosRank = rankSum / static_cast<double>(splits);
  out.meanLogit = logitSum / static_cast<double>(splits);
  return out;
}

}  // namespace lrvx::stats
