/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A bracket whose entry or exits fill in parts: what the exits can still sell
// is what the entry bought less what they sold, and the venue keeps it so
// without a request of the strategy.

#include "lrvx/backtest/bracket_order.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <random>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
using ArmMode = SimulatedExecutor::BracketArmMode;

// The models that give an order alone at its price the whole of a trade.
constexpr QueueModel kWholeTrades[] = {
    QueueModel::TOB,
    QueueModel::FULL,
    QueueModel::PRO_RATA,
    QueueModel::PRO_RATA_WITH_FIFO,
    QueueModel::PRO_RATA_WITH_PRIORITY,
};
constexpr QueueModel kInTurn[] = {QueueModel::TOB, QueueModel::FULL};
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

Trail sorted(Trail trail)
{
  std::ranges::sort(trail);
  return trail;
}

// Written down for a bracket that buys at 100 with a target at 110 and a stop
// at 90; for one that sells every price is mirrored at 100.
struct Desk : SidedSimulator
{
  BracketOrder bracket;

  Desk(Side entrySide, QueueModel queueModel) : SidedSimulator(entrySide, queueModel)
  {
    bracket.bracketId = BRACKET;
    bracket.symbol = SYM;
    bracket.entry = {side, OrderType::LIMIT, price(100.0), Price{}, Quantity::fromDouble(10.0)};
    bracket.takeProfit = {exitSide(), OrderType::LIMIT, price(110.0), Price{},
                          Quantity::fromDouble(10.0)};
    bracket.stop = {exitSide(), OrderType::STOP_MARKET, Price{}, price(90.0),
                    Quantity::fromDouble(10.0)};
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
    EXPECT_EQ(take().front(), "FILLED 9 10@100 maker");
    EXPECT_EQ(leftOf(TARGET), 10.0);
    EXPECT_EQ(leftOf(STOP), 10.0);
  }

  // Trades that fill `qty` of the entry, of the target.
  void buyInPart(double qty) { print(100.0, qty); }
  void sellAtTarget(double qty) { lift(110.0, qty); }
  // The price falls to the stop.
  void fall() { print(90.0, 1.0); }

  Order exitLimit(OrderId id, double qty, double limitPrice) const
  {
    Order o = order(id, qty, limitPrice);
    o.side = exitSide();
    return o;
  }

  Order exitOn(OrderId id, OrderType type, double qty, double trigger,
               double limitPrice = 0.0) const
  {
    Order o = conditional(id, type, exitSide(), qty, 0.0);
    o.triggerPrice = price(trigger);
    if (limitPrice != 0.0)
    {
      o.price = price(limitPrice);
    }
    return o;
  }

  std::string state() const { return nameOf(exec.bracketStatus(BRACKET).state); }

  // What an order can still trade, on its way to the venue too.
  double leftOf(OrderId id) const
  {
    const std::optional<Order> o = exec.orderAsRequested(id);
    return o ? (o->quantity - o->filledQuantity).toDouble() : 0.0;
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

  // The size of the order after its last REPLACED since the last take().
  double replacedTo(OrderId id) const
  {
    double qty = 0.0;
    for (const auto& ev : events)
    {
      if (ev.status == OrderEventStatus::REPLACED && ev.newOrder.id == id)
      {
        qty = ev.newOrder.quantity.toDouble();
      }
    }
    return qty;
  }
};

void forEitherBracket(std::span<const QueueModel> models, const std::function<void(Desk&)>& test)
{
  for (const QueueModel model : models)
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(modelName(model)) + (side == Side::BUY ? ", buy" : ", sell"));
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
    SCOPED_TRACE(mode == ArmMode::OnFullFill ? "on full fill" : "on partial fill");
    forEitherBracket(models, [&](Desk& desk)
                     { test(desk, mode); });
  }
}
}  // namespace

// One exit fills in part.

TEST(BracketPartialFills, TheStopIsCutToWhatTheTargetLeft)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);

                desk.sellAtTarget(4.0);
                ASSERT_EQ(desk.trail().size(), 2u) << ::testing::PrintToString(desk.trail());
                const OrderEvent replaced = desk.events.back();
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
                EXPECT_EQ(replaced.newOrder.quantity.toDouble(), 6.0);
                EXPECT_EQ(replaced.newOrder.filledQuantity.raw(), 0);
                EXPECT_EQ(replaced.newOrder.type, OrderType::STOP_MARKET);
                EXPECT_EQ(replaced.newOrder.triggerPrice, desk.price(90.0));
                EXPECT_EQ(replaced.order.quantity.toDouble(), 10.0);
                EXPECT_EQ(desk.leftOf(TARGET), 6.0);
                EXPECT_EQ(desk.leftOf(STOP), 6.0);
                EXPECT_EQ(desk.state(), "entry_filled");

                desk.fall();
                EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker", "CANCELED 10"}));
                EXPECT_EQ(desk.position(), 0.0);
                EXPECT_EQ(desk.state(), "stop_filled");
                EXPECT_FALSE(desk.listed(TARGET));
              });
}

TEST(BracketPartialFills, TheTargetClosesTheEntryInSeveralParts)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.sellAtTarget(4.0);
                EXPECT_EQ(desk.replacedTo(STOP), 6.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
                desk.sellAtTarget(3.0);
                EXPECT_EQ(desk.replacedTo(STOP), 3.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 3@110 maker", "REPLACED 11->11"}));
                EXPECT_EQ(desk.state(), "entry_filled");

                desk.sellAtTarget(5.0);
                EXPECT_EQ(desk.take(), (Trail{"FILLED 10 3@110 maker", "CANCELED 11"}));
                EXPECT_EQ(desk.position(), 0.0);
                EXPECT_EQ(desk.state(), "tp_filled");

                desk.fall();
                EXPECT_EQ(desk.take(), kNothing);
              });
}

