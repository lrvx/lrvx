/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/adaptive_fee_whirlpool_curve.h"

#include "lrvx/backtest/orca_whirlpool_curve.h"

#include <gtest/gtest.h>

#include <vector>

using namespace lrvx;

namespace
{

u256 D(const char* s) { return u256::fromDec(s); }

AdaptiveFeeConstants constants(uint32_t control)
{
  AdaptiveFeeConstants c;
  c.filterPeriod = 30;
  c.decayPeriod = 600;
  c.reductionFactor = 5000;
  c.adaptiveFeeControlFactor = control;
  c.maxVolatilityAccumulator = 350000;
  c.tickGroupSize = 64;
  c.majorSwapThresholdTicks = 64;
  return c;
}

const char* SP = "18446744073709551616";  // 2^64, price 1.0, tick 0
const char* L = "500000000000000";
const uint32_t STATIC = 3000;
const uint64_t TS = 1738863309;

// The fee math against the program's own pre-calculated vector
// (test_compute_adaptive_fee_rate): volatility ramps by tick-group delta from a
// reference, and compute_adaptive_fee_rate matches to the unit.
TEST(AdaptiveFeeWhirlpoolTest, FeeRateMatchesProgramVector)
{
  const uint32_t expected[] = {
      0, 62, 246, 553, 984, 1536, 2212, 3011, 3933, 4977, 6144, 7435, 8848,
      10384, 12043, 13824, 15729, 17757, 19907, 22180, 24576, 27096, 29737, 32502, 35390, 38400,
      41534, 44790, 48169, 51672, 55296, 59044, 62915, 66909, 71025, 75264, 75264, 75264, 75264,
      75264, 75264, 75264, 75264, 75264, 75264, 75264, 75264, 75264, 75264, 75264};
  WhirlpoolFeeRateManager mgr{constants(1500)};
  AdaptiveFeeVariables v;
  mgr.updateReference(v, 16, TS);
  for (int delta = 0; delta < 50; ++delta)
  {
    mgr.updateVolatilityAccumulator(v, 16 + delta);
    EXPECT_EQ(mgr.computeAdaptiveFeeRate(v.volatilityAccumulator), expected[delta]) << "delta=" << delta;
  }
}

// With no adaptive fee (control factor 0) the program skips the tick-group
// bounding, so the swap is exactly the static OrcaWhirlpoolCurve.
TEST(AdaptiveFeeWhirlpoolTest, ControlZeroEqualsStaticWhirlpool)
{
  OrcaWhirlpoolCurve plain(D(SP), D(L), STATIC, {});
  AdaptiveFeeWhirlpoolCurve adaptive(D(SP), D(L), STATIC, {}, /*tick*/ 0, TS, constants(0),
                                     AdaptiveFeeVariables{});
  const u256 amt = D("50000000000000");
  EXPECT_EQ(adaptive.amountOut(1, 0, amt).toDec(), plain.amountOut(1, 0, amt).toDec());
  EXPECT_EQ(plain.amountOut(1, 0, amt).toDec(), "45330544694007");
}

// With the adaptive fee active, the volatility-driven fee rises as the swap crosses
// tick groups, so the output is below the static one. Matches a faithful Python
// transcription of the program's swap.
TEST(AdaptiveFeeWhirlpoolTest, AdaptiveSwapMatchesReference)
{
  AdaptiveFeeWhirlpoolCurve adaptive(D(SP), D(L), STATIC, {}, /*tick*/ 0, TS, constants(1500),
                                     AdaptiveFeeVariables{});
  const u256 amt = D("50000000000000");
  EXPECT_EQ(adaptive.amountOut(1, 0, amt).toDec(), "44616943875943");

  OrcaWhirlpoolCurve plain(D(SP), D(L), STATIC, {});
  EXPECT_TRUE(adaptive.amountOut(1, 0, amt) < plain.amountOut(1, 0, amt));  // higher fee
}

TEST(AdaptiveFeeWhirlpoolTest, ApplyAndClone)
{
  AdaptiveFeeWhirlpoolCurve pool(D(SP), D(L), STATIC, {}, 0, TS, constants(1500),
                                 AdaptiveFeeVariables{});
  const u256 amt = D("50000000000000");
  const u256 out = pool.amountOut(1, 0, amt);
  auto clone = pool.clone();
  EXPECT_EQ(pool.applySwap(1, 0, amt).toDec(), out.toDec());
  EXPECT_NE(pool.sqrtPrice().toDec(), D(SP).toDec());           // price moved up
  EXPECT_EQ(clone->amountOut(1, 0, amt).toDec(), out.toDec());  // clone untouched
}

TEST(AdaptiveFeeWhirlpoolTest, EmptyRangeResumesAtTheFarTickGroup)
{
  for (const std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const auto j = 1 - i;
    const int sign = i == 0 ? -1 : 1;
    const u256 liquidity = D(L);
    const u256 start = whirlpool_tick::sqrtPriceFromTick(sign * 32);
    const u256 near = whirlpool_tick::sqrtPriceFromTick(sign * 64);
    const u256 far = whirlpool_tick::sqrtPriceFromTick(sign * 320);
    const ClTick exit{near, i256(liquidity, i == 1)};
    const ClTick enter{far, i256(liquidity, i == 0)};
    const std::vector<ClTick> ticks = i == 0 ? std::vector<ClTick>{enter, exit}
                                             : std::vector<ClTick>{exit, enter};
    // The first step stays in one group and pays only the static fee.
    OrcaWhirlpoolCurve first(start, liquidity, STATIC, {exit});
    const u256 firstOut = first.amountOut(i, j, liquidity);
    const u256 firstIn = first.amountInForOutput(i, j, firstOut);
    const u256 rest(1000000000);
    AdaptiveFeeVariables v;
    v.lastReferenceUpdateTimestamp = TS;
    v.tickGroupIndexReference = i == 0 ? -1 : 0;
    AdaptiveFeeWhirlpoolCurve second(far, liquidity, STATIC, {}, i == 0 ? -321 : 320, TS,
                                     constants(1500), v);
    const u256 secondOut = second.applySwap(i, j, rest);
    AdaptiveFeeWhirlpoolCurve pool(start, liquidity, STATIC, ticks, sign * 32, TS, constants(1500), v);
    EXPECT_EQ(pool.amountOut(i, j, firstIn + rest).toDec(), (firstOut + secondOut).toDec());
    EXPECT_EQ(pool.applySwap(i, j, firstIn).toDec(), firstOut.toDec());
    ASSERT_TRUE(pool.liquidity().isZero());
    EXPECT_EQ(pool.applySwap(i, j, rest).toDec(), secondOut.toDec());
    EXPECT_EQ(pool.sqrtPrice().toDec(), second.sqrtPrice().toDec());
    EXPECT_EQ(pool.amountOut(i, j, rest).toDec(), second.amountOut(i, j, rest).toDec());
  }
}

TEST(AdaptiveFeeWhirlpoolTest, EmptyRangeCanSpanMoreGroupsThanTheStepGuard)
{
  auto c = constants(1500);
  c.tickGroupSize = 1;
  const u256 far = whirlpool_tick::sqrtPriceFromTick(10000);
  AdaptiveFeeWhirlpoolCurve pool(D(SP), u256(0), STATIC, {{far, i256(D(L), false)}}, 0, TS, c, {});
  EXPECT_FALSE(pool.applySwap(1, 0, u256(1000000)).isZero());
  EXPECT_TRUE(pool.sqrtPrice() > far);
}

}  // namespace
