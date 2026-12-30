/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/repegging_cryptoswap_pool.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

u256 e(const char* s) { return u256::fromDec(s); }

// A live tricrypto2 snapshot. Applying one swap (50,000 USDT -> WETH, dt 300s)
// drives the full tweak_price: the EMA oracle, the xcp_profit / virtual_price
// update, and a price-scale repeg. The expected post-swap state is from the
// contract's integer tweak_price (transcription whose components -- newton_D /
// newton_y, geometric_mean / virtual_price, halfpow -- are each verified against
// the live pool).
RepeggingCryptoswapPool snapshot(const u256& dt = u256(300))
{
  return RepeggingCryptoswapPool(
      {e("3146642156353"), e("5036653109"), e("1918331947286142193477")},  // balances
      {u256::pow10(12), u256::pow10(10), u256(1)},                         // precisions
      {e("61273887361742323622141"), e("1586761157964874558441")},         // price_scale
      1707629, e("11809167828997"),                                        // A, gamma
      e("3000000"), e("30000000"), e("500000000000000"),                   // mid, out, fee_gamma
      {e("62273790044523572607131"), e("1631903369313083162152")},         // price_oracle
      {e("62193952649926661446180"), e("1630805403745550899919")},         // last_prices
      e("1139925123781020459"), e("1069963754814589039"),                  // xcp_profit, vp
      e("9276190443093409994891544"), e("6284687250757967563960"),         // D, total_supply
      e("600"), e("2000000000000"), e("490000000000000"),                  // ma_half_time, aep, adj
      false, dt);                                                          // not_adjusted, dt
}

TEST(RepeggingCryptoswapPoolTest, TweakPriceMatchesContract)
{
  RepeggingCryptoswapPool pool = snapshot();
  const u256 out = pool.applySwap(0, 2, e("50000000000"));  // 50k USDT -> WETH
  EXPECT_EQ(out.toDec(), "30090245653195501000");
  EXPECT_EQ(pool.priceOracle()[0].toDec(), "62250406213496417163820");
  EXPECT_EQ(pool.priceOracle()[1].toDec(), "1631581782650161141168");
  EXPECT_EQ(pool.xcpProfit().toDec(), "1139938024014649697");
  EXPECT_EQ(pool.virtualPrice().toDec(), "1069975525973047594");
  // The repeg fired: price_scale stepped toward the oracle.
  EXPECT_EQ(pool.priceScale()[0].toDec(), "61288640971209585135304");
  EXPECT_EQ(pool.priceScale()[1].toDec(), "1587438324607891849475");
}

TEST(RepeggingCryptoswapPoolTest, CloneIsIndependent)
{
  RepeggingCryptoswapPool pool = snapshot();
  auto clone = pool.clone();
  clone->applySwap(0, 2, e("50000000000"));
  // Original price scale untouched by the clone's swap.
  EXPECT_EQ(pool.priceScale()[0].toDec(), "61273887361742323622141");
}

// With this much time between swaps the oracle's average keeps nothing of its old
// value, so after a swap it holds the last prices that the swap before it left.
const u256 kLongDt = u256(600 * 100);

std::vector<u256> lastPricesAfter(const RepeggingCryptoswapPool& pool)
{
  RepeggingCryptoswapPool next = pool;
  next.applySwap(0, 2, e("50000000000"));
  return next.priceOracle();
}

void expectWithin(const u256& got, const u256& want, uint64_t partsPerMillion)
{
  const u256 diff = (got > want) ? (got - want) : (want - got);
  EXPECT_TRUE(diff * u256(1000000) <= want * u256(partsPerMillion))
      << got.toDec() << " against " << want.toDec();
}

// The smallest input whose output is above `floor`.
u256 smallestInputOver(const RepeggingCryptoswapPool& pool, std::size_t i, std::size_t j,
                       const u256& floor)
{
  u256 lo(0);
  u256 hi(1);
  while (!(pool.amountOut(i, j, hi) > floor))
  {
    hi = hi * u256(2);
  }
  while (hi - lo > u256(1))
  {
    const u256 mid = (lo + hi) / u256(2);
    if (pool.amountOut(i, j, mid) > floor)
    {
      hi = mid;
    }
    else
    {
      lo = mid;
    }
  }
  return hi;
}

const u256 kPrecision[] = {u256::pow10(12), u256::pow10(10), u256(1)};

