/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What an exception out of the event callback leaves of the orders and their
// ids: an order that is in no book at that moment is gone and its id is free,
// one that is in a book works on. And a random run of everything that takes,
// passes on and frees an id.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
using ArmMode = SimulatedExecutor::BracketArmMode;
constexpr ArmMode kBothArmModes[] = {ArmMode::OnFullFill, ArmMode::OnPartialFill};

std::string text(OrderId id) { return std::to_string(id); }

struct Interrupt
{
};

// The callback throws in the event `line`, which `act` causes. What is live
// after it, and what the venue still has to say when time goes on.
struct Throw
{
  const char* name;
  std::function<void(Simulator&)> prepare;
  std::function<void(Simulator&)> act;
  std::string line;
  std::set<OrderId> live;
  Trail later;
};

std::function<void(Simulator&)> sending(std::vector<Order> orders)
{
  return [orders = std::move(orders)](Simulator& sim)
  {
    for (const Order& order : orders)
    {
      sim.exec.submitOrder(order);
    }
  };
}

std::function<void(Simulator&)> all(std::vector<std::function<void(Simulator&)>> steps)
{
  return [steps = std::move(steps)](Simulator& sim)
  {
    for (const auto& step : steps)
    {
      step(sim);
    }
  };
}

const std::function<void(Simulator&)> kNoSteps = [](Simulator&) {};
const std::function<void(Simulator&)> kAcksArrive = [](Simulator& sim)
{ sim.at(20).book(100.0, 101.0); };

void noLatencies(Simulator& sim)
{
  sim.exec.setSubmitAckLatency(0, 0);
  sim.exec.setCancelAckLatency(0, 0);
  sim.exec.setReplaceAckLatency(0, 0);
}

void slowly(Simulator& sim)
{
  sim.exec.setSubmitAckLatency(10, 0);
  sim.exec.setCancelAckLatency(10, 0);
  sim.exec.setReplaceAckLatency(10, 0);
}

// Every id is either live, and then refused to another order, or free.
void expectOnlyLive(Simulator& sim, const std::set<OrderId>& live)
{
  sim.take();
  for (const OrderId id : {1, 2, 3, 4, 5, 9})
  {
    SCOPED_TRACE("order " + text(id));
    const bool isLive = live.contains(id);
    EXPECT_EQ(sim.listed(id), isLive);
    sim.exec.submitOrder(limit(id, Side::BUY, 0.25, 80.0));
    if (isLive)
    {
      EXPECT_EQ(sim.take(), (Trail{"REJECTED " + text(id) + " duplicate_order_id"}));
    }
    else
    {
      EXPECT_EQ(sim.take(), (Trail{"SUBMITTED " + text(id), "ACCEPTED " + text(id)}));
      sim.exec.cancelOrder(id);
      EXPECT_EQ(sim.take(), (Trail{"CANCELED " + text(id)}));
    }
  }
}

void play(const Throw& c, Simulator& sim)
{
  sim.at(1).book(100.0, 101.0);
  c.prepare(sim);
  sim.take();
  sim.on(c.line, []
         { throw Interrupt{}; });
  EXPECT_THROW(c.act(sim), Interrupt);
  const Trail events = sim.take();
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back(), c.line);
  noLatencies(sim);
  expectOnlyLive(sim, c.live);

  sim.at(200).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), c.later);
  sim.exec.submitOrder(market(20, Side::BUY, 1.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 20", "ACCEPTED 20", "FILLED 20 1@101 taker"}));
  sim.exec.cancelAllOrders(SYM);
  expectOnlyLive(sim, {});
}

Order reduceOnly(Order o)
{
  o.flags.reduceOnly = 1;
  return o;
}

void throwIn(Simulator& sim, const std::string& line)
{
  sim.on(line, []
         { throw Interrupt{}; });
}

void expectFreeIds(Simulator& sim, std::initializer_list<OrderId> ids)
{
  sim.take();
  for (const OrderId id : ids)
  {
    const std::string name = std::to_string(id);
    SCOPED_TRACE("order " + name);
    EXPECT_FALSE(sim.listed(id));
    sim.exec.submitOrder(limit(id, Side::BUY, 0.25, 70.0));
    sim.exec.cancelOrder(id);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED " + name, "ACCEPTED " + name, "CANCELED " + name}));
  }
}
}  // namespace

