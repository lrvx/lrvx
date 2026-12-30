/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/optimization_stats.h"

#include <gtest/gtest.h>
#include <cmath>
#include <filesystem>
#include <limits>

using namespace lrvx;

class OptimizationStatsTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _test_dir = std::filesystem::temp_directory_path() / "lrvx_opt_stats_test";
    std::filesystem::remove_all(_test_dir);
    std::filesystem::create_directories(_test_dir);
  }

  void TearDown() override { std::filesystem::remove_all(_test_dir); }

  std::filesystem::path _test_dir;
};

// detail::mean tests
TEST_F(OptimizationStatsTest, MeanEmpty)
{
  std::vector<double> empty;
  EXPECT_DOUBLE_EQ(detail::mean(empty), 0.0);
}

TEST_F(OptimizationStatsTest, MeanSingleValue)
{
  std::vector<double> single = {42.0};
  EXPECT_DOUBLE_EQ(detail::mean(single), 42.0);
}

TEST_F(OptimizationStatsTest, MeanMultipleValues)
{
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0};
  EXPECT_DOUBLE_EQ(detail::mean(values), 3.0);
}

TEST_F(OptimizationStatsTest, MeanNegativeValues)
{
  std::vector<double> values = {-10.0, 0.0, 10.0};
  EXPECT_DOUBLE_EQ(detail::mean(values), 0.0);
}

// detail::variance tests
TEST_F(OptimizationStatsTest, VarianceEmpty)
{
  std::vector<double> empty;
  EXPECT_DOUBLE_EQ(detail::variance(empty), 0.0);
}

TEST_F(OptimizationStatsTest, VarianceSingleValue)
{
  std::vector<double> single = {42.0};
  EXPECT_DOUBLE_EQ(detail::variance(single), 0.0);
}

TEST_F(OptimizationStatsTest, VarianceUniform)
{
  std::vector<double> values = {5.0, 5.0, 5.0, 5.0};
  EXPECT_DOUBLE_EQ(detail::variance(values), 0.0);
}

TEST_F(OptimizationStatsTest, VarianceKnownValue)
{
  // 1, 2, 3, 4, 5 -> mean=3, variance = ((4+1+0+1+4)/4) = 2.5 (sample variance)
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0};
  EXPECT_DOUBLE_EQ(detail::variance(values), 2.5);
}

// detail::stddev tests
TEST_F(OptimizationStatsTest, StddevEmpty)
{
  std::vector<double> empty;
  EXPECT_DOUBLE_EQ(detail::stddev(empty), 0.0);
}

TEST_F(OptimizationStatsTest, StddevKnownValue)
{
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0};
  EXPECT_DOUBLE_EQ(detail::stddev(values), std::sqrt(2.5));
}

// Mock params for testing
struct MockParams
{
  int fastPeriod{10};
  int slowPeriod{20};

  std::string toString() const
  {
    return "fast=" + std::to_string(fastPeriod) + ",slow=" + std::to_string(slowPeriod);
  }
};

// extractMetric tests
TEST_F(OptimizationStatsTest, ExtractMetricSharpe)
{
  std::vector<OptimizationResult<MockParams>> results;

  OptimizationResult<MockParams> r1;
  r1.stats.sharpeRatio = 1.5;
  results.push_back(r1);

  OptimizationResult<MockParams> r2;
  r2.stats.sharpeRatio = 2.0;
  results.push_back(r2);

  OptimizationResult<MockParams> r3;
  r3.stats.sharpeRatio = 0.5;
  results.push_back(r3);

  auto values = extractMetric(results, RankMetric::SharpeRatio);
  ASSERT_EQ(values.size(), 3);
  EXPECT_DOUBLE_EQ(values[0], 1.5);
  EXPECT_DOUBLE_EQ(values[1], 2.0);
  EXPECT_DOUBLE_EQ(values[2], 0.5);
}