TEST(BracketPartialFills, TheTargetIsCutToWhatAStopLimitLeft)
{
  // The stop is reached at 90 and rests at 91, above the market.
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.bracket.stop.type = OrderType::STOP_LIMIT;
                desk.bracket.stop.price = desk.price(91.0);
                desk.enter(mode);
                desk.levels({{89.0, 50.0}}, {{92.0, 50.0}, {120.0, 50.0}});
                desk.fall();
                EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11"}));

                desk.lift(91.0, 4.0);
                EXPECT_EQ(desk.replacedTo(TARGET), 6.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 11 4@91 maker", "REPLACED 10->10"}));
                EXPECT_EQ(desk.leftOf(TARGET), 6.0);
                EXPECT_EQ(desk.leftOf(STOP), 6.0);
                EXPECT_EQ(desk.state(), "entry_filled");

                desk.lift(91.0, 6.0);
                EXPECT_EQ(desk.take(), (Trail{"FILLED 11 6@91 maker", "CANCELED 10"}));
                EXPECT_EQ(desk.position(), 0.0);
                EXPECT_EQ(desk.state(), "stop_filled");
              });
}

TEST(BracketPartialFills, BothExitsFillInPart)
{
  forEitherBracket(
      kWholeTrades,
      [](Desk& desk)
      {
        desk.bracket.stop.type = OrderType::STOP_LIMIT;
        desk.bracket.stop.price = desk.price(91.0);
        desk.enter();
        desk.sellAtTarget(4.0);
        desk.levels({{89.0, 50.0}}, {{92.0, 50.0}, {120.0, 50.0}});
        desk.fall();
        EXPECT_EQ(desk.take(),
                  (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11", "TRIGGERED 11"}));

        // The target has 6 left of its 10; its new size is what it has left.
        desk.lift(91.0, 2.0);
        EXPECT_EQ(desk.replacedTo(TARGET), 4.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 11 2@91 maker", "REPLACED 10->10"}));
        EXPECT_EQ(desk.leftOf(TARGET), 4.0);
        EXPECT_EQ(desk.leftOf(STOP), 4.0);

        // A jump through both: the target trades first and closes the entry.
        desk.levels({{111.0, 50.0}}, {{112.0, 50.0}});
        EXPECT_EQ(desk.take(), (Trail{"FILLED 10 4@110 maker", "CANCELED 11"}));
        EXPECT_EQ(desk.position(), 0.0);
        EXPECT_EQ(desk.state(), "tp_filled");
      });
}

TEST(BracketPartialFills, ExitsOfEveryType)
{
  struct Target
  {
    const char* name;
    OrderType type;
    double trigger;
    double limitPrice;
    std::string at;
  };
  struct Stop
  {
    const char* name;
    OrderType type;
    double limitPrice;
  };
  const Target targets[] = {
      {"limit", OrderType::LIMIT, 0.0, 110.0, "110"},
      {"take profit limit", OrderType::TAKE_PROFIT_LIMIT, 109.0, 110.0, "110"},
  };
  const Stop stops[] = {
      {"stop market", OrderType::STOP_MARKET, 0.0},
      {"stop limit", OrderType::STOP_LIMIT, 85.0},
  };
  for (const Target& target : targets)
  {
    for (const Stop& stop : stops)
    {
      SCOPED_TRACE(std::string(target.name) + ", " + stop.name);
      forEitherBracket(
          kWholeTrades,
          [&](Desk& desk)
          {
            desk.bracket.takeProfit.type = target.type;
            desk.bracket.takeProfit.price = desk.price(target.limitPrice);
            if (target.trigger != 0.0)
            {
              desk.bracket.takeProfit.triggerPrice = desk.price(target.trigger);
            }
            desk.bracket.stop.type = stop.type;
            if (stop.limitPrice != 0.0)
            {
              desk.bracket.stop.price = desk.price(stop.limitPrice);
            }
            desk.enter();
            desk.lift(109.0, 1.0);
            desk.take();

            desk.sellAtTarget(4.0);
            EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
            EXPECT_EQ(desk.leftOf(STOP), 6.0);
            desk.fall();
            EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker", "CANCELED 10"}));
            EXPECT_EQ(desk.position(), 0.0);
            EXPECT_EQ(desk.state(), "stop_filled");
          });
    }
  }
}

TEST(BracketPartialFills, ATrailingStopIsCutAndGoesOnTrailing)
{
  // A leg has no offset: the strategy sets it on the live exit.
  for (const QueueModel model : kInTurn)
  {
    SCOPED_TRACE(modelName(model));
    Desk desk(Side::BUY, model);
    desk.bracket.stop = {Side::SELL, OrderType::TRAILING_STOP, Price{}, Price{},
                         Quantity::fromDouble(10.0)};
    desk.enter();
    Order trail = trailing(STOP, Side::SELL, 10.0, 5.0);
    trail.triggerPrice = Price::fromDouble(95.0);
    desk.exec.replaceOrder(STOP, trail);
    EXPECT_EQ(desk.take(), (Trail{"REPLACED 11->11"}));

    desk.sellAtTarget(4.0);
    EXPECT_EQ(desk.replacedTo(STOP), 6.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11",
                                  "TRAILING_UPDATED 11 @105"}));

    // The trigger it has reached goes with it.
    desk.sellAtTarget(1.0);
    ASSERT_EQ(desk.events.back().status, OrderEventStatus::REPLACED);
    EXPECT_EQ(desk.events.back().newOrder.triggerPrice, Price::fromDouble(105.0));
    EXPECT_EQ(desk.replacedTo(STOP), 5.0);
    EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 1@110 maker", "REPLACED 11->11"}));

    desk.quietBook();
    desk.lift(106.0, 1.0);
    EXPECT_EQ(desk.take(), kNothing);
    desk.print(104.0, 1.0);
    EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 5@99 taker", "CANCELED 10"}));
    EXPECT_EQ(desk.position(), 0.0);
    EXPECT_EQ(desk.state(), "stop_filled");
  }
}

TEST(BracketPartialFills, TheCutIsNoRequest)
{
  for (const OutageType outage :
       {OutageType::SubmitOnlyDown, OutageType::CancelOnlyDown, OutageType::SlowDegradation})
  {
    forEitherBracket(kWholeTrades,
                     [&](Desk& desk)
                     {
                       desk.exec.setVenueAvailability(&desk.venue);
                       desk.venue.scheduleOutageEx(100, 100, outage, OnOutage::HOLD);
                       desk.at(50).enter();
                       desk.exec.setSubmitAckLatency(1000, 0);
                       desk.exec.setCancelAckLatency(1000, 0);
                       desk.exec.setReplaceAckLatency(1000, 0);
                       desk.exec.setRateLimitPolicy(budget(1));

                       desk.at(110).sellAtTarget(4.0);
                       EXPECT_EQ(desk.take(),
                                 (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
                       EXPECT_EQ(desk.leftOf(STOP), 6.0);
                       EXPECT_EQ(spent(desk), 0u);

                       desk.sellAtTarget(6.0);
                       EXPECT_EQ(desk.take(), (Trail{"FILLED 10 6@110 maker", "CANCELED 11"}));
                       EXPECT_EQ(spent(desk), 0u);
                     });
  }
}

TEST(BracketPartialFills, TheCutExitKeepsItsPlaceInTheQueue)
{
  // Both exits are limits, at 110 and at 112, with 3 in front of the second
  // and an order of the strategy's own behind it.
  forEitherBracket(
      kInTurn,
      [](Desk& desk)
      {
        desk.bracket.stop = {desk.exitSide(), OrderType::LIMIT, desk.price(112.0), Price{},
                             Quantity::fromDouble(10.0)};
        desk.exec.submitBracket(desk.bracket);
        desk.levels({{99.0, 50.0}}, {{101.0, 50.0}, {112.0, 3.0}, {120.0, 50.0}});
        desk.print(99.5, 10.0);
        desk.take();
        desk.rest(desk.exitLimit(50, 5.0, 112.0));

        desk.sellAtTarget(4.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
        desk.exec.cancelOrder(TARGET);
        EXPECT_EQ(desk.take(), (Trail{"CANCELED 10"}));
        EXPECT_EQ(desk.state(), "entry_filled");

        desk.lift(112.0, 10.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 11 6@112 maker", "PARTIALLY_FILLED 50 1@112 maker"}));
        EXPECT_EQ(desk.state(), "stop_filled");
      });
}

// The entry goes on filling.

TEST(BracketPartialFills, AFurtherFillOfTheEntryAddsToBothExits)
{
  forEitherBracket(
      kWholeTrades,
      [](Desk& desk)
      {
        desk.send(ArmMode::OnPartialFill);
        desk.buyInPart(4.0);
        EXPECT_EQ(desk.take(),
                  (Trail{"PARTIALLY_FILLED 9 4@100 maker", "SUBMITTED 10", "ACCEPTED 10",
                         "SUBMITTED 11", "ACCEPTED 11", "PENDING_TRIGGER 11"}));
        EXPECT_EQ(desk.leftOf(TARGET), 4.0);
        EXPECT_EQ(desk.leftOf(STOP), 4.0);
        EXPECT_EQ(desk.exec.bracketStatus(BRACKET).entryFilled.toDouble(), 4.0);

        desk.sellAtTarget(1.0);
        EXPECT_EQ(desk.replacedTo(STOP), 3.0);
        EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 1@110 maker", "REPLACED 11->11"}));

        desk.buyInPart(6.0);
        EXPECT_EQ(desk.replacedTo(TARGET), 9.0);
        EXPECT_EQ(desk.replacedTo(STOP), 9.0);
        EXPECT_EQ(sorted(desk.take()),
                  (Trail{"FILLED 9 6@100 maker", "REPLACED 10->10", "REPLACED 11->11"}));
        EXPECT_EQ(desk.leftOf(TARGET), 9.0);
        EXPECT_EQ(desk.leftOf(STOP), 9.0);
        EXPECT_EQ(desk.exec.bracketStatus(BRACKET).entryFilled.toDouble(), 10.0);
        EXPECT_EQ(desk.state(), "entry_filled");

        desk.fall();
        EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 9@90 taker", "CANCELED 10"}));
        EXPECT_EQ(desk.position(), 0.0);
        EXPECT_EQ(desk.state(), "stop_filled");
      });
}

TEST(BracketPartialFills, GrowingIsNoRequest)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.exec.setVenueAvailability(&desk.venue);
                     desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown,
                                                 OnOutage::HOLD);
                     desk.at(50).send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.take();
                     desk.exec.setSubmitAckLatency(1000, 0);
                     desk.exec.setReplaceAckLatency(1000, 0);
                     desk.exec.setRateLimitPolicy(budget(1));

                     desk.at(110).buyInPart(6.0);
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"FILLED 9 6@100 maker", "REPLACED 10->10", "REPLACED 11->11"}));
                     EXPECT_EQ(desk.leftOf(TARGET), 10.0);
                     EXPECT_EQ(desk.leftOf(STOP), 10.0);
                     EXPECT_EQ(spent(desk), 0u);
                   });
}

