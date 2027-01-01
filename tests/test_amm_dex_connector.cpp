/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/concentrated_liquidity_curve.h"
#include "lrvx/backtest/constant_product_curve.h"
#include "lrvx/backtest/meteora_dlmm_curve.h"
#include "lrvx/backtest/stableswap_curve.h"
#include "lrvx/book/nlevel_order_book.h"
#include "lrvx/connector/amm_dex_connector.h"
#include "lrvx/testing/comma_locale.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <vector>

using namespace lrvx;

namespace
{

// 18-decimal tokens, reserves 1000 base / 2000 quote, so the marginal price is
// about 2 quote per base. levelSize 1 base.
ConstantProductCurve makePool()
{
  return ConstantProductCurve(u256::fromDec("1000000000000000000000"),
                              u256::fromDec("2000000000000000000000"), 997, 1000);
}

TEST(AmmDexConnectorTest, CurveStateSynthesizesBook)
{
  // No fee, so the marginal price is exactly the reserve ratio (~2) and the level
  // spread comes purely from depth impact.
  ConstantProductCurve curve(u256::fromDec("1000000000000000000000"),
                             u256::fromDec("2000000000000000000000"), 1, 1);
  AmmDexConnector conn("amm", 1, curve, 0, 1, 18, 18, 3, u256::fromDec("1000000000000000000"));

  bool gotBook = false;
  std::vector<BookLevel> bids, asks;
  conn.setCallbacks(
      [&](const BookUpdateEvent& ev)
      {
        gotBook = true;
        bids.assign(ev.update.bids.begin(), ev.update.bids.end());
        asks.assign(ev.update.asks.begin(), ev.update.asks.end());
      },
      [](const TradeEvent&) {});

  conn.republish();

  ASSERT_TRUE(gotBook);
  ASSERT_EQ(bids.size(), 3u);
  ASSERT_EQ(asks.size(), 3u);
  const double spot = 2.0;
  EXPECT_NEAR(asks[0].price.toDouble(), spot, 0.05);
  EXPECT_LT(bids[0].price.toDouble(), spot);
  EXPECT_GT(asks[0].price.toDouble(), spot);
  EXPECT_LT(bids[1].price.toDouble(), bids[0].price.toDouble());
  EXPECT_GT(asks[1].price.toDouble(), asks[0].price.toDouble());
}

TEST(AmmDexConnectorTest, SwapEmitsTrade)
{
  // No fee (feeNum == feeDen), reserves 1000/1000.
  ConstantProductCurve curve(u256::fromDec("1000000000000000000000"),
                             u256::fromDec("1000000000000000000000"), 1, 1);
  AmmDexConnector conn("amm", 1, curve, 0, 1, 18, 18, 2, u256::fromDec("1000000000000000000"));

  bool gotTrade = false;
  TradeEvent captured;
  conn.setCallbacks([](const BookUpdateEvent&) {},
                    [&](const TradeEvent& ev)
                    {
                      gotTrade = true;
                      captured = ev;
                    });

  conn.onSwap(u256::fromDec("10000000000000000000"), true, 12345);  // sell 10 base

  ASSERT_TRUE(gotTrade);
  EXPECT_EQ(captured.trade.symbol, 1u);
  EXPECT_FALSE(captured.trade.isBuy);  // sold base into the pool
  EXPECT_NEAR(captured.trade.quantity.toDouble(), 10.0, 1e-6);
  EXPECT_GT(captured.trade.price.toDouble(), 0.0);
  EXPECT_EQ(captured.trade.exchangeTsNs.raw(), 12345);
}

TEST(AmmDexConnectorTest, ExchangeId)
{
  ConstantProductCurve curve = makePool();
  AmmDexConnector conn("uniswap", 1, curve, 0, 1, 18, 18, 1, u256::fromDec("1000000000000000000"));
  EXPECT_EQ(conn.exchangeId(), "uniswap");
}

// The connector prices through the INTokenCurve interface, so any curve drives it.
TEST(AmmDexConnectorTest, PricesOverInterfaceReference)
{
  ConstantProductCurve cp = makePool();
  INTokenCurve& curve = cp;
  AmmDexConnector conn("amm", 1, curve, 0, 1, 18, 18, 1, u256::fromDec("1000000000000000000"));

  bool gotBook = false;
  conn.setCallbacks([&](const BookUpdateEvent&)
                    { gotBook = true; }, [](const TradeEvent&) {});
  conn.republish();
  EXPECT_TRUE(gotBook);
}

}  // namespace

