/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A replace that waits, for an outage to end or for the answer of the venue,
// asks for the size of the order from the moment it was made: what the order
// trades meanwhile is a part of it. That holds for every replace of a chain,
// and only for the order that the replace was made for.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
// The models that give an order alone at its price the whole of a trade.
constexpr QueueModel kWholeTrades[] = {
    QueueModel::TOB,
    QueueModel::FULL,
    QueueModel::PRO_RATA,
    QueueModel::PRO_RATA_WITH_FIFO,
    QueueModel::PRO_RATA_WITH_PRIORITY,
};

const Trail kNothing{};

constexpr OrderId ORDER = 10;
constexpr OrderId FIRST = 1004;
constexpr OrderId SECOND = 1005;
constexpr OrderId THIRD = 1006;

void quietBook(SidedSimulator& sim) { sim.levels({{80.0, 50.0}}, {{120.0, 50.0}}); }

Trail sorted(Trail trail)
{
  std::ranges::sort(trail);
  return trail;
}

double soldBy(const SidedSimulator& sim, std::initializer_list<OrderId> ids)
{
  double total = 0.0;
  for (const OrderId id : ids)
  {
    total += sim.filled(id);
  }
  return total;
}

// How the replaces of an order wait. The outage lasts from 100 to 200, holds
// submits and replaces, and the market trades on.
struct Wait
{
  // The first was sent before the outage and arrives at 155.
  bool firstOnItsWay;
  int64_t latency;
};

void forEveryWait(const std::function<void(SidedSimulator&, const Wait&)>& test)
{
  for (const bool firstOnItsWay : {false, true})
  {
    for (const int64_t latency : {0, 30})
    {
      SCOPED_TRACE(std::string(firstOnItsWay ? "the first on its way" : "all held") +
                   ", replace latency " + std::to_string(latency));
      onEitherSide(kWholeTrades, [&](SidedSimulator& sim)
                   {
        sim.exec.setVenueAvailability(&sim.venue);
        sim.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
        quietBook(sim.at(80));
        test(sim, {.firstOnItsWay = firstOnItsWay, .latency = latency}); });
    }
  }
}

// Order 10 rests at 100 with `qty`.
void restTheOrder(SidedSimulator& sim, double qty = 10.0)
{
  sim.at(90).rest(sim.order(ORDER, qty, 100.0));
}

// The first replace before the outage or in it, the others in it. The last one
// asks for 97.
void replaceInTurn(SidedSimulator& sim, const Wait& how,
                   const std::vector<std::pair<OrderId, Order>>& replaces)
{
  sim.exec.setReplaceAckLatency(60, 0);
  sim.at(how.firstOnItsWay ? 95 : 105);
  for (const auto& [oldId, newOrder] : replaces)
  {
    sim.exec.replaceOrder(oldId, newOrder);
    sim.at(110);
  }
  sim.exec.setReplaceAckLatency(how.latency, 0);
  sim.take();
}

// Market data for the outage to end and for every replace to arrive. Gives what
// the strategy hears of the replaces in the end.
Trail passTheOutage(SidedSimulator& sim)
{
  for (const int64_t ns : {155, 200, 230, 260, 290})
  {
    quietBook(sim.at(ns));
  }
  return without(sim.take(), {"REPLACE_SUBMITTED", "REPLACE_ACCEPTED"});
}
}  // namespace

TEST(WaitingReplaces, WhatTheOrderTradesCountsForEveryReplaceOfAChain)
{
  forEveryWait([](SidedSimulator& sim, const Wait& how)
               {
    restTheOrder(sim);
    replaceInTurn(sim, how, {{ORDER, sim.order(FIRST, 10.0, 98.0)},
                             {FIRST, sim.order(SECOND, 10.0, 97.0)}});
    sim.at(120).print(100.0, 6.0);
    EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 10 6@100 maker"}));

    // Sent together with a latency, the second reaches the venue before the
    // first has made an order 1004 there.
    const bool refused = !how.firstOnItsWay && how.latency > 0;
    EXPECT_EQ(passTheOutage(sim),
              refused ? (Trail{"REPLACE_REJECTED 1004 unknown_order", "REPLACED 10->1004"})
                      : (Trail{"REPLACED 10->1004", "REPLACED 1004->1005"}));
    const OrderId last = refused ? FIRST : SECOND;
    EXPECT_EQ(sim.left(last), 4.0);
    sim.at(300).print(97.0, 50.0);
    EXPECT_EQ(sim.take(), (Trail{"FILLED " + std::to_string(last) + " 4@" +
                                 (refused ? "98" : "97") + " maker"}));
    EXPECT_EQ(soldBy(sim, {ORDER, FIRST, SECOND}), 10.0); });
}

