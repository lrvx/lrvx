/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A limit order larger than the size shown at its price or better. It takes
// what the book shows and the rest waits at its own price. Until the other
// side of the book leaves that price, the rest trades only what a new book
// adds and what a trade against it brings.

#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/bracket_order.h"
#include "lrvx/backtest/latency_model.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <sstream>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
using Levels = Simulator::Levels;
using ArmMode = SimulatedExecutor::BracketArmMode;

constexpr QueueModel kModels[] = {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL};
constexpr QueueModel kNoModel[] = {QueueModel::NONE};
constexpr QueueModel kInTurn[] = {QueueModel::TOB, QueueModel::FULL};
// One raw unit of a price or a quantity.
constexpr double kUnit = 1e-8;

const Trail kNothing{};

// Written down for a buyer at 101: two lots are offered within its price and
// five beyond it. For a seller at 99 these are bids of 2 at 100 and 5 at 98.
const Levels kOurs{{98.0, 50.0}};
const Levels kShown{{100.0, 2.0}, {102.0, 5.0}};
// The other side has left the price.
const Levels kGone{{102.0, 5.0}};

void show(SidedSimulator& sim, const Levels& theirs) { sim.levels(kOurs, theirs); }

// The same of symbol 2.
void showOther(SidedSimulator& sim, const Levels& theirs)
{
  std::pmr::vector<BookLevel> levels;
  for (const auto& [price, qty] : theirs)
  {
    levels.emplace_back(sim.price(price), Quantity::fromDouble(qty));
  }
  const std::pmr::vector<BookLevel> none;
  sim.side == Side::BUY ? sim.exec.onBookUpdate(2, none, levels)
                        : sim.exec.onBookUpdate(2, levels, none);
}

// `atTheTouch` lots within the price of the order, the rest of the book as before.
Levels showing(double atTheTouch) { return {{100.0, atTheTouch}, {102.0, 5.0}}; }

// What the strategy hears of the next book.
Trail onBook(SidedSimulator& sim, const Levels& theirs)
{
  show(sim, theirs);
  return sim.take();
}

Trail send(SidedSimulator& sim, const Order& order)
{
  sim.exec.submitOrder(order);
  return without(sim.take(), {"SUBMITTED", "ACCEPTED"});
}

Trail sorted(Trail trail)
{
  std::ranges::sort(trail);
  return trail;
}

Side otherSide(const SidedSimulator& sim) { return sim.side == Side::BUY ? Side::SELL : Side::BUY; }

// Order 1, a buy of 4 at 101, took the two lots offered at 100. Two wait.
void takeTwoOfFour(SidedSimulator& sim)
{
  show(sim, kShown);
  sim.exec.submitOrder(sim.order(1, 4.0, 101.0));
  ASSERT_EQ(sim.take(),
            (Trail{"SUBMITTED 1", "ACCEPTED 1", "PARTIALLY_FILLED 1 2@100 taker"}));
  ASSERT_EQ(sim.left(1), 2.0);
}

// Order 1 waits with two lots at 101 and order 2, a buy at `limit` that met the
// same book one snapshot later, with three.
void takeTwoEach(SidedSimulator& sim, double limit)
{
  ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
  ASSERT_EQ(onBook(sim, kShown), kNothing);
  ASSERT_EQ(send(sim, sim.order(2, 5.0, limit)), (Trail{"PARTIALLY_FILLED 2 2@100 taker"}));
  ASSERT_EQ(sim.left(1), 2.0);
  ASSERT_EQ(sim.left(2), 3.0);
}

// Calls `act` inside the callback of the next fill of order `id`.
void onNextFillOf(SidedSimulator& sim, OrderId id, const std::function<void()>& act)
{
  sim.strategy = [&sim, id, act](const OrderEvent& ev)
  {
    if (ev.order.id == id && (ev.status == OrderEventStatus::FILLED ||
                              ev.status == OrderEventStatus::PARTIALLY_FILLED))
    {
      const auto once = std::exchange(sim.strategy, nullptr);
      act();
    }
  };
}
}  // namespace

// === The arrival ===

TEST(LimitOrderVisibleSize, ASellOfFourMeetsTwoBuyers)
{
  Simulator sim;
  sim.depth({{100.0, 2.0}, {98.0, 5.0}}, {{103.0, 5.0}});
  sim.exec.submitOrder(limit(1, Side::SELL, 4.0, 99.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "PARTIALLY_FILLED 1 2@100 taker"}));

  const Order* rest = sim.exec.findOrder(1);
  ASSERT_NE(rest, nullptr);
  EXPECT_EQ(rest->price, Price::fromDouble(99.0));
  EXPECT_EQ(rest->quantity, Quantity::fromDouble(4.0));
  EXPECT_EQ(rest->filledQuantity, Quantity::fromDouble(2.0));

  sim.depth({{100.0, 2.0}, {98.0, 5.0}}, {{103.0, 5.0}});
  EXPECT_EQ(sim.take(), kNothing);
  sim.depth({{100.0, 3.0}, {98.0, 5.0}}, {{103.0, 5.0}});
  EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@99 maker"}));
  sim.trade(99.0, 5.0, Side::BUY);
  EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@99 maker"}));
  EXPECT_FALSE(sim.listed(1));
}

TEST(LimitOrderVisibleSize, TheOrderTakesWhatIsShownAndTheRestWaits)
{
  struct Case
  {
    const char* name;
    Levels theirs;
    double limit;
    double qty;
    Trail expected;
    double left;
  };
  const Case cases[] = {
      {"one level", kShown, 101.0, 4.0, {"PARTIALLY_FILLED 1 2@100 taker"}, 2.0},
      // (2 * 100 + 1 * 101) / 3
      {"two levels", {{100.0, 2.0}, {101.0, 1.0}, {102.0, 5.0}}, 101.0, 5.0, {"PARTIALLY_FILLED 1 3@100.333 taker"}, 2.0},
      {"stops at the limit", {{100.0, 2.0}, {101.0, 1.0}}, 100.0, 4.0, {"PARTIALLY_FILLED 1 2@100 taker"}, 2.0},
      // (2 * 100 + 5 * 102) / 7
      {"beyond the book", kShown, 110.0, 10.0, {"PARTIALLY_FILLED 1 7@101.429 taker"}, 3.0},
      {"one unit short", showing(4.0 - kUnit), 101.0, 4.0, {"PARTIALLY_FILLED 1 4@100 taker"}, kUnit},
      {"a touch of nothing", {{100.0, 0.0}, {101.0, 2.0}}, 101.0, 4.0, {"PARTIALLY_FILLED 1 2@101 taker"}, 2.0},
      {"nothing at all", {{101.0, 0.0}, {102.0, 5.0}}, 101.0, 4.0, {}, 4.0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   show(sim, c.theirs);
                   EXPECT_EQ(send(sim, sim.order(1, c.qty, c.limit)), c.expected);
                   ASSERT_NE(sim.exec.findOrder(1), nullptr);
                   EXPECT_EQ(sim.exec.findOrder(1)->price, sim.price(c.limit));
                   EXPECT_NEAR(sim.left(1), c.left, kUnit / 2);
                   for (int i = 0; i < 5; ++i)
                   {
                     EXPECT_EQ(onBook(sim, c.theirs), kNothing);
                   }
                   EXPECT_NEAR(sim.left(1), c.left, kUnit / 2);
                 });
  }
}

TEST(LimitOrderVisibleSize, AnOrderTheBookCoversTradesAtOnce)
{
  struct Case
  {
    const char* name;
    Levels theirs;
    Trail expected;
  };
  const Case cases[] = {
      {"exactly", showing(4.0), {"FILLED 1 4@100 taker"}},
      {"with some left", showing(50.0), {"FILLED 1 4@100 taker"}},
      // (3 * 100 + 1 * 101) / 4
      {"over two levels", {{100.0, 3.0}, {101.0, 3.0}}, {"FILLED 1 4@100.25 taker"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   show(sim, c.theirs);
                   EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)), c.expected);
                   EXPECT_FALSE(sim.listed(1));
                   EXPECT_EQ(onBook(sim, showing(60.0)), kNothing);
                 });
  }
}

TEST(LimitOrderVisibleSize, TheTouchIsEnoughToSizeAnArrival)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 sim.top(kOurs, {{100.0, 2.0}});
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 sim.top(kOurs, {{100.0, 2.0}});
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.top(kOurs, {{100.0, 3.0}});
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, ThePartsPayTheirOwnFees)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 ASSERT_EQ(onBook(sim, showing(4.0)), (Trail{"FILLED 1 2@101 maker"}));
                 sim.exec.submitOrder(market(2, otherSide(sim), 4.0));

                 const auto& fills = sim.exec.fills();
                 ASSERT_EQ(fills.size(), 3u);
                 EXPECT_FALSE(fills[0].isMaker);
                 EXPECT_TRUE(fills[1].isMaker);
                 EXPECT_FALSE(fills[2].isMaker);

                 BacktestConfig cfg;
                 cfg.usePercentageFee = true;
                 cfg.makerFeeRate = 0.0002;
                 cfg.takerFeeRate = 0.0005;
                 BacktestResult result(cfg, 4);
                 for (const Fill& fill : fills)
                 {
                   result.recordFill(fill);
                 }
                 // Two at 100 and four at 98 as taker, two at 101 as maker; for a
                 // seller two at 100 and four at 102, two at 99.
                 const double expected = sim.side == Side::BUY
                                             ? (200.0 + 392.0) * 0.0005 + 202.0 * 0.0002
                                             : (200.0 + 408.0) * 0.0005 + 198.0 * 0.0002;
                 EXPECT_NEAR(result.computeStats().totalFees, expected, 1e-9);
               });
}

// === The books that follow ===

TEST(LimitOrderVisibleSize, TheSameBookFillsNothingHoweverOftenItComes)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 for (int i = 0; i < 100; ++i)
                 {
                   ASSERT_EQ(onBook(sim, kShown), kNothing) << "book " << i;
                 }
                 EXPECT_EQ(sim.left(1), 2.0);
               });
}