TEST(BracketPartialFills, TheGrownExitGoesToTheBackOfItsQueue)
{
  forEitherBracket(
      kInTurn,
      [](Desk& desk)
      {
        desk.send(ArmMode::OnPartialFill);
        desk.buyInPart(4.0);
        desk.take();
        desk.rest(desk.exitLimit(50, 5.0, 110.0));
        desk.buyInPart(2.0);
        desk.take();
        EXPECT_EQ(desk.leftOf(TARGET), 6.0);

        desk.sellAtTarget(7.0);
        EXPECT_EQ(desk.take(), (Trail{"FILLED 50 5@110 maker", "PARTIALLY_FILLED 10 2@110 maker",
                                      "REPLACED 11->11"}));
      });
}

TEST(BracketPartialFills, TheRestOfTheEntryEndsWithTheBracket)
{
  // The exits sold all that the entry had bought.
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.take();

                     desk.sellAtTarget(4.0);
                     const Trail trail = desk.take();
                     ASSERT_FALSE(trail.empty());
                     EXPECT_EQ(trail.front(), "FILLED 10 4@110 maker");
                     EXPECT_EQ(sorted(trail),
                               (Trail{"CANCELED 11", "CANCELED 9", "FILLED 10 4@110 maker"}));
                     EXPECT_EQ(desk.state(), "tp_filled");

                     desk.print(95.0, 50.0);
                     desk.fall();
                     EXPECT_EQ(desk.take(), kNothing);
                     EXPECT_EQ(desk.position(), 0.0);
                   });
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     // The trade that buys the first part reaches the stop.
                     desk.bracket.stop.triggerPrice = desk.price(100.5);
                     desk.send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     const Trail trail = desk.take();
                     EXPECT_EQ(sorted(without(trail, {"SUBMITTED", "ACCEPTED", "PENDING_TRIGGER"})),
                               (Trail{"CANCELED 10", "CANCELED 9", "FILLED 11 4@99 taker",
                                      "PARTIALLY_FILLED 9 4@100 maker", "TRIGGERED 11"}));
                     EXPECT_EQ(desk.state(), "stop_filled");
                     EXPECT_EQ(desk.position(), 0.0);
                   });
}

