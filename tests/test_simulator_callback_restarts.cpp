/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An order callback may end the run it is called in: reset() starts the next
// one, which goes as it goes on a fresh simulator, whatever the simulator was
// doing when it called. It may also attach another outage schedule or take the
// one there is off.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
using Step = std::function<void(Simulator&)>;

void latency(Simulator& sim, int64_t ns)
{
  sim.exec.setSubmitAckLatency(ns, 0);
  sim.exec.setCancelAckLatency(ns, 0);
  sim.exec.setReplaceAckLatency(ns, 0);
}

void outage(Simulator& sim, OutageType type, int64_t startNs, int64_t endNs,
            OnOutage policy = OnOutage::HOLD)
{
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(startNs, endNs - startNs, type, policy);
}

void send(Simulator& sim, std::initializer_list<Order> orders)
{
  for (const Order& order : orders)
  {
    sim.exec.submitOrder(order);
  }
}

Order stopLoss(OrderId id, double trigger)
{
  return conditional(id, OrderType::STOP_MARKET, Side::SELL, 1.0, trigger);
}

// One call from outside, during which the simulator calls back.
struct Call
{
  const char* name;
  // What a reset() keeps.
  Step setUp;
  Step before;
  Step call;
};

const std::vector<Call>& calls()
{
  const Step nothing = [](Simulator&) {};
  const Step quote = [](Simulator& sim)
  { sim.at(1).book(100.0, 101.0); };
  const Step delays = [](Simulator& sim)
  { latency(sim, 4); };
  const Step cancelsAtAnOutage = [](Simulator& sim)
  { outage(sim, OutageType::Total, 10, 20, OnOutage::CANCEL_ALL); };
  const Step holdsSubmits = [](Simulator& sim)
  { outage(sim, OutageType::SubmitOnlyDown, 10, 20); };
  const auto resting = [quote](Simulator& sim)
  {
    quote(sim);
    send(sim, {limit(1, Side::BUY, 1.0, 95.0), limit(2, Side::BUY, 1.0, 94.0), stopLoss(3, 90.0),
               iceberg(4, Side::BUY, 4.0, 1.0, 93.0)});
  };
  const auto pair = [quote](Simulator& sim)
  {
    quote(sim);
    sim.exec.submitOCO(restingPair());
  };
  const auto trailingStops = [quote](Simulator& sim)
  {
    quote(sim);
    send(sim, {trailing(1, Side::SELL, 1.0, 2.0), trailing(2, Side::SELL, 1.0, 3.0)});
    sim.at(3).trade(100.0, 1.0, Side::SELL);
  };
  static const std::vector<Call> all{
      {"an order that trades", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitOrder(market(1, Side::BUY, 1.0)); }},
      {"an order that trades and rests", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitOrder(limit(1, Side::BUY, 8.0, 101.0)); }},
      {"an IOC order", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitOrder(limit(1, Side::BUY, 8.0, 101.0, TimeInForce::IOC)); }},
      {"an iceberg that trades", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitOrder(iceberg(1, Side::BUY, 4.0, 1.0, 101.0)); }},
      {"a stop that triggers at once", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitOrder(stopLoss(1, 105.0)); }},
      {"an order under an id that is taken", nothing, resting,
       [](Simulator& sim)
       { sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); }},
      {"a pair", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitOCO(restingPair()); }},
      {"a pair that trades", nothing, quote,
       [](Simulator& sim)
       {
         sim.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 101.0),
                             .order2 = limit(2, Side::SELL, 1.0, 105.0)});
       }},
      {"a pair under an id that is taken", nothing, resting,
       [](Simulator& sim)
       { sim.exec.submitOCO(restingPair()); }},
      {"a bracket that trades", nothing, quote,
       [](Simulator& sim)
       { sim.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0)); }},
      {"a cancel", nothing, resting,
       [](Simulator& sim)
       { sim.exec.cancelOrder(1); }},
      {"a cancel in a pair", nothing, pair,
       [](Simulator& sim)
       { sim.exec.cancelOrder(1); }},
      {"a pair whose first order is refused", nothing, quote,
       [](Simulator& sim)
       {
         sim.exec.submitOCO({.order1 = limit(1, Side::BUY, 1.0, 101.0, TimeInForce::POST_ONLY),
                             .order2 = limit(2, Side::SELL, 1.0, 105.0)});
       }},
      {"a cancel of everything", nothing, resting,
       [](Simulator& sim)
       { sim.exec.cancelAllOrders(SYM); }},
      {"a cancel of everything in flight", delays, resting,
       [](Simulator& sim)
       { sim.exec.cancelAllOrders(SYM); }},
      {"a cancel of a bracket", nothing,
       [quote](Simulator& sim)
       {
         quote(sim);
         sim.exec.submitBracket(bracket(1, 101.0, 110.0, 90.0));
       },
       [](Simulator& sim)
       { sim.exec.cancelBracket(1); }},
      {"a replacement that trades", nothing, resting,
       [](Simulator& sim)
       { sim.exec.replaceOrder(1, limit(8, Side::BUY, 8.0, 101.0)); }},
      {"a replacement of an order that is not there", nothing, resting,
       [](Simulator& sim)
       { sim.exec.replaceOrder(9, limit(8, Side::BUY, 1.0, 95.0)); }},
      {"a book that trades with a pair and what rests", nothing,
       [pair](Simulator& sim)
       {
         pair(sim);
         send(sim, {limit(3, Side::BUY, 1.0, 94.5), limit(4, Side::BUY, 1.0, 94.0)});
       },
       [](Simulator& sim)
       { sim.at(9).book(92.0, 93.0); }},
      {"a top of the book that trades with what rests", nothing, resting,
       [](Simulator& sim)
       { sim.at(9).topOfBook(92.0, 93.0); }},
      {"a trade that sets off stops", nothing,
       [quote](Simulator& sim)
       {
         quote(sim);
         send(sim, {stopLoss(1, 98.0), stopLoss(2, 97.0), trailing(3, Side::SELL, 1.0, 2.0)});
         sim.at(3).trade(100.0, 1.0, Side::SELL);
       },
       [](Simulator& sim)
       { sim.at(9).trade(92.0, 1.0, Side::SELL); }},
      {"a trade that moves trailing stops", nothing, trailingStops,
       [](Simulator& sim)
       { sim.at(9).trade(104.0, 1.0, Side::BUY); }},
      {"a bar that moves trailing stops", nothing, trailingStops,
       [](Simulator& sim)
       {
         sim.at(9).exec.onBar(SYM, Price::fromDouble(104.0), Price::fromDouble(108.0),
                              Price::fromDouble(88.0), Price::fromDouble(104.0));
       }},
      {"a trade that fills what rests", nothing, resting,
       [](Simulator& sim)
       { sim.at(9).trade(92.0, 10.0, Side::SELL); }},
      {"a bar", nothing,
       [resting](Simulator& sim)
       {
         resting(sim);
         sim.inBarCallback([&sim]
                           { send(sim, {market(5, Side::BUY, 1.0), limit(6, Side::SELL, 1.0, 107.0)}); });
       },
       [](Simulator& sim)
       {
         sim.at(9).exec.onBar(SYM, Price::fromDouble(100.0), Price::fromDouble(108.0),
                              Price::fromDouble(88.0), Price::fromDouble(104.0));
       }},
      {"orders of a bar callback that are let go", nothing,
       [quote](Simulator& sim)
       {
         quote(sim);
         sim.inBarCallback([&sim]
                           { send(sim, {market(5, Side::BUY, 1.0), limit(6, Side::SELL, 1.0, 107.0)}); });
       },
       [](Simulator& sim)
       { sim.at(9).exec.releaseHeldOrders(SYM); }},
      {"a change sent in a bar callback", nothing, resting,
       [](Simulator& sim)
       {
         sim.inBarCallback([&sim]
                           { sim.exec.replaceOrder(1, limit(5, Side::BUY, 1.0, 101.0)); });
       }},
      {"a bar that lets changed orders in", nothing,
       [resting](Simulator& sim)
       {
         resting(sim);
         sim.inBarCallback([&sim]
                           {
                             sim.exec.replaceOrder(1, limit(5, Side::BUY, 1.0, 102.0));
                             send(sim, {market(6, Side::BUY, 1.0)});
                             sim.exec.replaceOrder(2, limit(7, Side::BUY, 1.0, 97.0)); });
       },
       [](Simulator& sim)
       {
         sim.at(9).exec.onBar(SYM, Price::fromDouble(100.0), Price::fromDouble(108.0),
                              Price::fromDouble(88.0), Price::fromDouble(104.0));
       }},
      {"a book that a change waited for", nothing,
       [resting](Simulator& sim)
       {
         resting(sim);
         sim.exec.beginNextEventWindow();
         sim.exec.replaceOrder(1, limit(5, Side::BUY, 1.0, 101.0));
         sim.exec.replaceOrder(2, limit(6, Side::BUY, 1.0, 96.0));
         sim.exec.endNextEventWindow();
       },
       [](Simulator& sim)
       { sim.at(9).book(100.0, 101.0); }},
      {"a fill that a cancel comes too late for", delays,
       [quote](Simulator& sim)
       {
         quote(sim);
         send(sim, {limit(1, Side::BUY, 1.0, 95.0)});
         sim.at(6).book(100.0, 101.0);
         sim.exec.cancelOrder(1);
       },
       [](Simulator& sim)
       { sim.at(8).book(94.0, 95.0); }},
      {"a record that finds deadlines", nothing,
       [quote](Simulator& sim)
       {
         quote(sim);
         send(sim, {goodTill(limit(1, Side::BUY, 1.0, 95.0), 5),
                    goodTill(limit(2, Side::BUY, 1.0, 95.0), 6)});
       },
       [](Simulator& sim)
       { sim.at(9).book(94.0, 95.0); }},
      {"a book that finds requests on their way", delays,
       [quote](Simulator& sim)
       {
         quote(sim);
         send(sim, {market(1, Side::BUY, 1.0), limit(2, Side::BUY, 1.0, 95.0),
                    limit(3, Side::BUY, 1.0, 101.0)});
         sim.exec.replaceOrder(2, limit(4, Side::BUY, 1.0, 101.0));
       },
       [](Simulator& sim)
       { sim.at(9).book(94.0, 95.0); }},
      {"a trade that finds requests on their way", delays,
       [quote](Simulator& sim)
       {
         quote(sim);
         send(sim, {market(1, Side::BUY, 1.0), limit(2, Side::BUY, 1.0, 95.0)});
         sim.exec.cancelOrder(2);
       },
       [](Simulator& sim)
       { sim.at(9).trade(94.0, 1.0, Side::SELL); }},
      {"a book that finds an outage", cancelsAtAnOutage, resting,
       [](Simulator& sim)
       { sim.at(25).book(92.0, 93.0); }},
      {"a request that finds an outage", cancelsAtAnOutage, resting,
       [](Simulator& sim)
       { sim.at(25).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0)); }},
      {"a book that lets held requests go", holdsSubmits,
       [resting](Simulator& sim)
       {
         resting(sim);
         sim.at(12);
         send(sim, {market(5, Side::BUY, 1.0), limit(6, Side::BUY, 1.0, 101.0)});
       },
       [](Simulator& sim)
       { sim.at(25).book(100.0, 101.0); }},
      {"a cancel that lets held requests go", holdsSubmits,
       [resting](Simulator& sim)
       {
         resting(sim);
         sim.at(12);
         send(sim, {market(5, Side::BUY, 1.0), limit(6, Side::BUY, 1.0, 101.0),
                    limit(7, Side::BUY, 1.0, 101.0, TimeInForce::POST_ONLY)});
         sim.exec.replaceOrder(9, limit(8, Side::BUY, 1.0, 95.0));
       },
       [](Simulator& sim)
       { sim.at(25).exec.cancelOrder(1); }},
  };
  return all;
}