// Under a comma locale (setlocale(LC_ALL, "") for a German or French user)
// std::stod read "10.000000000000000000" as 10 and "0.000001..." as 0: amounts
// were cut to whole tokens, trade prices were wrong and the book could lose
// its asks. The book and a swap now come out exactly as under the default
// locale.
namespace
{

struct AmmSnapshot
{
  std::vector<BookLevel> bids, asks;
  TradeEvent trade;
};

AmmSnapshot runAmm()
{
  ConstantProductCurve curve(u256::fromDec("1000000000000000000000"),
                             u256::fromDec("2000000000000000000000"), 997, 1000);
  AmmDexConnector conn("amm", 1, curve, 0, 1, 18, 18, 3, u256::fromDec("1500000000000000000"));
  AmmSnapshot snap;
  conn.setCallbacks(
      [&](const BookUpdateEvent& ev)
      {
        snap.bids.assign(ev.update.bids.begin(), ev.update.bids.end());
        snap.asks.assign(ev.update.asks.begin(), ev.update.asks.end());
      },
      [&](const TradeEvent& ev)
      { snap.trade = ev; });
  conn.republish();
  conn.onSwap(u256::fromDec("2500000000000000000"), true, 12345);  // sell 2.5 base
  return snap;
}

void expectSameLevels(const std::vector<BookLevel>& got, const std::vector<BookLevel>& want)
{
  ASSERT_EQ(got.size(), want.size());
  for (size_t i = 0; i < want.size(); ++i)
  {
    EXPECT_EQ(got[i].price.raw(), want[i].price.raw()) << i;
    EXPECT_EQ(got[i].quantity.raw(), want[i].quantity.raw()) << i;
  }
}

}  // namespace

TEST(AmmDexConnectorTest, SameBookAndTradesUnderACommaLocale)
{
  const AmmSnapshot want = runAmm();
  ASSERT_EQ(want.asks.size(), 3u);
  EXPECT_NEAR(want.trade.trade.quantity.toDouble(), 2.5, 1e-9);

  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  const AmmSnapshot got = runAmm();
  expectSameLevels(got.bids, want.bids);
  expectSameLevels(got.asks, want.asks);
  EXPECT_EQ(got.trade.trade.quantity.raw(), want.trade.trade.quantity.raw());
  EXPECT_EQ(got.trade.trade.price.raw(), want.trade.trade.price.raw());
}