TEST(BracketPartialFills, OnFullFillAPartlyFilledEntryArmsNothing)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.send(ArmMode::OnFullFill);
                     desk.buyInPart(4.0);
                     EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 4@100 maker"}));
                     EXPECT_EQ(desk.state(), "pending_entry");
                     desk.buyInPart(6.0);
                     EXPECT_EQ(desk.take(),
                               (Trail{"FILLED 9 6@100 maker", "SUBMITTED 10", "ACCEPTED 10",
                                      "SUBMITTED 11", "ACCEPTED 11", "PENDING_TRIGGER 11"}));
                     EXPECT_EQ(desk.leftOf(TARGET), 10.0);
                     EXPECT_EQ(desk.leftOf(STOP), 10.0);
                   });
}

// An exit on its way.

TEST(BracketPartialFills, AnExitInFlightIsCutBeforeItArrives)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.at(100);
                // The target is at the venue, the stop needs 50 more.
                desk.strategy = [&](const OrderEvent& ev)
                {
                  if (ev.order.id == TARGET && ev.status == OrderEventStatus::ACCEPTED)
                  {
                    desk.exec.setSubmitAckLatency(50, 0);
                  }
                };
                desk.enter(mode);

                desk.at(120).sellAtTarget(4.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker"}));
                EXPECT_EQ(desk.leftOf(STOP), 6.0);
                EXPECT_EQ(desk.state(), "entry_filled");

                desk.at(150).quietBook();
                EXPECT_EQ(desk.take(), (Trail{"ACCEPTED 11", "PENDING_TRIGGER 11"}));
                EXPECT_EQ(desk.leftOf(STOP), 6.0);
                desk.fall();
                EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker", "CANCELED 10"}));
                EXPECT_EQ(desk.position(), 0.0);
                EXPECT_EQ(desk.state(), "stop_filled");
              });
}

TEST(BracketPartialFills, ExitsInFlightGrowBeforeTheyArrive)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.exec.setSubmitAckLatency(50, 0);
                     desk.at(100).buyInPart(4.0);
                     EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 9 4@100 maker",
                                                   "SUBMITTED 10", "SUBMITTED 11"}));
                     desk.at(120).buyInPart(6.0);
                     EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker"}));

                     desk.at(150).quietBook();
                     EXPECT_EQ(desk.take(), (Trail{"ACCEPTED 10", "ACCEPTED 11", "PENDING_TRIGGER 11"}));
                     EXPECT_EQ(desk.leftOf(TARGET), 10.0);
                     EXPECT_EQ(desk.leftOf(STOP), 10.0);
                   });
}

TEST(BracketPartialFills, AnExitHeldByAnOutageIsCutBeforeItIsSent)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
                desk.at(110);
                // The venue stops taking orders between the two exits.
                desk.strategy = [&](const OrderEvent& ev)
                {
                  if (ev.order.id == TARGET && ev.status == OrderEventStatus::ACCEPTED)
                  {
                    desk.exec.setVenueAvailability(&desk.venue);
                  }
                };
                desk.enter(mode);

                desk.at(120).sellAtTarget(4.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker"}));
                EXPECT_EQ(desk.leftOf(STOP), 6.0);

                desk.at(200).quietBook();
                EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 11", "ACCEPTED 11", "PENDING_TRIGGER 11"}));
                desk.fall();
                EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 6@90 taker", "CANCELED 10"}));
                EXPECT_EQ(desk.position(), 0.0);
              });
}

TEST(BracketPartialFills, ExitsHeldByAnOutageGrowBeforeTheyAreSent)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.exec.setVenueAvailability(&desk.venue);
                     desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown,
                                                 OnOutage::HOLD);
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.at(110).buyInPart(4.0);
                     desk.at(120).buyInPart(6.0);
                     EXPECT_EQ(desk.take(),
                               (Trail{"PARTIALLY_FILLED 9 4@100 maker", "FILLED 9 6@100 maker"}));

                     desk.at(200).quietBook();
                     EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 10", "ACCEPTED 10", "SUBMITTED 11",
                                                   "ACCEPTED 11", "PENDING_TRIGGER 11"}));
                     EXPECT_EQ(desk.leftOf(TARGET), 10.0);
                     EXPECT_EQ(desk.leftOf(STOP), 10.0);
                   });
}

TEST(BracketPartialFills, ExitsHeldForTheNextBarGrowBeforeTheyAreSent)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.at(100).inBarCallback([&]
                                                { desk.buyInPart(4.0); });
                     desk.buyInPart(6.0);
                     EXPECT_EQ(desk.take(),
                               (Trail{"PARTIALLY_FILLED 9 4@100 maker", "FILLED 9 6@100 maker"}));

                     desk.at(200).flatBar(100.0);
                     EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 10", "ACCEPTED 10", "SUBMITTED 11",
                                                   "ACCEPTED 11", "PENDING_TRIGGER 11"}));
                     EXPECT_EQ(desk.leftOf(TARGET), 10.0);
                     EXPECT_EQ(desk.leftOf(STOP), 10.0);
                   });
}