TEST(OrderIdExceptions, AnOrderInNoBookIsGoneAndItsIdIsFree)
{
  const Order resting = limit(1, Side::BUY, 1.0, 95.0);
  const Order stop = conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 98.0);
  const auto fall = [](Simulator& sim)
  { sim.at(2).trade(97.0, 1.0, Side::SELL); };
  const auto move = [](OrderId to)
  { return [to](Simulator& sim)
    { sim.exec.replaceOrder(1, limit(to, Side::BUY, 1.0, 94.0)); }; };
  const Throw cases[] = {
      {"sent", kNoSteps, sending({market(1, Side::BUY, 1.0)}), "SUBMITTED 1", {}, {}},
      {"sent slowly", slowly, sending({resting}), "SUBMITTED 1", {}, {}},
      {"accepted", kNoSteps, sending({resting}), "ACCEPTED 1", {}, {}},
      {"accepted later",
       all({slowly, sending({resting, limit(2, Side::BUY, 1.0, 95.0)})}),
       kAcksArrive,
       "ACCEPTED 1",
       {2},
       {"ACCEPTED 2"}},
      {"triggered", sending({stop}), fall, "TRIGGERED 1", {}, {}},
      {"triggered to a limit",
       sending({conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 98.0, 99.0)}),
       fall,
       "TRIGGERED 1",
       {},
       {}},
      {"triggered with another",
       sending({stop, conditional(2, OrderType::STOP_LIMIT, Side::SELL, 1.0, 98.0, 99.0)}),
       fall,
       "TRIGGERED 1",
       {2},
       {"TRIGGERED 2"}},
      {"replaced", sending({resting}), move(2), "REPLACED 1->2", {}, {}},
      {"replaced under its id", sending({resting}), move(1), "REPLACED 1->1", {}, {}},
      {"replaced later", all({slowly, sending({resting}), kAcksArrive, move(2)}), [](Simulator& sim)
       { sim.at(40).book(100.0, 101.0); },
       "REPLACED 1->2",
       {},
       {}},
      {"immediate or cancel",
       kNoSteps,
       sending({limit(1, Side::BUY, 8.0, 101.0, TimeInForce::IOC)}),
       "PARTIALLY_FILLED 1 5@101 taker",
       {},
       {}},
      {"nothing left to reduce",
       sending({market(9, Side::BUY, 2.0), reduceOnly(limit(1, Side::SELL, 2.0, 110.0)),
                market(9, Side::SELL, 1.0)}),
       [](Simulator& sim)
       { sim.at(2).trade(111.0, 5.0, Side::BUY); },
       "PARTIALLY_FILLED 1 1@110 maker",
       {},
       {}},
      {"released by a bar",
       [&](Simulator& sim)
       { sim.inBarCallback([&]
                           { sim.exec.submitOrder(resting); }); },
       [](Simulator& sim)
       { sim.at(2).flatBar(100.0); },
       "SUBMITTED 1",
       {},
       {}},
      {"released after an outage",
       [&](Simulator& sim)
       {
         sim.exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutage(10, 5, OnOutage::HOLD);
         sim.at(12).book(100.0, 101.0);
         sim.exec.submitOrder(resting);
       },
       kAcksArrive,
       "SUBMITTED 1",
       {},
       {}},
      {"accepted while an own order makes way",
       [](Simulator& sim)
       {
         sim.exec.setSTPMode(STPMode::CancelOldest);
         sim.exec.submitOrder(limit(1, Side::SELL, 1.0, 100.5));
       },
       sending({limit(2, Side::BUY, 1.0, 100.5)}),
       "CANCELED 1",
       {},
       {}},
      {"cancelled", sending({resting}), [](Simulator& sim)
       { sim.exec.cancelOrder(1); },
       "CANCELED 1",
       {},
       {}},
      {"expired", sending({goodTill(resting, 10)}), kAcksArrive, "EXPIRED 1", {}, {}},
      {"filled", sending({resting}), [](Simulator& sim)
       { sim.at(2).trade(94.0, 1.0, Side::SELL); },
       "FILLED 1 1@95 maker",
       {},
       {}},
      {"refused", [](Simulator& sim)
       {
         sim.exec.setSTPMode(STPMode::CancelNewest);
         sim.exec.submitOrder(limit(2, Side::SELL, 1.0, 100.5));
       },
       sending({limit(1, Side::BUY, 1.0, 100.5)}),
       "REJECTED 1 stp_cancel_newest",
       {2},
       {}},
  };
  for (const Throw& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    play(c, sim);
  }
}

TEST(OrderIdExceptions, AnOrderInABookKeepsItsId)
{
  const Order resting = limit(1, Side::BUY, 1.0, 95.0);
  const auto replaceBy = [](Order order)
  { return [order](Simulator& sim)
    { sim.exec.replaceOrder(1, order); }; };
  const Throw cases[] = {
      {"waits for its trigger",
       kNoSteps,
       sending({conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0)}),
       "PENDING_TRIGGER 1",
       {1},
       {}},
      {"filled in part",
       [](Simulator& sim)
       {
         sim.exec.setQueueModel(QueueModel::TOB, 8);
         sim.exec.submitOrder(limit(1, Side::BUY, 8.0, 100.5));
       },
       [](Simulator& sim)
       { sim.at(2).trade(100.5, 3.0, Side::SELL); },
       "PARTIALLY_FILLED 1 3@100.5 maker",
       {1},
       {}},
      {"cancel sent", all({sending({resting}), slowly}), [](Simulator& sim)
       { sim.exec.cancelOrder(1); },
       "PENDING_CANCEL 1",
       {1},
       {"CANCELED 1"}},
      {"replacement sent",
       all({sending({resting}), slowly}),
       replaceBy(limit(2, Side::BUY, 1.0, 94.0)),
       "REPLACE_SUBMITTED 1->2",
       {1},
       {"REPLACE_ACCEPTED 1->2", "REPLACED 1->2"}},
      {"replacement accepted",
       all({sending({resting}), slowly, replaceBy(limit(2, Side::BUY, 1.0, 94.0))}),
       kAcksArrive,
       "REPLACE_ACCEPTED 1->2",
       {1},
       {}},
      {"made smaller",
       sending({resting}),
       replaceBy(limit(2, Side::BUY, 0.5, 95.0)),
       "REPLACED 1->2",
       {2},
       {}},
      {"trigger moved",
       sending({conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0)}),
       replaceBy(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 91.0)),
       "REPLACED 1->2",
       {2},
       {}},
      {"trailed", sending({trailing(1, Side::SELL, 1.0, 20.0)}), [](Simulator& sim)
       { sim.at(2).trade(105.0, 1.0, Side::BUY); },
       "TRAILING_UPDATED 1 @85",
       {1},
       {}},
      {"replacement refused",
       sending({resting, limit(9, Side::BUY, 1.0, 95.0)}),
       replaceBy(limit(9, Side::BUY, 1.0, 94.0)),
       "REPLACE_REJECTED 1 duplicate_order_id",
       {1, 9},
       {}},
      {"duplicate refused",
       sending({resting}),
       sending({market(1, Side::BUY, 1.0)}),
       "REJECTED 1 duplicate_order_id",
       {1},
       {}},
  };
  for (const Throw& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    play(c, sim);
  }
}

TEST(OrderIdExceptions, OrdersThatEndTogetherAreAllGone)
{
  const auto three = [](Simulator& sim)
  {
    for (const OrderId id : {1, 2, 3})
    {
      sim.exec.submitOrder(goodTill(limit(id, Side::BUY, 1.0, 95.0), 100));
    }
  };
  const auto outage = [](Simulator& sim)
  {
    sim.exec.setVenueAvailability(&sim.venue);
    sim.venue.scheduleOutage(10, 5, OnOutage::CANCEL_ALL);
  };
  for (const OrderId at : {1, 2, 3})
  {
    const Throw cases[] = {
        {"cancelled", three, [](Simulator& sim)
         { sim.exec.cancelAllOrders(SYM); },
         "CANCELED " + text(at),
         {},
         {}},
        {"expired", three, [](Simulator& sim)
         { sim.at(110).book(100.0, 101.0); },
         "EXPIRED " + text(at),
         {},
         {}},
        {"dropped by an outage", all({three, outage}), kAcksArrive, "CANCELED " + text(at), {}, {}},
    };
    for (const Throw& c : cases)
    {
      SCOPED_TRACE(std::string(c.name) + " " + text(at));
      Simulator sim;
      play(c, sim);
    }
  }
}

