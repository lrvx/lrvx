/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/latency_distribution.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
double mean(const std::vector<int64_t>& v)
{
  double s = 0.0;
  for (auto x : v)
  {
    s += static_cast<double>(x);
  }
  return s / static_cast<double>(v.size());
}

double quantile(std::vector<int64_t> v, double q)
{
  std::sort(v.begin(), v.end());
  size_t idx = std::min(v.size() - 1,
                        static_cast<size_t>(q * static_cast<double>(v.size())));
  return static_cast<double>(v[idx]);
}

double lag1_autocorr(const std::vector<int64_t>& v)
{
  const double m = mean(v);
  double num = 0.0, den = 0.0;
  for (size_t i = 1; i < v.size(); ++i)
  {
    num += (v[i - 1] - m) * (v[i] - m);
  }
  for (size_t i = 0; i < v.size(); ++i)
  {
    den += (v[i] - m) * (v[i] - m);
  }
  return den > 0.0 ? num / den : 0.0;
}

constexpr int64_t kMs = 1'000'000;

// 100 recorded acks: 90 of 1 ms, 9 of 50 ms and one of 1000 ms, 15.4 ms on
// average. Not sorted: the slow ones lie among the fast ones.
std::vector<int64_t> recordingWithATail()
{
  std::vector<int64_t> v(100, 1 * kMs);
  for (size_t i = 5; i < 95; i += 10)
  {
    v[i] = 50 * kMs;
  }
  v[42] = 1000 * kMs;
  return v;
}

std::vector<int64_t> drawEmpirical(const std::vector<int64_t>& recording, double rho, int count)
{
  auto d = LatencyDistribution::empirical(recording);
  d.setBurstCorrelation(rho);
  std::mt19937_64 rng(42);
  std::vector<int64_t> out;
  out.reserve(count);
  for (int i = 0; i < count; ++i)
  {
    out.push_back(d.sample(rng));
  }
  return out;
}

double shareAtLeast(const std::vector<int64_t>& v, int64_t ns)
{
  const auto n = std::count_if(v.begin(), v.end(), [ns](int64_t x)
                               { return x >= ns; });
  return static_cast<double>(n) / static_cast<double>(v.size());
}

// Draw number `index` of 20000 series, each from a seed of its own.
std::vector<int64_t> drawsAt(int index, LatencyDistribution d, double rho)
{
  d.setBurstCorrelation(rho);
  std::vector<int64_t> out;
  for (uint64_t seed = 0; seed < 20'000; ++seed)
  {
    auto series = d;
    std::mt19937_64 rng(seed);
    for (int i = 1; i < index; ++i)
    {
      series.sample(rng);
    }
    out.push_back(series.sample(rng));
  }
  return out;
}

// The largest difference between the shares of `a` and of `b` that are at most
// x, over every x.
double distance(std::vector<int64_t> a, std::vector<int64_t> b)
{
  std::sort(a.begin(), a.end());
  std::sort(b.begin(), b.end());
  const auto shareAtMost = [](const std::vector<int64_t>& v, int64_t x)
  {
    return static_cast<double>(std::upper_bound(v.begin(), v.end(), x) - v.begin()) /
           static_cast<double>(v.size());
  };
  double worst = 0.0;
  for (const auto* values : {&a, &b})
  {
    for (int64_t x : *values)
    {
      worst = std::max(worst, std::abs(shareAtMost(a, x) - shareAtMost(b, x)));
    }
  }
  return worst;
}

std::vector<std::pair<std::string, LatencyDistribution>> randomKinds()
{
  std::vector<int64_t> recording;
  for (int64_t ms = 1; ms <= 100; ++ms)
  {
    recording.push_back(ms * kMs);
  }
  return {{"uniform", LatencyDistribution::uniform(1 * kMs, 9 * kMs)},
          {"lognormal", LatencyDistribution::lognormal(5 * kMs, 0.7)},
          {"empirical", LatencyDistribution::empirical(recording)}};
}
}  // namespace

