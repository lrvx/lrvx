/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/constant_product_curve.h"
#include "lrvx/connector/amm_dex_connector.h"
#include "lrvx/testing/comma_locale.h"

#include <gtest/gtest.h>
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
