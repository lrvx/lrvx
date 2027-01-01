/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/indicator/ichimoku.h"
#include "lrvx/indicator/indicator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace lrvx::indicator;

static_assert(HasPeriod<Ichimoku>);

namespace
{

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

uint64_t bitsOf(double v)
{
  uint64_t b = 0;
  std::memcpy(&b, &v, sizeof b);
  return b;
}

void expectSameBits(double a, double b, const char* label, size_t idx)
{
  if (std::isnan(a) && std::isnan(b))
  {
    return;
  }
  EXPECT_EQ(bitsOf(a), bitsOf(b)) << label << " at bar " << idx << " (" << a << " vs " << b << ")";
}

void expectNearOrNaN(double got, double want, double tol, const char* label, size_t idx)
{
  if (std::isnan(want))
  {
    EXPECT_TRUE(std::isnan(got)) << label << " at bar " << idx << " expected NaN, got " << got;
    return;
  }
  ASSERT_FALSE(std::isnan(got)) << label << " at bar " << idx << " expected " << want
                                << ", got NaN";
  EXPECT_NEAR(got, want, tol) << label << " at bar " << idx;
}

IchimokuResult naiveIchimoku(const std::vector<double>& high, const std::vector<double>& low,
                             size_t tenkanPeriod, size_t kijunPeriod, size_t senkouBPeriod)
{
  const size_t n = high.size();
  IchimokuResult out;
  out.tenkan.assign(n, kNaN);
  out.kijun.assign(n, kNaN);
  out.spanA.assign(n, kNaN);
  out.spanB.assign(n, kNaN);

  if (tenkanPeriod == 0 || kijunPeriod == 0 || senkouBPeriod == 0)
  {
    return out;
  }

  const size_t maxPeriod = std::max({tenkanPeriod, kijunPeriod, senkouBPeriod});
  auto windowMid = [&](size_t i, size_t p) -> double
  {
    double hh = -std::numeric_limits<double>::infinity();
    double ll = std::numeric_limits<double>::infinity();
    for (size_t j = i + 1 - p; j <= i; ++j)
    {
      if (std::isnan(high[j]) || std::isnan(low[j]))
      {
        return kNaN;
      }
      hh = std::max(hh, high[j]);
      ll = std::min(ll, low[j]);
    }
    return (hh + ll) * 0.5;
  };

  for (size_t i = maxPeriod - 1; i < n; ++i)
  {
    bool anyNan = false;
    for (size_t j = i + 1 - maxPeriod; j <= i; ++j)
    {
      if (std::isnan(high[j]) || std::isnan(low[j]))
      {
        anyNan = true;
        break;
      }
    }
    if (anyNan)
    {
      continue;
    }
    const double t = windowMid(i, tenkanPeriod);
    const double k = windowMid(i, kijunPeriod);
    const double sb = windowMid(i, senkouBPeriod);
    out.tenkan[i] = t;
    out.kijun[i] = k;
    out.spanA[i] = (t + k) * 0.5;
    out.spanB[i] = sb;
  }
  return out;
}

std::pair<std::vector<double>, std::vector<double>> randomHighLow(size_t n, uint32_t seed)
{
  std::mt19937 rng(seed);
  std::normal_distribution<double> walk(0.0, 1.5);
  std::uniform_real_distribution<double> spread(0.1, 3.0);
  std::vector<double> high(n), low(n);
  double px = 100.0;
  for (size_t i = 0; i < n; ++i)
  {
    px += walk(rng);
    high[i] = px + spread(rng);
    low[i] = px - spread(rng);
  }
  return {high, low};
}

}  // namespace

TEST(Ichimoku, IssueExample)
{
  const std::vector<double> high = {10, 12, 11, 13, 14, 13, 15};
  const std::vector<double> low = {8, 9, 10, 11, 12, 10, 12};

  const std::vector<double> wantTenkan = {kNaN, kNaN, kNaN, 11.5, 12.5, 12.0, 12.5};
  const std::vector<double> wantKijun = {kNaN, kNaN, kNaN, 11.0, 12.0, 12.0, 12.5};
  const std::vector<double> wantSpanA = {kNaN, kNaN, kNaN, 11.25, 12.25, 12.0, 12.5};
  const std::vector<double> wantSpanB = {kNaN, kNaN, kNaN, 10.5, 11.5, 12.0, 12.5};

  Ichimoku ind(2, 3, 4);
  const auto r = ind.compute(high, low);
  for (size_t i = 0; i < high.size(); ++i)
  {
    expectSameBits(r.tenkan[i], wantTenkan[i], "tenkan", i);
    expectSameBits(r.kijun[i], wantKijun[i], "kijun", i);
    expectSameBits(r.spanA[i], wantSpanA[i], "spanA", i);
    expectSameBits(r.spanB[i], wantSpanB[i], "spanB", i);
  }

  EXPECT_EQ(ind.count(), 0u);
  EXPECT_FALSE(ind.ready());
  for (size_t i = 0; i < high.size(); ++i)
  {
    ind.update(high[i], low[i]);
    EXPECT_EQ(ind.count(), i + 1);
    EXPECT_EQ(ind.ready(), i >= 3);
    expectSameBits(ind.tenkanValue(), wantTenkan[i], "stream.tenkan", i);
    expectSameBits(ind.kijunValue(), wantKijun[i], "stream.kijun", i);
    expectSameBits(ind.spanAValue(), wantSpanA[i], "stream.spanA", i);
    expectSameBits(ind.spanBValue(), wantSpanB[i], "stream.spanB", i);
    expectSameBits(ind.value(), wantSpanB[i], "stream.value", i);
  }
}

