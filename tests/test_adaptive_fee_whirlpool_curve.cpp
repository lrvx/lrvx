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

// The current tick of a price: the largest tick whose sqrt price is not above it.
int32_t tickAt(const u256& sqrtPrice)
{
  int32_t lo = -443636;
  int32_t hi = 443636;
  while (lo < hi)
  {
    const int32_t mid = lo + (hi - lo + 1) / 2;
    if (whirlpool_tick::sqrtPriceFromTick(mid) > sqrtPrice)
    {
      hi = mid - 1;
    }
    else
    {
      lo = mid;
    }
  }
  return lo;
}

// References younger than the filter period, so that a swap keeps them and a pool
// built after it can be given the same ones.
AdaptiveFeeVariables referenceAt(int32_t tick)
{
  AdaptiveFeeVariables v;
  v.lastReferenceUpdateTimestamp = TS;
  v.tickGroupIndexReference = WhirlpoolFeeRateManager::floorDiv(tick, 64);
  return v;
}

// An exact output pays the same fee per step as an exact input. The numbers are
// from a transcription of the program's swap in Python, with exact integers.
TEST(AdaptiveFeeWhirlpoolTest, ExactOutputMatchesReference)
{
  const i256 net(D("100000000000000"), false);
  const std::vector<ClTick> listed = {{whirlpool_tick::sqrtPriceFromTick(-5000), net},
                                      {whirlpool_tick::sqrtPriceFromTick(-200), net},
                                      {whirlpool_tick::sqrtPriceFromTick(300), -net},
                                      {whirlpool_tick::sqrtPriceFromTick(5000), -net}};
  struct Case
  {
    bool ticks;
    std::size_t in;
    // For 4e13 out, then the pool after it.
    const char* first;
    const char* sqrtPrice;
    const char* liquidity;
    // What the next swap costs for 1e12 out, onward and back, and what it gives
    // for 1e12 in.
    const char* onward;
    const char* back;
    const char* out;
  };
  const Case cases[] = {
      {false, 1, "44209839769450", "20050808775771894629", "500000000000000", "1239236664232",
       "884874365790", "807287165192"},
      {false, 0, "44283984131953", "16971004547812243356", "500000000000000", "1243474127165",
       "887789283098", "804540934860"},
      {true, 1, "45151111201003", "20411971309229712769", "400000000000000", "1312187077647",
       "872365735787", "762999011744"},
      {true, 0, "45382501732345", "16647954426169952484", "400000000000000", "1323722541129",
       "874271802053", "755957441519"},
  };
  const u256 amount = D("40000000000000");
  const u256 next = D("1000000000000");
  for (const Case& c : cases)
  {
    // The first swap renews an old reference, and the next ones count from it.
    for (const bool isOld : {false, true})
    {
      SCOPED_TRACE(testing::Message() << (c.ticks ? "listed ticks" : "no ticks") << ", token "
                                      << c.in << (isOld ? ", an old reference" : ""));
      const std::size_t in = c.in;
      AdaptiveFeeWhirlpoolCurve pool(D(SP), D(L), STATIC,
                                     c.ticks ? listed : std::vector<ClTick>{}, 0, TS,
                                     constants(1500), isOld ? AdaptiveFeeVariables{} : referenceAt(0));
      EXPECT_EQ(pool.amountInForOutput(in, 1 - in, amount).toDec(), c.first);
      EXPECT_EQ(pool.sqrtPrice().toDec(), SP);  // a quote leaves the pool as it is
      // Through the base class too: that is how a caller holds a pool of any kind.
      ConcentratedLiquidityCurve& base = pool;
      EXPECT_EQ(base.amountInForOutput(in, 1 - in, amount).toDec(), c.first);
      EXPECT_EQ(base.applySwapForOutput(in, 1 - in, amount).toDec(), c.first);
      EXPECT_EQ(pool.sqrtPrice().toDec(), c.sqrtPrice);
      EXPECT_EQ(pool.liquidity().toDec(), c.liquidity);
      EXPECT_EQ(pool.amountInForOutput(in, 1 - in, next).toDec(), c.onward);
      EXPECT_EQ(pool.amountInForOutput(1 - in, in, next).toDec(), c.back);
      EXPECT_EQ(pool.amountOut(in, 1 - in, next).toDec(), c.out);
    }
  }
}

