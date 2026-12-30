/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/stableswap_curve.h"

#include <gtest/gtest.h>
#include <vector>

using namespace lrvx;

namespace
{

// 3pool: DAI(18) / USDC(6) / USDT(6), RATES [1e18, 1e30, 1e30], A 4000, fee
// 1500000 over 1e10. Vectors computed from the contract's integer algorithm,
// which matches the live 3pool get_dy to 0 wei.
const std::vector<u256> kRates{u256::pow10(18), u256::pow10(30), u256::pow10(30)};

StableSwapCurve pool(const std::vector<u256>& bal, u256 adminRate = u256(0))
{
  return StableSwapCurve(bal, kRates, 4000, u256::fromDec("1500000"), adminRate);
}

TEST(StableSwapCurveTest, BalancedToTheWei)
{
  std::vector<u256> bal{u256::fromDec("50000000000000000000000000"),  // 50M DAI
                        u256::fromDec("50000000000000"),              // 50M USDC
                        u256::fromDec("50000000000000")};             // 50M USDT
  StableSwapCurve p = pool(bal);
  EXPECT_EQ(p.amountOut(0, 1, u256::fromDec("1000000000000000000000000")).toDec(), "999845000026");
  EXPECT_EQ(p.amountOut(1, 0, u256::fromDec("1000000000000")).toDec(),
            "999845000025513770802667");
  EXPECT_EQ(p.amountOut(1, 2, u256::fromDec("2000000000000")).toDec(), "1999679976177");
}

TEST(StableSwapCurveTest, ImbalancedToTheWei)
{
  std::vector<u256> bal{u256::fromDec("80000000000000000000000000"),  // 80M DAI
                        u256::fromDec("30000000000000"),              // 30M USDC
                        u256::fromDec("40000000000000")};             // 40M USDT
  StableSwapCurve p = pool(bal);
  EXPECT_EQ(p.amountOut(0, 1, u256::fromDec("1000000000000000000000000")).toDec(), "999496915909");
  EXPECT_EQ(p.amountOut(2, 0, u256::fromDec("500000000000")).toDec(),
            "500024792183608015222149");
}

TEST(StableSwapCurveTest, ApplySwapMovesBalances)
{
  const u256 feeDenom = u256::pow10(10);
  const u256 dx = u256::fromDec("1000000000000000000000000");
  const std::vector<u256> bal{u256::fromDec("50000000000000000000000000"),
                              u256::fromDec("50000000000000"), u256::fromDec("50000000000000")};
  for (const u256& adminRate : {u256(0), feeDenom / u256(2), feeDenom})
  {
    StableSwapCurve p = pool(bal, adminRate);
    const u256 out = p.applySwap(0, 1, dx);
    // Recover raw dy from the balanced vector: out + adminFee leaves the pool.
    const u256 expectedDelta = bal[1] - p.balances()[1];
    EXPECT_EQ(p.balances()[0].toDec(), "51000000000000000000000000");  // DAI += 1M
    EXPECT_GE(expectedDelta, out);
    const u256 adminTaken = expectedDelta - out;
    if (adminRate.isZero())
    {
      EXPECT_TRUE(adminTaken.isZero());
    }
    else
    {
      EXPECT_GT(adminTaken, u256(0));
    }
  }
}

namespace
{
// Independent transcription of StableSwap3Pool.vy's exchange formulas for testing.
struct ExchangeResult
{
  u256 out;
  u256 adminFee;
  u256 quote;
};

ExchangeResult refExchange(const std::vector<u256>& bal, const std::vector<u256>& rates,
                           uint64_t A, const u256& fee, const u256& adminRate, std::size_t i,
                           std::size_t j, const u256& dx)
{
  const u256 prec = u256::pow10(18);
  const u256 feeDenom = u256::pow10(10);
  const u256 n(bal.size());
  const u256 Ann(A * bal.size());
  std::vector<u256> xp(bal.size());
  u256 S(0);
  for (std::size_t k = 0; k < bal.size(); ++k)
  {
    xp[k] = mulDiv(rates[k], bal[k], prec);
    S = S + xp[k];
  }
  u256 D = S;
  for (int it = 0; it < 255; ++it)
  {
    u256 dP = D;
    for (const u256& v : xp)
    {
      dP = mulDiv(dP, D, v * n);
    }
    const u256 Dprev = D;
    D = mulDiv(Ann * S + dP * n, D, (Ann - u256(1)) * D + (n + u256(1)) * dP);
    const u256 diff = (D > Dprev) ? (D - Dprev) : (Dprev - D);
    if (diff <= u256(1))
    {
      break;
    }
  }
  const u256 x = xp[i] + mulDiv(dx, rates[i], prec);
  u256 c = D;
  u256 S_(0);
  for (std::size_t k = 0; k < xp.size(); ++k)
  {
    if (k == j)
    {
      continue;
    }
    const u256& xk = (k == i) ? x : xp[k];
    S_ = S_ + xk;
    c = mulDiv(c, D, xk * n);
  }
  c = mulDiv(c, D, Ann * n);
  const u256 b = S_ + D / Ann;
  u256 y = D;
  for (int it = 0; it < 255; ++it)
  {
    const u256 yprev = y;
    y = (mulDiv(y, y, u256(1)) + c) / (u256(2) * yprev + b - D);
    const u256 diff = (y > yprev) ? (y - yprev) : (yprev - y);
    if (diff <= u256(1))
    {
      break;
    }
  }
  const u256 dy = xp[j] - y - u256(1);
  const u256 dyFee = mulDiv(dy, fee, feeDenom);
  const u256 out = mulDiv(dy - dyFee, prec, rates[j]);
  const u256 adminFee = mulDiv(mulDiv(dyFee, adminRate, feeDenom), prec, rates[j]);
  const u256 g = mulDiv(dy, prec, rates[j]);
  const u256 quote = g - mulDiv(fee, g, feeDenom);
  return {out, adminFee, quote};
}
}  // namespace

TEST(StableSwapCurveTest, ThousandSwapsMatchExchangeAndCheckAdminRates)
{
  const u256 dai = u256::pow10(18);
  const u256 usdc = u256::pow10(6);
  const u256 pool100M(100'000'000);
  const u256 million(1'000'000);
  const u256 fee(1'500'000);
  const u256 feeDenom = u256::pow10(10);

  for (const u256& adminRate : {u256(0), feeDenom / u256(2), feeDenom})
  {
    std::vector<u256> refBal{dai * pool100M, usdc * pool100M, usdc * pool100M};
    StableSwapCurve p(refBal, kRates, 4000, fee, adminRate);
    for (int s = 0; s < 1000; ++s)
    {
      const std::size_t i = (s % 2 == 0) ? 0 : 1;
      const std::size_t j = (s % 2 == 0) ? 1 : 0;
      const u256 dx = (s % 2 == 0) ? (dai * million) : (usdc * million);
      const ExchangeResult ref = refExchange(refBal, kRates, 4000, fee, adminRate, i, j, dx);
      refBal[i] = refBal[i] + dx;
      refBal[j] = refBal[j] - (ref.out + ref.adminFee);
      EXPECT_EQ(p.applySwap(i, j, dx).toDec(), ref.out.toDec());
      for (std::size_t k = 0; k < 3; ++k)
      {
        EXPECT_EQ(p.balances()[k].toDec(), refBal[k].toDec());
      }
    }
    if (adminRate == feeDenom)
    {
      EXPECT_EQ(p.balances()[0].toDec(), "99998751748391420092823598");
      EXPECT_EQ(p.balances()[1].toDec(), "100001248252123");
    }
  }
}

TEST(StableSwapCurveTest, QuoteAndSwapCanDifferByOneUnit)
{
  const u256 dai = u256::pow10(18);
  const u256 usdc = u256::pow10(6);
  const u256 pool100M(100'000'000);
  const u256 million(1'000'000);
  const u256 fee(1'500'000);
  const u256 feeDenom = u256::pow10(10);
  std::vector<u256> refBal{dai * pool100M, usdc * pool100M, usdc * pool100M};
  StableSwapCurve p(refBal, kRates, 4000, fee, feeDenom);
  bool sawOneUnitDiff = false;
  for (int s = 0; s < 1000; ++s)
  {
    const std::size_t i = (s % 2 == 0) ? 0 : 1;
    const std::size_t j = (s % 2 == 0) ? 1 : 0;
    const u256 dx = (s % 2 == 0) ? (dai * million) : (usdc * million);
    const u256 quote = p.amountOut(i, j, dx);
    const ExchangeResult ref = refExchange(refBal, kRates, 4000, fee, feeDenom, i, j, dx);
    const u256 swapped = p.applySwap(i, j, dx);
    refBal[i] = refBal[i] + dx;
    refBal[j] = refBal[j] - (ref.out + ref.adminFee);
    EXPECT_EQ(quote.toDec(), ref.quote.toDec());
    EXPECT_EQ(swapped.toDec(), ref.out.toDec());
    const u256 diff = (quote > swapped) ? (quote - swapped) : (swapped - quote);
    if (diff == u256(1))
    {
      sawOneUnitDiff = true;
      break;
    }
  }
  EXPECT_TRUE(sawOneUnitDiff);
}

TEST(StableSwapCurveTest, ZeroOutputSwapStillTakesInput)
{
  const u256 dai = u256::pow10(18);
  const u256 usdc = u256::pow10(6);
  const u256 pool100M(100'000'000);
  const u256 fee(1'500'000);
  const u256 feeDenom = u256::pow10(10);
  StableSwapCurve p({dai * pool100M, usdc * pool100M, usdc * pool100M}, kRates, 4000, fee,
                    feeDenom);
  EXPECT_EQ(p.applySwap(0, 1, u256(1)).toDec(), "0");
  EXPECT_EQ(p.balances()[0].toDec(), "100000000000000000000000001");
  EXPECT_EQ(p.balances()[1].toDec(), "100000000000000");
}

TEST(StableSwapCurveTest, CloneIsIndependent)
{
  std::vector<u256> bal{u256::fromDec("50000000000000000000000000"),
                        u256::fromDec("50000000000000"), u256::fromDec("50000000000000")};
  StableSwapCurve p = pool(bal);
  EXPECT_EQ(p.tokenCount(), 3u);
  auto copy = p.clone();
  copy->applySwap(0, 1, u256::fromDec("1000000000000000000000000"));
  EXPECT_EQ(p.balances()[0].toDec(), "50000000000000000000000000");  // original intact
}

}  // namespace
