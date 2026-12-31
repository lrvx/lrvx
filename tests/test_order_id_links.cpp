/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An order id names one live order, also when orders belong together: whose
// ids a pair (OCO) and a bracket hold, for how long, and which order the link
// between them is about.

#include "support/simulator_harness.h"

#include "lrvx/execution/composite_order_logic.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
using ArmMode = SimulatedExecutor::BracketArmMode;

std::string text(OrderId id) { return std::to_string(id); }

// Every way an id is held: by an order of each kind, by one that waits for the
// next bar, and by one on its way to the venue.
std::vector<std::pair<std::string, std::function<void(Simulator&, OrderId)>>> holders()
{
  std::vector<std::pair<std::string, std::function<void(Simulator&, OrderId)>>> all;
  for (const OrderKind& kind : workingOrderKinds())
  {
    all.emplace_back(kind.name, [make = kind.make](Simulator& sim, OrderId id)
                     { sim.exec.submitOrder(make(id)); });
  }
  all.emplace_back("held during a bar", [](Simulator& sim, OrderId id)
                   { sim.inBarCallback([&]
                                       { sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 95.0)); }); });
  all.emplace_back("on its way", [](Simulator& sim, OrderId id)
                   {
                     sim.exec.setSubmitAckLatency(10, 0);
                     sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 95.0));
                     sim.exec.setSubmitAckLatency(0, 0); });
  return all;
}

class OrderIdLinks : public WithAndWithoutCallback
{
 protected:
  int64_t now() const { return sim.clock.nowNs().raw(); }

  // Each of the ids is free, and is so again afterwards.
  void expectAllFree(std::initializer_list<OrderId> ids)
  {
    for (const OrderId id : ids)
    {
      SCOPED_TRACE("order " + text(id));
      EXPECT_FALSE(sim.listed(id));
      expectFree(id);
      sim.exec.cancelOrder(id);
      expectEvents({"CANCELED " + text(id)});
    }
  }

  BracketState state() const { return sim.exec.bracketStatus(1).state; }
};

INSTANTIATE_TEST_SUITE_P(Callback, OrderIdLinks, testing::Bool(),
                         [](const auto& info)
                         { return info.param ? "Set" : "None"; });

// Bracket 1 for ten lots, at a venue with a queue: its entry at 100 and its
// target at 110 fill in parts, and the stop waits at 90. The exits are sent
// with the first part of the entry.
struct PartialDesk : Simulator
{
  PartialDesk()
  {
    exec.setQueueModel(QueueModel::TOB, 8);
    exec.setBracketChildArmMode(ArmMode::OnPartialFill);
    at(1).depth({{99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
    exec.submitBracket(bracket(1, 100.0, 110.0, 90.0, 10.0));
    buy(4.0);
    EXPECT_EQ(take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "PARTIALLY_FILLED 3 4@100 maker",
                             "SUBMITTED 4", "ACCEPTED 4", "SUBMITTED 5", "ACCEPTED 5",
                             "PENDING_TRIGGER 5"}));
  }

  void buy(double qty) { trade(100.0, qty, Side::SELL); }
  void sell(double qty) { trade(110.0, qty, Side::BUY); }
};

// Buys at the market and has its exits at 110 and 80.
void enterBracket(Simulator& sim)
{
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitBracket(bracket(1, 101.0, 110.0, 80.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "FILLED 3 1@101 taker", "SUBMITTED 4",
                               "ACCEPTED 4", "SUBMITTED 5", "ACCEPTED 5", "PENDING_TRIGGER 5"}));
}
}  // namespace

// ---------------------------------------------------------------------------
// A pair of which one order cancels the other
// ---------------------------------------------------------------------------

TEST_P(OrderIdLinks, ARefusedOrderDoesNotEndTheOtherLegOfAPair)
{
  sim.exec.submitOCO(restingPair());
  expectTaken(1);
  expectTaken(2);
  EXPECT_TRUE(sim.listed(1));
  EXPECT_TRUE(sim.listed(2));

  sim.at(2).trade(94.0, 1.0, Side::SELL);
  expectEvents({"FILLED 1 1@95 maker", "CANCELED 2"});
}

TEST_P(OrderIdLinks, APairWithATakenIdIsRefusedWhole)
{
  for (const auto& [name, hold] : holders())
  {
    for (const OrderId taken : {1, 2})
    {
      SCOPED_TRACE(text(taken) + " is taken by an order " + name);
      hold(sim, taken);
      sim.take();
      sim.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 96.0),
                          .order2 = limit(2, Side::SELL, 1.0, 108.0)});
      expectEvents({"REJECTED 1 duplicate_order_id", "REJECTED 2 duplicate_order_id"});
      EXPECT_TRUE(sim.listed(taken));
      expectAllFree({3 - taken});

      sim.at(now() + 20).book(100.0, 101.0);
      sim.take();
      sim.exec.cancelOrder(taken);
      expectEvents({"CANCELED " + text(taken)});
      expectAllFree({1, 2});
    }
  }
  expectFills({});
}

TEST_P(OrderIdLinks, APairOfOneIdIsRefused)
{
  sim.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 105.0),
                      .order2 = limit(1, Side::SELL, 1.0, 105.0)});
  expectEvents({"REJECTED 1 duplicate_order_id", "REJECTED 1 duplicate_order_id"});
  expectAllFree({1});
  expectFills({});
}

TEST_P(OrderIdLinks, TheFillOfAnOrderWhoseIdAPairWantedIsItsOwn)
{
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 85.0));
  sim.exec.submitOCO(
      {.order1 = limit(1, Side::BUY, 1.0, 95.0), .order2 = limit(2, Side::BUY, 1.0, 96.0)});
  sim.at(2).trade(94.0, 1.0, Side::SELL);
  expectFills({});
  EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
  sim.at(3).trade(84.0, 1.0, Side::SELL);
  expectFills({{1, 1.0, 85.0}});
}

TEST_P(OrderIdLinks, ALegTakesTheLinkToItsNewIdAndLeavesTheOldIdWithoutOne)
{
  using enum OrderEventStatus;
  for (const OrderEventStatus end : {FILLED, CANCELED, EXPIRED})
  {
    for (const OrderId ending : {1, 2})
    {
      for (const bool renamesEnding : {false, true})
      {
        for (const bool renamesOther : {false, true})
        {
          // A new price sends the leg to the back of the queue.
          for (const double shift : {0.0, 1.0})
          {
            const OrderId other = 3 - ending;
            SCOPED_TRACE(std::string(nameOf(end)) + " " + text(ending) + ", new ids: " +
                         (renamesEnding ? text(ending) : "") + " " +
                         (renamesOther ? text(other) : "") + ", shift " + std::to_string(shift));
            const int64_t start = now();
            const auto leg = [&](OrderId which, OrderId id, double away)
            {
              const Order o = which == 1 ? limit(id, Side::BUY, 1.0, 95.0 - away)
                                         : limit(id, Side::SELL, 1.0, 105.0 + away);
              return end == EXPIRED && which == ending ? goodTill(o, start + 50) : o;
            };
            sim.exec.submitOCO({.order1 = leg(1, 1, 0.0), .order2 = leg(2, 2, 0.0)});
            const auto rename = [&](OrderId which)
            {
              sim.exec.replaceOrder(which, leg(which, which + 10, shift));
              sim.exec.submitOrder(limit(which, Side::BUY, 0.25, 90.0));
              return which + 10;
            };
            const OrderId endingNow = renamesEnding ? rename(ending) : ending;
            const OrderId otherNow = renamesOther ? rename(other) : other;
            sim.take();

            std::string last = std::string(nameOf(end)) + " " + text(endingNow);
            sim.at(start + 10);
            if (end == FILLED)
            {
              ending == 1 ? sim.trade(93.0, 5.0, Side::SELL) : sim.trade(107.0, 5.0, Side::BUY);
              const double away = renamesEnding ? shift : 0.0;
              last += " 1@" + std::to_string(ending == 1 ? static_cast<int>(95.0 - away) : static_cast<int>(105.0 + away)) +
                      " maker";
            }
            else if (end == CANCELED)
            {
              sim.exec.cancelOrder(endingNow);
            }
            sim.at(start + 60).book(100.0, 101.0);
            expectEvents({last, "CANCELED " + text(otherNow)});
            EXPECT_FALSE(sim.listed(endingNow));
            EXPECT_FALSE(sim.listed(otherNow));
            EXPECT_EQ(sim.left(ending), renamesEnding ? 0.25 : 0.0);
            EXPECT_EQ(sim.left(other), renamesOther ? 0.25 : 0.0);

            // Nor do the orders under the old ids end each other.
            for (const OrderId id : {1, 2})
            {
              if (sim.listed(id))
              {
                sim.exec.cancelOrder(id);
                expectEvents({"CANCELED " + text(id)});
              }
            }
            expectAllFree({1, 2, 11, 12});
          }
        }
      }
    }
  }
}