// The run a callback starts. It uses the ids of the one before.
const std::vector<Step>& nextRun()
{
  static const std::vector<Step> steps{
      [](Simulator& sim)
      { sim.at(1).book(100.0, 101.0); },
      [](Simulator& sim)
      { sim.exec.submitOCO(restingPair()); },
      [](Simulator& sim)
      { sim.exec.submitBracket(bracket(1, 99.0, 110.0, 90.0)); },
      [](Simulator& sim)
      { send(sim, {stopLoss(6, 91.0), goodTill(limit(7, Side::BUY, 1.0, 94.0), 30)}); },
      [](Simulator& sim)
      { sim.at(3).exec.submitOrder(market(8, Side::BUY, 1.0)); },
      [](Simulator& sim)
      { sim.at(9).book(97.0, 98.0); },
      [](Simulator& sim)
      { sim.at(12).trade(97.0, 1.0, Side::SELL); },
      // Some of the runs have an outage from 10 to 20, which holds these two.
      // The id of the first one is taken.
      [](Simulator& sim)
      { send(sim, {limit(1, Side::BUY, 1.0, 93.0), limit(9, Side::BUY, 1.0, 93.0)}); },
      [](Simulator& sim)
      { sim.at(28).book(94.0, 95.0); },
      [](Simulator& sim)
      { sim.at(40).flatBar(90.0); },
      [](Simulator& sim)
      { sim.exec.cancelAllOrders(SYM); },
      [](Simulator& sim)
      { sim.at(50).book(100.0, 101.0); },
  };
  return steps;
}

