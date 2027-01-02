/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/meteora_dlmm_curve.h"

#include <gtest/gtest.h>

#include <vector>

using namespace lrvx;

namespace
{

u256 D(const char* s) { return u256::fromDec(s); }

DlmmFeeParams params()
{
  DlmmFeeParams p;
  p.baseFactor = 10000;
  p.baseFeePowerFactor = 0;
  p.variableFeeControl = 40000;
  p.filterPeriod = 30;
  p.decayPeriod = 600;
  p.reductionFactor = 5000;
  p.maxVolatilityAccumulator = 350000;
  return p;
}

std::vector<DlmmBin> bins()
{
  std::vector<DlmmBin> b;
  for (int32_t i = -3; i <= 3; ++i)
  {
    b.push_back({i, D("1000000000"), D("1000000000")});
  }
  return b;
}

MeteoraDlmmCurve pool() { return MeteoraDlmmCurve(0, 10, bins(), params(), DlmmVolatility{}, 1000000); }

// The bin price (1 + bin_step/1e4)^id, exact against the program's Liquidity Book
// power (an approximation, not the mathematical real, so the value is the chain's).
TEST(MeteoraDlmmCurveTest, BinPriceMatchesProgram)
{
  MeteoraDlmmCurve p = pool();
  EXPECT_EQ(p.binPriceAt(0).toDec(), "18446744073709551616");   // 2^64, price 1.0
  EXPECT_EQ(p.binPriceAt(1).toDec(), "18465190817783261167");   // (1.001)^1
  EXPECT_EQ(p.binPriceAt(-1).toDec(), "18428315757951600016");  // (1.001)^-1
}

// Expected outputs come from a faithful transcription of the program's quote
// (MM-liquidity exact-in, fee-on-input); the C++ reproduces them to the unit.
TEST(MeteoraDlmmCurveTest, SwapMatchesReference)
{
  MeteoraDlmmCurve a = pool();
  EXPECT_EQ(a.amountOut(0, 1, D("500000000")).toDec(), "499500000");  // swap_for_y, within a bin
  MeteoraDlmmCurve b = pool();
  EXPECT_EQ(b.amountOut(1, 0, D("500000000")).toDec(), "499500000");  // swap_for_x
  MeteoraDlmmCurve c = pool();
  EXPECT_EQ(c.amountOut(0, 1, D("2500000000")).toDec(), "2495496549");  // crosses several bins
}

TEST(MeteoraDlmmCurveTest, BalancesAndApply)
{
  MeteoraDlmmCurve p = pool();
  EXPECT_EQ(p.tokenCount(), 2u);
  EXPECT_EQ(p.balances()[0].toDec(), "7000000000");  // 7 bins x 1e9
  EXPECT_EQ(p.balances()[1].toDec(), "7000000000");

  const u256 out = p.amountOut(0, 1, D("2500000000"));
  auto clone = p.clone();
  EXPECT_EQ(p.applySwap(0, 1, D("2500000000")).toDec(), out.toDec());
  EXPECT_EQ(clone->amountOut(0, 1, D("2500000000")).toDec(), out.toDec());  // clone untouched

  // The apply moved the bin reserves: Y left the pool exactly as quoted, X grew by
  // the net input -- the program's amount_into_bin = amount_in_with_fees - fee, the
  // whole fee stays out of the reserves (it is claimable, not compounded).
  EXPECT_EQ((p.balances()[1] + out).toDec(), "7000000000");
  EXPECT_GT(p.balances()[0], D("7000000000"));
  EXPECT_LT(p.balances()[0], D("7000000000") + D("2500000000"));
  EXPECT_LT(p.activeId(), 0);  // the X-in walk moved the active bin down
}

// Issue #1086: three swaps in the same second must keep the reference from the
// first swap once the active bin moves, instead of decaying volatility on every
// swap against a stale lastUpdateTimestamp.
TEST(MeteoraDlmmCurveTest, SameSecondSwapsKeepReference)
{
  DlmmFeeParams pms = params();
  std::vector<DlmmBin> wide;
  for (int32_t id = -40; id <= 40; ++id)
  {
    wide.push_back({id, D("1000000000"), D("1000000000")});
  }
  const uint64_t now = 1798611600;
  DlmmVolatility vol;
  vol.lastUpdateTimestamp = now - 100;

  MeteoraDlmmCurve pool(0, 25, wide, pms, vol, now);
  const char* expectedOut[] = {"4962075068", "4895913841", "4825790264"};
  const uint32_t expectedVol[] = {40000u, 90000u, 140000u};
  for (int k = 0; k < 3; ++k)
  {
    EXPECT_EQ(pool.applySwap(0, 1, D("5000000000")).toDec(), expectedOut[k]);
    EXPECT_EQ(pool.volatility().volatilityAccumulator, expectedVol[k]);
    EXPECT_EQ(pool.volatility().lastUpdateTimestamp, now);
  }
}

// Mainnet SOL/USDC pool 5rCf1DM8LjKTw4YqhnoLcngyZYeNnQqztScTogYHAS6 (2026-12-30):
// swaps staying in one bin do not advance lastUpdateTimestamp, so volatility keeps
// decaying until a swap crosses into the next bin.
TEST(MeteoraDlmmCurveTest, MainnetSingleBinDecayMatchesChain)
{
  DlmmFeeParams pms;
  pms.baseFactor = 10000;
  pms.baseFeePowerFactor = 0;
  pms.variableFeeControl = 120000;
  pms.filterPeriod = 30;
  pms.decayPeriod = 600;
  pms.reductionFactor = 5000;
  pms.maxVolatilityAccumulator = 300000;

  std::vector<DlmmBin> b;
  for (int32_t id = -7026; id <= -7023; ++id)
  {
    b.push_back({id, D("1000000000"), D("1000000000")});
  }

  DlmmVolatility vol;
  vol.indexReference = -7025;
  vol.volatilityAccumulator = 19453;
  vol.volatilityReference = 19453;
  vol.lastUpdateTimestamp = 1798611457;

  MeteoraDlmmCurve pool(-7025, 4, b, pms, vol, 1798611457);

  struct Row
  {
    uint64_t ts;
    std::size_t inIdx;
    std::size_t outIdx;
    const char* amountIn;
    int32_t activeAfter;
    uint32_t volAfter;
    uint64_t lastUpdateAfter;
  };
  const Row rows[] = {
      {1798611533, 0, 1, "1000000", -7025, 9726u, 1798611457},
      {1798611533, 0, 1, "1000000", -7025, 4863u, 1798611457},
      {1798611548, 0, 1, "1000000", -7025, 2431u, 1798611457},
      {1798611549, 0, 1, "1000000", -7025, 1215u, 1798611457},
      {1798611601, 1, 0, "90000000", -7024, 10607u, 1798611601},
  };

  for (const auto& r : rows)
  {
    pool.setTime(r.ts);
    const u256 quoted = pool.amountOut(r.inIdx, r.outIdx, D(r.amountIn));
    const u256 applied = pool.applySwap(r.inIdx, r.outIdx, D(r.amountIn));
    EXPECT_EQ(applied.toDec(), quoted.toDec());
    EXPECT_EQ(pool.activeId(), r.activeAfter);
    EXPECT_EQ(pool.volatility().volatilityAccumulator, r.volAfter);
    EXPECT_EQ(pool.volatility().lastUpdateTimestamp, r.lastUpdateAfter);
  }
}

TEST(MeteoraDlmmCurveTest, SetTimeIgnoresEarlierAndAmountOutDoesNotMutate)
{
  MeteoraDlmmCurve p = pool();
  const uint64_t startTs = p.timestamp();
  p.setTime(startTs - 500);
  EXPECT_EQ(p.timestamp(), startTs);
  p.setTime(startTs + 120);
  EXPECT_EQ(p.timestamp(), startTs + 120);

  const DlmmVolatility beforeVol = p.volatility();
  const int32_t beforeActive = p.activeId();
  const auto beforeBal = p.balances();
  (void)p.amountOut(0, 1, D("2500000000"));
  EXPECT_EQ(p.activeId(), beforeActive);
  EXPECT_EQ(p.balances(), beforeBal);
  EXPECT_EQ(p.volatility().volatilityAccumulator, beforeVol.volatilityAccumulator);
  EXPECT_EQ(p.volatility().volatilityReference, beforeVol.volatilityReference);
  EXPECT_EQ(p.volatility().lastUpdateTimestamp, beforeVol.lastUpdateTimestamp);
}

}  // namespace