TEST(LatencyDistribution, ConstantAlwaysSameValue)
{
  auto d = LatencyDistribution::constant(5'000'000);
  std::mt19937_64 rng(42);
  for (int i = 0; i < 100; ++i)
  {
    EXPECT_EQ(d.sample(rng), 5'000'000);
  }
}

TEST(LatencyDistribution, UniformInBounds)
{
  auto d = LatencyDistribution::uniform(1'000'000, 10'000'000);
  std::mt19937_64 rng(42);
  for (int i = 0; i < 1000; ++i)
  {
    int64_t s = d.sample(rng);
    EXPECT_GE(s, 1'000'000);
    EXPECT_LE(s, 10'000'000);
  }
}

TEST(LatencyDistribution, LognormalHonoursMedianWithin10Percent)
{
  // sigma=0.5, median=5ms. Sample 10k draws; recovered median should
  // sit near the configured value.
  auto d = LatencyDistribution::lognormal(5'000'000, 0.5);
  std::mt19937_64 rng(42);
  std::vector<int64_t> samples;
  samples.reserve(10000);
  for (int i = 0; i < 10000; ++i)
  {
    samples.push_back(d.sample(rng));
  }
  const double recovered = quantile(samples, 0.5);
  EXPECT_NEAR(recovered, 5'000'000.0, 5'000'000.0 * 0.1);
}

TEST(LatencyDistribution, LognormalTailExceedsUniformAtSameMedian)
{
  // Same median, but lognormal p99 should overshoot a uniform [base,
  // 2*base] tail materially.
  std::mt19937_64 rng(42);
  auto uni = LatencyDistribution::uniform(2'000'000, 8'000'000);  // median 5ms
  auto log = LatencyDistribution::lognormal(5'000'000, 0.8);

  std::vector<int64_t> uniS, logS;
  uniS.reserve(10000);
  logS.reserve(10000);
  for (int i = 0; i < 10000; ++i)
  {
    uniS.push_back(uni.sample(rng));
    logS.push_back(log.sample(rng));
  }
  const double uniP99 = quantile(uniS, 0.99);
  const double logP99 = quantile(logS, 0.99);
  EXPECT_GT(logP99, uniP99 * 1.5);
}

TEST(LatencyDistribution, EmpiricalRedrawsFromHistogram)
{
  std::vector<int64_t> samplesIn = {1'000'000, 1'000'000, 1'000'000, 50'000'000};
  auto d = LatencyDistribution::empirical(samplesIn);
  std::mt19937_64 rng(42);
  int big = 0;
  for (int i = 0; i < 1000; ++i)
  {
    if (d.sample(rng) >= 50'000'000)
    {
      ++big;
    }
  }
  // ~250 of 1000 expected; tolerate 100..400.
  EXPECT_GT(big, 100);
  EXPECT_LT(big, 400);
}

TEST(LatencyDistribution, BurstCorrelationProducesAutocorrelation)
{
  auto independent = LatencyDistribution::lognormal(5'000'000, 0.7);
  auto correlated = LatencyDistribution::lognormal(5'000'000, 0.7);
  correlated.setBurstCorrelation(0.9);

  std::mt19937_64 rng(42);
  std::vector<int64_t> indSamples, corSamples;
  indSamples.reserve(2000);
  corSamples.reserve(2000);
  for (int i = 0; i < 2000; ++i)
  {
    indSamples.push_back(independent.sample(rng));
  }
  rng.seed(42);
  for (int i = 0; i < 2000; ++i)
  {
    corSamples.push_back(correlated.sample(rng));
  }
  const double indRho = lag1_autocorr(indSamples);
  const double corRho = lag1_autocorr(corSamples);
  // Independent should be near zero; correlated should be materially higher.
  EXPECT_LT(std::abs(indRho), 0.1);
  EXPECT_GT(corRho, 0.3);
}

TEST(LatencyDistribution, ZeroBurstFallsBackToIndependent)
{
  auto d = LatencyDistribution::lognormal(5'000'000, 0.5);
  d.setBurstCorrelation(0.0);
  std::mt19937_64 rng(42);
  std::vector<int64_t> samples;
  samples.reserve(2000);
  for (int i = 0; i < 2000; ++i)
  {
    samples.push_back(d.sample(rng));
  }
  EXPECT_LT(std::abs(lag1_autocorr(samples)), 0.1);
}