// The market after every step, then all that was heard and all that traded.
struct Course
{
  std::ostringstream markets;

  void play(Simulator& sim, size_t from, size_t to)
  {
    for (size_t i = from; i < to; ++i)
    {
      nextRun()[i](sim);
      markets << sim.exec.bestBidPrice(SYM).toDouble() << '/'
              << sim.exec.bestAskPrice(SYM).toDouble() << '\n';
    }
  }

  std::string of(const Simulator& sim) const
  {
    std::ostringstream text;
    text << markets.str();
    for (const auto* heard : {&sim.events, &sim.queueUpdates, &sim.marketPositions})
    {
      for (const OrderEvent& ev : *heard)
      {
        text << ev.exchangeTsNs.raw() << ' ' << describe(ev) << '\n';
      }
    }
    for (const auto& fill : sim.exec.fills())
    {
      text << "fill " << fill.orderId << ' ' << fill.quantity.toDouble() << '@'
           << fill.price.toDouble() << '\n';
    }
    for (OrderId id = 1; id <= 9; ++id)
    {
      text << id << (sim.listed(id) ? " is there\n" : " is not\n");
    }
    return text.str();
  }
};

void startOver(Simulator& sim)
{
  sim.exec.reset();
  sim.clock.reset(UnixNanos::fromRaw(1));
  sim.events.clear();
  sim.queueUpdates.clear();
  sim.marketPositions.clear();
}

