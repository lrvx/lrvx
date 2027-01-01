/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// cancelBracket() is a request: until it reaches the venue the exits can still
// trade, and they stay tied to each other. The bracket is over when an exit
// closes the position or when the last leg is gone. With a cancel or without,
// the exits sell no more than the entry has bought: also when one of them
// trades inside an event of the other, or while its replaces wait.

#include "lrvx/backtest/bracket_order.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
using ArmMode = SimulatedExecutor::BracketArmMode;
using Status = OrderEventStatus;

// The models that give an order alone at its price the whole of a trade.
constexpr QueueModel kWholeTrades[] = {
    QueueModel::TOB,
    QueueModel::FULL,
    QueueModel::PRO_RATA,
    QueueModel::PRO_RATA_WITH_FIFO,
    QueueModel::PRO_RATA_WITH_PRIORITY,
};
constexpr ArmMode kBothModes[] = {ArmMode::OnFullFill, ArmMode::OnPartialFill};

const Trail kNothing{};

constexpr uint64_t BRACKET = 3;
constexpr OrderId ENTRY = 9;
constexpr OrderId TARGET = 10;
constexpr OrderId STOP = 11;

const char* nameOf(BracketState state)
{
  switch (state)
  {
    case BracketState::PENDING_ENTRY:
      return "pending_entry";
    case BracketState::ENTRY_FILLED:
      return "entry_filled";
    case BracketState::TP_FILLED:
      return "tp_filled";
    case BracketState::STOP_FILLED:
      return "stop_filled";
    case BracketState::CANCELED:
      return "canceled";
  }
  return "?";
}

std::string firstOf(const Trail& trail)
{
  return trail.empty() ? "nothing" : trail.front();
}

Trail sorted(Trail trail)
{
  std::ranges::sort(trail);
  return trail;
}

// Written down for a bracket that buys 10 at 100 with a target at 110 and a
// stop at 90; for one that sells every price is mirrored at 100.
struct Desk : SidedSimulator
{
  BracketOrder bracket;

  Desk(Side entrySide, QueueModel queueModel)
      : SidedSimulator(entrySide, queueModel)
  {
    bracket.bracketId = BRACKET;
    bracket.symbol = SYM;
    const Quantity ten = Quantity::fromDouble(10.0);
    bracket.entry = {side, OrderType::LIMIT, price(100.0), Price{}, ten};
    bracket.takeProfit = {exitSide(), OrderType::LIMIT, price(110.0), Price{},
                          ten};
    bracket.stop = {exitSide(), OrderType::STOP_MARKET, Price{}, price(90.0),
                    ten};
  }

  Desk& at(int64_t ns)
  {
    Simulator::at(ns);
    return *this;
  }

  Side exitSide() const { return side == Side::BUY ? Side::SELL : Side::BUY; }

  // Around the entry, nothing at its price nor at the target.
  void quietBook() { levels({{99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}}); }

  void send(ArmMode mode)
  {
    exec.setBracketChildArmMode(mode);
    quietBook();
    exec.submitBracket(bracket);
    EXPECT_EQ(take(), (Trail{"SUBMITTED 9", "ACCEPTED 9"}));
  }

  // The entry of 10 has filled and both exits are live.
  void enter(ArmMode mode = ArmMode::OnFullFill)
  {
    send(mode);
    print(99.5, 10.0);
    EXPECT_EQ(firstOf(take()), "FILLED 9 10@100 maker");
    EXPECT_EQ(leftOf(TARGET), 10.0);
    EXPECT_EQ(leftOf(STOP), 10.0);
  }

  // The entry has bought 4 of its 10 and both exits are live.
  void enterInPart()
  {
    send(ArmMode::OnPartialFill);
    buyInPart(4.0);
    EXPECT_EQ(firstOf(take()), "PARTIALLY_FILLED 9 4@100 maker");
    EXPECT_EQ(leftOf(TARGET), 4.0);
    EXPECT_EQ(leftOf(STOP), 4.0);
  }

  void cancel() { exec.cancelBracket(BRACKET); }

  // Trades that fill `qty` of the entry, of the target.
  void buyInPart(double qty) { print(100.0, qty); }
  void sellAtTarget(double qty) { lift(110.0, qty); }
  // The price falls to the stop.
  void fall() { print(90.0, 1.0); }

  // The bid is at 99.5 and shows `qty`: an exit that the strategy moves there
  // sells as much at once.
  void bidFor(double qty) { levels({{99.5, qty}}, {{101.0, 50.0}, {120.0, 50.0}}); }
  void moveToBid(OrderId id, double qty) { exec.replaceOrder(id, exitLimit(id, qty, 99.5)); }

  // The stop is a limit at 112 and can be moved to the bid too.
  void restTheStop()
  {
    bracket.stop = {exitSide(), OrderType::LIMIT, price(112.0), Price{},
                    Quantity::fromDouble(10.0)};
  }

  Order exitLimit(OrderId id, double qty, double limitPrice) const
  {
    Order o = order(id, qty, limitPrice);
    o.side = exitSide();
    return o;
  }

  Order exitStop(OrderId id, double qty, double trigger) const
  {
    Order o = conditional(id, OrderType::STOP_MARKET, exitSide(), qty, 0.0);
    o.triggerPrice = price(trigger);
    return o;
  }

  // Runs `action` once, inside the first such event of the order.
  void onFirst(Status status, OrderId id, std::function<void()> action)
  {
    strategy = [=, done = false](const OrderEvent& ev) mutable
    {
      if (!done && ev.status == status && ev.order.id == id)
      {
        done = true;
        action();
      }
    };
  }

  std::string state() const
  {
    return nameOf(exec.bracketStatus(BRACKET).state);
  }

  // What an order can still trade, on its way to the venue too.
  double leftOf(OrderId id) const
  {
    const std::optional<Order> o = exec.orderAsRequested(id);
    return o ? (o->quantity - o->filledQuantity).toDouble() : 0.0;
  }

  // The size in each event of the order since the last take(), or in each of one
  // kind. Where an event has two, the new one.
  std::vector<double> sizesOf(OrderId id, std::optional<Status> only = {}) const
  {
    std::vector<double> sizes;
    for (const OrderEvent& ev : events)
    {
      const bool hasTwo = ev.status == Status::REPLACE_SUBMITTED ||
                          ev.status == Status::REPLACE_ACCEPTED || ev.status == Status::REPLACED;
      if (ev.order.id == id && ev.status == only.value_or(ev.status))
      {
        sizes.push_back((hasTwo ? ev.newOrder : ev.order).quantity.toDouble());
      }
    }
    return sizes;
  }

  double position() const
  {
    int64_t net = 0;
    for (const auto& f : exec.fills())
    {
      net += f.side == side ? f.quantity.raw() : -f.quantity.raw();
    }
    return Quantity::fromRaw(net).toDouble();
  }
};

void forEitherBracket(std::span<const QueueModel> models,
                      const std::function<void(Desk&)>& test)
{
  for (const QueueModel model : models)
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(modelName(model)) +
                   (side == Side::BUY ? ", buy" : ", sell"));
      Desk desk(side, model);
      test(desk);
    }
  }
}

void inBothModes(std::span<const QueueModel> models,
                 const std::function<void(Desk&, ArmMode)>& test)
{
  for (const ArmMode mode : kBothModes)
  {
    SCOPED_TRACE(mode == ArmMode::OnFullFill ? "on full fill"
                                             : "on partial fill");
    forEitherBracket(models, [&](Desk& desk)
                     { test(desk, mode); });
  }
}

// From now on a cancel takes 50.
void slowCancels(Desk& desk) { desk.exec.setCancelAckLatency(50, 0); }

// The entry of 10 has filled, and the cancels of both exits arrive at 150.
void enterAndCancel(Desk& desk, ArmMode mode = ArmMode::OnFullFill)
{
  desk.at(90).enter(mode);
  slowCancels(desk);
  desk.at(100).cancel();
  EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
  EXPECT_EQ(desk.state(), "canceled");
}

// The entry has bought 4 of its 10, and all three cancels arrive at 150.
void enterInPartAndCancel(Desk& desk)
{
  desk.at(90).enterInPart();
  slowCancels(desk);
  desk.at(100).cancel();
  EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 9", "PENDING_CANCEL 10",
                                "PENDING_CANCEL 11"}));
  EXPECT_EQ(desk.state(), "canceled");
}

// Another order has one of the ids, so the bracket is refused. It is a new one
// all the same: its status has nothing of the bracket before it.
void expectRefusedAsANewOne(Desk& desk)
{
  desk.rest(desk.exitLimit(STOP, 1.0, 130.0));
  desk.exec.submitBracket(desk.bracket);
  EXPECT_EQ(desk.take(), (Trail{"REJECTED 9 duplicate_order_id"}));
  EXPECT_EQ(desk.state(), "canceled");
  EXPECT_EQ(desk.exec.bracketStatus(BRACKET).entryFilled, Quantity{});
  desk.exec.cancelOrder(STOP);
  EXPECT_EQ(desk.take(), (Trail{"CANCELED 11"}));
}

// Nothing of the bracket is left: no price and no late cancel brings an event,
// and the same bracket works from the start.
void expectOver(Desk& desk, const std::string& state, double position)
{
  EXPECT_EQ(desk.take(), kNothing);
  EXPECT_EQ(desk.state(), state);
  EXPECT_EQ(desk.position(), position);
  desk.strategy = nullptr;
  desk.at(1000).quietBook();
  desk.fall();
  desk.lift(115.0, 50.0);
  desk.at(2000).quietBook();
  EXPECT_EQ(desk.take(), kNothing);
  EXPECT_EQ(desk.position(), position);
  EXPECT_EQ(desk.state(), state);

  desk.exec.setSubmitAckLatency(0, 0);
  desk.exec.setCancelAckLatency(0, 0);
  desk.exec.setReplaceAckLatency(0, 0);
  desk.exec.setRateLimitPolicy(budget(100));
  expectRefusedAsANewOne(desk);
  desk.enter();
  desk.sellAtTarget(4.0);
  EXPECT_EQ(desk.take(),
            (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
  EXPECT_EQ(desk.state(), "entry_filled");
  desk.sellAtTarget(6.0);
  EXPECT_EQ(desk.take(), (Trail{"FILLED 10 6@110 maker", "CANCELED 11"}));
  EXPECT_EQ(desk.state(), "tp_filled");
  EXPECT_EQ(desk.position(), position);
}

// The same for a test that has changed the exits.
void expectOverAndPlain(Desk& desk, const std::string& state, double position)
{
  desk.bracket = Desk(desk.side, desk.model).bracket;
  expectOver(desk, state, position);
}

// A second bracket under the id is refused and changes nothing.
void expectIdTaken(Desk& desk)
{
  const std::string before = desk.state();
  desk.exec.submitBracket(desk.bracket);
  EXPECT_EQ(desk.take(), (Trail{"REJECTED 9 duplicate_order_id"}));
  EXPECT_EQ(desk.state(), before);
}
}  // namespace

// An exit closes the position before the cancels arrive.

TEST(BracketCancelInFlight,
     TheTargetThatClosesThePositionCancelsTheStopAtOnce)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.at(120).sellAtTarget(10.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 10 10@110 maker",
                     "REJECTED 10 late_cancel_after_fill", "CANCELED 11"}));
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight,
     TheStopThatClosesThePositionCancelsTheTargetAtOnce)
{
  for (const auto& [type, limitPrice] :
       {std::pair{OrderType::STOP_MARKET, 0.0},
        std::pair{OrderType::STOP_LIMIT, 85.0}})
  {
    SCOPED_TRACE(type == OrderType::STOP_MARKET ? "stop market" : "stop limit");
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.bracket.stop.type = type;
      if (type == OrderType::STOP_LIMIT) {
        desk.bracket.stop.price = desk.price(limitPrice);
      }
      enterAndCancel(desk, mode);
      desk.at(120).fall();
      EXPECT_EQ(desk.take(),
                (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker",
                       "REJECTED 11 late_cancel_after_fill", "CANCELED 10"}));
      expectOver(desk, "stop_filled", 0.0); });
  }
}

TEST(BracketCancelInFlight, ATrailingStopStaysTiedToTheTarget)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    // A leg has no offset: the strategy sets it on the live exit.
    const BracketLeg plainStop = desk.bracket.stop;
    desk.bracket.stop = {desk.exitSide(), OrderType::TRAILING_STOP, Price{},
                         Price{}, Quantity::fromDouble(10.0)};
    desk.at(80).enter(mode);
    Order trail = trailing(STOP, desk.exitSide(), 10.0, 5.0);
    trail.triggerPrice = desk.price(95.0);
    desk.exec.replaceOrder(STOP, trail);
    EXPECT_EQ(desk.take(), (Trail{"REPLACED 11->11"}));
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));

    desk.at(110).sellAtTarget(4.0);
    const Trail cut = desk.take();
    ASSERT_EQ(cut.size(), 3u) << ::testing::PrintToString(cut);
    EXPECT_EQ(cut[0], "PARTIALLY_FILLED 10 4@110 maker");
    EXPECT_EQ(cut[1], "REPLACED 11->11");
    EXPECT_EQ(cut[2].substr(0, 19), "TRAILING_UPDATED 11");
    EXPECT_EQ(desk.leftOf(STOP), 6.0);

    desk.quietBook();
    desk.at(120).print(104.0, 1.0);
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 11", "FILLED 11 6@99 taker",
                     "REJECTED 11 late_cancel_after_fill", "CANCELED 10"}));
    desk.bracket.stop = plainStop;
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, OneBookThatReachesBothLimitsTradesOnlyOneOfThem)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    const BracketLeg plainStop = desk.bracket.stop;
    desk.bracket.stop = {desk.exitSide(), OrderType::LIMIT, desk.price(112.0),
                         Price{}, Quantity::fromDouble(10.0)};
    enterAndCancel(desk, mode);
    desk.at(120).levels({{113.0, 50.0}}, {{114.0, 50.0}});
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 10 10@110 maker",
                     "REJECTED 10 late_cancel_after_fill", "CANCELED 11"}));
    desk.bracket.stop = plainStop;
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight, OneBarThatReachesBothExitsTradesOnlyOneOfThem)
{
  inBothModes(kEveryModel, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    const Price top = desk.price(115.0);
    const Price bottom = desk.price(85.0);
    desk.at(120).exec.onBar(SYM, desk.price(100.0), std::max(top, bottom),
                            std::min(top, bottom), desk.price(100.0));
    const Trail trail = desk.take();
    ASSERT_FALSE(trail.empty());
    const bool tookProfit = desk.state() == "tp_filled";
    EXPECT_TRUE(tookProfit || desk.state() == "stop_filled") << desk.state();
    EXPECT_EQ(trail.back(), tookProfit ? "CANCELED 11" : "CANCELED 10");
    EXPECT_EQ(std::ranges::count(trail, trail.back()), 1);
    EXPECT_EQ(desk.position(), 0.0);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), kNothing); });
}

TEST(BracketCancelInFlight, TheExitsStayTiedWithNobodyListening)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.exec.setOrderEventCallback({});
    desk.at(110).sellAtTarget(4.0);
    EXPECT_EQ(desk.leftOf(STOP), 6.0);
    desk.at(120).fall();
    EXPECT_EQ(desk.position(), 0.0);
    EXPECT_EQ(desk.state(), "stop_filled");
    EXPECT_FALSE(desk.listed(TARGET));
    desk.sellAtTarget(10.0);
    EXPECT_EQ(desk.position(), 0.0); });
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.exec.setOrderEventCallback({});
    desk.at(150).quietBook();
    EXPECT_EQ(desk.state(), "canceled");
    desk.exec.submitBracket(desk.bracket);
    EXPECT_EQ(desk.state(), "pending_entry");
    desk.at(160).print(99.5, 10.0);
    EXPECT_EQ(desk.state(), "entry_filled");
    EXPECT_EQ(desk.position(), 20.0); });
}

TEST(BracketCancelInFlight,
     TheExitThatSellsAllTheEntryBoughtTakesTheRestOfItToo)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    enterInPartAndCancel(desk);
    desk.at(120).sellAtTarget(4.0);
    const Trail trail = desk.take();
    ASSERT_EQ(trail.size(), 4u) << ::testing::PrintToString(trail);
    EXPECT_EQ(trail[0], "FILLED 10 4@110 maker");
    EXPECT_EQ(trail[1], "REJECTED 10 late_cancel_after_fill");
    EXPECT_EQ(sorted(trail),
              (Trail{"CANCELED 11", "CANCELED 9", "FILLED 10 4@110 maker",
                     "REJECTED 10 late_cancel_after_fill"}));
    expectOver(desk, "tp_filled", 0.0); });
}

// An exit fills in part before the cancels arrive.

TEST(BracketCancelInFlight, WhatTheTargetSellsComesOffTheStop)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.at(120).sellAtTarget(4.0);
    ASSERT_EQ(desk.events.size(), 2u);
    EXPECT_EQ(desk.events.back().newOrder.quantity.toDouble(), 6.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(TARGET), 6.0);
    EXPECT_EQ(desk.leftOf(STOP), 6.0);
    EXPECT_EQ(desk.state(), "canceled");

    desk.at(149).quietBook();
    EXPECT_EQ(desk.take(), kNothing);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 6.0); });
}

TEST(BracketCancelInFlight, WhatAStopLimitSellsComesOffTheTarget)
{
  // The stop is reached at 90 and rests at 91, above the market.
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.bracket.stop.type = OrderType::STOP_LIMIT;
    desk.bracket.stop.price = desk.price(91.0);
    enterAndCancel(desk, mode);
    desk.at(110).levels({{89.0, 50.0}}, {{92.0, 50.0}, {120.0, 50.0}});
    desk.fall();
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11"}));

    desk.at(120).lift(91.0, 4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 11 4@91 maker", "REPLACED 10->10"}));
    EXPECT_EQ(desk.leftOf(TARGET), 6.0);
    EXPECT_EQ(desk.leftOf(STOP), 6.0);
    EXPECT_EQ(desk.state(), "canceled");

    desk.at(150).levels({{89.0, 50.0}}, {{92.0, 50.0}, {120.0, 50.0}});
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    EXPECT_EQ(desk.position(), 6.0);
    EXPECT_EQ(desk.state(), "canceled"); });
}

TEST(BracketCancelInFlight, TheExitsCloseThePositionInParts)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.at(110).sellAtTarget(4.0);
    desk.at(120).sellAtTarget(3.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11",
                     "PARTIALLY_FILLED 10 3@110 maker", "REPLACED 11->11"}));
    EXPECT_EQ(desk.state(), "canceled");
    desk.at(130).fall();
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 11", "FILLED 11 3@90 taker",
                     "REJECTED 11 late_cancel_after_fill", "CANCELED 10"}));
    expectOver(desk, "stop_filled", 0.0); });
}

// The bracket is over with its last leg, and its ids are free.

TEST(BracketCancelInFlight, TheIdsAreTakenUntilTheCancelsArrive)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.at(110);
    expectIdTaken(desk);
    desk.sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 6.0); });
}

TEST(BracketCancelInFlight, OneLiveExitKeepsTheBracketId)
{
  for (const OrderId first : {TARGET, STOP})
  {
    SCOPED_TRACE("the first to go is " + std::to_string(first));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      enterAndCancel(desk, mode);
      desk.exec.setCancelAckLatency(10, 0);
      desk.exec.cancelOrder(first);
      desk.take();
      desk.at(110).quietBook();
      EXPECT_EQ(desk.take(), (Trail{"CANCELED " + std::to_string(first)}));
      EXPECT_FALSE(desk.listed(first));
      EXPECT_EQ(desk.state(), "canceled");
      expectIdTaken(desk);

      const bool byStop = first == TARGET;
      desk.at(120);
      byStop ? desk.fall() : desk.sellAtTarget(10.0);
      EXPECT_EQ(desk.take(),
                byStop ? (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker",
                                "REJECTED 11 late_cancel_after_fill"})
                       : (Trail{"FILLED 10 10@110 maker",
                                "REJECTED 10 late_cancel_after_fill"}));
      expectOver(desk, byStop ? "stop_filled" : "tp_filled", 0.0); });
  }
}