TEST_P(OrderIdLinks, APairHeldDuringABarHoldsBothIds)
{
  sim.at(2).inBarCallback(
      [&]
      {
        sim.exec.submitOCO(restingPair());
        expectEvents({});
        sim.exec.submitOrder(limit(2, Side::BUY, 5.0, 105.0));
        expectEvents({"REJECTED 2 duplicate_order_id"});
        sim.exec.submitOCO(
            {.order1 = limit(6, Side::BUY, 1.0, 95.0), .order2 = limit(1, Side::SELL, 1.0, 105.0)});
        expectEvents({"REJECTED 6 duplicate_order_id", "REJECTED 1 duplicate_order_id"});
      });
  sim.at(3).flatBar(100.0);
  expectEvents({"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2"});
  sim.at(4).trade(94.0, 1.0, Side::SELL);
  expectEvents({"FILLED 1 1@95 maker", "CANCELED 2"});
  expectAllFree({1, 2, 6});
}

TEST_P(OrderIdLinks, ALegHeldDuringABarIsCancelledOrRenamedWithItsLink)
{
  sim.at(2).inBarCallback(
      [&]
      {
        sim.exec.submitOCO(restingPair());
        sim.exec.cancelOrder(2);
        expectEvents({"CANCELED 2", "CANCELED 1"});

        sim.exec.submitOCO(restingPair());
        sim.exec.replaceOrder(2, limit(5, Side::SELL, 1.0, 105.0));
        expectEvents({"REPLACED 2->5"});
        sim.exec.submitOrder(limit(2, Side::BUY, 0.25, 90.0));
      });
  sim.at(3).flatBar(100.0);
  sim.take();
  sim.at(4).trade(94.0, 1.0, Side::SELL);
  expectEvents({"FILLED 1 1@95 maker", "CANCELED 5"});
  EXPECT_DOUBLE_EQ(sim.left(2), 0.25);
  sim.exec.cancelOrder(2);
  expectEvents({"CANCELED 2"});
  expectAllFree({1, 2, 5});
}

TEST_P(OrderIdLinks, ThePairOnItsWayHoldsBothIds)
{
  sim.exec.setSubmitAckLatency(10, 0);
  sim.exec.submitOCO(
      {.order1 = limit(1, Side::BUY, 1.0, 105.0), .order2 = limit(2, Side::SELL, 1.0, 110.0)});
  expectTaken(1);
  expectTaken(2);
  sim.at(20).book(100.0, 101.0);
  expectEvents({"ACCEPTED 1", "FILLED 1 1@101 taker", "CANCELED 2"});
  sim.exec.setSubmitAckLatency(0, 0);
  sim.at(40).book(100.0, 101.0);
  expectEvents({});
  expectAllFree({1, 2});
}

TEST(OrderIdLinksEvents, TheSecondLegHoldsItsIdBeforeItGoesOut)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  const auto submit = [&]
  { sim.exec.submitOrder(limit(2, Side::BUY, 3.0, 90.0)); };
  for (const char* line : {"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@101 taker", "CANCELED 2"})
  {
    sim.on(line, submit);
  }
  sim.exec.submitOCO(
      {.order1 = limit(1, Side::BUY, 1.0, 105.0), .order2 = limit(2, Side::SELL, 1.0, 110.0)});
  const std::string refused = "REJECTED 2 duplicate_order_id";
  EXPECT_EQ(sim.trail(), (Trail{"SUBMITTED 1", refused, "ACCEPTED 1", refused,
                                "FILLED 1 1@101 taker", refused, "CANCELED 2", "SUBMITTED 2",
                                "ACCEPTED 2"}));
  EXPECT_DOUBLE_EQ(sim.left(2), 3.0);
}

TEST(OrderIdLinksEvents, AnOrderThatReusesAnIdOfThePairIsNotCancelledWithIt)
{
  struct Reuse
  {
    const char* name;
    OrderId id;
    std::function<void(Simulator&)> prepare;
    Trail then;
  };
  const Reuse reuses[] = {
      {"of the leg that ended", 1, [](Simulator&) {}, {"SUBMITTED 1", "ACCEPTED 1", "CANCELED 2"}},
      {"of the other leg, cancelled", 2, [](Simulator& sim)
       { sim.exec.cancelOrder(2); },
       {"CANCELED 2", "SUBMITTED 2", "ACCEPTED 2"}},
      {"of the other leg, renamed", 2, [](Simulator& sim)
       { sim.exec.replaceOrder(2, limit(5, Side::SELL, 1.0, 105.0)); },
       {"REPLACED 2->5", "SUBMITTED 2", "ACCEPTED 2", "CANCELED 5"}},
  };
  using enum OrderEventStatus;
  for (const OrderEventStatus end : {FILLED, CANCELED, EXPIRED})
  {
    for (const Reuse& reuse : reuses)
    {
      SCOPED_TRACE(std::string(nameOf(end)) + ", the id " + reuse.name);
      Simulator sim;
      sim.at(1).book(100.0, 101.0);
      OCOParams pair = restingPair();
      pair.order1 = goodTill(pair.order1, 50);
      sim.exec.submitOCO(pair);
      sim.take();
      const std::string last =
          std::string(nameOf(end)) + (end == FILLED ? " 1 1@95 maker" : " 1");
      sim.on(last, [&]
             {
               reuse.prepare(sim);
               sim.exec.submitOrder(limit(reuse.id, Side::BUY, 3.0, 90.0)); });
      sim.at(10);
      if (end == FILLED)
      {
        sim.trade(94.0, 1.0, Side::SELL);
      }
      else if (end == CANCELED)
      {
        sim.exec.cancelOrder(1);
      }
      sim.at(60).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), concat({{last}, reuse.then}));
      EXPECT_DOUBLE_EQ(sim.left(reuse.id), 3.0);
      EXPECT_FALSE(sim.listed(3 - reuse.id));
      EXPECT_FALSE(sim.listed(5));
      sim.exec.cancelOrder(reuse.id);
      EXPECT_EQ(sim.take(), (Trail{"CANCELED " + text(reuse.id)}));
    }
  }
}

TEST(OrderIdLinksEvents, APairStartsAgainFromTheLastEventOfThePair)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOCO(restingPair());
  sim.take();
  const auto again = [&]
  { sim.exec.submitOCO(restingPair()); };
  sim.on("FILLED 1 1@95 maker", again);
  sim.on("CANCELED 2", again);
  sim.at(2).trade(94.0, 1.0, Side::SELL);
  // In the first event the id of the other leg is still taken.
  EXPECT_EQ(sim.take(),
            (Trail{"FILLED 1 1@95 maker", "REJECTED 1 duplicate_order_id",
                   "REJECTED 2 duplicate_order_id", "CANCELED 2", "SUBMITTED 1", "ACCEPTED 1",
                   "SUBMITTED 2", "ACCEPTED 2"}));
  sim.at(3).trade(106.0, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), (Trail{"FILLED 2 1@105 maker", "CANCELED 1"}));
}