TEST(OrderIdExceptions, WhatIsLeftOfAPairWorksAlone)
{
  const auto send = [](const OCOParams& pair)
  { return [pair](Simulator& sim)
    { sim.exec.submitOCO(pair); }; };
  const auto fill = [](Simulator& sim)
  { sim.at(2).trade(94.0, 1.0, Side::SELL); };
  const OCOParams rests = restingPair();
  OCOParams crosses = rests;
  crosses.order1.price = Price::fromDouble(101.0);
  OCOParams stopFirst = rests;
  stopFirst.order1 = conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0);
  const Throw cases[] = {
      {"the first is sent", kNoSteps, send(rests), "SUBMITTED 1", {}, {}},
      {"the first is accepted", kNoSteps, send(rests), "ACCEPTED 1", {}, {}},
      {"the first waits for its trigger", kNoSteps, send(stopFirst), "PENDING_TRIGGER 1", {1}, {}},
      {"the first fills at once", kNoSteps, send(crosses), "FILLED 1 1@101 taker", {}, {}},
      {"the second ends unsent", kNoSteps, send(crosses), "CANCELED 2", {}, {}},
      {"the second is sent", kNoSteps, send(rests), "SUBMITTED 2", {1}, {}},
      {"the second is accepted", kNoSteps, send(rests), "ACCEPTED 2", {1}, {}},
      {"the first fills", send(rests), fill, "FILLED 1 1@95 maker", {2}, {}},
      {"the second is cancelled", send(rests), fill, "CANCELED 2", {}, {}},
  };
  for (const Throw& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    play(c, sim);

    // The order that is left does not end a new one under the id of the other.
    Simulator again;
    again.at(1).book(100.0, 101.0);
    c.prepare(again);
    again.on(c.line, []
             { throw Interrupt{}; });
    EXPECT_THROW(c.act(again), Interrupt);
    for (const OrderId left : c.live)
    {
      again.exec.submitOrder(limit(3 - left, Side::BUY, 1.0, 80.0));
      again.take();
      again.exec.cancelOrder(left);
      EXPECT_EQ(again.take(), (Trail{"CANCELED " + text(left)}));
      EXPECT_DOUBLE_EQ(again.left(3 - left), 1.0);
    }
  }
}

TEST(OrderIdExceptions, WhatIsLeftOfABracket)
{
  const auto send = [](Simulator& sim)
  { sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0)); };
  const auto fill = [](Simulator& sim)
  { sim.at(2).trade(94.0, 1.0, Side::SELL); };
  using enum BracketState;
  struct Case
  {
    Throw thrown;
    std::optional<BracketState> state;
  };
  const Case cases[] = {
      {{"the entry is sent", kNoSteps, send, "SUBMITTED 3", {}, {}}, CANCELED},
      {{"the entry is accepted", kNoSteps, send, "ACCEPTED 3", {}, {}}, CANCELED},
      {{"the entry fills", send, fill, "FILLED 3 1@95 maker", {}, {}}, CANCELED},
      {{"the target is sent", send, fill, "SUBMITTED 4", {}, {}}, std::nullopt},
      {{"the target is accepted", send, fill, "ACCEPTED 4", {}, {}}, std::nullopt},
      {{"the stop is sent", send, fill, "SUBMITTED 5", {4}, {}}, ENTRY_FILLED},
      {{"the stop is accepted", send, fill, "ACCEPTED 5", {4}, {}}, ENTRY_FILLED},
      {{"the stop waits", send, fill, "PENDING_TRIGGER 5", {4, 5}, {}}, ENTRY_FILLED},
  };
  for (const auto& [thrown, state] : cases)
  {
    SCOPED_TRACE(thrown.name);
    Simulator sim;
    play(thrown, sim);

    Simulator again;
    again.at(1).book(100.0, 101.0);
    thrown.prepare(again);
    again.on(thrown.line, []
             { throw Interrupt{}; });
    EXPECT_THROW(thrown.act(again), Interrupt);
    if (state)
    {
      EXPECT_EQ(again.exec.bracketStatus(1).state, *state);
    }
    if (thrown.live.empty())
    {
      again.at(3).book(100.0, 101.0);
      again.take();
      send(again);
      EXPECT_EQ(again.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3"}));
      EXPECT_EQ(again.exec.bracketStatus(1).state, PENDING_ENTRY);
      again.at(4);
      fill(again);
    }
    // Whatever exits there are go on to end the bracket.
    again.take();
    again.at(5).trade(111.0, 1.0, Side::BUY);
    Trail closed{"FILLED 4 1@110 maker"};
    if (thrown.live.empty() || thrown.live.contains(5))
    {
      closed.push_back("CANCELED 5");
    }
    EXPECT_EQ(again.take(), closed);
    EXPECT_EQ(again.exec.bracketStatus(1).state, TP_FILLED);
    expectOnlyLive(again, {});
  }
}

TEST(OrderIdExceptions, AnEntryThatFilledInPartWorksOn)
{
  for (const ArmMode mode : kBothArmModes)
  {
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 8);
    sim.exec.setBracketChildArmMode(mode);
    sim.at(1).depth({{99.0, 50.0}}, {{101.0, 50.0}, {120.0, 50.0}});
    sim.exec.submitBracket(bracket(1, 100.0, 110.0, 90.0, 10.0));
    sim.on("PARTIALLY_FILLED 3 4@100 maker", []
           { throw Interrupt{}; });
    EXPECT_THROW(sim.trade(100.0, 4.0, Side::SELL), Interrupt);
    EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::PENDING_ENTRY);
    EXPECT_DOUBLE_EQ(sim.left(3), 6.0);
    sim.take();
    for (const OrderId id : {3, 4, 5})
    {
      sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 80.0));
      EXPECT_EQ(sim.take(), (Trail{"REJECTED " + text(id) + " duplicate_order_id"}));
    }

    sim.trade(100.0, 6.0, Side::SELL);
    EXPECT_EQ(sim.take(), (Trail{"FILLED 3 6@100 maker", "SUBMITTED 4", "ACCEPTED 4",
                                 "SUBMITTED 5", "ACCEPTED 5", "PENDING_TRIGGER 5"}));
    sim.trade(110.0, 10.0, Side::BUY);
    EXPECT_EQ(sim.take(), (Trail{"FILLED 4 10@110 maker", "CANCELED 5"}));
    EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::TP_FILLED);
    expectOnlyLive(sim, {});
  }
}