TEST(BracketCancelInFlight, AnOrderUnderTheIdOfAnExitThatIsGoneIsNoLeg)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    enterAndCancel(desk);
    desk.exec.setCancelAckLatency(0, 0);
    desk.exec.cancelOrder(TARGET);
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10"}));
    desk.rest(desk.exitLimit(TARGET, 2.0, 115.0));

    desk.at(120).fall();
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker",
                                  "REJECTED 11 late_cancel_after_fill"}));
    EXPECT_EQ(desk.state(), "stop_filled");
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(desk.leftOf(TARGET), 2.0); });
}

TEST(BracketCancelInFlight, AnOrderUnderTheIdOfAnExitThatIsGoneIsNotAskedFor)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.exec.cancelOrder(TARGET);
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10"}));
    desk.rest(desk.exitLimit(TARGET, 2.0, 115.0));
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 11"}));
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 11"}));
    EXPECT_EQ(desk.leftOf(TARGET), 2.0);
    EXPECT_EQ(desk.state(), "canceled"); });
}

TEST(BracketCancelInFlight, AWorkingEntryKeepsTheBracketId)
{
  // The entry has another id and the exits are gone, so 9, 10 and 11 are free.
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.exec.replaceOrder(ENTRY, desk.order(20, 6.0, 100.0));
    desk.exec.cancelOrder(TARGET);
    desk.exec.cancelOrder(STOP);
    desk.take();
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 20"}));
    EXPECT_EQ(desk.state(), "canceled");
    expectIdTaken(desk);

    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 20"}));
    expectOver(desk, "canceled", 4.0); });
}

TEST(BracketCancelInFlight, TheBracketEndsWithTheLastFillOfAnEntryThatIsAlone)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.exec.cancelOrder(TARGET);
    desk.exec.cancelOrder(STOP);
    desk.take();
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 9"}));

    desk.at(110).buyInPart(2.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 2@100 maker"}));
    expectIdTaken(desk);
    desk.at(120).buyInPart(4.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 4@100 maker",
                                  "REJECTED 9 late_cancel_after_fill"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, AnExitThatExpiresIsGoneToo)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enter();
    desk.exec.replaceOrder(STOP,
                           goodTill(desk.exitStop(STOP, 10.0, 90.0), 130));
    desk.exec.cancelOrder(TARGET);
    desk.take();
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 11"}));
    desk.at(140).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"EXPIRED 11"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight,
     TheLastExitThatLeavesAPositionEndsTheBracketAsCancelled)
{
  // The strategy had made the target smaller, and there is no stop.
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.exec.cancelOrder(STOP);
    desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 3.0, 110.0));
    desk.take();
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10"}));

    desk.at(120).sellAtTarget(3.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 3@110 maker",
                                  "REJECTED 10 late_cancel_after_fill"}));
    expectOver(desk, "canceled", 7.0); });
}

// Nothing is armed or grown while the cancel is on its way.

TEST(BracketCancelInFlight, AFurtherFillOfTheEntryDoesNotGrowTheExits)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    enterInPartAndCancel(desk);
    desk.at(110).buyInPart(3.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 3@100 maker"}));
    desk.at(120).buyInPart(3.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 3@100 maker",
                                  "REJECTED 9 late_cancel_after_fill"}));
    EXPECT_EQ(desk.leftOf(TARGET), 4.0);
    EXPECT_EQ(desk.leftOf(STOP), 4.0);
    EXPECT_EQ(desk.state(), "canceled");

    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, TheTieCountsWhatTheEntryBoughtMeanwhile)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    enterInPartAndCancel(desk);
    desk.at(110).buyInPart(3.0);
    desk.take();

    // 3 of the 7 are left for the stop.
    desk.at(120).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 10 4@110 maker",
                     "REJECTED 10 late_cancel_after_fill", "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(STOP), 3.0);
    EXPECT_EQ(desk.leftOf(ENTRY), 3.0);
    EXPECT_EQ(desk.state(), "canceled");

    desk.at(150).quietBook();
    EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 11", "CANCELED 9"}));
    expectOver(desk, "canceled", 3.0); });
}

TEST(BracketCancelInFlight,
     TheStopThatClosesThePositionTakesTheWorkingEntryWithIt)
{
  // The stop is above the entry, so the price that reaches it leaves the rest
  // of the entry alone.
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    const BracketLeg plainStop = desk.bracket.stop;
    desk.bracket.stop = {desk.exitSide(), OrderType::LIMIT, desk.price(112.0),
                         Price{}, Quantity::fromDouble(10.0)};
    enterInPartAndCancel(desk);
    desk.at(110).buyInPart(3.0);
    desk.at(120).sellAtTarget(4.0);
    desk.take();
    EXPECT_EQ(desk.leftOf(STOP), 3.0);

    desk.at(130).lift(112.0, 3.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 11 3@112 maker",
                     "REJECTED 11 late_cancel_after_fill", "CANCELED 9"}));
    desk.bracket.stop = plainStop;
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight,
     TheExitsThatSellLessThanWasBoughtEndTheBracketAsCancelled)
{
  // 10 bought, 4 of them before the cancel; each exit sells 4.
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    enterInPartAndCancel(desk);
    desk.at(110).buyInPart(6.0);
    desk.at(120).sellAtTarget(4.0);
    EXPECT_EQ(
        desk.take(),
        (Trail{"FILLED 9 6@100 maker", "REJECTED 9 late_cancel_after_fill",
               "FILLED 10 4@110 maker", "REJECTED 10 late_cancel_after_fill"}));
    EXPECT_EQ(desk.leftOf(STOP), 4.0);
    EXPECT_EQ(desk.state(), "canceled");

    desk.at(130).fall();
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 4@90 taker",
                                  "REJECTED 11 late_cancel_after_fill"}));
    expectOver(desk, "canceled", 2.0); });
}

TEST(BracketCancelInFlight,
     TheExitsThatSellLessThanWasBoughtLeaveTheEntryToItsOwnCancel)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    const BracketLeg plainStop = desk.bracket.stop;
    desk.bracket.stop = {desk.exitSide(), OrderType::LIMIT, desk.price(112.0),
                         Price{}, Quantity::fromDouble(10.0)};
    enterInPartAndCancel(desk);
    desk.at(110).buyInPart(5.0);
    desk.at(120).sellAtTarget(4.0);
    desk.take();
    EXPECT_EQ(desk.leftOf(STOP), 4.0);

    desk.at(130).lift(112.0, 4.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 11 4@112 maker",
                                  "REJECTED 11 late_cancel_after_fill"}));
    EXPECT_EQ(desk.state(), "canceled");
    EXPECT_EQ(desk.leftOf(ENTRY), 1.0);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 9"}));
    desk.bracket.stop = plainStop;
    expectOver(desk, "canceled", 1.0); });
}

TEST(BracketCancelInFlight, AnExitTheStrategyMadeSmallerStaysSo)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 1.0, 110.0));
    desk.take();
    slowCancels(desk);
    desk.at(100).cancel();
    desk.take();
    desk.at(110).buyInPart(6.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker",
                                  "REJECTED 9 late_cancel_after_fill"}));
    EXPECT_EQ(desk.leftOf(TARGET), 1.0);
    EXPECT_EQ(desk.leftOf(STOP), 4.0);

    // 9 are open, and the stop sells 4 of them at most.
    desk.at(120).sellAtTarget(1.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 1@110 maker",
                                  "REJECTED 10 late_cancel_after_fill"}));
    EXPECT_EQ(desk.leftOf(STOP), 4.0);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 11"}));
    expectOver(desk, "canceled", 9.0); });
}

// The entry has armed nothing yet.

TEST(BracketCancelBeforeTheExits,
     AnEntryThatFillsBeforeItsCancelArrivesArmsNothing)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 9"}));
    EXPECT_EQ(desk.state(), "canceled");
    desk.at(120).print(99.5, 10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker",
                                  "REJECTED 9 late_cancel_after_fill"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelBeforeTheExits,
     AnEntryThatFillsInPartBeforeItsCancelArrivesArmsNothing)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    slowCancels(desk);
    desk.at(100).cancel();
    desk.take();
    desk.at(120).buyInPart(4.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 4@100 maker"}));
    EXPECT_EQ(desk.state(), "canceled");
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 9"}));
    expectOver(desk, "canceled", 4.0); });
}

TEST(BracketCancelBeforeTheExits,
     OnFullFillAPartlyFilledEntryIsCancelledTheSameWay)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).send(ArmMode::OnFullFill);
    desk.buyInPart(4.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 4@100 maker"}));
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 9"}));
    EXPECT_EQ(desk.state(), "canceled");
    desk.at(120).buyInPart(6.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker",
                                  "REJECTED 9 late_cancel_after_fill"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelBeforeTheExits, TheIdsOfTheExitsAreFreeAtTheCall)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 9"}));
    desk.rest(desk.exitLimit(TARGET, 1.0, 115.0));
    desk.rest(desk.exitLimit(STOP, 1.0, 116.0));
    // The entry is still there.
    expectIdTaken(desk);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 9"}));
    EXPECT_EQ(desk.state(), "canceled");
    EXPECT_EQ(desk.leftOf(TARGET), 1.0);
    EXPECT_EQ(desk.leftOf(STOP), 1.0); });
}

TEST(BracketCancelBeforeTheExits,
     AnEntryHeldByAnOutageIsCancelledWithoutExits)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.exec.setVenueAvailability(&desk.venue);
    desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown,
                                OnOutage::HOLD);
    desk.exec.setBracketChildArmMode(mode);
    desk.at(90).quietBook();
    desk.at(110).exec.submitBracket(desk.bracket);
    desk.at(120).cancel();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(desk.state(), "canceled");
    desk.at(200).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 9", "ACCEPTED 9", "CANCELED 9"}));
    expectOver(desk, "canceled", 0.0); });
}

// Cancels refused over the rate limit, and calls that repeat.

TEST(BracketCancelInFlight, AnExitWhoseCancelWasRefusedWorksOnTiedToTheOther)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.exec.setRateLimitPolicy(budget(1));
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(),
              (Trail{"PENDING_CANCEL 10", "REJECTED_RATE_LIMIT 11"}));
    EXPECT_EQ(desk.state(), "canceled");

    desk.at(120).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10"}));
    EXPECT_EQ(desk.leftOf(STOP), 6.0);
    EXPECT_EQ(desk.state(), "canceled");
    expectIdTaken(desk);

    desk.at(300).fall();
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker"}));
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, ExitsWhoseCancelsWereAllRefusedStayABracket)
{
  for (const int64_t latency : {0, 50})
  {
    SCOPED_TRACE("cancel latency " + std::to_string(latency));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      desk.exec.setCancelAckLatency(latency, 0);
      desk.exec.setRateLimitPolicy(budget(1));
      desk.exec.cancelOrder(77);
      desk.at(100).cancel();
      EXPECT_EQ(desk.take(),
                (Trail{"REJECTED_RATE_LIMIT 10", "REJECTED_RATE_LIMIT 11"}));
      EXPECT_EQ(desk.state(), "canceled");

      desk.at(200).sellAtTarget(4.0);
      EXPECT_EQ(desk.take(),
                (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
      desk.sellAtTarget(6.0);
      EXPECT_EQ(desk.take(), (Trail{"FILLED 10 6@110 maker", "CANCELED 11"}));
      expectOver(desk, "tp_filled", 0.0); });
  }
}

TEST(BracketCancelInFlight, AnEntryWhoseCancelWasRefusedBuysOnWithoutExits)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    slowCancels(desk);
    desk.exec.cancelOrder(TARGET);
    desk.exec.cancelOrder(STOP);
    desk.exec.setRateLimitPolicy(budget(1));
    desk.exec.cancelOrder(77);
    desk.take();
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(),
              (Trail{"REJECTED_RATE_LIMIT 9", "REJECTED_RATE_LIMIT 10",
                     "REJECTED_RATE_LIMIT 11"}));
    desk.at(140).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectIdTaken(desk);

    desk.at(200).buyInPart(2.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 2@100 maker"}));
    EXPECT_EQ(desk.state(), "canceled");
    desk.at(210).buyInPart(4.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 4@100 maker"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, ALegWhoseCancelWasRefusedIsCancelledByItsOwnId)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.exec.setRateLimitPolicy(budget(1));
    desk.at(100).cancel();
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "REJECTED_RATE_LIMIT 11",
                                  "CANCELED 10"}));

    desk.exec.setRateLimitPolicy(budget(5));
    desk.at(200).cancel();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(spent(desk), 0u);
    EXPECT_EQ(desk.leftOf(STOP), 10.0);

    desk.exec.cancelOrder(STOP);
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 11"}));
    expectIdTaken(desk);
    desk.at(250).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 11"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, ASecondCancelDoesNothing)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    slowCancels(desk);
    desk.exec.setRateLimitPolicy(budget(10));
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 9", "PENDING_CANCEL 10",
                                  "PENDING_CANCEL 11"}));
    desk.cancel();
    desk.at(130).cancel();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(spent(desk), 3u);
    desk.at(150).quietBook();
    EXPECT_EQ(sorted(desk.take()),
              (Trail{"CANCELED 10", "CANCELED 11", "CANCELED 9"}));
    desk.cancel();
    EXPECT_EQ(spent(desk), 3u);
    expectOver(desk, "canceled", 4.0); });
}

TEST(BracketCancelInFlight, CancellingOnEveryEventAsksForEveryLegOnce)
{
  for (const uint32_t tokens : {100u, 2u, 1u})
  {
    SCOPED_TRACE(std::to_string(tokens) + " requests allowed");
    forEitherBracket(kWholeTrades, [&](Desk& desk)
                     {
      desk.at(90).enterInPart();
      slowCancels(desk);
      desk.exec.setRateLimitPolicy(budget(tokens));
      int calls = 0;
      desk.strategy = [&](const OrderEvent &) {
        if (++calls < 50) {
          desk.cancel();
        }
      };
      desk.at(100).cancel();
      EXPECT_EQ(
          desk.take(),
          (Trail{"PENDING_CANCEL 9",
                 tokens > 1 ? "PENDING_CANCEL 10" : "REJECTED_RATE_LIMIT 10",
                 tokens > 2 ? "PENDING_CANCEL 11" : "REJECTED_RATE_LIMIT 11"}));
      EXPECT_EQ(calls, 3);
      EXPECT_EQ(spent(desk), std::min(tokens, 3u));
      desk.at(150).quietBook();
      EXPECT_EQ(desk.take().size(), std::min(tokens, 3u));
      EXPECT_EQ(desk.state(), "canceled"); });
  }
}

// Cancels that an outage holds back.

TEST(BracketCancelInFlight, TheTieLivesUntilAnOutageLetsTheCancelsThrough)
{
  for (const int64_t latency : {0, 50})
  {
    SCOPED_TRACE("cancel latency " + std::to_string(latency));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.exec.setVenueAvailability(&desk.venue);
      desk.venue.scheduleOutageEx(100, 100, OutageType::CancelOnlyDown,
                                  OnOutage::HOLD);
      desk.at(90).enter(mode);
      desk.exec.setCancelAckLatency(latency, 0);
      desk.at(110).cancel();
      EXPECT_EQ(desk.take(), kNothing);
      EXPECT_EQ(desk.state(), "canceled");
      desk.cancel();

      desk.at(120).sellAtTarget(4.0);
      EXPECT_EQ(desk.take(),
                (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
      desk.at(200).quietBook();
      if (latency > 0) {
        EXPECT_EQ(desk.take(),
                  (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
        desk.at(220).sellAtTarget(1.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 1@110 maker",
                                      "REPLACED 11->11"}));
        desk.at(250).quietBook();
      }
      EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
      expectOver(desk, "canceled", latency > 0 ? 5.0 : 6.0); });
  }
}

TEST(BracketCancelInFlight, AHeldCancelOfABracketThatHasEndedTellsNothing)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.exec.setVenueAvailability(&desk.venue);
    desk.venue.scheduleOutageEx(100, 100, OutageType::CancelOnlyDown,
                                OnOutage::HOLD);
    desk.at(90).enter(mode);
    desk.at(110).cancel();
    desk.at(120).sellAtTarget(10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 10@110 maker", "CANCELED 11"}));
    EXPECT_EQ(desk.state(), "tp_filled");
    desk.at(200).quietBook();
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight, AHeldCancelDoesNotReachTheNextBracket)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.exec.setVenueAvailability(&desk.venue);
    desk.venue.scheduleOutageEx(100, 100, OutageType::CancelOnlyDown,
                                OnOutage::HOLD);
    desk.at(90).enter(mode);
    desk.at(110).cancel();
    desk.at(120).sellAtTarget(10.0);
    desk.take();
    desk.at(130).send(mode);
    desk.at(140).print(99.5, 10.0);
    desk.at(200).quietBook();
    EXPECT_EQ(
        without(desk.take(), {"SUBMITTED", "ACCEPTED", "PENDING_TRIGGER"}),
        (Trail{"FILLED 9 10@100 maker"}));
    EXPECT_EQ(desk.leftOf(TARGET), 10.0);
    EXPECT_EQ(desk.leftOf(STOP), 10.0);
    EXPECT_EQ(desk.state(), "entry_filled"); });
}

// Exits that are not at the venue yet, or under another id.