TEST(OrderIdLinksEvents, AnOrderHandsItsIdToAPairOrABracketInItsLastEvent)
{
  using enum OrderEventStatus;
  for (const OrderEventStatus end : {FILLED, CANCELED, EXPIRED})
  {
    for (const OrderId id : {1, 2, 3, 4, 5})
    {
      SCOPED_TRACE(std::string(nameOf(end)) + " " + text(id));
      const bool pair = id < 3;
      Simulator sim;
      sim.at(1).book(100.0, 101.0);
      sim.exec.submitOrder(goodTill(limit(id, Side::BUY, 1.0, 95.0), 50));
      sim.take();
      const std::string last =
          std::string(nameOf(end)) + " " + text(id) + (end == FILLED ? " 1@95 maker" : "");
      sim.on(last, [&]
             { pair ? sim.exec.submitOCO(restingPair())
                    : sim.exec.submitBracket(bracket(1, 95.0, 105.0, 80.0)); });
      sim.at(10);
      if (end == FILLED)
      {
        sim.trade(94.0, 1.0, Side::SELL);
      }
      else if (end == CANCELED)
      {
        sim.exec.cancelOrder(id);
      }
      sim.at(60).book(100.0, 101.0);
      EXPECT_EQ(sim.take(),
                pair ? (Trail{last, "SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2"})
                     : (Trail{last, "SUBMITTED 3", "ACCEPTED 3"}));

      sim.at(61).trade(94.0, 1.0, Side::SELL);
      EXPECT_EQ(sim.take(), pair ? (Trail{"FILLED 1 1@95 maker", "CANCELED 2"})
                                 : (Trail{"FILLED 3 1@95 maker", "SUBMITTED 4", "ACCEPTED 4",
                                          "SUBMITTED 5", "ACCEPTED 5", "PENDING_TRIGGER 5"}));
      if (!pair)
      {
        sim.at(62).trade(106.0, 1.0, Side::BUY);
        EXPECT_EQ(sim.take(), (Trail{"FILLED 4 1@105 maker", "CANCELED 5"}));
        EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::TP_FILLED);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// A bracket
// ---------------------------------------------------------------------------

TEST_P(OrderIdLinks, TheLegsOfABracketHoldTheirIds)
{
  sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 85.0));
  sim.exec.submitBracket(bracket(1, 98.0, 110.0, 80.0));
  for (const OrderId leg : {3, 4, 5})
  {
    expectTaken(leg);
    sim.exec.replaceOrder(9, limit(leg, Side::BUY, 1.0, 86.0));
    expectEvents({"REPLACE_REJECTED 9 duplicate_order_id"});
    sim.exec.submitOCO({.order1 = limit(6, Side::BUY, 1.0, 95.0),
                        .order2 = limit(leg, Side::SELL, 1.0, 105.0)});
    expectEvents({"REJECTED 6 duplicate_order_id", "REJECTED " + text(leg) + " duplicate_order_id"});
  }
  sim.at(2).trade(97.0, 1.0, Side::SELL);
  ASSERT_EQ(state(), BracketState::ENTRY_FILLED);
  expectTaken(4);
  expectTaken(5);

  sim.at(3).trade(111.0, 5.0, Side::BUY);
  expectEvents({"FILLED 4 1@110 maker", "CANCELED 5"});
  EXPECT_EQ(state(), BracketState::TP_FILLED);
  expectFills({{3, 1.0, 98.0}, {4, 1.0, 110.0}});
  expectAllFree({3, 4, 5, 6});
}

TEST_P(OrderIdLinks, ABracketWithATakenIdIsRefusedWhole)
{
  for (const auto& [name, hold] : holders())
  {
    for (const OrderId taken : {3, 4, 5})
    {
      for (const bool inBar : {false, true})
      {
        SCOPED_TRACE(text(taken) + " is taken by an order " + name + (inBar ? ", in a bar" : ""));
        hold(sim, taken);
        sim.take();
        const auto submit = [&]
        {
          sim.exec.submitBracket(bracket(1, 96.0, 108.0, 80.0));
          expectEvents({"REJECTED 3 duplicate_order_id"});
        };
        inBar ? sim.inBarCallback(submit) : submit();
        EXPECT_EQ(state(), BracketState::CANCELED);
        for (const OrderId leg : {3, 4, 5})
        {
          EXPECT_EQ(sim.listed(leg), leg == taken) << "order " << leg;
          if (leg != taken)
          {
            expectAllFree({leg});
          }
        }

        sim.at(now() + 20).book(100.0, 101.0);
        sim.take();
        sim.exec.cancelBracket(1);
        expectEvents({});
        EXPECT_TRUE(sim.listed(taken));
        sim.exec.cancelOrder(taken);
        expectEvents({"CANCELED " + text(taken)});
      }
    }
  }
  expectFills({});
}

TEST_P(OrderIdLinks, TheFillOfAnOrderWhoseIdABracketWantedIsItsOwn)
{
  for (const OrderId taken : {3, 4, 5})
  {
    SCOPED_TRACE("order " + text(taken));
    sim.exec.reset();
    sim.at(now() + 1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(taken, Side::BUY, 1.0, 85.0));
    sim.exec.submitBracket(bracket(1, 95.0, 110.0, 70.0));
    sim.take();
    sim.at(now() + 1).trade(94.0, 1.0, Side::SELL);
    expectEvents({});
    sim.at(now() + 1).trade(84.0, 1.0, Side::SELL);
    expectEvents({"FILLED " + text(taken) + " 1@85 maker"});
    sim.at(now() + 1).trade(111.0, 5.0, Side::BUY);
    sim.at(now() + 1).trade(69.0, 5.0, Side::SELL);
    expectEvents({});
    expectFills({{taken, 1.0, 85.0}});
    EXPECT_EQ(state(), BracketState::CANCELED);
    expectAllFree({3, 4, 5});
  }
}

TEST_P(OrderIdLinks, ARefusedBracketLeavesTheActiveOneAsItWas)
{
  const BracketOrder order = bracket(1, 98.0, 110.0, 80.0);
  const auto expectRefused = [&](BracketState stays)
  {
    const BracketStatus before = sim.exec.bracketStatus(1);
    sim.take();
    sim.exec.submitBracket(order);
    expectEvents({"REJECTED 3 duplicate_order_id"});
    const BracketStatus after = sim.exec.bracketStatus(1);
    EXPECT_EQ(after.state, stays);
    EXPECT_EQ(after.entryOrderId, before.entryOrderId);
    EXPECT_EQ(after.tpOrderId, before.tpOrderId);
    EXPECT_EQ(after.stopOrderId, before.stopOrderId);
    EXPECT_EQ(after.entryFilled, before.entryFilled);
  };
  sim.exec.submitBracket(order);
  expectRefused(BracketState::PENDING_ENTRY);
  sim.exec.replaceOrder(3, limit(30, Side::BUY, 1.0, 98.0));
  expectRefused(BracketState::PENDING_ENTRY);
  sim.at(2).trade(97.0, 1.0, Side::SELL);
  expectRefused(BracketState::ENTRY_FILLED);
  // None of its first three ids is taken any more.
  sim.exec.replaceOrder(4, limit(40, Side::SELL, 1.0, 110.0));
  sim.exec.replaceOrder(5, conditional(50, OrderType::STOP_MARKET, Side::SELL, 1.0, 80.0));
  expectRefused(BracketState::ENTRY_FILLED);
  expectAllFree({3, 4, 5});

  sim.at(3).trade(111.0, 1.0, Side::BUY);
  expectEvents({"FILLED 40 1@110 maker", "CANCELED 50"});
  EXPECT_EQ(state(), BracketState::TP_FILLED);
  expectFills({{30, 1.0, 98.0}, {40, 1.0, 110.0}});

  sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 85.0));
  sim.take();
  sim.exec.submitBracket(order);
  expectEvents({"REJECTED 3 duplicate_order_id"});
  EXPECT_EQ(state(), BracketState::CANCELED);
  sim.exec.cancelOrder(4);
  sim.take();
  sim.exec.submitBracket(order);
  expectEvents({"SUBMITTED 3", "ACCEPTED 3"});
  EXPECT_EQ(state(), BracketState::PENDING_ENTRY);
}