TEST_F(OptimizationStatsTest, ExtractMetricWinRate)
{
  std::vector<OptimizationResult<MockParams>> results;

  OptimizationResult<MockParams> r1;
  r1.stats.winRate = 0.6;
  results.push_back(r1);

  OptimizationResult<MockParams> r2;
  r2.stats.winRate = 0.55;
  results.push_back(r2);

  auto values = extractMetric(results, RankMetric::WinRate);
  ASSERT_EQ(values.size(), 2);
  EXPECT_DOUBLE_EQ(values[0], 0.6);
  EXPECT_DOUBLE_EQ(values[1], 0.55);
}

TEST_F(OptimizationStatsTest, ExtractMetricAllTypes)
{
  std::vector<OptimizationResult<MockParams>> results;

  OptimizationResult<MockParams> r;
  r.stats.sharpeRatio = 1.0;
  r.stats.sortinoRatio = 1.5;
  r.stats.calmarRatio = 2.0;
  r.stats.netPnl = 1000.0;
  r.stats.maxDrawdown = 100.0;
  r.stats.winRate = 0.6;
  r.stats.profitFactor = 2.5;
  results.push_back(r);

  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::SharpeRatio)[0], 1.0);
  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::SortinoRatio)[0], 1.5);
  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::CalmarRatio)[0], 2.0);
  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::TotalReturn)[0], 1000.0);
  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::MaxDrawdown)[0], 100.0);
  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::WinRate)[0], 0.6);
  EXPECT_DOUBLE_EQ(extractMetric(results, RankMetric::ProfitFactor)[0], 2.5);
}

// Mock grid for testing
struct MockGrid
{
  std::vector<MockParams> params;

  size_t totalCombinations() const { return params.size(); }
  MockParams operator[](size_t i) const { return params[i]; }
};

using MockStats = OptimizationStatistics<MockParams, MockGrid>;

// Correlation tests
TEST_F(OptimizationStatsTest, CorrelationPerfectPositive)
{
  std::vector<double> x = {1.0, 2.0, 3.0, 4.0, 5.0};
  std::vector<double> y = {2.0, 4.0, 6.0, 8.0, 10.0};

  double corr = MockStats::correlation(x, y);
  EXPECT_NEAR(corr, 1.0, 1e-10);
}

TEST_F(OptimizationStatsTest, CorrelationPerfectNegative)
{
  std::vector<double> x = {1.0, 2.0, 3.0, 4.0, 5.0};
  std::vector<double> y = {10.0, 8.0, 6.0, 4.0, 2.0};

  double corr = MockStats::correlation(x, y);
  EXPECT_NEAR(corr, -1.0, 1e-10);
}

TEST_F(OptimizationStatsTest, CorrelationZero)
{
  std::vector<double> x = {1.0, 2.0, 3.0, 4.0, 5.0};
  std::vector<double> y = {5.0, 5.0, 5.0, 5.0, 5.0};  // No variance

  double corr = MockStats::correlation(x, y);
  EXPECT_DOUBLE_EQ(corr, 0.0);
}

TEST_F(OptimizationStatsTest, CorrelationConstantDecimalSeries)
{
  std::vector<double> x(10, 0.1);
  std::vector<double> y(10, 0.7);

  EXPECT_DOUBLE_EQ(MockStats::correlation(x, y), 0.0);
  EXPECT_DOUBLE_EQ(MockStats::correlation(x, x), 0.0);
}

TEST_F(OptimizationStatsTest, CorrelationDifferentSizes)
{
  std::vector<double> x = {1.0, 2.0, 3.0};
  std::vector<double> y = {1.0, 2.0};

  double corr = MockStats::correlation(x, y);
  EXPECT_DOUBLE_EQ(corr, 0.0);
}

TEST_F(OptimizationStatsTest, CorrelationEmpty)
{
  std::vector<double> x;
  std::vector<double> y;

  double corr = MockStats::correlation(x, y);
  EXPECT_DOUBLE_EQ(corr, 0.0);
}