TEST(BracketCancelInFlight, ExitsOnTheirWayAreTiedWhenTheyArrive)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    desk.exec.setSubmitAckLatency(30, 0);
    slowCancels(desk);
    desk.at(100).print(99.5, 10.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 9 10@100 maker", "SUBMITTED 10", "SUBMITTED 11"}));
    desk.at(110).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));

    desk.at(130).quietBook();
    EXPECT_EQ(desk.take(),
              (Trail{"ACCEPTED 10", "ACCEPTED 11", "PENDING_TRIGGER 11"}));
    desk.at(140).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
    desk.at(150).fall();
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker",
                     "REJECTED 11 late_cancel_after_fill", "CANCELED 10"}));
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, AnExitThatClosesThePositionTakesTheOneOnItsWay)
{
  // There is no cancel latency: a cancel arrives behind the order it is about.
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    desk.onFirst(Status::ACCEPTED, TARGET,
                 [&] { desk.exec.setSubmitAckLatency(50, 0); });
    desk.at(100).print(99.5, 10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker", "SUBMITTED 10",
                                  "ACCEPTED 10", "SUBMITTED 11"}));
    desk.exec.setRateLimitPolicy(budget(1));
    desk.exec.cancelOrder(77);
    desk.at(110).cancel();
    EXPECT_EQ(desk.take(),
              (Trail{"REJECTED_RATE_LIMIT 10", "REJECTED_RATE_LIMIT 11"}));
    desk.at(120).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker"}));
    EXPECT_EQ(desk.leftOf(STOP), 6.0);
    desk.at(130).sellAtTarget(6.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 6@110 maker", "CANCELED 11"}));
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight,
     ExitsThatTradeOnArrivalAreTiedWithoutACancelLatency)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    desk.exec.setSubmitAckLatency(50, 0);
    desk.at(100).print(99.5, 10.0);
    desk.take();
    desk.at(110).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
    EXPECT_EQ(desk.state(), "canceled");

    // The bid is at the target when the exits get there.
    desk.at(140).levels({{111.0, 50.0}}, {{112.0, 50.0}});
    desk.at(150).levels({{111.0, 50.0}}, {{112.0, 50.0}});
    EXPECT_EQ(desk.take(),
              (Trail{"ACCEPTED 10", "FILLED 10 10@111 taker",
                     "REJECTED 10 late_cancel_after_fill", "CANCELED 11"}));
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight, ExitsHeldByAnOutageAreTiedWhenTheyAreSent)
{
  for (const bool atTheTarget : {false, true})
  {
    SCOPED_TRACE(atTheTarget ? "the target trades on arrival"
                             : "nothing trades");
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.exec.setVenueAvailability(&desk.venue);
      desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown,
                                  OnOutage::HOLD);
      desk.at(90).send(mode);
      desk.at(110).print(99.5, 10.0);
      EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker"}));
      slowCancels(desk);
      desk.at(120).cancel();
      EXPECT_EQ(desk.take(), kNothing);
      EXPECT_EQ(desk.state(), "canceled");
      expectIdTaken(desk);

      if (atTheTarget) {
        desk.at(200).levels({{111.0, 50.0}}, {{112.0, 50.0}});
        EXPECT_EQ(desk.take(),
                  (Trail{"SUBMITTED 10", "ACCEPTED 10",
                         "FILLED 10 10@111 taker", "CANCELED 11"}));
        expectOver(desk, "tp_filled", 0.0);
        return;
      }
      desk.at(200).quietBook();
      EXPECT_EQ(
          without(desk.take(), {"SUBMITTED", "ACCEPTED", "PENDING_TRIGGER"}),
          (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
      desk.at(210).sellAtTarget(4.0);
      EXPECT_EQ(desk.take(),
                (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
      desk.at(250).quietBook();
      EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
      expectOver(desk, "canceled", 6.0); });
  }
}

TEST(BracketCancelInFlight, AnExitHeldByAnOutageIsSentWithWhatIsLeft)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    const BracketOrder plain = desk.bracket;
    desk.bracket.takeProfit.price = desk.price(114.0);
    desk.bracket.stop = {desk.exitSide(), OrderType::LIMIT, desk.price(112.0),
                         Price{}, Quantity::fromDouble(10.0)};
    desk.exec.setVenueAvailability(&desk.venue);
    desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown,
                                OnOutage::HOLD);
    desk.at(90).send(mode);
    desk.at(110).print(99.5, 10.0);
    slowCancels(desk);
    desk.at(120).cancel();
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker"}));

    desk.at(200).levels({{115.0, 4.0}, {113.0, 50.0}}, {{116.0, 50.0}});
    EXPECT_EQ(desk.take(),
              (Trail{"SUBMITTED 10", "ACCEPTED 10",
                     "PARTIALLY_FILLED 10 4@115 taker", "SUBMITTED 11",
                     "ACCEPTED 11", "FILLED 11 6@113 taker", "CANCELED 10"}));
    desk.bracket = plain;
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, AReplacementHeldByAnOutageIsSentWithWhatIsLeft)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.exec.setVenueAvailability(&desk.venue);
    desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown,
                                OnOutage::HOLD);
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.at(180).exec.replaceOrder(STOP, desk.exitStop(21, 10.0, 92.0));
    desk.cancel();
    desk.take();
    desk.at(190).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
    desk.at(200).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"REPLACED 11->21"}));
    EXPECT_EQ(desk.leftOf(21), 6.0);
    desk.at(210).print(92.0, 1.0);
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 21", "FILLED 21 6@92 taker",
                     "REJECTED 21 late_cancel_after_fill", "CANCELED 10"}));
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, ExitsHeldForTheNextBarAreGoneAtOnce)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    slowCancels(desk);
    desk.at(100).inBarCallback([&] { desk.print(99.5, 10.0); });
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker"}));
    EXPECT_EQ(desk.leftOf(TARGET), 10.0);
    desk.cancel();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, ExitsAreFollowedUnderTheIdsTheyHave)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.exec.replaceOrder(TARGET, desk.exitLimit(20, 10.0, 109.0));
    desk.exec.replaceOrder(STOP, desk.exitStop(21, 10.0, 92.0));
    desk.take();
    slowCancels(desk);
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 20", "PENDING_CANCEL 21"}));
    expectIdTaken(desk);

    desk.at(110).lift(109.0, 4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 20 4@109 maker", "REPLACED 21->21"}));
    EXPECT_EQ(desk.leftOf(21), 6.0);
    desk.at(120).print(92.0, 1.0);
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 21", "FILLED 21 6@92 taker",
                     "REJECTED 21 late_cancel_after_fill", "CANCELED 20"}));
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, AReplacementOnItsWayKeepsTheTieAndTheCancel)
{
  for (const bool closes : {false, true})
  {
    for (const bool cancelFirst : {false, true})
    {
      SCOPED_TRACE(
          std::string(closes ? "the stop closes" : "the cancels arrive") +
          (cancelFirst ? ", replaced after the cancel"
                       : ", replaced before the cancel"));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        desk.at(90).enter(mode);
        desk.exec.setReplaceAckLatency(30, 0);
        slowCancels(desk);
        desk.at(100);
        const auto replace = [&] {
          desk.exec.replaceOrder(STOP, desk.exitStop(21, 10.0, 92.0));
        };
        cancelFirst ? desk.cancel() : replace();
        cancelFirst ? replace() : desk.cancel();
        EXPECT_EQ(sorted(desk.take()),
                  (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11",
                         "REPLACE_SUBMITTED 11->21"}));

        desk.at(110).sellAtTarget(4.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker",
                                      "REPLACED 11->11"}));
        desk.at(130).quietBook();
        EXPECT_EQ(desk.take(),
                  (Trail{"REPLACE_ACCEPTED 11->21", "REPLACED 11->21"}));
        EXPECT_EQ(desk.leftOf(21), 6.0);
        expectIdTaken(desk);
        desk.sellAtTarget(1.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 1@110 maker",
                                      "REPLACED 21->21"}));
        EXPECT_EQ(desk.leftOf(21), 5.0);
        if (closes) {
          desk.at(140).print(92.0, 1.0);
          EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 21", "FILLED 21 5@92 taker",
                                        "REJECTED 21 late_cancel_after_fill",
                                        "CANCELED 10"}));
          expectOver(desk, "stop_filled", 0.0);
          return;
        }
        desk.at(150).quietBook();
        EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 10", "CANCELED 21"}));
        expectOver(desk, "canceled", 5.0); });
    }
  }
}

TEST(BracketCancelInFlight, AReplacementOnItsWayDoesNotGrowWithTheEntry)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.exec.setReplaceAckLatency(30, 0);
    slowCancels(desk);
    desk.at(100).exec.replaceOrder(TARGET, desk.exitLimit(20, 4.0, 109.0));
    desk.cancel();
    desk.take();
    desk.at(110).buyInPart(6.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker",
                                  "REJECTED 9 late_cancel_after_fill"}));
    desk.at(130).quietBook();
    EXPECT_EQ(desk.take(),
              (Trail{"REPLACE_ACCEPTED 10->20", "REPLACED 10->20"}));
    EXPECT_EQ(desk.leftOf(20), 4.0);
    EXPECT_EQ(desk.leftOf(STOP), 4.0);
    desk.at(150).quietBook();
    EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 11", "CANCELED 20"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight,
     AnExitRenamedWhileTheOtherIsAskedForIsCancelledToo)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.onFirst(Status::PENDING_CANCEL, TARGET, [&] {
      desk.exec.replaceOrder(STOP, desk.exitStop(21, 10.0, 90.0));
    });
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "REPLACED 11->21",
                                  "PENDING_CANCEL 21"}));
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 21"}));
    expectOver(desk, "canceled", 10.0); });
}

// The strategy cancels the bracket from one of its events.

TEST(BracketCancelInFlight, FromTheFillOfTheEntryNothingIsArmed)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    slowCancels(desk);
    desk.onFirst(Status::FILLED, ENTRY, [&] { desk.cancel(); });
    desk.at(100).print(99.5, 10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, FromTheFirstPartOfTheEntryNothingIsArmed)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    slowCancels(desk);
    desk.onFirst(Status::PARTIALLY_FILLED, ENTRY, [&] { desk.cancel(); });
    desk.at(100).buyInPart(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 9 4@100 maker", "PENDING_CANCEL 9"}));
    desk.at(120).buyInPart(3.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 3@100 maker"}));
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 9"}));
    expectOver(desk, "canceled", 7.0); });
}

TEST(BracketCancelInFlight, FromAFurtherPartOfTheEntryTheExitsStayAsTheyAre)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    slowCancels(desk);
    desk.onFirst(Status::PARTIALLY_FILLED, ENTRY, [&] { desk.cancel(); });
    desk.at(100).buyInPart(3.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 9 3@100 maker", "PENDING_CANCEL 9",
                     "PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
    EXPECT_EQ(desk.leftOf(TARGET), 4.0);
    EXPECT_EQ(desk.leftOf(STOP), 4.0);

    desk.at(120).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 10 4@110 maker",
                     "REJECTED 10 late_cancel_after_fill", "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(STOP), 3.0);
    desk.at(150).quietBook();
    EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 11", "CANCELED 9"}));
    expectOver(desk, "canceled", 3.0); });
}

TEST(BracketCancelInFlight, TheStatusCountsTheFillTheBracketIsCancelledFrom)
{
  for (const int64_t latency : {0, 50})
  {
    for (const bool withExits : {false, true})
    {
      SCOPED_TRACE("cancel latency " + std::to_string(latency) +
                   (withExits ? "" : ", the exits are gone"));
      forEitherBracket(kWholeTrades, [&](Desk& desk)
                       {
        desk.at(90).enterInPart();
        if (!withExits) {
          desk.exec.cancelOrder(TARGET);
          desk.exec.cancelOrder(STOP);
        }
        desk.exec.setCancelAckLatency(latency, 0);
        desk.onFirst(Status::FILLED, ENTRY, [&] { desk.cancel(); });
        desk.at(100).buyInPart(6.0);
        EXPECT_EQ(desk.exec.bracketStatus(BRACKET).entryFilled,
                  Quantity::fromDouble(10.0));
        desk.at(150).quietBook();
        desk.take();
        expectOver(desk, "canceled", 10.0); });
    }
  }
}

TEST(BracketCancelInFlight, FromTheFirstExitTheSecondIsNotSent)
{
  for (const Status event : {Status::SUBMITTED, Status::ACCEPTED})
  {
    SCOPED_TRACE(event == Status::SUBMITTED ? "submitted" : "accepted");
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).send(mode);
      slowCancels(desk);
      desk.onFirst(event, TARGET, [&] { desk.cancel(); });
      desk.at(100).print(99.5, 10.0);
      EXPECT_EQ(sorted(desk.take()),
                (Trail{"ACCEPTED 10", "CANCELED 11", "FILLED 9 10@100 maker",
                       "PENDING_CANCEL 10", "SUBMITTED 10"}));
      EXPECT_EQ(desk.state(), "canceled");
      EXPECT_EQ(desk.leftOf(TARGET), 10.0);
      desk.at(120).sellAtTarget(4.0);
      EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker"}));
      expectIdTaken(desk);
      desk.at(130).sellAtTarget(6.0);
      EXPECT_EQ(desk.take(), (Trail{"FILLED 10 6@110 maker",
                                    "REJECTED 10 late_cancel_after_fill"}));
      expectOver(desk, "tp_filled", 0.0); });
  }
}

TEST(BracketCancelInFlight,
     FromTheFirstExitAStopThatWasRenamedIsNotSentEither)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).send(ArmMode::OnPartialFill);
    slowCancels(desk);
    desk.strategy = [&](const OrderEvent &ev) {
      if (ev.status == Status::ACCEPTED && ev.order.id == TARGET) {
        desk.cancel();
      }
      if (ev.status == Status::PENDING_CANCEL && ev.order.id == ENTRY) {
        desk.exec.replaceOrder(STOP, desk.exitStop(21, 4.0, 90.0));
      }
    };
    desk.at(100).buyInPart(4.0);
    EXPECT_EQ(sorted(desk.take()),
              (Trail{"ACCEPTED 10", "CANCELED 21",
                     "PARTIALLY_FILLED 9 4@100 maker", "PENDING_CANCEL 10",
                     "PENDING_CANCEL 9", "REPLACED 11->21", "SUBMITTED 10"}));
    desk.at(150).quietBook();
    EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 10", "CANCELED 9"}));
    expectOver(desk, "canceled", 4.0); });
}

TEST(BracketCancelInFlight, FromAPartOfAnExitTheOtherIsStillCut)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.onFirst(Status::PARTIALLY_FILLED, TARGET, [&] { desk.cancel(); });
    desk.at(100).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "PENDING_CANCEL 10",
                     "PENDING_CANCEL 11", "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(STOP), 6.0);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 6.0); });
}

TEST(BracketCancelInFlight, FromTheFullFillOfAnExitTheBracketEndsAsFilled)
{
  for (const bool byStop : {false, true})
  {
    SCOPED_TRACE(byStop ? "stop" : "target");
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      slowCancels(desk);
      desk.onFirst(Status::FILLED, byStop ? STOP : TARGET,
                   [&] { desk.cancel(); });
      desk.at(100);
      byStop ? desk.fall() : desk.sellAtTarget(10.0);
      EXPECT_EQ(desk.take(),
                byStop ? (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker",
                                "PENDING_CANCEL 10", "CANCELED 10"})
                       : (Trail{"FILLED 10 10@110 maker", "PENDING_CANCEL 11",
                                "CANCELED 11"}));
      expectOver(desk, byStop ? "stop_filled" : "tp_filled", 0.0); });
  }
}

TEST(BracketCancelInFlight, FromTheFullFillOfAnExitItIsNotAskedForAnyMore)
{
  // The exit has a cancel of its own on its way, which is told after the fill.
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.at(100).exec.cancelOrder(TARGET);
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10"}));
    // Enough for the stop alone.
    desk.exec.setRateLimitPolicy(budget(1));
    desk.onFirst(Status::FILLED, TARGET, [&] { desk.cancel(); });
    desk.at(120).sellAtTarget(10.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 10 10@110 maker", "PENDING_CANCEL 11",
                     "REJECTED 10 late_cancel_after_fill", "CANCELED 11"}));
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight,
     FromTheFullFillOfTheOnlyExitTheBracketEndsAsFilled)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.exec.cancelOrder(STOP);
    desk.take();
    slowCancels(desk);
    desk.onFirst(Status::FILLED, TARGET, [&] { desk.cancel(); });
    desk.at(100).sellAtTarget(10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 10@110 maker"}));
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketCancelInFlight, FromTheCutOfAnExitBothAreAskedFor)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.onFirst(Status::REPLACED, STOP, [&] { desk.cancel(); });
    desk.at(100).sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11",
                     "PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
    desk.at(120).fall();
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker",
                     "REJECTED 11 late_cancel_after_fill", "CANCELED 10"}));
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, FromTheGrowthOfOneExitTheOtherDoesNotGrow)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    slowCancels(desk);
    desk.onFirst(Status::REPLACED, TARGET, [&] { desk.cancel(); });
    desk.at(100).buyInPart(6.0);
    EXPECT_EQ(sorted(desk.take()),
              (Trail{"FILLED 9 6@100 maker", "PENDING_CANCEL 10",
                     "PENDING_CANCEL 11", "REPLACED 10->10"}));
    EXPECT_EQ(desk.leftOf(TARGET), 10.0);
    EXPECT_EQ(desk.leftOf(STOP), 4.0);

    desk.at(120).sellAtTarget(8.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 8@110 maker", "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(STOP), 2.0);
    desk.at(150).quietBook();
    EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 2.0); });
}

TEST(BracketCancelInFlight, FromTheTriggerOfTheStopItStillClosesThePosition)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    slowCancels(desk);
    desk.onFirst(Status::TRIGGERED, STOP, [&] { desk.cancel(); });
    desk.at(100).fall();
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "PENDING_CANCEL 10",
                                  "FILLED 11 10@90 taker", "CANCELED 10"}));
    expectOver(desk, "stop_filled", 0.0); });
}

TEST(BracketCancelInFlight, FromTheCancelOfOneExitTheOtherIsAskedFor)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.onFirst(Status::CANCELED, TARGET, [&] { desk.cancel(); });
    desk.exec.setCancelAckLatency(10, 0);
    desk.at(100).exec.cancelOrder(TARGET);
    desk.at(110).quietBook();
    EXPECT_EQ(desk.take(),
              (Trail{"PENDING_CANCEL 10", "CANCELED 10", "PENDING_CANCEL 11"}));
    EXPECT_EQ(desk.state(), "canceled");
    expectIdTaken(desk);
    desk.at(120).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 11"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelInFlight, FromTheCancelOfTheLastLegTheIdCanBeSubmittedAgain)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    // Refused while the stop is there, taken when it is gone.
    desk.strategy = [&](const OrderEvent &ev) {
      if (ev.status == Status::CANCELED) {
        desk.exec.submitBracket(desk.bracket);
      }
    };
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(),
              (Trail{"CANCELED 10", "REJECTED 9 duplicate_order_id",
                     "CANCELED 11", "SUBMITTED 9", "ACCEPTED 9"}));
    EXPECT_EQ(desk.state(), "pending_entry");
    desk.strategy = nullptr;
    desk.at(160).print(99.5, 10.0);
    desk.take();
    desk.sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
    desk.fall();
    EXPECT_EQ(desk.take(),
              (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker", "CANCELED 10"}));
    expectOver(desk, "stop_filled", 10.0); });
}

TEST(BracketCancelInFlight,
     AnExceptionFromTheLastFillOfTheEntryLeavesNoBracket)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.exec.cancelOrder(TARGET);
    desk.exec.cancelOrder(STOP);
    slowCancels(desk);
    desk.at(100).cancel();
    desk.take();
    desk.onFirst(Status::FILLED, ENTRY,
                 [] { throw std::runtime_error("strategy"); });
    EXPECT_THROW(desk.at(120).buyInPart(6.0), std::runtime_error);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker"}));
    expectOver(desk, "canceled", 10.0); });
}

// Without a cancel latency.

TEST(BracketCancelWithoutLatency, EveryLegIsGoneAtTheCall)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.sellAtTarget(4.0);
    desk.take();
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 6.0); });
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 9", "CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 4.0); });
}

TEST(BracketCancelWithoutLatency, ABracketWhoseExitsAreGoneIsOverAtTheCall)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.exec.cancelOrder(TARGET);
    desk.exec.cancelOrder(STOP);
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    EXPECT_EQ(desk.state(), "entry_filled");
    desk.at(100).cancel();
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelWithoutLatency, FromAnEventOfTheEntry)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    desk.onFirst(Status::FILLED, ENTRY, [&] { desk.cancel(); });
    desk.at(100).print(99.5, 10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 9 10@100 maker"}));
    expectOver(desk, "canceled", 10.0); });
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    desk.onFirst(Status::PARTIALLY_FILLED, ENTRY, [&] { desk.cancel(); });
    desk.at(100).buyInPart(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 9 4@100 maker", "CANCELED 9"}));
    expectOver(desk, "canceled", 4.0); });
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.onFirst(Status::PARTIALLY_FILLED, ENTRY, [&] { desk.cancel(); });
    desk.at(100).buyInPart(3.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 3@100 maker",
                                  "CANCELED 9", "CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 7.0); });
}

TEST(BracketCancelWithoutLatency, WhileTheExitsAreSent)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    desk.onFirst(Status::ACCEPTED, TARGET, [&] { desk.cancel(); });
    desk.at(100).print(99.5, 10.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 9 10@100 maker", "SUBMITTED 10", "ACCEPTED 10",
                     "CANCELED 11", "CANCELED 10"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelWithoutLatency, FromAnEventOfAnExit)
{
  struct Case
  {
    const char* name;
    Status status;
    OrderId id;
    Trail trail;
  };
  const Case cases[] = {
      {"part of the target",
       Status::PARTIALLY_FILLED,
       TARGET,
       {"PARTIALLY_FILLED 10 4@110 maker", "CANCELED 10", "CANCELED 11"}},
      {"cut of the stop",
       Status::REPLACED,
       STOP,
       {"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11", "CANCELED 10",
        "CANCELED 11"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      desk.onFirst(c.status, c.id, [&] { desk.cancel(); });
      desk.at(100).sellAtTarget(4.0);
      EXPECT_EQ(desk.take(), c.trail);
      expectOver(desk, "canceled", 6.0); });
  }
}