// Applies one swap and checks which price it left: its own, or the one of the
// pool's state.
void expectPriceSource(std::size_t i, std::size_t j, const u256& dx, bool own)
{
  SCOPED_TRACE(std::to_string(i) + " -> " + std::to_string(j) + ", dx " + dx.toDec());
  // Last prices read off the state: a swap with an output of 0 barely moves it.
  RepeggingCryptoswapPool still = snapshot(kLongDt);
  ASSERT_TRUE(still.applySwap(0, 1, u256(1)).isZero());
  const std::vector<u256> state = lastPricesAfter(still);

  RepeggingCryptoswapPool pool = snapshot(kLongDt);
  const std::vector<u256> before = lastPricesAfter(pool);
  const u256 dxp = dx * kPrecision[i];
  const u256 dyp = pool.applySwap(i, j, dx) * kPrecision[j];
  const std::vector<u256> last = lastPricesAfter(pool);

  if (own)
  {
    const u256 one = u256::pow10(18);
    const std::size_t k = (j == 0 ? i : j) - 1;
    const u256 p = (i == 0)   ? dxp * one / dyp
                   : (j == 0) ? dyp * one / dxp
                              : before[i - 1] * dxp / dyp;
    EXPECT_EQ(last[k].toDec(), p.toDec());
    EXPECT_EQ(last[1 - k].toDec(), before[1 - k].toDec());  // the other price stays
  }
  else
  {
    // The swaps here are under 100 USD in a pool of 9 million.
    expectWithin(last[0], state[0], 50);
    expectWithin(last[1], state[1], 50);
  }
}

// Pairs whose input reaches 10**5 units after the output does.
TEST(RepeggingCryptoswapPoolTest, InputDecidesWhetherTheSwapSetsThePrice)
{
  const std::size_t pairs[][2] = {{0, 2}, {1, 0}, {1, 2}};
  for (const auto& [i, j] : pairs)
  {
    const u256 atLimit = u256::pow10(5);
    ASSERT_TRUE(snapshot().amountOut(i, j, atLimit) > atLimit);
    expectPriceSource(i, j, atLimit, false);
    expectPriceSource(i, j, atLimit + u256(1), true);
  }
}

// Pairs whose output reaches 10**5 units last.
TEST(RepeggingCryptoswapPoolTest, OutputDecidesWhetherTheSwapSetsThePrice)
{
  const std::size_t pairs[][2] = {{0, 1}, {2, 0}, {2, 1}};
  for (const auto& [i, j] : pairs)
  {
    const u256 limit = u256::pow10(5);
    const u256 over = smallestInputOver(snapshot(), i, j, limit);
    ASSERT_TRUE(over - u256(1) > limit);
    expectPriceSource(i, j, over - u256(1), false);
    expectPriceSource(i, j, over, true);
  }
}

// The prices read off the state are the pool's marginal ones: what an ordinary
// swap pays, less its fee.
TEST(RepeggingCryptoswapPoolTest, SwapWithNoOutputLeavesTheMarketPrice)
{
  RepeggingCryptoswapPool pool = snapshot(kLongDt);
  const u256 dx = e("1000000000");  // 1,000 USDT
  const u256 one = u256::pow10(18);
  const u256 btc = dx * kPrecision[0] * one / (pool.amountOut(0, 1, dx) * kPrecision[1]);
  const u256 eth = dx * kPrecision[0] * one / (pool.amountOut(0, 2, dx) * kPrecision[2]);

  EXPECT_TRUE(pool.applySwap(0, 1, u256(100)).isZero());
  const std::vector<u256> last = lastPricesAfter(pool);
  expectWithin(last[0], btc, 3500);
  expectWithin(last[1], eth, 3500);
}

TEST(RepeggingCryptoswapPoolTest, TinySwapsDoNotMoveTheOracle)
{
  RepeggingCryptoswapPool plain = snapshot();
  plain.applySwap(0, 2, e("50000000000"));

  RepeggingCryptoswapPool pool = snapshot();
  for (int k = 0; k < 10; ++k)
  {
    EXPECT_TRUE(pool.applySwap(0, 1, u256(100)).isZero());
  }
  pool.applySwap(0, 2, e("50000000000"));
  expectWithin(pool.priceOracle()[0], plain.priceOracle()[0], 1000);
  expectWithin(pool.priceOracle()[1], plain.priceOracle()[1], 1000);
}

}  // namespace