TEST(BracketPartialFills, TheBracketThatEndsTakesTheExitInFlightWithIt)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(100);
                     desk.strategy = [&](const OrderEvent& ev)
                     {
                       if (ev.order.id == TARGET && ev.status == OrderEventStatus::ACCEPTED)
                       {
                         desk.exec.setSubmitAckLatency(50, 0);
                       }
                     };
                     desk.enter();
                     desk.at(120).sellAtTarget(4.0);
                     desk.at(130).sellAtTarget(6.0);
                     EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker",
                                                   "FILLED 10 6@110 maker", "CANCELED 11"}));
                     EXPECT_EQ(desk.state(), "tp_filled");
                     desk.at(150).quietBook();
                     desk.fall();
                     EXPECT_EQ(desk.take(), kNothing);
                     EXPECT_EQ(desk.position(), 0.0);
                   });
}

// What the strategy did to the exits.

TEST(BracketPartialFills, AnExitTheStrategyCanceledLeavesTheOther)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.enter();
                     desk.exec.cancelOrder(TARGET);
                     EXPECT_EQ(desk.take(), (Trail{"CANCELED 10"}));
                     EXPECT_EQ(desk.state(), "entry_filled");
                     EXPECT_EQ(desk.leftOf(STOP), 10.0);
                     desk.fall();
                     EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker"}));
                     EXPECT_EQ(desk.state(), "stop_filled");
                   });
}

TEST(BracketPartialFills, ACanceledExitIsNotReportedAgain)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.enter();
                     desk.exec.cancelOrder(STOP);
                     desk.take();
                     desk.sellAtTarget(4.0);
                     EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker"}));
                     EXPECT_EQ(desk.state(), "entry_filled");
                     desk.sellAtTarget(6.0);
                     EXPECT_EQ(desk.take(), (Trail{"FILLED 10 6@110 maker"}));
                     EXPECT_EQ(desk.state(), "tp_filled");
                   });
}

TEST(BracketPartialFills, ACanceledExitIsNotSentAgainWhenTheEntryFillsMore)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.exec.cancelOrder(TARGET);
                     desk.take();

                     desk.buyInPart(6.0);
                     EXPECT_EQ(desk.replacedTo(STOP), 10.0);
                     EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker", "REPLACED 11->11"}));
                     EXPECT_FALSE(desk.listed(TARGET));
                     desk.fall();
                     EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 10@90 taker"}));
                     EXPECT_EQ(desk.position(), 0.0);
                   });
}

TEST(BracketPartialFills, ARefusedExitIsNeitherSentAgainNorReported)
{
  // The entry and the target use up the limit, the stop is refused.
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.exec.setRateLimitPolicy(budget(2, 1000));
                     desk.at(100).send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     EXPECT_EQ(desk.take(),
                               (Trail{"PARTIALLY_FILLED 9 4@100 maker", "SUBMITTED 10",
                                      "ACCEPTED 10", "REJECTED_RATE_LIMIT 11"}));

                     desk.at(5000).sellAtTarget(1.0);
                     EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 1@110 maker"}));
                     EXPECT_EQ(desk.state(), "entry_filled");
                     desk.buyInPart(6.0);
                     EXPECT_EQ(desk.replacedTo(TARGET), 9.0);
                     EXPECT_EQ(desk.take(), (Trail{"FILLED 9 6@100 maker", "REPLACED 10->10"}));
                     EXPECT_FALSE(desk.listed(STOP));

                     desk.sellAtTarget(9.0);
                     EXPECT_EQ(desk.take(), (Trail{"FILLED 10 9@110 maker"}));
                     EXPECT_EQ(desk.state(), "tp_filled");
                   });
}

TEST(BracketPartialFills, AnExitTheStrategyMadeSmallerLeavesTheRestToTheOther)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 3.0, 110.0));
                EXPECT_EQ(desk.take(), (Trail{"REPLACED 10->10"}));
                EXPECT_EQ(desk.leftOf(STOP), 10.0);

                desk.sellAtTarget(3.0);
                EXPECT_EQ(desk.replacedTo(STOP), 7.0);
                EXPECT_EQ(desk.take(), (Trail{"FILLED 10 3@110 maker", "REPLACED 11->11"}));
                EXPECT_EQ(desk.state(), "entry_filled");

                desk.fall();
                EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 11", "FILLED 11 7@90 taker"}));
                EXPECT_EQ(desk.position(), 0.0);
                EXPECT_EQ(desk.state(), "stop_filled");
              });
}

TEST(BracketPartialFills, AnExitWithNoMoreLeftThanThePositionIsNotTouched)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.exec.replaceOrder(
                    STOP, desk.exitOn(STOP, OrderType::STOP_MARKET, 6.0, 90.0));
                desk.take();

                desk.sellAtTarget(1.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 1@110 maker"}));
                desk.sellAtTarget(3.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 3@110 maker"}));
                EXPECT_EQ(desk.leftOf(STOP), 6.0);

                desk.sellAtTarget(2.0);
                EXPECT_EQ(desk.replacedTo(STOP), 4.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 2@110 maker", "REPLACED 11->11"}));
                EXPECT_EQ(desk.state(), "entry_filled");
              });
}

TEST(BracketPartialFills, AnExitTheStrategyMadeSmallerStaysThatMuchSmaller)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 3.0, 110.0));
                     desk.take();

                     desk.buyInPart(6.0);
                     EXPECT_EQ(desk.replacedTo(TARGET), 9.0);
                     EXPECT_EQ(desk.replacedTo(STOP), 10.0);
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"FILLED 9 6@100 maker", "REPLACED 10->10", "REPLACED 11->11"}));

                     desk.sellAtTarget(9.0);
                     EXPECT_EQ(desk.take(), (Trail{"FILLED 10 9@110 maker", "REPLACED 11->11"}));
                     EXPECT_EQ(desk.leftOf(STOP), 1.0);
                     EXPECT_EQ(desk.state(), "entry_filled");
                   });
}

