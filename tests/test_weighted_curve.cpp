/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/weighted_curve.h"

#include <gtest/gtest.h>
#include <vector>

using namespace lrvx;

namespace
{

// All-18-decimal pools, so the scaling factors are 1e18 (no upscaling). Expected
// outputs come from Balancer's WeightedMath / LogExpMath integer reference,
// itself cross-checked against high-precision math to ~1e-18.
const std::vector<u256> kSf18{u256::pow10(18), u256::pow10(18)};

u256 e(const char* dec) { return u256::fromDec(dec); }

// 80/20 pool: WETH(20%) -> BAL(80%) uses exponent 0.25 (the LogExpMath path);
// BAL(80%) -> WETH(20%) uses exponent 4.0 (the fast path).
TEST(WeightedCurveTest, EightyTwentyToTheWei)
{
  WeightedCurve pool({e("1000000000000000000000000"), e("1000000000000000000000")}, kSf18,
                     {e("800000000000000000"), e("200000000000000000")}, e("10000000000000000"));
  EXPECT_EQ(pool.amountOut(1, 0, e("5000000000000000000")).toDec(), "1233685640804376000000");
  EXPECT_EQ(pool.amountOut(0, 1, e("10000000000000000000000")).toDec(), "38638975018959897000");
}

// 50/50 pool: exponent 1.0, the simplest fast path.
TEST(WeightedCurveTest, FiftyFiftyToTheWei)
{
  WeightedCurve pool({e("2000000000000000000000000"), e("5000000000000000000000")}, kSf18,
                     {e("500000000000000000"), e("500000000000000000")}, e("3000000000000000"));
  EXPECT_EQ(pool.amountOut(0, 1, e("1000000000000000000000")).toDec(), "2491258107833245000");
  EXPECT_EQ(pool.amountOut(1, 0, e("2000000000000000000")).toDec(), "797282043920884000000");
}

// 60/40 pool: exponents 1.5 and 0.666..., both the LogExpMath path.
TEST(WeightedCurveTest, SixtyFortyLogExpPath)
{
  WeightedCurve pool({e("600000000000000000000000"), e("400000000000000000000000")}, kSf18,
                     {e("600000000000000000"), e("400000000000000000")}, e("5000000000000000"));
  EXPECT_EQ(pool.amountOut(0, 1, e("1000000000000000000000")).toDec(), "992941430946869200000");
  EXPECT_EQ(pool.amountOut(1, 0, e("1000000000000000000000")).toDec(), "992941998067627200000");
}

TEST(WeightedCurveTest, ApplySwapAndClone)
{
  WeightedCurve pool({e("2000000000000000000000000"), e("5000000000000000000000")}, kSf18,
                     {e("500000000000000000"), e("500000000000000000")}, e("3000000000000000"));
  EXPECT_EQ(pool.tokenCount(), 2u);
  const u256 dx = e("1000000000000000000000");
  const u256 out = pool.amountOut(0, 1, dx);
  auto copy = pool.clone();
  EXPECT_EQ(pool.applySwap(0, 1, dx).toDec(), out.toDec());
  EXPECT_EQ(pool.balances()[0].toDec(), "2001000000000000000000000");   // moved
  EXPECT_EQ(copy->balances()[0].toDec(), "2000000000000000000000000");  // clone intact
}

// 2,000,000 USDC (6 decimals) and 1,000 WETH (18 decimals), 50/50. With a fee of
// 25% the largest input is 40% of the balance, so a limit checked before the
// fee would refuse it.
WeightedCurve usdcWeth()
{
  return WeightedCurve({e("2000000000000"), e("1000000000000000000000")},
                       {u256::pow10(30), u256::pow10(18)},
                       {e("500000000000000000"), e("500000000000000000")},
                       e("250000000000000000"));
}

// The input whose part after the fee is exactly 30% of the balance, per token.
const u256 kLimitIn[] = {e("800000000000"), e("400000000000000000000")};

TEST(WeightedCurveTest, InputUpToThirtyPercentOfTheBalanceIsPriced)
{
  const WeightedCurve pool = usdcWeth();
  for (std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const std::size_t j = 1 - i;
    EXPECT_FALSE(pool.amountOut(i, j, kLimitIn[i] - u256(1)).isZero());
    EXPECT_FALSE(pool.amountOut(i, j, kLimitIn[i]).isZero());
    // Two units: the fee is rounded up, so one more unit can go to it whole.
    EXPECT_TRUE(pool.amountOut(i, j, kLimitIn[i] + u256(2)).isZero());
  }
  // One USDC unit more goes to the fee whole, so the pool still takes it.
  EXPECT_FALSE(pool.amountOut(0, 1, kLimitIn[0] + u256(1)).isZero());
}

// Balancer V2 takes the fee in the token's own units, rounded up to a whole one,
// and scales the rest to 18 decimals. Small swaps of a token with few decimals
// show it: scaling first makes the fee up to one unit smaller.
TEST(WeightedCurveTest, TheFeeIsTakenInTheTokensOwnUnits)
{
  const auto pool = [](const char* balance, unsigned decimals)
  {
    return WeightedCurve({e(balance), e("1000000000000000000000")},
                         {u256::pow10(36 - decimals), u256::pow10(18)},
                         {e("500000000000000000"), e("500000000000000000")},
                         e("3000000000000000"));
  };
  const WeightedCurve usdc = pool("2000000000000", 6);
  EXPECT_EQ(usdc.amountOut(0, 1, u256(10003)).toDec(), "4985999975000");
  EXPECT_EQ(usdc.amountOut(0, 1, u256(1003004)).toDec(), "499996750003000");
  EXPECT_EQ(usdc.amountOut(0, 1, u256(100693700)).toDec(), "50193289507226000");

  const WeightedCurve wbtc = pool("5000000000", 8);
  EXPECT_EQ(wbtc.amountOut(0, 1, u256(16)).toDec(), "2999999991000");
  EXPECT_EQ(wbtc.amountOut(0, 1, u256(1668)).toDec(), "332399889510000");
  EXPECT_EQ(wbtc.amountOut(0, 1, u256(167670)).toDec(), "33432082258507000");
}

// The same edge with no fee, where every unit of the input counts.
TEST(WeightedCurveTest, OneUnitOverTheLimitIsRefused)
{
  const WeightedCurve pool({e("2000000000000"), e("1000000000000000000000")},
                           {u256::pow10(30), u256::pow10(18)},
                           {e("500000000000000000"), e("500000000000000000")}, u256(0));
  const u256 limit[] = {e("600000000000"), e("300000000000000000000")};
  for (std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const std::size_t j = 1 - i;
    EXPECT_FALSE(pool.amountOut(i, j, limit[i] - u256(1)).isZero());
    EXPECT_FALSE(pool.amountOut(i, j, limit[i]).isZero());
    EXPECT_TRUE(pool.amountOut(i, j, limit[i] + u256(1)).isZero());
  }
}

TEST(WeightedCurveTest, RefusedSwapLeavesTheBalances)
{
  for (std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const std::size_t j = 1 - i;
    WeightedCurve pool = usdcWeth();
    const std::vector<u256> before = pool.balances();
    EXPECT_TRUE(pool.applySwap(i, j, kLimitIn[i] + u256(2)).isZero());
    EXPECT_EQ(pool.balances()[0].toDec(), before[0].toDec());
    EXPECT_EQ(pool.balances()[1].toDec(), before[1].toDec());

    // At the limit the swap goes through.
    const u256 out = pool.applySwap(i, j, kLimitIn[i]);
    EXPECT_FALSE(out.isZero());
    EXPECT_EQ(pool.balances()[i].toDec(), (before[i] + kLimitIn[i]).toDec());
    EXPECT_EQ(pool.balances()[j].toDec(), (before[j] - out).toDec());
  }
}

// An output of 0 is not a refusal: the pool takes an input this small.
TEST(WeightedCurveTest, InputThatRoundsToNothingIsStillTaken)
{
  WeightedCurve pool = usdcWeth();
  EXPECT_TRUE(pool.applySwap(1, 0, u256(1000)).isZero());
  EXPECT_EQ(pool.balances()[1].toDec(), "1000000000000000001000");
}

}  // namespace