TEST(AdaptiveFeeWhirlpoolTest, ExactOutputWithControlZeroEqualsStaticWhirlpool)
{
  for (const std::size_t in : {0u, 1u})
  {
    OrcaWhirlpoolCurve plain(D(SP), D(L), STATIC, {});
    AdaptiveFeeWhirlpoolCurve adaptive(D(SP), D(L), STATIC, {}, 0, TS, constants(0),
                                       AdaptiveFeeVariables{});
    const u256 out = D("40000000000000");
    EXPECT_EQ(adaptive.applySwapForOutput(in, 1 - in, out).toDec(),
              plain.applySwapForOutput(in, 1 - in, out).toDec());
    EXPECT_EQ(adaptive.sqrtPrice().toDec(), plain.sqrtPrice().toDec());
  }
}

TEST(AdaptiveFeeWhirlpoolTest, SecondSwapCountsFromTheTickOfTheNewPrice)
{
  AdaptiveFeeVariables v;
  v.lastReferenceUpdateTimestamp = TS;
  AdaptiveFeeWhirlpoolCurve pool(D(SP), D(L), STATIC, {}, 0, TS, constants(1500), v);
  pool.applySwap(1, 0, D("50000000000000"));
  EXPECT_EQ(tickAt(pool.sqrtPrice()), 1869);
  const u256 in = D("1000000000000");
  EXPECT_EQ(pool.amountOut(1, 0, in).toDec(), "782796832017");
  EXPECT_EQ(pool.amountOut(0, 1, in).toDec(), "1140122095955");
  // A quote leaves the pool as it is.
  EXPECT_EQ(pool.amountOut(1, 0, in).toDec(), "782796832017");
  EXPECT_EQ(pool.applySwap(0, 1, in).toDec(), "1140122095955");
}

TEST(AdaptiveFeeWhirlpoolTest, SecondSwapEqualsAPoolBuiltWhereTheFirstEnded)
{
  struct Swap
  {
    bool exactOut;
    std::size_t in;
    u256 on(AdaptiveFeeWhirlpoolCurve& pool, const u256& amount) const
    {
      return exactOut ? pool.applySwapForOutput(in, 1 - in, amount)
                      : pool.applySwap(in, 1 - in, amount);
    }
  };
  const Swap swaps[] = {{false, 0}, {false, 1}, {true, 0}, {true, 1}};
  const u256 liquidity = D(L);
  // The second one is the larger: back it goes over the tick that the first one has
  // crossed, and onward it would cross that tick again if it started a group behind.
  const u256 firstAmount = D("20000000000000");
  const u256 secondAmount = D("30000000000000");
  for (const int32_t start : {-20000, -700, -64, -10, 0, 10, 64, 700, 20000})
  {
    const i256 net(D("100000000000000"), false);
    const std::vector<ClTick> listed = {
        {whirlpool_tick::sqrtPriceFromTick(start - 5000), net},
        {whirlpool_tick::sqrtPriceFromTick(start - 200), net},
        {whirlpool_tick::sqrtPriceFromTick(start + 300), -net},
        {whirlpool_tick::sqrtPriceFromTick(start + 5000), -net}};
    for (const std::vector<ClTick>& ticks : {std::vector<ClTick>{}, listed})
    {
      for (const Swap& first : swaps)
      {
        const AdaptiveFeeVariables v = referenceAt(start);
        AdaptiveFeeWhirlpoolCurve moved(whirlpool_tick::sqrtPriceFromTick(start), liquidity, STATIC,
                                        ticks, start, TS, constants(1500), v);
        first.on(moved, firstAmount);
        const int32_t tick = tickAt(moved.sqrtPrice());
        ASSERT_NE(WhirlpoolFeeRateManager::floorDiv(tick, 64),
                  WhirlpoolFeeRateManager::floorDiv(start, 64));
        for (const Swap& second : swaps)
        {
          SCOPED_TRACE(testing::Message()
                       << "tick " << start << ", " << ticks.size() << " listed, token " << first.in
                       << (first.exactOut ? " for an exact output" : "") << " then " << second.in
                       << (second.exactOut ? " for an exact output" : ""));
          AdaptiveFeeWhirlpoolCurve pool = moved;
          AdaptiveFeeWhirlpoolCurve built(pool.sqrtPrice(), pool.liquidity(), STATIC, ticks, tick,
                                          TS, constants(1500), v);
          EXPECT_EQ(second.on(pool, secondAmount).toDec(), second.on(built, secondAmount).toDec());
          EXPECT_EQ(pool.sqrtPrice().toDec(), built.sqrtPrice().toDec());
          EXPECT_EQ(pool.liquidity().toDec(), built.liquidity().toDec());
        }
      }
    }
  }
}