TEST(LimitOrderVisibleSize, ABookThatGrowsFillsByTheGrowth)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim, showing(3.0)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(3.25)),
                           (Trail{"PARTIALLY_FILLED 1 0.25@101 maker"}));
                 EXPECT_EQ(sim.left(1), 0.75);
                 // More than the order has left.
                 EXPECT_EQ(onBook(sim, showing(50.0)), (Trail{"FILLED 1 0.75@101 maker"}));
                 EXPECT_FALSE(sim.listed(1));
                 EXPECT_EQ(onBook(sim, showing(90.0)), kNothing);
                 EXPECT_EQ(sim.filled(1), 4.0);
               });
}

TEST(LimitOrderVisibleSize, ALevelThatShrinksAndGrowsAgainFillsByTheGrowth)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, showing(0.5)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(1.5)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim, showing(1.0)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(1.0)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(2.0)), (Trail{"FILLED 1 1@101 maker"}));
               });
}

// The other book comes inside an event the first one brings about.
TEST(LimitOrderVisibleSize, OfTwoBooksInOneEventTheOuterCountsFirst)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 sim.at(0);
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.rest(goodTill(sim.order(2, 1.0, 98.5), 100));
                 sim.strategy = [&sim](const OrderEvent& ev)
                 {
                   if (ev.status == OrderEventStatus::EXPIRED)
                   {
                     show(sim, kShown);
                   }
                 };
                 EXPECT_EQ(onBook(sim.at(200), showing(1.0)),
                           (Trail{"EXPIRED 2", "PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, OnlyTheSizeWithinThePriceCounts)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, {{100.0, 2.0}, {102.0, 90.0}}), kNothing);
                 EXPECT_EQ(onBook(sim, {{100.0, 2.0}, {101.5, 90.0}}), kNothing);
                 // Two lots in all, wherever they are.
                 EXPECT_EQ(onBook(sim, {{100.0, 1.0}, {101.0, 1.0}, {102.0, 5.0}}), kNothing);
                 EXPECT_EQ(onBook(sim, {{99.0, 1.5}, {100.5, 0.5}}), kNothing);
                 EXPECT_EQ(onBook(sim, {{101.0, 2.0}, {102.0, 5.0}}), kNothing);
                 EXPECT_EQ(onBook(sim, {{101.0, 3.0}, {102.0, 5.0}}),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

// The two levels add up to more than a quantity can hold.
TEST(LimitOrderVisibleSize, ABookOfAnySizeFillsTheRest)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, {{100.0, 6e10}, {101.0, 6e10}}),
                           (Trail{"FILLED 1 2@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, ANewBetterLevelTradesAtThePriceOfTheOrder)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, {{99.0, 1.0}, {100.0, 2.0}, {102.0, 5.0}}),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim, {{99.0, 1.0}, {100.0, 2.0}, {102.0, 5.0}}), kNothing);
                 EXPECT_EQ(onBook(sim, {{98.5, 9.0}, {99.0, 1.0}, {100.0, 2.0}}),
                           (Trail{"FILLED 1 1@101 maker"}));
               });
}

// The size a new book is compared with is the size the feed published, not
// what the earlier orders of the strategy left of it.
TEST(LimitOrderVisibleSize, SizeAnEarlierOrderTookIsNotNewWhenTheBookRepeats)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, {{100.0, 5.0}});
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)), (Trail{"FILLED 1 4@100 taker"}));
                 EXPECT_EQ(send(sim, sim.order(2, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 2 1@100 taker"}));
                 EXPECT_EQ(sim.left(2), 3.0);
                 EXPECT_EQ(onBook(sim, {{100.0, 5.0}}), kNothing);
                 EXPECT_EQ(onBook(sim, {{100.0, 6.0}}), (Trail{"PARTIALLY_FILLED 2 1@101 maker"}));
                 EXPECT_EQ(sim.left(2), 2.0);
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("both wait");
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(send(sim, sim.order(2, 10.0, 102.0)),
                           (Trail{"PARTIALLY_FILLED 2 5@102 taker"}));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, {{100.0, 2.0}, {102.0, 6.0}}),
                           (Trail{"PARTIALLY_FILLED 2 1@102 maker"}));
                 EXPECT_EQ(sim.left(1), 2.0);
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a market order after the rest");
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(send(sim, market(2, sim.side, 1.0)), (Trail{"FILLED 2 1@100 taker"}));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(2.5)),
                           (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
               });
}

// Everything the feed published within the price of the order went to an order
// of ours a moment before, so it finds nothing. The same book brings nothing
// either.
TEST(LimitOrderVisibleSize, AnOrderThatFindsAllOfItsBookTakenWaitsForNewSize)
{
  const auto waits = [](SidedSimulator& sim, OrderId id)
  {
    EXPECT_EQ(sim.left(id), 2.0);
    EXPECT_EQ(onBook(sim, kShown), kNothing);
    EXPECT_EQ(onBook(sim, kShown), kNothing);
    EXPECT_EQ(onBook(sim, showing(3.0)),
              (Trail{"PARTIALLY_FILLED " + std::to_string(id) + " 1@101 maker"}));
  };
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the size sent as two orders");
                 show(sim, kShown);
                 ASSERT_EQ(send(sim, sim.order(1, 2.0, 101.0)), (Trail{"FILLED 1 2@100 taker"}));
                 EXPECT_EQ(send(sim, sim.order(2, 2.0, 101.0)), kNothing);
                 waits(sim, 2);
               });
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the rest cancelled and sent again");
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.exec.cancelOrder(1);
                 EXPECT_EQ(sim.take(), (Trail{"CANCELED 1"}));
                 EXPECT_EQ(send(sim, sim.order(2, 2.0, 101.0)), kNothing);
                 waits(sim, 2);
               });
}

// A frame of the touch says nothing of the deeper levels.
TEST(LimitOrderVisibleSize, AFrameOfTheTouchBringsNoDeeperSizeBack)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 const Levels theirs{{100.0, 2.0}, {100.5, 3.0}, {102.0, 5.0}};
                 show(sim, theirs);
                 // (2 * 100 + 3 * 100.5) / 5
                 EXPECT_EQ(send(sim, sim.order(1, 10.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 5@100.3 taker"}));
                 sim.top(kOurs, {{100.0, 2.0}});
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(onBook(sim, theirs), kNothing);
                 sim.top(kOurs, {{100.0, 3.0}});
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(sim.left(1), 4.0);
               });
}

// What was taken at a price the touch has left is no longer in the book.
TEST(LimitOrderVisibleSize, WhatWasTakenAboveTheTouchGoesWithIt)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, {{100.0, 2.0}, {101.0, 1.0}, {102.0, 5.0}});
                 // (2 * 100 + 1 * 101) / 3
                 EXPECT_EQ(send(sim, sim.order(1, 5.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 3@100.333 taker"}));
                 sim.top(kOurs, {{99.0, 1.0}});
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 sim.top(kOurs, {{100.0, 2.0}});
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(onBook(sim, {{100.0, 2.0}, {101.0, 2.0}, {102.0, 5.0}}),
                           (Trail{"FILLED 1 1@101 maker"}));
               });
}

// === The other side leaves the price ===

TEST(LimitOrderVisibleSize, OnceTheBookHasLeftTheOrderRestsAsAnyOther)
{
  const Levels noOffers{};
  for (const Levels& away : {kGone, noOffers})
  {
    SCOPED_TRACE(away.empty() ? "an empty side" : "a worse price");
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                   EXPECT_EQ(onBook(sim, showing(2.5)),
                             (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                   EXPECT_EQ(onBook(sim, away), kNothing);
                   EXPECT_EQ(sim.left(1), 1.5);
                   EXPECT_EQ(onBook(sim, showing(0.1)), (Trail{"FILLED 1 1.5@101 maker"}));
                 });
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                   sim.top(kOurs, away);
                   EXPECT_EQ(sim.take(), kNothing);
                   sim.top(kOurs, {{101.0, 0.1}});
                   EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, AfterABarTheOrderRestsAsAnyOther)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a bar beyond the price");
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.step(102.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(onBook(sim, kShown), (Trail{"FILLED 1 2@101 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a bar through the price");
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.step(100.5);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, ATradeThroughAnOrderTheBookHasLeftFillsItInFull)
{
  for (const bool hitsUs : {true, false})
  {
    SCOPED_TRACE(hitsUs ? "against us" : "with us");
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                   EXPECT_EQ(onBook(sim, kGone), kNothing);
                   hitsUs ? sim.print(100.5, 0.1) : sim.lift(100.5, 0.1);
                   EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, ATradeAtAnOrderTheBookHasLeftGoesByTheQueue)
{
  onEitherSide(kNoModel,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, kGone), kNothing);
                 sim.print(101.0, 5.0);
                 EXPECT_EQ(sim.take(), kNothing);
               });
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, kGone), kNothing);
                 sim.lift(101.0, 5.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.print(101.0, 0.5);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                 sim.print(101.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1.5@101 maker"}));
               });
}

// === The trades that follow ===

TEST(LimitOrderVisibleSize, ATradeAgainstTheOrderFillsUpToItsSize)
{
  for (const double at : {101.0, 100.0, 90.0})
  {
    SCOPED_TRACE(at);
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                   sim.print(at, 0.5);
                   EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                   sim.print(at, 1.0);
                   EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                   EXPECT_EQ(sim.left(1), 0.5);
                   sim.print(at, 10.0);
                   EXPECT_EQ(sim.take(), (Trail{"FILLED 1 0.5@101 maker"}));
                   EXPECT_FALSE(sim.listed(1));
                   sim.print(at, 10.0);
                   EXPECT_EQ(sim.take(), kNothing);
                 });
  }
}