TEST_P(OrderIdLinks, AnEntryThatEndsUnfilledEndsItsBracket)
{
  struct End
  {
    const char* name;
    std::function<void(Simulator&, const BracketOrder&)> play;
    Trail events;
  };
  const auto afterSubmit = [](const std::function<void(Simulator&)>& then)
  {
    return [then](Simulator& s, const BracketOrder& order)
    {
      s.exec.submitBracket(order);
      then(s);
    };
  };
  const auto sent = [](const Trail& then)
  { return concat({{"SUBMITTED 3", "ACCEPTED 3"}, then}); };
  const End ends[] = {
      {"cancelled", afterSubmit([](Simulator& s)
                                { s.exec.cancelOrder(3); }),
       sent({"CANCELED 3"})},
      {"cancelled with all", afterSubmit([](Simulator& s)
                                         { s.exec.cancelAllOrders(SYM); }),
       sent({"CANCELED 3"})},
      {"cancelled with the bracket", afterSubmit([](Simulator& s)
                                                 { s.exec.cancelBracket(1); }),
       sent({"CANCELED 3"})},
      {"cancelled after an ack", afterSubmit([](Simulator& s)
                                             {
                                               s.exec.setCancelAckLatency(10, 0);
                                               s.exec.cancelOrder(3);
                                               s.exec.setCancelAckLatency(0, 0);
                                               s.exec.submitOrder(limit(4, Side::BUY, 1.0, 85.0));
                                               s.at(20).book(100.0, 101.0); }),
       sent({"PENDING_CANCEL 3", "REJECTED 4 duplicate_order_id", "CANCELED 3"})},
      {"cancelled under a new id", afterSubmit([](Simulator& s)
                                               {
                                                 s.exec.replaceOrder(3, limit(30, Side::BUY, 1.0, 97.0));
                                                 s.exec.cancelOrder(30); }),
       sent({"REPLACED 3->30", "CANCELED 30"})},
      {"expired", afterSubmit([](Simulator& s)
                              {
                                s.exec.replaceOrder(3, goodTill(limit(3, Side::BUY, 1.0, 97.0), 50));
                                s.at(60).book(100.0, 101.0); }),
       sent({"REPLACED 3->3", "EXPIRED 3"})},
      {"immediate or cancel", afterSubmit([](Simulator& s)
                                          { s.exec.replaceOrder(3, limit(3, Side::BUY, 1.0, 97.0, TimeInForce::IOC)); }),
       sent({"REPLACED 3->3", "CANCELED 3"})},
      {"dropped by an outage", afterSubmit([](Simulator& s)
                                           {
                                             s.exec.setVenueAvailability(&s.venue);
                                             s.venue.scheduleOutage(10, 10, OnOutage::CANCEL_ALL);
                                             s.at(30).book(100.0, 101.0); }),
       sent({"CANCELED 3"})},
      {"cancelled while held during a bar", [](Simulator& s, const BracketOrder& order)
       { s.inBarCallback([&]
                         {
                           s.exec.submitBracket(order);
                           s.exec.submitOrder(limit(4, Side::BUY, 1.0, 85.0));
                           s.exec.cancelOrder(3); }); },
       {"REJECTED 4 duplicate_order_id", "CANCELED 3"}},
      {"refused", [](Simulator& s, const BracketOrder& order)
       {
         s.exec.setSTPMode(STPMode::CancelNewest);
         s.exec.submitOrder(limit(9, Side::SELL, 1.0, 100.5));
         BracketOrder crossing = order;
         crossing.entry.price = Price::fromDouble(100.5);
         s.exec.submitBracket(crossing);
         s.exec.cancelOrder(9); },
       {"SUBMITTED 9", "ACCEPTED 9", "REJECTED 3 stp_cancel_newest", "CANCELED 9"}},
      {"over the rate limit", [](Simulator& s, const BracketOrder& order)
       {
         s.exec.setRateLimitPolicy(budget(1, 1000));
         s.exec.submitOrder(limit(9, Side::BUY, 1.0, 85.0));
         s.exec.submitBracket(order);
         s.exec.clearRateLimitPolicy(); },
       {"SUBMITTED 9", "ACCEPTED 9", "REJECTED_RATE_LIMIT 3"}},
  };
  for (const End& end : ends)
  {
    SCOPED_TRACE(end.name);
    Simulator fresh;
    if (!GetParam())
    {
      fresh.exec.setOrderEventCallback({});
    }
    fresh.at(1).book(100.0, 101.0);
    const BracketOrder order = bracket(1, 98.0, 110.0, 80.0);
    end.play(fresh, order);
    EXPECT_EQ(fresh.take(), GetParam() ? end.events : Trail{});
    EXPECT_EQ(fresh.exec.bracketStatus(1).state, BracketState::CANCELED);

    fresh.at(200).book(100.0, 101.0);
    for (const OrderId leg : {3, 4, 5, 30})
    {
      EXPECT_FALSE(fresh.listed(leg)) << "order " << leg;
      fresh.exec.submitOrder(limit(leg, Side::BUY, 0.5, 90.0));
      EXPECT_DOUBLE_EQ(fresh.left(leg), 0.5) << "order " << leg;
      fresh.exec.cancelOrder(leg);
    }
    fresh.exec.submitBracket(order);
    EXPECT_EQ(fresh.exec.bracketStatus(1).state, BracketState::PENDING_ENTRY);
    EXPECT_DOUBLE_EQ(fresh.left(3), 1.0);
  }
}