// From one of the late answers as from the fill itself.
TEST(OrderIdExceptions, AFilledOrderWithLateAnswersIsGone)
{
  const auto prepare = all({slowly, sending({limit(1, Side::BUY, 1.0, 95.0)}), kAcksArrive,
                            [](Simulator& sim)
                            {
                              sim.exec.cancelOrder(1);
                              sim.exec.cancelOrder(1);
                              sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
                            }});
  for (const char* line : {"FILLED 1 1@95 maker", "REJECTED 1 late_cancel_after_fill",
                           "REPLACE_REJECTED 1 late_replace_after_fill"})
  {
    SCOPED_TRACE(line);
    Simulator sim;
    play({line, prepare, [](Simulator& s)
          { s.at(21).trade(94.0, 1.0, Side::SELL); },
          line,
          {},
          {}},
         sim);
  }
}

TEST(OrderIdExceptions, ANestedExceptionTheCallbackCatchesDoesNotTouchTheOuterOrder)
{
  const Order resting = limit(1, Side::BUY, 1.0, 95.0);
  const std::vector<std::pair<std::function<void(Simulator&)>, std::vector<std::string>>> outers = {
      {sending({resting}), {"SUBMITTED 1", "ACCEPTED 1"}},
      {sending({limit(1, Side::BUY, 8.0, 101.0, TimeInForce::IOC)}),
       {"SUBMITTED 1", "ACCEPTED 1", "PARTIALLY_FILLED 1 5@101 taker", "CANCELED 1"}},
      {all({sending({conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 98.0)}),
            [](Simulator& sim)
            { sim.at(2).trade(97.0, 1.0, Side::SELL); }}),
       {"SUBMITTED 1", "PENDING_TRIGGER 1", "TRIGGERED 1", "FILLED 1 1@98 taker"}},
      {all({sending({resting}), [](Simulator& sim)
            { sim.exec.replaceOrder(1, limit(5, Side::BUY, 1.0, 94.0)); }}),
       {"REPLACED 1->5"}},
      {[](Simulator& sim)
       { sim.exec.submitOCO(restingPair()); },
       {"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2"}},
      {[](Simulator& sim)
       {
         sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));
         sim.at(2).trade(94.0, 1.0, Side::SELL);
       },
       {"SUBMITTED 3", "FILLED 3 1@95 maker", "ACCEPTED 4", "SUBMITTED 5"}},
  };
  for (const auto& [play, lines] : outers)
  {
    Simulator undisturbed;
    undisturbed.at(1).book(100.0, 101.0);
    play(undisturbed);
    const Trail expected = undisturbed.take();
    for (const std::string& line : lines)
    {
      for (const char* nested : {"SUBMITTED 9", "ACCEPTED 9"})
      {
        SCOPED_TRACE(line + ", " + nested);
        Simulator sim;
        sim.at(1).book(100.0, 101.0);
        bool caught = false;
        sim.on(nested, []
               { throw Interrupt{}; });
        sim.on(line, [&]
               {
                 try
                 {
                   sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 85.0));
                 }
                 catch (const Interrupt&)
                 {
                   caught = true;
                 } });
        play(sim);
        EXPECT_TRUE(caught);
        std::erase_if(sim.events, [](const OrderEvent& ev)
                      { return ev.order.id == 9; });
        EXPECT_EQ(sim.take(), expected);
        EXPECT_FALSE(sim.listed(9));
        for (const OrderId id : {1, 2, 3, 4, 5})
        {
          EXPECT_EQ(sim.listed(id), undisturbed.listed(id)) << "order " << id;
          EXPECT_DOUBLE_EQ(sim.left(id), undisturbed.left(id)) << "order " << id;
        }
      }
    }
  }
}

TEST(OrderIdExceptions, AnIdGivenToANewOrderBeforeTheExceptionStaysWithIt)
{
  const Order resting = limit(1, Side::BUY, 1.0, 95.0);
  const auto fall = [](Simulator& sim)
  { sim.at(21).trade(94.0, 1.0, Side::SELL); };
  struct Reuse
  {
    Throw thrown;
    OrderId id;
  };
  const Reuse cases[] = {
      {{"cancelled", sending({resting}), [](Simulator& sim)
        { sim.exec.cancelOrder(1); },
        "CANCELED 1",
        {},
        {}},
       1},
      {{"cancelled with others", sending({resting, limit(2, Side::BUY, 1.0, 95.0)}), [](Simulator& sim)
        { sim.exec.cancelAllOrders(SYM); },
        "CANCELED 1",
        {},
        {}},
       1},
      {{"expired", sending({goodTill(resting, 10)}), kAcksArrive, "EXPIRED 1", {}, {}}, 1},
      {{"filled", sending({resting}), fall, "FILLED 1 1@95 maker", {}, {}}, 1},
      {{"filled at once",
        kNoSteps,
        sending({market(1, Side::BUY, 1.0)}),
        "FILLED 1 1@101 taker",
        {},
        {}},
       1},
      {{"the last late answer", all({sending({resting}), slowly, [](Simulator& sim)
                                     { sim.exec.cancelOrder(1); }}),
        [](Simulator& sim)
        { sim.at(2).trade(94.0, 1.0, Side::SELL); },
        "REJECTED 1 late_cancel_after_fill",
        {},
        {}},
       1},
      {{"refused", [](Simulator& sim)
        {
          sim.exec.setSTPMode(STPMode::CancelNewest);
          sim.exec.submitOrder(limit(9, Side::SELL, 1.0, 100.5));
        },
        sending({limit(1, Side::BUY, 1.0, 100.5)}),
        "REJECTED 1 stp_cancel_newest",
        {9},
        {}},
       1},
      {{"left for a new id", sending({resting}), [](Simulator& sim)
        { sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0)); },
        "REPLACED 1->2",
        {},
        {}},
       1},
      {{"the first of a pair", [](Simulator& sim)
        { sim.exec.submitOCO(restingPair()); },
        fall,
        "FILLED 1 1@95 maker",
        {2},
        {}},
       1},
      {{"the last of a pair", [](Simulator& sim)
        { sim.exec.submitOCO(restingPair()); },
        fall,
        "CANCELED 2",
        {},
        {}},
       2},
      {{"the entry of a bracket", [](Simulator& sim)
        { sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0)); },
        fall,
        "FILLED 3 1@95 maker",
        {},
        {}},
       3},
  };
  for (const auto& [thrown, id] : cases)
  {
    SCOPED_TRACE(thrown.name);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    thrown.prepare(sim);
    sim.on(thrown.line, [&sim, id = id]
           {
             noLatencies(sim);
             sim.exec.submitOrder(limit(id, Side::BUY, 3.0, 85.0));
             throw Interrupt{}; });
    EXPECT_THROW(thrown.act(sim), Interrupt);
    std::set<OrderId> live = thrown.live;
    live.insert(id);
    expectOnlyLive(sim, live);
    EXPECT_DOUBLE_EQ(sim.left(id), 3.0);

    sim.at(200).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{});
    sim.at(201).trade(84.0, 5.0, Side::SELL);
    EXPECT_EQ(sim.take(), (Trail{"FILLED " + text(id) + " 3@85 maker"}));
    expectOnlyLive(sim, thrown.live);
  }
}