TEST(LimitOrderVisibleSize, ATradeShortOfThePriceFillsNothing)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.print(101.0 + kUnit, 10.0);
                 sim.print(102.0, 10.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(sim.left(1), 2.0);
               });
}

TEST(LimitOrderVisibleSize, ATradeWhoseAggressorIsOnOurSideFillsNothing)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 for (const double at : {101.0, 100.0, 90.0, 102.0})
                 {
                   sim.lift(at, 10.0);
                   EXPECT_EQ(sim.take(), kNothing) << at;
                 }
                 EXPECT_EQ(sim.left(1), 2.0);
               });
}

TEST(LimitOrderVisibleSize, ATradeWithoutASizeFillsNothing)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 for (const double at : {101.0, 100.0, 90.0})
                 {
                   sim.exec.onTrade(SYM, sim.price(at), /*isBuy=*/true);
                   sim.exec.onTrade(SYM, sim.price(at), /*isBuy=*/false);
                 }
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(sim.left(1), 2.0);
               });
}

TEST(LimitOrderVisibleSize, ATradeLeavesTheCountOfTheBookAlone)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.print(100.0, 0.5);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(1.5)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(2.0)), (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                 EXPECT_EQ(sim.left(1), 1.0);
               });
}

TEST(LimitOrderVisibleSize, AnotherSymbolChangesNothing)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 for (const Levels& theirs : {showing(50.0), showing(1.0), kGone, Levels{}})
                 {
                   showOther(sim, theirs);
                   EXPECT_EQ(sim.take(), kNothing);
                   EXPECT_EQ(onBook(sim, kShown), kNothing);
                 }
                 sim.exec.onBar(2, sim.price(90.0));
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 sim.exec.onTrade(2, sim.price(90.0), Quantity::fromDouble(5.0),
                                  /*isBuy=*/sim.side == Side::SELL);
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.print(100.0, 0.5);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

// === Several orders ===

TEST(LimitOrderVisibleSize, OrdersOfOnePriceShareInTheOrderOfTheirArrival)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a book");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(sorted(onBook(sim, showing(5.0))),
                           (Trail{"FILLED 1 1@101 maker", "PARTIALLY_FILLED 2 1@101 maker"}));
                 EXPECT_EQ(onBook(sim, showing(5.0)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(50.0)), (Trail{"FILLED 2 2@101 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a trade");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 sim.print(100.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 sim.print(101.0, 2.0);
                 EXPECT_EQ(sorted(sim.take()),
                           (Trail{"FILLED 1 1@101 maker", "PARTIALLY_FILLED 2 1@101 maker"}));
                 sim.print(101.0, 50.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 2@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, AnOrderATradeFellShortOfKeepsItsPlaceInTheQueue)
{
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 sim.print(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim, kGone), kNothing);
                 sim.print(101.0, 2.0);
                 EXPECT_EQ(sim.take(),
                           (Trail{"FILLED 1 1@101 maker", "PARTIALLY_FILLED 2 1@101 maker"}));
               });
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a trade beyond the price of one of them");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.5));
                 sim.print(101.25, 50.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 3@101.5 maker"}));
                 EXPECT_EQ(onBook(sim, kGone), kNothing);
                 sim.print(101.0, 2.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, TheRestTradesBeforeAWorsePriceAndBeforeATriggeredOrder)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a trade through both prices");
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.rest(sim.order(2, 3.0, 99.0));
                 sim.print(98.5, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker", "FILLED 2 3@99 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a book that triggers the other");
                 sim.print(100.0, 1.0);
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 Order takeProfit = market(2, sim.side, 3.0);
                 takeProfit.type = OrderType::TAKE_PROFIT_MARKET;
                 takeProfit.triggerPrice = sim.price(100.0);
                 EXPECT_EQ(send(sim, takeProfit), (Trail{"PENDING_TRIGGER 2"}));
                 // Two of the four are left for it: (2 * 100 + 1 * 102) / 3
                 EXPECT_EQ(onBook(sim, showing(4.0)),
                           (Trail{"FILLED 1 2@101 maker", "TRIGGERED 2",
                                  "FILLED 2 3@100.667 taker"}));
               });
}

TEST(LimitOrderVisibleSize, WhatTheRestTookOfABookIsGoneForTheNextOrder)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 // Three of the five are new. The rest needs two of them.
                 EXPECT_EQ(onBook(sim, showing(5.0)), (Trail{"FILLED 1 2@101 maker"}));
                 EXPECT_EQ(send(sim, sim.order(2, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 2 3@100 taker"}));
                 // For the second order all five were shown before.
                 EXPECT_EQ(onBook(sim, showing(5.0)), kNothing);
                 EXPECT_EQ(onBook(sim, showing(6.0)), (Trail{"FILLED 2 1@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, TheRestTakesFromTheBestLevelsWithinItsPrice)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, {{99.0, 1.0}, {100.0, 3.0}, {102.0, 5.0}}),
                           (Trail{"FILLED 1 2@101 maker"}));
                 // The one at 99 is gone, and one of the three at 100.
                 EXPECT_EQ(send(sim, market(2, sim.side, 2.0)), (Trail{"FILLED 2 2@100 taker"}));
               });
}

TEST(LimitOrderVisibleSize, WhatATradeGaveTheRestStaysInTheBook)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 sim.print(101.0, 2.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker"}));
                 EXPECT_EQ(send(sim, market(2, sim.side, 2.0)), (Trail{"FILLED 2 2@100 taker"}));
               });
}

TEST(LimitOrderVisibleSize, AnOrdinaryOrderFillsInTheBookTheRestHasEmptied)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, sim.order(2, 3.0, 99.0)), kNothing);
                 EXPECT_EQ(send(sim, sim.order(1, 5.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 // The rest takes the whole of the new best level.
                 EXPECT_EQ(sorted(onBook(sim, {{99.0, 3.0}, {100.0, 2.0}, {102.0, 5.0}})),
                           (Trail{"FILLED 1 3@101 maker", "FILLED 2 3@99 maker"}));
               });
}

TEST(LimitOrderVisibleSize, TheBetterPriceGoesFirstThoughItCameLater)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a book");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.5));
                 EXPECT_EQ(onBook(sim, showing(4.0)), (Trail{"PARTIALLY_FILLED 2 2@101.5 maker"}));
                 EXPECT_EQ(sorted(onBook(sim, showing(6.0))),
                           (Trail{"FILLED 2 1@101.5 maker", "PARTIALLY_FILLED 1 1@101 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a trade");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.5));
                 sim.print(101.0, 4.0);
                 EXPECT_EQ(sorted(sim.take()),
                           (Trail{"FILLED 2 3@101.5 maker", "PARTIALLY_FILLED 1 1@101 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a trade that reaches one of them");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.5));
                 sim.print(101.25, 50.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 3@101.5 maker"}));
                 EXPECT_EQ(sim.left(1), 2.0);
               });
}

TEST(LimitOrderVisibleSize, EachOrderCountsTheSizeWithinItsOwnPrice)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.5));
                 // One more lot, within the price of order 2 only.
                 EXPECT_EQ(onBook(sim, {{100.0, 2.0}, {101.5, 1.0}, {102.0, 5.0}}),
                           (Trail{"PARTIALLY_FILLED 2 1@101.5 maker"}));
                 // It moves to where both count it: new to order 1 alone.
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 // The state of order 1 ends here, the one of order 2 does not.
                 EXPECT_EQ(onBook(sim, {{101.5, 3.0}, {102.0, 5.0}}), kNothing);
                 EXPECT_EQ(sorted(onBook(sim, {{101.0, 3.0}, {101.5, 0.5}, {102.0, 5.0}})),
                           (Trail{"FILLED 1 1@101 maker", "PARTIALLY_FILLED 2 0.5@101.5 maker"}));
               });
}

TEST(LimitOrderVisibleSize, ATradeFillsTheSideItHits)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 sim.levels({{98.0, 1.0}, {96.0, 5.0}}, kShown);
                 ASSERT_EQ(send(sim, sim.order(1, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 Order exit = sim.order(2, 4.0, 97.0);
                 exit.side = otherSide(sim);
                 ASSERT_EQ(send(sim, exit), (Trail{"PARTIALLY_FILLED 2 1@98 taker"}));
                 sim.print(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 sim.lift(99.0, 2.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 2 2@97 maker"}));
                 sim.levels({{98.0, 1.5}, {96.0, 5.0}}, kShown);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 2 0.5@97 maker"}));
               });
}

// The trade is at the price of order 2, which never crossed and is alone at 99.
TEST(LimitOrderVisibleSize, WhatATradeGaveTheRestIsNotGivenToTheQueueAgain)
{
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.rest(sim.order(2, 5.0, 99.0));
                 sim.print(99.0, 3.0);
                 EXPECT_EQ(sorted(sim.take()),
                           (Trail{"FILLED 1 2@101 maker", "PARTIALLY_FILLED 2 1@99 maker"}));
                 sim.print(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 2 1@99 maker"}));
               });
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("an iceberg trades its hidden part too");
                 show(sim, kShown);
                 ASSERT_EQ(send(sim, sim.sliced(1, 4.0, 1.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 sim.rest(sim.order(2, 5.0, 99.0));
                 sim.print(99.0, 5.0);
                 EXPECT_EQ(sim.take(),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker", "FILLED 1 1@101 maker",
                                  "PARTIALLY_FILLED 2 3@99 maker"}));
               });
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a reduce-only order trades no more than the position");
                 show(sim, kShown);
                 sim.exec.submitOrder(market(9, otherSide(sim), 4.0));
                 sim.take();
                 Order exit = sim.order(1, 4.0, 101.0);
                 exit.flags.reduceOnly = 1;
                 ASSERT_EQ(send(sim, exit), (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 ASSERT_EQ(send(sim, market(3, sim.side, 1.0)), (Trail{"FILLED 3 1@102 taker"}));
                 sim.rest(sim.order(2, 5.0, 99.0));
                 // One lot of the position is left, two of the order.
                 sim.print(99.0, 3.0);
                 EXPECT_EQ(sim.take(),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker", "CANCELED 1",
                                  "PARTIALLY_FILLED 2 2@99 maker"}));
               });
}