TEST(Ichimoku, MatchesNaiveRandom)
{
  const auto [high, low] = randomHighLow(300, 1108);
  const auto want = naiveIchimoku(high, low, 9, 26, 52);
  const auto got = Ichimoku(9, 26, 52).compute(high, low);

  for (size_t i = 0; i < high.size(); ++i)
  {
    expectSameBits(got.tenkan[i], want.tenkan[i], "tenkan", i);
    expectSameBits(got.kijun[i], want.kijun[i], "kijun", i);
    expectSameBits(got.spanA[i], want.spanA[i], "spanA", i);
    expectSameBits(got.spanB[i], want.spanB[i], "spanB", i);
  }
}

TEST(Ichimoku, NaNPropagationAndRecovery)
{
  auto [high, low] = randomHighLow(250, 2026);
  // Mid-stream NaN in high only, then in low only, then consecutive NaNs.
  high[70] = kNaN;
  low[140] = kNaN;
  high[190] = kNaN;
  low[191] = kNaN;

  const auto want = naiveIchimoku(high, low, 9, 26, 52);
  const auto got = Ichimoku(9, 26, 52).compute(high, low);

  // Verify every bar matches naive, including full 52-bar NaN withholding and exact recovery.
  for (size_t i = 0; i < high.size(); ++i)
  {
    expectSameBits(got.tenkan[i], want.tenkan[i], "tenkan", i);
    expectSameBits(got.kijun[i], want.kijun[i], "kijun", i);
    expectSameBits(got.spanA[i], want.spanA[i], "spanA", i);
    expectSameBits(got.spanB[i], want.spanB[i], "spanB", i);
  }
  // Explicitly confirm recovery right after the NaN leaves the 52-bar window.
  EXPECT_TRUE(std::isnan(got.tenkan[70 + 51]));
  EXPECT_TRUE(std::isfinite(got.tenkan[70 + 52]));
  EXPECT_TRUE(std::isfinite(got.kijun[70 + 52]));
  EXPECT_TRUE(std::isfinite(got.spanA[70 + 52]));
  EXPECT_TRUE(std::isfinite(got.spanB[70 + 52]));
}

TEST(Ichimoku, ArbitraryPeriodOrdering)
{
  auto [high, low] = randomHighLow(150, 77);
  high[45] = kNaN;

  const std::vector<std::array<size_t, 3>> configs = {
      {20, 10, 5},
      {5, 20, 10},
      {7, 7, 7},
      {1, 1, 1},
      {15, 3, 15},
  };

  for (const auto& [tp, kp, sp] : configs)
  {
    const auto want = naiveIchimoku(high, low, tp, kp, sp);
    const auto got = Ichimoku(tp, kp, sp).compute(high, low);
    const size_t maxP = std::max({tp, kp, sp});

    for (size_t i = 0; i < high.size(); ++i)
    {
      if (i + 1 < maxP)
      {
        EXPECT_TRUE(std::isnan(got.tenkan[i]));
        EXPECT_TRUE(std::isnan(got.kijun[i]));
        EXPECT_TRUE(std::isnan(got.spanA[i]));
        EXPECT_TRUE(std::isnan(got.spanB[i]));
      }
      expectSameBits(got.tenkan[i], want.tenkan[i], "tenkan", i);
      expectSameBits(got.kijun[i], want.kijun[i], "kijun", i);
      expectSameBits(got.spanA[i], want.spanA[i], "spanA", i);
      expectSameBits(got.spanB[i], want.spanB[i], "spanB", i);
    }
  }
}

TEST(Ichimoku, ZeroPeriodAlwaysNaN)
{
  const auto [high, low] = randomHighLow(30, 99);
  for (const auto& [tp, kp, sp] : std::vector<std::array<size_t, 3>>{{0, 5, 10}, {5, 0, 10}, {5, 10, 0}})
  {
    const auto r = Ichimoku(tp, kp, sp).compute(high, low);
    for (size_t i = 0; i < high.size(); ++i)
    {
      EXPECT_TRUE(std::isnan(r.tenkan[i]));
      EXPECT_TRUE(std::isnan(r.kijun[i]));
      EXPECT_TRUE(std::isnan(r.spanA[i]));
      EXPECT_TRUE(std::isnan(r.spanB[i]));
    }
  }
}