TEST(AdaptiveFeeWhirlpoolTest, SwapDownThatEndsOnAListedTickLeavesTheTickBelowIt)
{
  // 640 and -640 are edges of a tick group, 650 is not.
  for (const int32_t edge : {640, 650, -640})
  {
    for (const uint64_t net : {uint64_t{0}, uint64_t{100'000'000'000'000}})
    {
      const u256 price = whirlpool_tick::sqrtPriceFromTick(edge);
      const std::vector<ClTick> ticks = {{price, i256(u256(net), false)}};
      const int32_t start = edge + 5;
      const AdaptiveFeeVariables v = referenceAt(start);
      // The whole way is in one group, so it costs the static fee.
      OrcaWhirlpoolCurve plain(whirlpool_tick::sqrtPriceFromTick(start), D(L), STATIC, ticks);
      u256 lo(1);
      u256 hi = D("1000000000000");
      while (lo < hi)
      {
        const u256 mid = (lo + hi) / u256(2);
        OrcaWhirlpoolCurve probe = plain;
        probe.applySwap(0, 1, mid);
        if (probe.sqrtPrice() > price)
        {
          lo = mid + u256(1);
        }
        else
        {
          hi = mid;
        }
      }
      AdaptiveFeeWhirlpoolCurve pool(whirlpool_tick::sqrtPriceFromTick(start), D(L), STATIC, ticks,
                                     start, TS, constants(1500), v);
      pool.applySwap(0, 1, lo);
      ASSERT_EQ(pool.sqrtPrice().toDec(), price.toDec());
      ASSERT_EQ(pool.liquidity().toDec(), (D(L) - u256(net)).toDec());
      const AdaptiveFeeWhirlpoolCurve built(price, pool.liquidity(), STATIC, ticks, edge - 1, TS,
                                            constants(1500), v);
      const AdaptiveFeeWhirlpoolCurve bare(price, pool.liquidity(), STATIC, {}, edge - 1, TS,
                                           constants(1500), v);
      const u256 in = D("5000000000000");
      for (const std::size_t i : {0u, 1u})
      {
        SCOPED_TRACE(testing::Message() << "tick " << edge << ", net " << net << ", token " << i);
        EXPECT_EQ(pool.amountOut(i, 1 - i, in).toDec(), built.amountOut(i, 1 - i, in).toDec());
      }
      EXPECT_EQ(pool.amountOut(0, 1, in).toDec(), bare.amountOut(0, 1, in).toDec());
    }
  }
}