TEST(LimitOrderVisibleSize, ATradeGivesNothingToTheNextOrderUnderTheId)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.submitOrder(sim.order(1, 4.0, 101.0)); });
                 sim.print(101.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker", "SUBMITTED 1", "ACCEPTED 1"}));
                 EXPECT_EQ(sim.left(1), 4.0);
               });
}

// === Other ways to arrive ===

TEST(LimitOrderVisibleSize, AnOrderInFlightMeetsTheBookOfItsArrival)
{
  struct Way
  {
    const char* name;
    std::function<void(SidedSimulator&)> submit;
  };
  const auto submit = [](SidedSimulator& sim)
  { sim.exec.submitOrder(sim.order(1, 4.0, 101.0)); };
  const Way ways[] = {
      {"wire latency",
       [&](SidedSimulator& sim)
       {
         BacktestConfig cfg;
         cfg.queueModel = sim.model;
         cfg.latency = std::make_shared<ConstantLatency>(0, 100, 0);
         sim.exec.applyConfig(cfg);
         submit(sim);
       }},
      {"submit ack",
       [&](SidedSimulator& sim)
       {
         sim.exec.setSubmitAckLatency(100, 0);
         submit(sim);
       }},
      {"next event",
       [&](SidedSimulator& sim)
       {
         const SimulatedExecutor::NextEventScope window(sim.exec);
         submit(sim);
       }},
  };
  for (const Way& way : ways)
  {
    SCOPED_TRACE(way.name);
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   show(sim, showing(50.0));
                   way.submit(sim);
                   EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1"}));
                   // The size of the book it arrives with is accounted for.
                   EXPECT_EQ(onBook(sim.at(100), showing(3.0)),
                             (Trail{"ACCEPTED 1", "PARTIALLY_FILLED 1 3@100 taker"}));
                   EXPECT_EQ(sim.left(1), 1.0);
                   EXPECT_EQ(onBook(sim.at(200), showing(3.0)), kNothing);
                   EXPECT_EQ(onBook(sim.at(300), showing(3.5)),
                             (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                 });
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   SCOPED_TRACE("a trade brings it in");
                   show(sim, kShown);
                   way.submit(sim);
                   sim.take();
                   sim.at(100).lift(100.0, 5.0);
                   EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "PARTIALLY_FILLED 1 2@100 taker"}));
                   sim.at(200).print(100.0, 1.0);
                   EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, AnOrderHeldForTheOpenMeetsTheBookItIsReleasedInto)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 sim.inBarCallback([&]
                                   { sim.exec.submitOrder(sim.order(1, 4.0, 101.0)); });
                 EXPECT_EQ(sim.take(), kNothing);
                 sim.exec.releaseHeldOrders(SYM);
                 EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1",
                                              "PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, ARestingOrderMovedIntoTheBookArrives)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 sim.rest(sim.order(1, 4.0, 99.0));
                 sim.exec.replaceOrder(1, sim.order(7, 4.0, 101.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->7", "PARTIALLY_FILLED 7 2@100 taker"}));
                 EXPECT_EQ(sim.left(7), 2.0);
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 7 1@101 maker"}));
                 EXPECT_FALSE(sim.listed(1));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("after an acknowledgement");
                 sim.exec.setReplaceAckLatency(100, 0);
                 show(sim, showing(50.0));
                 sim.rest(sim.order(1, 4.0, 99.0));
                 sim.exec.replaceOrder(1, sim.order(1, 4.0, 101.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACE_SUBMITTED 1->1"}));
                 EXPECT_EQ(onBook(sim.at(100), kShown),
                           (Trail{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1",
                                  "PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(onBook(sim.at(200), kShown), kNothing);
                 EXPECT_EQ(onBook(sim.at(300), showing(3.0)),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

// The trade that triggers the order was over before the order got to the book.
TEST(LimitOrderVisibleSize, ATriggeredLimitOrderArrives)
{
  for (const OrderType type : {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
  {
    SCOPED_TRACE(type == OrderType::STOP_LIMIT ? "stop limit" : "take profit limit");
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   show(sim, kShown);
                   Order order = sim.order(1, 4.0, 101.0);
                   order.type = type;
                   order.triggerPrice = sim.price(100.0);
                   sim.exec.submitOrder(order);
                   EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "PENDING_TRIGGER 1"}));
                   sim.print(100.0, 5.0);
                   EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "PARTIALLY_FILLED 1 2@100 taker"}));
                   EXPECT_EQ(sim.left(1), 2.0);
                   EXPECT_EQ(onBook(sim, kShown), kNothing);
                   sim.print(100.0, 0.5);
                   EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                   EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, AStopLimitArrivesUnlessItsTriggerIsPastItsLimit)
{
  const auto trigger = [](SidedSimulator& sim, double triggerPrice)
  {
    show(sim, kShown);
    Order order = sim.order(1, 4.0, 100.0);
    order.type = OrderType::STOP_LIMIT;
    order.triggerPrice = sim.price(triggerPrice);
    ASSERT_EQ(send(sim, order), (Trail{"PENDING_TRIGGER 1"}));
    sim.print(triggerPrice, 1.0);
  };
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the trigger is the limit");
                 ASSERT_NO_FATAL_FAILURE(trigger(sim, 100.0));
                 EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
               });
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the trigger is past the limit");
                 ASSERT_NO_FATAL_FAILURE(trigger(sim, 101.0));
                 EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1"}));
                 EXPECT_EQ(onBook(sim, kShown), (Trail{"FILLED 1 4@100 maker"}));
               });
}

// === What else happens to the rest ===

TEST(LimitOrderVisibleSize, TheRestCanBeCancelled)
{
  for (const bool all : {false, true})
  {
    SCOPED_TRACE(all ? "with all orders" : "by its id");
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                   all ? sim.exec.cancelAllOrders(SYM) : sim.exec.cancelOrder(1);
                   EXPECT_EQ(sim.take(), (Trail{"CANCELED 1"}));
                   EXPECT_FALSE(sim.listed(1));
                   show(sim, showing(50.0));
                   sim.print(90.0, 50.0);
                   EXPECT_EQ(sim.take(), kNothing);
                   EXPECT_EQ(sim.filled(1), 2.0);
                 });
  }
}

TEST(LimitOrderVisibleSize, TheRestTradesUntilItsCancelLands)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 sim.exec.setCancelAckLatency(100, 0);
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.at(10).exec.cancelOrder(1);
                 EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1"}));
                 EXPECT_EQ(onBook(sim.at(50), showing(3.0)),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim.at(110), showing(50.0)), (Trail{"CANCELED 1"}));
                 EXPECT_EQ(sim.filled(1), 3.0);
               });
}

TEST(LimitOrderVisibleSize, AReplacedRestArrivesAnew)
{
  struct Case
  {
    const char* name;
    double qty;
    double limit;
    Trail expected;
    double left;
  };
  // The book of the arrival came again, so two lots are there at 100.
  const Case cases[] = {
      {"larger", 5.0, 101.0, {"REPLACED 1->7", "PARTIALLY_FILLED 7 2@100 taker"}, 3.0},
      {"smaller", 1.0, 101.0, {"REPLACED 1->7", "FILLED 7 1@100 taker"}, 0.0},
      // (2 * 100 + 1 * 102) / 3
      {"further", 3.0, 102.0, {"REPLACED 1->7", "FILLED 7 3@100.667 taker"}, 0.0},
      {"away from the book", 2.0, 99.0, {"REPLACED 1->7"}, 2.0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                   ASSERT_EQ(onBook(sim, kShown), kNothing);
                   sim.exec.replaceOrder(1, sim.order(7, c.qty, c.limit));
                   EXPECT_EQ(sim.take(), c.expected);
                   EXPECT_EQ(sim.left(7), c.left);
                   EXPECT_FALSE(sim.listed(1));
                   EXPECT_EQ(onBook(sim, kShown), kNothing);
                   EXPECT_EQ(sim.left(7), c.left);
                 });
  }
}

TEST(LimitOrderVisibleSize, ARestMovedAwayFromTheBookFillsInFullWhenItIsReached)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.exec.replaceOrder(1, sim.order(1, 2.0, 99.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->1"}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
                 EXPECT_EQ(onBook(sim, {{99.0, 0.1}, {100.0, 50.0}}),
                           (Trail{"FILLED 1 2@99 maker"}));
               });
}

// Nothing is left within the price when the request arrives.
TEST(LimitOrderVisibleSize, ARestMadeSmallerGoesOnWaitingUnderItsNewId)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.exec.replaceOrder(1, sim.order(7, 1.0, 101.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->7"}));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(2.5)), (Trail{"PARTIALLY_FILLED 7 0.5@101 maker"}));
                 sim.print(100.0, 9.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 7 0.5@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, TheRestTradesUntilItsReplacementLands)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 sim.exec.setReplaceAckLatency(100, 0);
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.at(10).exec.replaceOrder(1, sim.order(1, 2.0, 99.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACE_SUBMITTED 1->1"}));
                 EXPECT_EQ(onBook(sim.at(50), showing(3.0)),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim.at(110), showing(50.0)),
                           (Trail{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1"}));
                 EXPECT_EQ(sim.left(1), 1.0);
                 EXPECT_EQ(onBook(sim.at(200), {{99.0, 0.1}}), (Trail{"FILLED 1 1@99 maker"}));
               });
}

TEST(LimitOrderVisibleSize, TheRestExpires)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, goodTill(sim.order(1, 4.0, 101.0), 1'000)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(onBook(sim.at(500), showing(3.0)),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim.at(1'001), showing(50.0)), (Trail{"EXPIRED 1"}));
                 EXPECT_FALSE(sim.listed(1));
                 sim.at(1'002).print(90.0, 5.0);
                 EXPECT_EQ(sim.take(), kNothing);
                 EXPECT_EQ(sim.filled(1), 3.0);
               });
}