TEST(BracketPartialFills, TheLastLiveExitEndsTheBracket)
{
  // It is smaller than the position, and there is no other.
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.exec.cancelOrder(STOP);
                desk.exec.replaceOrder(TARGET, desk.exitLimit(TARGET, 3.0, 110.0));
                desk.take();
                desk.sellAtTarget(2.0);
                EXPECT_EQ(desk.state(), "entry_filled");
                desk.sellAtTarget(1.0);
                EXPECT_EQ(desk.take(),
                          (Trail{"PARTIALLY_FILLED 10 2@110 maker", "FILLED 10 1@110 maker"}));
                EXPECT_EQ(desk.state(), "tp_filled");
                EXPECT_EQ(desk.position(), 7.0);
              });
}

TEST(BracketPartialFills, ExitsAreFollowedUnderTheirNewIds)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.exec.replaceOrder(TARGET, desk.exitLimit(20, 10.0, 109.0));
                desk.exec.replaceOrder(STOP, desk.exitOn(21, OrderType::STOP_MARKET, 10.0, 92.0));
                EXPECT_EQ(desk.take(), (Trail{"REPLACED 10->20", "REPLACED 11->21"}));

                desk.lift(109.0, 4.0);
                EXPECT_EQ(desk.replacedTo(21), 6.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 20 4@109 maker", "REPLACED 21->21"}));
                desk.print(92.0, 1.0);
                EXPECT_EQ(desk.take(), (Trail{"TRIGGERED 21", "FILLED 21 6@92 taker", "CANCELED 20"}));
                EXPECT_EQ(desk.position(), 0.0);
                EXPECT_EQ(desk.state(), "stop_filled");
              });
}

TEST(BracketPartialFills, AReplacementOfAReplacementOnItsWayIsCutToWhatIsLeft)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.at(90).enter(mode);
                desk.exec.setReplaceAckLatency(50, 0);
                desk.at(100).exec.replaceOrder(
                    STOP, desk.exitOn(21, OrderType::STOP_MARKET, 8.0, 92.0));
                desk.at(110).exec.replaceOrder(
                    21, desk.exitOn(22, OrderType::STOP_MARKET, 9.0, 93.0));
                desk.at(120).sellAtTarget(4.0);
                desk.take();
                desk.at(150).quietBook();
                EXPECT_EQ(desk.leftOf(21), 6.0);
                desk.at(160).quietBook();
                EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 11->21", "REPLACED 11->21",
                                              "REPLACE_ACCEPTED 21->22", "REPLACED 21->22"}));
                EXPECT_EQ(desk.leftOf(22), 6.0);
                desk.print(92.0, 1.0);
                EXPECT_EQ(desk.take(),
                          (Trail{"TRIGGERED 22", "FILLED 22 6@93 taker", "CANCELED 10"}));
              });
}

TEST(BracketPartialFills, AReplacementOnItsWayIsCutToWhatIsLeft)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.at(90).enter(mode);
                desk.exec.setReplaceAckLatency(50, 0);
                desk.at(100).exec.replaceOrder(
                    STOP, desk.exitOn(21, OrderType::STOP_MARKET, 8.0, 92.0));
                EXPECT_EQ(desk.take(), (Trail{"REPLACE_SUBMITTED 11->21"}));

                desk.at(120).sellAtTarget(4.0);
                EXPECT_EQ(desk.replacedTo(STOP), 6.0);
                EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
                desk.at(150).quietBook();
                EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 11->21", "REPLACED 11->21"}));
                EXPECT_EQ(desk.leftOf(21), 6.0);
                desk.print(92.0, 1.0);
                EXPECT_EQ(desk.take(),
                          (Trail{"TRIGGERED 21", "FILLED 21 6@92 taker", "CANCELED 10"}));
                EXPECT_EQ(desk.state(), "stop_filled");
              });
}

TEST(BracketPartialFills, AReplacementHeldByAnOutageIsCutToWhatIsLeft)
{
  // The second one names the exit by the id it gets, or by the one it has.
  for (const OrderId second : {OrderId{0}, OrderId{21}, STOP})
  {
    const bool twice = second != 0;
    SCOPED_TRACE("replaced again as " + std::to_string(second));
    inBothModes(kWholeTrades,
                [&](Desk& desk, ArmMode mode)
                {
                  desk.exec.setVenueAvailability(&desk.venue);
                  desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
                  desk.at(90).enter(mode);
                  desk.at(110).exec.replaceOrder(
                      STOP, desk.exitOn(21, OrderType::STOP_MARKET, 10.0, 92.0));
                  if (twice)
                  {
                    desk.exec.replaceOrder(second,
                                           desk.exitOn(22, OrderType::STOP_MARKET, 10.0, 93.0));
                  }
                  EXPECT_EQ(desk.take(), kNothing);

                  desk.at(120).sellAtTarget(4.0);
                  EXPECT_EQ(desk.take(),
                            (Trail{"PARTIALLY_FILLED 10 4@110 maker", "REPLACED 11->11"}));
                  desk.at(200).quietBook();
                  EXPECT_EQ(desk.take(), twice ? (Trail{"REPLACED 11->21", "REPLACED 21->22"})
                                               : (Trail{"REPLACED 11->21"}));
                  EXPECT_EQ(desk.leftOf(twice ? 22 : 21), 6.0);
                });
  }
}

TEST(BracketPartialFills, AReplacementOnItsWayGrowsByWhatIsStillHeld)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.exec.setReplaceAckLatency(50, 0);
                     desk.at(100).exec.replaceOrder(TARGET, desk.exitLimit(20, 4.0, 109.0));
                     desk.at(110).sellAtTarget(1.0);
                     desk.at(120).buyInPart(6.0);
                     desk.at(150).quietBook();
                     EXPECT_EQ(desk.leftOf(20), 9.0);
                     EXPECT_EQ(desk.leftOf(STOP), 9.0);
                   });
}

TEST(BracketPartialFills, AReplacementOnItsWayGrowsByTheSameAmount)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.take();
                     desk.exec.setReplaceAckLatency(50, 0);
                     desk.at(100).exec.replaceOrder(TARGET, desk.exitLimit(20, 4.0, 109.0));

                     desk.at(120).buyInPart(6.0);
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"FILLED 9 6@100 maker", "REPLACED 10->10", "REPLACED 11->11",
                                      "REPLACE_SUBMITTED 10->20"}));
                     EXPECT_EQ(desk.leftOf(TARGET), 10.0);
                     desk.at(150).quietBook();
                     EXPECT_EQ(desk.take(), (Trail{"REPLACE_ACCEPTED 10->20", "REPLACED 10->20"}));
                     EXPECT_EQ(desk.leftOf(20), 10.0);
                   });
}