TEST(AdaptiveFeeWhirlpoolTest, CurrentTickGivesTheSideOfATickWithoutLiquidity)
{
  const u256 price = whirlpool_tick::sqrtPriceFromTick(640);
  const std::vector<ClTick> listed = {{price, i256(0)}};
  AdaptiveFeeVariables v;
  v.lastReferenceUpdateTimestamp = TS;
  const auto out = [&](const std::vector<ClTick>& ticks, int32_t tick, std::size_t i)
  {
    return AdaptiveFeeWhirlpoolCurve(price, D(L), STATIC, ticks, tick, TS, constants(1500), v)
        .amountOut(i, 1 - i, u256(1'000'000'000))
        .toDec();
  };
  // Crossed: the swap down starts below the tick, with no empty step at it.
  EXPECT_EQ(out(listed, 639, 0), "1057582629");
  EXPECT_EQ(out(listed, 639, 0), out({}, 639, 0));
  // Not crossed: the swap up starts at the tick.
  EXPECT_EQ(out(listed, 640, 1), out({}, 640, 1));
  // From the other side a swap crosses the tick first and goes on in the next group.
  EXPECT_EQ(out(listed, 640, 0), out({}, 639, 0));
  EXPECT_EQ(out(listed, 639, 1), out({}, 640, 1));
}

TEST(AdaptiveFeeWhirlpoolTest, SetTimeMatchesFreshCurveAcrossDecayRegions)
{
  AdaptiveFeeVariables v;
  v.lastReferenceUpdateTimestamp = TS;
  v.lastMajorSwapTimestamp = TS;
  v.volatilityReference = 33883;
  v.volatilityAccumulator = 33883;
  v.tickGroupIndexReference = 0;

  const AdaptiveFeeConstants c = constants(1500);
  const u256 in = D("10000000000");

  // < filterPeriod (29s), between filterPeriod and decayPeriod (30s, 599s), >= decayPeriod (600s)
  for (const uint64_t dt : {uint64_t{29}, uint64_t{30}, uint64_t{599}, uint64_t{600}})
  {
    AdaptiveFeeWhirlpoolCurve moved(D(SP), D(L), STATIC, {}, 0, TS, c, v);
    moved.setTime(TS - 10);  // earlier timestamp ignored
    EXPECT_EQ(moved.timestamp(), TS);
    moved.setTime(TS + dt);
    EXPECT_EQ(moved.timestamp(), TS + dt);

    const AdaptiveFeeWhirlpoolCurve fresh(D(SP), D(L), STATIC, {}, 0, TS + dt, c, v);
    const AdaptiveFeeVariables before = moved.variables();
    for (const std::size_t i : {0u, 1u})
    {
      EXPECT_EQ(moved.amountOut(i, 1 - i, in).toDec(), fresh.amountOut(i, 1 - i, in).toDec());
    }
    // amountOut leaves pool fee variables untouched
    EXPECT_EQ(moved.variables().volatilityReference, before.volatilityReference);
    EXPECT_EQ(moved.variables().volatilityAccumulator, before.volatilityAccumulator);
    EXPECT_EQ(moved.variables().lastReferenceUpdateTimestamp, before.lastReferenceUpdateTimestamp);
    EXPECT_EQ(moved.variables().lastMajorSwapTimestamp, before.lastMajorSwapTimestamp);
  }
}

TEST(AdaptiveFeeWhirlpoolTest, UpdateReferenceBoundariesMatchChain)
{
  AdaptiveFeeConstants c = constants(1500);
  WhirlpoolFeeRateManager mgr{c};

  const uint64_t baseTs = 1798722267;
  const uint64_t deltas[] = {29, 30, 599, 600};
  const uint32_t expectedRef[] = {33883u, 16941u, 16941u, 0u};

  for (std::size_t k = 0; k < 4; ++k)
  {
    AdaptiveFeeVariables v;
    v.lastReferenceUpdateTimestamp = baseTs;
    v.lastMajorSwapTimestamp = 1798722123;
    v.volatilityReference = 33883;
    v.volatilityAccumulator = 33883;
    v.tickGroupIndexReference = -6932;

    mgr.updateReference(v, -6932, baseTs + deltas[k]);
    EXPECT_EQ(v.volatilityReference, expectedRef[k]);
  }
}

TEST(AdaptiveFeeWhirlpoolTest, LastMajorSwapTimestampUpdatesAtThresholdBothDirections)
{
  const AdaptiveFeeConstants c = constants(1500);
  const u256 q64 = u256::fromDec("18446744073709551616");
  const u256 factor = whirlpool_tick::sqrtPriceFromTick(static_cast<int32_t>(c.majorSwapThresholdTicks));
  const u256 startSqrt = D(SP);

  auto makePool = [&]()
  {
    AdaptiveFeeVariables v;
    v.lastReferenceUpdateTimestamp = TS;
    v.lastMajorSwapTimestamp = TS - 1000;
    AdaptiveFeeWhirlpoolCurve pool(startSqrt, D(L), STATIC, {}, 0, TS, c, v);
    pool.setTime(TS + 50);
    return pool;
  };

  for (const bool aToB : {true, false})
  {
    const std::size_t i = aToB ? 0u : 1u;
    const std::size_t j = 1u - i;

    u256 lo(1);
    u256 hi = D("50000000000000");
    while (lo < hi)
    {
      const u256 mid = (lo + hi) / u256(2);
      auto probe = makePool();
      probe.applySwap(i, j, mid);
      const u256 post = probe.sqrtPrice();
      const u256 smaller = startSqrt < post ? startSqrt : post;
      const u256 larger = startSqrt < post ? post : startSqrt;
      if (larger >= mulDiv(smaller, factor, q64))
      {
        hi = mid;
      }
      else
      {
        lo = mid + u256(1);
      }
    }

    // Just below threshold: lastMajorSwapTimestamp unchanged.
    auto below = makePool();
    below.applySwap(i, j, lo - u256(1));
    EXPECT_EQ(below.variables().lastMajorSwapTimestamp, TS - 1000);

    // At/above threshold: lastMajorSwapTimestamp becomes the swap timestamp.
    auto atThreshold = makePool();
    atThreshold.applySwap(i, j, lo);
    EXPECT_EQ(atThreshold.variables().lastMajorSwapTimestamp, TS + 50);
  }

  // Zero-amount swap never updates lastMajorSwapTimestamp.
  auto zeroPool = makePool();
  zeroPool.applySwap(0, 1, u256(0));
  EXPECT_EQ(zeroPool.variables().lastMajorSwapTimestamp, TS - 1000);
}

}  // namespace