TEST(LimitOrderVisibleSize, NothingOfAnEndedOrderIsLeftForTheNextUnderItsId)
{
  struct Ending
  {
    const char* name;
    std::function<void(SidedSimulator&)> end;
  };
  const Ending endings[] = {
      {"cancelled", [](SidedSimulator& sim)
       { sim.exec.cancelOrder(1); }},
      {"filled by a book", [](SidedSimulator& sim)
       { show(sim, showing(50.0)); }},
      {"filled by a trade", [](SidedSimulator& sim)
       { sim.print(100.0, 50.0); }},
      {"expired", [](SidedSimulator& sim)
       { show(sim.at(1'001), kShown); }},
      {"reset", [](SidedSimulator& sim)
       { sim.exec.reset(); }},
  };
  for (const Ending& ending : endings)
  {
    SCOPED_TRACE(ending.name);
    const auto endTheFirst = [&](SidedSimulator& sim)
    {
      show(sim, kShown);
      ASSERT_EQ(send(sim, goodTill(sim.order(1, 4.0, 101.0), 1'000)),
                (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
      ending.end(sim);
      ASSERT_FALSE(sim.listed(1));
      sim.take();
    };
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   SCOPED_TRACE("the next one crosses");
                   ASSERT_NO_FATAL_FAILURE(endTheFirst(sim));
                   show(sim, showing(3.0));
                   EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)),
                             (Trail{"PARTIALLY_FILLED 1 3@100 taker"}));
                   EXPECT_EQ(onBook(sim, showing(3.0)), kNothing);
                   EXPECT_EQ(onBook(sim, showing(3.5)),
                             (Trail{"PARTIALLY_FILLED 1 0.5@101 maker"}));
                 });
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   SCOPED_TRACE("the next one rests");
                   ASSERT_NO_FATAL_FAILURE(endTheFirst(sim));
                   show(sim, kGone);
                   sim.rest(sim.order(1, 4.0, 101.0));
                   EXPECT_EQ(onBook(sim, showing(0.1)), (Trail{"FILLED 1 4@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, ResetForgetsTheBookTheRestWasMeasuredAgainst)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 sim.exec.reset();
                 // No data yet, so this one has crossed nothing.
                 sim.rest(sim.order(1, 4.0, 101.0));
                 EXPECT_EQ(onBook(sim, kShown), (Trail{"FILLED 1 4@101 maker"}));
               });
}

// The first frame after it shows the touch alone: what was taken deeper is not
// in this book.
TEST(LimitOrderVisibleSize, WhatWasTakenIsForgottenWithTheBook)
{
  const std::pair<const char*, std::function<void(SidedSimulator&)>> ends[] = {
      {"reset", [](SidedSimulator& sim)
       { sim.exec.reset(); }},
      {"a bar", [](SidedSimulator& sim)
       { sim.step(103.0); }},
  };
  for (const auto& end : ends)
  {
    SCOPED_TRACE(end.first);
    const auto& forget = end.second;
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   const Levels theirs{{100.0, 2.0}, {100.5, 3.0}, {102.0, 5.0}};
                   show(sim, theirs);
                   // (2 * 100 + 3 * 100.5) / 5
                   ASSERT_EQ(send(sim, sim.order(1, 5.0, 101.0)),
                             (Trail{"FILLED 1 5@100.3 taker"}));
                   forget(sim);
                   sim.top(kOurs, {{100.0, 2.0}});
                   EXPECT_EQ(send(sim, sim.order(2, 6.0, 101.0)),
                             (Trail{"PARTIALLY_FILLED 2 2@100 taker"}));
                   EXPECT_EQ(onBook(sim, theirs), (Trail{"PARTIALLY_FILLED 2 3@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, AReduceOnlyRestStopsWithThePosition)
{
  // Short `qty` lots for a buyer.
  const auto openAgainst = [](SidedSimulator& sim, double qty)
  {
    show(sim, kShown);
    sim.exec.submitOrder(market(9, otherSide(sim), qty));
    ASSERT_EQ(sim.filled(9), qty);
    sim.take();
  };
  const auto reduce = [](const SidedSimulator& sim, OrderId id, double qty)
  {
    Order order = sim.order(id, qty, 101.0);
    order.flags.reduceOnly = 1;
    return order;
  };
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("cut when it arrives");
                 ASSERT_NO_FATAL_FAILURE(openAgainst(sim, 3.0));
                 EXPECT_EQ(send(sim, reduce(sim, 1, 5.0)), (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(sim.left(1), 1.0);
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(50.0)), (Trail{"FILLED 1 1@101 maker"}));
               });
  const std::pair<const char*, std::function<void(SidedSimulator&, double)>> feeds[] = {
      {"a book", [](SidedSimulator& sim, double more)
       { show(sim, showing(2.0 + more)); }},
      {"a trade", [](SidedSimulator& sim, double more)
       { sim.print(101.0, more); }},
  };
  for (const auto& feed : feeds)
  {
    SCOPED_TRACE(feed.first);
    const auto& bring = feed.second;
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   SCOPED_TRACE("one lot of the position is left");
                   ASSERT_NO_FATAL_FAILURE(openAgainst(sim, 4.0));
                   ASSERT_EQ(send(sim, reduce(sim, 1, 4.0)),
                             (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                   ASSERT_EQ(send(sim, market(2, sim.side, 1.0)), (Trail{"FILLED 2 1@102 taker"}));
                   bring(sim, 5.0);
                   EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker", "CANCELED 1"}));
                 });
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   SCOPED_TRACE("nothing of the position is left");
                   ASSERT_NO_FATAL_FAILURE(openAgainst(sim, 4.0));
                   ASSERT_EQ(send(sim, reduce(sim, 1, 4.0)),
                             (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                   ASSERT_EQ(send(sim, market(2, sim.side, 2.0)), (Trail{"FILLED 2 2@102 taker"}));
                   bring(sim, 5.0);
                   EXPECT_EQ(sim.take(), (Trail{"CANCELED 1"}));
                 });
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   SCOPED_TRACE("what it may not trade goes to the next order");
                   ASSERT_NO_FATAL_FAILURE(openAgainst(sim, 7.0));
                   ASSERT_EQ(send(sim, reduce(sim, 1, 7.0)),
                             (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                   ASSERT_EQ(onBook(sim, kShown), kNothing);
                   ASSERT_EQ(send(sim, sim.order(2, 4.0, 101.0)),
                             (Trail{"PARTIALLY_FILLED 2 2@100 taker"}));
                   // Three lots of the position are left, five of order 1.
                   bring(sim, 4.0);
                   EXPECT_EQ(sorted(sim.take()),
                             (Trail{"CANCELED 1", "PARTIALLY_FILLED 1 3@101 maker",
                                    "PARTIALLY_FILLED 2 1@101 maker"}));
                 });
  }
}

TEST(LimitOrderVisibleSize, TheOtherLegOfAPairLivesAsLongAsTheRest)
{
  const auto sendPair = [](SidedSimulator& sim)
  {
    show(sim, kShown);
    sim.exec.submitOCO({sim.order(1, 4.0, 101.0), sim.order(2, 4.0, 95.0)});
    ASSERT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "PARTIALLY_FILLED 1 2@100 taker",
                                 "SUBMITTED 2", "ACCEPTED 2"}));
    ASSERT_EQ(onBook(sim, kShown), kNothing);
  };
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the rest fills");
                 ASSERT_NO_FATAL_FAILURE(sendPair(sim));
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(onBook(sim, showing(4.0)), (Trail{"FILLED 1 1@101 maker", "CANCELED 2"}));
               });
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the rest is cancelled");
                 ASSERT_NO_FATAL_FAILURE(sendPair(sim));
                 sim.exec.cancelOrder(1);
                 EXPECT_EQ(sorted(sim.take()), (Trail{"CANCELED 1", "CANCELED 2"}));
               });
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the other leg fills");
                 ASSERT_NO_FATAL_FAILURE(sendPair(sim));
                 sim.lift(94.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 4@95 maker", "CANCELED 1"}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
               });
}