namespace
{
constexpr ArmMode kBothArmModes[] = {ArmMode::OnFullFill, ArmMode::OnPartialFill};

// Bracket 1 for ten lots, at a venue with a queue: its entry at 100 and its
// target at 110 fill in parts, and the stop waits at 90.
struct Desk : Simulator
{
  explicit Desk(ArmMode mode)
  {
    exec.setQueueModel(QueueModel::TOB, 8);
    exec.setBracketChildArmMode(mode);
    at(1).depth({{99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
    submit();
    EXPECT_EQ(take(), (Trail{"SUBMITTED 3", "ACCEPTED 3"}));
  }

  void submit()
  {
    exec.submitBracket(bracket(1, 100.0, 110.0, 90.0, 10.0));
  }
  void buy(double qty) { trade(100.0, qty, Side::SELL); }
  void sell(double qty) { trade(110.0, qty, Side::BUY); }

  BracketState state() const { return exec.bracketStatus(1).state; }

  void expectAllFree()
  {
    take();
    for (const OrderId id : {3, 4, 5})
    {
      EXPECT_FALSE(listed(id)) << "order " << id;
      exec.submitOrder(limit(id, Side::BUY, 0.5, 80.0));
      EXPECT_DOUBLE_EQ(left(id), 0.5) << "order " << id;
      exec.cancelOrder(id);
    }
    events.clear();
  }

  // A bracket that has just been sent and has bought nothing.
  void expectNew()
  {
    take();
    EXPECT_EQ(state(), BracketState::PENDING_ENTRY);
    EXPECT_DOUBLE_EQ(left(3), 10.0);
    EXPECT_FALSE(listed(4));
    EXPECT_FALSE(listed(5));
    buy(10.0);
    EXPECT_EQ(take(), (Trail{"FILLED 3 10@100 maker", "SUBMITTED 4", "ACCEPTED 4", "SUBMITTED 5",
                             "ACCEPTED 5", "PENDING_TRIGGER 5"}));
    EXPECT_DOUBLE_EQ(left(4), 10.0);
    sell(10.0);
    EXPECT_EQ(take(), (Trail{"FILLED 4 10@110 maker", "CANCELED 5"}));
    EXPECT_EQ(state(), BracketState::TP_FILLED);
    expectAllFree();
  }
};
}  // namespace

TEST(OrderIdLinksEvents, TheRestOfAnEntryIsCancelledFromItsPartialFill)
{
  for (const int64_t latency : {0, 10})
  {
    SCOPED_TRACE("cancel latency " + std::to_string(latency));
    const Trail cancelled =
        latency == 0 ? Trail{"CANCELED 3"} : Trail{"PENDING_CANCEL 3"};
    const Trail acknowledged = latency == 0 ? Trail{} : Trail{"CANCELED 3"};
    const Trail placed{"SUBMITTED 4", "ACCEPTED 4", "SUBMITTED 5", "ACCEPTED 5",
                       "PENDING_TRIGGER 5"};
    {
      Desk desk(ArmMode::OnFullFill);
      desk.exec.setCancelAckLatency(latency, 0);
      desk.on("PARTIALLY_FILLED 3 4@100 maker", [&]
              { desk.exec.cancelOrder(3); });
      desk.buy(4.0);
      EXPECT_EQ(desk.take(), concat({{"PARTIALLY_FILLED 3 4@100 maker"}, cancelled}));
      desk.at(20).trade(105.0, 1.0, Side::SELL);
      EXPECT_EQ(desk.take(), acknowledged);
      EXPECT_EQ(desk.state(), BracketState::CANCELED);
      desk.exec.setCancelAckLatency(0, 0);
      desk.expectAllFree();
    }
    {
      Desk desk(ArmMode::OnPartialFill);
      desk.exec.setCancelAckLatency(latency, 0);
      desk.on("PARTIALLY_FILLED 3 4@100 maker", [&]
              { desk.exec.cancelOrder(3); });
      desk.buy(4.0);
      EXPECT_EQ(desk.take(), concat({{"PARTIALLY_FILLED 3 4@100 maker"}, cancelled, placed}));
      desk.at(20).trade(105.0, 1.0, Side::SELL);
      EXPECT_EQ(desk.take(), acknowledged);
      EXPECT_EQ(desk.state(), BracketState::ENTRY_FILLED);
      desk.exec.setCancelAckLatency(0, 0);
      desk.sell(10.0);
      EXPECT_EQ(desk.take(), (Trail{"FILLED 4 4@110 maker", "CANCELED 5"}));
      EXPECT_EQ(desk.state(), BracketState::TP_FILLED);
      desk.expectAllFree();
    }
  }
}

TEST(OrderIdLinksEvents, AnExitGetsANewIdFromItsPartialFill)
{
  for (const ArmMode mode : kBothArmModes)
  {
    for (const double newPrice : {110.0, 109.0})
    {
      Desk desk(mode);
      desk.buy(10.0);
      desk.take();
      desk.on("PARTIALLY_FILLED 4 3@110 maker", [&]
              {
                desk.exec.replaceOrder(4, limit(40, Side::SELL, 7.0, newPrice));
                desk.exec.submitOrder(limit(4, Side::BUY, 1.0, 80.0)); });
      desk.sell(3.0);
      EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 4 3@110 maker", "REPLACED 4->40",
                                    "SUBMITTED 4", "ACCEPTED 4", "REPLACED 5->5"}));
      EXPECT_EQ(desk.exec.bracketStatus(1).tpOrderId, 40u);

      desk.trade(newPrice, 7.0, Side::BUY);
      EXPECT_EQ(desk.take(), (Trail{"FILLED 40 7@" + std::to_string(static_cast<int>(newPrice)) +
                                        " maker",
                                    "CANCELED 5"}));
      EXPECT_EQ(desk.state(), BracketState::TP_FILLED);
      EXPECT_DOUBLE_EQ(desk.left(4), 1.0);
      desk.exec.cancelOrder(4);
      EXPECT_EQ(desk.take(), (Trail{"CANCELED 4"}));
      desk.expectAllFree();
    }
  }
}

TEST(OrderIdLinksEvents, TheTargetClosesThePositionFromAFurtherFillOfTheEntry)
{
  Desk desk(ArmMode::OnPartialFill);
  desk.buy(3.0);
  desk.take();
  desk.on("PARTIALLY_FILLED 3 4@100 maker", [&]
          { desk.exec.replaceOrder(4, limit(4, Side::SELL, 7.0, 99.0)); });
  desk.buy(4.0);
  EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 3 4@100 maker", "REPLACED 4->4",
                                "FILLED 4 7@99 taker", "CANCELED 5", "CANCELED 3"}));
  EXPECT_EQ(desk.state(), BracketState::TP_FILLED);
  desk.buy(3.0);
  EXPECT_EQ(desk.take(), Trail{});
  desk.expectAllFree();
}

TEST(OrderIdLinksEvents, ABracketIsCancelledAndSentAgainFromItsOwnFill)
{
  struct Fill
  {
    const char* line;
    double bought;
    double sold;
    Trail cancelled;
  };
  const Fill fills[] = {
      {"PARTIALLY_FILLED 3 4@100 maker", 4.0, 0.0, {"CANCELED 3"}},
      {"FILLED 3 10@100 maker", 10.0, 0.0, {}},
      {"PARTIALLY_FILLED 4 3@110 maker", 10.0, 3.0, {"CANCELED 4", "CANCELED 5"}},
  };
  for (const ArmMode mode : kBothArmModes)
  {
    for (const Fill& fill : fills)
    {
      SCOPED_TRACE(fill.line);
      Desk desk(mode);
      desk.on(fill.line, [&]
              {
                desk.exec.cancelBracket(1);
                desk.submit(); });
      desk.buy(fill.bought);
      if (fill.sold > 0.0)
      {
        desk.take();
        desk.sell(fill.sold);
      }
      EXPECT_EQ(desk.take(),
                concat({{fill.line}, fill.cancelled, {"SUBMITTED 3", "ACCEPTED 3"}}));
      desk.expectNew();
    }
  }
}

TEST(OrderIdLinksEvents, ABracketStartsAgainFromTheLastEventOfTheBracket)
{
  for (const ArmMode mode : kBothArmModes)
  {
    Desk desk(mode);
    desk.buy(10.0);
    desk.take();
    // In the first event the stop still holds its id.
    desk.on("FILLED 4 10@110 maker", [&]
            { desk.submit(); });
    desk.on("CANCELED 5", [&]
            {
              EXPECT_EQ(desk.state(), BracketState::TP_FILLED);
              desk.submit(); });
    desk.sell(10.0);
    EXPECT_EQ(desk.take(), (Trail{"FILLED 4 10@110 maker", "REJECTED 3 duplicate_order_id",
                                  "CANCELED 5", "SUBMITTED 3", "ACCEPTED 3"}));
    desk.expectNew();
  }
}

TEST(OrderIdLinksEvents, AnEntryThatEndsHandsAllThreeIdsToTheNextBracket)
{
  for (const ArmMode mode : kBothArmModes)
  {
    Desk desk(mode);
    desk.on("CANCELED 3", [&]
            { desk.submit(); });
    desk.exec.cancelOrder(3);
    EXPECT_EQ(desk.take(), (Trail{"CANCELED 3", "SUBMITTED 3", "ACCEPTED 3"}));
    desk.expectNew();
  }
}