// cancelBracket.

TEST(BracketPartialFills, CancelTakesTheEntryThatWaits)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.send(mode);
                desk.exec.cancelBracket(BRACKET);
                EXPECT_EQ(desk.take(), (Trail{"CANCELED 9"}));
                EXPECT_EQ(desk.state(), "canceled");
                desk.print(99.5, 10.0);
                EXPECT_EQ(desk.take(), kNothing);
              });
}

TEST(BracketPartialFills, CancelTakesBothExits)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.sellAtTarget(4.0);
                desk.take();
                desk.exec.cancelBracket(BRACKET);
                EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 10", "CANCELED 11"}));
                EXPECT_EQ(desk.state(), "canceled");
                EXPECT_EQ(desk.position(), 6.0);
                desk.fall();
                EXPECT_EQ(desk.take(), kNothing);
              });
}

TEST(BracketPartialFills, CancelTakesTheRestOfTheEntryToo)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.take();
                     desk.exec.cancelBracket(BRACKET);
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"CANCELED 10", "CANCELED 11", "CANCELED 9"}));
                     EXPECT_EQ(desk.state(), "canceled");
                     desk.print(95.0, 50.0);
                     EXPECT_EQ(desk.take(), kNothing);
                     EXPECT_EQ(desk.position(), 4.0);
                   });
}

TEST(BracketPartialFills, CancelTakesOnlyWhatIsLive)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.exec.cancelOrder(STOP);
                     desk.take();
                     desk.exec.setRateLimitPolicy(budget(5));
                     desk.exec.cancelBracket(BRACKET);
                     EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 10", "CANCELED 9"}));
                     EXPECT_EQ(spent(desk), 2u);
                     EXPECT_EQ(desk.state(), "canceled");
                   });
}

TEST(BracketPartialFills, CancelOfABracketThatHasEndedDoesNothing)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.sellAtTarget(10.0);
                desk.take();
                desk.exec.cancelBracket(BRACKET);
                EXPECT_EQ(desk.take(), kNothing);
                EXPECT_EQ(desk.state(), "tp_filled");
              });
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.fall();
                desk.take();
                desk.exec.cancelBracket(BRACKET);
                EXPECT_EQ(desk.take(), kNothing);
                EXPECT_EQ(desk.state(), "stop_filled");
              });
}

TEST(BracketPartialFills, CancelFromTheEventOfOneExitLeavesTheOtherAsItIs)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.take();
                     desk.exec.setCancelAckLatency(50, 0);
                     desk.strategy = [&](const OrderEvent& ev)
                     {
                       if (ev.status == OrderEventStatus::REPLACED && ev.newOrder.id == TARGET)
                       {
                         desk.exec.cancelBracket(BRACKET);
                       }
                     };
                     desk.at(100).buyInPart(6.0);
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"FILLED 9 6@100 maker", "PENDING_CANCEL 10",
                                      "PENDING_CANCEL 11", "REPLACED 10->10"}));
                     EXPECT_EQ(desk.leftOf(STOP), 4.0);
                     desk.at(150).quietBook();
                     EXPECT_EQ(sorted(desk.take()), (Trail{"CANCELED 10", "CANCELED 11"}));
                   });
}

TEST(BracketPartialFills, ResetForgetsTheBracket)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.enter(mode);
                desk.exec.reset();
                desk.exec.cancelBracket(BRACKET);
                EXPECT_EQ(desk.take(), kNothing);
                EXPECT_EQ(desk.state(), "pending_entry");
                desk.enter(mode);
              });
}

TEST(BracketPartialFills, CancelIsARequestWithALatency)
{
  forEitherBracket(kWholeTrades,
                   [](Desk& desk)
                   {
                     desk.at(90).send(ArmMode::OnPartialFill);
                     desk.buyInPart(4.0);
                     desk.take();
                     desk.exec.setCancelAckLatency(50, 0);
                     desk.at(100).exec.cancelBracket(BRACKET);
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"PENDING_CANCEL 10", "PENDING_CANCEL 11", "PENDING_CANCEL 9"}));
                     desk.at(150).quietBook();
                     EXPECT_EQ(sorted(desk.take()),
                               (Trail{"CANCELED 10", "CANCELED 11", "CANCELED 9"}));
                     EXPECT_EQ(desk.position(), 4.0);
                   });
}

TEST(BracketPartialFills, CancelReachesTheExitsInFlight)
{
  inBothModes(kWholeTrades,
              [](Desk& desk, ArmMode mode)
              {
                desk.at(90).send(mode);
                desk.exec.setSubmitAckLatency(50, 0);
                desk.at(100).print(99.5, 10.0);
                desk.at(110).exec.cancelBracket(BRACKET);
                desk.take();
                desk.at(150).quietBook();
                EXPECT_EQ(sorted(without(desk.take(), {"ACCEPTED", "PENDING_TRIGGER"})),
                          (Trail{"CANCELED 10", "CANCELED 11"}));
                desk.fall();
                EXPECT_EQ(desk.take(), kNothing);
                EXPECT_EQ(desk.position(), 10.0);
              });
}

// Many brackets one after another on a price that jumps about. After every
// event of the market no live exit can sell more than the entry bought less
// what the exits sold; when the price has been at both ends the position is 0
// and the bracket is over.

namespace
{
struct RandomBrackets
{
  static constexpr uint64_t kBrackets = 240;

  std::mt19937 rng;
  double at{100.0};
  size_t partialExits{0};
  size_t ended{0};

  explicit RandomBrackets(unsigned seed) : rng(seed) {}

  // The standard distributions differ between libraries.
  int pick(int from, int to)
  {
    return from + static_cast<int>(rng() % static_cast<unsigned>(to - from + 1));
  }