TEST(LimitOrderVisibleSize, ABracketEntersInParts)
{
  constexpr OrderId ENTRY = 9;
  constexpr OrderId TARGET = 10;
  constexpr OrderId STOP = 11;
  const auto enter = [](SidedSimulator& sim, ArmMode mode)
  {
    const Quantity qty = Quantity::fromDouble(4.0);
    BracketOrder bracket;
    bracket.bracketId = 3;
    bracket.symbol = SYM;
    bracket.entry = {sim.side, OrderType::LIMIT, sim.price(101.0), Price{}, qty};
    bracket.takeProfit = {otherSide(sim), OrderType::LIMIT, sim.price(110.0), Price{}, qty};
    bracket.stop = {otherSide(sim), OrderType::STOP_MARKET, Price{}, sim.price(90.0), qty};
    sim.exec.setBracketChildArmMode(mode);
    show(sim, kShown);
    sim.exec.submitBracket(bracket);
    Trail heard = sim.take();
    heard.resize(3);
    ASSERT_EQ(heard, (Trail{"SUBMITTED 9", "ACCEPTED 9", "PARTIALLY_FILLED 9 2@100 taker"}));
    ASSERT_EQ(sim.left(ENTRY), 2.0);
  };
  const auto exits = [](const SidedSimulator& sim)
  {
    const auto leftOf = [&](OrderId id)
    {
      const std::optional<Order> order = sim.exec.orderAsRequested(id);
      return order ? (order->quantity - order->filledQuantity).toDouble() : 0.0;
    };
    return std::pair(leftOf(TARGET), leftOf(STOP));
  };
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("exits after the whole entry");
                 ASSERT_NO_FATAL_FAILURE(enter(sim, ArmMode::OnFullFill));
                 EXPECT_EQ(exits(sim), std::pair(0.0, 0.0));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 9 1@101 maker"}));
                 EXPECT_EQ(exits(sim), std::pair(0.0, 0.0));
                 sim.print(101.0, 1.0);
                 const Trail heard = sim.take();
                 ASSERT_FALSE(heard.empty());
                 EXPECT_EQ(heard.front(), "FILLED 9 1@101 maker");
                 EXPECT_EQ(exits(sim), std::pair(4.0, 4.0));
               });
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("exits that grow with the entry");
                 ASSERT_NO_FATAL_FAILURE(enter(sim, ArmMode::OnPartialFill));
                 EXPECT_EQ(exits(sim), std::pair(2.0, 2.0));
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 show(sim, showing(3.0));
                 EXPECT_EQ(exits(sim), std::pair(3.0, 3.0));
                 sim.print(101.0, 1.0);
                 EXPECT_EQ(exits(sim), std::pair(4.0, 4.0));
                 EXPECT_EQ(sim.filled(ENTRY), 4.0);
               });
  onEitherSide(kModels,
               [&](SidedSimulator& sim)
               {
                 SCOPED_TRACE("cancelled in between");
                 ASSERT_NO_FATAL_FAILURE(enter(sim, ArmMode::OnPartialFill));
                 sim.exec.cancelBracket(3);
                 EXPECT_EQ(sorted(sim.take()), (Trail{"CANCELED 10", "CANCELED 11", "CANCELED 9"}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
                 EXPECT_EQ(sim.filled(ENTRY), 2.0);
               });
}

TEST(LimitOrderVisibleSize, TheStopOfABracketIsSentForWhatTheTakeProfitLeft)
{
  for (const ArmMode mode : {ArmMode::OnFullFill, ArmMode::OnPartialFill})
  {
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   const auto ofTheStop = [&]
                   { return sim.exec.orderAsRequested(11).value_or(Order{}).quantity.toDouble(); };
                   const Quantity qty = Quantity::fromDouble(4.0);
                   BracketOrder bracket;
                   bracket.bracketId = 3;
                   bracket.symbol = SYM;
                   bracket.entry = {sim.side, OrderType::MARKET, Price{}, Price{}, qty};
                   bracket.takeProfit = {otherSide(sim), OrderType::LIMIT, sim.price(97.0), Price{}, qty};
                   bracket.stop = {otherSide(sim), OrderType::STOP_MARKET, Price{}, sim.price(90.0), qty};
                   sim.exec.setBracketChildArmMode(mode);
                   sim.levels({{98.0, 1.0}, {95.0, 50.0}}, {{100.0, 10.0}});
                   sim.exec.submitBracket(bracket);
                   EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED", "PENDING_TRIGGER"}),
                             (Trail{"FILLED 9 4@100 taker", "PARTIALLY_FILLED 10 1@98 taker"}));
                   EXPECT_EQ(sim.left(10), 3.0);
                   EXPECT_EQ(ofTheStop(), 3.0);
                   // The stop trades what is open and no more.
                   sim.print(89.0, 1.0);
                   const Trail heard = sim.take();
                   EXPECT_TRUE(std::ranges::contains(heard, "CANCELED 10"));
                   EXPECT_EQ(sim.filled(11), 3.0);
                   EXPECT_EQ(sim.filled(10), 1.0);
                 });
  }
}

TEST(LimitOrderVisibleSize, AnIcebergTakesWithItsWholeSizeAndShowsASliceOfTheRest)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, sim.sliced(1, 4.0, 1.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(sim.left(1), 2.0);
                 EXPECT_EQ(sim.exec.icebergHiddenRemainingRaw(1), Quantity::fromDouble(1.0).raw());
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(sim.exec.icebergHiddenRemainingRaw(1), 0);
                 EXPECT_EQ(onBook(sim, showing(3.0)), kNothing);
                 sim.print(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@101 maker"}));
                 EXPECT_FALSE(sim.listed(1));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("the rest is smaller than a slice");
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, sim.sliced(1, 4.0, 3.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 EXPECT_EQ(sim.exec.icebergHiddenRemainingRaw(1), 0);
                 EXPECT_EQ(onBook(sim, showing(50.0)), (Trail{"FILLED 1 2@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, AnIcebergWhoseNextSliceComesLaterTakesNoMoreOfATradeThanItShows)
{
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 sim.at(1).exec.setIcebergRefreshLatency(100);
                 show(sim, kShown);
                 ASSERT_EQ(send(sim, sim.sliced(1, 12.0, 1.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 sim.rest(sim.order(2, 3.0, 99.0));
                 sim.print(99.0, 3.0);
                 EXPECT_EQ(sim.take(),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker", "PARTIALLY_FILLED 2 2@99 maker"}));
                 // Nothing of order 1 is shown until its next slice comes.
                 sim.at(50).print(99.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@99 maker"}));
                 EXPECT_EQ(sim.left(1), 9.0);
                 sim.at(200).print(99.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
                 EXPECT_EQ(sim.left(1), 8.0);
               });
  onEitherSide(kInTurn,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("less of the position is left than the slice shows");
                 sim.at(1).exec.setIcebergRefreshLatency(100);
                 show(sim, kShown);
                 sim.exec.submitOrder(market(9, otherSide(sim), 6.0));
                 sim.take();
                 Order exit = sim.sliced(1, 6.0, 2.0, 101.0);
                 exit.flags.reduceOnly = 1;
                 ASSERT_EQ(send(sim, exit), (Trail{"PARTIALLY_FILLED 1 2@100 taker"}));
                 ASSERT_EQ(send(sim, market(3, sim.side, 3.0)), (Trail{"FILLED 3 3@102 taker"}));
                 sim.rest(sim.order(2, 5.0, 99.0));
                 sim.print(99.0, 3.0);
                 EXPECT_EQ(sim.take(),
                           (Trail{"PARTIALLY_FILLED 1 1@101 maker", "CANCELED 1",
                                  "PARTIALLY_FILLED 2 2@99 maker"}));
               });
}

// === Requests from inside the fill ===

TEST(LimitOrderVisibleSize, TheFillOfTheArrivalCancelsTheRest)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.cancelOrder(1); });
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker", "CANCELED 1"}));
                 EXPECT_FALSE(sim.listed(1));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
                 EXPECT_EQ(sim.filled(1), 2.0);
               });
}

TEST(LimitOrderVisibleSize, TheFillOfTheArrivalMovesTheRest)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.replaceOrder(1, sim.order(1, 1.0, 99.0)); });
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker", "REPLACED 1->1"}));
                 EXPECT_EQ(sim.left(1), 1.0);
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
                 EXPECT_EQ(onBook(sim, {{99.0, 0.1}}), (Trail{"FILLED 1 1@99 maker"}));
               });
}

TEST(LimitOrderVisibleSize, AnOrderSentFromTheFillTakesWhatIsLeft)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.submitOrder(market(2, sim.side, 1.0)); });
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker", "FILLED 2 1@102 taker"}));
                 EXPECT_EQ(sim.left(1), 2.0);
                 EXPECT_EQ(onBook(sim, kShown), kNothing);
                 EXPECT_EQ(onBook(sim, showing(3.0)), (Trail{"PARTIALLY_FILLED 1 1@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, AnOrderSentFromTheFillOfTheRestTakesBeforeTheNext)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.submitOrder(market(3, sim.side, 2.5)); });
                 // Three of the five are left for it, half a lot after it.
                 EXPECT_EQ(without(onBook(sim, showing(5.0)), {"SUBMITTED", "ACCEPTED"}),
                           (Trail{"FILLED 1 2@101 maker", "FILLED 3 2.5@100 taker",
                                  "PARTIALLY_FILLED 2 0.5@101 maker"}));
                 EXPECT_EQ(onBook(sim, showing(5.0)), kNothing);
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("it leaves nothing within the price");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.submitOrder(market(3, sim.side, 3.0)); });
                 EXPECT_EQ(without(onBook(sim, showing(5.0)), {"SUBMITTED", "ACCEPTED"}),
                           (Trail{"FILLED 1 2@101 maker", "FILLED 3 3@100 taker"}));
                 EXPECT_EQ(sim.left(2), 3.0);
               });
}

TEST(LimitOrderVisibleSize, AFillTakesTheNextOrderOutOfTheSameEvent)
{
  const std::pair<const char*, std::function<void(SidedSimulator&)>> feeds[] = {
      {"a book", [](SidedSimulator& sim)
       { show(sim, showing(50.0)); }},
      {"a trade", [](SidedSimulator& sim)
       { sim.print(101.0, 50.0); }},
  };
  for (const auto& feed : feeds)
  {
    SCOPED_TRACE(feed.first);
    const auto& bring = feed.second;
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                   onNextFillOf(sim, 1, [&]
                                { sim.exec.cancelOrder(2); });
                   bring(sim);
                   EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker", "CANCELED 2"}));
                   EXPECT_EQ(sim.filled(2), 2.0);
                 });
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                   onNextFillOf(sim, 1, [&]
                                { sim.exec.replaceOrder(2, sim.order(2, 3.0, 99.0)); });
                   bring(sim);
                   EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker", "REPLACED 2->2"}));
                   EXPECT_EQ(sim.left(2), 3.0);
                 });
  }
}