TEST(OrderIdLinksEvents, ALinkedOrderAnswersItsLateRequestsBeforeTheLinkIsFollowed)
{
  const auto tryAt = [](Simulator& sim, OrderId id, const std::vector<std::string>& lines)
  {
    for (const std::string& line : lines)
    {
      sim.on(line, [&sim, id]
             { sim.exec.submitOrder(limit(id, Side::BUY, 3.0, 80.0)); });
    }
  };
  {
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOCO(restingPair());
    sim.exec.setCancelAckLatency(100, 0);
    sim.exec.cancelOrder(1);
    sim.take();
    tryAt(sim, 1, {"FILLED 1 1@95 maker", "REJECTED 1 late_cancel_after_fill"});
    sim.at(2).trade(94.0, 1.0, Side::SELL);
    EXPECT_EQ(sim.take(),
              (Trail{"FILLED 1 1@95 maker", "REJECTED 1 duplicate_order_id",
                     "REJECTED 1 late_cancel_after_fill", "SUBMITTED 1", "ACCEPTED 1",
                     "CANCELED 2"}));
    EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
  }
  {
    Desk desk(ArmMode::OnFullFill);
    desk.exec.setReplaceAckLatency(100, 0);
    desk.exec.replaceOrder(3, limit(30, Side::BUY, 10.0, 99.0));
    desk.take();
    tryAt(desk, 3, {"FILLED 3 10@100 maker", "REPLACE_REJECTED 3 late_replace_after_fill"});
    desk.at(2);
    desk.buy(10.0);
    EXPECT_EQ(desk.take(),
              (Trail{"FILLED 3 10@100 maker", "REJECTED 3 duplicate_order_id",
                     "REPLACE_REJECTED 3 late_replace_after_fill", "SUBMITTED 3", "ACCEPTED 3",
                     "SUBMITTED 4", "ACCEPTED 4", "SUBMITTED 5", "ACCEPTED 5",
                     "PENDING_TRIGGER 5"}));
    EXPECT_DOUBLE_EQ(desk.left(3), 3.0);
    EXPECT_FALSE(desk.listed(30));
  }
}

TEST(OrderIdLinks, AStopUnderTheIdOfTheFilledEntryIsCancelledOnce)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0));
  sim.exec.replaceOrder(5, conditional(3, OrderType::STOP_MARKET, Side::SELL, 1, 91));
  sim.take();
  sim.at(2).book(111.0, 112.0);
  EXPECT_EQ(sim.take(), (Trail{"FILLED 4 1@110 maker", "CANCELED 3"}));
}

TEST(OrderIdLinks, AStopUnderTheIdOfTheFilledEntryIsAskedToCancelOnce)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0));
  sim.exec.replaceOrder(5, conditional(3, OrderType::STOP_MARKET, Side::SELL, 1, 91));
  sim.exec.setCancelAckLatency(10, 0);
  sim.take();
  sim.exec.cancelBracket(1);
  EXPECT_EQ(sim.trailOf(3), (Trail{"PENDING_CANCEL 3"}));
  EXPECT_EQ(sim.trailOf(4), (Trail{"PENDING_CANCEL 4"}));
}

// ---------------------------------------------------------------------------
// reset()
// ---------------------------------------------------------------------------

TEST(OrderIdLinksEvents, ResetForgetsThePair)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOCO(restingPair());
  sim.exec.reset();
  sim.take();

  sim.at(2).book(100.0, 101.0);
  sim.exec.submitOrder(restingPair().order1);
  sim.exec.submitOrder(restingPair().order2);
  sim.exec.cancelOrder(1);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2",
                               "CANCELED 1"}));
  EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
}

TEST(OrderIdLinksEvents, ResetForgetsWhichOrdersWereLegsOfABracket)
{
  Simulator sim;
  for (int run = 0; run < 2; ++run)
  {
    SCOPED_TRACE(run);
    sim.at(run * 10 + 1).book(100.0, 101.0);
    sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));
    if (run == 0)
    {
      sim.exec.replaceOrder(3, limit(30, Side::BUY, 1.0, 95.0));
      sim.exec.reset();
    }
  }
  sim.exec.submitOrder(limit(30, Side::BUY, 1.0, 97.0));
  sim.take();
  sim.at(20).trade(96.0, 1.0, Side::SELL);
  EXPECT_EQ(sim.take(), (Trail{"FILLED 30 1@97 maker"}));
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::PENDING_ENTRY);
  EXPECT_DOUBLE_EQ(sim.left(3), 1.0);
}

// The second leg waits for the end of an outage when the first one fills.
TEST(OrderIdLinksEvents, ResetForgetsALegThatWasToEndWhenItGoesOut)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  refuseSubmits(sim);
  OCOParams pair = restingPair();
  pair.order2.symbol = SYM + 1;
  sim.inBarCallback([&]
                    { sim.exec.submitOCO(pair); });
  sim.at(5).flatBar(100.0);
  const Price p = Price::fromDouble(100.0);
  sim.at(11).exec.onBar(SYM + 1, p, p, p, p);
  sim.at(12).trade(94.0, 1.0, Side::SELL);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@95 maker"}));
  sim.exec.reset();

  sim.at(30).book(100.0, 101.0);
  sim.exec.submitOrder(limit(2, Side::SELL, 1.0, 105.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2"}));
  EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
}

TEST(OrderIdLinksEvents, ResetFromAnEventOfTheFirstLegTakesTheSecondBack)
{
  for (const char* event : {"SUBMITTED 1", "ACCEPTED 1"})
  {
    SCOPED_TRACE(event);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.on(event, [&]
           { sim.exec.reset(); });
    sim.exec.submitOCO(restingPair());
    EXPECT_EQ(sim.trailOf(2), Trail{});
    EXPECT_FALSE(sim.listed(2));
  }
}

// ---------------------------------------------------------------------------
// The pair itself
// ---------------------------------------------------------------------------

namespace
{
struct CancelledOrders : IOrderExecutor
{
  void submitOrder(const Order&) override {}
  void cancelOrder(OrderId id) override { ids.push_back(id); }

  std::vector<OrderId> ids;
};
}  // namespace

TEST(OrderIdLinksPair, AnOrderIsALegOfItsLastPairOnly)
{
  CancelledOrders cancelled;
  CompositeOrderLogic pairs{0};
  pairs.setExecutor(&cancelled);
  pairs.registerOCO(1, 2);
  pairs.registerOCO(1, 3);
  EXPECT_FALSE(pairs.isLinked(2));
  pairs.onOrderCanceled(limit(2, Side::BUY, 1.0, 95.0));
  EXPECT_EQ(cancelled.ids, (std::vector<OrderId>{}));
  pairs.onOrderFilled(limit(1, Side::BUY, 1.0, 95.0));
  EXPECT_EQ(cancelled.ids, (std::vector<OrderId>{3}));
}

TEST(OrderIdLinksPair, NeitherOrderIsLinkedAfterThePairEnded)
{
  for (const OrderId ends : {1, 2})
  {
    SCOPED_TRACE("order " + std::to_string(ends));
    CancelledOrders cancelled;
    CompositeOrderLogic pairs{0};
    pairs.setExecutor(&cancelled);
    pairs.registerOCO(1, 2);
    EXPECT_TRUE(pairs.isLinked(1));
    EXPECT_TRUE(pairs.isLinked(2));
    pairs.onOrderFilled(limit(ends, Side::BUY, 1.0, 95.0));
    EXPECT_EQ(cancelled.ids, (std::vector<OrderId>{3 - ends}));
    EXPECT_FALSE(pairs.isLinked(1));
    EXPECT_FALSE(pairs.isLinked(2));
  }
}

// A link made by the caller can name an order that is not there.
TEST(OrderIdLinksPair, TheEndOfALinkedOrderIsNotKeptForALaterOrder)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.compositeLogic().registerOCO(1, 2);
  sim.exec.cancelOrder(1);
  sim.take();
  sim.exec.submitOrder(limit(2, Side::SELL, 1.0, 105.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2"}));
  EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
}

// ---------------------------------------------------------------------------
// The legs of a bracket that ends
// ---------------------------------------------------------------------------

TEST(OrderIdLinksEvents, TheOrdersThatEndWithABracketAreGoneTogether)
{
  PartialDesk desk;
  bool heard = false;
  desk.on("CANCELED 5", [&]
          {
            heard = true;
            EXPECT_FALSE(desk.listed(3));
            EXPECT_FALSE(desk.listed(5)); });
  desk.sell(4.0);
  EXPECT_EQ(desk.take(), (Trail{"FILLED 4 4@110 maker", "CANCELED 5", "CANCELED 3"}));
  EXPECT_TRUE(heard);
}

// The first bracket 1 is cancelled, and the cancel of its entry, now order 30,
// is still on its way.
TEST(OrderIdLinksEvents, ALegOfACancelledBracketDoesNotRenameTheLegOfTheNext)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));
  sim.exec.replaceOrder(3, limit(30, Side::BUY, 1.0, 95.0));
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.cancelBracket(1);
  sim.exec.submitBracket(bracket(1, 96.0, 110.0, 80.0));
  sim.exec.replaceOrder(30, limit(31, Side::BUY, 1.0, 95.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "REPLACED 3->30", "PENDING_CANCEL 30",
                               "SUBMITTED 3", "ACCEPTED 3", "REPLACED 30->31"}));
  EXPECT_EQ(sim.exec.bracketStatus(1).entryOrderId, 3u);
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::PENDING_ENTRY);
  sim.at(20).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"CANCELED 31"}));
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::PENDING_ENTRY);
  EXPECT_DOUBLE_EQ(sim.left(3), 1.0);
}

