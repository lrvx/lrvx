/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The price a trailing stop starts to trail from. Every test runs for a sell
// and, with the prices mirrored around 100, for a buy.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <sstream>
#include <string>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{

constexpr OrderId STOP = 1;

class TrailingStopStart : public ::testing::TestWithParam<Side>
{
 protected:
  // 100 moved by `by` against the owner of the stop: down for a sell.
  static double against(double by) { return GetParam() == Side::SELL ? 100.0 - by : 100.0 + by; }

  void submit(double offset) { sim.exec.submitOrder(trailing(STOP, GetParam(), 1.0, offset)); }

  void submitPercent(int32_t bps)
  {
    Order o = trailing(STOP, GetParam(), 1.0, 0.0);
    o.trailingCallbackRate = bps;
    sim.exec.submitOrder(o);
  }

  // What the stop does when the next trade prints at `price`.
  Trail trade(double price)
  {
    sim.events.clear();
    sim.at(++now).trade(price, 1.0, Side::BUY);
    return sim.trail();
  }

  bool firesAt(double price)
  {
    const Trail trail = trade(price);
    return !trail.empty() && trail.front() == "TRIGGERED 1";
  }

  static std::string moved(double trigger)
  {
    std::ostringstream out;
    out << "TRAILING_UPDATED 1 @" << trigger;
    return out.str();
  }

  // Of a stop that fires on a trade at `price` and fills there.
  static Trail fired(double price)
  {
    std::ostringstream out;
    out << "FILLED 1 1@" << price << " taker";
    return {"TRIGGERED 1", out.str()};
  }

  Simulator sim;
  int64_t now = 0;
};

TEST_P(TrailingStopStart, TheFirstTradeStartsItWhenThereWasNoPrice)
{
  submit(5.0);
  EXPECT_EQ(trade(100.0), Trail{moved(against(5.0))});
  EXPECT_EQ(trade(against(4.0)), Trail{});
  EXPECT_EQ(trade(against(6.0)), fired(against(6.0)));
}

TEST_P(TrailingStopStart, ThePercentageIsOfTheFirstTrade)
{
  submitPercent(500);
  EXPECT_EQ(trade(100.0), Trail{moved(against(5.0))});
  EXPECT_EQ(trade(against(4.0)), Trail{});
  EXPECT_EQ(trade(against(5.0)), fired(against(5.0)));
}

TEST_P(TrailingStopStart, ABarStartsIt)
{
  submit(5.0);
  sim.events.clear();
  sim.at(++now).flatBar(100.0);
  EXPECT_EQ(sim.trail(), Trail{moved(against(5.0))});
  sim.events.clear();
  sim.at(++now).flatBar(against(4.0));
  EXPECT_EQ(sim.trail(), Trail{});
}

TEST_P(TrailingStopStart, APriceBelowZeroStartsItToo)
{
  submit(5.0);
  const double trigger = GetParam() == Side::SELL ? -15.0 : -5.0;
  EXPECT_EQ(trade(-10.0), Trail{moved(trigger)});
}

// The stop starts from the price it would fill at: a sell from the bid of 98,
// a buy from the ask of 102.
TEST_P(TrailingStopStart, ABookBeforeTheFirstTradeStartsItFromTheSideItWouldFillAt)
{
  sim.at(++now).book(98.0, 102.0);
  submit(5.0);
  EXPECT_EQ(trade(against(6.0)), Trail{});
  EXPECT_EQ(trade(against(7.0)), fired(against(7.0)));
}

TEST_P(TrailingStopStart, ABookWithoutThatSideDoesNotStartIt)
{
  const bool sells = GetParam() == Side::SELL;
  sim.at(++now).depth(sells ? Simulator::Levels{} : Simulator::Levels{{98.0, 5.0}},
                      sells ? Simulator::Levels{{102.0, 5.0}} : Simulator::Levels{});
  submit(5.0);
  EXPECT_EQ(trade(100.0), Trail{moved(against(5.0))});
}

TEST_P(TrailingStopStart, ABookWithOnlyThatSideStartsIt)
{
  const bool sells = GetParam() == Side::SELL;
  sim.at(++now).depth(sells ? Simulator::Levels{{98.0, 5.0}} : Simulator::Levels{},
                      sells ? Simulator::Levels{} : Simulator::Levels{{102.0, 5.0}});
  submit(5.0);
  EXPECT_EQ(trade(against(6.0)), Trail{});
  EXPECT_TRUE(firesAt(against(7.0)));
}

TEST_P(TrailingStopStart, TheLastTradeStartsItWhenTheBookHasEmptied)
{
  trade(100.0);
  sim.at(++now).depth({}, {});
  submit(5.0);
  EXPECT_EQ(trade(against(4.0)), Trail{});
  EXPECT_TRUE(firesAt(against(5.0)));
}

TEST_P(TrailingStopStart, TheLastTradeGoesBeforeTheBook)
{
  trade(100.0);
  sim.at(++now).book(90.0, 110.0);
  submit(5.0);
  EXPECT_EQ(trade(against(4.0)), Trail{});
  EXPECT_TRUE(firesAt(against(5.0)));
}

TEST_P(TrailingStopStart, AReplacementWithATriggerStartsItBeforeTheFirstTrade)
{
  submit(5.0);
  Order next = trailing(STOP, GetParam(), 1.0, 5.0);
  next.triggerPrice = Price::fromDouble(against(3.0));
  sim.exec.replaceOrder(STOP, next);
  EXPECT_EQ(trade(against(2.0)), Trail{});
  EXPECT_EQ(trade(against(3.0)), fired(against(3.0)));
}

TEST_P(TrailingStopStart, AReplacementWithoutATriggerLeavesItToTheFirstTrade)
{
  submit(5.0);
  sim.exec.replaceOrder(STOP, trailing(STOP, GetParam(), 1.0, 3.0));
  EXPECT_EQ(trade(100.0), Trail{moved(against(3.0))});
}

// The last trade is no start for an order without a distance: it would fire at
// that very price before a replace can give it one.
TEST_P(TrailingStopStart, WithoutADistanceItWaitsForAReplacement)
{
  trade(100.0);
  submit(0.0);
  sim.exec.replaceOrder(STOP, trailing(STOP, GetParam(), 1.0, 5.0));
  EXPECT_EQ(trade(against(1.0)), Trail{moved(against(6.0))});
  EXPECT_EQ(trade(against(5.0)), Trail{});
  EXPECT_EQ(trade(against(6.0)), fired(against(6.0)));
}

TEST_P(TrailingStopStart, WithoutADistanceItTrailsAtThePriceItself)
{
  trade(100.0);
  submit(0.0);
  EXPECT_EQ(trade(100.0), Trail{moved(100.0)});
  EXPECT_EQ(trade(100.0), fired(100.0));
}

// 1% of a price in the billions does not fit 64 bits before the division.
TEST_P(TrailingStopStart, ThePercentageOfAHighPrice)
{
  const bool sells = GetParam() == Side::SELL;
  trade(1.6e9);
  submitPercent(100);
  EXPECT_EQ(trade(sells ? 1.585e9 : 1.615e9), Trail{});
  EXPECT_EQ(trade(sells ? 2.0e9 : 1.0e9), Trail{moved(sells ? 1.98e9 : 1.01e9)});
  EXPECT_TRUE(firesAt(sells ? 1.98e9 : 1.01e9));
}

INSTANTIATE_TEST_SUITE_P(BothSides, TrailingStopStart, ::testing::Values(Side::SELL, Side::BUY),
                         [](const auto& info)
                         { return info.param == Side::SELL ? "Sell" : "Buy"; });

}  // namespace