TEST(Ichimoku, StreamingMatchesComputeBitForBit)
{
  auto [high, low] = randomHighLow(200, 314);
  high[80] = kNaN;
  low[120] = kNaN;

  Ichimoku ind(9, 26, 52);
  const auto batch = ind.compute(high, low);

  for (int pass = 0; pass < 2; ++pass)
  {
    for (size_t i = 0; i < high.size(); ++i)
    {
      ind.update(high[i], low[i]);
      expectSameBits(ind.tenkanValue(), batch.tenkan[i], "tenkan", i);
      expectSameBits(ind.kijunValue(), batch.kijun[i], "kijun", i);
      expectSameBits(ind.spanAValue(), batch.spanA[i], "spanA", i);
      expectSameBits(ind.spanBValue(), batch.spanB[i], "spanB", i);
      expectSameBits(ind.value(), batch.spanB[i], "value", i);
    }
    ind.reset();
    EXPECT_EQ(ind.count(), 0u);
    EXPECT_FALSE(ind.ready());
  }
}

TEST(Ichimoku, TaLibIbm1999Reference)
{
  // First 60 daily bars of TA-Lib's standard IBM 1999 regression series
  // (src/tools/ta_regtest/test_data.c: TA_SREF_{high,low}_daily_ref_0_PRIV).
  const std::vector<double> high = {
      93.25, 94.94, 96.375, 96.19, 96.0, 94.72, 95.0, 93.72, 92.47, 92.75,
      96.25, 99.625, 99.125, 92.75, 91.315, 93.25, 93.405, 90.655, 91.97, 92.25,
      90.345, 88.5, 88.25, 85.5, 84.44, 84.75, 84.44, 89.405, 88.125, 89.125,
      87.155, 87.25, 87.375, 88.97, 90.0, 89.845, 86.97, 85.94, 84.75, 85.47,
      84.47, 88.5, 89.47, 90.0, 92.44, 91.44, 92.97, 91.72, 91.155, 91.75,
      90.0, 88.875, 89.0, 85.25, 83.815, 85.25, 86.625, 87.94, 89.375, 90.625};
  const std::vector<double> low = {
      90.75, 91.405, 94.25, 93.5, 92.815, 93.5, 92.0, 89.75, 89.44, 90.625,
      92.75, 96.315, 96.03, 88.815, 86.75, 90.94, 88.905, 88.78, 89.25, 89.75,
      87.5, 86.53, 84.625, 82.28, 81.565, 80.875, 81.25, 84.065, 85.595, 85.97,
      84.405, 85.095, 85.5, 85.53, 87.875, 86.565, 84.655, 83.25, 82.565, 83.44,
      82.53, 85.065, 86.875, 88.53, 89.28, 90.125, 90.75, 89.0, 88.565, 90.095,
      89.0, 86.47, 84.0, 83.315, 82.0, 83.25, 84.75, 85.28, 87.19, 88.44};

  const auto r = Ichimoku(9, 26, 52).compute(high, low);

  for (size_t i = 0; i < 51; ++i)
  {
    EXPECT_TRUE(std::isnan(r.tenkan[i])) << "bar " << i;
    EXPECT_TRUE(std::isnan(r.kijun[i])) << "bar " << i;
    EXPECT_TRUE(std::isnan(r.spanA[i])) << "bar " << i;
    EXPECT_TRUE(std::isnan(r.spanB[i])) << "bar " << i;
  }

  struct RefRow
  {
    size_t idx;
    double tenkan, kijun, spanA, spanB;
  };
  const std::vector<RefRow> refs = {
      {51, 89.72, 87.11, 88.415, 90.25},
      {52, 88.485, 87.75, 88.1175, 90.25},
      {55, 86.875, 87.485, 87.18, 90.25},
      {59, 86.3125, 87.485, 86.89875, 90.25},
  };
  for (const auto& ref : refs)
  {
    expectNearOrNaN(r.tenkan[ref.idx], ref.tenkan, 1e-12, "tenkan", ref.idx);
    expectNearOrNaN(r.kijun[ref.idx], ref.kijun, 1e-12, "kijun", ref.idx);
    expectNearOrNaN(r.spanA[ref.idx], ref.spanA, 1e-12, "spanA", ref.idx);
    expectNearOrNaN(r.spanB[ref.idx], ref.spanB, 1e-12, "spanB", ref.idx);
  }
}

TEST(Ichimoku, RegisteredInRegistry)
{
  bool found = false;
#define LRVX_INDICATOR(Cls, snake, Kind, Args)     \
  if (std::string(#snake) == "ichimoku")           \
  {                                                \
    EXPECT_EQ(std::string(#Kind), "HighLowInput"); \
    found = true;                                  \
  }
#include "lrvx/indicator/registry.def"
#undef LRVX_INDICATOR
  EXPECT_TRUE(found) << "registry.def has a HighLowInput row named ichimoku";
}
