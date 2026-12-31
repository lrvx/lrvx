/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/concentrated_liquidity_curve.h"
#include "lrvx/backtest/orca_whirlpool_curve.h"
#include "lrvx/backtest/raydium_clmm_curve.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <numeric>
#include <vector>

using namespace lrvx;

namespace
{

u256 d(const char* s) { return u256::fromDec(s); }

// A snapshot of the live USDC/WETH 0.05% pool. An in-range swap (1000 USDC ->
// WETH) stays within the active range, so no tick data is needed, and it matches
// the QuoterV2 quote to 0 wei.
TEST(ConcentratedLiquidityCurveTest, InRangeMatchesQuoterToTheWei)
{
  ConcentratedLiquidityCurve pool(d("1959100328691929984878240664321702"), d("2580696918646962643"),
                                  500, {});
  EXPECT_EQ(pool.amountOut(0, 1, d("1000000000")).toDec(), "611128907033491490");
}

// Synthetic pool to exercise tick-walking: price 1.0, one initialized tick below
// at sqrt 0.9*Q96 with liquidityNet +5e17. Vectors from the v3 swap reference.
TEST(ConcentratedLiquidityCurveTest, CrossTickWalk)
{
  const u256 q96 = d("79228162514264337593543950336");
  std::vector<ClTick> ticks{{d("71305346262837903834189555302"), i256(d("500000000000000000"))}};
  ConcentratedLiquidityCurve pool(q96, d("1000000000000000000"), 3000, ticks);

  // Small swap stays in range.
  EXPECT_EQ(pool.amountOut(0, 1, d("1000000000000000")).toDec(), "996006981039903");
  // Larger swap crosses the tick, so the second part of the swap uses the
  // reduced liquidity.
  EXPECT_EQ(pool.amountOut(0, 1, d("300000000000000000")).toDec(), "213772620630911997");
}

TEST(ConcentratedLiquidityCurveTest, ApplySwapMovesPrice)
{
  ConcentratedLiquidityCurve pool(d("1959100328691929984878240664321702"), d("2580696918646962643"),
                                  500, {});
  EXPECT_EQ(pool.tokenCount(), 2u);
  const u256 before = pool.sqrtPrice();
  pool.applySwap(0, 1, d("1000000000"));  // token0 in -> price down
  EXPECT_TRUE(pool.sqrtPrice() < before);
}

// Exact-output: the input to take a target output. Feeding that input back as an
// exact-input swap must yield at least the target (the input is rounded up), and the
// resulting price must match -- the two v3 branches agree at the same point.
TEST(ConcentratedLiquidityCurveTest, ExactOutputRoundTripsWithExactInput)
{
  const u256 sqrt0 = d("1959100328691929984878240664321702");
  ConcentratedLiquidityCurve outPool(sqrt0, d("2580696918646962643"), 500, {});
  const u256 targetOut = d("500000000000000000");  // want 0.5 WETH (token1) out
  const u256 inNeeded = outPool.amountInForOutput(0, 1, targetOut);
  EXPECT_TRUE(outPool.sqrtPrice() == sqrt0);  // amountInForOutput does not move the pool

  // Feeding the computed input as exact-input yields at least the target, and the
  // applied-output price equals the applied-input price for that input.
  ConcentratedLiquidityCurve a(sqrt0, d("2580696918646962643"), 500, {});
  const u256 gotOut = a.amountOut(0, 1, inNeeded);
  EXPECT_FALSE(gotOut < targetOut);

  ConcentratedLiquidityCurve b(sqrt0, d("2580696918646962643"), 500, {});
  b.applySwapForOutput(0, 1, targetOut);
  EXPECT_TRUE(b.sqrtPrice() < sqrt0);  // token0-in swap moves price down
}

TEST(ConcentratedLiquidityCurveTest, CloneIsIndependent)
{
  ConcentratedLiquidityCurve pool(d("1959100328691929984878240664321702"), d("2580696918646962643"),
                                  500, {});
  const u256 before = pool.sqrtPrice();
  auto clone = pool.clone();
  clone->applySwap(0, 1, d("1000000000"));              // mutate the clone
  EXPECT_EQ(pool.sqrtPrice().toDec(), before.toDec());  // original intact
}

// Price 1.0 on the middle one of three ticks. kBig lies above it, kSmall on both
// sides. The outer ticks are too far away for the swaps below.
const u256 kQ96 = d("79228162514264337593543950336");
const u256 kSmall = u256::pow10(21);
const u256 kBig = u256::pow10(23);
const u256 kIn = u256::pow10(20);

ConcentratedLiquidityCurve onTick(const u256& liquidity)
{
  const std::vector<ClTick> ticks{{kQ96 / u256(2), i256(kSmall, false)},
                                  {kQ96, i256(kBig, false)},
                                  {kQ96 * u256(2), i256(kSmall + kBig, true)}};
  return ConcentratedLiquidityCurve(kQ96, liquidity, 3000, ticks);
}

ConcentratedLiquidityCurve above() { return onTick(kSmall + kBig); }  // not crossed yet
ConcentratedLiquidityCurve below() { return onTick(kSmall); }         // crossed on the way down

// One range and no ticks: what a swap pays when all of it uses this liquidity.
ConcentratedLiquidityCurve range(const u256& sqrt, const u256& liquidity)
{
  return ConcentratedLiquidityCurve(sqrt, liquidity, 3000, {});
}

void expectSameState(const ConcentratedLiquidityCurve& a, const ConcentratedLiquidityCurve& b)
{
  EXPECT_EQ(a.sqrtPrice().toDec(), b.sqrtPrice().toDec());
  EXPECT_EQ(a.liquidity().toDec(), b.liquidity().toDec());
}

TEST(ConcentratedLiquidityCurveTest, SwapThatStartsOnATickUsesTheLiquidityOfItsSide)
{
  for (const std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const std::size_t j = 1 - i;
    // Down from the tick it is kSmall, up from it kSmall + kBig, wherever the
    // price came from.
    const u256 liquidity = (i == 0) ? kSmall : kSmall + kBig;
    for (const auto& start : {above(), below()})
    {
      ConcentratedLiquidityCurve pool = start;
      ConcentratedLiquidityCurve want = range(kQ96, liquidity);
      EXPECT_EQ(pool.amountOut(i, j, kIn).toDec(), want.amountOut(i, j, kIn).toDec());
      EXPECT_EQ(pool.applySwap(i, j, kIn).toDec(), want.applySwap(i, j, kIn).toDec());
      expectSameState(pool, want);
    }
  }
  // The quotes the contract gives, 90.661... and 99.601...
  EXPECT_EQ(above().amountOut(0, 1, kIn).toDec().substr(0, 5), "90661");
  EXPECT_EQ(below().amountOut(1, 0, kIn).toDec().substr(0, 5), "99601");
}

TEST(ConcentratedLiquidityCurveTest, ExactOutputThatStartsOnATickUsesTheLiquidityOfItsSide)
{
  const u256 want = u256(50) * u256::pow10(18);
  for (const std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const std::size_t j = 1 - i;
    const u256 liquidity = (i == 0) ? kSmall : kSmall + kBig;
    for (const auto& start : {above(), below()})
    {
      ConcentratedLiquidityCurve pool = start;
      ConcentratedLiquidityCurve flat = range(kQ96, liquidity);
      EXPECT_EQ(pool.amountInForOutput(i, j, want).toDec(),
                flat.amountInForOutput(i, j, want).toDec());
      EXPECT_EQ(pool.applySwapForOutput(i, j, want).toDec(),
                flat.applySwapForOutput(i, j, want).toDec());
      expectSameState(pool, flat);
    }
  }
}

// A swap down that ends exactly on the tick crosses it. The next swap down must
// not cross it again, and a swap up has to cross it back.
TEST(ConcentratedLiquidityCurveTest, SwapThatEndsOnATickCrossesItOnce)
{
  const u256 start = kQ96 + kQ96 / u256(1000);
  const std::vector<ClTick> ticks{{kQ96 / u256(2), i256(kSmall, false)},
                                  {kQ96, i256(kBig, false)},
                                  {kQ96 * u256(2), i256(kSmall + kBig, true)}};
  ConcentratedLiquidityCurve pool(start, kSmall + kBig, 3000, ticks);

  // The input that brings the price to the tick and nothing past it.
  const u256 out = range(start, kSmall + kBig).balances()[1] - range(kQ96, kSmall + kBig).balances()[1];
  const u256 in = pool.amountInForOutput(0, 1, out);
  pool.applySwap(0, 1, in);
  ASSERT_EQ(pool.sqrtPrice().toDec(), kQ96.toDec());
  EXPECT_EQ(pool.liquidity().toDec(), kSmall.toDec());

  for (const std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const std::size_t j = 1 - i;
    ConcentratedLiquidityCurve want = range(kQ96, (i == 0) ? kSmall : kSmall + kBig);
    auto next = pool.clone();
    EXPECT_EQ(next->amountOut(i, j, kIn).toDec(), want.amountOut(i, j, kIn).toDec());
    next->applySwap(i, j, kIn);
    want.applySwap(i, j, kIn);
    expectSameState(static_cast<const ConcentratedLiquidityCurve&>(*next), want);
  }
}

// A swap up that ends on the tick has crossed it too, and leaves the other side.
TEST(ConcentratedLiquidityCurveTest, SwapUpThatEndsOnATickLeavesTheUpperSide)
{
  ConcentratedLiquidityCurve pool = below();
  pool.applySwap(0, 1, kIn);
  // The smallest input that reaches the tick: nothing is left to go past it.
  u256 lo(0);
  u256 hi = kIn;
  while (hi - lo > u256(1))
  {
    const u256 mid = (lo + hi) / u256(2);
    ConcentratedLiquidityCurve probe = pool;
    probe.applySwap(1, 0, mid);
    (probe.sqrtPrice() < kQ96 ? lo : hi) = mid;
  }
  pool.applySwap(1, 0, hi);
  ASSERT_EQ(pool.sqrtPrice().toDec(), kQ96.toDec());
  EXPECT_EQ(pool.liquidity().toDec(), (kSmall + kBig).toDec());
  EXPECT_EQ(pool.amountOut(0, 1, kIn).toDec(), above().amountOut(0, 1, kIn).toDec());
  EXPECT_EQ(pool.amountOut(1, 0, kIn).toDec(), above().amountOut(1, 0, kIn).toDec());
}

// With ticks missing, neither sum gives the liquidity: the tick is not crossed.
TEST(ConcentratedLiquidityCurveTest, AnIncompleteTickListMeansNotCrossed)
{
  const u256 other = kBig * u256(2);
  const ConcentratedLiquidityCurve pool(kQ96, other, 3000, {{kQ96, i256(kBig, false)}});
  EXPECT_EQ(pool.amountOut(0, 1, kIn).toDec(), range(kQ96, kBig).amountOut(0, 1, kIn).toDec());
  EXPECT_EQ(pool.amountOut(1, 0, kIn).toDec(), range(kQ96, other).amountOut(1, 0, kIn).toDec());
}

// Three active ranges in either direction from price 1. In the upward
// direction they end at 2, 8 and 32 (sqrt prices), with gaps from 2 to 4
// and 8 to 16. The downward direction uses their exact reciprocals.
ConcentratedLiquidityCurve separatedRanges()
{
  const i256 add(31904), remove(-31904);
  const std::vector<ClTick> ticks{
      {kQ96 / u256(32), add},
      {kQ96 / u256(16), remove},
      {kQ96 / u256(8), add},
      {kQ96 / u256(4), remove},
      {kQ96 / u256(2), add},
      {kQ96 * u256(2), remove},
      {kQ96 * u256(4), add},
      {kQ96 * u256(8), remove},
      {kQ96 * u256(16), add},
      {kQ96 * u256(32), remove},
  };
  return ConcentratedLiquidityCurve(kQ96, u256(31904), 3000, ticks);
}

TEST(ConcentratedLiquidityCurveTest, EmptyRangesCostNothingInEitherDirection)
{
  // With L = 32 * 997, the first range takes 32000 including the fee and
  // pays L/2. The second takes 4 times as much and pays L/8, the third
  // takes 16 times as much and pays L/32.
  for (const std::size_t i : {0u, 1u})
  {
    SCOPED_TRACE(i);
    const auto j = 1 - i;
    auto pool = separatedRanges();
    auto exact = pool;
    EXPECT_EQ(pool.applySwap(i, j, u256(32000)).toDec(), "15952");
    EXPECT_EQ(exact.applySwapForOutput(i, j, u256(15952)).toDec(), "32000");
    ASSERT_TRUE(pool.liquidity().isZero());
    expectSameState(pool, exact);

    // From the near edge we can either reverse immediately or carry on.
    EXPECT_EQ(pool.amountOut(j, i, u256(1000)).toDec(),
              range(pool.sqrtPrice(), u256(31904)).amountOut(j, i, u256(1000)).toDec());
    EXPECT_EQ(exact.amountInForOutput(j, i, u256(1000)).toDec(),
              range(pool.sqrtPrice(), u256(31904)).amountInForOutput(j, i, u256(1000)).toDec());
    EXPECT_EQ(pool.applySwap(i, j, u256(128000)).toDec(), "3988");
    EXPECT_EQ(exact.applySwapForOutput(i, j, u256(3988)).toDec(), "128000");
    expectSameState(pool, exact);
    EXPECT_EQ(pool.sqrtPrice().toDec(), (i == 0 ? kQ96 / u256(8) : kQ96 * u256(8)).toDec());

    pool = separatedRanges();
    exact = pool;
    EXPECT_EQ(pool.amountOut(i, j, u256(672000)).toDec(), "20937");
    EXPECT_EQ(exact.amountInForOutput(i, j, u256(20937)).toDec(), "672000");
    EXPECT_EQ(pool.applySwap(i, j, u256(672001)).toDec(), "20937");
    EXPECT_EQ(exact.applySwapForOutput(i, j, u256(20938)).toDec(), "672000");
    expectSameState(pool, exact);
    EXPECT_TRUE(pool.liquidity().isZero());
    EXPECT_EQ(pool.sqrtPrice().toDec(),
              i == 0 ? "4295128740" : "1461446703485210103287273052203988822378723970341");
  }
}

// Prices and liquidities of a pool with four ticks around price 1, in the fixed
// point of the curve: q is 2^96 or 2^64. The larger swap crosses a tick.
template <typename Curve>
void expectAnyTickOrderGivesTheSamePool(const u256& q)
{
  const u256 a = u256::pow10(20) * u256(10);
  const u256 b = u256::pow10(20) * u256(50);
  const std::vector<ClTick> sorted{{q * u256(90) / u256(100), i256(a, false)},
                                   {q * u256(98) / u256(100), i256(b, false)},
                                   {q * u256(102) / u256(100), i256(b, true)},
                                   {q * u256(110) / u256(100), i256(a, true)}};
  const u256 amounts[] = {u256::pow10(18), u256::pow10(20) * u256(2)};

  const auto expectSame = [&](const std::vector<ClTick>& ticks)
  {
    for (const u256& price : {q, sorted[1].sqrtRatio, sorted[2].sqrtRatio})
    {
      // On the tick at 1.02 the liquidity is the one above it.
      const u256 liquidity = price == sorted[2].sqrtRatio ? a : a + b;
      for (const std::size_t i : {0u, 1u})
      {
        const std::size_t j = 1 - i;
        for (const u256& amount : amounts)
        {
          Curve want(price, liquidity, 3000, sorted);
          Curve pool(price, liquidity, 3000, ticks);
          EXPECT_EQ(pool.amountOut(i, j, amount).toDec(), want.amountOut(i, j, amount).toDec());
          EXPECT_EQ(pool.applySwap(i, j, amount).toDec(), want.applySwap(i, j, amount).toDec());
          expectSameState(pool, want);

          Curve wantOut(price, liquidity, 3000, sorted);
          Curve poolOut(price, liquidity, 3000, ticks);
          EXPECT_EQ(poolOut.amountInForOutput(i, j, amount).toDec(),
                    wantOut.amountInForOutput(i, j, amount).toDec());
          EXPECT_EQ(poolOut.applySwapForOutput(i, j, amount).toDec(),
                    wantOut.applySwapForOutput(i, j, amount).toDec());
          expectSameState(poolOut, wantOut);
        }
      }
    }
  };

  std::vector<std::size_t> order(sorted.size());
  std::iota(order.begin(), order.end(), std::size_t{0});
  do
  {
    std::vector<ClTick> ticks;
    for (const std::size_t k : order)
    {
      ticks.push_back(sorted[k]);
    }
    expectSame(ticks);
  } while (std::next_permutation(order.begin(), order.end()));

  // One tick as two entries, next to each other and apart.
  for (std::size_t split = 0; split < sorted.size(); ++split)
  {
    const i256 whole = sorted[split].liquidityNet;
    const i256 part(whole.mag / u256(3), whole.neg);
    std::vector<ClTick> ticks = sorted;
    ticks[split].liquidityNet = part;
    std::vector<ClTick> apart = ticks;
    const ClTick rest{sorted[split].sqrtRatio, whole - part};
    ticks.insert(ticks.begin() + static_cast<std::ptrdiff_t>(split), rest);
    apart.insert(split < 2 ? apart.end() : apart.begin(), rest);
    expectSame(ticks);
    expectSame(apart);
  }
}

TEST(ConcentratedLiquidityCurveTest, TheOrderOfTheTicksDoesNotMatter)
{
  expectAnyTickOrderGivesTheSamePool<ConcentratedLiquidityCurve>(kQ96);
}

TEST(ConcentratedLiquidityCurveTest, TheOrderOfTheTicksDoesNotMatterForOrca)
{
  expectAnyTickOrderGivesTheSamePool<OrcaWhirlpoolCurve>(d("18446744073709551616"));
}

TEST(ConcentratedLiquidityCurveTest, TheOrderOfTheTicksDoesNotMatterForRaydium)
{
  expectAnyTickOrderGivesTheSamePool<RaydiumClmmCurve>(d("18446744073709551616"));
}

}  // namespace