TEST_F(OptimizationStatsTest, CorrelationTimestampsInNanoseconds)
{
  std::vector<double> x(100);
  std::vector<double> y(100);
  for (std::size_t i = 0; i < x.size(); ++i)
  {
    x[i] = 1'700'000'000'000'000'000.0 + static_cast<double>(i) * 1'000'000'000.0;
    y[i] = static_cast<double>(i);
  }

  EXPECT_NEAR(MockStats::correlation(x, y), 1.0, 1e-12);

  for (std::size_t i = 0; i < y.size(); ++i)
  {
    y[i] = 100.0 - static_cast<double>(i);
  }
  EXPECT_NEAR(MockStats::correlation(x, y), -1.0, 1e-12);
}

TEST_F(OptimizationStatsTest, CorrelationLargeMagnitudeNoOverflow)
{
  std::vector<double> x(100);
  std::vector<double> y(100);
  for (std::size_t i = 0; i < x.size(); ++i)
  {
    const double step = static_cast<double>(i) * 1e90;
    x[i] = 1e100 + step;
    y[i] = 2e100 + 2.0 * step;
  }

  double corr = MockStats::correlation(x, y);
  EXPECT_LE(corr, 1.0);
  EXPECT_GE(corr, -1.0);
  EXPECT_NEAR(corr, 1.0, 1e-10);
}

TEST_F(OptimizationStatsTest, CorrelationNaNIsNaN)
{
  std::vector<double> x = {1.0, 2.0, std::numeric_limits<double>::quiet_NaN(), 4.0};
  std::vector<double> y = {1.0, 2.0, 3.0, 4.0};

  double corr = MockStats::correlation(x, y);
  EXPECT_TRUE(std::isnan(corr));
}

// Permutation test
TEST_F(OptimizationStatsTest, PermutationTestIdenticalGroups)
{
  std::vector<double> group1 = {1.0, 2.0, 3.0, 4.0, 5.0};
  std::vector<double> group2 = {1.0, 2.0, 3.0, 4.0, 5.0};

  double pValue = MockStats::permutationTest(group1, group2, 1000);
  // Identical groups should have p-value = 1.0 (no significant difference)
  EXPECT_NEAR(pValue, 1.0, 0.05);
}

TEST_F(OptimizationStatsTest, PermutationTestDifferentGroups)
{
  std::vector<double> group1 = {1.0, 2.0, 3.0, 4.0, 5.0};
  std::vector<double> group2 = {100.0, 101.0, 102.0, 103.0, 104.0};

  double pValue = MockStats::permutationTest(group1, group2, 1000);
  // Very different groups should have low p-value
  EXPECT_LT(pValue, 0.05);
}

TEST_F(OptimizationStatsTest, PermutationTestEmptyGroups)
{
  std::vector<double> group1;
  std::vector<double> group2 = {1.0, 2.0};

  // No data has no p-value (#888)
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(group1, group2, 100)));
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(group2, group1, 100)));
}

// Bootstrap CI
TEST_F(OptimizationStatsTest, BootstrapCIEmpty)
{
  std::vector<double> empty;
  auto ci = MockStats::bootstrapCI(empty, 0.95, 100);

  EXPECT_TRUE(std::isnan(ci.lower));
  EXPECT_TRUE(std::isnan(ci.median));
  EXPECT_TRUE(std::isnan(ci.upper));
}

TEST_F(OptimizationStatsTest, BootstrapCISingleValue)
{
  std::vector<double> single = {42.0};
  auto ci = MockStats::bootstrapCI(single, 0.95, 100);

  EXPECT_DOUBLE_EQ(ci.lower, 42.0);
  EXPECT_DOUBLE_EQ(ci.median, 42.0);
  EXPECT_DOUBLE_EQ(ci.upper, 42.0);
}

TEST_F(OptimizationStatsTest, BootstrapCIMultipleValues)
{
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0};
  auto ci = MockStats::bootstrapCI(values, 0.95, 1000);

  // Mean is 5.5, CI should contain it
  EXPECT_LT(ci.lower, 5.5);
  EXPECT_GT(ci.upper, 5.5);
  EXPECT_NEAR(ci.median, 5.5, 1.0);

  // Lower should be less than upper
  EXPECT_LT(ci.lower, ci.upper);
}

