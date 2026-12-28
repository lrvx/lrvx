/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An order asks to be a maker in two ways: `flags.postOnly`, or the time in
// force POST_ONLY. Both mean the same to the venue.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <random>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr QueueModel kInTurn[] = {QueueModel::TOB, QueueModel::FULL};

const Trail kNothing{};

enum class Way
{
  Flag,
  TimeInForce,
};

constexpr Way kBothWays[] = {Way::Flag, Way::TimeInForce};

Order makerOnly(Order o, Way way = Way::Flag)
{
  if (way == Way::Flag)
  {
    o.flags.postOnly = 1;
  }
  else
  {
    o.timeInForce = TimeInForce::POST_ONLY;
  }
  return o;
}

const char* nameOf(TimeInForce tif)
{
  switch (tif)
  {
    case TimeInForce::GTC:
      return "gtc";
    case TimeInForce::IOC:
      return "ioc";
    case TimeInForce::FOK:
      return "fok";
    case TimeInForce::GTD:
      return "gtd";
    case TimeInForce::POST_ONLY:
      return "post only";
    default:
      return "?";
  }
}

void eitherWay(std::span<const QueueModel> models,
               const std::function<void(SidedSimulator&, Way)>& test)
{
  for (const Way way : kBothWays)
  {
    SCOPED_TRACE(way == Way::Flag ? "flag" : "time in force");
    onEitherSide(models, [&](SidedSimulator& sim)
                 { test(sim, way); });
  }
}

// Every order below is written for a buyer: offers at 101 and 103.
void quote(SidedSimulator& sim)
{
  sim.levels({{99.0, 5.0}}, {{101.0, 5.0}, {103.0, 50.0}});
}

Order triggered(const SidedSimulator& sim, OrderId id, OrderType type, double trigger,
                double limitPrice, TimeInForce tif = TimeInForce::GTC)
{
  Order o = sim.order(id, 1.0, limitPrice, tif);
  o.type = type;
  o.triggerPrice = sim.price(trigger);
  return o;
}
}  // namespace

// On arrival.

TEST(PostOnlyFlag, AnOrderThatWouldTakeIsRefused)
{
  for (const double limitPrice : {101.0, 105.0})
  {
    SCOPED_TRACE(limitPrice);
    eitherWay(kEveryModel,
              [&](SidedSimulator& sim, Way way)
              {
                quote(sim);
                sim.exec.submitOrder(makerOnly(sim.order(1, 1.0, limitPrice), way));
                EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}));
                sim.exec.submitOrder(makerOnly(sim.sliced(2, 4.0, 1.0, limitPrice), way));
                EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "REJECTED 2 "}));
                EXPECT_TRUE(sim.exec.fills().empty());
                EXPECT_FALSE(sim.listed(1));
                EXPECT_FALSE(sim.listed(2));
              });
  }
}

TEST(PostOnlyFlag, AnOrderThatWouldNotTakeRestsAndIsAMaker)
{
  eitherWay(kEveryModel,
            [](SidedSimulator& sim, Way way)
            {
              quote(sim);
              sim.rest(makerOnly(sim.order(1, 1.0, 100.5), way));
              sim.rest(makerOnly(sim.sliced(2, 4.0, 1.0, 100.0), way));
              sim.print(99.5, 20.0);
              EXPECT_EQ(sim.filled(1), 1.0);
              EXPECT_EQ(sim.filled(2), 4.0);
              ASSERT_FALSE(sim.exec.fills().empty());
              for (const auto& fill : sim.exec.fills())
              {
                EXPECT_EQ(fill.price, sim.price(fill.orderId == 1 ? 100.5 : 100.0));
              }
              for (const auto& ev : sim.events)
              {
                EXPECT_EQ(describe(ev).find("taker"), std::string::npos) << describe(ev);
              }
            });
}