TEST(BracketCancelWithoutLatency, FromTheFullFillOfAnExitTheEventsAreTheSame)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.onFirst(Status::FILLED, TARGET, [&] { desk.cancel(); });
    desk.at(100).sellAtTarget(10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 10@110 maker", "CANCELED 11"}));
    expectOver(desk, desk.state(), 0.0); });
}

TEST(BracketCancelWithoutLatency, FromTheCancelOfAnExit)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).enter(mode);
    desk.onFirst(Status::CANCELED, TARGET, [&] { desk.cancel(); });
    desk.at(100).exec.cancelOrder(TARGET);
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    expectOver(desk, "canceled", 10.0); });
}

TEST(BracketCancelWithoutLatency,
     FromTheCancelOfTheLastLegTheIdCanBeSubmittedAgain)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.onFirst(Status::CANCELED, STOP,
                 [&] { desk.exec.submitBracket(desk.bracket); });
    desk.at(100).cancel();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 9", "CANCELED 10", "CANCELED 11",
                                  "SUBMITTED 9", "ACCEPTED 9"}));
    EXPECT_EQ(desk.state(), "pending_entry");
    desk.at(110).buyInPart(4.0);
    desk.take();
    desk.at(120).sellAtTarget(1.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 1@110 maker", "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(STOP), 3.0);
    EXPECT_EQ(desk.state(), "entry_filled"); });
}

// The one state that depends on more than the events.
TEST(BracketCancelInFlight,
     WithoutLatencyFromTheFullFillOfAnExitTheBracketEndsAsFilled)
{
  for (const bool byStop : {false, true})
  {
    SCOPED_TRACE(byStop ? "stop" : "target");
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      desk.onFirst(Status::FILLED, byStop ? STOP : TARGET,
                   [&] { desk.cancel(); });
      desk.at(100);
      byStop ? desk.fall() : desk.sellAtTarget(10.0);
      EXPECT_EQ(desk.take(),
                byStop ? (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker",
                                "CANCELED 10"})
                       : (Trail{"FILLED 10 10@110 maker", "CANCELED 11"}));
      expectOver(desk, byStop ? "stop_filled" : "tp_filled", 0.0); });
  }
}

// Other requests while the cancels are on their way.

TEST(BracketCancelInFlight, CancelAllOrdersEndsEveryLegOnce)
{
  for (const int64_t latency : {0, 10, 50})
  {
    SCOPED_TRACE("cancel latency " + std::to_string(latency));
    forEitherBracket(kWholeTrades, [&](Desk& desk)
                     {
      enterInPartAndCancel(desk);
      desk.exec.setCancelAckLatency(latency, 0);
      desk.at(110).exec.cancelAllOrders(SYM);
      desk.at(120).quietBook();
      desk.at(150).quietBook();
      EXPECT_EQ(sorted(without(desk.take(), {"PENDING_CANCEL"})),
                (Trail{"CANCELED 10", "CANCELED 11", "CANCELED 9"}));
      expectOver(desk, "canceled", 4.0); });
  }
}

TEST(BracketCancelInFlight, AnExitCancelledByItsOwnIdMeanwhileEndsOnce)
{
  for (const OrderId exit : {TARGET, STOP})
  {
    SCOPED_TRACE("exit " + std::to_string(exit));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      enterAndCancel(desk, mode);
      desk.at(110).exec.cancelOrder(exit);
      desk.exec.setCancelAckLatency(0, 0);
      desk.at(120).exec.cancelOrder(exit);
      EXPECT_EQ(without(desk.take(), {"PENDING_CANCEL"}),
                (Trail{"CANCELED " + std::to_string(exit)}));
      EXPECT_EQ(desk.state(), "canceled");
      desk.at(150).quietBook();
      EXPECT_EQ(desk.take(),
                (Trail{"CANCELED " + std::to_string(TARGET + STOP - exit)}));
      expectOver(desk, "canceled", 10.0); });
  }
}

TEST(BracketCancelInFlight, TheCancelOfABracketThatIsOverDoesNotReachTheNext)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.at(110).sellAtTarget(10.0);
    desk.take();
    desk.at(120).enter(mode);
    desk.at(150).quietBook();
    desk.at(200).quietBook();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(desk.state(), "entry_filled");
    desk.sellAtTarget(4.0);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"})); });
}

TEST(BracketCancelInFlight, ResetForgetsTheCancelToo)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    enterAndCancel(desk, mode);
    desk.exec.reset();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(desk.state(), "pending_entry");
    desk.exec.setCancelAckLatency(0, 0);
    expectRefusedAsANewOne(desk);
    slowCancels(desk);
    desk.at(110).enter(mode);
    desk.at(150).quietBook();
    EXPECT_EQ(desk.take(), kNothing);
    EXPECT_EQ(desk.leftOf(TARGET), 10.0);
    EXPECT_EQ(desk.leftOf(STOP), 10.0);
    desk.at(160).cancel();
    EXPECT_EQ(desk.take(), (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11"}));
    desk.at(210).quietBook();
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 10", "CANCELED 11"}));
    EXPECT_EQ(desk.state(), "canceled"); });
}

// One exit trades inside an event of the other. The other is in no book then,
// and it goes on with what is left open.

namespace
{
const Trail kLateCancelOfTarget{"REJECTED 10 late_cancel_after_fill"};
const Trail kLateCancelOfStop{"REJECTED 11 late_cancel_after_fill"};

Trail when(bool condition, Trail lines)
{
  return condition ? std::move(lines) : kNothing;
}

const char* cancelledOrNot(bool cancels)
{
  return cancels ? ", cancelled" : ", not cancelled";
}

// The cancels of the exits arrive at 600.
void cancelForLater(Desk& desk)
{
  desk.exec.setCancelAckLatency(500, 0);
  desk.cancel();
}

// The exits are two limits: `nearer` at 110, the other at 112.
void restBoth(Desk& desk, OrderId nearer)
{
  desk.restTheStop();
  desk.bracket.takeProfit.price = desk.price(nearer == TARGET ? 110.0 : 112.0);
  desk.bracket.stop.price = desk.price(nearer == STOP ? 110.0 : 112.0);
}

// Both ways round, with the cancels of the exits in flight and without.
void forEitherExit(const std::function<void(Desk&, OrderId filled, OrderId moved)>& test)
{
  for (const OrderId filled : {TARGET, STOP})
  {
    for (const bool cancels : {false, true})
    {
      SCOPED_TRACE("fills " + std::to_string(filled) + cancelledOrNot(cancels));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        restBoth(desk, filled);
        desk.at(90).enter(mode);
        if (cancels) {
          cancelForLater(desk);
          desk.take();
        }
        test(desk.at(100), filled, filled == TARGET ? STOP : TARGET); });
    }
  }
}

std::string endOf(OrderId filled) { return filled == TARGET ? "tp_filled" : "stop_filled"; }

// The events of the order since the last take(): the first shows `before`, all
// after it `after`.
void expectCut(const Desk& desk, OrderId id, double before, double after)
{
  std::vector<double> expected(desk.sizesOf(id).size(), after);
  ASSERT_GE(expected.size(), 2u);
  expected.front() = before;
  EXPECT_EQ(desk.sizesOf(id), expected);
}

// An event of an exit that is in no book while it is told. The other exit is a
// limit and live.
struct EventInHand
{
  const char* name;
  OrderId exit;
  Status status;
  std::function<void(Desk&)> prepare;
  std::function<void(Desk&)> raise;

  OrderId other() const { return exit == TARGET ? STOP : TARGET; }

  // Runs `action` inside the event, with a bid for `bidQty`.
  void play(Desk& desk, double bidQty, std::function<void()> action) const
  {
    desk.restTheStop();
    prepare(desk);
    desk.at(90);
    status == Status::SUBMITTED || status == Status::ACCEPTED ? desk.send(ArmMode::OnFullFill)
                                                              : desk.enter();
    desk.bidFor(bidQty);
    int raised = 0;
    desk.onFirst(status, exit, [&raised, action = std::move(action)]
                 {
      ++raised;
      action(); });
    raise(desk.at(100));
    EXPECT_EQ(raised, 1);
    desk.strategy = nullptr;
  }
};

std::vector<EventInHand> eventsInHand()
{
  const auto asItIs = [](Desk&) {};
  const auto stopOf = [](OrderType type)
  {
    return [type](Desk& desk)
    {
      desk.bracket.stop.type = type;
      desk.bracket.stop.triggerPrice = desk.price(90.0);
    };
  };
  const auto targetOf = [](OrderType type)
  {
    return [type](Desk& desk)
    {
      desk.bracket.takeProfit.type = type;
      desk.bracket.takeProfit.triggerPrice = desk.price(105.0);
    };
  };
  const auto buy = [](Desk& desk)
  { desk.print(99.5, 10.0); };
  const auto fall = [](Desk& desk)
  { desk.fall(); };
  const auto rise = [](Desk& desk)
  { desk.lift(105.0, 1.0); };
  const auto move = [](OrderId id, OrderId newId, int64_t latency)
  {
    return [=](Desk& desk)
    {
      desk.exec.setReplaceAckLatency(latency, 0);
      desk.exec.replaceOrder(id, desk.exitLimit(newId, 10.0, 113.0));
      desk.exec.setReplaceAckLatency(0, 0);
      desk.at(150).print(105.0, 1.0);
    };
  };
  return {
      {"submit of a limit stop", STOP, Status::SUBMITTED, asItIs, buy},
      {"submit of a stop market", STOP, Status::SUBMITTED, stopOf(OrderType::STOP_MARKET), buy},
      {"accept of a limit stop", STOP, Status::ACCEPTED, asItIs, buy},
      {"accept of a stop market", STOP, Status::ACCEPTED, stopOf(OrderType::STOP_MARKET), buy},
      {"trigger of a stop market", STOP, Status::TRIGGERED, stopOf(OrderType::STOP_MARKET), fall},
      {"trigger of a stop limit", STOP, Status::TRIGGERED, stopOf(OrderType::STOP_LIMIT), fall},
      {"trigger of a take profit market", TARGET, Status::TRIGGERED,
       targetOf(OrderType::TAKE_PROFIT_MARKET), rise},
      {"trigger of a take profit limit", TARGET, Status::TRIGGERED,
       targetOf(OrderType::TAKE_PROFIT_LIMIT), rise},
      {"replace of the target", TARGET, Status::REPLACED, asItIs, move(TARGET, TARGET, 0)},
      {"replace of the stop", STOP, Status::REPLACED, asItIs, move(STOP, STOP, 0)},
      {"accept of a replace of the target", TARGET, Status::REPLACE_ACCEPTED, asItIs,
       move(TARGET, TARGET, 30)},
      {"accept of a replace of the stop", STOP, Status::REPLACE_ACCEPTED, asItIs,
       move(STOP, STOP, 30)},
  };
}
}  // namespace

TEST(BracketExitInHand, AStopIsAcceptedWithWhatTheTargetLeavesInItsSubmit)
{
  for (const int64_t latency : {0, 50})
  {
    for (const bool cancels : {false, true})
    {
      SCOPED_TRACE("submit latency " + std::to_string(latency) + cancelledOrNot(cancels));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        desk.at(90).send(mode);
        desk.bidFor(4.0);
        desk.onFirst(Status::SUBMITTED, STOP, [&] {
          desk.moveToBid(TARGET, 10.0);
          EXPECT_EQ(desk.position(), 6.0);
          EXPECT_EQ(desk.leftOf(STOP), 6.0);
          desk.exec.setSubmitAckLatency(latency, 0);
          if (cancels) {
            cancelForLater(desk);
          }
        });
        desk.at(100).print(99.5, 10.0);
        desk.at(150).quietBook();
        expectCut(desk, STOP, 10.0, 6.0);
        EXPECT_EQ(without(desk.take(), {"PENDING_CANCEL"}),
                  (Trail{"FILLED 9 10@100 maker", "SUBMITTED 10", "ACCEPTED 10", "SUBMITTED 11",
                         "REPLACED 10->10", "PARTIALLY_FILLED 10 4@99.5 taker", "ACCEPTED 11",
                         "PENDING_TRIGGER 11"}));
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);
        EXPECT_EQ(desk.leftOf(STOP), 6.0);
        EXPECT_EQ(desk.state(), cancels ? "canceled" : "entry_filled");

        desk.at(160).fall();
        EXPECT_EQ(desk.take(), concat({{"TRIGGERED 11", "FILLED 11 6@90 taker"},
                                       when(cancels, kLateCancelOfStop),
                                       {"CANCELED 10"}}));
        expectOver(desk, "stop_filled", 0.0); });
    }
  }
}

TEST(BracketExitInHand, AStopWaitsWithWhatTheTargetLeavesInItsAccept)
{
  for (const int64_t latency : {0, 50})
  {
    for (const bool cancels : {false, true})
    {
      SCOPED_TRACE("submit latency " + std::to_string(latency) + cancelledOrNot(cancels));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        desk.at(90).send(mode);
        desk.exec.setSubmitAckLatency(latency, 0);
        desk.onFirst(Status::ACCEPTED, STOP, [&] {
          desk.moveToBid(TARGET, 10.0);
          EXPECT_EQ(desk.position(), 6.0);
          EXPECT_EQ(desk.leftOf(STOP), 6.0);
          if (cancels && latency == 0) {
            cancelForLater(desk);
          }
        });
        desk.bidFor(4.0);
        desk.at(100).print(99.5, 10.0);
        if (cancels && latency > 0) {
          desk.at(110);
          cancelForLater(desk);
        }
        desk.at(150).print(105.0, 1.0);
        EXPECT_EQ(desk.sizesOf(STOP, Status::PENDING_TRIGGER), std::vector{6.0});
        EXPECT_EQ(without(desk.take(), {"PENDING_CANCEL", "SUBMITTED"}),
                  (Trail{"FILLED 9 10@100 maker", "ACCEPTED 10", "ACCEPTED 11", "REPLACED 10->10",
                         "PARTIALLY_FILLED 10 4@99.5 taker", "PENDING_TRIGGER 11"}));
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);
        EXPECT_EQ(desk.leftOf(STOP), 6.0);

        desk.at(160).fall();
        EXPECT_EQ(desk.take(), concat({{"TRIGGERED 11", "FILLED 11 6@90 taker"},
                                       when(cancels, kLateCancelOfStop),
                                       {"CANCELED 10"}}));
        expectOver(desk, "stop_filled", 0.0); });
    }
  }
}

TEST(BracketExitInHand, ATargetThatArrivesAfterTheStopRestsWithWhatTheStopLeaves)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancelledOrNot(cancels));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.restTheStop();
      desk.at(90).send(mode);
      desk.bidFor(4.0);
      desk.on("SUBMITTED 10", [&] { desk.exec.setSubmitAckLatency(50, 0); });
      desk.on("SUBMITTED 11", [&] { desk.exec.setSubmitAckLatency(0, 0); });
      desk.on("ACCEPTED 10", [&] {
        desk.moveToBid(STOP, 10.0);
        EXPECT_EQ(desk.position(), 6.0);
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);
      });
      desk.at(100).print(99.5, 10.0);
      EXPECT_EQ(desk.trail(), (Trail{"FILLED 9 10@100 maker", "SUBMITTED 10", "SUBMITTED 11",
                                     "ACCEPTED 11"}));
      if (cancels) {
        desk.at(110);
        cancelForLater(desk);
      }
      desk.at(150).print(105.0, 1.0);
      desk.take();
      EXPECT_EQ(desk.leftOf(TARGET), 6.0);
      EXPECT_EQ(desk.leftOf(STOP), 6.0);

      // The rest of the stop is in the way at 99.5.
      desk.at(160).exec.replaceOrder(STOP, desk.exitLimit(STOP, 6.0, 112.0));
      desk.take();
      desk.sellAtTarget(10.0);
      EXPECT_EQ(desk.take(), concat({{"FILLED 10 6@110 maker"},
                                     when(cancels, kLateCancelOfTarget),
                                     {"CANCELED 11"}}));
      expectOverAndPlain(desk, "tp_filled", 0.0); });
  }
}

TEST(BracketExitInHand, AStopThatTriggersTradesWhatTheTargetLeaves)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancelledOrNot(cancels));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      desk.bidFor(4.0);
      if (cancels) {
        cancelForLater(desk);
        desk.take();
      }
      desk.onFirst(Status::TRIGGERED, STOP, [&] {
        desk.moveToBid(TARGET, 10.0);
        EXPECT_EQ(desk.position(), 6.0);
        EXPECT_EQ(desk.leftOf(STOP), 6.0);
      });
      desk.at(100).fall();
      expectCut(desk, STOP, 10.0, 6.0);
      EXPECT_EQ(desk.take(), concat({{"TRIGGERED 11", "REPLACED 10->10",
                                      "PARTIALLY_FILLED 10 4@99.5 taker", "FILLED 11 6@90 taker"},
                                     when(cancels, kLateCancelOfStop),
                                     {"CANCELED 10"}}));
      expectOver(desk, "stop_filled", 0.0); });
  }
}

TEST(BracketExitInHand, ATakeProfitThatTriggersTradesWhatTheStopLeaves)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancelledOrNot(cancels));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.restTheStop();
      desk.bracket.takeProfit = {desk.exitSide(), OrderType::TAKE_PROFIT_LIMIT, desk.price(110.0),
                                 desk.price(105.0), Quantity::fromDouble(10.0)};
      desk.at(90).enter(mode);
      desk.bidFor(4.0);
      if (cancels) {
        cancelForLater(desk);
        desk.take();
      }
      desk.onFirst(Status::TRIGGERED, TARGET, [&] {
        desk.moveToBid(STOP, 10.0);
        EXPECT_EQ(desk.position(), 6.0);
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);
      });
      desk.at(100).lift(105.0, 1.0);
      EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 10", "REPLACED 11->11",
                                    "PARTIALLY_FILLED 11 4@99.5 taker"}));
      EXPECT_EQ(desk.leftOf(TARGET), 6.0);
      EXPECT_EQ(desk.leftOf(STOP), 6.0);

      // It has 6 at 99.5 and is the first to be reached.
      desk.at(110).lift(112.0, 6.0);
      EXPECT_EQ(desk.take(), concat({{"FILLED 11 6@99.5 maker"},
                                     when(cancels, kLateCancelOfStop),
                                     {"CANCELED 10"}}));
      expectOverAndPlain(desk, "stop_filled", 0.0); });
  }
}

TEST(BracketExitInHand, AMovedExitRestsWithWhatTheOtherLeavesInTheEvent)
{
  for (const OrderId moved : {TARGET, STOP})
  {
    for (const OrderId newId : {moved, moved + 10})
    {
      for (const bool cancels : {false, true})
      {
        const std::string before = std::to_string(moved);
        const std::string after = std::to_string(newId);
        SCOPED_TRACE(before + "->" + after + cancelledOrNot(cancels));
        inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                    {
          const OrderId other = moved == TARGET ? STOP : TARGET;
          const std::string otherName = std::to_string(other);
          desk.restTheStop();
          desk.at(90).enter(mode);
          desk.bidFor(4.0);
          if (cancels) {
            cancelForLater(desk);
            desk.take();
          }
          desk.onFirst(Status::REPLACED, moved, [&] {
            desk.moveToBid(other, 10.0);
            EXPECT_EQ(desk.position(), 6.0);
            EXPECT_EQ(desk.leftOf(newId), 6.0);
          });
          desk.at(100).exec.replaceOrder(moved, desk.exitLimit(newId, 10.0, 109.0));
          // No event tells of the cut: the order had not come to rest.
          EXPECT_EQ(desk.take(),
                    (Trail{"REPLACED " + before + "->" + after,
                           "REPLACED " + otherName + "->" + otherName,
                           "PARTIALLY_FILLED " + otherName + " 4@99.5 taker"}));
          EXPECT_EQ(desk.leftOf(newId), 6.0);
          EXPECT_EQ(desk.leftOf(other), 6.0);

          desk.at(110).exec.replaceOrder(other, desk.exitLimit(other, 6.0, 112.0));
          desk.take();
          desk.lift(109.0, 10.0);
          EXPECT_EQ(desk.take(),
                    concat({{"FILLED " + after + " 6@109 maker"},
                            when(cancels, {"REJECTED " + after + " late_cancel_after_fill"}),
                            {"CANCELED " + otherName}}));
          expectOverAndPlain(desk, moved == TARGET ? "tp_filled" : "stop_filled", 0.0); });
      }
    }
  }
}