TEST(LimitOrderVisibleSize, DataFedFromTheFillLeavesTheNextOrderItsPart)
{
  const std::pair<const char*, std::function<void(SidedSimulator&)>> books[] = {
      {"the same book", [](SidedSimulator& sim)
       { show(sim, showing(5.0)); }},
      {"a book of another symbol", [](SidedSimulator& sim)
       { showOther(sim, kGone); }},
  };
  for (const auto& book : books)
  {
    SCOPED_TRACE(book.first);
    const auto& feed = book.second;
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                   onNextFillOf(sim, 1, [&]
                                { feed(sim); });
                   EXPECT_EQ(onBook(sim, showing(5.0)),
                             (Trail{"FILLED 1 2@101 maker", "PARTIALLY_FILLED 2 1@101 maker"}));
                   EXPECT_EQ(onBook(sim, showing(5.0)), kNothing);
                 });
  }
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("one more trade");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 onNextFillOf(sim, 1, [&]
                              { sim.print(101.0, 0.5); });
                 sim.print(101.0, 4.0);
                 EXPECT_EQ(sim.take(),
                           (Trail{"FILLED 1 2@101 maker", "PARTIALLY_FILLED 2 2.5@101 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("a trade while a book is given out");
                 ASSERT_NO_FATAL_FAILURE(takeTwoEach(sim, 101.0));
                 onNextFillOf(sim, 1, [&]
                              { sim.print(101.0, 0.5); });
                 EXPECT_EQ(onBook(sim, showing(5.0)),
                           (Trail{"FILLED 1 2@101 maker", "PARTIALLY_FILLED 2 0.5@101 maker",
                                  "PARTIALLY_FILLED 2 1@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, AnOrderSentFromTheFillComesAfterTheTrade)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 ASSERT_NO_FATAL_FAILURE(takeTwoOfFour(sim));
                 onNextFillOf(sim, 1, [&]
                              { sim.exec.submitOrder(sim.order(2, 1.0, 99.5)); });
                 sim.print(99.0, 9.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 2@101 maker", "SUBMITTED 2", "ACCEPTED 2"}));
                 sim.print(99.0, 9.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@99.5 maker"}));
               });
}

// === What stays as it was ===

TEST(LimitOrderVisibleSize, AnOrderThatTradesAtMarketFillsInFullAtTheDeepestLevel)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, market(1, sim.side, 10.0)), (Trail{"FILLED 1 10@102 taker"}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
               });
  for (const OrderType type : {OrderType::STOP_MARKET, OrderType::TAKE_PROFIT_MARKET})
  {
    SCOPED_TRACE(type == OrderType::STOP_MARKET ? "stop market" : "take profit market");
    onEitherSide(kModels,
                 [&](SidedSimulator& sim)
                 {
                   show(sim, kShown);
                   Order order = market(1, sim.side, 10.0);
                   order.type = type;
                   order.triggerPrice = sim.price(100.0);
                   sim.exec.submitOrder(order);
                   sim.take();
                   sim.print(100.0, 1.0);
                   EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "FILLED 1 10@102 taker"}));
                 });
  }
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("trailing stop");
                 show(sim, kShown);
                 sim.print(100.0, 1.0);
                 sim.exec.submitOrder(trailing(1, sim.side, 10.0, 1.0));
                 sim.take();
                 sim.lift(101.0, 1.0);
                 EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "FILLED 1 10@102 taker"}));
               });
}

TEST(LimitOrderVisibleSize, OrdersThatDoNotWaitTradeAsBefore)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("immediate or cancel");
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0, TimeInForce::IOC)),
                           (Trail{"PARTIALLY_FILLED 1 2@100 taker", "CANCELED 1"}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("fill or kill");
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0, TimeInForce::FOK)),
                           (Trail{"REJECTED 1 fok_not_fillable"}));
                 EXPECT_EQ(send(sim, sim.order(2, 2.0, 101.0, TimeInForce::FOK)),
                           (Trail{"FILLED 2 2@100 taker"}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("post only");
                 show(sim, kShown);
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0, TimeInForce::POST_ONLY)),
                           (Trail{"REJECTED 1 "}));
                 EXPECT_EQ(onBook(sim, showing(50.0)), kNothing);
               });
}

TEST(LimitOrderVisibleSize, OnlyAnOrderThatCameThroughTheMarketIsMeasured)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("post only, in a book that is taken");
                 show(sim, kShown);
                 send(sim, market(1, sim.side, 2.0));
                 ASSERT_EQ(send(sim, sim.order(2, 3.0, 101.0, TimeInForce::POST_ONLY)), kNothing);
                 EXPECT_EQ(onBook(sim, kShown), (Trail{"FILLED 2 3@101 maker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("at market, in a book that is taken");
                 show(sim, {{100.0, 2.0}});
                 send(sim, market(1, sim.side, 2.0));
                 ASSERT_EQ(send(sim, market(2, sim.side, 2.0)), kNothing);
                 sim.print(101.0, 5.0);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 2 2@101 taker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("after a bar beyond the price");
                 show(sim, kShown);
                 sim.step(105.0);
                 ASSERT_EQ(send(sim, sim.order(1, 4.0, 101.0)), kNothing);
                 sim.lift(100.5, 0.1);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 4@101 maker"}));
               });
}

TEST(LimitOrderVisibleSize, AnOrderThatNeverCrossedFillsInFull)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 show(sim, kShown);
                 sim.rest(sim.order(1, 4.0, 99.0));
                 sim.rest(sim.order(2, 4.0, 99.5));
                 EXPECT_EQ(onBook(sim, {{99.5, 0.1}}), (Trail{"FILLED 2 4@99.5 maker"}));
                 sim.lift(98.9, 0.1);
                 EXPECT_EQ(sim.take(), (Trail{"FILLED 1 4@99 maker"}));
               });
}

TEST(LimitOrderVisibleSize, WithoutABookAnOrderThatCrossesFillsInFull)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("bars");
                 sim.step(100.0);
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)), (Trail{"FILLED 1 4@100 taker"}));
               });
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 SCOPED_TRACE("trades");
                 sim.print(100.0, 1.0);
                 EXPECT_EQ(send(sim, sim.order(1, 4.0, 101.0)), (Trail{"FILLED 1 4@100 taker"}));
               });
}

TEST(LimitOrderVisibleSize, ALaterOrderTakesFromTheBookThatCameBack)
{
  onEitherSide(kModels,
               [](SidedSimulator& sim)
               {
                 for (OrderId id = 1; id <= 4; ++id)
                 {
                   EXPECT_EQ(onBook(sim, kShown), kNothing);
                   EXPECT_EQ(send(sim, id % 2 == 0 ? market(id, sim.side, 2.0)
                                                   : sim.order(id, 2.0, 101.0)),
                             (Trail{"FILLED " + std::to_string(id) + " 2@100 taker"}));
                 }
               });
}

// === Against a reference ===

namespace
{
// Prices are in halves: levels and limits are whole, trades may be between.
constexpr double kHalf = 0.5;

// Best first: a price and the lots at it.
using Offers = std::vector<std::pair<int, int64_t>>;

struct Deal
{
  int64_t lots{0};
  double price{0.0};
  bool isMaker{false};
};

// The rule on whole lots, for one symbol and limit and market orders. The side
// of an order names the book it trades with: BUY stands for the asks.
class Reference
{
 public:
  struct Working
  {
    OrderId id;
    Side side;
    int limit;
    int64_t left;
    // The published book has been within the price since the order arrived.
    bool crossed;
  };

  void book(const Offers& bids, const Offers& asks)
  {
    turn(Side::BUY, asks);
    turn(Side::SELL, bids);
  }

  // Without a limit the order is a market order.
  void submit(OrderId id, Side side, int64_t lots, std::optional<int> limit, bool waits)
  {
    int64_t left = lots;
    int worst = 0;
    double paid = 0.0;
    for (auto& [price, size] : _untaken[index(side)])
    {
      if (limit && !within(side, price, *limit))
      {
        break;
      }
      const int64_t taken = std::min(left, size);
      if (taken > 0)
      {
        paid += static_cast<double>(taken) * price * kHalf;
        worst = price;
        left -= taken;
        size -= taken;
      }
    }
    if (!limit && left > 0)
    {
      deals[id] = {lots, worst * kHalf, false};
      return;
    }
    if (left < lots)
    {
      deals[id] = {lots - left, paid / static_cast<double>(lots - left), false};
    }
    if (limit && waits && left > 0)
    {
      const bool crossed = shown(_published[index(side)], side, *limit) > 0;
      working.push_back({id, side, *limit, left, crossed});
    }
  }

  void cancel(OrderId id)
  {
    std::erase_if(working, [id](const Working& order)
                  { return order.id == id; });
  }

  void trade(int price, int64_t lots, Side aggressor)
  {
    for (Working& order : working)
    {
      if (!order.crossed && price != order.limit && within(order.side, price, order.limit))
      {
        fill(order, order.left);
      }
    }
    for (Working* order : crossedInTurn(aggressor == Side::BUY ? Side::SELL : Side::BUY))
    {
      if (within(order->side, price, order->limit))
      {
        const int64_t given = std::min(lots, order->left);
        lots -= given;
        byTrades += given;
        fill(*order, given);
      }
    }
    dropFilled();
  }

  // The lots a taker still finds.
  int64_t untaken(Side side) const
  {
    int64_t total = 0;
    for (const auto& level : _untaken[index(side)])
    {
      total += level.second;
    }
    return total;
  }

  std::vector<Working> working;
  // What traded since the caller cleared it.
  std::map<OrderId, Deal> deals;
  // How often each part of the rule was met.
  int64_t byGrowth{0};
  int64_t byTrades{0};
  int64_t shared{0};
  int64_t released{0};

 private:
  static size_t index(Side side) { return side == Side::BUY ? 0 : 1; }

  static bool within(Side side, int price, int limit)
  {
    return side == Side::BUY ? price <= limit : price >= limit;
  }

  static int64_t shown(const Offers& offers, Side side, int limit)
  {
    int64_t total = 0;
    for (const auto& [price, size] : offers)
    {
      total += within(side, price, limit) ? size : 0;
    }
    return total;
  }

  // The better price first, then the earlier order.
  std::vector<Working*> crossedInTurn(Side side)
  {
    std::vector<Working*> inTurn;
    for (Working& order : working)
    {
      if (order.side == side && order.crossed)
      {
        inTurn.push_back(&order);
      }
    }
    std::ranges::stable_sort(
        inTurn, [side](const Working* a, const Working* b)
        { return side == Side::BUY ? a->limit > b->limit : a->limit < b->limit; });
    return inTurn;
  }