namespace
{

double human(const u256& wei, unsigned decimals)
{
  return lrvx::util::stodC(wei.toDecimalString(decimals));
}

void expectClose(double got, double want, const char* what, std::size_t level)
{
  const double scale = std::max(1.0, std::abs(want));
  EXPECT_NEAR(got, want, 1e-6 * scale) << what << " level " << level;
}

struct BookSizes
{
  std::size_t bids{0};
  std::size_t asks{0};
};

// Each side's prefix sum must be what the curve itself gives for that prefix:
// bids telescope at levelSize of base, asks telescope at equal quote steps.
void expectBookMatchesCurve(INTokenCurve& curve, unsigned baseDec, unsigned quoteDec,
                            const u256& levelSize, int levels, BookSizes* sizes = nullptr)
{
  AmmDexConnector conn("amm", 1, curve, 0, 1, baseDec, quoteDec, levels, levelSize);

  bool gotBook = false;
  std::vector<BookLevel> bids, asks;
  conn.setCallbacks(
      [&](const BookUpdateEvent& ev)
      {
        gotBook = true;
        bids.assign(ev.update.bids.begin(), ev.update.bids.end());
        asks.assign(ev.update.asks.begin(), ev.update.asks.end());
      },
      [](const TradeEvent&) {});
  conn.republish();

  if (sizes != nullptr)
  {
    sizes->bids = bids.size();
    sizes->asks = asks.size();
  }
  ASSERT_TRUE(gotBook);
  ASSERT_FALSE(bids.empty());
  ASSERT_FALSE(asks.empty());
  ASSERT_LE(bids.size(), static_cast<std::size_t>(levels));
  ASSERT_LE(asks.size(), static_cast<std::size_t>(levels));

  double bidQuote = 0.0;
  double bidQty = 0.0;
  for (std::size_t k = 0; k < bids.size(); ++k)
  {
    EXPECT_GT(bids[k].price.raw(), 0) << "bid " << k;
    EXPECT_GT(bids[k].quantity.raw(), 0) << "bid " << k;
    bidQuote += bids[k].price.toDouble() * bids[k].quantity.toDouble();
    bidQty += bids[k].quantity.toDouble();
    const u256 sold = levelSize * u256(static_cast<uint64_t>(k + 1));
    expectClose(bidQuote, human(curve.amountOut(0, 1, sold), quoteDec), "bid quote", k);
    expectClose(bidQty, human(sold, baseDec), "bid qty", k);
  }

  const u256 quoteStep = curve.amountOut(0, 1, levelSize);
  ASSERT_FALSE(quoteStep.isZero());
  double askQuote = 0.0;
  double askQty = 0.0;
  for (std::size_t k = 0; k < asks.size(); ++k)
  {
    EXPECT_GT(asks[k].price.raw(), 0) << "ask " << k;
    EXPECT_GT(asks[k].quantity.raw(), 0) << "ask " << k;
    askQuote += asks[k].price.toDouble() * asks[k].quantity.toDouble();
    askQty += asks[k].quantity.toDouble();
    const u256 spent = quoteStep * u256(static_cast<uint64_t>(k + 1));
    expectClose(askQty, human(curve.amountOut(1, 0, spent), baseDec), "ask qty", k);
    expectClose(askQuote, human(spent, quoteDec), "ask quote", k);
  }

  EXPECT_LT(bids.front().price.toDouble(), asks.front().price.toDouble());
}

}  // namespace