TEST(BracketExitInHand, AnAcceptedReplaceIsAppliedWithWhatTheOtherLeavesInTheEvent)
{
  for (const OrderId moved : {TARGET, STOP})
  {
    for (const OrderId newId : {moved, moved + 10})
    {
      for (const bool cancels : {false, true})
      {
        const std::string before = std::to_string(moved);
        const std::string change = before + "->" + std::to_string(newId);
        SCOPED_TRACE(change + cancelledOrNot(cancels));
        inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                    {
          const OrderId other = moved == TARGET ? STOP : TARGET;
          const std::string otherName = std::to_string(other);
          desk.restTheStop();
          desk.at(90).enter(mode);
          desk.bidFor(4.0);
          desk.exec.setReplaceAckLatency(50, 0);
          desk.at(100).exec.replaceOrder(moved, desk.exitLimit(newId, 10.0, 109.0));
          desk.exec.setReplaceAckLatency(0, 0);
          if (cancels) {
            cancelForLater(desk);
          }
          desk.take();
          desk.onFirst(Status::REPLACE_ACCEPTED, moved, [&] {
            desk.moveToBid(other, 10.0);
            EXPECT_EQ(desk.position(), 6.0);
          });
          desk.at(150).print(105.0, 1.0);
          expectCut(desk, moved, 10.0, 6.0);
          EXPECT_EQ(desk.take(),
                    (Trail{"REPLACE_ACCEPTED " + change,
                           "REPLACED " + otherName + "->" + otherName,
                           "PARTIALLY_FILLED " + otherName + " 4@99.5 taker",
                           "REPLACED " + before + "->" + before, "REPLACED " + change}));
          EXPECT_EQ(desk.leftOf(newId), 6.0);
          EXPECT_EQ(desk.leftOf(other), 6.0);

          desk.at(160).exec.replaceOrder(other, desk.exitLimit(other, 6.0, 112.0));
          desk.take();
          desk.lift(109.0, 10.0);
          const std::string after = std::to_string(newId);
          EXPECT_EQ(desk.take(),
                    concat({{"FILLED " + after + " 6@109 maker"},
                            when(cancels, {"REJECTED " + after + " late_cancel_after_fill"}),
                            {"CANCELED " + otherName}}));
          expectOverAndPlain(desk, moved == TARGET ? "tp_filled" : "stop_filled", 0.0); });
      }
    }
  }
}

TEST(BracketExitInHand, AnExitThatSoldAPartOnItsWayIsCutToTheRest)
{
  for (const Status event : {Status::REPLACE_ACCEPTED, Status::REPLACED})
  {
    SCOPED_TRACE(nameOf(event));
    forEitherExit([&](Desk& desk, OrderId moved, OrderId other)
                  {
      const std::string name = std::to_string(moved);
      desk.bidFor(4.0);
      desk.exec.setReplaceAckLatency(50, 0);
      desk.exec.replaceOrder(moved, desk.exitLimit(moved, 10.0, 109.0));
      desk.exec.setReplaceAckLatency(0, 0);
      desk.at(120).lift(110.0, 3.0);
      EXPECT_EQ(without(desk.take(), {"REPLACED", "REPLACE_SUBMITTED"}),
                (Trail{"PARTIALLY_FILLED " + name + " 3@110 maker"}));
      int raised = 0;
      desk.onFirst(event, moved, [&] {
        ++raised;
        desk.moveToBid(other, 7.0);
        EXPECT_EQ(desk.position(), 3.0);
      });
      desk.at(150).print(105.0, 1.0);
      ASSERT_EQ(raised, 1);
      EXPECT_EQ(desk.leftOf(moved), 3.0);
      EXPECT_EQ(desk.leftOf(other), 3.0);
      desk.at(160).exec.replaceOrder(other, desk.exitLimit(other, 3.0, 112.0));
      desk.take();
      desk.lift(109.0, 50.0);
      EXPECT_EQ(firstOf(desk.take()), "FILLED " + name + " 3@109 maker");
      expectOverAndPlain(desk, endOf(moved), 0.0); });
  }
}

TEST(BracketExitInHand, WhateverTheEventTheTwoSellWhatTheEntryBought)
{
  for (const EventInHand& event : eventsInHand())
  {
    for (const bool cancels : {false, true})
    {
      SCOPED_TRACE(std::string(event.name) + cancelledOrNot(cancels));
      forEitherBracket(kWholeTrades, [&](Desk& desk)
                       {
        event.play(desk, 4.0, [&] {
          desk.moveToBid(event.other(), 10.0);
          EXPECT_EQ(desk.position(), 6.0);
          EXPECT_EQ(desk.leftOf(event.other()), 6.0);
          if (cancels) {
            cancelForLater(desk);
          }
        });
        // A market order has traded already.
        if (desk.position() != 0.0) {
          EXPECT_EQ(desk.leftOf(event.exit), 6.0);
          EXPECT_EQ(desk.leftOf(event.other()), 6.0);
          desk.at(200).levels({{120.0, 100.0}}, {{121.0, 50.0}});
          desk.at(210).fall();
        }
        EXPECT_EQ(desk.position(), 0.0);
        EXPECT_FALSE(desk.listed(TARGET));
        EXPECT_FALSE(desk.listed(STOP));
        const std::string state = desk.state();
        EXPECT_TRUE(state == "tp_filled" || state == "stop_filled") << state;
        desk.take();
        expectOverAndPlain(desk, state, 0.0); });
    }
  }
}

TEST(BracketExitInHand, WhateverTheEventNothingTradesOnceTheOtherHasSoldAll)
{
  for (const EventInHand& event : eventsInHand())
  {
    for (const bool cancels : {false, true})
    {
      SCOPED_TRACE(std::string(event.name) + cancelledOrNot(cancels));
      forEitherBracket(kWholeTrades, [&](Desk& desk)
                       {
        event.play(desk, 50.0, [&] {
          if (cancels) {
            cancelForLater(desk);
          }
          desk.moveToBid(event.other(), 10.0);
          EXPECT_EQ(desk.position(), 0.0);
        });
        const std::string name = std::to_string(event.exit);
        const Trail trail = without(desk.trailOf(event.exit), {"REPLACE_REJECTED"});
        EXPECT_EQ(trail.back(), "CANCELED " + name) << ::testing::PrintToString(trail);
        EXPECT_EQ(std::ranges::count(trail, "CANCELED " + name), 1);
        EXPECT_EQ(desk.filled(event.exit), 0.0);
        desk.take();
        expectOverAndPlain(desk, event.exit == TARGET ? "stop_filled" : "tp_filled", 0.0); });
    }
  }
}

TEST(BracketExitInHand, AnIcebergLosesItsHiddenPartFirst)
{
  struct Cut
  {
    double sold;
    double hidden;
    double shown;
  };
  for (const Status event : {Status::REPLACED, Status::REPLACE_ACCEPTED})
  {
    for (const Cut& cut : {Cut{4.0, 4.0, 2.0}, Cut{8.0, 0.0, 2.0}, Cut{9.0, 0.0, 1.0}})
    {
      SCOPED_TRACE(std::string(event == Status::REPLACED ? "replaced" : "replace accepted") +
                   ", the other sells " + std::to_string(cut.sold));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        desk.restTheStop();
        desk.at(90).enter(mode);
        desk.bidFor(cut.sold);
        desk.exec.setReplaceAckLatency(event == Status::REPLACED ? 0 : 50, 0);
        desk.onFirst(event, TARGET, [&] {
          desk.exec.setReplaceAckLatency(0, 0);
          desk.moveToBid(STOP, 10.0);
          EXPECT_EQ(desk.position(), 10.0 - cut.sold);
        });
        Order sliced = iceberg(TARGET, desk.exitSide(), 10.0, 2.0, 0.0);
        sliced.price = desk.price(109.0);
        desk.at(100).exec.replaceOrder(TARGET, sliced);
        desk.at(150).print(105.0, 1.0);
        EXPECT_EQ(Quantity::fromRaw(desk.exec.icebergHiddenRemainingRaw(TARGET)).toDouble(),
                  cut.hidden);
        EXPECT_EQ(desk.leftOf(TARGET), cut.hidden + cut.shown);
        EXPECT_EQ(desk.leftOf(STOP), 10.0 - cut.sold);

        desk.at(160).exec.replaceOrder(STOP, desk.exitLimit(STOP, 10.0 - cut.sold, 112.0));
        desk.take();
        desk.lift(109.0, cut.shown);
        EXPECT_EQ(desk.filled(TARGET), cut.shown);
        desk.lift(109.0, 50.0);
        desk.at(170).lift(109.0, 50.0);
        desk.at(180).lift(109.0, 50.0);
        EXPECT_EQ(desk.filled(TARGET), 10.0 - cut.sold);
        EXPECT_EQ(desk.take().back(), "CANCELED 11");
        expectOverAndPlain(desk, "tp_filled", 0.0); });
    }
  }
}

TEST(BracketExitInHand, TheOtherCanTradeSeveralTimesInOneEvent)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancelledOrNot(cancels));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.restTheStop();
      desk.at(90).enter(mode);
      desk.levels({{99.5, 4.0}, {99.0, 3.0}}, {{101.0, 50.0}, {120.0, 50.0}});
      if (cancels) {
        cancelForLater(desk);
        desk.take();
      }
      desk.onFirst(Status::REPLACED, STOP, [&] {
        desk.moveToBid(TARGET, 10.0);
        EXPECT_EQ(desk.leftOf(STOP), 6.0);
        desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 6.0, 99.0));
        EXPECT_EQ(desk.position(), 3.0);
        EXPECT_EQ(desk.leftOf(STOP), 3.0);
      });
      desk.at(100).exec.replaceOrder(STOP, desk.exitLimit(STOP, 10.0, 113.0));
      EXPECT_EQ(desk.take(),
                (Trail{"REPLACED 11->11", "REPLACED 10->10", "PARTIALLY_FILLED 10 4@99.5 taker",
                       "REPLACED 10->10", "PARTIALLY_FILLED 10 3@99 taker"}));
      EXPECT_EQ(desk.leftOf(STOP), 3.0);
      EXPECT_EQ(desk.leftOf(TARGET), 3.0);
      desk.lift(99.0, 50.0);
      EXPECT_EQ(without(desk.take(), {"REJECTED"}),
                (Trail{"FILLED 10 3@99 maker", "CANCELED 11"}));
      expectOverAndPlain(desk, "tp_filled", 0.0); });
  }
}

TEST(BracketExitInHand, AReplaceAskedForInItsOwnEventIsCutToo)
{
  for (const Status event : {Status::SUBMITTED, Status::ACCEPTED})
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE(std::string(nameOf(event)) + ", submit latency " + std::to_string(latency));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        desk.restTheStop();
        desk.at(90).send(mode);
        desk.bidFor(4.0);
        if (event == Status::ACCEPTED) {
          desk.exec.setSubmitAckLatency(latency, 0);
        }
        desk.onFirst(event, STOP, [&] {
          desk.exec.replaceOrder(STOP, desk.exitLimit(21, 10.0, 109.0));
          desk.moveToBid(TARGET, 10.0);
          // Requests go in the order they were made: an exit that has just
          // arrived makes the next one wait too.
          EXPECT_EQ(desk.position(), event == Status::ACCEPTED && latency > 0 ? 10.0 : 6.0);
          desk.exec.setSubmitAckLatency(latency, 0);
        });
        desk.at(100).print(99.5, 10.0);
        desk.at(150).print(105.0, 1.0);
        EXPECT_EQ(desk.position(), 6.0);
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);
        EXPECT_EQ(desk.leftOf(21), 6.0);
        EXPECT_FALSE(desk.listed(STOP));
        desk.at(160).lift(109.0, 6.0);
        EXPECT_EQ(desk.take().back(), "CANCELED 21");
        expectOverAndPlain(desk, "tp_filled", 0.0); });
    }
  }
}

TEST(BracketExitInHand, WhatTheEntryBuysInTheEventIsAddedOnce)
{
  struct Event
  {
    Status status;
    OrderId exit;
  };
  // The entry has bought 4 and the exits have 4 each; inside the event it buys
  // another 3.
  for (const Event& event :
       {Event{Status::SUBMITTED, TARGET}, Event{Status::ACCEPTED, TARGET},
        Event{Status::SUBMITTED, STOP}, Event{Status::ACCEPTED, STOP},
        Event{Status::TRIGGERED, STOP}, Event{Status::REPLACED, STOP},
        Event{Status::REPLACE_ACCEPTED, STOP}, Event{Status::REPLACED, TARGET},
        Event{Status::REPLACE_ACCEPTED, TARGET}})
  {
    const bool whileArming = event.status == Status::SUBMITTED || event.status == Status::ACCEPTED;
    for (const bool cancels : {false, true})
    {
      if (whileArming && cancels)
      {
        continue;
      }
      SCOPED_TRACE(std::string(nameOf(event.status)) + ' ' + std::to_string(event.exit) +
                   cancelledOrNot(cancels));
      forEitherBracket(kWholeTrades, [&](Desk& desk)
                       {
        desk.restTheStop();
        if (event.status == Status::TRIGGERED) {
          desk.bracket.stop.type = OrderType::STOP_LIMIT;
          desk.bracket.stop.triggerPrice = desk.price(90.0);
        }
        desk.at(90);
        if (whileArming) {
          desk.send(ArmMode::OnPartialFill);
        } else {
          desk.enterInPart();
          // Out of reach until the event.
          desk.exec.replaceOrder(ENTRY, desk.order(ENTRY, 6.0, 80.0));
        }
        desk.levels({{99.0, 50.0}}, {{101.0, 3.0}, {120.0, 50.0}});
        desk.exec.setReplaceAckLatency(event.status == Status::REPLACE_ACCEPTED ? 50 : 0, 0);
        int raised = 0;
        desk.onFirst(event.status, event.exit, [&] {
          ++raised;
          desk.exec.setReplaceAckLatency(0, 0);
          desk.exec.replaceOrder(ENTRY, desk.order(ENTRY, 6.0, 101.0));
          EXPECT_EQ(desk.position(), 7.0);
        });
        if (cancels) {
          cancelForLater(desk);
        }
        desk.at(100);
        if (whileArming) {
          desk.buyInPart(4.0);
        } else if (event.status == Status::TRIGGERED) {
          desk.fall();
        } else {
          desk.exec.replaceOrder(event.exit, desk.exitLimit(event.exit, 4.0, 113.0));
        }
        desk.at(150).print(105.0, 1.0);
        ASSERT_EQ(raised, 1);
        EXPECT_EQ(desk.position(), 7.0);
        const double size = cancels ? 4.0 : 7.0;
        EXPECT_EQ(desk.leftOf(TARGET), size);
        EXPECT_EQ(desk.leftOf(STOP), size);

        const OrderId nearer = event.exit == TARGET && !whileArming ? STOP : TARGET;
        desk.at(160).lift(nearer == TARGET ? 110.0 : 112.0, size);
        EXPECT_EQ(desk.filled(nearer), size);
        EXPECT_EQ(desk.position(), 7.0 - size);
        EXPECT_EQ(desk.leftOf(event.exit == nearer ? STOP : event.exit), cancels ? 3.0 : 0.0); });
    }
  }
}

// The strategy moves an exit to a price that trades at once, inside a fill of
// the other exit.

TEST(BracketExitMovedInAFill, SellsWhatThePartialFillLeftOpen)
{
  forEitherExit([](Desk& desk, OrderId filled, OrderId moved)
                {
    desk.bidFor(50.0);
    desk.onFirst(Status::PARTIALLY_FILLED, filled, [&] {
      EXPECT_EQ(desk.position(), 6.0);
      desk.moveToBid(moved, 10.0);
    });
    desk.lift(110.0, 4.0);
    const std::string one = std::to_string(filled);
    const std::string two = std::to_string(moved);
    EXPECT_EQ(without(desk.take(), {"REJECTED"}),
              (Trail{"PARTIALLY_FILLED " + one + " 4@110 maker", "REPLACED " + two + "->" + two,
                     "FILLED " + two + " 6@99.5 taker", "CANCELED " + one}));
    expectOverAndPlain(desk, endOf(moved), 0.0); });
}

TEST(BracketExitMovedInAFill, IsCancelledWhenTheFillClosedThePosition)
{
  forEitherExit([](Desk& desk, OrderId filled, OrderId moved)
                {
    desk.bidFor(50.0);
    desk.onFirst(Status::FILLED, filled, [&] {
      EXPECT_EQ(desk.position(), 0.0);
      desk.moveToBid(moved, 10.0);
      EXPECT_FALSE(desk.listed(moved));
    });
    desk.lift(110.0, 10.0);
    const std::string one = std::to_string(filled);
    const std::string two = std::to_string(moved);
    EXPECT_EQ(without(desk.take(), {"REJECTED"}),
              (Trail{"FILLED " + one + " 10@110 maker", "REPLACED " + two + "->" + two,
                     "CANCELED " + two}));
    EXPECT_EQ(desk.filled(moved), 0.0);
    expectOverAndPlain(desk, endOf(filled), 0.0); });
}

TEST(BracketExitMovedInAFill, UnderANewIdToo)
{
  forEitherExit([](Desk& desk, OrderId filled, OrderId moved)
                {
    desk.bidFor(3.0);
    desk.onFirst(Status::PARTIALLY_FILLED, filled, [&] {
      desk.exec.replaceOrder(moved, desk.exitLimit(moved + 10, 10.0, 99.5));
    });
    desk.lift(110.0, 4.0);
    const std::string one = std::to_string(filled);
    const std::string two = std::to_string(moved);
    const std::string renamed = std::to_string(moved + 10);
    EXPECT_EQ(desk.take(),
              (Trail{"PARTIALLY_FILLED " + one + " 4@110 maker", "REPLACED " + two + "->" + renamed,
                     "PARTIALLY_FILLED " + renamed + " 3@99.5 taker",
                     "REPLACED " + one + "->" + one}));
    EXPECT_EQ(desk.leftOf(moved + 10), 3.0);
    EXPECT_EQ(desk.leftOf(filled), 3.0);
    desk.lift(99.5, 50.0);
    EXPECT_EQ(without(desk.take(), {"REJECTED"}),
              (Trail{"FILLED " + renamed + " 3@99.5 maker", "CANCELED " + one}));
    expectOverAndPlain(desk, endOf(moved), 0.0); });
}

TEST(BracketExitMovedInAFill, WhatDoesNotTradeAtOnceRests)
{
  forEitherExit([](Desk& desk, OrderId filled, OrderId moved)
                {
    desk.bidFor(50.0);
    desk.onFirst(Status::PARTIALLY_FILLED, filled, [&] {
      desk.exec.replaceOrder(moved, desk.exitLimit(moved, 10.0, 109.0));
    });
    desk.lift(110.0, 4.0);
    const std::string one = std::to_string(filled);
    const std::string two = std::to_string(moved);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED " + one + " 4@110 maker",
                                  "REPLACED " + two + "->" + two}));
    EXPECT_EQ(desk.leftOf(moved), 6.0);
    EXPECT_EQ(desk.leftOf(filled), 6.0);
    desk.lift(109.0, 50.0);
    EXPECT_EQ(without(desk.take(), {"REJECTED"}),
              (Trail{"FILLED " + two + " 6@109 maker", "CANCELED " + one}));
    expectOverAndPlain(desk, endOf(moved), 0.0); });
}