// Plays `call`, and `action` in the callback of its event number `at`. False
// when it has fewer of them.
bool playWith(Simulator& sim, const Call& call, size_t at, const std::function<void()>& action)
{
  call.setUp(sim);
  sim.clock.reset(UnixNanos::fromRaw(1));
  call.before(sim);
  // The strategy goes with this call, also when it throws.
  struct Unset
  {
    Simulator& sim;
    ~Unset() { sim.strategy = {}; }
  };
  const Unset unset{sim};
  sim.hearsPositions = true;
  bool done = false;
  sim.strategy = [&, heard = size_t{0}](const OrderEvent&) mutable
  {
    if (!done && heard++ == at)
    {
      done = true;
      action();
    }
  };
  call.call(sim);
  return done;
}
}  // namespace

TEST(SimulatorCallbackRestarts, TheNextRunGoesAsOnAFreshSimulator)
{
  const size_t steps = nextRun().size();
  for (const Call& call : calls())
  {
    SCOPED_TRACE(call.name);
    Simulator fresh;
    call.setUp(fresh);
    fresh.clock.reset(UnixNanos::fromRaw(1));
    Course expected;
    expected.play(fresh, 0, steps);

    // Some of the next run is played in the callback, the rest after the call.
    for (const size_t inside : {size_t{0}, size_t{1}, size_t{5}, size_t{6}, steps})
    {
      SCOPED_TRACE(testing::Message() << inside << " steps in the callback");
      size_t events = 0;
      for (;; ++events)
      {
        SCOPED_TRACE(testing::Message() << "event " << events);
        Simulator sim;
        Course course;
        if (!playWith(sim, call, events, [&]
                      {
                        startOver(sim);
                        course.play(sim, 0, inside); }))
        {
          break;
        }
        course.play(sim, inside, steps);
        ASSERT_EQ(course.of(sim), expected.of(fresh));
      }
      EXPECT_GT(events, 0u) << "the call has no events";
    }
  }
}

TEST(SimulatorCallbackRestarts, WhatTheCallbackThrowsGoesToTheCallerAndLeavesTheNextRunAlone)
{
  const size_t steps = nextRun().size();
  for (const Call& call : calls())
  {
    SCOPED_TRACE(call.name);
    Simulator fresh;
    call.setUp(fresh);
    fresh.clock.reset(UnixNanos::fromRaw(1));
    Course expected;
    expected.play(fresh, 0, steps);

    for (size_t event = 0;; ++event)
    {
      SCOPED_TRACE(testing::Message() << "event " << event);
      Simulator sim;
      Course course;
      bool called = false;
      bool thrown = false;
      try
      {
        playWith(sim, call, event, [&]
                 {
                   called = true;
                   startOver(sim);
                   course.play(sim, 0, 5);
                   throw std::runtime_error("the strategy gives up"); });
      }
      catch (const std::runtime_error&)
      {
        thrown = true;
      }
      if (!called)
      {
        break;
      }
      EXPECT_TRUE(thrown);
      course.play(sim, 5, steps);
      ASSERT_EQ(course.of(sim), expected.of(fresh));
    }
  }
}