TEST(AmmDexConnectorTest, BookLevelsMatchCurveAmounts)
{
  const u256 q96 = u256::fromDec("79228162514264337593543950336");
  const unsigned decimals[][2] = {{18, 6}, {6, 18}};

  for (const auto& dec : decimals)
  {
    const unsigned baseDec = dec[0];
    const unsigned quoteDec = dec[1];
    SCOPED_TRACE(baseDec);

    const u256 unitBase = u256::pow10(baseDec);
    const u256 unitQuote = u256::pow10(quoteDec);
    const u256 levelSize = u256(10) * unitBase;

    // Constant product: 1000 base / 2,000,000 quote, 0 / 0.30% / 1% fee.
    {
      const uint64_t fees[][2] = {{1, 1}, {997, 1000}, {99, 100}};
      for (const auto& fee : fees)
      {
        ConstantProductCurve curve(u256(1000) * unitBase, u256(2000000) * unitQuote, fee[0],
                                   fee[1]);
        expectBookMatchesCurve(curve, baseDec, quoteDec, levelSize, 5);
      }
    }

    // Stable swap: 1,000,000 of each, A 100.
    {
      const std::vector<u256> balances{u256(1000000) * unitBase, u256(1000000) * unitQuote};
      const std::vector<u256> rates{u256::pow10(36 - baseDec), u256::pow10(36 - quoteDec)};
      const u256 fees[]{u256(0), u256(30000000), u256(100000000)};
      for (const u256& fee : fees)
      {
        StableSwapCurve curve(balances, rates, 100, fee, u256(0));
        expectBookMatchesCurve(curve, baseDec, quoteDec, u256(10000) * unitBase, 5);
      }
    }

    const u256 sqrtP = (baseDec == 18) ? q96 / u256(1000000) : q96 * u256(1000000);

    // Concentrated liquidity near a price of 1, with a narrower range crossed
    // by the levels on both sides.
    {
      const u256 wideL = u256::pow10(15);
      const u256 narrowL = wideL / u256(2);
      const std::vector<ClTick> ticks{
          {sqrtP / u256(2), i256(wideL, false)},
          {sqrtP * u256(99) / u256(100), i256(narrowL, false)},
          {sqrtP * u256(101) / u256(100), i256(narrowL, true)},
          {sqrtP * u256(2), i256(wideL, true)},
      };
      for (const uint32_t feePips : {0u, 3000u, 10000u})
      {
        ConcentratedLiquidityCurve curve(sqrtP, wideL + narrowL, feePips, ticks);
        expectBookMatchesCurve(curve, baseDec, quoteDec, levelSize, 5);
      }
    }

    // A range of about 2% around the price: liquidity ends before the fifth
    // level on both sides.
    {
      const u256 liq = u256::pow10(15);
      const std::vector<ClTick> ticks{
          {sqrtP * u256(98) / u256(100), i256(liq, false)},
          {sqrtP * u256(102) / u256(100), i256(liq, true)},
      };
      ConcentratedLiquidityCurve curve(sqrtP, liq, 3000, ticks);
      BookSizes sizes;
      expectBookMatchesCurve(curve, baseDec, quoteDec, levelSize, 5, &sizes);
      EXPECT_LT(sizes.bids, 5u);
      EXPECT_LT(sizes.asks, 5u);
    }
  }
}

TEST(AmmDexConnectorTest, BookKeepsEveryLevelAtTheSamePrice)
{
  const u256 sol = u256::pow10(9);
  const u256 usdc = u256::pow10(6);
  MeteoraDlmmCurve pool(-1600, 10,
                        {{-1601, u256(0), usdc * u256(20000)},
                         {-1600, sol * u256(50), usdc * u256(20000)},
                         {-1599, sol * u256(50), u256(0)}},
                        DlmmFeeParams{10000, 0, 40000, 30, 600, 5000, 350000}, DlmmVolatility{},
                        1000000);
  AmmDexConnector conn("dlmm", 1, pool, 0, 1, 9, 6, 5, sol * u256(10));

  std::vector<BookLevel> bids, asks;
  NLevelOrderBook<> book(Price::fromRaw(1));
  conn.setCallbacks(
      [&](const BookUpdateEvent& ev)
      {
        bids.assign(ev.update.bids.begin(), ev.update.bids.end());
        asks.assign(ev.update.asks.begin(), ev.update.asks.end());
        book.applyBookUpdate(ev);
      },
      [](const TradeEvent&) {});
  conn.republish();

  ASSERT_FALSE(bids.empty());
  ASSERT_FALSE(asks.empty());
  int64_t publishedBidQty = 0;
  for (const BookLevel& level : bids)
  {
    publishedBidQty += level.quantity.raw();
  }
  int64_t publishedAskQty = 0;
  for (const BookLevel& level : asks)
  {
    publishedAskQty += level.quantity.raw();
  }

  int64_t bookBidQty = 0;
  for (const auto& level : book.getBidLevels(100))
  {
    bookBidQty += level.quantity.raw();
  }
  int64_t bookAskQty = 0;
  for (const auto& level : book.getAskLevels(100))
  {
    bookAskQty += level.quantity.raw();
  }
  EXPECT_EQ(bookBidQty, publishedBidQty);
  EXPECT_EQ(bookAskQty, publishedAskQty);
}