TEST(BracketExitMovedInAFill, AStopThatWaitsForItsTriggerIsCutToo)
{
  for (const bool wasLimit : {false, true})
  {
    for (const bool closes : {false, true})
    {
      SCOPED_TRACE(std::string(wasLimit ? "a limit until then" : "a stop before") +
                   (closes ? ", the target closes" : ", the target sells 4"));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        if (wasLimit) {
          desk.restTheStop();
        }
        desk.at(90).enter(mode);
        desk.onFirst(closes ? Status::FILLED : Status::PARTIALLY_FILLED, TARGET, [&] {
          desk.exec.replaceOrder(STOP, desk.exitStop(STOP, 10.0, 95.0));
        });
        desk.at(100).sellAtTarget(closes ? 10.0 : 4.0);
        EXPECT_EQ(desk.filled(STOP), 0.0);
        if (closes) {
          EXPECT_EQ(desk.take().back(), "CANCELED 11");
          expectOverAndPlain(desk, "tp_filled", 0.0);
          return;
        }
        EXPECT_EQ(desk.leftOf(STOP), 6.0);
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);
        const Trail events = desk.take();
        if (wasLimit) {
          EXPECT_EQ(events, (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11",
                                   "PENDING_TRIGGER 11"}));
        }
        desk.at(110).print(95.0, 1.0);
        EXPECT_EQ(desk.take(),
                  (Trail{"TRIGGERED 11", "FILLED 11 6@95 taker", "CANCELED 10"}));
        expectOverAndPlain(desk, "stop_filled", 0.0); });
    }
  }
}

TEST(BracketExitMovedInAFill, OrdersThatDoNotRestSellWhatIsOpenToo)
{
  for (const TimeInForce tif : {TimeInForce::IOC, TimeInForce::FOK})
  {
    SCOPED_TRACE(tif == TimeInForce::IOC ? "ioc" : "fok");
    // The bid has all of what is open, and not all of what is asked for.
    forEitherExit([&](Desk& desk, OrderId filled, OrderId moved)
                  {
      desk.bidFor(6.0);
      desk.onFirst(Status::PARTIALLY_FILLED, filled, [&] {
        Order now = desk.exitLimit(moved, 10.0, 99.5);
        now.timeInForce = tif;
        desk.exec.replaceOrder(moved, now);
      });
      desk.lift(110.0, 4.0);
      const std::string one = std::to_string(filled);
      const std::string two = std::to_string(moved);
      EXPECT_EQ(without(desk.take(), {"REJECTED"}),
                (Trail{"PARTIALLY_FILLED " + one + " 4@110 maker", "REPLACED " + two + "->" + two,
                       "FILLED " + two + " 6@99.5 taker", "CANCELED " + one}));
      expectOverAndPlain(desk, endOf(moved), 0.0); });
  }
}

TEST(BracketExitMovedInAFill, AnIcebergSellsWhatIsOpen)
{
  struct Bid
  {
    double limitPrice;
    double qty;
  };
  for (const Bid& bid : {Bid{99.5, 50.0}, Bid{99.5, 1.0}, Bid{109.0, 50.0}})
  {
    SCOPED_TRACE(testing::Message() << "at " << bid.limitPrice << ", a bid for " << bid.qty);
    forEitherExit([&](Desk& desk, OrderId filled, OrderId moved)
                  {
      desk.bidFor(bid.qty);
      desk.onFirst(Status::PARTIALLY_FILLED, filled, [&] {
        Order sliced = iceberg(moved, desk.exitSide(), 10.0, 2.0, 0.0);
        sliced.price = desk.price(bid.limitPrice);
        desk.exec.replaceOrder(moved, sliced);
      });
      desk.lift(110.0, 4.0);
      const double atOnce = bid.limitPrice > 100.0 ? 0.0 : std::min(bid.qty, 6.0);
      EXPECT_EQ(desk.filled(moved), atOnce);
      EXPECT_EQ(desk.leftOf(moved), 6.0 - atOnce);
      EXPECT_EQ(Quantity::fromRaw(desk.exec.icebergHiddenRemainingRaw(moved)).toDouble(),
                std::max(0.0, 6.0 - atOnce - 2.0));
      desk.quietBook();
      for (int i = 0; i < 4; ++i) {
        desk.lift(bid.limitPrice, 50.0);
      }
      EXPECT_EQ(desk.filled(moved), 6.0);
      EXPECT_EQ(desk.filled(filled), 4.0);
      desk.take();
      expectOverAndPlain(desk, endOf(moved), 0.0); });
  }
}

TEST(BracketExitMovedInAFill, IsCancelledInTheBarThatClosedThePosition)
{
  forEitherExit([](Desk& desk, OrderId filled, OrderId moved)
                {
    desk.onFirst(Status::FILLED, filled, [&] {
      EXPECT_EQ(desk.position(), 0.0);
      desk.moveToBid(moved, 10.0);
    });
    const Price reached = desk.price(111.0);
    desk.at(110).exec.onBar(SYM, reached, reached, reached, reached);
    desk.at(120).exec.onBar(SYM, reached, reached, reached, reached);
    EXPECT_EQ(desk.filled(filled), 10.0);
    EXPECT_EQ(desk.filled(moved), 0.0);
    EXPECT_FALSE(desk.listed(moved));
    EXPECT_EQ(firstOf(desk.take()), "FILLED " + std::to_string(filled) + " 10@110 maker");
    expectOverAndPlain(desk, endOf(filled), 0.0); });
}

// A replace asked for in the event of its own exit waits for that exit, and is
// applied from inside the fill that the exit has right after.
TEST(BracketExitMovedInAFill, AReplaceThatWaitedForTheEventCountsWhatWasSold)
{
  for (const bool inAFillOfTheOther : {false, true})
  {
    SCOPED_TRACE(inAFillOfTheOther ? "inside a fill of the other" : "on its own");
    forEitherExit([&](Desk& desk, OrderId other, OrderId moved)
                  {
      desk.levels({{99.5, 4.0}, {99.0, 1.0}}, {{101.0, 50.0}, {120.0, 50.0}});
      desk.strategy = [&desk, other, moved, step = 0](const OrderEvent& ev) mutable {
        if (step == 0 && ev.status == Status::PARTIALLY_FILLED && ev.order.id == other) {
          step = 1;
          desk.moveToBid(moved, 10.0);
        } else if (step < 2 && ev.status == Status::REPLACED && ev.order.id == moved) {
          step = 2;
          desk.exec.replaceOrder(moved, desk.exitLimit(21, 10.0, 99.0));
        } else if (step == 2 && ev.status == Status::PARTIALLY_FILLED && ev.order.id == moved) {
          step = 3;
          // Any request lets the ones that waited go.
          desk.exec.submitOrder(desk.exitLimit(501, 1.0, 130.0));
        }
      };
      if (inAFillOfTheOther) {
        desk.lift(110.0, 2.0);
      } else {
        desk.moveToBid(moved, 10.0);
      }
      const double left = inAFillOfTheOther ? 3.0 : 5.0;
      EXPECT_EQ(desk.filled(moved), 4.0);
      EXPECT_EQ(desk.filled(21), 1.0);
      EXPECT_EQ(desk.position(), left);
      EXPECT_EQ(desk.leftOf(21), left);
      EXPECT_EQ(desk.leftOf(other), left); });
  }
}

TEST(BracketExitMovedInAFill, BothMovedInTheFillsOfEachOther)
{
  forEitherExit([](Desk& desk, OrderId filled, OrderId moved)
                {
    desk.levels({{99.5, 3.0}, {99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
    bool inner = false;
    desk.strategy = [&, step = 0](const OrderEvent& ev) mutable {
      if (step == 0 && ev.status == Status::PARTIALLY_FILLED && ev.order.id == filled) {
        step = 1;
        desk.moveToBid(moved, 10.0);
      } else if (step == 1 && ev.status == Status::PARTIALLY_FILLED && ev.order.id == moved) {
        step = 2;
        inner = true;
        EXPECT_EQ(desk.position(), 3.0);
        desk.exec.replaceOrder(filled, desk.exitLimit(filled, 10.0, 99.0));
      }
    };
    desk.lift(110.0, 4.0);
    ASSERT_TRUE(inner);
    const std::string one = std::to_string(filled);
    const std::string two = std::to_string(moved);
    EXPECT_EQ(without(desk.take(), {"REJECTED"}),
              (Trail{"PARTIALLY_FILLED " + one + " 4@110 maker", "REPLACED " + two + "->" + two,
                     "PARTIALLY_FILLED " + two + " 3@99.5 taker", "REPLACED " + one + "->" + one,
                     "FILLED " + one + " 3@99 taker", "CANCELED " + two}));
    expectOverAndPlain(desk, endOf(filled), 0.0); });
}

// Several replaces of one exit wait for an outage to end.

namespace
{
constexpr OrderId FIRST = 1004;
constexpr OrderId SECOND = 1005;

// The venue takes no submits and no replaces from 100 to 200, and trades on.
void holdRequests(Desk& desk)
{
  desk.exec.setVenueAvailability(&desk.venue);
  desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
}

struct Waiting
{
  // The second replace names the id the first one asks for.
  bool chained;
  // The first was sent before the outage and is on its way.
  bool firstOnItsWay;
  bool cancels;
  int64_t latency;
};

void forEveryWait(const std::function<void(Desk&, const Waiting&)>& test)
{
  for (const bool chained : {false, true})
  {
    for (const bool firstOnItsWay : {false, true})
    {
      for (const bool cancels : {false, true})
      {
        for (const int64_t latency : {0, 30})
        {
          SCOPED_TRACE(std::string(chained ? "a chain" : "both name the old id") +
                       (firstOnItsWay ? ", the first on its way" : ", both held") +
                       cancelledOrNot(cancels) + ", replace latency " + std::to_string(latency));
          forEitherBracket(kWholeTrades, [&](Desk& desk)
                           { test(desk, {.chained = chained,
                                         .firstOnItsWay = firstOnItsWay,
                                         .cancels = cancels,
                                         .latency = latency}); });
        }
      }
    }
  }
}

// Asks for the two replaces of a limit exit, at 87.75 and at 87.5. The outage has
// them until 200, or the first arrives at 155.
void replaceTwice(Desk& desk, OrderId exit, const Waiting& how, double qty = 10.0)
{
  desk.at(95).exec.setReplaceAckLatency(60, 0);
  if (!how.firstOnItsWay)
  {
    desk.at(105);
  }
  desk.exec.replaceOrder(exit, desk.exitLimit(FIRST, qty, 87.75));
  EXPECT_EQ(desk.take(), when(how.firstOnItsWay, {"REPLACE_SUBMITTED " + std::to_string(exit) +
                                                  "->1004"}));
  desk.at(110).exec.replaceOrder(how.chained ? FIRST : exit, desk.exitLimit(SECOND, qty, 87.5));
  EXPECT_EQ(desk.take(), kNothing);
  desk.exec.setReplaceAckLatency(how.latency, 0);
  if (how.cancels)
  {
    cancelForLater(desk);
    desk.take();
  }
}

void lowBook(Desk& desk) { desk.levels({{87.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}}); }

// Market data for the outage to end and the replaces to arrive.
void passTheOutage(Desk& desk, OrderId exit)
{
  for (const int64_t ns : {155, 200, 230, 260})
  {
    lowBook(desk.at(ns));
  }
  const Trail trail = without(desk.take(), {"REPLACE_SUBMITTED", "REPLACE_ACCEPTED"});
  EXPECT_EQ(trail, (Trail{"REPLACED " + std::to_string(exit) + "->1004", "REPLACED 1004->1005"}));
  EXPECT_FALSE(desk.listed(FIRST));
}
}  // namespace

TEST(BracketExitReplacesInOutage, EveryOneIsCutByWhatEitherExitSells)
{
  forEveryWait([](Desk& desk, const Waiting& how)
               {
    holdRequests(desk);
    desk.bracket.stop = {desk.exitSide(), OrderType::STOP_LIMIT, desk.price(88.0),
                         desk.price(90.0), Quantity::fromDouble(10.0)};
    desk.at(80).enter();
    replaceTwice(desk, TARGET, how);

    desk.at(120).sellAtTarget(4.0);
    desk.levels({{89.0, 3.0}}, {{101.0, 50.0}, {120.0, 50.0}});
    desk.fall();
    EXPECT_EQ(without(desk.take(), {"REPLACED"}),
              (Trail{"PARTIALLY_FILLED 10 4@110 maker", "TRIGGERED 11",
                     "PARTIALLY_FILLED 11 3@89 taker"}));
    EXPECT_EQ(desk.position(), 3.0);

    passTheOutage(desk, TARGET);
    EXPECT_EQ(desk.leftOf(SECOND), 3.0);
    EXPECT_EQ(desk.leftOf(STOP), 3.0);
    desk.at(270).lift(87.5, 50.0);
    EXPECT_EQ(without(desk.take(), {"REJECTED"}),
              (Trail{"FILLED 1005 3@87.5 maker", "CANCELED 11"}));
    expectOverAndPlain(desk, "tp_filled", 0.0); });
}

TEST(BracketExitReplacesInOutage, EveryOneFollowsEachExitOnItsOwn)
{
  for (const OrderId replaced : {TARGET, STOP})
  {
    for (const OrderId seller : {TARGET, STOP})
    {
      SCOPED_TRACE("replaces " + std::to_string(replaced) + ", sold by " + std::to_string(seller));
      forEveryWait([&](Desk& desk, const Waiting& how)
                   {
        const OrderId other = replaced == TARGET ? STOP : TARGET;
        holdRequests(desk);
        restBoth(desk, seller);
        desk.at(80).enter();
        replaceTwice(desk, replaced, how);
        desk.at(120).lift(110.0, 1.0);
        desk.at(130).lift(110.0, 3.0);
        EXPECT_EQ(desk.filled(seller), 4.0);
        desk.take();

        passTheOutage(desk, replaced);
        EXPECT_EQ(desk.leftOf(SECOND), 6.0);
        EXPECT_EQ(desk.leftOf(other), 6.0);
        desk.at(270).lift(87.5, 50.0);
        EXPECT_EQ(desk.filled(SECOND), 6.0);
        EXPECT_EQ(desk.take().back(), "CANCELED " + std::to_string(other));
        expectOverAndPlain(desk, endOf(replaced), 0.0); });
    }
  }
}

TEST(BracketExitReplacesInOutage, TheReplacesOfAWaitingStopAreCutToo)
{
  for (const bool chained : {false, true})
  {
    for (const bool firstOnItsWay : {false, true})
    {
      for (const bool cancels : {false, true})
      {
        SCOPED_TRACE(std::string(chained ? "a chain" : "both name the old id") +
                     (firstOnItsWay ? ", the first on its way" : ", both held") +
                     cancelledOrNot(cancels));
        inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                    {
          holdRequests(desk);
          desk.at(80).enter(mode);
          desk.exec.setReplaceAckLatency(60, 0);
          desk.at(firstOnItsWay ? 95 : 105)
              .exec.replaceOrder(STOP, desk.exitStop(FIRST, 10.0, 91.0));
          desk.at(110).exec.replaceOrder(chained ? FIRST : STOP,
                                         desk.exitStop(SECOND, 10.0, 92.0));
          desk.exec.setReplaceAckLatency(0, 0);
          if (cancels) {
            cancelForLater(desk);
          }
          desk.at(120).sellAtTarget(1.0);
          desk.at(130).sellAtTarget(3.0);
          desk.take();
          desk.at(155).quietBook();
          desk.at(200).quietBook();
          EXPECT_EQ(without(desk.take(), {"REPLACE_ACCEPTED"}),
                    (Trail{"REPLACED 11->1004", "REPLACED 1004->1005"}));
          EXPECT_EQ(desk.leftOf(SECOND), 6.0);
          desk.at(210).print(92.0, 1.0);
          EXPECT_EQ(without(desk.take(), {"REJECTED"}),
                    (Trail{"TRIGGERED 1005", "FILLED 1005 6@92 taker", "CANCELED 10"}));
          expectOver(desk, "stop_filled", 0.0); });
      }
    }
  }
}

TEST(BracketExitReplacesInOutage, NoneTradesOnceEitherExitHasClosedThePosition)
{
  for (const OrderId replaced : {TARGET, STOP})
  {
    for (const OrderId seller : {TARGET, STOP})
    {
      SCOPED_TRACE("replaces " + std::to_string(replaced) + ", sold by " + std::to_string(seller));
      forEveryWait([&](Desk& desk, const Waiting& how)
                   {
        holdRequests(desk);
        restBoth(desk, seller);
        desk.at(80).enter();
        replaceTwice(desk, replaced, how);
        desk.at(120).lift(110.0, 4.0);
        desk.at(130).lift(110.0, 6.0);
        EXPECT_EQ(desk.filled(seller), 10.0);
        EXPECT_EQ(desk.position(), 0.0);
        for (const int64_t ns : {155, 200, 230, 260}) {
          lowBook(desk.at(ns));
        }
        desk.lift(120.0, 50.0);
        EXPECT_EQ(desk.exec.fills().size(), 3u);
        for (const OrderId id : {TARGET, STOP, FIRST, SECOND}) {
          EXPECT_FALSE(desk.listed(id)) << id;
        }
        desk.take();
        expectOverAndPlain(desk, endOf(seller), 0.0); });
    }
  }
}

TEST(BracketExitReplacesInOutage, EveryOneGrowsByWhatTheEntryBuys)
{
  for (const OrderId replaced : {TARGET, STOP})
  {
    SCOPED_TRACE("replaces " + std::to_string(replaced));
    forEveryWait([&](Desk& desk, const Waiting& how)
                 {
      const OrderId other = replaced == TARGET ? STOP : TARGET;
      holdRequests(desk);
      desk.restTheStop();
      desk.at(80).enterInPart();
      replaceTwice(desk, replaced, how, 4.0);
      desk.at(120).buyInPart(1.0);
      desk.at(130).buyInPart(2.0);
      EXPECT_EQ(desk.position(), 7.0);
      desk.take();

      // The bracket that is cancelled does not grow.
      const double size = how.cancels ? 4.0 : 7.0;
      passTheOutage(desk, replaced);
      EXPECT_EQ(desk.leftOf(SECOND), size);
      EXPECT_EQ(desk.leftOf(other), size);
      desk.at(270).lift(87.5, 50.0);
      // The price is below the entry too, which buys its last 3.
      EXPECT_EQ(desk.filled(SECOND), size);
      EXPECT_EQ(desk.position(), 10.0 - size); });
  }
}

// What the two exits sell is cut, and nothing else.

TEST(BracketExitSize, ALargerExitIsNotCutByItsOwnFill)
{
  for (const OrderId larger : {TARGET, STOP})
  {
    for (const bool cancels : {false, true})
    {
      SCOPED_TRACE("made larger: " + std::to_string(larger) + cancelledOrNot(cancels));
      inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                  {
        const OrderId other = larger == TARGET ? STOP : TARGET;
        const std::string name = std::to_string(larger);
        const std::string otherName = std::to_string(other);
        desk.restTheStop();
        desk.at(90).enter(mode);
        if (cancels) {
          cancelForLater(desk);
          desk.take();
        }
        desk.at(100).exec.replaceOrder(larger, desk.exitLimit(larger, 15.0, 109.0));
        EXPECT_EQ(desk.take(), (Trail{"REPLACED " + name + "->" + name}));
        EXPECT_EQ(desk.leftOf(larger), 15.0);
        EXPECT_EQ(desk.leftOf(other), 10.0);

        desk.lift(109.0, 4.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED " + name + " 4@109 maker",
                                      "REPLACED " + otherName + "->" + otherName}));
        EXPECT_EQ(desk.leftOf(larger), 11.0);
        EXPECT_EQ(desk.leftOf(other), 6.0);

        // The other one moves to the bid and sells 2.
        desk.bidFor(2.0);
        desk.moveToBid(other, 6.0);
        EXPECT_EQ(desk.take(), (Trail{"REPLACED " + otherName + "->" + otherName,
                                      "PARTIALLY_FILLED " + otherName + " 2@99.5 taker",
                                      "REPLACED " + name + "->" + name}));
        EXPECT_EQ(desk.leftOf(larger), 4.0);
        EXPECT_EQ(desk.leftOf(other), 4.0);
        desk.lift(99.5, 50.0);
        EXPECT_EQ(without(desk.take(), {"REJECTED"}),
                  (Trail{"FILLED " + otherName + " 4@99.5 maker", "CANCELED " + name}));
        expectOverAndPlain(desk, endOf(other), 0.0); });
    }
  }
}