TEST(SimulatorCallbackRestarts, TheCallbackOfTheNextRunMayStartOneMore)
{
  // The callback of the second run starts the third.
  Simulator fresh;
  Course expected;
  expected.play(fresh, 0, nextRun().size());

  Simulator sim;
  Course course;
  int runs = 1;
  sim.strategy = [&](const OrderEvent& ev)
  {
    if (ev.status != OrderEventStatus::ACCEPTED || runs == 3)
    {
      return;
    }
    ++runs;
    startOver(sim);
    if (runs == 2)
    {
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 8.0, 101.0));
      return;
    }
    course.play(sim, 0, 5);
  };
  sim.book(100.0, 101.0);
  sim.exec.submitOCO({.order1 = limit(1, Side::BUY, 8.0, 101.0),
                      .order2 = limit(2, Side::SELL, 8.0, 100.0)});
  EXPECT_EQ(runs, 3);
  course.play(sim, 5, nextRun().size());
  EXPECT_EQ(course.of(sim), expected.of(fresh));
}

TEST(SimulatorCallbackRestarts, ACallbackMayGoOnAfterItsOwnCallHasEndedTheRun)
{
  const auto setUp = [](Simulator& sim)
  {
    latency(sim, 4);
    outage(sim, OutageType::SubmitOnlyDown, 10, 20);
  };
  Simulator fresh;
  setUp(fresh);
  fresh.clock.reset(UnixNanos::fromRaw(1));
  Course expected;
  expected.play(fresh, 0, nextRun().size());

  // The book finds two requests. The callback of the first one feeds a trade,
  // the callback of the second one starts the next run, and the first callback
  // plays it.
  Simulator sim;
  setUp(sim);
  sim.at(1).book(100.0, 101.0);
  send(sim, {limit(1, Side::BUY, 1.0, 95.0), limit(2, Side::BUY, 1.0, 94.0)});
  Course course;
  Trail heard;
  bool isOver = false;
  sim.strategy = [&](const OrderEvent& ev)
  {
    if (isOver)
    {
      return;
    }
    heard.push_back(describe(ev));
    if (heard.size() == 2)
    {
      isOver = true;
      startOver(sim);
      return;
    }
    sim.at(9).trade(100.0, 1.0, Side::SELL);
    course.play(sim, 0, nextRun().size());
  };
  sim.at(8).book(100.0, 101.0);
  EXPECT_EQ(heard, (Trail{"ACCEPTED 1", "ACCEPTED 2"}));
  EXPECT_EQ(course.of(sim), expected.of(fresh));
}

// === The outage schedule ===

// A record that finds an outage makes four calls at which a callback can run.
TEST(SimulatorCallbackRestarts, AnotherScheduleIsFollowedWhereverTheCallbackAttachesIt)
{
  constexpr auto kExpire = OnOutage::EXPIRE_GTC_AFTER;
  struct Place
  {
    const char* name;
    Step before;
    const char* event;
  };
  // Order 1 is of the time 1, order 2 of the time 9.
  const std::vector<Place> places{
      {"the outage the schedule was attached in",
       [](Simulator& sim)
       {
         sim.at(11).exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutageEx(10, 30, OutageType::Total, kExpire, 10);
       },
       "CANCELED 1"},
      {"the requests that were due before the outage",
       [](Simulator& sim)
       {
         sim.exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutageEx(11, 30, OutageType::Total, kExpire, 10);
         latency(sim, 1);
         sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 93.0));
       },
       "ACCEPTED 3"},
      {"the outage as it begins",
       [](Simulator& sim)
       {
         sim.exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutageEx(10, 30, OutageType::Total, kExpire, 10);
       },
       "CANCELED 1"},
      {"the outage as it goes on",
       [](Simulator& sim)
       {
         sim.exec.setVenueAvailability(&sim.venue);
         sim.venue.scheduleOutageEx(10, 30, OutageType::Total, kExpire, 13);
         sim.at(12).book(100.0, 101.0);
       },
       "CANCELED 1"},
  };
  for (const Place& place : places)
  {
    for (const bool takesOff : {false, true})
    {
      SCOPED_TRACE(std::string(place.name) + (takesOff ? ", taken off" : ", another one"));
      VenueAvailability other;
      other.scheduleOutageEx(12, 30, OutageType::Total, OnOutage::CANCEL_ALL);
      Simulator sim;
      sim.at(1).book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      sim.at(9).exec.submitOrder(limit(2, Side::BUY, 1.0, 94.0));
      place.before(sim);
      sim.take();
      sim.on(place.event, [&]
             { sim.exec.setVenueAvailability(takesOff ? nullptr : &other); });
      sim.at(15).book(102.0, 103.0);
      const Trail heard = sim.take();
      ASSERT_FALSE(heard.empty());
      EXPECT_EQ(heard.front(), place.event);
      if (takesOff)
      {
        EXPECT_EQ(heard, Trail{place.event});
      }
      EXPECT_EQ(sim.listed(2), takesOff);
      EXPECT_FALSE(!takesOff && (sim.listed(1) || sim.listed(3)));
      EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), takesOff ? 103.0 : 101.0);
    }
  }
}