// === determinism, add-one p-value correction, OOB safety ===

// Before the fix, both permutationTest and bootstrapCI seeded their RNG from
// `std::random_device` inside the function body -- the same call on the same
// data could read differently on every invocation. The reproducer (`det2.cpp`
// in the audit) called permutationTest 200 times on identical, well-mixed
// data at the p<0.001 decision threshold and got "significant" 129 times and
// "not significant" 71 times. With a fixed default seed, repeated calls on
// identical input must now be bit-for-bit identical.
TEST_F(OptimizationStatsTest, PermutationTestIsDeterministicAcrossCalls)
{
  std::vector<double> group1 = {1.0, 5.0, 2.0, 9.0, 3.0, 7.0, 4.0, 6.0};
  std::vector<double> group2 = {2.0, 6.0, 3.0, 8.0, 1.0, 9.0, 5.0, 4.0};

  const double first = MockStats::permutationTest(group1, group2, 2000);
  for (int i = 0; i < 20; ++i)
  {
    EXPECT_DOUBLE_EQ(MockStats::permutationTest(group1, group2, 2000), first);
  }
}

TEST_F(OptimizationStatsTest, BootstrapCIIsDeterministicAcrossCalls)
{
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0};

  const auto first = MockStats::bootstrapCI(values, 0.95, 500);
  for (int i = 0; i < 20; ++i)
  {
    const auto ci = MockStats::bootstrapCI(values, 0.95, 500);
    EXPECT_DOUBLE_EQ(ci.lower, first.lower);
    EXPECT_DOUBLE_EQ(ci.median, first.median);
    EXPECT_DOUBLE_EQ(ci.upper, first.upper);
  }
}

// A caller who explicitly wants independent resamples across calls can still
// get them by varying the seed.
TEST_F(OptimizationStatsTest, PermutationTestSeedParameterVariesResampling)
{
  std::vector<double> group1 = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0};
  std::vector<double> group2 = {3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0};

  bool sawDifference = false;
  double first = MockStats::permutationTest(group1, group2, 300, /*seed=*/0);
  for (std::uint64_t seed = 1; seed <= 8; ++seed)
  {
    if (MockStats::permutationTest(group1, group2, 300, seed) != first)
    {
      sawDifference = true;
      break;
    }
  }
  // Guards against the seed parameter being silently ignored: at least one
  // of a handful of different seeds must resample differently.
  EXPECT_TRUE(sawDifference);
}

// A permutation test can never honestly report p == 0.0: the observed
// arrangement is itself one of the numPermutations + 1 possible outcomes
// under the null. The old code returned extremeCount / numPermutations,
// which hits exactly 0.0 whenever no shuffled arrangement sampled is as
// extreme as the observed one -- routine for well-separated groups, where
// very few of the possible arrangements tie or exceed the observed split.
TEST_F(OptimizationStatsTest, PermutationTestNeverReturnsExactZero)
{
  std::vector<double> group1 = {1.0, 2.0, 3.0};
  std::vector<double> group2 = {100.0, 101.0, 102.0, 103.0, 104.0, 105.0, 106.0};

  const double pValue = MockStats::permutationTest(group1, group2, 500);
  // The add-one correction guarantees p >= 1/(numPermutations + 1) > 0 no
  // matter how few (including zero) sampled arrangements are as extreme as
  // the observed one -- the old formula (extremeCount / numPermutations)
  // returns exactly 0.0 whenever the sample happens to contain zero such
  // arrangements, which is the common case here.
  EXPECT_GT(pValue, 0.0);
  EXPECT_GE(pValue, 1.0 / 501.0 - 1e-12);
}

// confidenceLevel == 1.0 must not read past the end of the sorted
// bootstrap-means buffer (a confirmed ASan heap-buffer-overflow before the
// fix: upperIdx == numSamples).
TEST_F(OptimizationStatsTest, BootstrapCIConfidenceLevelOneDoesNotReadOutOfBounds)
{
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0};
  auto ci = MockStats::bootstrapCI(values, /*confidenceLevel=*/1.0, 100);
  EXPECT_LE(ci.lower, ci.median);
  EXPECT_LE(ci.median, ci.upper);
}