TEST(PostOnlyFlag, TheCheckComesBeforeTheTimeInForce)
{
  struct Case
  {
    TimeInForce tif;
    double limitPrice;
    Trail expected;
  };
  const Case cases[] = {
      {TimeInForce::GTC, 101.0, {"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}},
      {TimeInForce::GTC, 100.0, {"SUBMITTED 1", "ACCEPTED 1"}},
      {TimeInForce::GTD, 101.0, {"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}},
      {TimeInForce::GTD, 100.0, {"SUBMITTED 1", "ACCEPTED 1"}},
      {TimeInForce::POST_ONLY, 101.0, {"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}},
      {TimeInForce::POST_ONLY, 100.0, {"SUBMITTED 1", "ACCEPTED 1"}},
      {TimeInForce::IOC, 101.0, {"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}},
      {TimeInForce::IOC, 100.0, {"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}},
      {TimeInForce::FOK, 101.0, {"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}},
      {TimeInForce::FOK, 100.0, {"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 fok_not_fillable"}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(std::string(nameOf(c.tif)) + (c.limitPrice > 100.0 ? ", takes" : ", does not take"));
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   quote(sim);
                   Order order = makerOnly(sim.order(1, 1.0, c.limitPrice, c.tif));
                   if (c.tif == TimeInForce::GTD)
                   {
                     order = goodTill(order, 1'000);
                   }
                   sim.exec.submitOrder(order);
                   EXPECT_EQ(sim.take(), c.expected);
                   EXPECT_TRUE(sim.exec.fills().empty());
                   EXPECT_EQ(sim.listed(1), c.expected == (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
                 });
  }
}

TEST(PostOnlyFlag, WhateverToldThePrice)
{
  for (const Feed kind : kFeeds)
  {
    SCOPED_TRACE(nameOf(kind));
    for (const Way way : kBothWays)
    {
      SCOPED_TRACE(way == Way::Flag ? "flag" : "time in force");
      for (const QueueModel model : kEveryModel)
      {
        SCOPED_TRACE(modelName(model));
        SidedSimulator sim(Side::BUY, model);
        sim.feed(kind, 100.0);
        sim.exec.submitOrder(makerOnly(limit(1, Side::BUY, 1.0, 105.0), way));
        EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "REJECTED 1 "}));
        sim.exec.submitOrder(makerOnly(limit(2, Side::SELL, 1.0, 95.0), way));
        EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "REJECTED 2 "}));
        sim.exec.submitOrder(makerOnly(limit(3, Side::BUY, 1.0, 95.0), way));
        EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3"}));
        sim.feed(kind, 90.0);
        EXPECT_EQ(sim.take(), (Trail{"FILLED 3 1@95 maker"}));
      }
    }
  }
}

TEST(PostOnlyFlag, WithoutAMarketItRests)
{
  eitherWay(kEveryModel,
            [](SidedSimulator& sim, Way way)
            {
              sim.rest(makerOnly(sim.order(1, 1.0, 105.0), way));
              quote(sim);
              EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@105 maker"}));
            });
}

// After a latency, an outage, a bar callback.

TEST(PostOnlyFlag, IsCheckedWhenTheOrderArrives)
{
  eitherWay(kEveryModel,
            [](SidedSimulator& sim, Way way)
            {
              sim.at(0);
              quote(sim);
              sim.exec.setSubmitAckLatency(50, 0);
              // Would take when it is sent, not when it arrives, and the
              // reverse.
              sim.exec.submitOrder(makerOnly(sim.order(1, 1.0, 102.0), way));
              sim.exec.submitOrder(makerOnly(sim.order(2, 1.0, 100.0), way));
              EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "SUBMITTED 2"}));
              sim.at(40).levels({{102.0, 5.0}}, {{103.0, 5.0}});
              sim.exec.submitOrder(makerOnly(sim.order(3, 1.0, 102.5), way));
              sim.at(50).levels({{102.0, 5.0}}, {{103.0, 5.0}});
              EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 1", "ACCEPTED 2"}));
              EXPECT_TRUE(sim.listed(1));
              sim.at(90).levels({{100.5, 5.0}}, {{102.5, 5.0}});
              EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 3", "REJECTED 3 late_post_only_crossed"}));
              EXPECT_FALSE(sim.listed(3));
              EXPECT_TRUE(sim.exec.fills().empty());
            });
}

TEST(PostOnlyFlag, IsCheckedWhenAHeldOrderIsSent)
{
  eitherWay(kEveryModel,
            [](SidedSimulator& sim, Way way)
            {
              quote(sim);
              sim.exec.setVenueAvailability(&sim.venue);
              sim.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
              sim.at(150).levels({{99.0, 5.0}}, {{101.0, 5.0}});
              sim.exec.submitOrder(makerOnly(sim.order(1, 1.0, 100.0), way));
              sim.exec.submitOrder(makerOnly(sim.order(2, 1.0, 97.0), way));
              EXPECT_TRUE(sim.exec.fills().empty());
              sim.take();
              sim.at(200).levels({{97.5, 5.0}}, {{98.0, 5.0}});
              const Trail trail = sim.take();
              EXPECT_EQ(std::ranges::count_if(trail, [](const std::string& line)
                                              { return line.starts_with("REJECTED 1"); }),
                        1);
              EXPECT_FALSE(sim.listed(1));
              EXPECT_TRUE(sim.listed(2));
              EXPECT_TRUE(sim.exec.fills().empty());
            });
}

// At the trigger.

TEST(PostOnlyFlag, IsCheckedWhenTheOrderTriggers)
{
  struct Case
  {
    const char* name;
    TimeInForce tif;
    double limitPrice;
    Simulator::Levels theirs;
    Trail expected;
    bool rests;
  };
  const Simulator::Levels offers{{105.0, 5.0}, {106.0, 2.0}, {107.0, 9.0}};
  const Simulator::Levels away{{107.0, 9.0}};
  const Trail refused{"TRIGGERED 1", "REJECTED 1 late_post_only_crossed"};
  const Case cases[] = {
      {"takes", TimeInForce::GTC, 106.0, offers, refused, false},
      {"rests", TimeInForce::GTC, 106.0, away, {"TRIGGERED 1"}, true},
      {"past its limit", TimeInForce::GTC, 104.5, {{104.0, 9.0}}, {"TRIGGERED 1"}, true},
      {"ioc, takes", TimeInForce::IOC, 106.0, offers, refused, false},
      {"ioc, does not take", TimeInForce::IOC, 106.0, away, {"TRIGGERED 1", "CANCELED 1"}, false},
      {"fok, takes", TimeInForce::FOK, 106.0, offers, refused, false},
      {"fok, does not take", TimeInForce::FOK, 106.0, away, {"TRIGGERED 1", "REJECTED 1 fok_not_fillable"}, false},
      {"both, takes", TimeInForce::POST_ONLY, 106.0, offers, refused, false},
  };
  for (const Case& c : cases)
  {
    for (const OrderType type : {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
    {
      SCOPED_TRACE(std::string(c.name) + (type == OrderType::STOP_LIMIT ? ", stop" : ", take profit"));
      onEitherSide(kEveryModel,
                   [&](SidedSimulator& sim)
                   {
                     sim.levels({{103.0, 5.0}}, c.theirs);
                     sim.exec.submitOrder(
                         makerOnly(triggered(sim, 1, type, 105.0, c.limitPrice, c.tif)));
                     EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "PENDING_TRIGGER 1"}));
                     sim.print(105.0, 1.0);
                     EXPECT_EQ(sim.take(), c.expected);
                     EXPECT_EQ(sim.listed(1), c.rests);
                     EXPECT_TRUE(sim.exec.fills().empty());
                   });
    }
  }
}

TEST(PostOnlyFlag, ATriggeredOrderThatRestsIsAMaker)
{
  eitherWay(kEveryModel,
            [](SidedSimulator& sim, Way way)
            {
              sim.levels({{103.0, 5.0}}, {{107.0, 9.0}});
              sim.exec.submitOrder(
                  makerOnly(triggered(sim, 1, OrderType::STOP_LIMIT, 105.0, 106.0), way));
              sim.print(105.0, 1.0);
              sim.take();
              sim.print(105.5, 9.0);
              EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@106 maker"}));
            });
}

// Orders that can only take.

TEST(PostOnlyFlag, AMarketTypeIsRefusedOnSubmission)
{
  for (const int64_t latency : {0, 50})
  {
    for (const bool marketIsKnown : {true, false})
    {
      SCOPED_TRACE("latency " + std::to_string(latency) + (marketIsKnown ? "" : ", no market"));
      onEitherSide(kEveryModel,
                   [&](SidedSimulator& sim)
                   {
                     sim.at(0);
                     if (marketIsKnown)
                     {
                       quote(sim);
                       sim.print(100.0, 1.0);
                     }
                     sim.exec.setSubmitAckLatency(latency, 0);
                     Order orders[] = {
                         market(1, sim.side, 1.0),
                         triggered(sim, 2, OrderType::STOP_MARKET, 110.0, 0.0),
                         triggered(sim, 3, OrderType::TAKE_PROFIT_MARKET, 90.0, 0.0),
                         trailing(4, sim.side, 1.0, 5.0),
                         trailing(5, sim.side, 1.0, 0.0),
                     };
                     orders[1].price = Price{};
                     orders[2].price = Price{};
                     orders[4].trailingCallbackRate = 100;
                     for (const Order& order : orders)
                     {
                       SCOPED_TRACE(order.id);
                       sim.exec.submitOrder(makerOnly(order));
                       EXPECT_EQ(sim.take(), (Trail{"REJECTED " + std::to_string(order.id) +
                                                    " post_only_market"}));
                       EXPECT_FALSE(sim.listed(order.id));
                       EXPECT_FALSE(sim.exec.orderAsRequested(order.id).has_value());
                     }
                     for (const double price : {85.0, 115.0})
                     {
                       sim.at(sim.clock.nowNs().raw() + 100).print(price, 5.0);
                     }
                     EXPECT_EQ(sim.take(), kNothing);
                     EXPECT_TRUE(sim.exec.fills().empty());
                   });
    }
  }
}

TEST(PostOnlyFlag, AMarketTypeWithoutTheFlagIsTakenAsBefore)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 quote(sim);
                 sim.print(100.0, 1.0);
                 sim.exec.submitOrder(market(1, sim.side, 1.0));
                 EXPECT_EQ(sim.filled(1), 1.0);
                 Order stop = triggered(sim, 2, OrderType::STOP_MARKET, 110.0, 0.0);
                 stop.price = Price{};
                 sim.exec.submitOrder(stop);
                 EXPECT_TRUE(sim.listed(2));
                 sim.exec.submitOrder(trailing(3, sim.side, 1.0, 5.0));
                 EXPECT_TRUE(sim.listed(3));
               });
}

// Replacements.

TEST(PostOnlyFlag, AReplacementThatChangesTheFlagLosesItsPlace)
{
  for (const bool nowMakerOnly : {true, false})
  {
    for (const bool isIceberg : {false, true})
    {
      SCOPED_TRACE(std::string(nowMakerOnly ? "sets the flag" : "drops the flag") +
                   (isIceberg ? ", iceberg" : ""));
      onEitherSide(kInTurn,
                   [&](SidedSimulator& sim)
                   {
                     const auto make = [&](OrderId id)
                     { return isIceberg ? sim.sliced(id, 5.0, 5.0, 100.0) : sim.order(id, 5.0, 100.0); };
                     quote(sim);
                     sim.rest(nowMakerOnly ? make(1) : makerOnly(make(1)));
                     sim.rest(sim.order(2, 5.0, 100.0));
                     sim.exec.replaceOrder(1, nowMakerOnly ? makerOnly(make(3)) : make(3));
                     EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->3"}));
                     sim.print(100.0, 5.0);
                     EXPECT_EQ(sim.take(), (Trail{"FILLED 2 5@100 maker"}));
                     sim.print(100.0, 5.0);
                     EXPECT_EQ(sim.take(), (Trail{"FILLED 3 5@100 maker"}));
                   });
    }
  }
}

TEST(PostOnlyFlag, ASmallerReplacementWithTheSameFlagKeepsItsPlace)
{
  eitherWay(kInTurn,
            [](SidedSimulator& sim, Way way)
            {
              quote(sim);
              sim.rest(makerOnly(sim.order(1, 5.0, 100.0), way));
              sim.rest(sim.order(2, 5.0, 100.0));
              sim.exec.replaceOrder(1, makerOnly(sim.order(3, 4.0, 100.0), way));
              EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->3"}));
              sim.print(100.0, 4.0);
              EXPECT_EQ(sim.take(), (Trail{"FILLED 3 4@100 maker"}));
            });
}

TEST(PostOnlyFlag, AReplacementThatWouldTakeEndsTheOrder)
{
  for (const int64_t latency : {0, 50})
  {
    SCOPED_TRACE("latency " + std::to_string(latency));
    eitherWay(kEveryModel,
              [&](SidedSimulator& sim, Way way)
              {
                sim.at(0);
                quote(sim);
                sim.rest(makerOnly(sim.order(1, 1.0, 100.0), way));
                sim.exec.setReplaceAckLatency(latency, 0);
                sim.exec.replaceOrder(1, makerOnly(sim.order(2, 1.0, 102.0), way));
                sim.at(50);
                quote(sim);
                EXPECT_EQ(without(sim.take(), {"REPLACE_SUBMITTED", "REPLACE_ACCEPTED"}),
                          (Trail{"REPLACED 1->2", "CANCELED 2"}));
                EXPECT_TRUE(sim.exec.fills().empty());
                EXPECT_FALSE(sim.listed(1));
                EXPECT_FALSE(sim.listed(2));
              });
  }
}

TEST(PostOnlyFlag, AReplacementThatDropsTheFlagMayTake)
{
  onEitherSide(kEveryModel,
               [](SidedSimulator& sim)
               {
                 quote(sim);
                 sim.rest(makerOnly(sim.order(1, 1.0, 100.0)));
                 sim.exec.replaceOrder(1, sim.order(2, 1.0, 102.0));
                 EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->2", "FILLED 2 1@101 taker"}));
               });
}

TEST(PostOnlyFlag, AReplacementByAMarketTypeIsRefused)
{
  for (const int64_t latency : {0, 50})
  {
    SCOPED_TRACE("latency " + std::to_string(latency));
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   sim.at(0);
                   quote(sim);
                   sim.rest(sim.order(1, 1.0, 100.0));
                   sim.exec.setReplaceAckLatency(latency, 0);
                   Order stop = triggered(sim, 3, OrderType::STOP_MARKET, 110.0, 0.0);
                   stop.price = Price{};
                   for (const Order& order :
                        {market(2, sim.side, 1.0), stop, trailing(4, sim.side, 1.0, 5.0)})
                   {
                     SCOPED_TRACE(order.id);
                     sim.exec.replaceOrder(1, makerOnly(order));
                     EXPECT_EQ(sim.take(), (Trail{"REPLACE_REJECTED 1 post_only_market"}));
                     EXPECT_FALSE(sim.listed(order.id));
                   }
                   sim.at(50);
                   quote(sim);
                   EXPECT_EQ(sim.take(), kNothing);
                   EXPECT_EQ(sim.left(1), 1.0);
                   sim.print(99.5, 5.0);
                   EXPECT_EQ(sim.take(), (Trail{"FILLED 1 1@100 maker"}));
                 });
  }
}