TEST(SimulatorCallbackRestarts, ACallbackMayTakeTheOutageScheduleOff)
{
  for (const bool byRequest : {false, true})
  {
    SCOPED_TRACE(byRequest ? "a request finds the outage" : "a book finds it");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    send(sim, {limit(1, Side::BUY, 1.0, 95.0), limit(2, Side::BUY, 1.0, 94.0)});
    outage(sim, OutageType::Total, 10, 40, OnOutage::CANCEL_ALL);
    sim.on("CANCELED 1", [&sim]
           { sim.exec.setVenueAvailability(nullptr); });
    sim.take();
    sim.at(15);
    if (!byRequest)
    {
      sim.book(102.0, 103.0);
      EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "CANCELED 2"}));
      EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), 103.0);
    }
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 95.0));
    const Trail taken{"SUBMITTED 3", "ACCEPTED 3"};
    EXPECT_EQ(sim.take(), byRequest ? (Trail{"CANCELED 1", "CANCELED 2", "SUBMITTED 3", "ACCEPTED 3"}) : taken);
    EXPECT_TRUE(sim.listed(3));
  }
}

TEST(SimulatorCallbackRestarts, TheScheduleACallbackAttachesIsFollowedFromTheRecordAtHand)
{
  for (const bool isDown : {false, true})
  {
    SCOPED_TRACE(isDown ? "the other schedule has the venue down" : "the other schedule has it up");
    VenueAvailability other;
    other.scheduleOutageEx(isDown ? 12 : 30, 8, OutageType::Total, OnOutage::CANCEL_ALL);
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    outage(sim, OutageType::Total, 10, 14, OnOutage::CANCEL_ALL);
    sim.on("CANCELED 1", [&]
           { sim.exec.setVenueAvailability(&other); });
    sim.at(15).book(102.0, 103.0);
    EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), isDown ? 101.0 : 103.0);
    sim.take();
    sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 95.0));
    const Trail sent{"SUBMITTED 2", "ACCEPTED 2"};
    EXPECT_EQ(sim.take(), isDown ? Trail{} : sent);
    sim.at(isDown ? 21 : 31).book(104.0, 105.0);
    EXPECT_EQ(sim.take(), isDown ? sent : Trail{"CANCELED 2"});
  }
}

TEST(SimulatorCallbackRestarts, AScheduleAttachedAgainIsFollowedAnew)
{
  Simulator sim;
  sim.at(1).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  outage(sim, OutageType::Total, 10, 20, OnOutage::CANCEL_ALL);
  sim.on("CANCELED 1", [&sim]
         {
           sim.exec.setVenueAvailability(nullptr);
           sim.exec.setVenueAvailability(&sim.venue); });
  sim.at(15).book(102.0, 103.0);
  EXPECT_DOUBLE_EQ(sim.exec.bestAskPrice(SYM).toDouble(), 101.0);
  EXPECT_EQ(sim.trailOf(1).back(), "CANCELED 1");
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 95.0));
  EXPECT_FALSE(sim.exec.findOrder(2));
  sim.at(21).book(104.0, 105.0);
  EXPECT_TRUE(sim.exec.findOrder(2));
}