// Before a request goes out, the ones that waited for the end of an outage do.
TEST(OrderIdExceptions, AnOrderLostBeforeItWentOutLeavesItsIdsFree)
{
  const std::pair<std::function<void(Simulator&)>, std::vector<OrderId>> requests[] = {
      {[](Simulator& sim)
       { sim.exec.submitOCO(restingPair()); },
       {1, 2}},
      {[](Simulator& sim)
       { sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0)); },
       {3, 4, 5}},
  };
  for (const auto& [request, ids] : requests)
  {
    SCOPED_TRACE(ids.size() == 2 ? "pair" : "bracket");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.setVenueAvailability(&sim.venue);
    sim.venue.scheduleOutage(10, 10, OnOutage::HOLD);
    sim.at(11).exec.submitOrder(limit(9, Side::BUY, 1.0, 95.0));
    throwIn(sim, "SUBMITTED 9");
    sim.at(30);
    EXPECT_THROW(request(sim), Interrupt);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 9"}));
    for (const OrderId id : ids)
    {
      expectFreeIds(sim, {id});
    }
    request(sim);
    EXPECT_NE(sim.left(ids.front()), 0.0);
  }
}

// The order filled while the replacement was on its way, as far as the
// replacement goes.
TEST(OrderIdExceptions, AReplacementWithNothingLeftIsGone)
{
  for (const OrderId next : {1, 7})
  {
    SCOPED_TRACE("replaced by order " + std::to_string(next));
    const std::string replaced = "REPLACED 1->" + std::to_string(next);
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 8);
    sim.at(1).book(99.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 100.0));
    sim.exec.setReplaceAckLatency(10, 0);
    sim.exec.replaceOrder(1, limit(next, Side::BUY, 2.0, 98.0));
    sim.at(5).trade(100.0, 2.0, Side::SELL);
    sim.take();
    throwIn(sim, replaced);
    EXPECT_THROW(sim.at(20).book(99.0, 101.0), Interrupt);
    EXPECT_EQ(sim.trail().back(), replaced);
    expectFreeIds(sim, {1, 7});
  }
}

TEST(OrderIdExceptions, AnOrderNotToldOfItsEndLeavesNoLinkBehind)
{
  {
    SCOPED_TRACE("a leg of a pair, the other one on another symbol");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 95.0));
    OCOParams pair = restingPair();
    pair.order2.symbol = SYM + 1;
    sim.exec.submitOCO(pair);
    throwIn(sim, "CANCELED 9");
    EXPECT_THROW(sim.exec.cancelAllOrders(SYM), Interrupt);
    EXPECT_FALSE(sim.listed(1));
    expectFreeIds(sim, {1});
    EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
  }
  {
    SCOPED_TRACE("the entry of a bracket");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 95.0));
    sim.exec.submitBracket(bracket(1, 95.0, 110.0, 80.0));
    throwIn(sim, "CANCELED 9");
    EXPECT_THROW(sim.exec.cancelAllOrders(SYM), Interrupt);
    EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::CANCELED);
    expectFreeIds(sim, {3, 4, 5});
  }
}

TEST(OrderIdExceptions, TheRequestsAboutALostOrderAreNotForTheNextOne)
{
  const std::pair<const char*, std::function<void(Simulator&)>> requests[] = {
      {"cancel", [](Simulator& sim)
       { sim.exec.cancelOrder(1); }},
      {"replacement", [](Simulator& sim)
       { sim.exec.replaceOrder(1, conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0)); }},
  };
  for (const auto& [name, request] : requests)
  {
    SCOPED_TRACE(name);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 95.0));
    sim.exec.setCancelAckLatency(10, 0);
    sim.exec.setReplaceAckLatency(10, 0);
    request(sim);
    throwIn(sim, "TRIGGERED 1");
    EXPECT_THROW(sim.at(5).trade(94.0, 1.0, Side::SELL), Interrupt);
    sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 3.0, 80.0));
    sim.take();
    sim.at(20).book(94.0, 95.0);
    EXPECT_EQ(sim.take(), Trail{});
    EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
  }
}