  void turn(Side side, const Offers& now)
  {
    const Offers before = std::exchange(_published[index(side)], now);
    _untaken[index(side)] = now;
    for (Working& order : working)
    {
      if (order.side == side && !order.crossed && shown(now, side, order.limit) > 0)
      {
        fill(order, order.left);
      }
    }
    int64_t spent = 0;
    int served = 0;
    for (Working* order : crossedInTurn(side))
    {
      const int64_t size = shown(now, side, order->limit);
      const int64_t grown = size - shown(before, side, order->limit) - spent;
      const int64_t given = std::clamp<int64_t>(grown, 0, order->left);
      spent += given;
      byGrowth += given;
      take(side, given);
      served += given > 0 ? 1 : 0;
      fill(*order, given);
      if (size == 0)
      {
        order->crossed = false;
        ++released;
      }
    }
    shared += served > 1 ? 1 : 0;
    dropFilled();
  }

  // Off the best levels of the book the takers find.
  void take(Side side, int64_t lots)
  {
    for (auto& level : _untaken[index(side)])
    {
      const int64_t taken = std::min(lots, level.second);
      level.second -= taken;
      lots -= taken;
    }
  }

  void fill(Working& order, int64_t lots)
  {
    if (lots > 0)
    {
      deals[order.id] = {lots, order.limit * kHalf, true};
      order.left -= lots;
    }
  }

  void dropFilled()
  {
    std::erase_if(working, [](const Working& order)
                  { return order.left == 0; });
  }

  // What the feed published last, and what our own orders left of it.
  Offers _published[2];
  Offers _untaken[2];
};

// Draws a feed and orders and plays them to the simulator and the reference.
class Duel
{
 public:
  Duel(QueueModel model, uint32_t seed) : _rng(seed), _withQueue(model != QueueModel::NONE)
  {
    _sim.exec.setQueueModel(model, 8);
    playBook();
  }

  // Returns what it did.
  std::string step()
  {
    _what.str({});
    reference.deals.clear();
    _firstFill = _sim.exec.fills().size();
    _touched.clear();
    for (const auto& order : reference.working)
    {
      _touched.insert(order.id);
    }
    const int kind = draw(1, 100);
    if (kind <= 40)
    {
      moveBook();
      playBook();
    }
    else if (kind <= 60)
    {
      playTrade();
    }
    else if (kind <= 92 || reference.working.empty())
    {
      playOrder();
    }
    else
    {
      playCancel();
    }
    return _what.str();
  }

  // Empty when the step went the same way in both.
  std::string difference() const
  {
    std::map<OrderId, Deal> traded;
    for (size_t i = _firstFill; i < _sim.exec.fills().size(); ++i)
    {
      const Fill& fill = _sim.exec.fills()[i];
      Deal& deal = traded[fill.orderId];
      const double before = deal.price * static_cast<double>(deal.lots);
      deal.lots += fill.quantity.raw();
      deal.price = (before + fill.price.toDouble() * static_cast<double>(fill.quantity.raw())) /
                   static_cast<double>(deal.lots);
      deal.isMaker = fill.isMaker;
    }
    std::ostringstream out;
    for (const OrderId id : _touched)
    {
      const auto wanted = reference.deals.find(id);
      const Deal want = wanted == reference.deals.end() ? Deal{} : wanted->second;
      const Deal got = traded.contains(id) ? traded.at(id) : Deal{};
      if (got.lots != Quantity::fromDouble(static_cast<double>(want.lots)).raw() ||
          std::abs(got.price - want.price) > 1e-6 || got.isMaker != want.isMaker)
      {
        out << "order " << id << " traded " << Quantity::fromRaw(got.lots).toDouble() << '@'
            << got.price << (got.isMaker ? " maker" : " taker") << ", expected " << want.lots << '@'
            << want.price << (want.isMaker ? " maker" : " taker") << "; ";
      }
      const auto order = std::ranges::find(reference.working, id, &Reference::Working::id);
      const double left = order == reference.working.end() ? 0.0 : static_cast<double>(order->left);
      if (_sim.left(id) != left)
      {
        out << "order " << id << " has " << _sim.left(id) << " left, expected " << left << "; ";
      }
      traded.erase(id);
    }
    for (const auto& deal : traded)
    {
      out << "order " << deal.first << " was over and traded; ";
    }
    return out.str();
  }

  Reference reference;

 private:
  // The standard distributions differ from one library to another.
  int draw(int from, int to)
  {
    return from + static_cast<int>(_rng() % static_cast<uint32_t>(to - from + 1));
  }
  bool chance(int percent) { return draw(1, 100) <= percent; }

  // Up to three levels from `best` away, now and then none.
  Offers drawSide(int best, int away)
  {
    Offers offers;
    for (int level = 0; level < 3 && !chance(level == 0 ? 5 : 30); ++level)
    {
      offers.emplace_back(best + away * 2 * level, draw(1, 4));
    }
    return offers;
  }

  void moveBook()
  {
    if (chance(35))
    {
      _mid = std::clamp(_mid + 2 * draw(-1, 1), 180, 220);
      _bids = drawSide(_mid, -1);
      _asks = drawSide(_mid + 2 * draw(1, 2), +1);
    }
    else if (chance(60))
    {
      for (Offers* offers : {&_bids, &_asks})
      {
        for (auto& [price, size] : *offers)
        {
          size += chance(50) ? draw(-1, 2) : 0;
        }
        std::erase_if(*offers, [](const auto& level)
                      { return level.second == 0; });
      }
    }
  }

  void playBook()
  {
    const auto toLevels = [&](const Offers& offers)
    {
      Levels levels;
      for (const auto& [price, size] : offers)
      {
        _what << size << '@' << price * kHalf << ' ';
        levels.emplace_back(price * kHalf, static_cast<double>(size));
      }
      return levels;
    };
    _what << "book ";
    const Levels bids = toLevels(_bids);
    _what << "| ";
    const Levels asks = toLevels(_asks);
    reference.book(_bids, _asks);
    _sim.depth(bids, asks);
  }

  void playTrade()
  {
    // With a queue model a trade at the price of an order that never crossed
    // goes by the queue, which the reference does not have.
    const int price = _withQueue ? _mid + 2 * draw(-3, 3) + 1 : _mid + draw(-5, 7);
    const int size = draw(1, 5);
    const Side aggressor = chance(50) ? Side::BUY : Side::SELL;
    _what << "trade " << size << '@' << price * kHalf << " by a "
          << (aggressor == Side::BUY ? "buyer" : "seller");
    reference.trade(price, size, aggressor);
    _sim.trade(price * kHalf, size, aggressor);
  }

  void playOrder()
  {
    const OrderId id = ++_lastId;
    _touched.insert(id);
    const Side side = chance(50) ? Side::BUY : Side::SELL;
    const int size = draw(1, 12);
    _what << "order " << id << (side == Side::BUY ? " buys " : " sells ") << size;
    if (chance(12) && reference.untaken(side) > 0)
    {
      _what << " at market";
      reference.submit(id, side, size, std::nullopt, false);
      _sim.exec.submitOrder(market(id, side, size));
      return;
    }
    const int price = _mid + 2 * draw(-3, 4);
    const bool waits = !chance(12);
    _what << '@' << price * kHalf << (waits ? "" : " immediate or cancel");
    reference.submit(id, side, size, price, waits);
    _sim.exec.submitOrder(
        limit(id, side, size, price * kHalf, waits ? TimeInForce::GTC : TimeInForce::IOC));
  }

  void playCancel()
  {
    const int last = static_cast<int>(reference.working.size()) - 1;
    const OrderId id = reference.working[static_cast<size_t>(draw(0, last))].id;
    _what << "cancel " << id;
    reference.cancel(id);
    _sim.exec.cancelOrder(id);
  }

  Simulator _sim;
  std::mt19937 _rng;
  bool _withQueue;
  // The best bid of the last book drawn anew.
  int _mid{200};
  Offers _bids{{200, 2}};
  Offers _asks{{202, 2}};
  OrderId _lastId{0};
  size_t _firstFill{0};
  // The orders that were live before the step, and the one it sent.
  std::set<OrderId> _touched;
  std::ostringstream _what;
};
}  // namespace

TEST(LimitOrderVisibleSize, RandomOrdersFillAsTheRuleSays)
{
  constexpr uint32_t kSeeds = 150;
  constexpr int kSteps = 500;
  for (const QueueModel model : kModels)
  {
    SCOPED_TRACE(modelName(model));
    int64_t byGrowth = 0;
    int64_t byTrades = 0;
    int64_t shared = 0;
    int64_t released = 0;
    bool same = true;
    for (uint32_t seed = 1; seed <= kSeeds && same; ++seed)
    {
      Duel duel(model, seed);
      std::vector<std::string> played;
      for (int step = 1; step <= kSteps && same; ++step)
      {
        played.push_back(duel.step());
        if (const std::string difference = duel.difference(); !difference.empty())
        {
          same = false;
          std::ostringstream steps;
          for (size_t i = played.size() > 12 ? played.size() - 12 : 0; i < played.size(); ++i)
          {
            steps << "\n  " << i + 1 << ": " << played[i];
          }
          ADD_FAILURE() << "seed " << seed << ", step " << step << ": " << difference
                        << steps.str();
        }
      }
      byGrowth += duel.reference.byGrowth;
      byTrades += duel.reference.byTrades;
      shared += duel.reference.shared;
      released += duel.reference.released;
    }
    if (same)
    {
      EXPECT_GT(byGrowth, 4000);
      EXPECT_GT(byTrades, 4000);
      EXPECT_GT(shared, 100);
      EXPECT_GT(released, 500);
    }
  }
}