// The filled target still has an answer to come, so its id is still taken.
TEST(OrderIdLinksEvents, CancellingABracketFromTheFillOfAnExitAsksForTheOtherOnly)
{
  Simulator sim;
  enterBracket(sim);
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.cancelOrder(4);
  sim.exec.setRateLimitPolicy(budget(10));
  sim.take();
  sim.on("FILLED 4 1@110 maker", [&]
         { sim.exec.cancelBracket(1); });
  sim.at(2).trade(111.0, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), (Trail{"FILLED 4 1@110 maker", "PENDING_CANCEL 5",
                               "REJECTED 4 late_cancel_after_fill", "CANCELED 5"}));
  EXPECT_EQ(spent(sim), 1u);
}

TEST(OrderIdLinksEvents, TheEndOfABracketLeavesTheEntryOfAnotherUnderTheOldId)
{
  Simulator sim;
  enterBracket(sim);
  sim.exec.submitBracket(bracket(2, 95.0, 115.0, 70.0));
  sim.exec.replaceOrder(6, limit(3, Side::BUY, 1.0, 95.0));
  sim.take();
  sim.at(2).trade(111.0, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), (Trail{"FILLED 4 1@110 maker", "CANCELED 5"}));
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::TP_FILLED);
  EXPECT_EQ(sim.exec.bracketStatus(2).state, BracketState::PENDING_ENTRY);
  EXPECT_DOUBLE_EQ(sim.left(3), 1.0);
}

TEST(OrderIdLinksEvents, AnOrderUnderTheIdOfACancelledExitDoesNotGrowWithTheEntry)
{
  PartialDesk desk;
  desk.exec.cancelOrder(4);
  desk.exec.submitOrder(limit(4, Side::SELL, 1.0, 115.0));
  desk.take();
  desk.buy(3.0);
  EXPECT_EQ(desk.take(), (Trail{"PARTIALLY_FILLED 3 3@100 maker", "REPLACED 5->5"}));
  EXPECT_DOUBLE_EQ(desk.left(4), 1.0);
  EXPECT_DOUBLE_EQ(desk.left(5), 7.0);
}

TEST(OrderIdLinksEvents, AWaitingSubmitUnderTheIdOfAnExitDoesNotGrowWithTheEntry)
{
  PartialDesk desk;
  refuseSubmits(desk);
  desk.at(11).exec.submitOrder(limit(4, Side::SELL, 1.0, 115.0));
  desk.buy(3.0);
  desk.sell(7.0);
  EXPECT_EQ(desk.exec.bracketStatus(1).state, BracketState::TP_FILLED);
  desk.take();
  desk.at(30).depth({{99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 4", "ACCEPTED 4"}));
  EXPECT_DOUBLE_EQ(desk.left(4), 1.0);
}

TEST(OrderIdLinksEvents, ASubmitThatWaitsUnderAReservedIdIsNoOrder)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  refuseSubmits(sim);
  sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));
  sim.take();
  sim.at(11).exec.submitOrder(limit(4, Side::SELL, 1.0, 115.0));
  EXPECT_EQ(sim.take(), Trail{});
  EXPECT_FALSE(sim.exec.orderAsRequested(4));
  sim.at(30).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"REJECTED 4 duplicate_order_id"}));
}

// Both exits are limit orders here. The target has filled and has an answer to
// come when the other exit is moved to a price that trades at once: nothing is
// left for it to sell, and its end is the end of the bracket.
TEST(OrderIdLinksEvents, ASubmitUnderTheIdOfAnExitWithALateAnswerIsRefused)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  BracketOrder order = bracket(1, 101.0, 110.0, 80.0);
  order.stop = {Side::SELL, OrderType::LIMIT, Price::fromDouble(120.0), Price{},
                Quantity::fromDouble(1.0)};
  sim.exec.submitBracket(order);
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.cancelOrder(4);
  sim.take();
  sim.on("FILLED 4 1@110 maker", [&]
         {
           sim.exec.replaceOrder(5, limit(5, Side::SELL, 1.0, 100.0));
           sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 90.0)); });
  sim.at(2).trade(110.5, 1.0, Side::BUY);
  EXPECT_EQ(without(sim.take(), {"REPLACED", "FILLED"}),
            (Trail{"CANCELED 5", "REJECTED 4 duplicate_order_id",
                   "REJECTED 4 late_cancel_after_fill"}));
  EXPECT_FALSE(sim.listed(4));
  EXPECT_FALSE(sim.listed(5));
}

// ---------------------------------------------------------------------------
// Behind the requests that waited for the end of an outage
// ---------------------------------------------------------------------------

namespace
{
// The venue holds order 9 until t=20; the submit of the bracket at t=30 sends it out first.
void holdAnOrder(Simulator& sim)
{
  sim.at(1).book(100.0, 101.0);
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutage(10, 10, OnOutage::HOLD);
  sim.at(11).exec.submitOrder(limit(9, Side::BUY, 1.0, 90.0));
}

// What goes out first, and all that was submitted with it.
struct Submitted
{
  const char* name;
  std::function<void(Simulator&)> submit;
  OrderId first;
  std::vector<OrderId> ids;
};

const Submitted kSubmitted[] = {
    {"an order", [](Simulator& sim)
     { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); },
     1,
     {1}},
    {"a pair", [](Simulator& sim)
     { sim.exec.submitOCO(restingPair()); },
     1,
     {1, 2}},
    {"a bracket", [](Simulator& sim)
     { sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0)); },
     3,
     {3, 4, 5}},
};
}  // namespace

// The event of an order that waited comes before the new order goes out.
TEST(OrderIdLinksEvents, AnOrderEndedBeforeItWentOutIsNotSent)
{
  const std::pair<const char*, std::function<void(Simulator&, OrderId)>> endings[] = {
      {"cancelled", [](Simulator& sim, OrderId id)
       { sim.exec.cancelOrder(id); }},
      {"all cancelled", [](Simulator& sim, OrderId)
       { sim.exec.cancelAllOrders(SYM); }},
      {"reset", [](Simulator& sim, OrderId)
       { sim.exec.reset(); }},
  };
  for (const Submitted& kind : kSubmitted)
  {
    for (const auto& [name, end] : endings)
    {
      SCOPED_TRACE(std::string(kind.name) + ", " + name);
      Simulator sim;
      holdAnOrder(sim);
      sim.on("SUBMITTED 9", [&]
             { end(sim, kind.first); });
      sim.at(30);
      kind.submit(sim);
      const Trail told = sim.take();
      for (const OrderId id : kind.ids)
      {
        const std::string order = std::to_string(id);
        EXPECT_FALSE(sim.listed(id)) << order;
        EXPECT_EQ(std::ranges::count(told, "SUBMITTED " + order), 0) << order;
        EXPECT_LE(std::ranges::count(told, "CANCELED " + order), 1) << order;
      }
      EXPECT_EQ(std::ranges::count(told, "CANCELED " + std::to_string(kind.first)),
                std::string(name) == "reset" ? 0 : 1);

      // Nothing is left of it, and its ids are free.
      sim.at(31).trade(70.0, 1.0, Side::SELL);
      sim.take();
      for (const OrderId id : kind.ids)
      {
        const std::string order = std::to_string(id);
        sim.exec.submitOrder(limit(id, Side::BUY, 0.25, 60.0));
        EXPECT_EQ(sim.take(), (Trail{"SUBMITTED " + order, "ACCEPTED " + order}));
      }
    }
  }
}