TEST(OrderIdExceptions, AnEntryCancelledAfterAnExceptionFromItsPartEndsItsBracket)
{
  Simulator sim;
  sim.exec.setQueueModel(QueueModel::TOB, 8);
  sim.at(1).book(99.0, 101.0);
  sim.exec.submitBracket(bracket(1, 100.0, 110.0, 90.0, 10.0));
  throwIn(sim, "PARTIALLY_FILLED 3 4@100 maker");
  EXPECT_THROW(sim.at(2).trade(100.0, 4.0, Side::SELL), Interrupt);
  sim.exec.cancelOrder(3);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "PARTIALLY_FILLED 3 4@100 maker",
                               "CANCELED 3"}));
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::CANCELED);
  expectFreeIds(sim, {3, 4, 5});
}

// The callback cancels the bracket while the target goes out, and catches what
// the end of the entry throws before the stop had its turn.
TEST(OrderIdExceptions, AStopOfABracketThatIsOverIsNotSent)
{
  Simulator sim;
  sim.exec.setQueueModel(QueueModel::TOB, 8);
  sim.exec.setBracketChildArmMode(ArmMode::OnPartialFill);
  sim.at(1).book(99.0, 101.0);
  sim.exec.submitBracket(bracket(1, 100.0, 110.0, 90.0, 10.0));
  sim.take();
  throwIn(sim, "CANCELED 3");
  bool caught = false;
  sim.on("SUBMITTED 4", [&]
         {
           try
           {
             sim.exec.cancelBracket(1);
           }
           catch (const Interrupt&)
           {
             caught = true;
           } });
  sim.at(2).trade(100.0, 4.0, Side::SELL);
  EXPECT_TRUE(caught);
  EXPECT_EQ(sim.trailOf(5), (Trail{"CANCELED 5"}));
  EXPECT_EQ(sim.exec.bracketStatus(1).state, BracketState::CANCELED);
  expectFreeIds(sim, {3, 5});
}

// ---------------------------------------------------------------------------
// Everything at once
// ---------------------------------------------------------------------------

namespace
{
constexpr OrderId kLastId = 9;

// Who holds which id, by the events and by the requests that were taken. An
// order is told from the others under its id by clientOrderId; the legs of a
// bracket have 0 there.
struct Ledger
{
  struct Life
  {
    int pair = 0;
    // Asked to go, or not made to stay: a CANCELED needs no other reason.
    bool mayBeCancelled = false;
  };
  std::map<uint64_t, Life> lives{{0, {.mayBeCancelled = true}}};
  std::map<OrderId, uint64_t> live;
  // Taken, but no event has told of the order yet. Exact between two steps;
  // within one, some of these ids can be free again.
  std::set<OrderId> waiting;
  // The replacements that are on their way, by the serial each one brings.
  std::map<uint64_t, Order> coming;
  // Filled in this step: answers to late requests can follow.
  std::set<OrderId> filled;
  std::set<OrderId> refusedAfterFill;
  std::set<int> endedPairs;
  // An exception took orders away without an event.
  bool disturbed = false;

  bool mayBeTaken(OrderId id) const
  {
    return live.contains(id) || waiting.contains(id) || filled.contains(id);
  }

  void apply(const OrderEvent& ev)
  {
    SCOPED_TRACE(describe(ev));
    const OrderId id = ev.order.id;
    const uint64_t serial = ev.order.clientOrderId;
    const auto expectHeld = [&]
    {
      const auto it = live.find(id);
      EXPECT_TRUE(disturbed || (it != live.end() ? it->second == serial : waiting.contains(id)));
    };
    const auto lateAnswer = [&]
    {
      EXPECT_TRUE(filled.contains(id));
      refusedAfterFill.erase(id);
    };
    switch (ev.status)
    {
      case OrderEventStatus::SUBMITTED:
        EXPECT_TRUE(disturbed || !live.contains(id));
        waiting.erase(id);
        filled.erase(id);
        live[id] = serial;
        break;
      case OrderEventStatus::REJECTED:
        if (ev.rejectReason == "late_cancel_after_fill")
        {
          lateAnswer();
          break;
        }
        EXPECT_EQ(ev.rejectReason, "duplicate_order_id");
        // A bracket or a pair is refused for any of its ids.
        if (serial != 0 && lives[serial].pair == 0)
        {
          EXPECT_TRUE(disturbed || mayBeTaken(id));
          if (!live.contains(id) && !waiting.contains(id))
          {
            refusedAfterFill.insert(id);
          }
        }
        break;
      case OrderEventStatus::PENDING_CANCEL:
      case OrderEventStatus::REPLACE_SUBMITTED:
        // Of an order that is there, or of the one a replacement brings.
        if (!coming.contains(serial))
        {
          expectHeld();
          break;
        }
        EXPECT_EQ(coming.at(serial).id, id);
        EXPECT_TRUE(disturbed || !live.contains(id));
        EXPECT_TRUE(ev.status == OrderEventStatus::REPLACE_SUBMITTED ||
                    lives[serial].mayBeCancelled);
        break;
      case OrderEventStatus::REPLACE_REJECTED:
        coming.erase(ev.newOrder.clientOrderId);
        if (ev.rejectReason == "late_replace_after_fill")
        {
          lateAnswer();
        }
        else if (ev.rejectReason == "duplicate_order_id")
        {
          EXPECT_TRUE(disturbed || mayBeTaken(ev.newOrder.id));
        }
        break;
      case OrderEventStatus::REPLACED:
      {
        expectHeld();
        const OrderId newId = ev.newOrder.id;
        const uint64_t newSerial = ev.newOrder.clientOrderId;
        coming.erase(newSerial);
        EXPECT_TRUE(disturbed || newId == id || !live.contains(newId));
        if (live.erase(id) > 0)
        {
          live[newId] = newSerial;
        }
        else
        {
          waiting.erase(id);
          waiting.insert(newId);
        }
        filled.erase(newId);
        lives[newSerial].pair = lives[serial].pair;
        // One that leaves nothing to work ends the order.
        lives[newSerial].mayBeCancelled |=
            lives[serial].mayBeCancelled || ev.newOrder.filledQuantity >= ev.newOrder.quantity;
        break;
      }
      case OrderEventStatus::FILLED:
      case OrderEventStatus::CANCELED:
      case OrderEventStatus::EXPIRED:
      {
        expectHeld();
        const Life& life = lives[serial];
        EXPECT_TRUE(ev.status != OrderEventStatus::CANCELED || life.mayBeCancelled ||
                    endedPairs.contains(life.pair));
        live.erase(id);
        waiting.erase(id);
        if (ev.status == OrderEventStatus::FILLED)
        {
          filled.insert(id);
        }
        if (life.pair != 0)
        {
          endedPairs.insert(life.pair);
        }
        break;
      }
      default:
        expectHeld();
        break;
    }
  }