TEST(WaitingReplaces, AChainOfThreeCountsItToo)
{
  for (const OutageType outage : {OutageType::SubmitOnlyDown, OutageType::CancelOnlyDown})
  {
    SCOPED_TRACE(outage == OutageType::SubmitOnlyDown ? "no submits" : "no cancels");
    onEitherSide(kWholeTrades, [&](SidedSimulator& sim)
                 {
      sim.exec.setVenueAvailability(&sim.venue);
      sim.venue.scheduleOutageEx(100, 100, outage, OnOutage::HOLD);
      quietBook(sim.at(80));
      restTheOrder(sim);
      replaceInTurn(sim, {.firstOnItsWay = false, .latency = 0},
                    {{ORDER, sim.order(FIRST, 10.0, 98.0)},
                     {FIRST, sim.order(SECOND, 10.0, 98.0)},
                     {SECOND, sim.order(THIRD, 10.0, 97.0)}});
      sim.at(120).print(100.0, 6.0);
      EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 10 6@100 maker"}));
      EXPECT_EQ(passTheOutage(sim),
                (Trail{"REPLACED 10->1004", "REPLACED 1004->1005", "REPLACED 1005->1006"}));
      EXPECT_EQ(sim.left(THIRD), 4.0);
      sim.at(300).print(97.0, 50.0);
      EXPECT_EQ(soldBy(sim, {ORDER, FIRST, SECOND, THIRD}), 10.0); });
  }
}

TEST(WaitingReplaces, TwoThatNameTheOrderBothCountIt)
{
  for (const bool sameId : {false, true})
  {
    SCOPED_TRACE(sameId ? "under the same id" : "under new ids");
    forEveryWait([&](SidedSimulator& sim, const Wait& how)
                 {
      const OrderId first = sameId ? ORDER : FIRST;
      const OrderId last = sameId ? ORDER : SECOND;
      restTheOrder(sim);
      replaceInTurn(sim, how, {{ORDER, sim.order(first, 10.0, 98.0)},
                               {ORDER, sim.order(last, 10.0, 97.0)}});
      sim.at(120).print(100.0, 6.0);
      sim.take();
      EXPECT_EQ(passTheOutage(sim).size(), 2u);
      EXPECT_EQ(sim.left(last), 4.0);
      sim.at(300).print(97.0, 50.0);
      EXPECT_EQ(sim.take(), (Trail{"FILLED " + std::to_string(last) + " 4@97 maker"}));
      EXPECT_EQ(sim.exec.fills().size(), 2u); });
  }
}

TEST(WaitingReplaces, PartialFillsInSeveralStepsAddUp)
{
  forEveryWait([](SidedSimulator& sim, const Wait& how)
               {
    restTheOrder(sim);
    replaceInTurn(sim, how, {{ORDER, sim.order(FIRST, 10.0, 98.0)},
                             {FIRST, sim.order(SECOND, 10.0, 97.0)}});
    sim.at(120).print(100.0, 2.0);
    sim.at(130).print(100.0, 1.0);
    // By now the first replace may have been applied.
    sim.at(170).print(how.firstOnItsWay ? 98.0 : 100.0, 3.0);
    EXPECT_EQ(sim.filled(ORDER), how.firstOnItsWay ? 3.0 : 6.0);
    EXPECT_EQ(sim.filled(FIRST), how.firstOnItsWay ? 3.0 : 0.0);
    passTheOutage(sim);
    EXPECT_EQ(sim.left(FIRST) + sim.left(SECOND), 4.0);
    sim.at(300).print(97.0, 50.0);
    EXPECT_EQ(soldBy(sim, {ORDER, FIRST, SECOND}), 10.0); });
}