// numSamples == 0 must not crash (a confirmed SEGV before the fix:
// indexing into an empty bootstrapMeans vector).
TEST_F(OptimizationStatsTest, BootstrapCIZeroSamplesReturnsNaNInsteadOfCrashing)
{
  std::vector<double> values = {1.0, 2.0, 3.0};
  auto ci = MockStats::bootstrapCI(values, 0.95, /*numSamples=*/0);
  EXPECT_TRUE(std::isnan(ci.lower));
  EXPECT_TRUE(std::isnan(ci.median));
  EXPECT_TRUE(std::isnan(ci.upper));
}

// #888: one NaN made the observed difference NaN, every comparison with it
// false, and the p-value the strongest possible result.
TEST_F(OptimizationStatsTest, PermutationTestNaNInEitherGroupGivesNaN)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  std::vector<double> clean = {0.1, -0.2, 0.3, 0.05, -0.1};
  std::vector<double> withNaN = {0.1, -0.2, nan, 0.05, -0.1};

  EXPECT_TRUE(std::isnan(MockStats::permutationTest(withNaN, clean, 1000)));
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(clean, withNaN, 1000)));
}

// An infinity made the observed difference and every shuffled one infinite
// (or NaN), and the test still reported a p-value.
TEST_F(OptimizationStatsTest, PermutationTestInfinityInEitherGroupGivesNaN)
{
  const double inf = std::numeric_limits<double>::infinity();
  std::vector<double> clean = {0.1, -0.2, 0.3, 0.05, -0.1};
  std::vector<double> withInf = {0.1, -0.2, inf, 0.05, -0.1};
  std::vector<double> withNegInf = {0.1, -inf, 0.3, 0.05, -0.1};

  EXPECT_TRUE(std::isnan(MockStats::permutationTest(withInf, clean, 1000)));
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(clean, withInf, 1000)));
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(withInf, withInf, 1000)));
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(withNegInf, clean, 1000)));
}

TEST_F(OptimizationStatsTest, PermutationTestZeroPermutationsGivesNaN)
{
  std::vector<double> group1 = {1.0, 2.0, 3.0};
  std::vector<double> group2 = {4.0, 5.0, 6.0};
  EXPECT_TRUE(std::isnan(MockStats::permutationTest(group1, group2, 0)));
}

// Two groups far apart: no shuffle is as extreme as the observed split, so
// the p-value is the smallest one, 1 / (n + 1), and not 0.
TEST_F(OptimizationStatsTest, PermutationTestFarApartGroupsGivesOneOverNPlusOne)
{
  std::vector<double> group1;
  std::vector<double> group2;
  for (int i = 0; i < 50; ++i)
  {
    group1.push_back(0.01 * i);
    group2.push_back(100.0 + 0.01 * i);
  }
  EXPECT_DOUBLE_EQ(MockStats::permutationTest(group1, group2, 1000), 1.0 / 1001.0);
}

TEST_F(OptimizationStatsTest, BootstrapCINaNGivesNaN)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  std::vector<double> values = {1.0, 2.0, nan, 4.0, 5.0};
  auto ci = MockStats::bootstrapCI(values, 0.95, 1000);
  EXPECT_TRUE(std::isnan(ci.lower));
  EXPECT_TRUE(std::isnan(ci.median));
  EXPECT_TRUE(std::isnan(ci.upper));
}

// inf and -inf in one sample make its mean NaN, and sorting NaNs is undefined.
TEST_F(OptimizationStatsTest, BootstrapCIInfinityGivesNaN)
{
  const double inf = std::numeric_limits<double>::infinity();
  for (const std::vector<double>& values :
       {std::vector<double>{1.0, inf, 3.0, 4.0}, std::vector<double>{1.0, -inf, 3.0, 4.0},
        std::vector<double>{1.0, inf, -inf, 4.0}})
  {
    auto ci = MockStats::bootstrapCI(values, 0.95, 1000);
    EXPECT_TRUE(std::isnan(ci.lower));
    EXPECT_TRUE(std::isnan(ci.median));
    EXPECT_TRUE(std::isnan(ci.upper));
  }
}