TEST(BracketExitSize, AnExitMadeLargerInItsOwnFillKeepsItsSize)
{
  for (const bool insideTheEvent : {true, false})
  {
    for (const bool atOnce : {false, true})
    {
      SCOPED_TRACE(std::string(insideTheEvent ? "inside the event" : "after it") +
                   (atOnce ? ", trades at once" : ", rests"));
      forEitherExit([&](Desk& desk, OrderId larger, OrderId other)
                    {
        const std::string name = std::to_string(larger);
        const std::string otherName = std::to_string(other);
        const auto enlarge = [&] {
          EXPECT_EQ(desk.position(), 6.0);
          desk.exec.replaceOrder(larger, desk.exitLimit(larger, 15.0, atOnce ? 99.0 : 109.0));
        };
        if (insideTheEvent) {
          desk.onFirst(Status::PARTIALLY_FILLED, larger, enlarge);
        }
        desk.lift(110.0, 4.0);
        if (!insideTheEvent) {
          enlarge();
        }
        if (atOnce) {
          EXPECT_EQ(desk.filled(larger), 19.0);
          EXPECT_EQ(desk.position(), -9.0);
          EXPECT_FALSE(desk.listed(other));
          return;
        }
        EXPECT_EQ(desk.leftOf(larger), 15.0);
        EXPECT_EQ(desk.leftOf(other), 6.0);
        EXPECT_EQ(desk.sizesOf(larger, Status::REPLACED), std::vector{15.0});

        // The other exit does cut it.
        desk.bidFor(2.0);
        desk.moveToBid(other, 6.0);
        EXPECT_EQ(desk.filled(other), 2.0);
        EXPECT_EQ(desk.leftOf(larger), 4.0); });
    }
  }
}

TEST(BracketExitSize, AStopThatTriggeredAndIsMadeLargerInItsOwnFillKeepsItsSize)
{
  for (const bool insideTheEvent : {true, false})
  {
    SCOPED_TRACE(insideTheEvent ? "inside the event" : "after it");
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.bracket.stop.type = OrderType::STOP_LIMIT;
      desk.bracket.stop.price = desk.price(90.0);
      desk.at(90).enter(mode);
      desk.levels({{90.0, 4.0}, {80.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
      const auto enlarge = [&] {
        EXPECT_EQ(desk.position(), 6.0);
        desk.exec.replaceOrder(STOP, desk.exitLimit(STOP, 15.0, 109.0));
      };
      if (insideTheEvent) {
        desk.onFirst(Status::PARTIALLY_FILLED, STOP, enlarge);
      }
      desk.at(100).fall();
      if (!insideTheEvent) {
        enlarge();
      }
      EXPECT_EQ(desk.filled(STOP), 4.0);
      EXPECT_EQ(desk.leftOf(STOP), 15.0);
      EXPECT_EQ(desk.leftOf(TARGET), 6.0); });
  }
}

// The exit trades inside the event of another leg's fill and is made larger from
// its own event there: that other fill is still being told.
TEST(BracketExitSize, AnExitMadeLargerInItsOwnFillInsideAnotherFillIsCutToWhatIsOpen)
{
  for (const bool atOnce : {false, true})
  {
    SCOPED_TRACE(atOnce ? "trades at once" : "rests");
    const auto sellAndEnlargeIn = [atOnce](Desk& desk, OrderId told, OrderId id)
    {
      desk.strategy = [&desk, told, id, atOnce, step = 0](const OrderEvent& ev) mutable
      {
        if (ev.status != Status::PARTIALLY_FILLED)
        {
          return;
        }
        if (step == 0 && ev.order.id == told)
        {
          step = 1;
          desk.moveToBid(id, 10.0);
        }
        else if (step == 1 && ev.order.id == id)
        {
          step = 2;
          desk.exec.replaceOrder(id, desk.exitLimit(id, 15.0, atOnce ? 99.0 : 109.0));
        }
      };
    };
    {
      SCOPED_TRACE("in a fill of the other exit");
      forEitherExit([&](Desk& desk, OrderId filled, OrderId larger)
                    {
        desk.levels({{99.5, 3.0}, {99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
        sellAndEnlargeIn(desk, filled, larger);
        desk.lift(110.0, 4.0);
        EXPECT_EQ(desk.filled(filled), 4.0);
        EXPECT_EQ(desk.filled(larger), atOnce ? 6.0 : 3.0);
        EXPECT_EQ(desk.leftOf(larger), atOnce ? 0.0 : 3.0);
        EXPECT_EQ(desk.leftOf(filled), atOnce ? 0.0 : 3.0);
        EXPECT_EQ(desk.position(), atOnce ? 0.0 : 3.0); });
    }
    for (const OrderId larger : {TARGET, STOP})
    {
      SCOPED_TRACE("in a fill of the entry, " + std::to_string(larger));
      forEitherBracket(kWholeTrades, [&](Desk& desk)
                       {
        desk.restTheStop();
        desk.at(90).enterInPart();
        desk.levels({{99.5, 2.0}, {99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
        sellAndEnlargeIn(desk, ENTRY, larger);
        desk.at(100).buyInPart(3.0);
        EXPECT_EQ(desk.filled(ENTRY), 7.0);
        EXPECT_EQ(desk.filled(larger), atOnce ? 7.0 : 2.0);
        EXPECT_EQ(desk.leftOf(larger), atOnce ? 0.0 : 5.0);
        EXPECT_EQ(desk.position(), atOnce ? 0.0 : 5.0); });
    }
  }
}

TEST(BracketExitSize, ALargerExitThatTradesAtOnceIsNotCutWithoutAFillOfTheBracket)
{
  for (const OrderId larger : {TARGET, STOP})
  {
    SCOPED_TRACE("made larger: " + std::to_string(larger));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      const std::string name = std::to_string(larger);
      desk.restTheStop();
      desk.at(90).enter(mode);
      desk.bidFor(50.0);
      desk.at(100).moveToBid(larger, 15.0);
      EXPECT_EQ(desk.take(),
                (Trail{"REPLACED " + name + "->" + name, "FILLED " + name + " 15@99.5 taker",
                       "CANCELED " + std::to_string(larger == TARGET ? STOP : TARGET)}));
      EXPECT_EQ(desk.position(), -5.0);
      expectOverAndPlain(desk, endOf(larger), -5.0); });
  }
}

TEST(BracketExitSize, ALargerExitIsCutToWhatIsOpenByAFillOfTheEntry)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 15.0, 109.0));
    EXPECT_EQ(desk.leftOf(TARGET), 15.0);
    desk.take();
    desk.at(100).buyInPart(3.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 3@100 maker", "REPLACED 10->10",
                                  "REPLACED 11->11"}));
    EXPECT_EQ(desk.leftOf(TARGET), 7.0);
    EXPECT_EQ(desk.leftOf(STOP), 7.0); });
}

TEST(BracketExitSize, ASmallerExitStaysSoInTheEventsOfTheOther)
{
  for (const bool cancels : {false, true})
  {
    SCOPED_TRACE(cancelledOrNot(cancels));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.restTheStop();
      desk.at(90).enter(mode);
      desk.bidFor(4.0);
      if (cancels) {
        cancelForLater(desk);
        desk.take();
      }
      // The stop asks for 3 of the 6 that the target leaves.
      desk.onFirst(Status::REPLACED, STOP, [&] { desk.moveToBid(TARGET, 10.0); });
      desk.at(100).exec.replaceOrder(STOP, desk.exitLimit(STOP, 3.0, 109.0));
      EXPECT_EQ(desk.take(), (Trail{"REPLACED 11->11", "REPLACED 10->10",
                                    "PARTIALLY_FILLED 10 4@99.5 taker"}));
      EXPECT_EQ(desk.leftOf(STOP), 3.0);

      // And 1 of the 4 that are left after another 2.
      desk.levels({{99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
      desk.onFirst(Status::PARTIALLY_FILLED, TARGET, [&] {
        desk.exec.replaceOrder(STOP, desk.exitLimit(STOP, 1.0, 99.0));
      });
      desk.lift(99.5, 2.0);
      EXPECT_EQ(without(desk.take(), {"REJECTED"}),
                (Trail{"PARTIALLY_FILLED 10 2@99.5 maker", "REPLACED 11->11",
                       "FILLED 11 1@99 taker", "REPLACED 10->10"}));
      EXPECT_EQ(desk.leftOf(TARGET), 3.0);
      EXPECT_EQ(desk.position(), 3.0);
      desk.lift(99.5, 50.0);
      EXPECT_EQ(without(desk.take(), {"REJECTED"}), (Trail{"FILLED 10 3@99.5 maker"}));
      expectOverAndPlain(desk, "tp_filled", 0.0); });
  }
}

TEST(BracketExitSize, AnExitMovedInAFurtherFillOfTheEntrySellsWhatWasBought)
{
  struct Move
  {
    double asked;
    double sold;
  };
  for (const Move& move : {Move{10.0, 7.0}, Move{7.0, 7.0}, Move{4.0, 4.0}})
  {
    SCOPED_TRACE("moved with " + std::to_string(move.asked));
    forEitherBracket(kWholeTrades, [&](Desk& desk)
                     {
      desk.at(90).enterInPart();
      desk.bidFor(50.0);
      desk.onFirst(Status::PARTIALLY_FILLED, ENTRY, [&] {
        EXPECT_EQ(desk.position(), 7.0);
        desk.moveToBid(TARGET, move.asked);
      });
      desk.at(100).buyInPart(3.0);
      EXPECT_EQ(desk.filled(TARGET), move.sold);
      EXPECT_EQ(desk.position(), 7.0 - move.sold);
      EXPECT_EQ(desk.leftOf(STOP), 7.0 - move.sold); });
  }
}

TEST(BracketExitSize, TheEntryMovedInAFillOfAnExitBuysAllOfItsRest)
{
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.onFirst(Status::PARTIALLY_FILLED, TARGET, [&] {
      EXPECT_EQ(desk.position(), 3.0);
      desk.exec.replaceOrder(ENTRY, desk.order(ENTRY, 6.0, 101.0));
      EXPECT_EQ(desk.filled(ENTRY), 10.0);
    });
    desk.at(100).sellAtTarget(1.0);
    EXPECT_EQ(desk.position(), 9.0);
    EXPECT_EQ(desk.leftOf(TARGET), 9.0);
    EXPECT_EQ(desk.leftOf(STOP), 9.0);
    desk.take();
    desk.at(110).sellAtTarget(50.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 9@110 maker", "CANCELED 11"}));
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketExitSize, OrdersOfNoBracketAreNotCutInAFillOfAnExit)
{
  constexpr OrderId kSent = 501;
  constexpr OrderId kMoved = 502;
  for (const Status event : {Status::PARTIALLY_FILLED, Status::FILLED})
  {
    SCOPED_TRACE(nameOf(event));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(80).rest(desk.exitLimit(kMoved, 20.0, 130.0));
      desk.at(90).enter(mode);
      desk.bidFor(50.0);
      desk.onFirst(event, TARGET, [&] {
        desk.exec.submitOrder(desk.exitLimit(kSent, 20.0, 99.5));
        desk.moveToBid(kMoved, 20.0);
      });
      const double sold = event == Status::FILLED ? 10.0 : 4.0;
      desk.at(100).sellAtTarget(sold);
      EXPECT_EQ(desk.filled(kSent), 20.0);
      EXPECT_EQ(desk.filled(kMoved), 20.0);
      EXPECT_EQ(desk.filled(TARGET), sold);
      EXPECT_EQ(desk.leftOf(STOP), 10.0 - sold); });
  }
}

TEST(BracketExitSize, OtherOrdersInHandAreNotCutWithAnExit)
{
  constexpr OrderId kPlain = 501;
  for (const Status event : {Status::SUBMITTED, Status::ACCEPTED, Status::REPLACED})
  {
    SCOPED_TRACE(nameOf(event));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      desk.bidFor(4.0);
      desk.onFirst(event, kPlain, [&] {
        desk.moveToBid(TARGET, 10.0);
        EXPECT_EQ(desk.position(), 6.0);
      });
      desk.at(100).exec.submitOrder(desk.exitLimit(kPlain, 20.0, 130.0));
      if (event == Status::REPLACED) {
        desk.exec.replaceOrder(kPlain, desk.exitLimit(kPlain, 20.0, 131.0));
      }
      EXPECT_EQ(desk.leftOf(kPlain), 20.0);
      EXPECT_EQ(desk.leftOf(STOP), 6.0); });
  }
  forEitherBracket(kWholeTrades, [](Desk& desk)
                   {
    desk.at(90).enterInPart();
    desk.bidFor(4.0);
    desk.onFirst(Status::REPLACED, ENTRY, [&] {
      desk.moveToBid(TARGET, 4.0);
      EXPECT_EQ(desk.position(), 0.0);
    });
    desk.at(100).exec.replaceOrder(ENTRY, desk.order(ENTRY, 6.0, 80.0));
    EXPECT_EQ(desk.filled(TARGET), 4.0); });
}

TEST(BracketExitSize, ASmallerExitGrowsByWhatWasBoughtAndNoMore)
{
  for (const OrderId smaller : {TARGET, STOP})
  {
    for (const Status event : {Status::REPLACED, Status::REPLACE_ACCEPTED})
    {
      SCOPED_TRACE("replaces " + std::to_string(smaller) + ", in " + nameOf(event));
      forEitherBracket(kWholeTrades, [&](Desk& desk)
                       {
        desk.restTheStop();
        desk.at(90).enterInPart();
        desk.exec.replaceOrder(ENTRY, desk.order(ENTRY, 6.0, 80.0));
        desk.levels({{99.0, 50.0}}, {{101.0, 3.0}, {120.0, 50.0}});
        desk.exec.setReplaceAckLatency(event == Status::REPLACE_ACCEPTED ? 50 : 0, 0);
        desk.onFirst(event, smaller, [&] {
          desk.exec.setReplaceAckLatency(0, 0);
          desk.exec.replaceOrder(ENTRY, desk.order(ENTRY, 6.0, 101.0));
          EXPECT_EQ(desk.position(), 7.0);
        });
        desk.at(100).exec.replaceOrder(smaller, desk.exitLimit(smaller, 1.0, 113.0));
        desk.at(150).print(105.0, 1.0);
        EXPECT_EQ(desk.position(), 7.0);
        EXPECT_EQ(desk.leftOf(smaller), 4.0);
        EXPECT_EQ(desk.leftOf(smaller == TARGET ? STOP : TARGET), 7.0); });
    }
    SCOPED_TRACE("held replaces of " + std::to_string(smaller));
    forEveryWait([&](Desk& desk, const Waiting& how)
                 {
      holdRequests(desk);
      desk.restTheStop();
      desk.at(80).enterInPart();
      replaceTwice(desk, smaller, how, 1.0);
      desk.at(120).buyInPart(3.0);
      EXPECT_EQ(desk.position(), 7.0);
      desk.take();
      passTheOutage(desk, smaller);
      EXPECT_EQ(desk.leftOf(SECOND), how.cancels ? 1.0 : 4.0); });
  }
}

TEST(BracketExitSize, AnotherBracketIsNotCutWithTheFirst)
{
  constexpr OrderId kOtherEntry = 12;
  constexpr OrderId kOtherTarget = 13;
  constexpr OrderId kOtherStop = 14;
  for (const double asked : {10.0, 15.0})
  {
    SCOPED_TRACE("moved with " + std::to_string(asked));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(80).enter(mode);
      BracketOrder second = desk.bracket;
      second.bracketId = BRACKET + 1;
      second.takeProfit.price = desk.price(112.0);
      desk.exec.submitBracket(second);
      desk.print(99.5, 10.0);
      ASSERT_EQ(desk.filled(kOtherEntry), 10.0);
      desk.take();

      desk.bidFor(50.0);
      desk.onFirst(Status::PARTIALLY_FILLED, TARGET, [&] {
        desk.moveToBid(kOtherTarget, asked);
      });
      desk.at(100).sellAtTarget(4.0);
      // As large as the strategy asked for: its own bracket had no fill.
      EXPECT_EQ(desk.filled(kOtherTarget), asked);
      EXPECT_FALSE(desk.listed(kOtherStop));
      EXPECT_EQ(nameOf(desk.exec.bracketStatus(BRACKET + 1).state), std::string("tp_filled"));
      EXPECT_EQ(desk.leftOf(TARGET), 6.0);
      EXPECT_EQ(desk.leftOf(STOP), 6.0);
      EXPECT_EQ(desk.state(), "entry_filled"); });
  }
}

// A replace belongs to the order it was asked for, and not to the next one
// under its id.

namespace
{
// Asks for a replace that arrives 50 later, and does `inside` when it is
// accepted.
void replaceAndAnswer(Desk& desk, const Order& newOrder, std::function<void()> inside)
{
  desk.exec.setReplaceAckLatency(50, 0);
  desk.at(100).exec.replaceOrder(newOrder.id, newOrder);
  desk.exec.setReplaceAckLatency(0, 0);
  const std::string change = std::to_string(newOrder.id) + "->" + std::to_string(newOrder.id);
  EXPECT_EQ(desk.take(), (Trail{"REPLACE_SUBMITTED " + change}));
  desk.on("REPLACE_ACCEPTED " + change, std::move(inside));
  desk.at(150).print(105.0, 1.0);
}
}  // namespace

TEST(BracketLateReplace, DoesNotTouchTheEntryOfTheNextBracket)
{
  inBothModes(kWholeTrades, [](Desk& desk, ArmMode mode)
              {
    desk.at(90).send(mode);
    const BracketOrder plain = desk.bracket;
    desk.bracket.entry.price = desk.price(98.0);
    replaceAndAnswer(desk, desk.order(ENTRY, 7.0, 97.0), [&] {
      desk.cancel();
      desk.exec.submitBracket(desk.bracket);
    });
    EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 9->9", "CANCELED 9",
                                  "REPLACE_REJECTED 9 unknown_order", "SUBMITTED 9", "ACCEPTED 9"}));
    ASSERT_NE(desk.exec.findOrder(ENTRY), nullptr);
    EXPECT_EQ(desk.exec.findOrder(ENTRY)->price, desk.price(98.0));
    EXPECT_EQ(desk.leftOf(ENTRY), 10.0);
    EXPECT_EQ(desk.state(), "pending_entry");

    desk.at(160).print(97.5, 10.0);
    EXPECT_EQ(firstOf(desk.take()), "FILLED 9 10@98 maker");
    EXPECT_EQ(desk.leftOf(TARGET), 10.0);
    EXPECT_EQ(desk.leftOf(STOP), 10.0);
    desk.at(170).sellAtTarget(10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 10 10@110 maker", "CANCELED 11"}));
    desk.bracket = plain;
    expectOver(desk, "tp_filled", 0.0); });
}

TEST(BracketLateReplace, DoesNotTouchTheExitsOfTheNextBracket)
{
  for (const OrderId replaced : {TARGET, STOP})
  {
    SCOPED_TRACE("replaces " + std::to_string(replaced));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      desk.at(90).enter(mode);
      desk.bracket.entry.price = desk.price(101.0);
      const std::string name = std::to_string(replaced);
      const Order late = replaced == TARGET ? desk.exitLimit(TARGET, 7.0, 108.0)
                                            : desk.exitStop(STOP, 7.0, 92.0);
      replaceAndAnswer(desk, late, [&] {
        desk.cancel();
        desk.exec.submitBracket(desk.bracket);
        EXPECT_EQ(desk.position(), 20.0);
      });
      Trail expected{"REPLACE_ACCEPTED " + name + "->" + name, "CANCELED 10", "CANCELED 11",
                     "SUBMITTED 9", "ACCEPTED 9", "FILLED 9 10@101 taker", "SUBMITTED 10",
                     "ACCEPTED 10", "SUBMITTED 11", "ACCEPTED 11", "PENDING_TRIGGER 11"};
      expected.insert(std::ranges::find(expected, "CANCELED " + name) + 1,
                      "REPLACE_REJECTED " + name + " unknown_order");
      EXPECT_EQ(desk.take(), expected);
      EXPECT_EQ(desk.leftOf(TARGET), 10.0);
      EXPECT_EQ(desk.leftOf(STOP), 10.0);

      // Neither the price nor the trigger of the replace is in force.
      desk.at(160).lift(108.0, 50.0);
      desk.print(92.0, 1.0);
      EXPECT_EQ(desk.take(), kNothing);
      desk.sellAtTarget(4.0);
      EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
      desk.fall();
      EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker", "CANCELED 10"}));
      expectOverAndPlain(desk, "stop_filled", 10.0); });
  }
}