TEST(WaitingReplaces, EveryReplaceIsCountedFromTheSizeItAsksFor)
{
  struct Asked
  {
    double first;
    double second;
    double total;
  };
  // The order has traded 6 when the replaces are applied.
  for (const Asked& asked : {Asked{8.0, 12.0, 12.0}, Asked{12.0, 7.0, 7.0}, Asked{10.0, 6.0, 6.0},
                             Asked{10.0, 5.0, 6.0}})
  {
    SCOPED_TRACE("asks for " + std::to_string(asked.first) + ", then " +
                 std::to_string(asked.second));
    onEitherSide(kWholeTrades, [&](SidedSimulator& sim)
                 {
      sim.exec.setVenueAvailability(&sim.venue);
      sim.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
      quietBook(sim.at(80));
      restTheOrder(sim);
      replaceInTurn(sim, {.firstOnItsWay = false, .latency = 0},
                    {{ORDER, sim.order(FIRST, asked.first, 98.0)},
                     {FIRST, sim.order(SECOND, asked.second, 97.0)}});
      sim.at(120).print(100.0, 6.0);
      sim.take();
      const Trail trail = passTheOutage(sim);
      EXPECT_EQ(trail, asked.total > 6.0
                           ? (Trail{"REPLACED 10->1004", "REPLACED 1004->1005"})
                           : (Trail{"REPLACED 10->1004", "REPLACED 1004->1005", "CANCELED 1005"}));
      EXPECT_EQ(sim.left(SECOND), asked.total - 6.0);
      sim.at(300).print(97.0, 50.0);
      EXPECT_EQ(soldBy(sim, {ORDER, FIRST, SECOND}), asked.total); });
  }
}

TEST(WaitingReplaces, NoneTradesOnceTheOrderHasFilled)
{
  for (const bool chained : {false, true})
  {
    SCOPED_TRACE(chained ? "a chain" : "both name the order");
    forEveryWait([&](SidedSimulator& sim, const Wait& how)
                 {
      restTheOrder(sim);
      replaceInTurn(sim, how, {{ORDER, sim.order(FIRST, 10.0, 98.0)},
                               {chained ? FIRST : ORDER, sim.order(SECOND, 10.0, 97.0)}});
      sim.at(120).print(100.0, 4.0);
      sim.at(130).print(100.0, 6.0);
      EXPECT_EQ(without(sim.take(), {"REPLACE_REJECTED"}),
                (Trail{"PARTIALLY_FILLED 10 4@100 maker", "FILLED 10 6@100 maker"}));
      EXPECT_EQ(without(passTheOutage(sim), {"REPLACE_REJECTED"}), kNothing);
      sim.at(300).print(90.0, 50.0);
      EXPECT_EQ(sim.take(), kNothing);
      EXPECT_EQ(sim.exec.fills().size(), 2u);
      for (const OrderId id : {ORDER, FIRST, SECOND}) {
        EXPECT_FALSE(sim.listed(id)) << id;
      } });
  }
}

TEST(WaitingReplaces, AReplaceOfAnotherLiveOrderIsNotTouched)
{
  forEveryWait([](SidedSimulator& sim, const Wait& how)
               {
    // Order 1004 is on the other side, and the first replace cannot have its
    // id.
    Order another = sim.order(FIRST, 10.0, 110.0);
    another.side = sim.side == Side::BUY ? Side::SELL : Side::BUY;
    sim.at(85).rest(another);
    restTheOrder(sim);
    Order moved = another;
    moved.id = SECOND;
    moved.price = sim.price(112.0);
    replaceInTurn(sim, how, {{ORDER, sim.order(FIRST, 10.0, 98.0)}, {FIRST, moved}});
    sim.at(120).print(100.0, 6.0);
    sim.at(130).lift(110.0, 2.0);
    EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 10 6@100 maker",
                                 "PARTIALLY_FILLED 1004 2@110 maker"}));
    EXPECT_EQ(sorted(passTheOutage(sim)),
              (Trail{"REPLACED 1004->1005", "REPLACE_REJECTED 10 duplicate_order_id"}));
    EXPECT_EQ(sim.left(ORDER), 4.0);
    EXPECT_EQ(sim.left(SECOND), 8.0);
    sim.at(300).lift(112.0, 50.0);
    EXPECT_EQ(sim.take(), (Trail{"FILLED 1005 8@112 maker"})); });
}