  BracketOrder make(const Desk& desk, uint64_t id)
  {
    BracketOrder b = desk.bracket;
    b.bracketId = id;
    b.entry.quantity = Quantity::fromDouble(0.5 * pick(1, 20));
    b.takeProfit.price = desk.price(100.0 + 0.5 * pick(1, 6));
    if (pick(0, 2) == 0)
    {
      b.takeProfit.type = OrderType::TAKE_PROFIT_LIMIT;
      b.takeProfit.triggerPrice = desk.price(100.0 + 0.5 * pick(1, 6));
    }
    const double trigger = 100.0 - 0.5 * pick(1, 10);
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
    return b;
  }

  // The price goes a step at a time, so most trades are at the price of an
  // order, and small enough to fill it in part.
  void marketEvent(Desk& desk)
  {
    at = std::clamp(at + 0.5 * pick(-1, 1), 94.0, 106.0);
    const double qty = 0.25 * pick(1, 8);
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

  static void quiet(Desk& desk)
  {
    desk.levels({{90.0, 50.0}, {70.0, 50.0}}, {{110.0, 50.0}, {130.0, 1.0}});
  }

  // `strategy` acts on the bracket between two events of the market.
  void run(Desk& desk, ArmMode mode, bool untilFlat,
           const std::function<void(Desk&, uint64_t)>& strategy)
  {
    constexpr int64_t kLatencies[] = {0, 0, 7, 40};
    desk.exec.setBracketChildArmMode(mode);
    int64_t now = 0;
    size_t seen = 0;
    int64_t bought = 0;
    int64_t sold = 0;
    double flatBefore = 0.0;

    for (uint64_t id = 1; id <= kBrackets; ++id)
    {
      SCOPED_TRACE("bracket " + std::to_string(id));
      const OrderId entry = id * 3;
      const OrderId exits[] = {entry + 1, entry + 2};
      bought = 0;
      sold = 0;
      const auto check = [&]
      {
        const auto& fills = desk.exec.fills();
        for (; seen < fills.size(); ++seen)
        {
          (fills[seen].orderId == entry ? bought : sold) += fills[seen].quantity.raw();
        }
        ASSERT_LE(sold, bought);
        for (const OrderId exit : exits)
        {
          const std::optional<Order> o = desk.exec.orderAsRequested(exit);
          if (o && desk.exec.findOrder(exit) != nullptr)
          {
            const Order* live = desk.exec.findOrder(exit);
            ASSERT_LE(live->quantity.raw() - live->filledQuantity.raw(), bought - sold)
                << "exit " << exit;
          }
        }
      };

      quiet(desk);
      at = 100.0;
      desk.exec.setSubmitAckLatency(kLatencies[pick(0, 3)], 0);
      desk.exec.setReplaceAckLatency(kLatencies[pick(0, 3)], 0);
      desk.exec.setCancelAckLatency(kLatencies[pick(0, 3)], 0);
      desk.exec.submitBracket(make(desk, id));
      for (int i = 0; i < 60; ++i)
      {
        desk.at(now += 10);
        marketEvent(desk);
        check();
        if (::testing::Test::HasFatalFailure())
        {
          return;
        }
        if (strategy)
        {
          strategy(desk, id);
        }
      }
      for (const auto& ev : desk.events)
      {
        partialExits += ev.status == OrderEventStatus::PARTIALLY_FILLED && ev.order.id != entry;
      }
      desk.events.clear();

      for (const double extreme : {80.0, 80.0, 80.0, 120.0, 120.0, 120.0})
      {
        desk.at(now += 100).step(extreme);
        check();
        if (::testing::Test::HasFatalFailure())
        {
          return;
        }
      }
      if (untilFlat)
      {
        ASSERT_GT(bought, 0);
        ASSERT_EQ(desk.position(), flatBefore);
        const BracketState state = desk.exec.bracketStatus(id).state;
        ASSERT_TRUE(state == BracketState::TP_FILLED || state == BracketState::STOP_FILLED)
            << nameOf(state);
        for (const OrderId leg : {entry, exits[0], exits[1]})
        {
          ASSERT_FALSE(desk.exec.orderAsRequested(leg).has_value()) << "leg " << leg;
        }
        ++ended;
      }
      else
      {
        desk.exec.cancelAllOrders(SYM);
        desk.at(now += 100).step(100.0);
        desk.events.clear();
      }
    }
  }
};
}  // namespace

TEST(BracketPartialFills, ExitsNeverOvershootAndTheBracketEndsFlat)
{
  inBothModes(kModelsWithAQueue,
              [](Desk& desk, ArmMode mode)
              {
                RandomBrackets random(static_cast<unsigned>(desk.model) * 7 +
                                      static_cast<unsigned>(desk.side) * 3 +
                                      static_cast<unsigned>(mode));
                random.run(desk, mode, /*untilFlat=*/true, nullptr);
                if (!::testing::Test::HasFatalFailure())
                {
                  EXPECT_EQ(random.ended, RandomBrackets::kBrackets);
                  EXPECT_GT(random.partialExits, 10u);
                }
              });
}

TEST(BracketPartialFills, ExitsNeverOvershootWhateverTheStrategyDoesToThem)
{
  inBothModes(kModelsWithAQueue,
              [](Desk& desk, ArmMode mode)
              {
                RandomBrackets random(100u + static_cast<unsigned>(desk.model) * 7 +
                                      static_cast<unsigned>(desk.side) * 3 +
                                      static_cast<unsigned>(mode));
                random.run(desk, mode, /*untilFlat=*/false,
                           [&](Desk& d, uint64_t id)
                           {
                             const OrderId exit = id * 3 + static_cast<OrderId>(random.pick(1, 2));
                             const Order* live = d.exec.findOrder(exit);
                             const int action = random.pick(0, 11);
                             if (live == nullptr || action > 2)
                             {
                               return;
                             }
                             if (action == 0)
                             {
                               d.exec.cancelOrder(exit);
                               return;
                             }
                             Order smaller = *live;
                             smaller.quantity = Quantity::fromRaw(
                                 (live->quantity.raw() - live->filledQuantity.raw()) / 2);
                             smaller.filledQuantity = Quantity{};
                             d.exec.replaceOrder(exit, smaller);
                           });
              });
}