// A NaN level passed std::clamp unchanged and was then cast to size_t.
TEST_F(OptimizationStatsTest, BootstrapCINaNConfidenceLevelGivesNaN)
{
  std::vector<double> values = {1.0, 2.0, 3.0, 4.0, 5.0};
  auto ci = MockStats::bootstrapCI(values, std::numeric_limits<double>::quiet_NaN(), 1000);
  EXPECT_TRUE(std::isnan(ci.lower));
  EXPECT_TRUE(std::isnan(ci.median));
  EXPECT_TRUE(std::isnan(ci.upper));
}

// The class methods and the Python binding share one implementation, so the
// numbers match exactly. The Python test (python/tests/test_stats_nan.py)
// checks the same data and p-value. The draws
// use mt19937's output only, so the numbers are the same with every
// standard library (std::shuffle gave 692 with libstdc++, 689 with libc++).
TEST_F(OptimizationStatsTest, PermutationTestMatchesSharedImplementation)
{
  std::vector<double> group1 = {0.3, -0.1, 0.2, 0.5, -0.4, 0.1, 0.0, 0.25};
  std::vector<double> group2 = {0.35, 0.2, -0.05, 0.6, 0.1, 0.15, 0.4, 0.05};
  const double pValue = MockStats::permutationTest(group1, group2, 2000);
  EXPECT_DOUBLE_EQ(pValue, stats::permutationTest(group1.data(), group1.size(), group2.data(),
                                                  group2.size(), 2000));
  EXPECT_DOUBLE_EQ(pValue, 743.0 / 2001.0);
}

// Trades that end at a fixed take profit or stop loss: many splits have the same
// difference on paper, and their sums differ in the last digit.
TEST_F(OptimizationStatsTest, PermutationTestCountsResultsThatAreEqualButForRounding)
{
  for (double unit : {1.0, 10.0, 0.1, 1e-6, 1e9})
  {
    std::vector<double> group1(20, 1.7 * unit);
    std::vector<double> group2(20, 1.7 * unit);
    std::fill(group2.begin() + 16, group2.end(), -1.1 * unit);
    // The exact value is 2 * C(20,4) / C(40,4) = 0.1060.
    EXPECT_NEAR(stats::permutationTest(group1.data(), 20, group2.data(), 20, 10000), 0.1060, 0.01)
        << unit;
  }
}

// The observed difference is 0, so every split is at least as large.
TEST_F(OptimizationStatsTest, PermutationTestOfEqualGroupsIsOne)
{
  for (double unit : {1.0, 0.1, 1e-6})
  {
    const std::vector<double> group1 = {0.1 * unit, 0.2 * unit, 0.3 * unit};
    const std::vector<double> group2 = {0.3 * unit, 0.2 * unit, 0.1 * unit};
    EXPECT_DOUBLE_EQ(stats::permutationTest(group1.data(), 3, group2.data(), 3, 1000), 1.0) << unit;
  }
}

TEST_F(OptimizationStatsTest, BootstrapCIIsTheSameWithEveryLibrary)
{
  std::vector<double> values = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  auto ci = MockStats::bootstrapCI(values, 0.95, 1000);
  EXPECT_DOUBLE_EQ(ci.lower, 3.7);
  EXPECT_DOUBLE_EQ(ci.median, 5.5);
  EXPECT_DOUBLE_EQ(ci.upper, 7.3);
}

// printSummary test (just ensure it doesn't crash)
TEST_F(OptimizationStatsTest, PrintSummaryEmpty)
{
  std::vector<OptimizationResult<MockParams>> empty;
  // Should not crash, just log warning
  EXPECT_NO_THROW(MockStats::printSummary(empty));
}