// What happens inside the event that accepts a replace.

namespace
{
// A live order under the id and a replace of it: the price, the trigger or the
// offset of each is its own.
struct Kind
{
  const char* name;
  std::function<Order(const SidedSimulator&, OrderId, double qty, double level)> make;
};

const std::vector<Kind>& kinds()
{
  static const std::vector<Kind> all{
      {"limit", [](const SidedSimulator& sim, OrderId id, double qty, double level)
       { return sim.order(id, qty, level); }},
      {"iceberg", [](const SidedSimulator& sim, OrderId id, double qty, double level)
       { return sim.sliced(id, qty, 1.0, level); }},
      {"stop market",
       [](const SidedSimulator& sim, OrderId id, double qty, double level)
       {
         // On the other side: it triggers at the same price as the limit trades.
         Order o = conditional(id, OrderType::STOP_MARKET,
                               sim.side == Side::BUY ? Side::SELL : Side::BUY, qty, 0.0);
         o.triggerPrice = sim.price(level);
         return o;
       }},
  };
  return all;
}

void forEveryKind(const std::function<void(SidedSimulator&, const Kind&)>& test)
{
  for (const Kind& kind : kinds())
  {
    SCOPED_TRACE(kind.name);
    onEitherSide(kWholeTrades, [&](SidedSimulator& sim)
                 { test(sim, kind); });
  }
}

// Order 10 has 10 at 90, and a replace for 7 at 95 is accepted at 150. `inside`
// runs in the event.
Trail replaceAndAnswer(SidedSimulator& sim, const Kind& kind, OrderId newId,
                       std::function<void()> inside)
{
  quietBook(sim.at(80));
  sim.exec.submitOrder(kind.make(sim, ORDER, 10.0, 90.0));
  sim.exec.setReplaceAckLatency(50, 0);
  sim.at(100).exec.replaceOrder(ORDER, kind.make(sim, newId, 7.0, 95.0));
  sim.exec.setReplaceAckLatency(0, 0);
  sim.take();
  int accepted = 0;
  sim.on("REPLACE_ACCEPTED 10->" + std::to_string(newId), [&accepted, inside = std::move(inside)]
         {
    ++accepted;
    inside(); });
  quietBook(sim.at(150));
  EXPECT_EQ(accepted, 1);
  sim.strategy = nullptr;
  return sim.take();
}

// The order trades `qty`, and at `level` alone.
void expectTradesAt(SidedSimulator& sim, OrderId id, double qty, double level)
{
  EXPECT_DOUBLE_EQ(sim.filled(id), 0.0);
  sim.at(500).print(level + 0.5, 1.0);
  EXPECT_EQ(sim.take(), kNothing);
  for (int i = 0; i < 12; ++i)
  {
    sim.at(510 + i).print(level, 50.0);
  }
  EXPECT_EQ(sim.filled(id), qty);
}
}  // namespace

TEST(LateReplace, DoesNotTouchTheNextOrderUnderTheId)
{
  for (const OrderId newId : {ORDER, FIRST})
  {
    SCOPED_TRACE("the replace asks for " + std::to_string(newId));
    forEveryKind([&](SidedSimulator& sim, const Kind& kind)
                 {
      const Trail trail = replaceAndAnswer(sim, kind, newId, [&] {
        sim.exec.cancelOrder(ORDER);
        sim.exec.submitOrder(kind.make(sim, ORDER, 3.0, 92.0));
      });
      EXPECT_EQ(without(trail, {"PENDING_TRIGGER"}),
                (Trail{"REPLACE_ACCEPTED 10->" + std::to_string(newId), "CANCELED 10",
                       "SUBMITTED 10", "ACCEPTED 10"}));
      EXPECT_TRUE(sim.listed(ORDER));
      EXPECT_FALSE(sim.listed(FIRST));
      expectTradesAt(sim, ORDER, 3.0, 92.0); });
  }
}

