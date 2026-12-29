/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/strategy/quoter.h"

#include <gtest/gtest.h>

using namespace lrvx;

namespace
{

Quoter q(int32_t halfSpreadBps, int levels, int32_t stepBps, double skew)
{
  return Quoter(halfSpreadBps, levels, Quantity::fromDouble(1.0), stepBps, skew);
}

TEST(QuoterTest, SymmetricNoSkew)
{
  auto quoter = q(10, 1, 5, 0.0);  // 10 bps half-spread
  auto levels = quoter.quotes(Price::fromDouble(100.0), Quantity{});
  ASSERT_EQ(levels.size(), 2u);
  // levels[0] = bid, levels[1] = ask.
  EXPECT_EQ(levels[0].side, Side::BUY);
  EXPECT_EQ(levels[1].side, Side::SELL);
  EXPECT_NEAR(levels[0].price.toDouble(), 99.9, 1e-6);
  EXPECT_NEAR(levels[1].price.toDouble(), 100.1, 1e-6);
  // Midpoint is the fair price.
  EXPECT_NEAR((levels[0].price.toDouble() + levels[1].price.toDouble()) / 2.0, 100.0, 1e-6);
}

TEST(QuoterTest, LevelsStepOut)
{
  auto quoter = q(10, 2, 5, 0.0);  // 2 levels, +5 bps per level
  auto levels = quoter.quotes(Price::fromDouble(100.0), Quantity{});
  ASSERT_EQ(levels.size(), 4u);
  // levels: bid0, ask0, bid1, ask1.
  EXPECT_LT(levels[2].price.toDouble(), levels[0].price.toDouble());  // bid1 < bid0
  EXPECT_GT(levels[3].price.toDouble(), levels[1].price.toDouble());  // ask1 > ask0
  EXPECT_NEAR(levels[2].price.toDouble(), 99.85, 1e-6);               // 100 * (1 - 0.0015)
}

TEST(QuoterTest, InventorySkewLongPullsQuotesDown)
{
  auto quoter = q(10, 1, 5, 1.0);  // 1 bps per unit of inventory
  auto flat = quoter.quotes(Price::fromDouble(100.0), Quantity{});
  auto longInv = quoter.quotes(Price::fromDouble(100.0), Quantity::fromDouble(10.0));
  // 10 units long -> reservation = 100 * (1 - 10bps) = 99.9; both quotes lower.
  EXPECT_LT(longInv[0].price.toDouble(), flat[0].price.toDouble());
  EXPECT_LT(longInv[1].price.toDouble(), flat[1].price.toDouble());
}

TEST(QuoterTest, ReservationPriceSign)
{
  auto quoter = q(10, 1, 5, 1.0);
  Price fair = Price::fromDouble(100.0);
  EXPECT_NEAR(quoter.reservationPrice(fair, Quantity{}).toDouble(), 100.0, 1e-6);
  EXPECT_LT(quoter.reservationPrice(fair, Quantity::fromDouble(5.0)).toDouble(), 100.0);
  EXPECT_GT(quoter.reservationPrice(fair, Quantity::fromDouble(-5.0)).toDouble(), 100.0);
}

// Regression: a large inventory must not drive the reservation price or the
// ladder negative. The skew is capped.
TEST(QuoterTest, LargeInventoryKeepsQuotesPositive)
{
  auto quoter = q(20, 3, 10, 0.5);  // 0.5 bps per unit of inventory
  Price fair = Price::fromDouble(100.0);
  // A billion units of inventory: uncapped, this would push the price far
  // negative.
  Quantity huge = Quantity::fromDouble(1'000'000'000.0);
  Price res = quoter.reservationPrice(fair, huge);
  EXPECT_GT(res.toDouble(), 0.0);

  auto levels = quoter.quotes(fair, huge);
  ASSERT_FALSE(levels.empty());
  for (const auto& lvl : levels)
  {
    EXPECT_GT(lvl.price.toDouble(), 0.0);
  }
}

TEST(QuoterTest, ShouldRequoteRespectsTolerance)
{
  const Price tick = Price::fromDouble(0.01);
  const Price resting = Price::fromDouble(100.0);
  EXPECT_FALSE(Quoter::shouldRequote(resting, Price::fromDouble(100.05), tick, 5));
  EXPECT_FALSE(Quoter::shouldRequote(resting, Price::fromDouble(99.95), tick, 5));
  EXPECT_TRUE(Quoter::shouldRequote(resting, Price::fromDouble(100.051), tick, 5));
  EXPECT_TRUE(Quoter::shouldRequote(resting, Price::fromDouble(99.94), tick, 5));
  EXPECT_FALSE(Quoter::shouldRequote(resting, resting, tick, 0));
  EXPECT_TRUE(Quoter::shouldRequote(resting, Price::fromDouble(100.01), tick, 0));
}

TEST(QuoterTest, LeavesOutBidsAtZeroAndBelow)
{
  // Offsets of 50%, 100% and 150%: only the first bid is above zero.
  const auto levels = q(5000, 3, 5000, 0.0).quotes(Price::fromDouble(100.0), Quantity{});
  std::vector<double> bids;
  std::vector<double> asks;
  for (const auto& level : levels)
  {
    (level.side == Side::BUY ? bids : asks).push_back(level.price.toDouble());
  }
  EXPECT_EQ(bids, std::vector<double>({50.0}));
  EXPECT_EQ(asks, std::vector<double>({150.0, 200.0, 250.0}));
}

}  // namespace