TEST(PostOnlyFlag, AReplacementBeforeTheTriggerCountsAtTheTrigger)
{
  for (const bool nowMakerOnly : {true, false})
  {
    SCOPED_TRACE(nowMakerOnly ? "sets the flag" : "drops the flag");
    onEitherSide(kEveryModel,
                 [&](SidedSimulator& sim)
                 {
                   sim.levels({{103.0, 5.0}}, {{105.0, 5.0}, {107.0, 9.0}});
                   const Order plain = triggered(sim, 1, OrderType::STOP_LIMIT, 105.0, 106.0);
                   sim.exec.submitOrder(nowMakerOnly ? plain : makerOnly(plain));
                   Order next = triggered(sim, 2, OrderType::STOP_LIMIT, 105.0, 106.0);
                   sim.take();
                   sim.exec.replaceOrder(1, nowMakerOnly ? makerOnly(next) : next);
                   sim.print(105.0, 1.0);
                   EXPECT_EQ(sim.take(),
                             nowMakerOnly
                                 ? (Trail{"REPLACED 1->2", "TRIGGERED 2",
                                          "REJECTED 2 late_post_only_crossed"})
                                 : (Trail{"REPLACED 1->2", "TRIGGERED 2", "FILLED 2 1@105 taker"}));
                 });
  }
}