TEST(LateReplace, DoesNotTouchAnOrderThatTookTheIdOfARenamedOne)
{
  forEveryKind([](SidedSimulator& sim, const Kind& kind)
               {
    const Trail trail = replaceAndAnswer(sim, kind, ORDER, [&] {
      sim.exec.replaceOrder(ORDER, kind.make(sim, SECOND, 4.0, 85.0));
      sim.exec.submitOrder(kind.make(sim, ORDER, 3.0, 92.0));
    });
    EXPECT_EQ(without(trail, {"PENDING_TRIGGER"}),
              (Trail{"REPLACE_ACCEPTED 10->10", "REPLACED 10->1005", "SUBMITTED 10",
                     "ACCEPTED 10"}));
    EXPECT_TRUE(sim.listed(SECOND));
    expectTradesAt(sim, ORDER, 3.0, 92.0); });
}

TEST(LateReplace, IsAppliedToTheSameOrderReplacedAgainMeanwhile)
{
  for (const OrderId newId : {ORDER, FIRST})
  {
    SCOPED_TRACE("the replace asks for " + std::to_string(newId));
    forEveryKind([&](SidedSimulator& sim, const Kind& kind)
                 {
      const std::string change = "10->" + std::to_string(newId);
      EXPECT_EQ(replaceAndAnswer(sim, kind, newId,
                                 [&] {
                                   sim.exec.replaceOrder(ORDER, kind.make(sim, ORDER, 3.0, 92.0));
                                 }),
                (Trail{"REPLACE_ACCEPTED " + change, "REPLACED 10->10", "REPLACED " + change}));
      EXPECT_EQ(sim.listed(ORDER), newId == ORDER);
      expectTradesAt(sim, newId, 7.0, 95.0); });
  }
}

TEST(LateReplace, IsDroppedWhenTheOrderIsCancelledInTheEvent)
{
  forEveryKind([](SidedSimulator& sim, const Kind& kind)
               {
    EXPECT_EQ(replaceAndAnswer(sim, kind, FIRST, [&] { sim.exec.cancelOrder(ORDER); }),
              (Trail{"REPLACE_ACCEPTED 10->1004", "CANCELED 10"}));
    EXPECT_FALSE(sim.listed(ORDER));
    EXPECT_FALSE(sim.listed(FIRST));
    sim.at(500).print(85.0, 50.0);
    EXPECT_EQ(sim.take(), kNothing); });
}

TEST(LateReplace, WhatTheOrderTradesInTheEventCounts)
{
  for (const OrderId newId : {ORDER, FIRST})
  {
    SCOPED_TRACE("the replace asks for " + std::to_string(newId));
    onEitherSide(kWholeTrades, [&](SidedSimulator& sim)
                 {
      const std::string change = "10->" + std::to_string(newId);
      sim.levels({{80.0, 50.0}}, {{101.0, 4.0}, {120.0, 50.0}});
      sim.at(90).rest(sim.order(ORDER, 10.0, 90.0));
      sim.exec.setReplaceAckLatency(50, 0);
      sim.at(100).exec.replaceOrder(ORDER, sim.order(newId, 7.0, 95.0));
      sim.exec.setReplaceAckLatency(0, 0);
      sim.take();
      sim.on("REPLACE_ACCEPTED " + change, [&] {
        sim.exec.replaceOrder(ORDER, sim.order(ORDER, 10.0, 101.0));
        EXPECT_EQ(sim.filled(ORDER), 4.0);
      });
      sim.at(150).print(110.0, 1.0);
      EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED " + change, "REPLACED 10->10",
                                   "PARTIALLY_FILLED 10 4@101 taker", "REPLACED " + change}));
      EXPECT_EQ(sim.left(newId), 3.0);
      quietBook(sim.at(160));
      sim.print(95.0, 50.0);
      EXPECT_EQ(sim.take(), (Trail{"FILLED " + std::to_string(newId) + " 3@95 maker"}));
      EXPECT_EQ(soldBy(sim, {ORDER, FIRST}), 7.0); });
  }
}