TEST(BracketLateReplace, IsFollowedByTheOneMadeInTheEvent)
{
  for (const OrderId replaced : {ENTRY, TARGET})
  {
    SCOPED_TRACE("replaces " + std::to_string(replaced));
    inBothModes(kWholeTrades, [&](Desk& desk, ArmMode mode)
                {
      const std::string change = std::to_string(replaced) + "->" + std::to_string(replaced);
      replaced == ENTRY ? desk.at(90).send(mode) : desk.at(90).enter(mode);
      const auto asked = [&](double qty, double limitPrice) {
        return replaced == ENTRY ? desk.order(ENTRY, qty, limitPrice)
                                 : desk.exitLimit(TARGET, qty, limitPrice);
      };
      const double lastPrice = replaced == ENTRY ? 98.0 : 109.0;
      replaceAndAnswer(desk, asked(7.0, replaced == ENTRY ? 97.0 : 108.0), [&] {
        desk.exec.replaceOrder(replaced, asked(5.0, lastPrice));
      });
      EXPECT_EQ(desk.take(),
                (Trail{"REPLACE_ACCEPTED " + change, "REPLACED " + change, "REPLACED " + change}));
      ASSERT_NE(desk.exec.findOrder(replaced), nullptr);
      EXPECT_EQ(desk.exec.findOrder(replaced)->price, desk.price(lastPrice));
      EXPECT_EQ(desk.leftOf(replaced), 5.0); });
  }
}

// Many brackets under one id, on a price that jumps about, each of them
// cancelled at a random moment. After every event of the market the exits have
// sold no more than the entry bought, and no live exit can sell more than what
// is left.

namespace
{
struct RandomCancels
{
  static constexpr int kBrackets = 1000;

  std::mt19937 rng;
  double at{100.0};
  int64_t now{0};
  size_t seen{0};
  int64_t bought{0};
  int64_t sold{0};
  // Exits that traded after the cancel of their bracket was asked for.
  size_t raced{0};

  explicit RandomCancels(unsigned seed) : rng(seed) {}

  // The standard distributions differ between libraries.
  int pick(int from, int to)
  {
    return from +
           static_cast<int>(rng() % static_cast<unsigned>(to - from + 1));
  }

  void draw(Desk& desk)
  {
    BracketOrder& b = desk.bracket;
    b.entry.quantity = Quantity::fromDouble(0.5 * pick(1, 20));
    b.takeProfit.type = OrderType::LIMIT;
    b.takeProfit.triggerPrice = Price{};
    b.takeProfit.price = desk.price(100.0 + 0.5 * pick(1, 6));
    if (pick(0, 2) == 0)
    {
      b.takeProfit.type = OrderType::TAKE_PROFIT_LIMIT;
      b.takeProfit.triggerPrice = desk.price(100.0 + 0.5 * pick(1, 6));
    }
    const double trigger = 100.0 - 0.5 * pick(1, 10);
    b.stop.type = OrderType::STOP_MARKET;
    b.stop.price = Price{};
    b.stop.triggerPrice = desk.price(trigger);
    switch (pick(0, 2))
    {
      case 0:
        break;
      case 1:
        b.stop.type = OrderType::STOP_LIMIT;
        b.stop.price = desk.price(trigger + 0.5 * pick(-2, 2));
        break;
      case 2:
        b.stop.type = OrderType::LIMIT;
        b.stop.triggerPrice = Price{};
        b.stop.price = desk.price(100.0 + 0.5 * pick(1, 6));
        break;
    }
  }

  static void quiet(Desk& desk)
  {
    desk.levels({{90.0, 50.0}, {70.0, 50.0}}, {{110.0, 50.0}, {130.0, 1.0}});
  }

  void marketEvent(Desk& desk)
  {
    at = std::clamp(at + 0.5 * pick(-3, 3), 94.0, 106.0);
    const double qty = 0.25 * pick(1, 12);
    switch (pick(0, 9))
    {
      case 0:
        desk.levels({{at - 0.5, qty}}, {{at + 0.5, qty}, {130.0, 1.0}});
        quiet(desk);
        break;
      case 1:
        desk.step(at);
        quiet(desk);
        break;
      default:
        pick(0, 1) == 0 ? desk.lift(at, qty) : desk.print(at, qty);
        break;
    }
  }

  void check(Desk& desk, bool cancelled)
  {
    const auto& fills = desk.exec.fills();
    for (; seen < fills.size(); ++seen)
    {
      const bool isEntry = fills[seen].orderId == ENTRY;
      (isEntry ? bought : sold) += fills[seen].quantity.raw();
      raced += !isEntry && cancelled;
    }
    ASSERT_LE(sold, bought);
    for (const OrderId exit : {TARGET, STOP})
    {
      if (const std::optional<Order> live = desk.exec.orderAsRequested(exit))
      {
        ASSERT_LE(live->quantity.raw() - live->filledQuantity.raw(),
                  bought - sold)
            << "exit " << exit;
      }
    }
  }

  void oneBracket(Desk& desk)
  {
    constexpr int64_t kOthers[] = {0, 0, 7, 40};
    constexpr int64_t kCancels[] = {15, 45, 90, 200};
    desk.exec.setSubmitAckLatency(kOthers[pick(0, 3)], 0);
    desk.exec.setCancelAckLatency(kCancels[pick(0, 3)], 0);
    draw(desk);
    quiet(desk);
    at = 100.0;
    bought = 0;
    sold = 0;
    desk.exec.submitBracket(desk.bracket);
    ASSERT_EQ(firstOf(desk.take()), "SUBMITTED 9");

    const int cancelAt = pick(0, 25);
    const int again = pick(0, 2) == 0 ? cancelAt + pick(1, 5) : -1;
    const bool inCallback = pick(0, 3) == 0;
    bool cancelled = false;
    for (int i = 0; i < 50; ++i)
    {
      desk.at(now += 10);
      if (i == cancelAt && inCallback)
      {
        // From the next event of the bracket, whatever it is.
        desk.strategy = [&](const OrderEvent&)
        {
          cancelled = true;
          desk.cancel();
        };
      }
      else if (i == cancelAt || i == again)
      {
        cancelled = true;
        desk.cancel();
      }
      marketEvent(desk);
      ASSERT_NO_FATAL_FAILURE(check(desk, cancelled));
    }
    // An entry that nothing reached is still there when its callback never
    // came.
    desk.strategy = nullptr;
    desk.cancel();
    desk.at(now += 300).step(100.0);
    ASSERT_NO_FATAL_FAILURE(check(desk, cancelled));
    for (const OrderId leg : {ENTRY, TARGET, STOP})
    {
      ASSERT_FALSE(desk.exec.orderAsRequested(leg).has_value())
          << "leg " << leg;
    }
    const std::string state = desk.state();
    ASSERT_TRUE(state == "canceled" || (bought > 0 && (state == "tp_filled" ||
                                                       state == "stop_filled")))
        << state;
    if (bought > 0 && bought == sold)
    {
      ASSERT_NE(state, "canceled");
    }
    desk.events.clear();
  }
};
}  // namespace

TEST(BracketCancelInFlight, ARandomCancelNeverTurnsThePositionOver)
{
  size_t raced = 0;
  inBothModes(kEveryModel, [&](Desk& desk, ArmMode mode)
              {
    RandomCancels random(static_cast<unsigned>(desk.model) * 7 +
                         static_cast<unsigned>(desk.side) * 3 +
                         static_cast<unsigned>(mode));
    desk.exec.setBracketChildArmMode(mode);
    for (int i = 0; i < RandomCancels::kBrackets; ++i) {
      SCOPED_TRACE("bracket " + std::to_string(i));
      ASSERT_NO_FATAL_FAILURE(random.oneBracket(desk));
    }
    raced += random.raced; });
  EXPECT_GT(raced, 2500u);
}

// The same market, and a strategy that replaces every leg at random moments:
// under its id or under a new one, naming the order by an id that a replace
// still has to bring, with cancels of the leg and of the bracket on the way and
// outages in between, from the events too.

namespace
{
struct RandomReplaces : RandomCancels
{
  static constexpr int kReplacedBrackets = 250;
  static constexpr int64_t kNever = std::numeric_limits<int64_t>::max();

  struct Leg
  {
    // The id the leg has now, and every id asked for it.
    OrderId id{0};
    std::vector<OrderId> ids{};
    // When the first cancel of the leg has reached the venue.
    int64_t endsBy{kNever};
    bool isSent{false};
  };

  struct Seen
  {
    // Fills of an exit under an id of its replace, and with a cancel on its way.
    size_t soldRenamed{0};
    size_t soldLate{0};
    // Legs that ended by a cancel of an id a replace had still to bring.
    size_t endedAhead{0};
    // Cancels of a bracket with a replace of one of its legs on its way.
    size_t closedAhead{0};
    size_t duringOutage{0};
  };

  Desk& desk;
  Seen& total;
  std::array<Leg, 3> legs{};
  std::map<OrderId, int64_t> arrivesBy{};
  std::map<OrderId, int64_t> cancelledAhead{};
  std::set<OrderId> ended{};
  OrderId nextId{1000};
  int64_t replaceLatency{0};
  int64_t cancelLatency{0};
  int64_t submitLatency{0};
  int64_t outageFrom{kNever};
  int acts{0};
  bool inEvent{false};

  RandomReplaces(Desk& sim, Seen& counts, unsigned seed)
      : RandomCancels(seed), desk(sim), total(counts)
  {
    desk.exec.setVenueAvailability(&desk.venue);
  }

  Leg& legOf(OrderId id)
  {
    return *std::ranges::find_if(legs, [&](const Leg& leg)
                                 { return std::ranges::contains(leg.ids, id); });
  }
  bool isEntry(const Leg& leg) const { return &leg == &legs[0]; }
  bool isLive(OrderId id) const { return desk.exec.orderAsRequested(id).has_value(); }

  void count()
  {
    const auto& fills = desk.exec.fills();
    for (; seen < fills.size(); ++seen)
    {
      const Leg& leg = legOf(fills[seen].orderId);
      (isEntry(leg) ? bought : sold) += fills[seen].quantity.raw();
      if (!isEntry(leg))
      {
        total.soldRenamed += fills[seen].orderId != leg.ids.front();
        total.soldLate += leg.endsBy != kNever;
      }
    }
  }

  void drawLatencies()
  {
    constexpr int64_t kEach[] = {0, 15, 45, 90, 200};
    submitLatency = kEach[pick(0, 2)];
    replaceLatency = kEach[pick(0, 4)];
    cancelLatency = kEach[pick(0, 4)];
    desk.exec.setSubmitAckLatency(submitLatency, 0);
    desk.exec.setReplaceAckLatency(replaceLatency, 0);
    desk.exec.setCancelAckLatency(cancelLatency, 0);
  }

  // One of the ids of the leg, the newest more often than not.
  OrderId pickId(const Leg& leg)
  {
    const int last = static_cast<int>(leg.ids.size()) - 1;
    return leg.ids[static_cast<size_t>(pick(0, 2) == 0 ? pick(0, last) : last)];
  }

  void replace(Leg& leg)
  {
    const OrderId oldId = pickId(leg);
    const int64_t openQuarters = (bought - sold) / Quantity::fromDouble(0.25).raw();
    if (!isEntry(leg) && openQuarters == 0)
    {
      return;
    }
    const BracketLeg& asked = isEntry(leg)       ? desk.bracket.entry
                              : &leg == &legs[1] ? desk.bracket.takeProfit
                                                 : desk.bracket.stop;
    const double qty = 0.25 * pick(1, isEntry(leg) ? 40 : static_cast<int>(openQuarters));
    const bool renames = pick(0, 3) != 0;
    Order next = makeOrder(renames ? nextId++ : oldId, asked.type, asked.side, qty);
    const auto moved = [&](Price p)
    { return p.isZero() ? p : p + Price::fromDouble(0.5 * pick(-4, 4)); };
    next.price = moved(asked.price);
    next.triggerPrice = moved(asked.triggerPrice);
    if (renames)
    {
      leg.ids.push_back(next.id);
      arrivesBy[next.id] = std::max(now + replaceLatency, arrivesBy[oldId]);
    }
    desk.exec.replaceOrder(oldId, next);
  }

  // What an event asks for can wait for the next event of the market.
  int64_t reachesBy(OrderId id)
  {
    return std::max({now + cancelLatency, arrivesBy[id], now + (inEvent ? 1 : 0)});
  }

  void cancelLeg(Leg& leg)
  {
    const OrderId id = pickId(leg);
    if (isLive(id))
    {
      leg.endsBy = std::min(leg.endsBy, reachesBy(id));
    }
    else if (id > leg.id)
    {
      cancelledAhead.try_emplace(id, reachesBy(id));
    }
    desk.exec.cancelOrder(id);
  }

  void cancelBracket()
  {
    // The second cancel of a bracket sends nothing.
    const bool isFirst = desk.state() != "canceled";
    for (Leg& leg : legs)
    {
      if (isFirst && isLive(leg.id))
      {
        total.closedAhead += leg.endsBy == kNever && leg.ids.back() > leg.id;
        leg.endsBy = std::min(leg.endsBy, reachesBy(leg.id));
      }
    }
    desk.cancel();
  }

  void act()
  {
    count();
    const int what = pick(0, 19);
    Leg& leg = legs[static_cast<size_t>(pick(0, 2))];
    if (what < 14)
    {
      replace(leg);
    }
    else if (what < 18)
    {
      cancelLeg(leg);
    }
    else if (what == 18)
    {
      cancelBracket();
    }
  }

  void onEvent(const OrderEvent& ev)
  {
    const OrderId id = ev.order.id;
    count();
    switch (ev.status)
    {
      case Status::SUBMITTED:
      {
        Leg& leg = legOf(id);
        leg.isSent = true;
        arrivesBy[id] = now + submitLatency;
        if (leg.endsBy != kNever)
        {
          leg.endsBy = std::max(leg.endsBy, arrivesBy[id]);
        }
        break;
      }
      case Status::PARTIALLY_FILLED:
      case Status::FILLED:
        EXPECT_FALSE(ended.contains(id)) << "order " << id << " trades after its end";
        break;
      case Status::CANCELED:
        ended.insert(id);
        break;
      case Status::REPLACED:
      {
        Leg& leg = legOf(id);
        EXPECT_EQ(leg.id, id);
        leg.id = ev.newOrder.id;
        if (const auto cancel = cancelledAhead.find(leg.id); cancel != cancelledAhead.end())
        {
          ++total.endedAhead;
          leg.endsBy = std::min(leg.endsBy, cancel->second);
        }
        break;
      }
      default:
        break;
    }
    if (acts > 0 && pick(0, 3) == 0)
    {
      --acts;
      const bool wasInEvent = std::exchange(inEvent, true);
      act();
      inEvent = wasInEvent;
    }
  }

  void check()
  {
    count();
    ASSERT_LE(sold, bought);
    const BracketStatus status = desk.exec.bracketStatus(BRACKET);
    const std::array<OrderId, 3> told{status.entryOrderId, status.tpOrderId, status.stopOrderId};
    for (size_t i = 0; i < legs.size(); ++i)
    {
      const Leg& leg = legs[i];
      const bool isOver = leg.endsBy <= now && now < outageFrom;
      for (const OrderId id : leg.ids)
      {
        const std::optional<Order> live = desk.exec.orderAsRequested(id);
        if (!live)
        {
          continue;
        }
        ASSERT_FALSE(isOver) << "order " << id << " outlives its cancel";
        ASSERT_EQ(id, leg.id);
        if (!isEntry(leg))
        {
          ASSERT_EQ(id, told[i]);
          // One that an outage holds is cut, or dropped, when it goes out.
          if (leg.isSent)
          {
            ASSERT_LE(live->quantity.raw() - live->filledQuantity.raw(), bought - sold)
                << "exit " << id;
          }
        }
      }
    }
  }

  // Time for every request to arrive, with the strategy silent.
  void settle()
  {
    acts = 0;
    for (int i = 0; i < 4; ++i)
    {
      desk.at(now += 300).step(100.0);
      quiet(desk);
      ASSERT_NO_FATAL_FAILURE(check());
    }
  }

  void drawOutage()
  {
    outageFrom = kNever;
    if (pick(0, 1) == 0)
    {
      return;
    }
    constexpr OutageType kTypes[] = {OutageType::SubmitOnlyDown, OutageType::CancelOnlyDown,
                                     OutageType::Total};
    outageFrom = now + pick(1, 300);
    desk.venue.scheduleOutageEx(outageFrom, pick(50, 200), kTypes[pick(0, 2)],
                                pick(0, 4) == 0 ? OnOutage::CANCEL_ALL : OnOutage::HOLD);
  }

  void oneBracket()
  {
    draw(desk);
    quiet(desk);
    at = 100.0;
    bought = 0;
    sold = 0;
    seen = desk.exec.fills().size();
    arrivesBy.clear();
    cancelledAhead.clear();
    ended.clear();
    for (size_t i = 0; i < legs.size(); ++i)
    {
      legs[i] = Leg{.id = ENTRY + i, .ids = {ENTRY + i}};
    }
    drawLatencies();
    drawOutage();
    desk.strategy = [this](const OrderEvent& ev)
    { onEvent(ev); };
    acts = 0;
    desk.exec.submitBracket(desk.bracket);
    ASSERT_EQ(firstOf(desk.take()), "SUBMITTED 9");

    for (int i = 0; i < 50; ++i)
    {
      desk.at(now += 10);
      acts = 4;
      if (pick(0, 3) == 0)
      {
        drawLatencies();
        act();
        total.duringOutage += now >= outageFrom;
      }
      marketEvent(desk);
      ASSERT_NO_FATAL_FAILURE(check());
    }
    ASSERT_NO_FATAL_FAILURE(settle());
    outageFrom = kNever;
    ASSERT_NO_FATAL_FAILURE(check());
    cancelBracket();
    ASSERT_NO_FATAL_FAILURE(settle());
    for (const Leg& leg : legs)
    {
      for (const OrderId id : leg.ids)
      {
        ASSERT_FALSE(desk.listed(id)) << "order " << id;
      }
    }
    desk.events.clear();
  }
};
}  // namespace

TEST(BracketCancelInFlight, ARandomReplaceNeverTurnsThePositionOverNorOutlivesItsCancel)
{
  RandomReplaces::Seen total;
  inBothModes(kEveryModel, [&](Desk& desk, ArmMode mode)
              {
    RandomReplaces random(desk, total, static_cast<unsigned>(desk.model) * 7 +
                                           static_cast<unsigned>(desk.side) * 3 +
                                           static_cast<unsigned>(mode));
    desk.exec.setBracketChildArmMode(mode);
    for (int i = 0; i < RandomReplaces::kReplacedBrackets; ++i) {
      SCOPED_TRACE("bracket " + std::to_string(i));
      ASSERT_NO_FATAL_FAILURE(random.oneBracket());
      ASSERT_FALSE(testing::Test::HasFailure());
    } });
  EXPECT_GT(total.soldRenamed, 1000u);
  EXPECT_GT(total.soldLate, 500u);
  EXPECT_GT(total.endedAhead, 500u);
  EXPECT_GT(total.closedAhead, 1000u);
  EXPECT_GT(total.duringOutage, 20000u);
}