// One stream of requests and prices, sent once with the flag and once with the
// time in force: the venue answers the same, and nobody takes.
TEST(PostOnlyFlag, BothWaysGiveTheSameAnswersOnAnyMarket)
{
  constexpr int kEvents = 1500;
  constexpr int64_t kLatencies[] = {0, 5, 30};

  for (const QueueModel model : kEveryModel)
  {
    for (const int64_t latency : kLatencies)
    {
      SCOPED_TRACE(std::string(modelName(model)) + ", latency " + std::to_string(latency));
      const auto run = [&](Way way)
      {
        std::mt19937 rng(static_cast<unsigned>(model) * 100 + static_cast<unsigned>(latency));
        // The standard distributions differ between libraries.
        const auto pick = [&](int from, int to)
        { return from + static_cast<int>(rng() % static_cast<unsigned>(to - from + 1)); };
        SidedSimulator sim(Side::BUY, model);
        sim.exec.setSubmitAckLatency(latency, 0);
        sim.exec.setReplaceAckLatency(latency, 0);
        double middle = 100.0;
        OrderId next = 1;
        Trail trail;
        const auto make = [&](OrderId id, Side side)
        {
          const double limitPrice = middle + 0.5 * pick(-4, 4);
          Order o = limit(id, side, 0.5 * pick(1, 6), limitPrice);
          switch (pick(0, 3))
          {
            case 0:
              o.type = OrderType::ICEBERG;
              o.visibleQuantity = Quantity::fromDouble(0.5);
              break;
            case 1:
              o.type = OrderType::STOP_LIMIT;
              o.triggerPrice = Price::fromDouble(middle + (side == Side::BUY ? 1.0 : -1.0));
              break;
            default:
              break;
          }
          return makerOnly(o, way);
        };
        for (int i = 0; i < kEvents; ++i)
        {
          sim.at((i + 1) * 10);
          middle += 0.5 * pick(-1, 1);
          switch (pick(0, 5))
          {
            case 0:
              sim.book(middle - 0.5, middle + 0.5);
              break;
            case 1:
            {
              const double qty = 0.5 * pick(1, 6);
              sim.trade(middle, qty, pick(0, 1) == 0 ? Side::BUY : Side::SELL);
              break;
            }
            case 2:
            case 3:
              sim.exec.submitOrder(make(next, pick(0, 1) == 0 ? Side::BUY : Side::SELL));
              ++next;
              break;
            case 4:
            {
              const OrderId id = static_cast<OrderId>(pick(1, static_cast<int>(next)));
              const Order* live = sim.exec.findOrder(id);
              if (live != nullptr)
              {
                Order o = make(next, live->side);
                o.type = live->type;
                o.visibleQuantity = live->visibleQuantity;
                o.triggerPrice = live->triggerPrice;
                sim.exec.replaceOrder(id, o);
                ++next;
              }
              break;
            }
            case 5:
              sim.exec.cancelOrder(static_cast<OrderId>(pick(1, static_cast<int>(next))));
              break;
          }
          const Trail heard = sim.take();
          trail.insert(trail.end(), heard.begin(), heard.end());
        }
        return trail;
      };
      const Trail byFlag = run(Way::Flag);
      const Trail byTimeInForce = run(Way::TimeInForce);
      const auto count = [](const Trail& trail, std::string_view text)
      {
        return std::ranges::count_if(trail, [&](const std::string& line)
                                     { return line.find(text) != std::string::npos; });
      };
      EXPECT_GT(count(byTimeInForce, "REJECTED"), 20);
      EXPECT_GT(count(byTimeInForce, "maker"), 20);
      EXPECT_EQ(count(byFlag, "taker"), 0);
      const auto [flag, tif] = std::ranges::mismatch(byFlag, byTimeInForce);
      EXPECT_TRUE(flag == byFlag.end() && tif == byTimeInForce.end())
          << "line " << flag - byFlag.begin() << ": "
          << (flag == byFlag.end() ? "nothing" : *flag) << " by the flag, "
          << (tif == byTimeInForce.end() ? "nothing" : *tif) << " by the time in force";
    }
  }
}