TEST(OrderIdLinksEvents, AnOrderReplacedBeforeItWentOutIsSentAsItWasReplaced)
{
  for (const Submitted& kind : kSubmitted)
  {
    SCOPED_TRACE(kind.name);
    Simulator sim;
    holdAnOrder(sim);
    sim.on("SUBMITTED 9", [&]
           { sim.exec.replaceOrder(kind.first, limit(kind.first, Side::BUY, 0.5, 93.0)); });
    sim.at(30);
    kind.submit(sim);
    const std::string order = std::to_string(kind.first);
    EXPECT_EQ(std::ranges::count(sim.take(), "SUBMITTED " + order), 1);
    EXPECT_DOUBLE_EQ(sim.left(kind.first), 0.5);
    sim.at(31).trade(94.0, 1.0, Side::SELL);
    EXPECT_EQ(sim.take(), Trail{});
    sim.at(32).trade(92.0, 1.0, Side::SELL);
    EXPECT_EQ(sim.take().front(), "FILLED " + order + " 0.5@93 maker");
  }
}

// What an outage held or cancelled is told before the order goes out, also when
// no event of the market came in between.
TEST(OrderIdLinksEvents, WhatAnOutageLeftIsToldBeforeTheNextOrder)
{
  const std::tuple<const char*, std::function<void(Simulator&)>, Trail> cases[] = {
      {"the venue is taken away", [](Simulator& sim)
       {
         holdAnOrder(sim);
         sim.at(12).exec.setVenueAvailability(nullptr);
       },
       {"SUBMITTED 9", "ACCEPTED 9"}},
      {"the outage cancels", [](Simulator& sim)
       {
         sim.at(1).book(100.0, 101.0);
         sim.exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutage(10, 10, OnOutage::CANCEL_ALL);
         sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 90.0));
         sim.at(30);
       },
       {"CANCELED 9"}},
  };
  for (const auto& [name, prepare, first] : cases)
  {
    for (const bool cancel : {false, true})
    {
      SCOPED_TRACE(std::string(name) + (cancel ? ", and the order is cancelled" : ""));
      Simulator sim;
      prepare(sim);
      sim.take();
      if (cancel)
      {
        sim.on(first.front(), [&]
               { sim.exec.cancelOrder(1); });
      }
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      Trail told = sim.take();
      EXPECT_EQ(sim.listed(1), !cancel);
      EXPECT_EQ(std::erase(told, "CANCELED 1"), cancel ? 1u : 0u);
      EXPECT_EQ(told, cancel ? first : concat({first, {"SUBMITTED 1", "ACCEPTED 1"}}));
    }
  }
}

TEST(OrderIdLinksEvents, TheEntryOfABracketCancelledBeforeItWentOutIsNotSent)
{
  Simulator sim;
  holdAnOrder(sim);
  sim.on("SUBMITTED 9", [&]
         { sim.exec.cancelBracket(1); });

  sim.at(30);
  sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));

  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::CANCELED);
  EXPECT_FALSE(sim.listed(3)) << "the entry rests, with " << sim.left(3) << " left";
  sim.take();
  sim.at(31).trade(94.0, 1.0, Side::SELL);
  EXPECT_TRUE(sim.take().empty()) << "the entry filled, and it has no exits";
}

TEST(OrderIdLinksEvents, TheExitsOfABracketCancelledBeforeTheyWentOutAreNotSent)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  // The new order 3 waits for the end of the entry and goes out in front of the target.
  bool isEntry = true;
  sim.on("SUBMITTED 3", [&]
         {
           if (!isEntry)
           {
             return;
           }
           isEntry = false;
           sim.exec.cancelOrder(3);
           sim.exec.submitOrder(limit(3, Side::BUY, 2.0, 90.0)); });
  const auto first = sim.strategy;
  int submitted = 0;
  sim.strategy = [&, first](const OrderEvent& ev)
  {
    first(ev);
    if (describe(ev) == "SUBMITTED 3" && ++submitted == 2)
    {
      sim.exec.cancelBracket(1);
    }
  };

  sim.exec.submitBracket(bracket(1, 101.0, 110.0, 80.0));

  std::string all;
  for (const auto& line : sim.take())
  {
    all += line + "\n";
  }
  EXPECT_EQ(submitted, 2) << all;
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::CANCELED) << all;
  EXPECT_FALSE(sim.listed(5)) << all;
  EXPECT_FALSE(sim.listed(4)) << "the target rests, with " << sim.left(4) << " left\n"
                              << all;
}

// ---------------------------------------------------------------------------
// The second leg of a pair waits until the events of the first are out
// ---------------------------------------------------------------------------

TEST(OrderIdNextLeg, ACancelOfTheSecondLegBeforeItWasSentIsNotLost)
{
  for (const char* event : {"SUBMITTED 1", "ACCEPTED 1"})
  {
    SCOPED_TRACE(event);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.on(event, [&]
           { sim.exec.cancelOrder(2); });
    sim.exec.submitOCO(restingPair());
    EXPECT_FALSE(sim.listed(2));
    EXPECT_FALSE(sim.listed(1));
  }
}

TEST(OrderIdNextLeg, CancelAllTakesItBackToo)
{
  for (const char* event : {"SUBMITTED 1", "ACCEPTED 1"})
  {
    SCOPED_TRACE(event);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.on(event, [&]
           { sim.exec.cancelAllOrders(SYM); });
    sim.exec.submitOCO(restingPair());
    EXPECT_EQ(sim.trailOf(2), (Trail{"CANCELED 2"}));
    EXPECT_EQ(sim.trailOf(1).back(), "CANCELED 1");
    EXPECT_FALSE(sim.exec.orderAsRequested(1) || sim.exec.orderAsRequested(2));
  }
}

TEST(OrderIdNextLeg, CancelAllOfAnotherSymbolLeavesIt)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.on("ACCEPTED 1", [&]
         { sim.exec.cancelAllOrders(SYM + 1); });
  sim.exec.submitOCO(restingPair());
  EXPECT_TRUE(sim.listed(1));
  EXPECT_TRUE(sim.listed(2));
}

TEST(OrderIdNextLeg, GoesOutAsItWasReplaced)
{
  for (const OrderId newId : {2, 7})
  {
    SCOPED_TRACE(newId);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.on("SUBMITTED 1", [&]
           {
             EXPECT_TRUE(sim.exec.findOrder(2) != nullptr);
             EXPECT_TRUE(sim.exec.orderAsRequested(2).has_value());
             sim.exec.replaceOrder(2, limit(newId, Side::SELL, 3, 120)); });
    sim.exec.submitOCO(restingPair());
    EXPECT_FALSE(newId == 7 && sim.listed(2));
    ASSERT_TRUE(sim.listed(newId));
    EXPECT_DOUBLE_EQ(sim.left(newId), 3.0);
    EXPECT_EQ(sim.exec.orderAsRequested(newId)->price.toDouble(), 120.0);
    // Still a pair.
    sim.exec.cancelOrder(1);
    EXPECT_FALSE(sim.listed(newId));
  }
}

TEST(OrderIdNextLeg, AStopCancelledWhileTheTargetGoesOutIsNotPlaced)
{
  for (const bool all : {false, true})
  {
    for (const char* event : {"SUBMITTED 4", "ACCEPTED 4"})
    {
      SCOPED_TRACE(std::string(all ? "cancel all from " : "cancel from ") + event);
      Simulator sim;
      sim.at(1).book(100.0, 101.0);
      sim.on(event, [&]
             { all ? sim.exec.cancelAllOrders(SYM) : sim.exec.cancelOrder(5); });
      sim.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0));
      EXPECT_EQ(sim.trailOf(5), (Trail{"CANCELED 5"}));
      EXPECT_EQ(sim.listed(4), !all);
      EXPECT_FALSE(sim.listed(5));
    }
  }
}