  // Between two steps the ledger and the simulator name the same orders.
  void settle(const Simulator& sim)
  {
    if (disturbed)
    {
      // The order that is left of a pair works alone.
      for (auto& [serial, life] : lives)
      {
        if (endedPairs.contains(life.pair))
        {
          life = {.mayBeCancelled = true};
        }
      }
    }
    std::set<OrderId> unplaced;
    for (const uint64_t id : {1, 2})
    {
      const BracketStatus status = sim.exec.bracketStatus(id);
      if (status.bracketId == id && status.state == BracketState::PENDING_ENTRY)
      {
        unplaced.insert({status.tpOrderId, status.stopOrderId});
      }
    }
    for (OrderId id = 1; id <= kLastId; ++id)
    {
      SCOPED_TRACE("order " + text(id));
      const bool listed = sim.exec.orderAsRequested(id).has_value();
      const Order* order = sim.exec.findOrder(id);
      if (live.contains(id) &&
          (!listed || (order != nullptr && order->clientOrderId != live.at(id))))
      {
        EXPECT_TRUE(disturbed);
        live.erase(id);
      }
      if ((listed && !live.contains(id)) || unplaced.contains(id))
      {
        EXPECT_TRUE(waiting.contains(id));
        EXPECT_FALSE(live.contains(id));
      }
      else
      {
        waiting.erase(id);
      }
      // A leg on its way ends with its pair when it arrives.
      EXPECT_FALSE(order != nullptr && endedPairs.contains(lives[order->clientOrderId].pair));
    }
    EXPECT_TRUE(disturbed || refusedAfterFill.empty());
    refusedAfterFill.clear();
    filled.clear();
    disturbed = false;
  }
};

// Sends random requests, also from the callback, which throws now and then.
struct RandomDesk : Simulator
{
  std::mt19937 rng;
  Ledger ledger;
  uint64_t lastSerial = 0;
  int lastPair = 0;
  int depth = 0;
  bool acts = true;
  // Orders on their way from one book to another. A request that names one of
  // them waits for the end of its event.
  std::vector<OrderId> moving;
  size_t refused = 0;
  size_t thrown = 0;
  size_t renamed = 0;
  size_t chained = 0;

  explicit RandomDesk(uint32_t seed) : rng(seed)
  {
    strategy = [this](const OrderEvent& ev)
    { hear(ev); };
  }

  int pick(int n) { return static_cast<int>(rng() % static_cast<uint32_t>(n)); }
  OrderId anyId() { return 1 + static_cast<OrderId>(pick(static_cast<int>(kLastId))); }

  void hear(const OrderEvent& ev)
  {
    ledger.apply(ev);
    renamed += ev.status == OrderEventStatus::REPLACED && ev.newOrder.id != ev.order.id;
    if (!acts || depth > 4 || pick(5) != 0)
    {
      return;
    }
    const bool moves = ev.status == OrderEventStatus::SUBMITTED ||
                       ev.status == OrderEventStatus::ACCEPTED ||
                       ev.status == OrderEventStatus::TRIGGERED ||
                       ev.status == OrderEventStatus::REPLACED ||
                       (ev.status == OrderEventStatus::PARTIALLY_FILLED &&
                        ev.order.timeInForce == TimeInForce::IOC);
    if (moves)
    {
      moving.push_back(ev.status == OrderEventStatus::REPLACED ? ev.newOrder.id : ev.order.id);
    }
    if (pick(6) == 0)
    {
      ++thrown;
      throw Interrupt{};
    }
    ++depth;
    pick(2) == 0 ? request() : guarded([this]
                                       { request(); });
    --depth;
    if (moves)
    {
      moving.pop_back();
    }
  }

  void guarded(const std::function<void()>& action)
  {
    const size_t before = moving.size();
    const int level = depth;
    try
    {
      action();
    }
    catch (const Interrupt&)
    {
      ledger.disturbed = true;
      moving.resize(before);
      depth = level;
    }
  }

  void mayCancel(OrderId id)
  {
    if (const auto it = ledger.live.find(id); it != ledger.live.end())
    {
      ledger.lives[it->second].mayBeCancelled = true;
    }
    else if (const Order* held = exec.findOrder(id))
    {
      ledger.lives[held->clientOrderId].mayBeCancelled = true;
    }
    else
    {
      for (const auto& [serial, order] : ledger.coming)
      {
        ledger.lives[serial].mayBeCancelled |= order.id == id;
      }
    }
  }

  Order anyOrder(OrderId id)
  {
    const Side side = kBothSides[pick(2)];
    const double qty = 1.0 + pick(4);
    const double price = 96.0 + pick(10);
    Order o = limit(id, side, qty, price, pick(4) == 0 ? TimeInForce::IOC : TimeInForce::GTC);
    if (const int kind = pick(8); kind == 0)
    {
      o = conditional(id, OrderType::STOP_MARKET, side, qty, price);
    }
    else if (kind == 1)
    {
      o = trailing(id, side, qty, 1.0 + pick(3));
    }
    else if (kind == 2)
    {
      o = goodTill(o, clock.nowNs().raw() + 1 + pick(40));
    }
    return tagged(o);
  }

  Order tagged(Order o, int pair = 0)
  {
    o.clientOrderId = ++lastSerial;
    ledger.lives[lastSerial] = {.pair = pair,
                                .mayBeCancelled = o.timeInForce == TimeInForce::IOC};
    return o;
  }