TEST_F(OptimizationStatsTest, PrintSummaryWithResults)
{
  std::vector<OptimizationResult<MockParams>> results;

  for (int i = 0; i < 5; ++i)
  {
    OptimizationResult<MockParams> r;
    r.parameters.fastPeriod = 10 + i;
    r.parameters.slowPeriod = 20 + i;
    r.stats.sharpeRatio = 1.0 + i * 0.1;
    r.stats.sortinoRatio = 1.5 + i * 0.1;
    r.stats.calmarRatio = 2.0 + i * 0.1;
    r.stats.netPnl = 1000.0 + i * 100;
    r.stats.maxDrawdown = 50.0 + i * 5;
    r.stats.winRate = 0.5 + i * 0.02;
    r.stats.totalTrades = 100 + i * 10;
    results.push_back(r);
  }

  EXPECT_NO_THROW(MockStats::printSummary(results));
}

// generateReport test
TEST_F(OptimizationStatsTest, GenerateReportEmpty)
{
  std::vector<OptimizationResult<MockParams>> empty;
  auto reportPath = _test_dir / "empty_report.md";

  // generateReport now reports success/failure via its return value
  // instead of leaving the caller to infer it from the log stream. With a
  // valid (writable) path, opening the file succeeds even for zero results
  // -- the report is headers-only, not absent.
  bool wrote = false;
  EXPECT_NO_THROW(wrote = MockStats::generateReport(empty, reportPath));
  EXPECT_TRUE(wrote);
  ASSERT_TRUE(std::filesystem::exists(reportPath));

  std::ifstream file(reportPath);
  std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  EXPECT_TRUE(content.find("# Optimization Report") != std::string::npos);
  EXPECT_TRUE(content.find("Total combinations: 0") != std::string::npos);
}

TEST_F(OptimizationStatsTest, GenerateReportWithResults)
{
  std::vector<OptimizationResult<MockParams>> results;

  for (int i = 0; i < 15; ++i)
  {
    OptimizationResult<MockParams> r;
    r.parameters.fastPeriod = 10 + i;
    r.parameters.slowPeriod = 20 + i;
    r.stats.sharpeRatio = 1.0 + i * 0.1;
    r.stats.sortinoRatio = 1.5 + i * 0.1;
    r.stats.calmarRatio = 2.0 + i * 0.1;
    r.stats.netPnl = 1000.0 + i * 100;
    r.stats.maxDrawdown = 50.0 + i * 5;
    r.stats.winRate = 0.5 + i * 0.02;
    r.stats.totalTrades = 100 + i * 10;
    results.push_back(r);
  }

  auto reportPath = _test_dir / "report.md";
  MockStats::generateReport(results, reportPath);

  EXPECT_TRUE(std::filesystem::exists(reportPath));

  // Check file content
  std::ifstream file(reportPath);
  std::string content((std::istreambuf_iterator<char>(file)),
                      std::istreambuf_iterator<char>());

  EXPECT_TRUE(content.find("# Optimization Report") != std::string::npos);
  EXPECT_TRUE(content.find("## Top 10 Results") != std::string::npos);
  EXPECT_TRUE(content.find("## Statistics") != std::string::npos);
  EXPECT_TRUE(content.find("Mean Sharpe") != std::string::npos);
}

TEST_F(OptimizationStatsTest, GenerateReportInvalidPath)
{
  std::vector<OptimizationResult<MockParams>> results;
  OptimizationResult<MockParams> r;
  r.stats.sharpeRatio = 1.0;
  results.push_back(r);

  auto invalidPath = "/nonexistent/directory/report.md";
  // Before this fix, the only way to tell a lost report from a
  // written one was to notice the ERROR line in the log stream -- the
  // function returned void either way. It must now report failure via its
  // return value, and the file must genuinely not have been created.
  bool wrote = true;
  EXPECT_NO_THROW(wrote = MockStats::generateReport(results, invalidPath));
  EXPECT_FALSE(wrote);
  EXPECT_FALSE(std::filesystem::exists(invalidPath));
}