TEST(LatencyDistribution, MedianAccessor)
{
  EXPECT_EQ(LatencyDistribution::constant(123).medianNs(), 123);
  EXPECT_EQ(LatencyDistribution::uniform(100, 300).medianNs(), 200);
  EXPECT_EQ(LatencyDistribution::lognormal(7'000'000, 0.5).medianNs(), 7'000'000);
  EXPECT_EQ(LatencyDistribution::empirical({1, 2, 3, 4, 5}).medianNs(), 3);
}

// Burst correlation changes which acks follow each other, not how often a slow
// one comes: the draws keep the recording's mean, shares and maximum.
TEST(LatencyDistribution, EmpiricalBurstKeepsTheRecordedDistribution)
{
  const auto recording = recordingWithATail();
  for (double rho : {0.0, 0.4, 0.9})
  {
    SCOPED_TRACE(rho);
    const auto drawn = drawEmpirical(recording, rho, 200'000);
    EXPECT_NEAR(mean(drawn), mean(recording), 4.0 * kMs);
    EXPECT_NEAR(shareAtLeast(drawn, 50 * kMs), 0.10, 0.015);
    EXPECT_NEAR(shareAtLeast(drawn, 1000 * kMs), 0.01, 0.004);
    EXPECT_EQ(*std::max_element(drawn.begin(), drawn.end()), 1000 * kMs);
    EXPECT_EQ(quantile(drawn, 0.5), 1.0 * kMs);
  }
}

TEST(LatencyDistribution, EmpiricalBurstMakesNeighboursAlikeAsRhoGrows)
{
  // Over evenly spaced recordings a draw is its rank, and the ranks of two
  // normals correlated by rho correlate by 6/pi * asin(rho/2).
  std::vector<int64_t> even(100);
  std::iota(even.begin(), even.end(), 1);
  for (double rho : {0.0, 0.4, 0.9})
  {
    SCOPED_TRACE(rho);
    EXPECT_NEAR(lag1_autocorr(drawEmpirical(even, rho, 100'000)),
                6.0 / std::numbers::pi * std::asin(rho / 2.0), 0.03);
  }

  // How often a slow ack follows a slow one: one time in ten when the draws
  // are independent.
  auto slowAfterSlow = [](double rho)
  {
    const auto drawn = drawEmpirical(recordingWithATail(), rho, 200'000);
    int slow = 0, again = 0;
    for (size_t i = 1; i < drawn.size(); ++i)
    {
      if (drawn[i - 1] >= 50 * kMs)
      {
        ++slow;
        again += drawn[i] >= 50 * kMs ? 1 : 0;
      }
    }
    return static_cast<double>(again) / static_cast<double>(slow);
  };
  const double independent = slowAfterSlow(0.0);
  const double some = slowAfterSlow(0.4);
  const double strong = slowAfterSlow(0.9);
  EXPECT_NEAR(independent, 0.10, 0.03);
  EXPECT_GT(some, independent + 0.05);
  EXPECT_GT(strong, some + 0.2);
}

TEST(LatencyDistribution, EmpiricalBurstReturnsEachRecordedValueAndNoOther)
{
  const std::vector<int64_t> recording = {70, 3, 900, 12, 55};
  for (double rho : {0.4, 0.9})
  {
    SCOPED_TRACE(rho);
    const auto drawn = drawEmpirical(recording, rho, 100'000);
    EXPECT_EQ(std::set<int64_t>(drawn.begin(), drawn.end()),
              std::set<int64_t>(recording.begin(), recording.end()));
    for (int64_t value : recording)
    {
      EXPECT_NEAR(static_cast<double>(std::count(drawn.begin(), drawn.end(), value)) / 100'000.0,
                  0.2, 0.03)
          << value;
    }
  }
}

TEST(LatencyDistribution, EmpiricalBurstDoesNotDependOnTheOrderOfTheRecording)
{
  const auto recording = recordingWithATail();
  auto ascending = recording;
  std::sort(ascending.begin(), ascending.end());
  const std::vector<int64_t> descending(ascending.rbegin(), ascending.rend());
  for (double rho : {0.4, 0.9})
  {
    SCOPED_TRACE(rho);
    const auto drawn = drawEmpirical(recording, rho, 5'000);
    EXPECT_EQ(drawn, drawEmpirical(ascending, rho, 5'000));
    EXPECT_EQ(drawn, drawEmpirical(descending, rho, 5'000));
  }
}

// Without burst correlation a draw is one uniform pick from the recording, in
// the order it was recorded, also after a run with bursts.
TEST(LatencyDistribution, EmpiricalWithoutBurstPicksUniformlyFromTheRecording)
{
  const std::vector<int64_t> recording = {70, 3, 900, 12, 55, 3, 41};
  auto d = LatencyDistribution::empirical(recording);
  std::mt19937_64 rng(42);
  std::mt19937_64 same(42);
  auto pick = [&]
  {
    std::uniform_int_distribution<size_t> index(0, recording.size() - 1);
    return recording[index(same)];
  };
  for (int i = 0; i < 1000; ++i)
  {
    ASSERT_EQ(d.sample(rng), pick()) << i;
  }
  EXPECT_TRUE(rng == same) << "a draw takes no more from the generator than the pick";

  d.setBurstCorrelation(0.9);
  for (int i = 0; i < 100; ++i)
  {
    d.sample(rng);
  }
  d.setBurstCorrelation(0.0);
  same = rng;
  for (int i = 0; i < 1000; ++i)
  {
    ASSERT_EQ(d.sample(rng), pick()) << i;
  }
}

TEST(LatencyDistribution, EmpiricalOfOneSampleOrNone)
{
  for (double rho : {0.0, 0.4, 0.9, 1.0})
  {
    SCOPED_TRACE(rho);
    EXPECT_EQ(drawEmpirical({7 * kMs}, rho, 1000), std::vector<int64_t>(1000, 7 * kMs));
    EXPECT_EQ(drawEmpirical({}, rho, 1000), std::vector<int64_t>(1000, 0));
  }
  EXPECT_EQ(LatencyDistribution::empirical({7 * kMs}).medianNs(), 7 * kMs);
  EXPECT_EQ(LatencyDistribution::empirical({}).medianNs(), 0);
}

// At one every draw would repeat the shock before it.
TEST(LatencyDistribution, BurstCorrelationStaysBelowOne)
{
  auto d = LatencyDistribution::empirical({70, 3, 900, 12, 55});
  d.setBurstCorrelation(1.0);
  EXPECT_LT(d.burstCorrelation(), 1.0);
  const auto drawn = drawEmpirical({70, 3, 900, 12, 55}, 1.0, 100'000);
  EXPECT_GT(std::set<int64_t>(drawn.begin(), drawn.end()).size(), 1u);
}

TEST(LatencyDistribution, EmpiricalMedianIsTheMiddleOfTheSortedRecording)
{
  EXPECT_EQ(LatencyDistribution::empirical({70, 3, 900, 12, 55}).medianNs(), 55);
  EXPECT_EQ(LatencyDistribution::empirical({40, 10, 30, 20}).medianNs(), 30)
      << "the upper of the two middle ones";
  EXPECT_EQ(LatencyDistribution::empirical({5, -8, -2}).medianNs(), 0)
      << "a negative sample counts as zero";
  auto bursty = LatencyDistribution::empirical(recordingWithATail());
  bursty.setBurstCorrelation(0.9);
  EXPECT_EQ(bursty.medianNs(), 1 * kMs);
}

// A series can begin inside a slow burst: its first draw is spread like an
// independent one, not gathered around the median.
TEST(LatencyDistribution, FirstDrawOfABurstIsSpreadLikeAnIndependentOne)
{
  for (const auto& [name, d] : randomKinds())
  {
    const auto independent = drawsAt(1, d, 0.0);
    for (double rho : {0.6, 0.9, 0.99})
    {
      SCOPED_TRACE(name + ", rho " + std::to_string(rho));
      EXPECT_LT(distance(drawsAt(1, d, rho), independent), 0.03);
    }
  }
}

TEST(LatencyDistribution, LaterDrawsOfABurstAreSpreadLikeTheFirst)
{
  for (const auto& [name, d] : randomKinds())
  {
    if (d.kind() == LatencyDistribution::Kind::Uniform)
    {
      continue;  // a sum of uniform shocks is not uniform
    }
    for (double rho : {0.6, 0.9})
    {
      const auto first = drawsAt(1, d, rho);
      for (int index : {2, 5, 30})
      {
        SCOPED_TRACE(name + ", rho " + std::to_string(rho) + ", draw " + std::to_string(index));
        EXPECT_LT(distance(drawsAt(index, d, rho), first), 0.03);
      }
    }
  }
}

TEST(LatencyDistribution, RestartBeginsANewSeries)
{
  for (const auto& kind : randomKinds())
  {
    SCOPED_TRACE(kind.first);
    LatencyDistribution d = kind.second;
    d.setBurstCorrelation(0.9);
    const auto series = [&d]
    {
      std::mt19937_64 rng(42);
      std::vector<int64_t> out;
      for (int i = 0; i < 100; ++i)
      {
        out.push_back(d.sample(rng));
      }
      return out;
    };
    const auto first = series();
    EXPECT_NE(series(), first) << "correlated with the series before it";
    d.restart();
    EXPECT_EQ(series(), first);
  }
}

TEST(LatencyDistribution, InstantMeansThatEveryDrawIsZero)
{
  using D = LatencyDistribution;
  const std::vector<std::pair<std::string, D>> instant = {
      {"default", D{}},
      {"constant 0", D::constant(0)},
      {"constant -5", D::constant(-5)},
      {"uniform 0 to 0", D::uniform(0, 0)},
      {"uniform -10 to -1", D::uniform(-10, -1)},
      {"uniform -10 to 0", D::uniform(-10, 0)},
      {"empty recording", D::empirical({})},
      {"recording of zeros", D::empirical({0, 0, 0})},
      {"recording of nothing above zero", D::empirical({-7, 0, -1})}};
  const std::vector<std::pair<std::string, D>> delayed = {
      {"constant 1", D::constant(1)},
      {"uniform -10 to 10", D::uniform(-10, 10)},
      {"uniform 0 to 1", D::uniform(0, 1)},
      {"uniform 3 to 3", D::uniform(3, 3)},
      {"lognormal", D::lognormal(5 * kMs, 0.5)},
      {"recording of mostly zeros", D::empirical({0, 9, 0, 0, 0})}};
  for (bool expected : {true, false})
  {
    for (auto [name, d] : expected ? instant : delayed)
    {
      EXPECT_EQ(d.isInstant(), expected) << name;
      for (double rho : {0.0, 0.9})
      {
        SCOPED_TRACE(name + ", rho " + std::to_string(rho));
        d.setBurstCorrelation(rho);
        std::mt19937_64 rng(42);
        int64_t lowest = 0, highest = 0;
        for (int i = 0; i < 10'000; ++i)
        {
          const int64_t ns = d.sample(rng);
          lowest = std::min(lowest, ns);
          highest = std::max(highest, ns);
        }
        EXPECT_EQ(lowest, 0) << "a draw is never negative";
        EXPECT_EQ(highest == 0, expected);
      }
    }
  }
}

TEST(LatencyDistribution, UniformBelowZeroIsCutAtZero)
{
  auto d = LatencyDistribution::uniform(-10, 10);
  std::mt19937_64 rng(42);
  std::set<int64_t> drawn;
  for (int i = 0; i < 10'000; ++i)
  {
    drawn.insert(d.sample(rng));
  }
  EXPECT_EQ(drawn, (std::set<int64_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}));
  EXPECT_EQ(d.medianNs(), 5);
  EXPECT_EQ(LatencyDistribution::constant(-5).medianNs(), 0);
}