  // Sends what takes the ids, and compares the answer with the ledger.
  void take(const std::vector<OrderId>& ids, const std::function<void()>& send,
            bool refusedAnyway = false)
  {
    const auto isIn = [&](const auto& held)
    { return std::ranges::any_of(ids, [&](OrderId id)
                                 { return held.contains(id); }); };
    const bool certain = refusedAnyway || isIn(ledger.live) || (depth == 0 && isIn(ledger.waiting));
    const bool possible = certain || isIn(ledger.waiting) || isIn(ledger.filled);
    const bool sure = !ledger.disturbed;
    if (!certain || !sure)
    {
      ledger.waiting.insert(ids.begin(), ids.end());
    }
    const size_t before = events.size();
    ++depth;
    // An exception skips the rest: what the callback did is in the ledger.
    send();
    --depth;
    const bool wasRefused = events.size() > before && isRefusedDuplicate(events[before]) &&
                            events[before].order.id == ids.front();
    refused += wasRefused;
    if (sure)
    {
      EXPECT_TRUE(wasRefused ? possible : !certain) << "order " << ids.front();
    }
  }

  void request()
  {
    const auto isMoving = [&](OrderId id)
    { return std::ranges::find(moving, id) != moving.end(); };
    const OrderId id = anyId();
    const int kind = pick(20);
    if (kind < 7)
    {
      if (!isMoving(id))
      {
        const Order o = anyOrder(id);
        take({id}, [&]
             { exec.submitOrder(o); });
      }
    }
    else if (kind < 10)
    {
      if (!isMoving(id))
      {
        mayCancel(id);
        exec.cancelOrder(id);
      }
    }
    else if (kind < 14)
    {
      std::optional<Order> old = exec.orderAsRequested(id);
      for (const auto& [serial, order] : ledger.coming)
      {
        if (!old && order.id == id)
        {
          old = order;
          ++chained;
        }
      }
      if (old && !isMoving(id))
      {
        Order o = *old;
        o.id = pick(3) == 0 ? id : anyId();
        o.quantity = Quantity::fromDouble(1.0 + pick(4));
        o = tagged(o);
        ledger.coming.emplace(o.clientOrderId, o);
        exec.replaceOrder(id, o);
      }
    }
    else if (kind < 17)
    {
      const int pair = ++lastPair;
      const OrderId second = anyId();
      const OCOParams legs{.order1 = tagged(anyOrder(id), pair),
                           .order2 = tagged(anyOrder(second), pair)};
      take({id, second}, [&]
           { exec.submitOCO(legs); }, id == second);
    }
    else if (kind < 19)
    {
      const uint64_t which = 1 + pick(2);
      const BracketStatus status = exec.bracketStatus(which);
      // An active one can have legs left under other ids.
      if (status.bracketId != which || status.state != BracketState::ENTRY_FILLED)
      {
        const OrderId entry = which * 3;
        const double qty = 1.0 + pick(4);
        const BracketOrder next = bracket(which, 98.0 + pick(5), 103.0, 97.0, qty);
        take({entry, entry + 1, entry + 2}, [&]
             { exec.submitBracket(next); });
      }
    }
    else
    {
      const BracketStatus status = exec.bracketStatus(1 + pick(2));
      if (!isMoving(status.entryOrderId) && !isMoving(status.tpOrderId) &&
          !isMoving(status.stopOrderId))
      {
        exec.cancelBracket(status.bracketId);
      }
    }
  }

  void step()
  {
    at(clock.nowNs().raw() + pick(8));
    const double price = 97.0 + pick(8);
    const double qty = 1.0 + pick(5);
    switch (pick(8))
    {
      case 0:
        book(price, price + 1.0, qty, qty);
        break;
      case 1:
      case 2:
        trade(price, qty, kBothSides[pick(2)]);
        break;
      case 3:
        flatBar(price);
        break;
      case 4:
        ++depth;
        inBarCallback([this]
                      {
                        for (int i = pick(4); i >= 0; --i)
                        {
                          request();
                        } });
        --depth;
        break;
      default:
        request();
        break;
    }
  }

  void endEverything()
  {
    acts = false;
    noLatencies(*this);
    flatBar(100.0);
    for (OrderId id = 1; id <= kLastId; ++id)
    {
      mayCancel(id);
    }
    at(clock.nowNs().raw() + 100).book(100.0, 101.0);
    for (OrderId id = 1; id <= kLastId; ++id)
    {
      mayCancel(id);
    }
    exec.cancelAllOrders(SYM);
    ledger.settle(*this);
    EXPECT_TRUE(ledger.live.empty());
    EXPECT_TRUE(ledger.waiting.empty());
  }
};
}  // namespace

TEST(OrderIdRandom, EveryIdNamesOneOrderAtATime)
{
  size_t refused = 0;
  size_t thrown = 0;
  size_t renamed = 0;
  size_t pairs = 0;
  size_t brackets = 0;
  size_t chained = 0;
  for (uint32_t seed = 0; seed < 500 && !testing::Test::HasFailure(); ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    RandomDesk desk(seed);
    desk.exec.setSubmitAckLatency(desk.pick(2) * 12, 0);
    desk.exec.setCancelAckLatency(desk.pick(2) * 12, 0);
    desk.exec.setReplaceAckLatency(desk.pick(2) * 12, 0);
    desk.exec.setQueueModel(kEveryModel[desk.pick(static_cast<int>(std::size(kEveryModel)))], 8);
    desk.exec.setBracketChildArmMode(kBothArmModes[desk.pick(2)]);
    desk.at(1).book(100.0, 101.0);
    for (int step = 0; step < 150 && !testing::Test::HasFailure(); ++step)
    {
      SCOPED_TRACE("step " + std::to_string(step));
      desk.guarded([&]
                   { desk.step(); });
      desk.ledger.settle(desk);
      EXPECT_FALSE(testing::Test::HasFailure()) << testing::PrintToString(desk.trail());
      desk.events.clear();
      for (const uint64_t id : {1, 2})
      {
        brackets += desk.exec.bracketStatus(id).state == BracketState::TP_FILLED;
      }
    }
    desk.endEverything();
    expectOnlyLive(desk, {});
    refused += desk.refused;
    thrown += desk.thrown;
    renamed += desk.renamed;
    chained += desk.chained;
    pairs += desk.ledger.endedPairs.size();
  }
  if (testing::Test::HasFailure())
  {
    return;
  }
  EXPECT_GT(refused, 1000u);
  EXPECT_GT(thrown, 1000u);
  EXPECT_GT(renamed, 500u);
  EXPECT_GT(chained, 100u);
  EXPECT_GT(pairs, 1000u);
  EXPECT_GT(brackets, 100u);
}
