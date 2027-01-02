/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The order in which the simulator answers requests: acknowledgements against
// market events and against each other, replacements, and what is left of an
// order once its end is reported.

#include "lrvx/engine/symbol_registry.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <new>
#include <optional>
#include <random>
#include <set>
#include <tuple>

// Counting live memory replaces the global operator new, which the sanitizers
// interpose themselves; the counting case skips under them.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LRVX_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LRVX_TEST_UNDER_SANITIZER 1
#endif
#endif

#ifndef LRVX_TEST_UNDER_SANITIZER
#define LRVX_TEST_UNDER_SANITIZER 0
#endif

#if !LRVX_TEST_UNDER_SANITIZER
#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

namespace
{
int64_t gLiveBytes = 0;

// Asked of the allocator and not kept in front of the block: the standard
// library may release through the operator delete below what it did not take
// from the operator new below.
int64_t sizeOfBlock(void* block)
{
#if defined(__APPLE__)
  return static_cast<int64_t>(malloc_size(block));
#elif defined(_WIN32)
  return static_cast<int64_t>(_msize(block));
#else
  return static_cast<int64_t>(malloc_usable_size(block));
#endif
}
}  // namespace

void* operator new(std::size_t size, const std::nothrow_t&) noexcept
{
  void* block = std::malloc(size == 0 ? 1 : size);
  if (block)
  {
    gLiveBytes += sizeOfBlock(block);
  }
  return block;
}

void* operator new(std::size_t size)
{
  if (void* block = operator new(size, std::nothrow))
  {
    return block;
  }
  throw std::bad_alloc();
}

void operator delete(void* p) noexcept
{
  if (p)
  {
    gLiveBytes -= sizeOfBlock(p);
    std::free(p);
  }
}
void operator delete(void* p, std::size_t) noexcept { operator delete(p); }
#endif

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
void setLatencies(Simulator& sim, int64_t submit, int64_t cancel, int64_t replace)
{
  sim.exec.setSubmitAckLatency(submit, 0);
  sim.exec.setCancelAckLatency(cancel, 0);
  sim.exec.setReplaceAckLatency(replace, 0);
}

// An outage from 100 to 200 that leaves the orders alone.
void takeDown(Simulator& sim, OutageType type)
{
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(100, 100, type, OnOutage::HOLD);
}

// A print that reaches none of the orders these tests rest on the bid.
void tick(Simulator& sim) { sim.trade(101.0, 1.0, Side::BUY); }

size_t countOf(const Trail& trail, const std::string& line)
{
  return static_cast<size_t>(std::count(trail.begin(), trail.end(), line));
}

std::vector<OrderId> idsWith(const Simulator& sim, OrderEventStatus status)
{
  std::vector<OrderId> ids;
  for (const auto& ev : sim.events)
  {
    if (ev.status == status)
    {
      ids.push_back(ev.order.id);
    }
  }
  return ids;
}

const std::vector<std::string> kInFlight{"PENDING_CANCEL", "REPLACE_SUBMITTED", "REPLACE_ACCEPTED",
                                         "PENDING_TRIGGER"};
}  // namespace

// === Acknowledgements ===

TEST(SimulatorRequestOrder, AcksOfAllKindsArriveInTheOrderOfTheirTimes)
{
  for (const Feed event : kFeeds)
  {
    SCOPED_TRACE(nameOf(event));
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
    sim.take();

    setLatencies(sim, 30, 10, 20);
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 97.0));            // due at 30
    sim.at(5).exec.replaceOrder(1, limit(1, Side::BUY, 2.0, 96.0));  // due at 25
    sim.at(12).exec.cancelOrder(2);                                  // due at 22
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "REPLACE_SUBMITTED 1->1", "PENDING_CANCEL 2"}));

    sim.at(100).feed(event, 100.0);
    EXPECT_EQ(sim.take(),
              (Trail{"CANCELED 2", "REPLACE_ACCEPTED 1->1", "REPLACED 1->1", "ACCEPTED 3"}));
  }
}

TEST(SimulatorRequestOrder, AcksDueTogetherArriveInTheOrderOfTheRequests)
{
  struct Request
  {
    std::function<void(SimulatedExecutor&)> send;
    Trail answer;
  };
  const std::vector<Request> requests{
      {[](SimulatedExecutor& e)
       { e.submitOrder(limit(3, Side::BUY, 1.0, 97.0)); },
       {"ACCEPTED 3"}},
      {[](SimulatedExecutor& e)
       { e.submitOrder(conditional(4, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0)); },
       {"ACCEPTED 4", "PENDING_TRIGGER 4"}},
      {[](SimulatedExecutor& e)
       { e.replaceOrder(1, limit(1, Side::BUY, 2.0, 96.0)); },
       {"REPLACE_ACCEPTED 1->1", "REPLACED 1->1"}},
      {[](SimulatedExecutor& e)
       { e.cancelOrder(2); },
       {"CANCELED 2"}},
  };
  std::array<size_t, 4> order{0, 1, 2, 3};
  do
  {
    SCOPED_TRACE(testing::PrintToString(order));
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
    setLatencies(sim, 10, 10, 10);
    Trail answers;
    for (const size_t i : order)
    {
      requests[i].send(sim.exec);
      answers = concat({answers, requests[i].answer});
    }
    sim.take();

    sim.at(10).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), answers);
  } while (std::next_permutation(order.begin(), order.end()));
}

TEST(SimulatorRequestOrder, AnAckArrivesWithTheFirstEventAtOrAfterItsTime)
{
  for (const Feed event : kFeeds)
  {
    SCOPED_TRACE(nameOf(event));
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
    setLatencies(sim, 100, 100, 100);
    sim.exec.cancelOrder(1);
    sim.exec.replaceOrder(2, limit(2, Side::BUY, 1.0, 97.0));
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 96.0));
    sim.take();

    sim.at(99).feed(event, 100.0);
    EXPECT_EQ(sim.take(), Trail{});
    sim.at(100).feed(event, 100.0);
    EXPECT_EQ(sim.take(),
              (Trail{"CANCELED 1", "REPLACE_ACCEPTED 2->2", "REPLACED 2->2", "ACCEPTED 3"}));
  }
}

TEST(SimulatorRequestOrder, ManyAcksDueAtOneEventArriveInTheOrderOfTheirTimes)
{
  constexpr OrderId kCount = 90;
  struct Answer
  {
    int64_t due;
    OrderId id;
    Trail lines;
  };
  for (const bool callbackAsks : {false, true})
  {
    SCOPED_TRACE(callbackAsks ? "with requests from a callback" : "silent strategy");
    Simulator sim;
    sim.book(100.0, 101.0);
    for (OrderId id = 1; id <= kCount; ++id)
    {
      if (id % 3 != 0)
      {
        sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 90.0));
      }
    }
    // Latencies between 10 and 59 make later requests overtake earlier ones.
    std::vector<Answer> answers;
    for (OrderId id = 1; id <= kCount; ++id)
    {
      const auto now = static_cast<int64_t>(id);
      const auto latency = static_cast<int64_t>(10 + id * 37 % 50);
      const std::string name = std::to_string(id);
      sim.at(now);
      setLatencies(sim, latency, latency, latency);
      switch (id % 3)
      {
        case 0:
          sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 90.0));
          answers.push_back({now + latency, id, {"ACCEPTED " + name}});
          break;
        case 1:
          sim.exec.cancelOrder(id);
          answers.push_back({now + latency, id, {"CANCELED " + name}});
          break;
        default:
          sim.exec.replaceOrder(id, limit(id, Side::BUY, 2.0, 89.0));
          answers.push_back({now + latency, id, {"REPLACE_ACCEPTED " + name + "->" + name, "REPLACED " + name + "->" + name}});
          break;
      }
    }
    std::stable_sort(answers.begin(), answers.end(),
                     [](const Answer& a, const Answer& b)
                     { return a.due < b.due; });
    sim.take();

    // The callback cancels the last order whose replacement still waits.
    const OrderId last = std::find_if(answers.rbegin(), answers.rend(),
                                      [](const Answer& a)
                                      { return a.id % 3 == 2; })
                             ->id;
    Trail expected;
    for (size_t i = 0; i < answers.size(); ++i)
    {
      expected = concat({expected, answers[i].lines});
      if (callbackAsks && i == 10)
      {
        expected = concat({expected, {"SUBMITTED 500", "PENDING_CANCEL " + std::to_string(last)}});
      }
    }
    sim.strategy = [&](const OrderEvent&)
    {
      if (callbackAsks && sim.events.back().order.id == answers[10].id &&
          describe(sim.events.back()) == answers[10].lines.back())
      {
        setLatencies(sim, 5, 5, 5);
        sim.exec.submitOrder(limit(500, Side::BUY, 1.0, 88.0));
        sim.exec.cancelOrder(last);
      }
    };
    sim.at(1000).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), expected);
    sim.at(1005).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), callbackAsks
                              ? (Trail{"ACCEPTED 500", "CANCELED " + std::to_string(last)})
                              : Trail{});
  }
}

namespace
{
// An event that fills an order to buy at 99 when it is still in the book: a
// large print at 99 under a queue model, a market below it without one.
struct FillingEvent
{
  const char* name;
  QueueModel model;
  std::function<void(Simulator&)> send;
};

const std::vector<FillingEvent>& fillingEvents()
{
  static const std::vector<FillingEvent> events{
      {"book", QueueModel::NONE, [](Simulator& s)
       { s.book(90.0, 91.0); }},
      {"top of book", QueueModel::NONE, [](Simulator& s)
       { s.topOfBook(90.0, 91.0); }},
      {"bar", QueueModel::NONE, [](Simulator& s)
       { s.bar(90.0); }},
      {"trade, top of book queue", QueueModel::TOB, [](Simulator& s)
       { s.trade(99.0, 100.0, Side::SELL); }},
      {"trade, full queue", QueueModel::FULL, [](Simulator& s)
       { s.trade(99.0, 100.0, Side::SELL); }},
  };
  return events;
}

// Order 1 buys one lot at 99 with nobody ahead of it.
void restAt99(Simulator& sim, QueueModel model)
{
  sim.exec.setQueueModel(model, 4);
  sim.book(99.0, 101.0, 0.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.take();
}
}  // namespace

TEST(SimulatorRequestOrder, AnAckDueWithAnEventComesBeforeTheFillsOfTheEvent)
{
  for (const auto& event : fillingEvents())
  {
    SCOPED_TRACE(event.name);
    {
      Simulator sim;
      restAt99(sim, event.model);
      event.send(sim.at(100));
      ASSERT_EQ(sim.take(), Trail{"FILLED 1 1@99 maker"});
    }
    {
      Simulator sim;
      restAt99(sim, event.model);
      sim.exec.setCancelAckLatency(100, 0);
      sim.exec.cancelOrder(1);
      event.send(sim.at(100));
      EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1", "CANCELED 1"}));
    }
    {
      Simulator sim;
      restAt99(sim, event.model);
      sim.exec.setReplaceAckLatency(100, 0);
      sim.exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 80.0));
      event.send(sim.at(100));
      EXPECT_EQ(sim.take(),
                (Trail{"REPLACE_SUBMITTED 1->1", "REPLACE_ACCEPTED 1->1", "REPLACED 1->1"}));
      EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
    }
  }
}

TEST(SimulatorRequestOrder, AnExpiredOrderIsNotFilledByTheEventThatFindsIt)
{
  for (const auto& event : fillingEvents())
  {
    SCOPED_TRACE(event.name);
    Simulator sim;
    sim.exec.setQueueModel(event.model, 4);
    sim.book(99.0, 101.0, 0.0);
    sim.exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 99.0), 100));
    sim.take();
    event.send(sim.at(150));
    EXPECT_EQ(sim.take(), Trail{"EXPIRED 1"});
    EXPECT_TRUE(sim.exec.fills().empty());
  }
}

TEST(SimulatorRequestOrder, ATradeGoesToTheOrderBehindACancelledOne)
{
  Simulator sim;
  sim.exec.setCancelAckLatency(100, 0);
  restAt99(sim, QueueModel::TOB);
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 99.0));
  sim.exec.cancelOrder(1);
  sim.take();
  sim.at(100).trade(99.0, 100.0, Side::SELL);
  EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "FILLED 2 1@99 maker"}));
}

TEST(SimulatorRequestOrder, AnOrderIsAcceptedBeforeTheEventThatAcceptsItFillsIt)
{
  Simulator sim;
  sim.exec.setSubmitAckLatency(100, 0);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 100.0));
  sim.at(100).book(97.0, 98.0);
  ASSERT_EQ(sim.events.size(), 3u);
  EXPECT_EQ(sim.events[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(sim.events[1].status, OrderEventStatus::ACCEPTED);
  EXPECT_EQ(sim.events[2].status, OrderEventStatus::FILLED);
}

// === Requests about an order whose submit is on its way ===

TEST(SimulatorRequestOrder, ACancelInTheSubmitWindowTakesEffectAfterTheAcceptance)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const int64_t cancelLatency : {0, 10, 100})
    {
      SCOPED_TRACE(std::string(kind.name) + ", cancel latency " + std::to_string(cancelLatency));
      Simulator sim;
      setLatencies(sim, 50, cancelLatency, 0);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.at(5).exec.cancelOrder(1);
      EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "PENDING_CANCEL 1"}));
      sim.at(40).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});

      sim.at(50).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"PENDING_TRIGGER"}),
                cancelLatency == 100 ? Trail{"ACCEPTED 1"} : (Trail{"ACCEPTED 1", "CANCELED 1"}));
      sim.at(105).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), cancelLatency == 100 ? Trail{"CANCELED 1"} : Trail{});
      EXPECT_FALSE(sim.listed(1));
    }
  }
}

TEST(SimulatorRequestOrder, AReplacementInTheSubmitWindowTakesEffectAfterTheAcceptance)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const int64_t replaceLatency : {0, 10, 100})
    {
      SCOPED_TRACE(std::string(kind.name) + ", replace latency " +
                   std::to_string(replaceLatency));
      Simulator sim;
      setLatencies(sim, 50, 0, replaceLatency);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      Order larger = kind.make(1);
      larger.quantity = Quantity::fromDouble(20.0);
      sim.at(5).exec.replaceOrder(1, larger);
      EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "REPLACE_SUBMITTED 1->1"}));
      sim.at(40).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});

      const Trail replaced{"REPLACE_ACCEPTED 1->1", "REPLACED 1->1"};
      sim.at(50).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"PENDING_TRIGGER"}),
                concat({{"ACCEPTED 1"}, replaceLatency == 100 ? Trail{} : replaced}));
      sim.at(105).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"PENDING_TRIGGER"}),
                replaceLatency == 100 ? replaced : Trail{});
      const std::optional<Order> now = sim.exec.orderAsRequested(1);
      ASSERT_TRUE(now.has_value());
      EXPECT_DOUBLE_EQ(now->quantity.toDouble(), 20.0);
    }
  }
}

TEST(SimulatorRequestOrder, SeveralRequestsInTheSubmitWindowKeepTheirOrder)
{
  Simulator sim;
  setLatencies(sim, 50, 10, 10);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.at(5).exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 98.0));
  sim.at(6).exec.cancelOrder(1);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "REPLACE_SUBMITTED 1->1", "PENDING_CANCEL 1"}));
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "REPLACE_ACCEPTED 1->1", "REPLACED 1->1",
                               "CANCELED 1"}));

  // The other way round there is nothing left to replace.
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 99.0));
  sim.at(55).exec.cancelOrder(2);
  sim.at(56).exec.replaceOrder(2, limit(2, Side::BUY, 1.0, 98.0));
  sim.take();
  sim.at(200).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 2", "CANCELED 2", "REPLACE_REJECTED 2 unknown_order"}));
}

TEST(SimulatorRequestOrder, CancelAllReachesOrdersInTheSubmitWindow)
{
  for (const int64_t cancelLatency : {0, 10})
  {
    SCOPED_TRACE(cancelLatency);
    Simulator sim;
    setLatencies(sim, 50, cancelLatency, 0);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.submitOrder(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
    sim.take();
    sim.at(5).exec.cancelAllOrders(SYM);
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 98.0));
    EXPECT_EQ(sim.take(), (Trail{"PENDING_CANCEL 1", "PENDING_CANCEL 2", "SUBMITTED 3"}));

    sim.at(100).book(100.0, 101.0);
    EXPECT_EQ(sim.trailOf(1), (Trail{"ACCEPTED 1", "CANCELED 1"}));
    EXPECT_EQ(without(sim.trailOf(2), {"PENDING_TRIGGER"}), (Trail{"ACCEPTED 2", "CANCELED 2"}));
    EXPECT_EQ(sim.trailOf(3), Trail{"ACCEPTED 3"});
  }
}

// === Requests from the callback of the order's own event ===

TEST(SimulatorRequestOrder, ARequestFromTheCallbackOfTheOrdersOwnEventWorks)
{
  struct Case
  {
    OrderEventStatus event;
    Order order;
    Trail before;  // up to the request
  };
  const std::vector<Case> cases{
      {OrderEventStatus::SUBMITTED, limit(1, Side::BUY, 1.0, 90.0), {"SUBMITTED 1", "ACCEPTED 1"}},
      {OrderEventStatus::ACCEPTED, limit(1, Side::BUY, 1.0, 90.0), {"SUBMITTED 1", "ACCEPTED 1"}},
      // Triggers at 94 and rests, its limit being above the bid of 93.
      {OrderEventStatus::TRIGGERED,
       conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 95.0, 96.0),
       {"SUBMITTED 1", "ACCEPTED 1", "TRIGGERED 1"}},
  };
  for (const auto& c : cases)
  {
    for (const int64_t latency : {0, 10})
    {
      for (const bool cancels : {true, false})
      {
        SCOPED_TRACE(std::string(nameOf(c.event)) + ", latency " + std::to_string(latency) +
                     (cancels ? ", cancel" : ", replace"));
        Simulator sim;
        setLatencies(sim, latency, latency, latency);
        const Order moved = limit(1, c.order.side, 3.0, c.order.side == Side::BUY ? 89.0 : 97.0);
        const Trail expected = concat({c.before, {cancels ? "CANCELED 1" : "REPLACED 1->1"}});
        const auto expectDoneByNow = [&]
        {
          if (latency == 0)
          {
            EXPECT_EQ(without(sim.trail(), kInFlight), expected);
          }
        };
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.status != c.event)
          {
            return;
          }
          if (cancels)
          {
            sim.exec.cancelOrder(1);
          }
          else
          {
            sim.exec.replaceOrder(1, moved);
          }
        };
        sim.book(93.0, 98.0);
        sim.exec.submitOrder(c.order);
        if (c.event != OrderEventStatus::TRIGGERED)
        {
          expectDoneByNow();
        }
        sim.at(20).book(93.0, 98.0);
        sim.at(30).trade(94.0, 1.0, Side::SELL);
        expectDoneByNow();
        sim.at(50).book(93.0, 98.0);
        sim.at(70).book(93.0, 98.0);

        EXPECT_EQ(without(sim.take(), kInFlight), expected);
        ASSERT_EQ(sim.listed(1), !cancels);
        if (!cancels)
        {
          ASSERT_NE(sim.exec.findOrder(1), nullptr);
          EXPECT_EQ(sim.exec.findOrder(1)->price, moved.price);
          EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
        }
      }
    }
  }
}

// Order 5 waits far from the market, and the request about it is made from an
// event of order 1 or of leg 2.
TEST(SimulatorRequestOrder, ARequestAboutAnotherOrderTakesEffectWithinTheSameCall)
{
  struct Case
  {
    std::string name;
    OrderId id;  // whose event it is
    OrderEventStatus event;
    std::function<void(Simulator&)> run;
    Trail before;  // up to the request
  };
  const Order first = limit(1, Side::BUY, 1.0, 95.0);
  std::vector<Case> cases;
  for (const Order& moved : {first, limit(1, Side::BUY, 1.0, 94.0), limit(2, Side::BUY, 1.0, 95.0),
                             limit(2, Side::BUY, 1.0, 94.0)})
  {
    const std::string ids = "1->" + std::to_string(moved.id);
    cases.push_back({"REPLACED " + ids + " at " + std::to_string(moved.price.toDouble()), 1, OrderEventStatus::REPLACED, [=](Simulator& s)
                     {
                       s.exec.submitOrder(first);
                       s.exec.replaceOrder(1, moved); },
                     {"SUBMITTED 1", "ACCEPTED 1", "REPLACED " + ids}});
  }
  for (const Order& leg : {conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 96.0),
                           conditional(2, OrderType::STOP_LIMIT, Side::SELL, 1.0, 96.0, 97.0)})
  {
    cases.push_back({"CANCELED of the leg that triggers, order type " +
                         std::to_string(static_cast<int>(leg.type)),
                     2,
                     OrderEventStatus::CANCELED,
                     [=](Simulator& s)
                     {
                       s.exec.submitOCO({first, leg});
                       s.trade(95.5, 1.0, Side::SELL); },
                     {"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2", "TRIGGERED 2", "CANCELED 1", "CANCELED 2"}});
  }
  for (const auto& c : cases)
  {
    for (const Order& other : {limit(5, Side::BUY, 1.0, 80.0),
                               conditional(5, OrderType::STOP_MARKET, Side::SELL, 1.0, 80.0)})
    {
      for (const bool cancels : {true, false})
      {
        SCOPED_TRACE(c.name + (other.type == OrderType::LIMIT ? ", a limit" : ", a stop") +
                     (cancels ? ", cancel" : ", replace"));
        Simulator sim;
        sim.book(100.0, 101.0);
        sim.exec.submitOrder(other);
        sim.take();
        Order larger = other;
        larger.quantity = Quantity::fromDouble(3.0);
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.order.id == 2 && ev.status == OrderEventStatus::TRIGGERED)
          {
            sim.exec.cancelOrder(1);
          }
          if (ev.order.id == c.id && ev.status == c.event)
          {
            cancels ? sim.exec.cancelOrder(5) : sim.exec.replaceOrder(5, larger);
          }
        };
        c.run(sim);
        EXPECT_EQ(without(sim.take(), kInFlight),
                  concat({c.before, {cancels ? "CANCELED 5" : "REPLACED 5->5"}}));
        const std::optional<Order> now = sim.exec.orderAsRequested(5);
        EXPECT_DOUBLE_EQ(now ? now->quantity.toDouble() : 0.0, cancels ? 0.0 : 3.0);
      }
    }
  }
}

TEST(SimulatorRequestOrder, ARequestAboutTheReplacedOrderTakesEffectWithinTheSameCall)
{
  for (const OrderId newId : {1, 2})
  {
    for (const double price : {95.0, 94.0})
    {
      for (const bool cancels : {true, false})
      {
        SCOPED_TRACE("new id " + std::to_string(newId) + ", new price " + std::to_string(price) +
                     (cancels ? ", cancel" : ", replace"));
        Simulator sim;
        sim.book(100.0, 101.0);
        sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
        sim.take();
        bool asked = false;
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.status == OrderEventStatus::REPLACED && !std::exchange(asked, true))
          {
            cancels ? sim.exec.cancelOrder(newId)
                    : sim.exec.replaceOrder(newId, limit(newId, Side::BUY, 1.0, 93.0));
          }
        };
        sim.exec.replaceOrder(1, limit(newId, Side::BUY, 1.0, price));
        const std::string id = std::to_string(newId);
        EXPECT_EQ(sim.take(), (Trail{"REPLACED 1->" + id,
                                     cancels ? "CANCELED " + id : "REPLACED " + id + "->" + id}));
        EXPECT_EQ(sim.listed(newId), !cancels);
      }
    }
  }
}

TEST(SimulatorRequestOrder, AnOrderSentUnderTheIdOfALegThatEndsGoesOutWithinTheSameCall)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.exec.submitOCO({limit(1, Side::BUY, 1.0, 90.0),
                      conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 96.0)});
  sim.take();
  sim.strategy = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::TRIGGERED)
    {
      sim.exec.cancelOrder(1);
      sim.exec.submitOrder(limit(2, Side::BUY, 3.0, 95.0));
    }
  };
  sim.trade(96.0, 1.0, Side::SELL);
  EXPECT_EQ(sim.take(),
            (Trail{"TRIGGERED 2", "CANCELED 1", "CANCELED 2", "SUBMITTED 2", "ACCEPTED 2"}));
  EXPECT_DOUBLE_EQ(sim.left(2), 3.0);
}

TEST(SimulatorRequestOrder, ARequestFromTheTriggerOfAStopMarketDoesNotStopIt)
{
  for (const bool cancels : {true, false})
  {
    SCOPED_TRACE(cancels ? "cancel" : "replace");
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 95.0));
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::TRIGGERED)
      {
        cancels ? sim.exec.cancelOrder(1)
                : sim.exec.replaceOrder(1, limit(1, Side::SELL, 1.0, 120.0));
      }
    };
    sim.take();
    sim.at(10).trade(94.0, 1.0, Side::SELL);
    sim.at(20).book(93.0, 94.0);
    ASSERT_GE(sim.events.size(), 2u);
    EXPECT_EQ(sim.events[0].status, OrderEventStatus::TRIGGERED);
    EXPECT_EQ(sim.events[1].status, OrderEventStatus::FILLED);
    const Trail rest = sim.take();
    EXPECT_EQ(countOf(rest, "CANCELED 1") + countOf(rest, "REPLACED 1->1"), 0u);
    EXPECT_FALSE(sim.listed(1));
    EXPECT_DOUBLE_EQ(sim.filled(1), 1.0);
  }
}

// === One answer to each waiting request ===

TEST(SimulatorRequestOrder, AFullFillAnswersEachWaitingRequestOnce)
{
  for (const auto& event : fillingEvents())
  {
    for (const auto& [cancels, replaces, cancelFirst] :
         {std::tuple{1u, 1u, true}, {1u, 1u, false}, {2u, 0u, true}, {3u, 2u, true}})
    {
      SCOPED_TRACE(std::string(event.name) + ", cancels " + std::to_string(cancels) +
                   ", replacements " + std::to_string(replaces) +
                   (cancelFirst ? ", cancels first" : ", replacements first"));
      Simulator sim;
      restAt99(sim, event.model);
      setLatencies(sim, 100, 100, 100);
      const auto cancel = [&, count = cancels]
      {
        for (size_t i = 0; i < count; ++i)
        {
          sim.exec.cancelOrder(1);
        }
      };
      if (cancelFirst)
      {
        cancel();
      }
      for (size_t i = 0; i < replaces; ++i)
      {
        sim.exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 98.0));
      }
      if (!cancelFirst)
      {
        cancel();
      }
      sim.take();

      event.send(sim.at(10));
      Trail answers = sim.take();
      EXPECT_EQ(answers.size(), 1u + cancels + replaces);
      ASSERT_FALSE(answers.empty());
      EXPECT_EQ(answers[0], "FILLED 1 1@99 maker");
      EXPECT_EQ(countOf(answers, "REJECTED 1 late_cancel_after_fill"), cancels);
      EXPECT_EQ(countOf(answers, "REPLACE_REJECTED 1 late_replace_after_fill"), replaces);

      sim.at(200).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});
    }
  }
}

TEST(SimulatorRequestOrder, AFillOnArrivalAnswersTheCancelThatWaited)
{
  Simulator sim;
  setLatencies(sim, 50, 100, 100);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 101.0));
  sim.at(5).exec.cancelOrder(1);
  sim.take();
  sim.at(50).book(100.0, 101.0);
  sim.at(200).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"ACCEPTED 1", "FILLED 1 1@101 taker",
                               "REJECTED 1 late_cancel_after_fill"}));
}

TEST(SimulatorRequestOrder, ATriggerAnswersTheReplacementThatWaitedOnce)
{
  for (const auto& kind : workingOrderKinds())
  {
    if (!kind.isConditional)
    {
      continue;
    }
    SCOPED_TRACE(kind.name);
    Simulator sim;
    sim.exec.setReplaceAckLatency(100, 0);
    sim.book(100.0, 101.0);
    sim.trade(100.0, 1.0, Side::SELL);
    const Order order = kind.make(1);
    sim.exec.submitOrder(order);
    Order moved = order;
    moved.quantity = Quantity::fromDouble(2.0);
    sim.exec.replaceOrder(1, moved);
    sim.take();

    sim.at(10).trade(order.triggerPrice.toDouble() > 100.0 ? 112.0 : 79.0, 1.0, Side::SELL);
    sim.at(200).book(100.0, 101.0);
    const Trail trail = sim.take();
    ASSERT_FALSE(trail.empty());
    EXPECT_EQ(trail.front(), "TRIGGERED 1");
    // One that trades as it triggers may name either.
    EXPECT_EQ(countOf(trail, "REPLACE_REJECTED 1 late_replace_after_trigger") +
                  countOf(trail, "REPLACE_REJECTED 1 late_replace_after_fill"),
              1u);
    EXPECT_EQ(countOf(trail, "REPLACED 1->1"), 0u);
    EXPECT_DOUBLE_EQ(sim.filled(1) + sim.left(1), 1.0);
  }
}

TEST(SimulatorRequestOrder, ATriggeredOrderThatRestsWorksAsPlaced)
{
  const std::vector<Order> orders{
      conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 95.0, 96.0),
      conditional(1, OrderType::TAKE_PROFIT_LIMIT, Side::SELL, 1.0, 94.0, 97.0)};
  for (const Order& order : orders)
  {
    SCOPED_TRACE(order.type == OrderType::STOP_LIMIT ? "stop limit" : "take profit limit");
    Simulator sim;
    sim.exec.setReplaceAckLatency(100, 0);
    sim.book(93.0, 98.0);
    sim.exec.submitOrder(order);
    Order moved = order;
    moved.quantity = Quantity::fromDouble(2.0);
    sim.exec.replaceOrder(1, moved);
    sim.take();

    sim.at(10).trade(94.0, 1.0, Side::SELL);
    sim.at(200).book(93.0, 98.0);
    EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "REPLACE_REJECTED 1 late_replace_after_trigger"}));
    ASSERT_NE(sim.exec.findOrder(1), nullptr);
    EXPECT_EQ(sim.exec.findOrder(1)->price, order.price);
    EXPECT_DOUBLE_EQ(sim.left(1), 1.0);
  }
}

TEST(SimulatorRequestOrder, ACancelThatWaitedReachesTheOrderAfterItsTrigger)
{
  Simulator sim;
  sim.exec.setCancelAckLatency(100, 0);
  sim.book(93.0, 98.0);
  sim.exec.submitOrder(conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 95.0, 96.0));
  sim.exec.cancelOrder(1);
  sim.take();
  sim.at(10).trade(94.0, 1.0, Side::SELL);
  sim.at(100).book(93.0, 98.0);
  EXPECT_EQ(sim.take(), (Trail{"TRIGGERED 1", "CANCELED 1"}));
}

TEST(SimulatorRequestOrder, WhatWaitedForACancelledOrExpiredOrderEndsWithIt)
{
  struct Case
  {
    const char* name;
    int64_t cancelLatency;
    std::function<void(Simulator&)> end;  // at 10
    Trail expected;
  };
  const std::vector<Case> cases{
      {"acknowledged cancel", 10, [](Simulator& s)
       { s.book(100.0, 102.0); },
       {"CANCELED 1", "REPLACE_REJECTED 1 unknown_order"}},
      {"expiry", 100, [](Simulator& s)
       { s.at(60).book(100.0, 102.0); },
       {"EXPIRED 1", "REPLACE_REJECTED 1 unknown_order"}},
      {"self-trade prevention", 100, [](Simulator& s)
       {
         s.exec.setSTPMode(STPMode::CancelOldest);
         s.exec.submitOrder(limit(7, Side::SELL, 1.0, 101.0)); },
       {"CANCELED 1", "REPLACE_REJECTED 1 unknown_order", "SUBMITTED 7", "ACCEPTED 7"}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.book(100.0, 102.0);
    sim.exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 101.0), 50));
    sim.exec.setReplaceAckLatency(100, 0);
    sim.exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 98.0));
    sim.exec.setCancelAckLatency(c.cancelLatency, 0);
    sim.exec.cancelOrder(1);
    sim.exec.cancelOrder(1);
    sim.take();

    c.end(sim.at(10));
    EXPECT_EQ(sim.take(), c.expected);
    sim.at(300).book(100.0, 102.0);
    EXPECT_EQ(sim.trailOf(1), Trail{});
    EXPECT_FALSE(sim.listed(1));
  }
}

// The requests are due before, with or after the refusal; none of them reaches
// the next order under the id.
TEST(SimulatorRequestOrder, WhatWaitedForAnOrderRefusedOnArrivalEndsWithIt)
{
  for (const int64_t latency : {10, 45, 100})
  {
    for (const bool fromTheCallback : {false, true})
    {
      SCOPED_TRACE("latency " + std::to_string(latency) +
                   (fromTheCallback ? ", the next order sent from the callback" : ""));
      Simulator sim;
      setLatencies(sim, 50, latency, latency);
      sim.book(100.0, 102.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 101.0, TimeInForce::POST_ONLY));
      sim.at(5).exec.cancelOrder(1);
      sim.exec.replaceOrder(1, limit(1, Side::BUY, 7.0, 90.0));
      EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "PENDING_CANCEL 1", "REPLACE_SUBMITTED 1->1"}));

      const auto submitNext = [&]
      {
        sim.exec.setSubmitAckLatency(0, 0);
        sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 80.0));
      };
      sim.strategy = [&](const OrderEvent& ev)
      {
        if (fromTheCallback && ev.status == OrderEventStatus::REJECTED)
        {
          submitNext();
        }
      };
      sim.at(50).book(100.0, 101.0);
      if (!fromTheCallback)
      {
        submitNext();
      }
      const Trail next{"SUBMITTED 1", "ACCEPTED 1"};
      const Trail answer{"REPLACE_REJECTED 1 unknown_order"};
      EXPECT_EQ(sim.take(), concat({{"ACCEPTED 1", "REJECTED 1 late_post_only_crossed"},
                                    fromTheCallback ? next : answer,
                                    fromTheCallback ? answer : next}));
      sim.at(300).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});
      sim.at(310).book(70.0, 71.0);
      EXPECT_EQ(sim.take(), Trail{"FILLED 1 2@80 maker"});
    }
  }
}

// === Acknowledgements and outages ===

TEST(SimulatorRequestOrder, AnOutageDoesNotDelayAnAckDueBeforeIt)
{
  for (const OnOutage policy : {OnOutage::HOLD, OnOutage::CANCEL_ALL})
  {
    SCOPED_TRACE(policy == OnOutage::HOLD ? "hold" : "cancel all");
    Simulator sim;
    sim.exec.setVenueAvailability(&sim.venue);
    sim.venue.scheduleOutage(1000, 500, policy);
    sim.book(100.0, 101.0);
    for (OrderId id = 1; id <= 2; ++id)
    {
      sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 90.0));
    }
    setLatencies(sim, 50, 50, 50);
    sim.at(900);
    sim.exec.cancelOrder(1);
    sim.exec.replaceOrder(2, limit(2, Side::BUY, 2.0, 89.0));
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 88.0));
    sim.take();

    sim.at(1200).book(100.0, 101.0);
    EXPECT_EQ(sim.take(),
              concat({{"CANCELED 1", "REPLACE_ACCEPTED 2->2", "REPLACED 2->2", "ACCEPTED 3"},
                      policy == OnOutage::HOLD ? Trail{} : Trail{"CANCELED 2", "CANCELED 3"}}));
  }
}

TEST(SimulatorRequestOrder, NoAckArrivesWhileTheVenueIsDown)
{
  for (const OutageType type : {OutageType::Total, OutageType::WrongSideRecovery})
  {
    SCOPED_TRACE(static_cast<int>(type));
    Simulator sim;
    sim.exec.setVenueAvailability(&sim.venue);
    sim.venue.scheduleOutageEx(1000, 500, type, OnOutage::HOLD);
    sim.book(100.0, 101.0);
    for (OrderId id = 1; id <= 2; ++id)
    {
      sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 90.0));
    }
    setLatencies(sim, 50, 60, 70);
    sim.at(960);
    sim.exec.replaceOrder(2, limit(2, Side::BUY, 2.0, 89.0));  // due at 1030
    sim.exec.cancelOrder(1);                                   // 1020
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 88.0));      // 1010
    sim.take();

    for (const int64_t t : {1005, 1100, 1499})
    {
      sim.at(t).book(100.0, 101.0);
    }
    EXPECT_EQ(sim.take(), Trail{});
    sim.at(1500).book(100.0, 101.0);
    EXPECT_EQ(sim.take(),
              (Trail{"ACCEPTED 3", "CANCELED 1", "REPLACE_ACCEPTED 2->2", "REPLACED 2->2"}));
  }
}

// === Replacement ===

namespace
{
struct Replacement
{
  QueueModel model;
  OrderId newId;
  double newPrice;
};

// The top-of-book model knows no other level to move to.
constexpr Replacement kReplacements[] = {{QueueModel::TOB, 1, 100.0},
                                         {QueueModel::TOB, 2, 100.0},
                                         {QueueModel::FULL, 1, 100.0},
                                         {QueueModel::FULL, 1, 99.0},
                                         {QueueModel::FULL, 2, 99.0}};

std::string nameOf(const Replacement& r)
{
  return "queue model " + std::to_string(static_cast<int>(r.model)) + ", 1->" +
         std::to_string(r.newId) + " at " + std::to_string(r.newPrice);
}

// Order 1 buys ten at 100 with nobody ahead of it, there or at 99.
void restTenAt100(Simulator& sim, QueueModel model)
{
  sim.exec.setQueueModel(model, 4);
  sim.depth({{100.0, 0.0}, {99.0, 0.0}}, {{101.0, 5.0}});
  sim.exec.submitOrder(limit(1, Side::BUY, 10.0, 100.0));
  sim.take();
}
}  // namespace

TEST(SimulatorRequestOrder, FillsBeforeTheAckCountAgainstTheNewQuantity)
{
  for (const auto& r : kReplacements)
  {
    SCOPED_TRACE(nameOf(r));
    Simulator sim;
    restTenAt100(sim, r.model);
    sim.exec.setReplaceAckLatency(50, 0);
    // Filled before the request, so not part of what the new quantity covers.
    sim.at(5).trade(100.0, 3.0, Side::SELL);
    sim.exec.replaceOrder(1, limit(r.newId, Side::BUY, 6.0, r.newPrice));
    sim.at(10).trade(100.0, 2.0, Side::SELL);
    const std::string ids = "1->" + std::to_string(r.newId);
    EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 3@100 maker", "REPLACE_SUBMITTED " + ids,
                                 "PARTIALLY_FILLED 1 2@100 maker"}));

    tick(sim.at(55));
    EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED " + ids, "REPLACED " + ids}));
    EXPECT_DOUBLE_EQ(sim.left(r.newId), 4.0);

    sim.at(60).trade(r.newPrice, 100.0, Side::SELL);
    sim.at(70).trade(r.newPrice, 100.0, Side::SELL);
    EXPECT_EQ(sim.take(), Trail{"FILLED " + std::to_string(r.newId) + " 4@" +
                                (r.newPrice == 100.0 ? "100" : "99") + " maker"});
    EXPECT_FALSE(sim.listed(r.newId));
  }
}

TEST(SimulatorRequestOrder, FillsThatReachTheNewQuantityEndTheOrder)
{
  for (const auto& r : kReplacements)
  {
    for (const double filledMeanwhile : {6.0, 8.0})
    {
      SCOPED_TRACE(nameOf(r) + ", " + std::to_string(filledMeanwhile) + " filled meanwhile");
      Simulator sim;
      restTenAt100(sim, r.model);
      sim.exec.setReplaceAckLatency(50, 0);
      sim.exec.replaceOrder(1, limit(r.newId, Side::BUY, 6.0, r.newPrice));
      sim.at(10).trade(100.0, filledMeanwhile, Side::SELL);
      sim.take();

      tick(sim.at(50));
      const std::string ids = "1->" + std::to_string(r.newId);
      EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED " + ids, "REPLACED " + ids,
                                   "CANCELED " + std::to_string(r.newId)}));
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(r.newId));
      sim.at(60).trade(r.newPrice, 100.0, Side::SELL);
      EXPECT_EQ(sim.take(), Trail{});
    }
  }
}

TEST(SimulatorRequestOrder, AReplacementWithoutLatencyStartsOverWithTheNewQuantity)
{
  Simulator sim;
  restTenAt100(sim, QueueModel::TOB);
  sim.at(5).trade(100.0, 3.0, Side::SELL);
  sim.exec.replaceOrder(1, limit(1, Side::BUY, 6.0, 100.0));
  EXPECT_DOUBLE_EQ(sim.left(1), 6.0);
  sim.at(10).trade(100.0, 100.0, Side::SELL);
  EXPECT_EQ(sim.take(), (Trail{"PARTIALLY_FILLED 1 3@100 maker", "REPLACED 1->1",
                               "FILLED 1 6@100 maker"}));
}

namespace
{
// Order 1 buys four at 100 behind five lots, and fifteen more came after it.
void restFourBehindFive(Simulator& sim, QueueModel model)
{
  sim.exec.setQueueModel(model, 4);
  sim.depth({{100.0, 5.0}, {99.0, 7.0}}, {{101.0, 5.0}});
  sim.exec.submitOrder(limit(1, Side::BUY, 4.0, 100.0));
  sim.depth({{100.0, 20.0}, {99.0, 7.0}}, {{101.0, 5.0}});
  sim.take();
}

// Replaces order 1 and lets the ack arrive.
void replaceFirst(Simulator& sim, int64_t latency, const Order& replacement)
{
  sim.exec.setReplaceAckLatency(latency, 0);
  sim.exec.replaceOrder(1, replacement);
  sim.at(sim.clock.nowNs().raw() + latency);
  sim.trade(100.5, 1.0, Side::BUY);
  const std::string ids = "1->" + std::to_string(replacement.id);
  EXPECT_EQ(without(sim.take(), {"REPLACE_SUBMITTED", "REPLACE_ACCEPTED"}),
            Trail{"REPLACED " + ids});
}
}  // namespace

namespace
{
void expectReplacementKeepsItsPlace(OrderId newId)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 50})
    {
      for (const double qty : {3.0, 4.0})
      {
        SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                     std::to_string(latency) + ", quantity " + std::to_string(qty));
        Simulator sim;
        restFourBehindFive(sim, model);
        replaceFirst(sim, latency, limit(newId, Side::BUY, qty, 100.0));

        sim.trade(100.0, 5.0, Side::SELL);
        EXPECT_EQ(sim.take(), Trail{});
        sim.trade(100.0, qty, Side::SELL);
        EXPECT_EQ(sim.take(), Trail{"FILLED " + std::to_string(newId) +
                                    (qty == 3.0 ? " 3" : " 4") + "@100 maker"});
        sim.trade(100.0, 100.0, Side::SELL);
        EXPECT_EQ(sim.take(), Trail{});
      }
    }
  }
}
}  // namespace

TEST(SimulatorRequestOrder, AReplacementWithNoMoreThanIsLeftKeepsItsPlace)
{
  expectReplacementKeepsItsPlace(1);
}

TEST(SimulatorRequestOrder, AReplacementUnderAnotherIdKeepsItsPlace)
{
  expectReplacementKeepsItsPlace(2);
}

// The order as it was says what its place is worth under every model, an own
// order behind it included.
TEST(SimulatorRequestOrder, AReplacementUnderAnotherIdFillsAsTheOrderWouldHave)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL, QueueModel::PRO_RATA,
                                 QueueModel::PRO_RATA_WITH_FIFO})
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                   std::to_string(latency));
      const auto fillsOf = [&](OrderId newId)
      {
        Simulator sim;
        sim.exec.setQueueFifoTopN(1);
        restFourBehindFive(sim, model);
        sim.exec.submitOrder(limit(5, Side::BUY, 4.0, 100.0));
        sim.take();
        if (newId != 1)
        {
          replaceFirst(sim, latency, limit(newId, Side::BUY, 4.0, 100.0));
        }
        Trail fills;
        for (const double qty : {3.0, 4.0, 1.0, 5.0, 6.0, 40.0, 40.0})
        {
          sim.trade(100.0, qty, Side::SELL);
          for (const auto& ev : sim.events)
          {
            fills.push_back((ev.order.id == newId ? "first " : "second ") +
                            std::to_string(ev.fillQty.raw()));
          }
          sim.events.clear();
          fills.push_back("next trade");
        }
        EXPECT_DOUBLE_EQ(sim.filled(newId), 4.0);
        return fills;
      };
      EXPECT_EQ(fillsOf(2), fillsOf(1));
    }
  }
}

TEST(SimulatorRequestOrder, QueueEventsFollowTheNewId)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                   std::to_string(latency));
      Simulator sim;
      restFourBehindFive(sim, model);
      replaceFirst(sim, latency, limit(2, Side::BUY, 4.0, 100.0));
      sim.queueUpdates.clear();
      sim.trade(100.0, 2.0, Side::SELL);
      ASSERT_FALSE(sim.queueUpdates.empty());
      for (const auto& ev : sim.queueUpdates)
      {
        EXPECT_EQ(ev.order.id, 2u);
      }
      EXPECT_DOUBLE_EQ(sim.queueUpdates.back().queueAhead.toDouble(), 3.0);
    }
  }
}

TEST(SimulatorRequestOrder, WhatTravelsForTheOldIdReachesTheNewOne)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const bool cancels : {true, false})
    {
      SCOPED_TRACE(std::string(kind.name) + (cancels ? ", cancel" : ", replacement"));
      Simulator sim;
      setLatencies(sim, 0, 100, 50);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.exec.replaceOrder(1, kind.make(2));
      sim.at(10);
      if (cancels)
      {
        sim.exec.cancelOrder(1);
      }
      else
      {
        Order third = kind.make(3);
        third.quantity = Quantity::fromDouble(7.0);
        sim.exec.setReplaceAckLatency(100, 0);
        sim.exec.replaceOrder(1, third);
      }
      sim.take();

      sim.at(50).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), kInFlight), Trail{"REPLACED 1->2"});
      EXPECT_TRUE(sim.listed(2));
      sim.at(110).book(100.0, 101.0);
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(2));
      if (cancels)
      {
        EXPECT_EQ(sim.take(), Trail{"CANCELED 2"});
      }
      else
      {
        EXPECT_EQ(without(sim.take(), kInFlight), Trail{"REPLACED 2->3"});
        const std::optional<Order> now = sim.exec.orderAsRequested(3);
        EXPECT_DOUBLE_EQ(now ? now->quantity.toDouble() : 0.0, 7.0);
      }
    }
  }
}

TEST(SimulatorRequestOrder, WhatAnOutageHoldsForTheOldIdReachesTheNewOne)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const bool cancels : {true, false})
    {
      SCOPED_TRACE(std::string(kind.name) + (cancels ? ", cancel" : ", replacement"));
      Simulator sim;
      takeDown(sim, cancels ? OutageType::CancelOnlyDown : OutageType::SubmitOnlyDown);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.exec.setReplaceAckLatency(50, 0);
      sim.at(90).exec.replaceOrder(1, kind.make(2));
      sim.exec.setReplaceAckLatency(0, 0);
      sim.take();

      sim.at(110);
      cancels ? sim.exec.cancelOrder(1) : sim.exec.replaceOrder(1, kind.make(3));
      sim.at(140).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), kInFlight), Trail{"REPLACED 1->2"});
      EXPECT_TRUE(sim.listed(2));
      sim.at(200).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), kInFlight), Trail{cancels ? "CANCELED 2" : "REPLACED 2->3"});
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(2));
      EXPECT_EQ(sim.listed(3), !cancels);
    }
  }
}

// === The order a replacement brings ===

TEST(SimulatorRequestOrder, ACancelOfTheNewIdComesAfterTheReplacement)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const int64_t latency : {0, 20, 40, 100})
    {
      SCOPED_TRACE(std::string(kind.name) + ", cancel latency " + std::to_string(latency));
      Simulator sim;
      setLatencies(sim, 0, latency, 50);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.exec.replaceOrder(1, kind.make(2));
      sim.take();
      sim.at(10).exec.cancelOrder(2);
      EXPECT_EQ(sim.take(), Trail{"PENDING_CANCEL 2"});
      EXPECT_FALSE(sim.listed(2));

      sim.at(49).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});
      sim.at(50).book(100.0, 101.0);
      Trail expected{"REPLACE_ACCEPTED 1->2", "REPLACED 1->2"};
      if (latency > 40)
      {
        EXPECT_EQ(sim.take(), expected);
        EXPECT_TRUE(sim.listed(2));
        expected.clear();
        sim.at(110).book(100.0, 101.0);
      }
      expected.push_back("CANCELED 2");
      EXPECT_EQ(sim.take(), expected);
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(2));
    }
  }
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdSaysWhenTheOrderWasSent)
{
  Simulator sim;
  setLatencies(sim, 0, 20, 50);
  sim.at(5).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.at(10).exec.cancelOrder(2);
  ASSERT_EQ(sim.events.back().status, OrderEventStatus::PENDING_CANCEL);
  EXPECT_EQ(sim.events.back().exchangeTsNs, UnixNanos::fromRaw(10));
  EXPECT_EQ(sim.events.back().order.price, Price::fromDouble(94.0));
  EXPECT_EQ(sim.events.back().timestamps.submittedAtNs, UnixNanos::fromRaw(5));
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdWaitsForTheOrderThatIsReplaced)
{
  Simulator sim;
  setLatencies(sim, 50, 0, 0);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.at(5).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.at(6).exec.cancelOrder(2);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "REPLACE_SUBMITTED 1->2", "PENDING_CANCEL 2"}));
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"ACCEPTED 1", "REPLACED 1->2", "CANCELED 2"}));
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdIsLateForAReplacementThatTrades)
{
  Simulator sim;
  setLatencies(sim, 0, 20, 50);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 101.0));
  sim.at(10).exec.cancelOrder(2);
  sim.take();
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "FILLED 2 1@101 taker",
                                                   "REJECTED 2 late_cancel_after_fill"}));
}

// The refusal of the replacement answers the cancel too, and the next order
// under the id has nothing to do with it.
TEST(SimulatorRequestOrder, ACancelOfTheNewIdGoesWithTheReplacementThatDoesNotCome)
{
  struct Case
  {
    const char* name;
    Order order;
    std::function<void(Simulator&)> happens;  // at 20
    Trail expected;
    bool goesOn;
  };
  const Order resting = limit(1, Side::BUY, 1.0, 95.0);
  const std::vector<Case> cases{
      {"fill", resting, [](Simulator& s)
       { s.trade(94.0, 100.0, Side::SELL); },
       {"FILLED 1 1@95 maker", "REPLACE_REJECTED 1 late_replace_after_fill"},
       false},
      {"cancel", resting, [](Simulator& s)
       {
         s.exec.setCancelAckLatency(0, 0);
         s.exec.cancelOrder(1); },
       {"CANCELED 1", "REPLACE_REJECTED 1 unknown_order"},
       false},
      {"expiry", goodTill(resting, 19), [](Simulator& s)
       { s.trade(101.0, 1.0, Side::BUY); },
       {"EXPIRED 1", "REPLACE_REJECTED 1 unknown_order"},
       false},
      {"trigger", conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 97.0, 99.0), [](Simulator& s)
       { s.trade(96.0, 1.0, Side::SELL); },
       {"TRIGGERED 1", "REPLACE_REJECTED 1 late_replace_after_trigger"},
       true},
      {"another order takes the id", resting, [](Simulator&) {}, {"REPLACE_REJECTED 1 duplicate_order_id"}, true},
  };
  for (const auto& c : cases)
  {
    for (const int64_t latency : {0, 60})
    {
      SCOPED_TRACE(std::string(c.name) + ", cancel latency " + std::to_string(latency));
      Simulator sim;
      sim.exec.setQueueModel(QueueModel::TOB, 1);
      sim.book(94.0, 101.0);
      sim.exec.submitOrder(c.order);
      setLatencies(sim, 0, latency, 50);
      Order moved = c.order;
      moved.id = 2;
      moved.quantity = Quantity::fromDouble(2.0);
      sim.exec.replaceOrder(1, moved);
      sim.at(10).exec.cancelOrder(2);
      sim.take();

      c.happens(sim.at(20));
      sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 80.0));
      sim.at(50).book(94.0, 101.0);
      sim.at(200).book(94.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), c.expected);
      EXPECT_EQ(sim.listed(1), c.goesOn);
      EXPECT_DOUBLE_EQ(sim.left(2), 1.0);
    }
  }
}

// An order that had the id meanwhile and ended leaves the request to the order
// the replacement brings.
TEST(SimulatorRequestOrder, ARequestAboutTheNewIdOutlivesAnotherOrderThatHadIt)
{
  const std::vector<std::pair<const char*, std::function<void(Simulator&)>>> ends{
      {"cancel", [](Simulator& s)
       { s.exec.cancelOrder(2); }},
      {"fill", [](Simulator& s)
       { s.trade(98.0, 100.0, Side::SELL); }},
      {"another id", [](Simulator& s)
       {
         s.exec.setReplaceAckLatency(0, 0);
         s.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 98.0)); }}};
  for (const auto& [name, end] : ends)
  {
    for (const bool cancels : {true, false})
    {
      SCOPED_TRACE(std::string(name) + (cancels ? ", cancel" : ", replace"));
      Simulator sim;
      sim.exec.setQueueModel(QueueModel::TOB, 1);
      setLatencies(sim, 0, 0, 50);
      sim.book(98.0, 101.0, 0.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
      if (cancels)
      {
        sim.at(10).exec.cancelOrder(2);
      }
      else
      {
        sim.exec.replaceOrder(2, limit(5, Side::BUY, 1.0, 93.0));
      }
      sim.at(10).exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
      end(sim.at(20));
      sim.take();
      sim.at(50).book(98.0, 101.0, 0.0);
      EXPECT_EQ(without(sim.take(), kInFlight),
                (Trail{"REPLACED 1->2", cancels ? "CANCELED 2" : "REPLACED 2->5"}));
      EXPECT_EQ(sim.listed(3), std::string(name) == "another id");
      EXPECT_EQ(sim.listed(5), !cancels);
    }
  }
}

TEST(SimulatorRequestOrder, ACancelOfAnIdTwoReplacementsBringGoesWithTheFirst)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 94.0));
  setLatencies(sim, 0, 0, 100);
  sim.exec.replaceOrder(1, limit(3, Side::BUY, 1.0, 93.0));
  sim.exec.setReplaceAckLatency(50, 0);
  sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 92.0));
  sim.exec.cancelOrder(3);
  sim.take();
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 2->3", "CANCELED 3"}));
  sim.at(100).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), Trail{"REPLACED 1->3"});
  EXPECT_TRUE(sim.listed(3));
}

TEST(SimulatorRequestOrder, ACancelOfAnIdTwoReplacementsBringAtOnceGoesWithTheOneSentFirst)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 94.0));
  setLatencies(sim, 0, 0, 50);
  sim.exec.replaceOrder(1, limit(3, Side::BUY, 1.0, 93.0));
  sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 92.0));
  sim.exec.cancelOrder(3);
  sim.take();
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight),
            (Trail{"REPLACED 1->3", "REPLACE_REJECTED 2 duplicate_order_id", "CANCELED 3"}));
  EXPECT_FALSE(sim.listed(3));
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdDoesNotOvertakeAReplacementThatWaitsForABook)
{
  Simulator sim;
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(20, 20, OutageType::Total, OnOutage::HOLD);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  setLatencies(sim, 0, 0, 30);
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.at(10).exec.cancelOrder(2);
  sim.take();
  sim.at(45).trade(101.0, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), Trail{});
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "CANCELED 2"}));
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdDoesNotOvertakeAReplacementThatWaitsForTheNextEvent)
{
  for (const int64_t latency : {0, 5})
  {
    for (const bool sameWindow : {true, false})
    {
      SCOPED_TRACE("cancel latency " + std::to_string(latency) +
                   (sameWindow ? ", same window" : ", later"));
      Simulator sim;
      sim.exec.setCancelAckLatency(latency, 0);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      {
        const SimulatedExecutor::NextEventScope window(sim.exec);
        sim.at(10).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 102.0));
        if (sameWindow)
        {
          sim.exec.cancelOrder(2);
        }
      }
      if (!sameWindow)
      {
        sim.at(11).exec.cancelOrder(2);
      }
      sim.take();
      sim.at(20).book(103.0, 104.0);
      EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "CANCELED 2"}));
    }
  }
}

TEST(SimulatorRequestOrder, ACancelAnOutageHoldsBehindAReplacementReachesItsOrder)
{
  for (const int64_t latency : {0, 20, 80})
  {
    SCOPED_TRACE("cancel latency " + std::to_string(latency));
    Simulator sim;
    takeDown(sim, OutageType::Total);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    setLatencies(sim, 0, latency, 50);
    sim.at(110).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
    sim.exec.cancelOrder(2);
    sim.take();
    sim.at(200).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"REPLACE_SUBMITTED 1->2", "PENDING_CANCEL 2"}));
    sim.at(300).book(100.0, 101.0);
    EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "CANCELED 2"}));
  }
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdFromTheEventsOfTheReplacementReachesItsOrder)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const char* event : {"REPLACE_SUBMITTED 1->2", "REPLACE_ACCEPTED 1->2", "REPLACED 1->2"})
    {
      for (const int64_t latency : {0, 20})
      {
        SCOPED_TRACE(std::string(kind.name) + ", " + event + ", cancel latency " +
                     std::to_string(latency));
        Simulator sim;
        setLatencies(sim, 0, latency, 50);
        sim.book(100.0, 101.0);
        sim.exec.submitOrder(kind.make(1));
        sim.on(event, [&]
               { sim.exec.cancelOrder(2); });
        sim.exec.replaceOrder(1, kind.make(2));
        sim.take();
        sim.at(50).book(100.0, 101.0);
        sim.at(70).book(100.0, 101.0);
        EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "CANCELED 2"}));
        EXPECT_FALSE(sim.listed(2));
      }
    }
  }
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdStandsWhateverTheAcceptanceCallbackSends)
{
  for (const auto& kind : workingOrderKinds())
  {
    SCOPED_TRACE(kind.name);
    Simulator sim;
    setLatencies(sim, 0, 50, 50);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(kind.make(1));
    sim.exec.replaceOrder(1, kind.make(2));
    sim.exec.cancelOrder(2);
    sim.on("REPLACE_ACCEPTED 1->2", [&]
           { sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 90.0)); });
    sim.take();
    sim.at(50).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED 1->2", "SUBMITTED 9", "ACCEPTED 9",
                                 "REPLACED 1->2", "CANCELED 2"}));
    EXPECT_FALSE(sim.listed(2));
  }
}

TEST(SimulatorRequestOrder, ARequestAboutTheNewIdStandsWhenTheAcceptanceCallbackFeedsABook)
{
  for (const bool cancels : {true, false})
  {
    SCOPED_TRACE(cancels ? "cancel" : "replace");
    Simulator sim;
    setLatencies(sim, 0, 50, 50);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 98.0));
    if (cancels)
    {
      sim.exec.cancelOrder(2);
    }
    else
    {
      sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 97.0));
    }
    sim.on("REPLACE_ACCEPTED 1->2", [&]
           { sim.book(100.0, 101.0); });
    sim.take();
    sim.at(50).book(100.0, 101.0);
    sim.at(60).book(100.0, 101.0);
    EXPECT_EQ(without(sim.take(), kInFlight),
              (Trail{"REPLACED 1->2", cancels ? "CANCELED 2" : "REPLACED 2->3"}));
    EXPECT_FALSE(sim.listed(2));
    EXPECT_EQ(sim.listed(3), !cancels);
  }
}

// The book from the callback finds the request due. It comes to the venue after
// the replacement that is being accepted.
TEST(SimulatorRequestOrder, ARequestDueInTheAcceptanceCallbackComesAfterTheReplacement)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const bool cancels : {true, false})
    {
      SCOPED_TRACE(std::string(kind.name) + (cancels ? ", cancel" : ", replace"));
      Simulator sim;
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      setLatencies(sim, 0, 50, 50);
      sim.exec.replaceOrder(1, kind.make(2));
      sim.at(10);
      if (cancels)
      {
        sim.exec.cancelOrder(1);
      }
      else
      {
        sim.exec.replaceOrder(1, kind.make(3));
      }
      sim.on("REPLACE_ACCEPTED 1->2", [&]
             { sim.at(75).book(100.0, 101.0); });
      sim.take();
      sim.at(50).book(100.0, 101.0);
      sim.at(80).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), kInFlight),
                (Trail{"REPLACED 1->2", cancels ? "CANCELED 2" : "REPLACED 2->3"}));
      EXPECT_FALSE(sim.listed(1) || sim.listed(2));
      EXPECT_EQ(sim.listed(3), !cancels);
    }
  }
}

// Whatever ends the order in the callback, the replacement that is being
// accepted is answered like those that wait, and is the first.
TEST(SimulatorRequestOrder, AnOrderThatEndsInTheAcceptanceCallbackAnswersItsReplacements)
{
  const Order resting = limit(1, Side::BUY, 1.0, 95.0);
  const Order stop = conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0);
  const Order stopLimit = conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 90.0, 105.0);
  struct Case
  {
    const char* name;
    Order order;
    std::function<void(Simulator&)> ends;
    Trail end;
    const char* reason;
  };
  const std::vector<Case> cases{
      {"a cancel", resting, [](Simulator& s)
       { s.exec.cancelOrder(1); },
       {"CANCELED 1"},
       "unknown_order"},
      {"a cancel of a stop", stop, [](Simulator& s)
       { s.exec.cancelOrder(1); },
       {"CANCELED 1"},
       "unknown_order"},
      {"its deadline", goodTill(resting, 70), [](Simulator& s)
       { s.at(75).book(100.0, 101.0); },
       {"EXPIRED 1"},
       "unknown_order"},
      {"a fill", resting, [](Simulator& s)
       { s.at(75).trade(94.0, 50.0, Side::SELL); },
       {"FILLED 1 1@95 maker"},
       "late_replace_after_fill"},
      {"a stop that trades", stop, [](Simulator& s)
       { s.at(75).trade(89.0, 1.0, Side::SELL); },
       {"TRIGGERED 1", "FILLED 1 1@90 taker"},
       "late_replace_after_fill"},
      {"a stop that rests", stopLimit, [](Simulator& s)
       { s.at(75).trade(89.0, 1.0, Side::SELL); },
       {"TRIGGERED 1"},
       "late_replace_after_trigger"},
  };
  for (const auto& c : cases)
  {
    for (const bool anotherWaits : {false, true})
    {
      SCOPED_TRACE(std::string(c.name) + (anotherWaits ? ", another waits" : ""));
      Simulator sim;
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(c.order);
      setLatencies(sim, 0, 0, 50);
      const auto replaceWith = [&](OrderId id)
      {
        Order next = c.order;
        next.id = id;
        sim.exec.replaceOrder(1, next);
      };
      replaceWith(2);
      if (anotherWaits)
      {
        sim.at(10);
        replaceWith(3);
      }
      sim.on("REPLACE_ACCEPTED 1->2", [&]
             {
               sim.take();
               c.ends(sim); });
      sim.at(50).book(100.0, 101.0);
      sim.at(80).book(91.0, 92.0);

      std::vector<OrderId> refused;
      Trail trail = c.end;
      int64_t lastNs = 0;
      for (const OrderEvent& ev : sim.events)
      {
        EXPECT_GE(ev.exchangeTsNs.raw(), lastNs);
        lastNs = ev.exchangeTsNs.raw();
        if (ev.status == OrderEventStatus::REPLACE_REJECTED)
        {
          refused.push_back(ev.newOrder.id);
          trail.push_back(std::string("REPLACE_REJECTED 1 ") + c.reason);
        }
      }
      EXPECT_EQ(refused, anotherWaits ? (std::vector<OrderId>{2, 3}) : (std::vector<OrderId>{2}));
      EXPECT_EQ(sim.take(), trail);
      EXPECT_FALSE(sim.listed(2) || sim.listed(3));
    }
  }
}

// One replacement is accepted while another is, and its order ends first.
TEST(SimulatorRequestOrder, TheEndOfOneOrderLeavesTheReplacementAcceptedAroundItAlone)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.submitOrder(limit(5, Side::BUY, 1.0, 94.0));
  setLatencies(sim, 0, 0, 50);
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 95.0));
  sim.at(10).exec.replaceOrder(5, limit(6, Side::BUY, 1.0, 94.0));
  sim.take();
  sim.on("REPLACE_ACCEPTED 5->6", [&]
         { sim.exec.cancelOrder(5); });
  sim.on("REPLACE_ACCEPTED 1->2", [&]
         {
           sim.at(60).book(100.0, 101.0);
           sim.exec.cancelOrder(1); });
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(sim.take(),
            (Trail{"REPLACE_ACCEPTED 1->2", "REPLACE_ACCEPTED 5->6", "CANCELED 5",
                   "REPLACE_REJECTED 5 unknown_order", "CANCELED 1",
                   "REPLACE_REJECTED 1 unknown_order"}));
}

// The answers are about the order that ended, also when the callback has given
// its id to another.
TEST(SimulatorRequestOrder, ALateReplacementIsRefusedForTheOrderThatEnded)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.at(10).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  setLatencies(sim, 0, 0, 50);
  sim.at(20).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 96.0));
  sim.on("CANCELED 1", [&]
         { sim.at(40).exec.submitOrder(limit(1, Side::BUY, 3.0, 97.0)); });
  sim.at(30).exec.cancelOrder(1);
  const std::vector<OrderEvent> events = sim.events;
  EXPECT_EQ(without(sim.take(), kInFlight),
            (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1", "SUBMITTED 1", "ACCEPTED 1",
                   "REPLACE_REJECTED 1 unknown_order"}));
  const OrderEvent& refused = events.back();
  EXPECT_EQ(refused.order.quantity, Quantity::fromDouble(1.0));
  EXPECT_EQ(refused.newOrder.id, 2u);
  EXPECT_EQ(refused.timestamps.submittedAtNs.raw(), 10);
  EXPECT_EQ(refused.timestamps.canceledAtNs.raw(), 30);
  EXPECT_EQ(refused.exchangeTsNs.raw(), 40);
  sim.at(100).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), Trail{});
  EXPECT_TRUE(sim.listed(1));
  EXPECT_FALSE(sim.listed(2));
}

// Several orders end together: what waited for one is answered before the next
// one ends.
TEST(SimulatorRequestOrder, ALateReplacementIsRefusedRightAfterTheEndOfItsOrder)
{
  const Trail expected{"CANCELED 1", "REPLACE_REJECTED 1 unknown_order", "CANCELED 2",
                       "REPLACE_REJECTED 2 unknown_order"};
  const auto pair = restingPair();
  const auto replaceBoth = [&](Simulator& sim)
  {
    setLatencies(sim, 0, 0, 50);
    sim.exec.replaceOrder(1, limit(3, Side::BUY, 1.0, 94.0));
    sim.exec.replaceOrder(2, limit(4, Side::SELL, 1.0, 106.0));
    sim.take();
  };
  {
    SCOPED_TRACE("cancel-all");
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(pair.order1);
    sim.exec.submitOrder(pair.order2);
    replaceBoth(sim);
    sim.exec.cancelAllOrders(SYM);
    EXPECT_EQ(sim.take(), expected);
  }
  {
    SCOPED_TRACE("the legs of a pair");
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOCO(pair);
    replaceBoth(sim);
    sim.exec.cancelOrder(1);
    EXPECT_EQ(sim.take(), expected);
  }
}

// The fills in the window leave nothing of the replacement. Until its end is
// reported it is there for the requests about it.
TEST(SimulatorRequestOrder, AReplacementWithNothingLeftAnswersTheRequestsAboutIt)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> before;    // while it is on its way
    std::function<void(Simulator&)> callback;  // in the one of REPLACED
    Trail after;
  };
  const Order third = limit(3, Side::BUY, 4.0, 95.0);
  const std::vector<Case> cases{
      {"none", [](Simulator&) {}, [](Simulator&) {}, {}},
      {"a replacement before, due in the callback", [&](Simulator& s)
       { s.exec.replaceOrder(2, third); },
       [](Simulator& s)
       { s.at(75).book(100.0, 101.0); },
       {"REPLACE_REJECTED 2 unknown_order"}},
      {"a cancel before, due in the callback", [](Simulator& s)
       { s.exec.cancelOrder(2); },
       [](Simulator& s)
       { s.at(75).book(100.0, 101.0); },
       {}},
      {"a replacement from the callback", [](Simulator&) {}, [&](Simulator& s)
       { s.exec.replaceOrder(2, third); },
       {"REPLACE_REJECTED 2 unknown_order"}},
      {"a cancel from the callback", [](Simulator&) {}, [](Simulator& s)
       { s.exec.cancelOrder(2); },
       {}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    restTenAt100(sim, QueueModel::TOB);
    setLatencies(sim, 0, 50, 50);
    sim.exec.replaceOrder(1, limit(2, Side::BUY, 2.0, 99.0));
    sim.at(10);
    c.before(sim);
    sim.at(20).trade(100.0, 2.0, Side::SELL);
    sim.on("REPLACED 1->2", [&]
           { c.callback(sim); });
    sim.take();
    sim.at(50).book(100.0, 101.0);
    sim.at(200).book(100.0, 101.0);
    Trail trail{"REPLACED 1->2", "CANCELED 2"};
    trail.insert(trail.end(), c.after.begin(), c.after.end());
    EXPECT_EQ(without(sim.take(), kInFlight), trail);
    EXPECT_FALSE(sim.listed(1) || sim.listed(2) || sim.listed(3));
  }
}

// Without latency nothing else has to happen for the answer.
TEST(SimulatorRequestOrder, AReplacementWithNoQuantityAnswersAtOnce)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 5.0, 95.0));
  sim.take();
  sim.on("REPLACED 1->2", [&]
         { sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 95.0)); });
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 0.0, 95.0));
  EXPECT_EQ(sim.take(),
            (Trail{"REPLACED 1->2", "CANCELED 2", "REPLACE_REJECTED 2 unknown_order"}));
}

// The book comes from the callback of an event about one order, and meets the
// other orders as their requests left them.
TEST(SimulatorRequestOrder, ABookFromACallbackComesAfterTheRequestsAboutOtherOrders)
{
  struct Case
  {
    const char* name;
    const char* event;
    std::function<void(Simulator&)> sends;
    Trail before;  // in the callback, up to the book
  };
  const std::vector<Case> cases{
      {"a cancel", "ACCEPTED 1", [](Simulator& s)
       {
         s.exec.submitOrder(limit(1, Side::BUY, 1.0, 90.0));
         s.exec.cancelOrder(9); },
       {"ACCEPTED 1", "CANCELED 9"}},
      {"a replacement of an order that did not come", "ACCEPTED 2", [](Simulator& s)
       {
         s.exec.replaceOrder(7, limit(2, Side::BUY, 1.0, 90.0));
         s.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 90.0));
         setLatencies(s, 40, 0, 0);
         s.exec.submitOrder(limit(2, Side::BUY, 1.0, 90.0)); },
       {"ACCEPTED 2", "REPLACE_REJECTED 7 duplicate_order_id", "REPLACE_REJECTED 2 unknown_order"}},
      {"the same while another is accepted", "REPLACE_ACCEPTED 7->8", [](Simulator& s)
       {
         s.exec.replaceOrder(9, limit(2, Side::BUY, 1.0, 90.0));
         s.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 90.0));
         s.exec.setCancelAckLatency(0, 0);
         s.exec.cancelOrder(9);
         s.exec.setReplaceAckLatency(45, 0);
         s.exec.replaceOrder(7, limit(8, Side::BUY, 1.0, 90.0)); },
       {"REPLACE_ACCEPTED 7->8", "REPLACE_REJECTED 2 unknown_order"}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(7, Side::BUY, 1.0, 90.0));
    sim.exec.submitOrder(limit(9, Side::BUY, 1.0, 90.0));
    setLatencies(sim, 50, 50, 50);
    Trail before;
    sim.on(c.event, [&]
           {
             sim.book(100.0, 101.0);
             before = sim.trail(); });
    c.sends(sim);
    sim.take();
    sim.at(50).book(100.0, 101.0);
    EXPECT_EQ(before, c.before);
  }
}

// It has the id, and the replacement of the order to come is not about it.
TEST(SimulatorRequestOrder, ACancelOfTheOrderThatHasTheIdNowWaitsForNoReplacement)
{
  Simulator sim;
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(20, 20, OutageType::Total, OnOutage::HOLD);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  setLatencies(sim, 0, 30, 30);
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 93.0));
  sim.at(10).exec.submitOrder(limit(2, Side::BUY, 1.0, 92.0));
  sim.exec.cancelOrder(2);
  sim.take();
  sim.at(45).trade(101.0, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), Trail{"CANCELED 2"});
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
}

TEST(SimulatorRequestOrder, AnOrderIsAskedForAsItsOwnReplacementsLeaveIt)
{
  Simulator sim;
  setLatencies(sim, 0, 0, 50);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.exec.replaceOrder(2, limit(2, Side::BUY, 1.0, 93.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 92.0));
  const std::optional<Order> asked = sim.exec.orderAsRequested(2);
  ASSERT_TRUE(asked.has_value());
  EXPECT_EQ(asked->price, Price::fromDouble(92.0));
}

TEST(SimulatorRequestOrder, AnOrderIsAskedForInTheAcceptanceCallbackAsItsReplacementLeavesIt)
{
  for (const bool another : {false, true})
  {
    SCOPED_TRACE(another ? "another one waits" : "the only one");
    Simulator sim;
    restTenAt100(sim, QueueModel::TOB);
    sim.exec.setReplaceAckLatency(50, 0);
    sim.at(5).trade(100.0, 3.0, Side::SELL);
    sim.exec.replaceOrder(1, limit(1, Side::BUY, 6.0, 99.0));
    sim.at(10).trade(100.0, 2.0, Side::SELL);
    if (another)
    {
      sim.exec.replaceOrder(1, limit(1, Side::BUY, 8.0, 98.0));
    }
    const auto expectOrder = [&](double qty, double filled, double price)
    {
      const std::optional<Order> now = sim.exec.orderAsRequested(1);
      ASSERT_TRUE(now.has_value());
      EXPECT_DOUBLE_EQ(now->quantity.toDouble(), qty);
      EXPECT_DOUBLE_EQ(now->filledQuantity.toDouble(), filled);
      EXPECT_DOUBLE_EQ(now->price.toDouble(), price);
    };
    size_t accepted = 0;
    sim.on("REPLACE_ACCEPTED 1->1", [&]
           {
             ++accepted;
             another ? expectOrder(8.0, 0.0, 98.0) : expectOrder(6.0, 2.0, 99.0); });
    tick(sim.at(55));
    EXPECT_EQ(accepted, 1u);
  }
}

// What goes on under another id says nothing about this one.
TEST(SimulatorRequestOrder, TheAcceptanceOfAReplacementUnderANewIdLeavesTheOldOrderAsItWas)
{
  Simulator sim;
  setLatencies(sim, 0, 0, 50);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 2.0, 94.0));
  size_t accepted = 0;
  sim.on("REPLACE_ACCEPTED 1->2", [&]
         {
           ++accepted;
           const std::optional<Order> now = sim.exec.orderAsRequested(1);
           ASSERT_TRUE(now.has_value());
           EXPECT_DOUBLE_EQ(now->price.toDouble(), 95.0);
           EXPECT_FALSE(sim.exec.orderAsRequested(2)); });
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(accepted, 1u);
}

TEST(SimulatorRequestOrder, AReplacementOfTheNewIdFromTheAcceptanceReachesItsOrder)
{
  for (const auto& kind : workingOrderKinds())
  {
    SCOPED_TRACE(kind.name);
    Simulator sim;
    setLatencies(sim, 0, 0, 50);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(kind.make(1));
    sim.on("REPLACE_ACCEPTED 1->2", [&]
           { sim.exec.replaceOrder(2, kind.make(5)); });
    sim.exec.replaceOrder(1, kind.make(2));
    sim.take();
    sim.at(50).book(100.0, 101.0);
    EXPECT_EQ(sim.take(),
              (Trail{"REPLACE_ACCEPTED 1->2", "REPLACED 1->2", "REPLACE_SUBMITTED 2->5"}));
    sim.at(100).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED 2->5", "REPLACED 2->5"}));
    EXPECT_TRUE(sim.listed(5));
  }
}

// The event finds the order in no book, and the callback feeds one right then.
TEST(SimulatorRequestOrder, ARequestThatIsDueStandsWhenTheEventOfItsOrderFeedsABook)
{
  struct Case
  {
    const char* event;
    int64_t submitNs;
    bool isReplaced;
    OrderId id;
  };
  for (const Case& c : {Case{"ACCEPTED 1", 50, false, 1}, Case{"REPLACED 1->1", 0, true, 1},
                        Case{"REPLACED 1->2", 0, true, 2}})
  {
    for (const auto& kind : workingOrderKinds())
    {
      for (const bool cancels : {true, false})
      {
        SCOPED_TRACE(std::string(kind.name) + ", " + c.event + (cancels ? ", cancel" : ", replace"));
        Simulator sim;
        setLatencies(sim, c.submitNs, 50, 50);
        sim.book(100.0, 101.0);
        size_t fed = 0;
        sim.on(c.event, [&]
               {
                 if (++fed == 1)
                 {
                   sim.book(100.0, 101.0);
                 } });
        sim.exec.submitOrder(kind.make(1));
        if (c.isReplaced)
        {
          sim.exec.replaceOrder(1, kind.make(c.id));
        }
        if (cancels)
        {
          sim.exec.cancelOrder(1);
        }
        else
        {
          sim.exec.replaceOrder(1, kind.make(5));
        }
        sim.take();
        sim.at(50).book(100.0, 101.0);
        const std::string id = std::to_string(c.id);
        EXPECT_EQ(without(sim.take(), kInFlight),
                  (Trail{c.event, cancels ? "CANCELED " + id : "REPLACED " + id + "->5"}));
        EXPECT_EQ(sim.listed(5), !cancels);
        EXPECT_FALSE(sim.listed(c.id));
        EXPECT_EQ(fed, 1u);
      }
    }
  }
}

// What is left of a reduce-only order has nothing to reduce. It ends after the
// fill is reported, and until then it is there for the requests about it.
TEST(SimulatorRequestOrder, AFillThatLeavesNothingToReduceAnswersTheRequestsAboutTheOrder)
{
  struct Case
  {
    const char* name;
    int64_t replaceNs;
    std::function<void(Simulator&)> before;
    std::function<void(Simulator&)> callback;
    Trail answers;
  };
  const auto replace = [](Simulator& s)
  { s.exec.replaceOrder(1, limit(2, Side::SELL, 4.0, 110.0)); };
  const auto feed = [](Simulator& s)
  { s.at(100).book(99.0, 105.0); };
  const Trail refused{"REPLACE_REJECTED 1 unknown_order"};
  for (const Case& c :
       {Case{"a replace is due in the callback", 50, replace, feed, refused},
        Case{"a replace is due later", 50, replace, [](Simulator&) {}, refused},
        Case{"a replace from the callback", 0, [](Simulator&) {}, replace, refused},
        Case{"a cancel from the callback", 0, [](Simulator&) {}, [](Simulator& s)
             { s.exec.cancelOrder(1); },
             {}},
        Case{"its id from the callback", 0, [](Simulator&) {}, [](Simulator& s)
             { s.exec.submitOrder(limit(1, Side::SELL, 1.0, 120.0)); },
             {"REJECTED 1 duplicate_order_id"}}})
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.book(99.0, 101.0);
    sim.exec.submitOrder(market(8, Side::BUY, 4.0));
    Order exit = limit(1, Side::SELL, 4.0, 103.0);
    exit.flags.reduceOnly = true;
    sim.exec.submitOrder(exit);
    sim.exec.submitOrder(market(9, Side::SELL, 3.0));
    setLatencies(sim, 0, 0, c.replaceNs);
    c.before(sim);
    sim.on("PARTIALLY_FILLED 1 1@103 maker", [&]
           { c.callback(sim); });
    sim.take();
    sim.at(40).book(103.0, 104.0);
    Trail trail = sim.take();
    std::erase(trail, "PARTIALLY_FILLED 1 1@103 maker");
    const bool isRefusedAtOnce = !c.answers.empty() && c.answers.front().starts_with("REJECTED");
    EXPECT_EQ(trail, isRefusedAtOnce ? concat({c.answers, {"CANCELED 1"}})
                                     : concat({{"CANCELED 1"}, c.answers}));
    sim.at(200).book(99.0, 105.0);
    EXPECT_EQ(sim.take(), Trail{});
    EXPECT_FALSE(sim.listed(1) || sim.listed(2));
  }
}

// The callback starts the next run in the middle of the acceptance.
TEST(SimulatorRequestOrder, ANewRunFromTheAcceptanceOfAReplacementKeepsNothingOfIt)
{
  const Trail requests{"SUBMITTED 1", "ACCEPTED 1", "REPLACE_SUBMITTED 1->2", "PENDING_CANCEL 2",
                       "SUBMITTED 3", "ACCEPTED 3"};
  Simulator sim;
  setLatencies(sim, 0, 10, 50);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  const auto ask = [&]
  {
    sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 98.0));
    sim.exec.cancelOrder(2);
  };
  sim.on("REPLACE_ACCEPTED 1->2", [&]
         {
           sim.exec.reset();
           sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
           ask();
           sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 97.0)); });
  ask();
  sim.take();
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), concat({{"REPLACE_ACCEPTED 1->2"}, requests}));
  sim.at(100).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED 1->2", "REPLACED 1->2", "CANCELED 2"}));
  EXPECT_TRUE(sim.listed(3));
}

// Only a request about the order the replacement brings waits for it.
TEST(SimulatorRequestOrder, OtherRequestsFromTheAcceptanceOfAReplacementGoAtOnce)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> request;
    Trail expected;
  };
  const Order taker = limit(2, Side::BUY, 1.0, 90.0);
  const std::vector<Case> cases{
      {"an order takes the id", [&](Simulator& s)
       { s.exec.submitOrder(taker); },
       {"SUBMITTED 2", "ACCEPTED 2", "REPLACE_REJECTED 1 duplicate_order_id"}},
      {"and gives it back", [&](Simulator& s)
       {
         s.exec.submitOrder(taker);
         s.exec.cancelOrder(2); },
       {"SUBMITTED 2", "ACCEPTED 2", "CANCELED 2", "REPLACED 1->2"}},
      {"an id nobody has", [](Simulator& s)
       { s.exec.replaceOrder(8, limit(9, Side::BUY, 1.0, 90.0)); },
       {"REPLACE_REJECTED 8 unknown_order", "REPLACED 1->2"}},
  };
  for (const auto& c : cases)
  {
    for (const auto& kind : workingOrderKinds())
    {
      SCOPED_TRACE(std::string(c.name) + ", " + kind.name);
      Simulator sim;
      setLatencies(sim, 0, 0, 50);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.exec.replaceOrder(1, kind.make(2));
      sim.on("REPLACE_ACCEPTED 1->2", [&]
             { c.request(sim); });
      sim.take();
      sim.at(50).book(100.0, 101.0);
      Trail expected{"REPLACE_ACCEPTED 1->2"};
      expected.insert(expected.end(), c.expected.begin(), c.expected.end());
      EXPECT_EQ(sim.take(), expected);
      EXPECT_TRUE(sim.listed(2));
    }
  }
}

TEST(SimulatorRequestOrder, AReplacementOfTheNewIdComesAfterTheFirst)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const int64_t latency : {0, 20, 40, 100})
    {
      SCOPED_TRACE(std::string(kind.name) + ", second latency " + std::to_string(latency));
      Simulator sim;
      setLatencies(sim, 0, 0, 50);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.exec.replaceOrder(1, kind.make(2));
      sim.take();
      sim.exec.setReplaceAckLatency(latency, 0);
      sim.at(10).exec.replaceOrder(2, kind.make(3));
      EXPECT_EQ(sim.take(), Trail{"REPLACE_SUBMITTED 2->3"});

      sim.at(50).book(100.0, 101.0);
      Trail expected{"REPLACE_ACCEPTED 1->2", "REPLACED 1->2"};
      if (latency > 40)
      {
        EXPECT_EQ(sim.take(), expected);
        EXPECT_TRUE(sim.listed(2));
        expected.clear();
        sim.at(110).book(100.0, 101.0);
      }
      expected.insert(expected.end(), {"REPLACE_ACCEPTED 2->3", "REPLACED 2->3"});
      EXPECT_EQ(sim.take(), expected);
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(2));
      EXPECT_TRUE(sim.listed(3));
    }
  }
}

TEST(SimulatorRequestOrder, ARequestAboutAnyIdOfARunOfReplacementsWaitsForItsOwn)
{
  for (const auto& kind : workingOrderKinds())
  {
    SCOPED_TRACE(kind.name);
    Simulator sim;
    setLatencies(sim, 0, 0, 50);
    sim.at(5).book(100.0, 101.0);
    sim.exec.submitOrder(kind.make(1));
    for (OrderId id = 1; id < 5; ++id)
    {
      sim.exec.replaceOrder(id, kind.make(id + 1));
    }
    sim.at(10).exec.cancelOrder(5);
    ASSERT_EQ(sim.events.back().status, OrderEventStatus::PENDING_CANCEL);
    EXPECT_EQ(sim.events.back().timestamps.submittedAtNs, UnixNanos::fromRaw(5));
    sim.take();
    sim.at(60).book(100.0, 101.0);
    EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3",
                                                     "REPLACED 3->4", "REPLACED 4->5",
                                                     "CANCELED 5"}));
    EXPECT_FALSE(sim.listed(5));
  }
}

// What fills after a replacement was asked for counts against it, whatever id
// the order has by then.
TEST(SimulatorRequestOrder, AFillCountsAgainstEveryReplacementOnItsWay)
{
  for (const bool held : {false, true})
  {
    SCOPED_TRACE(held ? "held by an outage" : "on their way");
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 1);
    if (held)
    {
      takeDown(sim, OutageType::SubmitOnlyDown);
    }
    else
    {
      setLatencies(sim, 0, 0, 100);
    }
    sim.book(95.0, 101.0, 0.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 10.0, 95.0));
    sim.at(110).exec.replaceOrder(1, limit(2, Side::BUY, 8.0, 94.0));
    sim.at(120).trade(95.0, 1.0, Side::SELL);
    sim.at(130).exec.replaceOrder(2, limit(3, Side::BUY, 6.0, 93.0));
    sim.at(140).trade(95.0, 2.0, Side::SELL);
    sim.at(150).exec.replaceOrder(3, limit(4, Side::BUY, 5.0, 92.0));
    EXPECT_DOUBLE_EQ(sim.left(1), 7.0);
    sim.take();
    sim.at(210).book(95.0, 101.0);
    if (!held)
    {
      EXPECT_DOUBLE_EQ(sim.left(2), 5.0);
      sim.at(230).book(95.0, 101.0);
      EXPECT_DOUBLE_EQ(sim.left(3), 4.0);
      sim.at(250).book(95.0, 101.0);
    }
    EXPECT_EQ(without(sim.take(), kInFlight),
              (Trail{"REPLACED 1->2", "REPLACED 2->3", "REPLACED 3->4"}));
    EXPECT_DOUBLE_EQ(sim.left(4), 5.0);
  }
}

// One that an outage holds follows one that is on its way.
TEST(SimulatorRequestOrder, AFillCountsAgainstAHeldReplacementBehindOneOnItsWay)
{
  Simulator sim;
  sim.exec.setQueueModel(QueueModel::TOB, 1);
  takeDown(sim, OutageType::SubmitOnlyDown);
  setLatencies(sim, 0, 0, 200);
  sim.book(95.0, 101.0, 0.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 10.0, 95.0));
  sim.at(90).exec.replaceOrder(1, limit(2, Side::BUY, 8.0, 94.0));
  sim.at(110).exec.replaceOrder(2, limit(3, Side::BUY, 6.0, 93.0));
  sim.at(120).trade(95.0, 2.0, Side::SELL);
  sim.take();
  sim.at(290).book(95.0, 101.0);
  EXPECT_DOUBLE_EQ(sim.left(2), 6.0);
  sim.at(490).book(95.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
  EXPECT_DOUBLE_EQ(sim.left(3), 4.0);
}

// An order that has the id a replacement is going to bring is another one.
TEST(SimulatorRequestOrder, AFillCountsForTheOrderThatHasTheIdNow)
{
  struct Case
  {
    const char* name;
    int64_t firstNs;
    int64_t secondNs;
  };
  for (const Case& c : {Case{"both on their way", 80, 85}, Case{"the second held", 90, 110},
                        Case{"both held", 110, 110}})
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 1);
    takeDown(sim, OutageType::SubmitOnlyDown);
    setLatencies(sim, 0, 0, 200);
    sim.book(96.0, 101.0, 0.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 10.0, 95.0));
    sim.exec.submitOrder(limit(2, Side::BUY, 10.0, 96.0));
    sim.at(c.firstNs).exec.replaceOrder(1, limit(2, Side::BUY, 10.0, 94.0));
    sim.at(c.secondNs).exec.replaceOrder(2, limit(3, Side::BUY, 6.0, 93.0));
    sim.at(120).trade(96.0, 2.0, Side::SELL);
    sim.take();
    sim.at(200).book(96.0, 101.0, 0.0);
    sim.at(500).book(96.0, 101.0);
    EXPECT_EQ(without(sim.take(), kInFlight),
              (Trail{"REPLACE_REJECTED 1 duplicate_order_id", "REPLACED 2->3"}));
    EXPECT_DOUBLE_EQ(sim.left(1), 10.0);
    EXPECT_DOUBLE_EQ(sim.left(3), 4.0);
  }
}

// Order 1 is 5 by the time the second replacement is sent, and order 2 comes
// to that id after it.
TEST(SimulatorRequestOrder, AFillCountsAgainstAHeldReplacementOfTheOrderThatHadTheIdBeforeIt)
{
  Simulator sim;
  sim.exec.setQueueModel(QueueModel::TOB, 1);
  takeDown(sim, OutageType::SubmitOnlyDown);
  sim.book(96.0, 101.0, 0.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 10.0, 96.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 10.0, 90.0));
  sim.at(110).exec.replaceOrder(1, limit(5, Side::BUY, 8.0, 95.0));
  sim.exec.replaceOrder(5, limit(6, Side::BUY, 6.0, 94.0));
  sim.exec.replaceOrder(2, limit(5, Side::BUY, 10.0, 90.0));
  sim.at(120).trade(96.0, 2.0, Side::SELL);
  sim.take();
  sim.at(200).book(96.0, 101.0, 0.0);
  EXPECT_EQ(without(sim.take(), kInFlight),
            (Trail{"REPLACED 1->5", "REPLACED 5->6", "REPLACED 2->5"}));
  EXPECT_DOUBLE_EQ(sim.left(6), 4.0);
  EXPECT_DOUBLE_EQ(sim.left(5), 10.0);
}

// Every replacement gets an answer: the second one names an order that never
// came.
TEST(SimulatorRequestOrder, AReplacementOfTheNewIdIsRefusedWhenTheFirstDoesNotCome)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> happens;  // at 20
    Trail first;
    bool goesOn;
  };
  const std::vector<Case> cases{
      {"fill", [](Simulator& s)
       { s.trade(94.0, 100.0, Side::SELL); },
       {"FILLED 1 1@95 maker", "REPLACE_REJECTED 1 late_replace_after_fill"},
       false},
      {"cancel", [](Simulator& s)
       { s.exec.cancelOrder(1); },
       {"CANCELED 1", "REPLACE_REJECTED 1 unknown_order"},
       false},
      {"another order takes the id", [](Simulator& s)
       { s.exec.submitOrder(limit(2, Side::BUY, 1.0, 80.0)); },
       {"REPLACE_REJECTED 1 duplicate_order_id"},
       true},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.exec.setQueueModel(QueueModel::TOB, 1);
    setLatencies(sim, 0, 0, 50);
    sim.book(95.0, 101.0, 0.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
    sim.at(10).exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 93.0));
    sim.exec.cancelOrder(3);
    sim.take();
    c.happens(sim.at(20));
    sim.at(50).book(95.0, 101.0);
    EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), c.first);
    sim.at(60).book(95.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{"REPLACE_REJECTED 2 unknown_order"});
    EXPECT_EQ(sim.listed(1), c.goesOn);
    EXPECT_FALSE(sim.listed(3));
  }
}

TEST(SimulatorRequestOrder, AReplacementOfTheNewIdKnowsWhatWaitsOnItsTrigger)
{
  const Order stop = conditional(1, OrderType::STOP_LIMIT, Side::SELL, 1.0, 97.0, 99.0);
  const auto as = [](OrderId id, Order order)
  {
    order.id = id;
    return order;
  };
  for (const bool wasStop : {true, false})
  {
    SCOPED_TRACE(wasStop ? "a stop from the start" : "the first replacement makes it a stop");
    const auto start = [&](Simulator& sim)
    {
      setLatencies(sim, 0, 0, 50);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(wasStop ? stop : limit(1, Side::SELL, 1.0, 110.0));
      sim.exec.replaceOrder(1, as(2, stop));
    };
    {
      Simulator sim;
      start(sim);
      sim.take();
      sim.exec.replaceOrder(2, limit(3, Side::SELL, 1.0, 110.0));
      EXPECT_EQ(sim.take(), Trail{"REPLACE_REJECTED 2 replace_changes_order_type"});
    }
    {
      Simulator sim;
      start(sim);
      sim.at(10).exec.replaceOrder(2, as(3, stop));
      sim.take();
      sim.at(60).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
      sim.at(70).trade(96.0, 1.0, Side::SELL);
      EXPECT_EQ(countOf(sim.take(), "TRIGGERED 3"), 1u);
    }
    {
      Simulator sim;
      start(sim);
      sim.at(10).exec.replaceOrder(2, as(3, stop));
      sim.take();
      sim.at(50).book(100.0, 101.0);
      sim.at(55).trade(96.0, 1.0, Side::SELL);
      sim.at(60).book(95.0, 96.0);
      EXPECT_EQ(without(sim.take(), kInFlight),
                (Trail{"REPLACED 1->2", "TRIGGERED 2",
                       "REPLACE_REJECTED 2 late_replace_after_trigger"}));
      EXPECT_TRUE(sim.listed(2));
    }
  }
}

// Both were sent for the limit order, and the first makes it a stop.
TEST(SimulatorRequestOrder, AReplacementOfAnOrderThatHasBecomeAStopHasToBeThatStop)
{
  const auto stop = [](OrderId id, double qty, double trigger)
  { return conditional(id, OrderType::STOP_MARKET, Side::SELL, qty, trigger); };
  struct Case
  {
    const char* name;
    Order second;
    Trail answer;
    double firesAt;
  };
  for (const OrderId id : {1u, 2u})
  {
    const std::string now = std::to_string(id);
    const Trail refused{"REPLACE_REJECTED " + now + " replace_changes_order_type"};
    for (const Case& c :
         {Case{"a limit order", limit(3, Side::SELL, 1.0, 111.0), refused, 97.0},
          Case{"another kind of stop",
               conditional(3, OrderType::STOP_LIMIT, Side::SELL, 1.0, 95.0, 90.0), refused, 97.0},
          Case{"the same kind", stop(3, 2.0, 95.0), {"REPLACED " + now + "->3"}, 95.0}})
    {
      for (const bool oneBook : {true, false})
      {
        SCOPED_TRACE(std::string(c.name) + " after " + now + (oneBook ? ", one book" : ""));
        Simulator sim;
        setLatencies(sim, 0, 0, 50);
        sim.book(100.0, 101.0);
        sim.exec.submitOrder(limit(1, Side::SELL, 1.0, 110.0));
        sim.exec.replaceOrder(1, stop(id, 1.0, 97.0));
        sim.at(10).exec.replaceOrder(1, c.second);
        sim.take();
        if (!oneBook)
        {
          sim.at(55).book(100.0, 101.0);
        }
        sim.at(60).book(100.0, 101.0);
        EXPECT_EQ(without(sim.take(), kInFlight),
                  concat({{"REPLACED 1->" + now}, c.answer}));
        const std::string triggered = "TRIGGERED " + (c.firesAt < 97.0 ? "3" : now);
        sim.at(70).trade(c.firesAt + 0.5, 1.0, Side::SELL);
        EXPECT_EQ(countOf(sim.take(), triggered), 0u);
        sim.at(80).trade(c.firesAt, 1.0, Side::SELL);
        EXPECT_EQ(countOf(sim.take(), triggered), 1u);
      }
    }
  }
}

// A stop that triggered works in the book, and so does what replaces it.
TEST(SimulatorRequestOrder, AReplacementOfTheNewIdOfATriggeredStopFindsItInTheBook)
{
  const auto stop = [](OrderId id)
  { return conditional(id, OrderType::STOP_LIMIT, Side::SELL, 1.0, 97.0, 99.0); };
  for (const bool staysAStop : {true, false})
  {
    SCOPED_TRACE(staysAStop ? "by a stop" : "by a limit order");
    Simulator sim;
    setLatencies(sim, 0, 0, 50);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(stop(1));
    sim.at(10).trade(96.0, 1.0, Side::SELL);
    sim.at(20).book(95.0, 96.0);
    ASSERT_EQ(countOf(sim.take(), "TRIGGERED 1"), 1u);
    ASSERT_TRUE(sim.listed(1));
    sim.exec.replaceOrder(1, stop(2));
    sim.at(30).exec.replaceOrder(2, staysAStop ? stop(3) : limit(3, Side::SELL, 1.0, 99.0));
    sim.take();
    sim.at(80).book(95.0, 96.0);
    EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
    EXPECT_TRUE(sim.listed(3));
    EXPECT_FALSE(sim.listed(2));
  }
}

TEST(SimulatorRequestOrder, AReplacementAnOutageHoldsBehindAnotherReachesItsOrder)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE(std::string(kind.name) + ", latency " + std::to_string(latency));
      Simulator sim;
      takeDown(sim, OutageType::Total);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      setLatencies(sim, 0, 0, latency);
      sim.at(110).exec.replaceOrder(1, kind.make(2));
      sim.exec.replaceOrder(2, kind.make(3));
      sim.at(200).book(100.0, 101.0);
      sim.at(300).book(100.0, 101.0);
      EXPECT_EQ(without(sim.trail(), kInFlight),
                (Trail{"SUBMITTED 1", "ACCEPTED 1", "REPLACED 1->2", "REPLACED 2->3"}));
      EXPECT_TRUE(sim.listed(3));
    }
  }
}

// The outage is over at 200, but nothing went out since, so a request made at
// 210 still stands behind the ones made before it.
TEST(SimulatorRequestOrder, TheFirstRequestAfterAnOutageStandsBehindTheHeldOnes)
{
  using Request = std::function<void(Simulator&, const OrderKind&)>;
  struct Case
  {
    const char* name;
    Request held;
    Request request;
    Trail expected;
  };
  const std::vector<Case> cases{
      {"a cancel behind a replacement", [](Simulator& s, const OrderKind& kind)
       { s.exec.replaceOrder(1, kind.make(2)); },
       [](Simulator& s, const OrderKind&)
       { s.exec.cancelOrder(1); },
       {"REPLACED 1->2", "CANCELED 2"}},
      {"a replacement behind a replacement", [](Simulator& s, const OrderKind& kind)
       { s.exec.replaceOrder(1, kind.make(2)); },
       [](Simulator& s, const OrderKind& kind)
       { s.exec.replaceOrder(1, kind.make(3)); },
       {"REPLACED 1->2", "REPLACED 2->3"}},
      {"an event that cancels what the replacement brings", [](Simulator& s, const OrderKind& kind)
       {
         s.on("SUBMITTED 5", [&s]
              { s.exec.cancelOrder(2); });
         s.exec.submitOrder(kind.make(5)); },
       [](Simulator& s, const OrderKind& kind)
       { s.exec.replaceOrder(1, kind.make(2)); },
       {"SUBMITTED 5", "ACCEPTED 5", "REPLACED 1->2", "CANCELED 2"}},
      {"an event that replaces what the replacement brings", [](Simulator& s, const OrderKind& kind)
       {
         s.on("SUBMITTED 5", [&s, kind]
              { s.exec.replaceOrder(2, kind.make(3)); });
         s.exec.submitOrder(kind.make(5)); },
       [](Simulator& s, const OrderKind& kind)
       { s.exec.replaceOrder(1, kind.make(2)); },
       {"SUBMITTED 5", "ACCEPTED 5", "REPLACED 1->2", "REPLACED 2->3"}},
      {"a submit from an event after a cancel of all orders", [](Simulator& s, const OrderKind& kind)
       {
         s.on("SUBMITTED 5", [&s, kind]
              { s.exec.submitOrder(kind.make(6)); });
         s.exec.submitOrder(kind.make(5)); },
       [](Simulator& s, const OrderKind&)
       { s.exec.cancelAllOrders(SYM); },
       {"SUBMITTED 5", "ACCEPTED 5", "CANCELED 1", "CANCELED 5", "SUBMITTED 6", "ACCEPTED 6"}},
  };
  for (const auto& c : cases)
  {
    for (const auto& kind : workingOrderKinds())
    {
      for (const int64_t madeNs : {190, 210})
      {
        SCOPED_TRACE(std::string(c.name) + ", " + kind.name + ", made at " +
                     std::to_string(madeNs));
        Simulator sim;
        takeDown(sim, OutageType::Total);
        sim.book(100.0, 101.0);
        sim.exec.submitOrder(kind.make(1));
        sim.take();
        c.held(sim.at(110), kind);
        c.request(sim.at(madeNs), kind);
        sim.at(220).book(100.0, 101.0);
        sim.at(230).book(100.0, 101.0);
        EXPECT_EQ(without(sim.take(), kInFlight), c.expected);
      }
    }
  }
}

// What the held one trades when it goes out was not known yet when the
// replacement was asked for.
TEST(SimulatorRequestOrder, AFillOfAHeldRequestCountsAgainstTheReplacementMadeAfterTheOutage)
{
  for (const int64_t madeNs : {190, 210})
  {
    SCOPED_TRACE("made at " + std::to_string(madeNs));
    Simulator sim;
    takeDown(sim, OutageType::SubmitOnlyDown);
    sim.book(95.0, 101.0, 5.0, 2.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 10.0, 95.0));
    sim.at(110).exec.replaceOrder(1, limit(1, Side::BUY, 10.0, 101.0));
    sim.at(madeNs).exec.replaceOrder(1, limit(2, Side::BUY, 6.0, 93.0));
    sim.at(220).book(95.0, 101.0, 5.0, 2.0);
    EXPECT_DOUBLE_EQ(sim.filled(1), 2.0);
    EXPECT_DOUBLE_EQ(sim.left(2), 4.0);
  }
}

// Order 1 becomes 2 while the outage holds an order that takes the id it had.
TEST(SimulatorRequestOrder, ARequestAboutAnIdReachesTheOrderThatTookItLast)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&, const OrderKind&)> happens;  // in the outage
    Trail between;
    std::string taker;    // the id the order that `1` names then has
    bool isAlwaysBehind;  // so is a cancel of `1` while only submits are refused
  };
  const std::vector<Case> cases{
      {"a submit takes it", [](Simulator& s, const OrderKind& kind)
       { s.exec.submitOrder(kind.make(1)); },
       {"SUBMITTED 1", "ACCEPTED 1"},
       "1",
       true},
      {"a replacement takes it", [](Simulator& s, const OrderKind& kind)
       { s.exec.replaceOrder(7, kind.make(1)); },
       {"REPLACED 7->1"},
       "1",
       false},
      {"nobody takes it", [](Simulator& s, const OrderKind& kind)
       { s.exec.submitOrder(kind.make(8)); },
       {"SUBMITTED 8", "ACCEPTED 8"},
       "2",
       false},
  };
  for (const auto& c : cases)
  {
    for (const OutageType type : {OutageType::Total, OutageType::SubmitOnlyDown})
    {
      for (const auto& kind : workingOrderKinds())
      {
        SCOPED_TRACE(std::string(c.name) + ", " + kind.name + ", outage " +
                     std::to_string(static_cast<int>(type)));
        const auto held = [&](const std::function<void(Simulator&)>& request)
        {
          Simulator sim;
          takeDown(sim, type);
          sim.book(100.0, 101.0);
          setLatencies(sim, 0, 0, 50);
          sim.exec.submitOrder(kind.make(1));
          sim.exec.submitOrder(kind.make(7));
          sim.at(90).exec.replaceOrder(1, kind.make(2));
          setLatencies(sim, 0, 0, 0);
          sim.take();
          c.happens(sim.at(110), kind);
          request(sim);
          sim.at(150).book(100.0, 101.0);
          sim.at(200).book(100.0, 101.0);
          sim.at(210).book(100.0, 101.0);
          return without(sim.take(), kInFlight);
        };
        const auto after = [&](const std::string& last)
        {
          Trail trail{"REPLACED 1->2"};
          trail.insert(trail.end(), c.between.begin(), c.between.end());
          trail.push_back(last);
          return trail;
        };
        EXPECT_EQ(held([&](Simulator& sim)
                       { sim.exec.replaceOrder(1, kind.make(3)); }),
                  after("REPLACED " + c.taker + "->3"));
        if (type == OutageType::Total || c.isAlwaysBehind)
        {
          EXPECT_EQ(held([](Simulator& sim)
                         { sim.exec.cancelOrder(1); }),
                    after("CANCELED " + c.taker));
        }
      }
    }
  }
}

TEST(SimulatorRequestOrder, CancelAllReachesTheOrderThatChangesItsIdAndTheOneThatTakesIt)
{
  for (const OutageType type : {OutageType::Total, OutageType::SubmitOnlyDown})
  {
    for (const auto& kind : workingOrderKinds())
    {
      SCOPED_TRACE(std::string(kind.name) + ", outage " + std::to_string(static_cast<int>(type)));
      Simulator sim;
      takeDown(sim, type);
      sim.book(100.0, 101.0);
      setLatencies(sim, 0, 0, 50);
      sim.exec.submitOrder(kind.make(1));
      sim.at(90).exec.replaceOrder(1, kind.make(2));
      sim.at(110).exec.submitOrder(kind.make(1));
      sim.exec.cancelAllOrders(SYM);
      sim.at(150).book(100.0, 101.0);
      sim.at(200).book(100.0, 101.0);
      const Trail trail = sim.take();
      // While only submits are refused the first order is cancelled at once.
      const bool isRenamed = type == OutageType::Total;
      EXPECT_EQ(countOf(trail, "CANCELED 1"), isRenamed ? 1u : 2u);
      EXPECT_EQ(countOf(trail, "CANCELED 2"), isRenamed ? 1u : 0u);
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(2));
    }
  }
}

TEST(SimulatorRequestOrder, AReplacementOfTheNewIdDoesNotOvertakeOneThatWaitsForABook)
{
  Simulator sim;
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(20, 20, OutageType::Total, OnOutage::HOLD);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  setLatencies(sim, 0, 0, 30);
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  sim.exec.setReplaceAckLatency(0, 0);
  sim.at(10).exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 93.0));
  sim.take();
  sim.at(45).trade(101.0, 1.0, Side::BUY);
  EXPECT_EQ(sim.take(), Trail{});
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
}

TEST(SimulatorRequestOrder, AReplacementOfTheNewIdDoesNotOvertakeOneThatWaitsForTheNextEvent)
{
  for (const int64_t latency : {0, 5})
  {
    for (const bool sameWindow : {true, false})
    {
      SCOPED_TRACE("second latency " + std::to_string(latency) +
                   (sameWindow ? ", same window" : ", later"));
      Simulator sim;
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      {
        const SimulatedExecutor::NextEventScope window(sim.exec);
        sim.at(10).exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
        sim.exec.setReplaceAckLatency(latency, 0);
        if (sameWindow)
        {
          sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 93.0));
        }
      }
      if (!sameWindow)
      {
        sim.at(11).exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 93.0));
      }
      sim.take();
      sim.at(20).book(103.0, 104.0);
      EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
    }
  }
}

TEST(SimulatorRequestOrder, AReplacementOfTheNewIdOverTheRateLimitLeavesTheFirstAlone)
{
  Simulator sim;
  sim.exec.setRateLimitPolicy(budget(4, 1000));
  setLatencies(sim, 0, 0, 50);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  ASSERT_EQ(spent(sim), 3u);
  sim.take();
  sim.exec.replaceOrder(2, limit(3, Side::BUY, 1.0, 93.0));
  EXPECT_EQ(sim.take(), Trail{"REJECTED_RATE_LIMIT 2"});
  sim.at(50).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), Trail{"REPLACED 1->2"});
  EXPECT_TRUE(sim.listed(2));
}

TEST(SimulatorRequestOrder, ACancelOfTheNewIdOverTheRateLimitLeavesTheReplacementAlone)
{
  Simulator sim;
  sim.exec.setRateLimitPolicy(budget(3, 1000));
  sim.exec.setReplaceAckLatency(50, 0);
  sim.at(100).book(100.0, 101.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 94.0));
  ASSERT_EQ(spent(sim), 3u);
  sim.take();
  sim.exec.cancelOrder(2);
  EXPECT_EQ(sim.take(), Trail{"REJECTED_RATE_LIMIT 2"});
  sim.at(150).book(100.0, 101.0);
  EXPECT_EQ(without(sim.take(), kInFlight), Trail{"REPLACED 1->2"});
  EXPECT_TRUE(sim.listed(2));
}

// Order 1 has reported where it stands, and order 2 stands in the same place.
TEST(SimulatorRequestOrder, AReplacementThatKeepsItsPlaceReportsNoChangeOfIt)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 50})
    {
      for (const double traded : {0.0, 2.0})
      {
        SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                     std::to_string(latency) + ", traded before " + std::to_string(traded));
        Simulator sim;
        const auto sameAgain = [&]
        { sim.depth({{100.0, 20.0}, {99.0, 7.0}}, {{101.0, 5.0}}); };
        restFourBehindFive(sim, model);
        if (traded > 0.0)
        {
          sim.trade(100.0, traded, Side::SELL);
          ASSERT_FALSE(sim.queueUpdates.empty());
          EXPECT_DOUBLE_EQ(sim.queueUpdates.back().queueAhead.toDouble(), 3.0);
        }
        sameAgain();
        EXPECT_FALSE(sim.marketPositions.empty());
        sim.marketPositions.clear();
        sim.queueUpdates.clear();
        sameAgain();
        EXPECT_TRUE(sim.queueUpdates.empty());
        EXPECT_TRUE(sim.marketPositions.empty());

        sim.exec.setReplaceAckLatency(latency, 0);
        sim.exec.replaceOrder(1, limit(2, Side::BUY, 4.0, 100.0));
        sim.marketPositions.clear();
        sim.queueUpdates.clear();
        sim.at(50);
        sameAgain();
        sameAgain();
        sim.trade(150.0, 1.0, Side::BUY);
        ASSERT_TRUE(sim.listed(2));
        EXPECT_TRUE(sim.queueUpdates.empty());
        EXPECT_TRUE(sim.marketPositions.empty());
      }
    }
  }
}

TEST(SimulatorRequestOrder, APartlyFilledOrderKeepsItsPlaceForWhatIsLeft)
{
  Simulator sim;
  restFourBehindFive(sim, QueueModel::TOB);
  sim.trade(100.0, 6.0, Side::SELL);
  EXPECT_EQ(sim.take(), Trail{"PARTIALLY_FILLED 1 1@100 maker"});
  replaceFirst(sim, 0, limit(1, Side::BUY, 3.0, 100.0));
  sim.trade(100.0, 3.0, Side::SELL);
  EXPECT_EQ(sim.take(), Trail{"FILLED 1 3@100 maker"});
}

TEST(SimulatorRequestOrder, ALargerQuantityGoesToTheBackOfTheQueue)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                   std::to_string(latency));
      Simulator sim;
      restFourBehindFive(sim, model);
      replaceFirst(sim, latency, limit(1, Side::BUY, 6.0, 100.0));

      // Twenty lots are ahead of it now.
      sim.trade(100.0, 11.0, Side::SELL);
      sim.trade(100.0, 9.0, Side::SELL);
      EXPECT_EQ(sim.take(), Trail{});
      sim.trade(100.0, 6.0, Side::SELL);
      EXPECT_EQ(sim.take(), Trail{"FILLED 1 6@100 maker"});
    }
  }
}

TEST(SimulatorRequestOrder, MoreThanIsLeftOfAPartlyFilledOrderGoesToTheBack)
{
  Simulator sim;
  restFourBehindFive(sim, QueueModel::TOB);
  sim.trade(100.0, 6.0, Side::SELL);
  sim.book(100.0, 101.0, 15.0);
  EXPECT_EQ(sim.take(), Trail{"PARTIALLY_FILLED 1 1@100 maker"});
  replaceFirst(sim, 0, limit(1, Side::BUY, 4.0, 100.0));
  sim.trade(100.0, 15.0, Side::SELL);
  EXPECT_EQ(sim.take(), Trail{});
  sim.trade(100.0, 4.0, Side::SELL);
  EXPECT_EQ(sim.take(), Trail{"FILLED 1 4@100 maker"});
}

TEST(SimulatorRequestOrder, ANewPriceQueuesBehindThatLevelOnly)
{
  for (const int64_t latency : {0, 50})
  {
    for (const double ahead : {0.0, 7.0})
    {
      SCOPED_TRACE("latency " + std::to_string(latency) + ", " + std::to_string(ahead) +
                   " ahead at the new price");
      Simulator sim;
      sim.exec.setQueueModel(QueueModel::FULL, 4);
      sim.depth({{100.0, ahead}, {99.0, 50.0}}, {{101.0, 5.0}});
      sim.exec.submitOrder(limit(1, Side::BUY, 4.0, 99.0));
      sim.take();
      replaceFirst(sim, latency, limit(1, Side::BUY, 4.0, 100.0));

      if (ahead > 0.0)
      {
        sim.trade(100.0, ahead, Side::SELL);
        EXPECT_EQ(sim.take(), Trail{});
      }
      sim.trade(100.0, 4.0, Side::SELL);
      EXPECT_EQ(sim.take(), Trail{"FILLED 1 4@100 maker"});
    }
  }
}

TEST(SimulatorRequestOrder, AnotherSideQueuesOnThatSide)
{
  for (const QueueModel model : {QueueModel::TOB, QueueModel::FULL})
  {
    SCOPED_TRACE(static_cast<int>(model));
    Simulator sim;
    restFourBehindFive(sim, model);
    replaceFirst(sim, 0, limit(1, Side::SELL, 2.0, 101.0));
    sim.trade(100.0, 100.0, Side::SELL);
    sim.trade(101.0, 5.0, Side::BUY);
    EXPECT_EQ(sim.take(), Trail{});
    sim.trade(101.0, 2.0, Side::BUY);
    EXPECT_EQ(sim.take(), Trail{"FILLED 1 2@101 maker"});
  }
}

TEST(SimulatorRequestOrder, AReplacementThroughTheMarketFillsAsATaker)
{
  for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 50})
    {
      for (const OrderId newId : {1, 2})
      {
        SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                     std::to_string(latency) + ", new id " + std::to_string(newId));
        Simulator sim;
        sim.exec.setQueueModel(model, 4);
        sim.exec.setReplaceAckLatency(latency, 0);
        sim.book(100.0, 101.0);
        sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
        sim.exec.submitOrder(limit(5, Side::SELL, 1.0, 105.0));
        sim.take();

        const std::string id = std::to_string(newId);
        sim.exec.replaceOrder(1, limit(newId, Side::BUY, 1.0, 103.0));
        sim.at(50).book(100.0, 101.0);
        EXPECT_EQ(without(sim.take(), kInFlight),
                  (Trail{"REPLACED 1->" + id, "FILLED " + id + " 1@101 taker"}));

        sim.exec.replaceOrder(5, limit(5, Side::SELL, 1.0, 98.0));
        sim.at(100).book(100.0, 101.0);
        EXPECT_EQ(without(sim.take(), kInFlight),
                  (Trail{"REPLACED 5->5", "FILLED 5 1@100 taker"}));
        EXPECT_FALSE(sim.listed(newId));
        EXPECT_FALSE(sim.listed(5));

        // The same price is through the market on the other side.
        const OrderId soldId = 5 + newId;
        const std::string sold = std::to_string(soldId);
        sim.exec.submitOrder(limit(6, Side::BUY, 1.0, 100.0));
        sim.take();
        sim.exec.replaceOrder(6, limit(soldId, Side::SELL, 1.0, 100.0));
        sim.at(150).book(100.0, 101.0);
        EXPECT_EQ(without(sim.take(), kInFlight),
                  (Trail{"REPLACED 6->" + sold, "FILLED " + sold + " 1@100 taker"}));
        EXPECT_FALSE(sim.listed(6));
        EXPECT_FALSE(sim.listed(soldId));
      }
    }
  }
}

TEST(SimulatorRequestOrder, APostOnlyReplacementThroughTheMarketIsCancelled)
{
  for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB})
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                   std::to_string(latency));
      Simulator sim;
      sim.exec.setQueueModel(model, 1);
      sim.exec.setReplaceAckLatency(latency, 0);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0, TimeInForce::POST_ONLY));
      sim.take();
      sim.exec.replaceOrder(1, limit(1, Side::BUY, 1.0, 103.0, TimeInForce::POST_ONLY));
      sim.at(50).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"REPLACED 1->1", "CANCELED 1"}));
      EXPECT_FALSE(sim.listed(1));
      EXPECT_TRUE(sim.exec.fills().empty());
    }
  }
}

TEST(SimulatorRequestOrder, AReplacementThatMayNotRestIsCancelled)
{
  for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 50})
    {
      for (const OrderId newId : {1, 2})
      {
        for (const TimeInForce tif : {TimeInForce::IOC, TimeInForce::FOK})
        {
          for (const double price : {100.0, 99.0})
          {
            SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                         std::to_string(latency) + ", new id " + std::to_string(newId) +
                         (tif == TimeInForce::IOC ? ", IOC at " : ", FOK at ") +
                         std::to_string(price));
            Simulator sim;
            sim.exec.setQueueModel(model, 4);
            sim.exec.setReplaceAckLatency(latency, 0);
            sim.book(100.0, 101.0);
            sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 100.0));
            sim.take();
            sim.exec.replaceOrder(1, limit(newId, Side::BUY, 2.0, price, tif));
            sim.at(50).book(100.0, 101.0);
            const std::string id = std::to_string(newId);
            EXPECT_EQ(without(sim.take(), kInFlight),
                      (Trail{"REPLACED 1->" + id, "CANCELED " + id}));
            EXPECT_FALSE(sim.listed(newId));
            EXPECT_TRUE(sim.exec.fills().empty());
          }
        }
      }
    }
  }
}

// The market goes ten one way and comes back by two, and the order is
// replaced there. A stop that started anew would trail from that price.
TEST(SimulatorRequestOrder, AReplacedTrailingStopTrailsFromWhereItWas)
{
  for (const Side side : {Side::SELL, Side::BUY})
  {
    for (const int64_t latency : {0, 50})
    {
      for (const OrderId newId : {1, 2})
      {
        SCOPED_TRACE(std::string(side == Side::SELL ? "sell" : "buy") + ", latency " +
                     std::to_string(latency) + ", new id " + std::to_string(newId));
        const double away = side == Side::SELL ? 1.0 : -1.0;
        Simulator sim;
        const auto print = [&](double distance)
        { sim.trade(100.0 + away * distance, 1.0, Side::SELL); };
        print(0.0);
        sim.exec.submitOrder(trailing(1, side, 1.0, 5.0));
        print(10.0);
        print(8.0);
        sim.exec.setReplaceAckLatency(latency, 0);
        sim.exec.replaceOrder(1, trailing(newId, side, 1.0, 5.0));
        sim.at(50);
        print(8.0);
        ASSERT_TRUE(sim.listed(newId));
        sim.take();

        const std::string id = std::to_string(newId);
        print(5.5);
        EXPECT_EQ(sim.take(), Trail{});
        print(4.5);
        const Trail trail = sim.take();
        ASSERT_FALSE(trail.empty());
        EXPECT_EQ(trail.front(), "TRIGGERED " + id);
        EXPECT_DOUBLE_EQ(sim.filled(newId), 1.0);
      }
    }
  }
}

// orderAsRequested(1) is about order 1. A replacement that goes on under
// another id ends it, and one that asks for the id of order 1 is another order.
TEST(SimulatorRequestOrder, AReplacementUnderAnotherIdDoesNotDescribeEitherOrder)
{
  for (const bool outage : {false, true})
  {
    SCOPED_TRACE(outage ? "held in an outage" : "on its way");
    Simulator sim;
    sim.at(1).book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.exec.submitOrder(limit(3, Side::BUY, 3.0, 93.0));
    if (outage)
    {
      sim.exec.setVenueAvailability(&sim.venue);
      sim.venue.scheduleOutage(10, 10, OnOutage::HOLD);
      sim.at(11);
    }
    else
    {
      sim.exec.setReplaceAckLatency(10, 0);
    }
    const auto expectOwn = [&](OrderId id, double qty, double price)
    {
      const std::optional<Order> now = sim.exec.orderAsRequested(id);
      ASSERT_TRUE(now);
      EXPECT_EQ(now->id, id);
      EXPECT_DOUBLE_EQ(now->quantity.toDouble(), qty);
      EXPECT_DOUBLE_EQ(now->price.toDouble(), price);
    };
    sim.exec.replaceOrder(1, limit(2, Side::BUY, 5.0, 90.0));
    expectOwn(1, 1.0, 95.0);
    EXPECT_FALSE(sim.exec.orderAsRequested(2));
    sim.exec.replaceOrder(3, limit(1, Side::BUY, 7.0, 89.0));
    expectOwn(1, 1.0, 95.0);
    expectOwn(3, 3.0, 93.0);
    // One that keeps the id does.
    sim.exec.replaceOrder(3, limit(3, Side::BUY, 4.0, 92.0));
    expectOwn(3, 4.0, 92.0);
  }
}

// === The end of an order ===

namespace
{
// One way for order 1 to end. It buys at 101 inside a market of 100/102, or
// is one of workingOrderKinds() where the way does not need it to trade.
struct Ending
{
  const char* name;
  OrderEventStatus status;
  bool trades;        // only for an order the market or another order can meet
  uint32_t requests;  // the strategy sends to bring it about
  std::function<void(Simulator&)> prepare;
  std::function<void(Simulator&)> end;
};

constexpr int64_t kDeadline = 300;
constexpr int64_t kLater = 1000;  // whatever is on its way has arrived

const std::vector<Ending>& endings()
{
  static const auto nothing = [](Simulator&) {};
  static const std::vector<Ending> ways{
      {"cancel", OrderEventStatus::CANCELED, false, 1, nothing, [](Simulator& s)
       { s.exec.cancelOrder(1); }},
      {"cancel all", OrderEventStatus::CANCELED, false, 0, nothing, [](Simulator& s)
       { s.exec.cancelAllOrders(SYM); }},
      {"acknowledged cancel", OrderEventStatus::CANCELED, false, 1, [](Simulator& s)
       { s.exec.setCancelAckLatency(10, 0); }, [](Simulator& s)
       {
         s.exec.cancelOrder(1);
         s.at(110).book(100.0, 102.0); }},
      {"outage", OrderEventStatus::CANCELED, false, 0, [](Simulator& s)
       {
         s.venue.scheduleOutage(400, 50, OnOutage::CANCEL_ALL);
         s.exec.setVenueAvailability(&s.venue); }, [](Simulator& s)
       { s.at(400).book(100.0, 102.0); }},
      {"expiry", OrderEventStatus::EXPIRED, false, 0, nothing, [](Simulator& s)
       { s.at(350).book(100.0, 102.0); }},
      {"self-trade prevention", OrderEventStatus::CANCELED, true, 1, [](Simulator& s)
       { s.exec.setSTPMode(STPMode::CancelOldest); }, [](Simulator& s)
       { s.exec.submitOrder(limit(7, Side::SELL, 3.0, 101.0)); }},
      {"fill by a trade", OrderEventStatus::FILLED, true, 0, [](Simulator& s)
       { s.exec.setQueueModel(QueueModel::TOB, 1); }, [](Simulator& s)
       {
         for (int i = 0; i < 3; ++i)
         {
           s.trade(101.0, 1.0, Side::SELL);
         } }},
      {"fill by a book", OrderEventStatus::FILLED, true, 0, nothing, [](Simulator& s)
       {
         for (int i = 0; i < 3; ++i)
         {
           s.book(98.0, 99.0);
         } }},
  };
  return ways;
}

std::vector<OrderKind> kindsFor(const Ending& ending)
{
  std::vector<OrderKind> kinds{{"limit at 101", false, [](OrderId id)
                                { return limit(id, Side::BUY, 1.0, 101.0); }},
                               {"iceberg at 101", false, [](OrderId id)
                                { return iceberg(id, Side::BUY, 3.0, 1.0, 101.0); }}};
  if (!ending.trades)
  {
    kinds.insert(kinds.end(), workingOrderKinds().begin(), workingOrderKinds().end());
  }
  return kinds;
}

// Runs `check` for every way to end every kind of order that can end so,
// with the order ready to be submitted.
void forEachEnding(const std::function<void(const Ending&, Simulator&, const Order&)>& check)
{
  for (const auto& ending : endings())
  {
    for (const auto& kind : kindsFor(ending))
    {
      SCOPED_TRACE(std::string(ending.name) + ", " + kind.name);
      Simulator sim;
      ending.prepare(sim);
      sim.at(100).book(100.0, 102.0);
      const bool expires = ending.status == OrderEventStatus::EXPIRED;
      check(ending, sim, expires ? goodTill(kind.make(1), kDeadline) : kind.make(1));
    }
  }
}

size_t endsOf(const Simulator& sim, OrderId id)
{
  return static_cast<size_t>(std::count_if(sim.events.begin(), sim.events.end(),
                                           [id](const OrderEvent& ev)
                                           { return ev.order.id == id && isTerminal(ev); }));
}
}  // namespace

TEST(SimulatorRequestOrder, AnOrderIsGoneWhenItsEndIsReported)
{
  forEachEnding(
      [](const Ending& ending, Simulator& sim, const Order& order)
      {
        sim.exec.submitOrder(order);
        sim.exec.submitOrder(limit(50, Side::BUY, 1.0, 70.0));
        sim.take();

        bool reported = false;
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.order.id != 1 || !isTerminal(ev) || reported)
          {
            return;
          }
          reported = true;
          EXPECT_EQ(ev.status, ending.status);
          EXPECT_FALSE(sim.listed(1));
          sim.exec.cancelAllOrders(SYM);
          sim.exec.submitOrder(limit(60, Side::BUY, 1.0, 69.0));
        };
        ending.end(sim);
        sim.at(kLater).book(100.0, 102.0);
        sim.at(2 * kLater).book(100.0, 102.0);

        EXPECT_TRUE(reported);
        EXPECT_EQ(endsOf(sim, 1), 1u);
        const Trail ofFirst = sim.trailOf(1);
        ASSERT_FALSE(ofFirst.empty());
        EXPECT_EQ(ofFirst.back().substr(0, ofFirst.back().find(' ')), nameOf(ending.status));
        EXPECT_EQ(without(sim.trailOf(50), kInFlight), Trail{"CANCELED 50"});
        EXPECT_EQ(sim.trailOf(60), (Trail{"SUBMITTED 60", "ACCEPTED 60"}));
        EXPECT_FALSE(sim.listed(1));
        EXPECT_TRUE(sim.listed(60));
      });
}

TEST(SimulatorRequestOrder, ATriggeredOrderIsNoLongerWaitingForItsTrigger)
{
  for (const auto& kind : workingOrderKinds())
  {
    if (!kind.isConditional)
    {
      continue;
    }
    SCOPED_TRACE(kind.name);
    Simulator sim;
    sim.book(100.0, 101.0);
    sim.trade(100.0, 1.0, Side::SELL);
    sim.exec.submitOrder(kind.make(1));
    sim.take();
    bool triggered = false;
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::TRIGGERED)
      {
        triggered = true;
        EXPECT_TRUE(sim.exec.conditionalOrders().empty());
      }
    };
    const bool above = kind.make(1).triggerPrice.toDouble() > 100.0;
    sim.at(10).trade(above ? 112.0 : 79.0, 1.0, Side::SELL);
    sim.at(20).book(above ? 112.0 : 79.0, above ? 113.0 : 80.0);
    sim.at(30).trade(above ? 112.0 : 79.0, 1.0, Side::SELL);
    EXPECT_TRUE(triggered);
    EXPECT_EQ(countOf(sim.take(), "TRIGGERED 1"), 1u);
  }
}

TEST(SimulatorRequestOrder, AReplacementFromTheEndOfAnOrderDoesNotBringItBack)
{
  for (const OrderId newId : {1, 2})
  {
    SCOPED_TRACE("replacement with id " + std::to_string(newId));
    forEachEnding(
        [newId](const Ending& ending, Simulator& sim, const Order& order)
        {
          sim.exec.submitOrder(order);
          sim.take();
          Order replacement = order;
          replacement.id = newId;
          replacement.quantity = Quantity::fromDouble(5.0);
          sim.strategy = [&](const OrderEvent& ev)
          {
            if (ev.order.id == 1 && ev.status == ending.status)
            {
              sim.exec.replaceOrder(1, replacement);
            }
          };
          ending.end(sim);
          sim.at(kLater).book(100.0, 102.0);
          sim.at(2 * kLater).book(98.0, 99.0);

          const auto end = std::find_if(sim.events.begin(), sim.events.end(),
                                        [](const OrderEvent& ev)
                                        { return ev.order.id == 1 && isTerminal(ev); });
          ASSERT_NE(end, sim.events.end());
          std::vector<std::string> answers;
          for (auto ev = end + 1; ev != sim.events.end(); ++ev)
          {
            if (ev->order.id <= 2 && ev->status != OrderEventStatus::REPLACE_SUBMITTED)
            {
              answers.push_back(std::string(nameOf(ev->status)) + " " + ev->rejectReason);
            }
          }
          ASSERT_EQ(answers.size(), 1u);
          EXPECT_TRUE(answers[0] == "REPLACE_REJECTED unknown_order" ||
                      answers[0] == "REPLACE_REJECTED late_replace_after_fill")
              << answers[0];
          EXPECT_FALSE(sim.listed(1));
          EXPECT_FALSE(sim.listed(newId));
        });
  }
}

TEST(SimulatorRequestOrder, ACancelFromTheEndOfAnOrderGetsNoAnswer)
{
  forEachEnding(
      [](const Ending& ending, Simulator& sim, const Order& order)
      {
        sim.exec.submitOrder(order);
        sim.take();
        size_t eventsAtTheEnd = 0;
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.order.id == 1 && ev.status == ending.status)
          {
            eventsAtTheEnd = sim.trailOf(1).size();
            sim.exec.cancelOrder(1);
          }
        };
        ending.end(sim);
        sim.at(kLater).book(100.0, 102.0);
        sim.exec.cancelOrder(1);
        sim.at(2 * kLater).book(100.0, 102.0);
        EXPECT_GT(eventsAtTheEnd, 0u);
        EXPECT_EQ(sim.trailOf(1).size(), eventsAtTheEnd) << testing::PrintToString(sim.trail());
        EXPECT_EQ(idsWith(sim, ending.status), std::vector<OrderId>{1});
        EXPECT_FALSE(sim.listed(1));
      });
}

TEST(SimulatorRequestOrder, AReplacementUnderAnotherIdEndsTheOldOne)
{
  for (const int64_t latency : {0, 50})
  {
    SCOPED_TRACE(latency);
    Simulator sim;
    sim.exec.setReplaceAckLatency(latency, 0);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.replaceOrder(1, limit(2, Side::BUY, 1.0, 98.0));
    sim.at(50).book(100.0, 101.0);
    EXPECT_FALSE(sim.listed(1));
    EXPECT_TRUE(sim.listed(2));

    sim.at(60).book(90.0, 91.0);
    EXPECT_EQ(without(sim.trailOf(1), kInFlight),
              (Trail{"SUBMITTED 1", "ACCEPTED 1", "REPLACED 1->2"}));
    EXPECT_EQ(sim.trailOf(2), Trail{"FILLED 2 1@98 maker"});
  }
}

// === Rate limits ===

TEST(SimulatorRequestOrder, ARequestOverTheRateLimitIsReportedAndLeavesTheOrderAlone)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const bool cancels : {true, false})
    {
      SCOPED_TRACE(std::string(kind.name) + (cancels ? ", cancel" : ", replace"));
      Simulator sim;
      sim.exec.setRateLimitPolicy(budget(1, 1000));
      sim.at(100).book(100.0, 101.0);
      sim.exec.submitOrder(kind.make(1));
      sim.take();

      Order larger = kind.make(1);
      larger.quantity = Quantity::fromDouble(20.0);
      cancels ? sim.exec.cancelOrder(1) : sim.exec.replaceOrder(1, larger);
      EXPECT_EQ(sim.take(), Trail{"REJECTED_RATE_LIMIT 1"});
      const std::optional<Order> working = sim.exec.orderAsRequested(1);
      ASSERT_TRUE(working.has_value());
      EXPECT_EQ(working->quantity, kind.make(1).quantity);

      // It was not the end of the order.
      sim.at(2000).exec.cancelOrder(1);
      EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
    }
  }
}

TEST(SimulatorRequestOrder, CancelAllSpendsNothing)
{
  for (const int64_t cancelLatency : {0, 10})
  {
    SCOPED_TRACE(cancelLatency);
    Simulator sim;
    sim.exec.setCancelAckLatency(cancelLatency, 0);
    sim.exec.setRateLimitPolicy(budget(7));
    sim.book(100.0, 101.0);
    OrderId id = 0;
    for (const auto& kind : workingOrderKinds())
    {
      sim.exec.submitOrder(kind.make(++id));
    }
    ASSERT_EQ(spent(sim), 7u);
    sim.take();

    sim.exec.cancelAllOrders(SYM);
    sim.at(10).book(100.0, 101.0);
    EXPECT_EQ(without(sim.take(), kInFlight),
              (Trail{"CANCELED 1", "CANCELED 2", "CANCELED 3", "CANCELED 4", "CANCELED 5",
                     "CANCELED 6", "CANCELED 7"}));
    EXPECT_EQ(spent(sim), 7u);
  }
}

// === The other leg ===

TEST(SimulatorRequestOrder, TheEndOfALegCancelsTheOther)
{
  const std::vector<Order> others{limit(2, Side::BUY, 1.0, 70.0),
                                  conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 70.0)};
  for (const auto& other : others)
  {
    for (const bool endsFirstLeg : {true, false})
    {
      SCOPED_TRACE(std::string(other.type == OrderType::LIMIT ? "other leg a limit"
                                                              : "other leg a stop") +
                   (endsFirstLeg ? ", first leg ends" : ", second leg ends"));
      forEachEnding(
          [&](const Ending& ending, Simulator& sim, const Order& order)
          {
            sim.exec.setRateLimitPolicy(budget(100));
            sim.exec.submitOCO(endsFirstLeg ? OCOParams{order, other} : OCOParams{other, order});
            const uint32_t spentBefore = spent(sim);
            sim.take();

            ending.end(sim);
            sim.at(kLater).book(100.0, 102.0);
            EXPECT_EQ(endsOf(sim, 1), 1u);
            EXPECT_EQ(without(sim.trailOf(2), kInFlight), Trail{"CANCELED 2"});
            EXPECT_FALSE(sim.listed(2));
            EXPECT_EQ(spent(sim), spentBefore + ending.requests);

            sim.events.clear();
            sim.trade(60.0, 1.0, Side::SELL);
            EXPECT_EQ(concat({sim.trailOf(1), sim.trailOf(2)}), Trail{});
          });
    }
  }
}

// It is the venue that pulls the leg, not a request that travels to it.
TEST(SimulatorRequestOrder, TheOtherLegGoesWithTheFillWhateverTheCancelLatency)
{
  for (const auto& event : fillingEvents())
  {
    SCOPED_TRACE(event.name);
    Simulator sim;
    sim.exec.setQueueModel(event.model, 4);
    sim.exec.setCancelAckLatency(50, 0);
    sim.book(99.0, 101.0, 0.0);
    sim.exec.submitOCO({limit(1, Side::BUY, 1.0, 99.0),
                        conditional(2, OrderType::STOP_MARKET, Side::BUY, 1.0, 120.0)});
    sim.take();
    event.send(sim.at(10));
    EXPECT_EQ(without(sim.take(), kInFlight), (Trail{"FILLED 1 1@99 maker", "CANCELED 2"}));
    EXPECT_FALSE(sim.listed(2));
  }
}

namespace
{
// Order 1 is cancelled from the first event of that kind of order `id`.
void cancelFirstOn(Simulator& sim, OrderId id, OrderEventStatus status)
{
  sim.strategy = [&sim, id, status](const OrderEvent& ev)
  {
    if (ev.order.id == id && ev.status == status)
    {
      sim.exec.cancelOrder(1);
    }
  };
}

// Whatever was left behind by the order that had the id must not touch the
// next one.
void expectANewOrderToLiveUnder(Simulator& sim, OrderId id)
{
  sim.strategy = nullptr;
  sim.exec.clearRateLimitPolicy();
  setLatencies(sim, 0, 0, 0);
  sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 80.0));
  for (const int64_t t : {kLater, 2 * kLater})
  {
    sim.at(t).flatBar(100.0);
    sim.book(100.0, 101.0);
  }
  const std::string name = std::to_string(id);
  EXPECT_EQ(without(sim.take(), {"REPLACE_REJECTED"}),
            (Trail{"SUBMITTED " + name, "ACCEPTED " + name}));
  sim.at(3 * kLater).book(70.0, 71.0);
  EXPECT_EQ(sim.take(), Trail{"FILLED " + name + " 1@80 maker"});
}

// Where leg 2 of a pair can be when leg 1 ends, in a market of 100/101. Leg 2
// would trade at once if it were placed; one that rests is reached by the
// event that fills leg 1.
struct OtherLegPlace
{
  std::string name;
  uint32_t tokens;                      // for the requests that are sent
  std::function<void(Simulator&)> run;  // up to the end of leg 1
  Trail expected;
  OrderId other{2};  // its id by then
};

std::vector<OtherLegPlace> otherLegPlaces()
{
  const Order waits = limit(1, Side::BUY, 1.0, 90.0);
  const Order fills = limit(1, Side::BUY, 1.0, 102.0);
  const Order crossing = limit(2, Side::SELL, 1.0, 95.0);
  const OCOParams resting{limit(1, Side::BUY, 1.0, 99.0), limit(2, Side::BUY, 1.0, 98.0)};
  const Trail placed{"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2"};
  const Trail bothCancelled{"CANCELED 1", "CANCELED 2"};

  std::vector<OtherLegPlace> places{
      {"resting", 2, [=](Simulator& s)
       {
         s.exec.setCancelAckLatency(50, 0);
         s.exec.submitOCO(resting);
         s.at(10).book(90.0, 91.0); },
       concat({placed, {"FILLED 1 1@99 maker", "CANCELED 2"}})},
      {"resting, with a cancel on its way", 3, [=](Simulator& s)
       {
         s.exec.setCancelAckLatency(50, 0);
         s.exec.submitOCO(resting);
         s.exec.cancelOrder(2);
         s.at(10).book(90.0, 91.0); },
       concat({placed, {"FILLED 1 1@99 maker", "CANCELED 2"}})},
      {"resting, with a replacement on its way", 5, [=](Simulator& s)
       {
         s.exec.setReplaceAckLatency(50, 0);
         s.exec.submitOCO({waits, limit(2, Side::SELL, 1.0, 110.0)});
         s.exec.replaceOrder(2, crossing);
         s.exec.cancelOrder(1); },
       concat({placed, bothCancelled, {"REPLACE_REJECTED 2 unknown_order"}})},
      {"resting, while the venue takes no cancels", 2, [=](Simulator& s)
       {
         takeDown(s, OutageType::CancelOnlyDown);
         s.exec.submitOCO(resting);
         s.at(150).book(90.0, 91.0); },
       concat({placed, {"FILLED 1 1@99 maker", "CANCELED 2"}})},
      {"resting, its replacement held by an outage", 3, [=](Simulator& s)
       {
         takeDown(s, OutageType::SubmitOnlyDown);
         s.exec.submitOCO({waits, limit(2, Side::SELL, 1.0, 110.0)});
         s.at(150).exec.replaceOrder(2, crossing);
         s.exec.cancelOrder(1); },
       concat({placed, bothCancelled})},
      {"on its way", 2, [=](Simulator& s)
       {
         setLatencies(s, 50, 50, 0);
         s.exec.submitOCO({fills, crossing});
         s.at(50).book(100.0, 101.0); },
       {"SUBMITTED 1", "SUBMITTED 2", "ACCEPTED 1", "FILLED 1 1@101 taker", "CANCELED 2"}},
      {"its ACCEPTED being delivered", 3, [=](Simulator& s)
       {
         cancelFirstOn(s, 2, OrderEventStatus::ACCEPTED);
         s.exec.submitOCO({waits, crossing}); },
       concat({placed, bothCancelled})},
      {"its ACCEPTED being delivered after a submit latency", 3, [=](Simulator& s)
       {
         s.exec.setSubmitAckLatency(50, 0);
         cancelFirstOn(s, 2, OrderEventStatus::ACCEPTED);
         s.exec.submitOCO({waits, crossing});
         s.at(50).book(100.0, 101.0); },
       concat({{"SUBMITTED 1", "SUBMITTED 2", "ACCEPTED 1", "ACCEPTED 2"}, bothCancelled})},
      {"held for the open", 1, [=](Simulator& s)
       { s.inBarCallback(
             [&]
             {
               s.exec.submitOCO({waits, crossing});
               s.exec.cancelOrder(1);
             }); },
       bothCancelled},
      {"held for the open that fills the first", 1, [=](Simulator& s)
       {
         s.inBarCallback([&]
                         { s.exec.submitOCO({fills, crossing}); });
         s.at(10).flatBar(100.0); },
       {"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@100 taker", "CANCELED 2"}},
      {"not sent yet, the first fills on arrival", 1, [=](Simulator& s)
       { s.exec.submitOCO({fills, crossing}); },
       {"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@101 taker", "CANCELED 2"}},
      {"not sent yet, the first cancelled when submitted", 2, [=](Simulator& s)
       {
         cancelFirstOn(s, 1, OrderEventStatus::SUBMITTED);
         s.exec.submitOCO({waits, crossing}); },
       concat({{"SUBMITTED 1", "ACCEPTED 1"}, bothCancelled})},
      {"not sent yet, the first cancelled when accepted", 2, [=](Simulator& s)
       {
         cancelFirstOn(s, 1, OrderEventStatus::ACCEPTED);
         s.exec.submitOCO({waits, crossing}); },
       concat({{"SUBMITTED 1", "ACCEPTED 1"}, bothCancelled})},
      {"not sent yet, all cancelled when the first is accepted", 1, [=](Simulator& s)
       {
         s.strategy = [&s](const OrderEvent& ev)
         {
           if (ev.order.id == 1 && ev.status == OrderEventStatus::ACCEPTED)
           {
             s.exec.cancelAllOrders(SYM);
           }
         };
         s.exec.submitOCO({waits, crossing}); },
       {"SUBMITTED 1", "ACCEPTED 1", "CANCELED 2", "CANCELED 1"}},
  };

  for (const OutageType type : {OutageType::Total, OutageType::SubmitOnlyDown})
  {
    places.push_back(
        {"held by an outage of type " + std::to_string(static_cast<int>(type)), 2, [=](Simulator& s)
         {
           takeDown(s, type);
           s.at(150).exec.submitOCO({fills, crossing});
           s.exec.submitOrder(limit(5, Side::BUY, 1.0, 60.0));
           s.at(250).book(100.0, 101.0); },
         {"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@101 taker", "CANCELED 2", "SUBMITTED 5", "ACCEPTED 5"}});
  }

  const std::vector<std::pair<Order, double>> triggers{
      {conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 95.0), 94.0},
      {conditional(2, OrderType::STOP_LIMIT, Side::SELL, 1.0, 95.0, 93.0), 94.0},
      {conditional(2, OrderType::TAKE_PROFIT_MARKET, Side::SELL, 1.0, 110.0), 111.0},
      {conditional(2, OrderType::TAKE_PROFIT_LIMIT, Side::SELL, 1.0, 110.0, 99.0), 111.0},
      {trailing(2, Side::SELL, 1.0, 5.0), 94.0}};
  for (const auto& [order, trigger] : triggers)
  {
    places.push_back({"its TRIGGERED being delivered, order type " +
                          std::to_string(static_cast<int>(order.type)),
                      3, [=](Simulator& s)
                      {
                        cancelFirstOn(s, 2, OrderEventStatus::TRIGGERED);
                        s.exec.submitOCO({waits, order});
                        s.at(10).trade(trigger, 1.0, Side::SELL); },
                      concat({placed, {"TRIGGERED 2"}, bothCancelled})});
  }

  for (const OrderId newId : {2, 3})
  {
    for (const int64_t latency : {0, 50})
    {
      const std::string id = std::to_string(newId);
      Order moved = crossing;
      moved.id = newId;
      places.push_back({"its REPLACED being delivered, new id " + id + ", latency " +
                            std::to_string(latency),
                        5, [=](Simulator& s)
                        {
                          s.exec.setReplaceAckLatency(latency, 0);
                          cancelFirstOn(s, 2, OrderEventStatus::REPLACED);
                          s.exec.submitOCO({waits, limit(2, Side::SELL, 1.0, 110.0)});
                          s.exec.replaceOrder(2, moved);
                          s.at(50).book(100.0, 101.0); },
                        concat({placed, {"REPLACED 2->" + id, "CANCELED 1", "CANCELED " + id}}),
                        newId});
    }
  }
  return places;
}
}  // namespace

// The strategy has the tokens for what it sends itself (a replacement takes
// two), so none is left for the leg the venue pulls.
TEST(SimulatorRequestOrder, TheOtherLegGoesRightAfterTheFirstWhereverItIs)
{
  for (const auto& place : otherLegPlaces())
  {
    SCOPED_TRACE(place.name);
    Simulator sim;
    sim.exec.setRateLimitPolicy(budget(place.tokens));
    sim.book(100.0, 101.0);
    sim.trade(100.0, 1.0, Side::SELL);

    place.run(sim);
    EXPECT_EQ(without(sim.take(), kInFlight), place.expected);
    EXPECT_LE(spent(sim), place.tokens);
    EXPECT_FALSE(sim.listed(1));
    EXPECT_FALSE(sim.listed(2));
    EXPECT_FALSE(sim.listed(place.other));
    EXPECT_DOUBLE_EQ(sim.filled(place.other), 0.0);
    expectANewOrderToLiveUnder(sim, place.other);
  }
}

// Whether the leg is still acknowledged before it is cancelled is left open.
TEST(SimulatorRequestOrder, ALegIsNotPlacedWhenTheFirstEndsDuringItsSubmit)
{
  Simulator sim;
  sim.exec.setRateLimitPolicy(budget(3));
  sim.book(100.0, 101.0);
  cancelFirstOn(sim, 2, OrderEventStatus::SUBMITTED);
  sim.exec.submitOCO({limit(1, Side::BUY, 1.0, 90.0), limit(2, Side::SELL, 1.0, 95.0)});
  EXPECT_EQ(sim.trailOf(1), (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
  EXPECT_EQ(without(sim.trailOf(2), {"ACCEPTED"}), (Trail{"SUBMITTED 2", "CANCELED 2"}));
  EXPECT_EQ(sim.events.back().status, OrderEventStatus::CANCELED);
  EXPECT_FALSE(sim.listed(2));
  sim.take();
  expectANewOrderToLiveUnder(sim, 2);
}

// Leg 1 is cancelled while leg 2 is being refused. Leg 2 ends once.
TEST(SimulatorRequestOrder, ALegRefusedWhileThePairEndsLeavesItsIdFree)
{
  struct Case
  {
    const char* name;
    double own;  // what the strategy already bids
    Order refused;
    OrderEventStatus event;  // of leg 2
  };
  const Order postOnly = limit(2, Side::SELL, 1.0, 95.0, TimeInForce::POST_ONLY);
  const std::vector<Case> cases{
      {"self-trade prevention", 100.5, limit(2, Side::SELL, 1.0, 100.4), OrderEventStatus::REJECTED},
      {"post-only", 50.0, postOnly, OrderEventStatus::REJECTED},
      {"post-only, before the check", 50.0, postOnly, OrderEventStatus::SUBMITTED},
  };
  for (const auto& c : cases)
  {
    for (const int64_t latency : {0, 50})
    {
      SCOPED_TRACE(std::string(c.name) + ", latency " + std::to_string(latency));
      Simulator sim;
      sim.exec.setSTPMode(STPMode::CancelNewest);
      sim.book(100.0, 101.0);
      sim.exec.submitOrder(limit(9, Side::BUY, 1.0, c.own));
      sim.exec.setSubmitAckLatency(latency, 0);
      cancelFirstOn(sim, 2, c.event);
      sim.exec.submitOCO({limit(1, Side::BUY, 1.0, 90.0), c.refused});
      sim.at(50).book(100.0, 101.0);
      EXPECT_EQ(without(sim.trailOf(1), kInFlight),
                (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
      EXPECT_EQ(endsOf(sim, 2), 1u) << testing::PrintToString(sim.trailOf(2));
      EXPECT_FALSE(sim.listed(2));

      sim.exec.cancelOrder(9);
      sim.take();
      expectANewOrderToLiveUnder(sim, 2);
    }
  }
}

TEST(SimulatorRequestOrder, ALegCancelledWhileThePairTravelsTakesTheOther)
{
  for (const auto status : {OrderEventStatus::SUBMITTED, OrderEventStatus::ACCEPTED})
  {
    for (const bool all : {false, true})
    {
      SCOPED_TRACE(std::string(all ? "cancel all" : "cancel") + " from " + nameOf(status));
      Simulator sim;
      sim.exec.setSubmitAckLatency(10, 0);
      sim.book(100.0, 101.0);
      sim.strategy = [&](const OrderEvent& ev)
      {
        if (ev.order.id == 1 && ev.status == status)
        {
          all ? sim.exec.cancelAllOrders(SYM) : sim.exec.cancelOrder(1);
        }
      };
      sim.exec.submitOCO({limit(1, Side::BUY, 1.0, 90.0), limit(2, Side::SELL, 1.0, 110.0)});
      sim.at(10).book(100.0, 101.0);
      sim.at(20).book(100.0, 101.0);
      // The second leg goes out after SUBMITTED of the first: cancel-all takes
      // it back before that, and the first follows it.
      const bool unsent = all && status == OrderEventStatus::SUBMITTED;
      EXPECT_EQ(idsWith(sim, OrderEventStatus::CANCELED),
                (unsent ? std::vector<OrderId>{2, 1} : std::vector<OrderId>{1, 2}));
      EXPECT_FALSE(sim.listed(1));
      EXPECT_FALSE(sim.listed(2));
      sim.at(30).book(120.0, 121.0);
      EXPECT_TRUE(sim.exec.fills().empty());
    }
  }
}

TEST(SimulatorRequestOrder, OneEventThatReachesBothLegsTradesOne)
{
  const Order buy = limit(0, Side::BUY, 1.0, 99.0);
  const Order buyBelow = limit(0, Side::BUY, 1.0, 98.0);
  const Order stop = conditional(0, OrderType::STOP_MARKET, Side::SELL, 1.0, 99.5);
  const Order stopBelow = conditional(0, OrderType::STOP_MARKET, Side::SELL, 1.0, 95.0);
  struct Case
  {
    const char* name;
    Order one;
    Order another;
    bool onlyByABar;
  };
  const std::vector<Case> cases{{"two limits at a price", buy, buy, false},
                                {"two limits", buy, buyBelow, true},
                                {"a limit and a stop", buy, stop, false},
                                {"two stops", stop, stopBelow, true}};
  for (const auto& c : cases)
  {
    for (const auto& event : fillingEvents())
    {
      const std::string name = event.name;
      if (name != "bar" && (c.onlyByABar || !name.starts_with("trade")))
      {
        continue;
      }
      for (const bool swapped : {false, true})
      {
        SCOPED_TRACE(std::string(c.name) + ", " + name + (swapped ? ", swapped" : ""));
        Simulator sim;
        sim.exec.setQueueModel(event.model, 4);
        sim.exec.setCancelAckLatency(50, 0);
        sim.book(99.0, 101.0, 0.0);
        OCOParams pair{swapped ? c.another : c.one, swapped ? c.one : c.another};
        pair.order1.id = 1;
        pair.order2.id = 2;
        sim.exec.submitOCO(pair);
        sim.take();

        event.send(sim.at(10));
        const std::vector<OrderId> filled = idsWith(sim, OrderEventStatus::FILLED);
        ASSERT_EQ(filled.size(), 1u) << testing::PrintToString(sim.trail());
        EXPECT_EQ(sim.events.back().status, OrderEventStatus::CANCELED);
        EXPECT_EQ(sim.events[sim.events.size() - 2].status, OrderEventStatus::FILLED);
        EXPECT_EQ(idsWith(sim, OrderEventStatus::CANCELED), std::vector<OrderId>{3 - filled[0]});
        EXPECT_EQ(sim.exec.fills().size(), 1u);
        sim.take();
        sim.at(100).book(80.0, 81.0);
        EXPECT_EQ(sim.take(), Trail{});
      }
    }
  }
}

TEST(SimulatorRequestOrder, ARejectedLegLeavesTheOtherWorking)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> prepare;
    Order refused;
    std::string reason;  // empty where it depends on the latency
  };
  const auto nothing = [](Simulator&) {};
  Order reduceOnly = limit(0, Side::SELL, 1.0, 110.0);
  reduceOnly.flags.reduceOnly = 1;
  const std::vector<Case> cases{
      {"post-only through the market", nothing,
       limit(0, Side::BUY, 1.0, 105.0, TimeInForce::POST_ONLY), ""},
      {"nothing to reduce", nothing, reduceOnly, "reduce_only"},
      {"self-trade prevention", [](Simulator& s)
       {
         s.exec.setSTPMode(STPMode::CancelNewest);
         s.exec.submitOrder(limit(9, Side::BUY, 1.0, 100.5)); },
       limit(0, Side::SELL, 1.0, 100.4), "stp_cancel_newest"},
  };
  for (const auto& c : cases)
  {
    for (const bool refusesFirst : {true, false})
    {
      for (const int64_t latency : {0, 50})
      {
        SCOPED_TRACE(std::string(c.name) + (refusesFirst ? ", first leg" : ", second leg") +
                     ", latency " + std::to_string(latency));
        Simulator sim;
        sim.book(100.0, 101.0);
        c.prepare(sim);
        sim.take();
        sim.exec.setSubmitAckLatency(latency, 0);
        OCOParams pair{c.refused, limit(0, Side::BUY, 1.0, 90.0)};
        if (!refusesFirst)
        {
          std::swap(pair.order1, pair.order2);
        }
        pair.order1.id = 1;
        pair.order2.id = 2;
        sim.exec.submitOCO(pair);
        sim.at(50).book(100.0, 101.0);
        sim.at(100).book(100.0, 101.0);

        const std::string refused = refusesFirst ? "1" : "2";
        const std::string working = refusesFirst ? "2" : "1";
        const Trail refusal = without(sim.trailOf(refusesFirst ? 1 : 2), {"SUBMITTED", "ACCEPTED"});
        ASSERT_EQ(refusal.size(), 1u);
        EXPECT_TRUE(refusal[0].starts_with("REJECTED " + refused + " " + c.reason)) << refusal[0];
        EXPECT_EQ(sim.trailOf(refusesFirst ? 2 : 1),
                  (Trail{"SUBMITTED " + working, "ACCEPTED " + working}));
        sim.take();
        sim.at(200).book(80.0, 81.0);
        EXPECT_EQ(sim.trailOf(1).size() + sim.trailOf(2).size(), 1u);
        EXPECT_EQ(countOf(sim.trail(), "FILLED " + working + " 1@90 maker"), 1u);
      }
    }
  }
}

namespace
{
constexpr OrderId kTakeProfit = 10;
constexpr OrderId kStop = 11;

// A long of one lot from a market of 100/101; the entry fills on arrival.
void enterWithABracket(Simulator& sim, double takeProfit, double stop)
{
  const Quantity one = Quantity::fromDouble(1.0);
  BracketOrder bracket;
  bracket.bracketId = 3;
  bracket.symbol = SYM;
  bracket.entry = {Side::BUY, OrderType::LIMIT, Price::fromDouble(101.0), Price{}, one};
  bracket.takeProfit = {Side::SELL, OrderType::LIMIT, Price::fromDouble(takeProfit), Price{}, one};
  bracket.stop = {Side::SELL, OrderType::STOP_MARKET, Price{}, Price::fromDouble(stop), one};
  sim.exec.submitBracket(bracket);
}

// Leaves the strategy without a token.
void spendTheRateLimit(Simulator& sim)
{
  sim.exec.setRateLimitPolicy(budget(1));
  sim.exec.submitOrder(limit(500, Side::BUY, 1.0, 10.0));
  sim.take();
}
}  // namespace

TEST(SimulatorRequestOrder, TheOtherChildOfABracketGoesRightAfterTheFirst)
{
  struct Case
  {
    const char* name;
    std::function<void(Simulator&)> run;
    Trail expected;
    OrderId other;
  };
  const Trail takesProfit{"FILLED 10 1@110 maker", "CANCELED 11"};
  std::vector<Case> cases{
      {"take profit fills, the stop waits", [](Simulator& s)
       {
         enterWithABracket(s, 110.0, 90.0);
         spendTheRateLimit(s);
         s.exec.setCancelAckLatency(50, 0);
         s.at(10).book(110.0, 111.0); }, takesProfit, kStop},
      {"stop fills, the take profit rests", [](Simulator& s)
       {
         enterWithABracket(s, 110.0, 90.0);
         spendTheRateLimit(s);
         s.exec.setCancelAckLatency(50, 0);
         s.at(10).bar(90.0); },
       {"TRIGGERED 11", "FILLED 11 1@90 taker", "CANCELED 10"},
       kTakeProfit},
      {"take profit fills, a cancel of the stop is on its way", [](Simulator& s)
       {
         enterWithABracket(s, 110.0, 90.0);
         s.exec.setCancelAckLatency(50, 0);
         s.exec.cancelOrder(kStop);
         spendTheRateLimit(s);
         s.at(10).book(110.0, 111.0); }, takesProfit, kStop},
      {"take profit fills while the venue takes no cancels", [](Simulator& s)
       {
         takeDown(s, OutageType::CancelOnlyDown);
         enterWithABracket(s, 110.0, 90.0);
         spendTheRateLimit(s);
         s.at(150).book(110.0, 111.0); }, takesProfit, kStop},
      {"take profit fills on its ack, the stop is on its way", [](Simulator& s)
       {
         s.exec.setSubmitAckLatency(50, 0);
         enterWithABracket(s, 95.0, 90.0);
         s.at(50).book(100.0, 101.0);
         s.take();
         s.at(100).book(100.0, 101.0); },
       {"ACCEPTED 10", "FILLED 10 1@100 taker", "CANCELED 11"},
       kStop},
  };
  const auto replaceChild = [](Simulator& s, OrderId child, const Order& replacement)
  {
    enterWithABracket(s, 110.0, 90.0);
    s.exec.setReplaceAckLatency(5, 0);
    s.exec.replaceOrder(child, replacement);
    s.at(5).book(100.0, 101.0);
    spendTheRateLimit(s);
  };
  const Order newProfit = limit(20, Side::SELL, 1.0, 112.0);
  const Order newStop = conditional(21, OrderType::STOP_MARKET, Side::SELL, 1.0, 89.0);
  cases.push_back({"the replaced take profit fills", [=](Simulator& s)
                   {
                     replaceChild(s, kTakeProfit, newProfit);
                     s.at(10).book(112.0, 113.0); },
                   {"FILLED 20 1@112 maker", "CANCELED 11"},
                   kStop});
  cases.push_back({"the replaced stop fills", [=](Simulator& s)
                   {
                     replaceChild(s, kStop, newStop);
                     s.at(10).bar(89.0); },
                   {"TRIGGERED 21", "FILLED 21 1@89 taker", "CANCELED 10"},
                   kTakeProfit});
  cases.push_back({"take profit fills, the stop was replaced", [=](Simulator& s)
                   {
                     replaceChild(s, kStop, newStop);
                     s.at(10).book(110.0, 111.0); },
                   {"FILLED 10 1@110 maker", "CANCELED 21"},
                   newStop.id});
  cases.push_back({"stop fills, the take profit was replaced", [=](Simulator& s)
                   {
                     replaceChild(s, kTakeProfit, newProfit);
                     s.at(10).bar(90.0); },
                   {"TRIGGERED 11", "FILLED 11 1@90 taker", "CANCELED 20"},
                   newProfit.id});
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.book(100.0, 101.0);
    c.run(sim);
    EXPECT_EQ(without(sim.take(), kInFlight), c.expected);
    if (sim.exec.hasRateLimitPolicy())
    {
      EXPECT_EQ(spent(sim), 1u);
    }
    EXPECT_FALSE(sim.listed(kTakeProfit));
    EXPECT_FALSE(sim.listed(kStop));
    EXPECT_FALSE(sim.listed(c.other));
    EXPECT_DOUBLE_EQ(sim.filled(c.other), 0.0);
    expectANewOrderToLiveUnder(sim, c.other);
  }
}

TEST(SimulatorRequestOrder, AChildOfABracketNotSentYetIsCancelledToo)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  enterWithABracket(sim, 95.0, 90.0);
  EXPECT_EQ(sim.trailOf(kTakeProfit),
            (Trail{"SUBMITTED 10", "ACCEPTED 10", "FILLED 10 1@100 taker"}));
  EXPECT_EQ(sim.trailOf(kStop), Trail{"CANCELED 11"});
  EXPECT_FALSE(sim.listed(kStop));
}

// === Expiry ===

TEST(SimulatorRequestOrder, AConditionalOrderExpiresInsteadOfTriggering)
{
  for (const auto& kind : workingOrderKinds())
  {
    if (!kind.isConditional)
    {
      continue;
    }
    SCOPED_TRACE(kind.name);
    Simulator sim;
    sim.trade(100.0, 1.0, Side::SELL);
    const Order order = goodTill(kind.make(1), 100);
    sim.exec.submitOrder(order);
    sim.take();
    sim.at(99).trade(100.0, 1.0, Side::SELL);
    EXPECT_EQ(sim.take(), Trail{});

    sim.at(150).trade(order.triggerPrice.toDouble() > 100.0 ? 120.0 : 70.0, 1.0, Side::SELL);
    ASSERT_EQ(sim.events.size(), 1u);
    EXPECT_EQ(sim.events[0].timestamps.expiredAtNs.raw(), 150);
    EXPECT_EQ(sim.take(), Trail{"EXPIRED 1"});
    EXPECT_FALSE(sim.listed(1));
    EXPECT_TRUE(sim.exec.fills().empty());
  }
}

// The order is good till 5 s, and the request about it is made at 3 s.
TEST(SimulatorRequestOrder, TheEarlierOfTheDeadlineAndTheAckEndsTheOrder)
{
  constexpr int64_t kSecond = 1'000'000'000;
  struct Case
  {
    int64_t ackAt;
    int64_t firstEvent;
    bool expires;
  };
  const Case cases[] = {{8, 10, true}, {8, 8, true}, {8, 5, true}, {5, 10, false}, {5, 5, false}, {4, 10, false}};
  for (const auto& kind : workingOrderKinds())
  {
    for (const Feed event : kFeeds)
    {
      for (const auto& c : cases)
      {
        for (const OrderId newId : {0, 1, 2})  // 0 for a cancel
        {
          SCOPED_TRACE(std::string(kind.name) + ", " + nameOf(event) + " at " +
                       std::to_string(c.firstEvent) + ", ack at " + std::to_string(c.ackAt) +
                       (newId == 0 ? ", cancel" : ", replacement by " + std::to_string(newId)));
          Simulator sim;
          setLatencies(sim, 0, (c.ackAt - 3) * kSecond, (c.ackAt - 3) * kSecond);
          sim.book(100.0, 101.0);
          sim.exec.submitOrder(goodTill(kind.make(1), 5 * kSecond));
          sim.at(3 * kSecond);
          newId == 0 ? sim.exec.cancelOrder(1)
                     : sim.exec.replaceOrder(1, goodTill(kind.make(newId), 60 * kSecond));
          sim.take();

          sim.at(c.firstEvent * kSecond).feed(event, 100.0);
          const Trail acked{newId == 0 ? "CANCELED 1" : "REPLACED 1->" + std::to_string(newId)};
          const Trail expired = newId == 0 ? Trail{"EXPIRED 1"}
                                           : Trail{"EXPIRED 1", "REPLACE_REJECTED 1 unknown_order"};
          EXPECT_EQ(without(sim.take(), kInFlight), c.expires ? expired : acked);
          sim.at(20 * kSecond).feed(event, 100.0);
          EXPECT_EQ(sim.take(), Trail{});
          EXPECT_EQ(sim.listed(std::max<OrderId>(newId, 1)), !c.expires && newId != 0);
        }
      }
    }
  }
}

// The market has an event every ten nanoseconds, so an order good till 95 is
// found expired at 100. Order 8 stays behind with a later time of its own.
TEST(SimulatorRequestOrder, AnOrderThatArrivesAfterItsDeadlineDoesNotTrade)
{
  for (const bool late : {true, false})
  {
    SCOPED_TRACE(late ? "after the deadline" : "at the deadline");
    const int64_t deadline = late ? 499 : 500;
    const Trail end = late ? Trail{"EXPIRED 1"} : Trail{"FILLED 1 1@101 taker"};
    const auto crossing = [&](OrderId id)
    { return goodTill(limit(id, Side::BUY, 1.0, 102.0), deadline); };
    {
      SCOPED_TRACE("submitted then");
      Simulator sim;
      sim.at(500).book(100.0, 101.0);
      sim.exec.submitOrder(crossing(1));
      EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), end);
      EXPECT_FALSE(sim.listed(1));
    }
    {
      SCOPED_TRACE("on its way until then");
      Simulator sim;
      sim.exec.setSubmitAckLatency(400, 0);
      sim.at(100).book(100.0, 101.0);
      sim.exec.submitOrder(crossing(1));
      sim.at(900).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), end);
      EXPECT_FALSE(sim.listed(1));
    }
    {
      SCOPED_TRACE("moved into the market then");
      Simulator sim;
      sim.at(100).book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      sim.take();
      sim.at(500).exec.replaceOrder(1, crossing(1));
      EXPECT_EQ(without(sim.take(), {"REPLACED"}), end);
      EXPECT_FALSE(sim.listed(1));
    }
    {
      SCOPED_TRACE("moved into the market, acknowledged then");
      Simulator sim;
      sim.exec.setReplaceAckLatency(400, 0);
      sim.at(50).book(100.0, 101.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      sim.take();
      sim.at(100).exec.replaceOrder(1, crossing(1));
      sim.at(900).book(100.0, 101.0);
      EXPECT_EQ(without(sim.take(), {"REPLACE_SUBMITTED", "REPLACE_ACCEPTED", "REPLACED"}), end);
      EXPECT_FALSE(sim.listed(1));
    }
  }
}

TEST(SimulatorRequestOrder, ARefusedReplacementNamesTheOrderItWasAskedFor)
{
  for (const OrderId newId : {1, 9})
  {
    for (const int64_t latency : {0, 100})
    {
      SCOPED_TRACE("new id " + std::to_string(newId) + ", latency " + std::to_string(latency));
      Simulator sim;
      sim.exec.setReplaceAckLatency(latency, 0);
      sim.book(100.0, 101.0);
      sim.exec.replaceOrder(1, limit(newId, Side::BUY, 1.0, 95.0));
      sim.at(1000).book(100.0, 101.0);
      ASSERT_EQ(sim.events.size(), 1u);
      EXPECT_EQ(sim.events[0].newOrder.id, newId);
      EXPECT_EQ(sim.take(), Trail{"REPLACE_REJECTED 1 unknown_order"});
    }
  }
  SymbolRegistry registry;
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = "A";
  info.tickSize = Price::fromDouble(0.5);
  const SymbolId symbol = registry.registerSymbol(info);
  Simulator sim;
  sim.exec.setSymbolRegistry(&registry);
  sim.book(100.0, 101.0);
  Order offTick = limit(9, Side::BUY, 1.0, 95.3);
  offTick.symbol = symbol;
  sim.exec.replaceOrder(1, offTick);
  EXPECT_EQ(sim.take(), Trail{"REPLACE_REJECTED 1 price_off_tick"});
}

TEST(SimulatorRequestOrder, AnOrderExpiresAtTheTimeItWasLastGiven)
{
  const Order order = limit(1, Side::BUY, 2.0, 99.0);
  const Order moved = limit(1, Side::BUY, 2.0, 98.0);
  const Order sliced = iceberg(1, Side::BUY, 10.0, 2.0, 99.0);
  const Order stop = conditional(1, OrderType::STOP_MARKET, Side::SELL, 2.0, 90.0);
  const Order movedStop = conditional(1, OrderType::STOP_MARKET, Side::SELL, 2.0, 89.0);
  struct Case
  {
    const char* name;
    Order order;
    std::optional<Order> replacement;
    int64_t expiresAt;  // 0 for never
  };
  const std::vector<Case> cases{
      {"from the submit", goodTill(order, 95), std::nullopt, 100},
      {"from the submit of a stop", goodTill(stop, 95), std::nullopt, 100},
      {"from a replacement that keeps its place", order, goodTill(order, 95), 100},
      {"from a replacement that loses its place", order, goodTill(moved, 95), 100},
      {"from a replacement of an iceberg", sliced, goodTill(sliced, 95), 100},
      {"from a replacement of a stop", stop, goodTill(movedStop, 95), 100},
      {"moved later", goodTill(order, 95), goodTill(order, 195), 200},
      {"moved later with the price", goodTill(order, 95), goodTill(moved, 195), 200},
      {"moved later for a stop", goodTill(stop, 95), goodTill(stop, 195), 200},
      {"moved earlier", goodTill(order, 195), goodTill(order, 95), 100},
      {"moved earlier for a stop", goodTill(stop, 195), goodTill(stop, 95), 100},
      {"removed", goodTill(order, 95), order, 0},
      {"removed with the price", goodTill(order, 95), moved, 0},
      {"removed from a stop", goodTill(stop, 95), stop, 0},
  };
  std::vector<std::pair<Case, int64_t>> everyCaseUnderEveryOffset;
  for (const int64_t offset : kTimebaseOffsets)
  {
    for (const auto& c : cases)
    {
      everyCaseUnderEveryOffset.emplace_back(c, offset);
    }
  }
  for (const auto& [c, offset] : everyCaseUnderEveryOffset)
  {
    const TimebaseOffset anchored(offset);
    for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL})
    {
      for (const int64_t latency : {0, 20})
      {
        for (const OrderId newId : {1, 2})
        {
          for (const bool withAnother : {false, true})
          {
            SCOPED_TRACE(std::string(c.name) + ", offset " + std::to_string(offset) +
                         ", queue model " +
                         std::to_string(static_cast<int>(model)) + ", latency " +
                         std::to_string(latency) + ", new id " + std::to_string(newId) +
                         (withAnother ? ", with a later one" : ""));
            Simulator sim;
            sim.exec.setQueueModel(model, 4);
            sim.exec.setReplaceAckLatency(latency, 0);
            sim.depth({{100.0, 5.0}, {99.0, 5.0}, {98.0, 5.0}}, {{101.0, 5.0}});
            sim.exec.submitOrder(c.order);
            if (withAnother)
            {
              sim.exec.submitOrder(goodTill(limit(8, Side::BUY, 1.0, 97.0), 295));
            }
            OrderId id = 1;
            for (int64_t t = 10; t <= 400; t += 10)
            {
              sim.at(t).depth({{100.0, 5.0}, {99.0, 5.0}, {98.0, 5.0}}, {{101.0, 5.0}});
              if (t == 20 && c.replacement)
              {
                Order replacement = *c.replacement;
                replacement.id = id = newId;
                sim.exec.replaceOrder(1, replacement);
              }
            }

            std::vector<std::pair<OrderId, int64_t>> expired;
            for (const auto& ev : sim.events)
            {
              EXPECT_NE(ev.status, OrderEventStatus::CANCELED);
              if (ev.status == OrderEventStatus::EXPIRED)
              {
                expired.emplace_back(ev.order.id, ev.timestamps.expiredAtNs.raw());
              }
            }
            std::vector<std::pair<OrderId, int64_t>> expected;
            if (c.expiresAt != 0)
            {
              expected.emplace_back(id, c.expiresAt);
            }
            if (withAnother)
            {
              expected.emplace_back(8, 300);
            }
            EXPECT_EQ(expired, expected);
            EXPECT_EQ(sim.listed(id), c.expiresAt == 0);
          }
        }
      }
    }
  }
}

// === The order orders are handled in ===

TEST(SimulatorRequestOrder, OrdersAreHandledInTheOrderTheyWereSubmitted)
{
  constexpr OrderId kCount = 100;
  struct Case
  {
    const char* name;
    std::function<Order(OrderId)> make;
    std::function<void(Simulator&)> sweep;
    OrderEventStatus outcome;
  };
  // Prices go up and down with the id, so they do not give the order away.
  const auto offset = [](OrderId id)
  { return static_cast<double>(id * 37 % 20); };
  const std::vector<Case> cases{
      {"cancel all of limits", [&](OrderId id)
       { return limit(id, Side::BUY, 1.0, 60.0 + offset(id)); }, [](Simulator& s)
       { s.exec.cancelAllOrders(SYM); }, OrderEventStatus::CANCELED},
      {"cancel all of stops", [&](OrderId id)
       { return conditional(id, OrderType::STOP_MARKET, Side::SELL, 1.0, 60.0 + offset(id)); }, [](Simulator& s)
       { s.exec.cancelAllOrders(SYM); }, OrderEventStatus::CANCELED},
      {"fills by a book", [&](OrderId id)
       { return limit(id, Side::BUY, 1.0, 60.0 + offset(id)); }, [](Simulator& s)
       { s.depth({{50.0, 1000.0}}, {{51.0, 1000.0}}); }, OrderEventStatus::FILLED},
      {"triggers", [&](OrderId id)
       { return conditional(id, OrderType::STOP_MARKET, Side::SELL, 1.0, 60.0 + offset(id)); }, [](Simulator& s)
       { s.trade(50.0, 1.0, Side::SELL); }, OrderEventStatus::TRIGGERED},
      {"expiry", [&](OrderId id)
       { return goodTill(limit(id, Side::BUY, 1.0, 60.0 + offset(id)), 10); }, [](Simulator& s)
       { s.at(20).book(100.0, 101.0); }, OrderEventStatus::EXPIRED},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Simulator sim;
    sim.book(100.0, 101.0);
    for (OrderId id = 1; id <= kCount; ++id)
    {
      sim.exec.submitOrder(c.make(id));
    }
    std::vector<OrderId> remaining;
    for (OrderId id = 1; id <= kCount; ++id)
    {
      if (id % 3 == 2)
      {
        sim.exec.cancelOrder(id);
      }
      else
      {
        remaining.push_back(id);
      }
    }
    sim.take();
    c.sweep(sim);
    EXPECT_EQ(idsWith(sim, c.outcome), remaining);
  }
}

TEST(SimulatorRequestOrder, CancelAllReportsRestingThenConditionalThenUnacknowledgedOrders)
{
  for (const int64_t cancelLatency : {0, 10})
  {
    SCOPED_TRACE(cancelLatency);
    Simulator sim;
    sim.exec.setCancelAckLatency(cancelLatency, 0);
    sim.book(100.0, 101.0);
    sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
    sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 97.0));
    sim.exec.submitOrder(trailing(3, Side::SELL, 1.0, 20.0));
    sim.exec.submitOrder(iceberg(4, Side::BUY, 10.0, 2.0, 98.0));
    sim.exec.setSubmitAckLatency(100, 0);
    sim.exec.submitOrder(limit(5, Side::BUY, 1.0, 96.0));
    sim.exec.submitOrder(conditional(6, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
    sim.take();

    sim.exec.cancelAllOrders(SYM);
    const std::string first = cancelLatency == 0 ? "CANCELED " : "PENDING_CANCEL ";
    EXPECT_EQ(sim.take(), (Trail{first + "2", first + "4", first + "1", first + "3",
                                 "PENDING_CANCEL 5", "PENDING_CANCEL 6"}));
  }
}

namespace
{
// A stop and a limit work while an outage that takes cancels but no submits
// holds two more limits.
void holdTwoSubmits(Simulator& sim)
{
  sim.exec.setVenueAvailability(&sim.venue);
  sim.venue.scheduleOutageEx(1000, 500, OutageType::SubmitOnlyDown, OnOutage::HOLD);
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 97.0));
  sim.at(1100).exec.submitOrder(limit(3, Side::BUY, 1.0, 96.0));
  sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 95.0));
  sim.take();
}
}  // namespace

TEST(SimulatorRequestOrder, CancelAllReachesTheOrdersAnOutageHoldsWhenTheyAreSent)
{
  Simulator sim;
  holdTwoSubmits(sim);
  sim.exec.cancelAllOrders(SYM);
  EXPECT_EQ(sim.take(), (Trail{"CANCELED 2", "CANCELED 1"}));

  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "SUBMITTED 4", "ACCEPTED 4",
                               "CANCELED 3", "CANCELED 4"}));
}

// === Orders held for the open of the next bar ===

TEST(SimulatorRequestOrder, CancelAllReportsTheOrdersHeldForTheOpenFirst)
{
  Simulator sim;
  sim.book(100.0, 101.0);
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 97.0));
  sim.exec.setSubmitAckLatency(100, 0);
  sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 96.0));
  sim.inBarCallback(
      [&]
      {
        sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 95.0));
        sim.exec.submitOrder(conditional(5, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
      });
  sim.take();
  sim.exec.cancelAllOrders(SYM);
  EXPECT_EQ(sim.take(),
            (Trail{"CANCELED 4", "CANCELED 5", "CANCELED 2", "CANCELED 1", "PENDING_CANCEL 3"}));
}

TEST(SimulatorRequestOrder, TheOpenOfASymbolSendsTheOrdersOfThatSymbolOnly)
{
  constexpr SymbolId kAnother = 2;
  const Price open = Price::fromDouble(100.0);
  for (const SymbolId firstBar : {SYM, kAnother})
  {
    SCOPED_TRACE("the first bar is of symbol " + std::to_string(firstBar));
    Simulator sim;
    sim.inBarCallback(
        [&]
        {
          for (OrderId id = 1; id <= 4; ++id)
          {
            Order order = limit(id, Side::BUY, 1.0, 80.0);
            order.symbol = id % 2 == 1 ? SYM : kAnother;
            sim.exec.submitOrder(order);
          }
        });
    const Trail ofFirst{"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 3", "ACCEPTED 3"};
    const Trail ofAnother{"SUBMITTED 2", "ACCEPTED 2", "SUBMITTED 4", "ACCEPTED 4"};
    sim.at(10).exec.onBar(firstBar, open, open, open, open);
    EXPECT_EQ(sim.take(), firstBar == SYM ? ofFirst : ofAnother);
    EXPECT_EQ(sim.exec.heldOrderCount(), 2u);
    sim.at(20).exec.onBar(firstBar == SYM ? kAnother : SYM, open, open, open, open);
    EXPECT_EQ(sim.take(), firstBar == SYM ? ofAnother : ofFirst);
    EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
  }
}

TEST(SimulatorRequestOrder, AnOrderHeldForTheOpenCanBeChangedUntilItIsSent)
{
  using Change = std::function<void(SimulatedExecutor&)>;
  const Change cancel = [](SimulatedExecutor& e)
  {
    e.cancelOrder(2);
    e.cancelOrder(4);
  };
  const Change cancelAll = [](SimulatedExecutor& e)
  { e.cancelAllOrders(SYM); };
  struct Case
  {
    const char* name;
    OrderEventStatus event;  // of order 1, the first one the open sends
    Change change;
    Trail expected;
  };
  // Orders 2 and 4 would trade at the open, 1 only where it has to fill.
  const std::vector<Case> cases{
      {"cancel", OrderEventStatus::SUBMITTED, cancel, {"SUBMITTED 1", "CANCELED 2", "CANCELED 4", "ACCEPTED 1", "SUBMITTED 3", "ACCEPTED 3"}},
      {"cancel", OrderEventStatus::ACCEPTED, cancel, {"SUBMITTED 1", "ACCEPTED 1", "CANCELED 2", "CANCELED 4", "SUBMITTED 3", "ACCEPTED 3"}},
      {"cancel", OrderEventStatus::FILLED, cancel, {"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@100 taker", "CANCELED 2", "CANCELED 4", "SUBMITTED 3", "ACCEPTED 3"}},
      {"cancel all", OrderEventStatus::SUBMITTED, cancelAll, {"SUBMITTED 1", "CANCELED 2", "CANCELED 3", "CANCELED 4", "ACCEPTED 1", "CANCELED 1"}},
      {"cancel all", OrderEventStatus::ACCEPTED, cancelAll, {"SUBMITTED 1", "ACCEPTED 1", "CANCELED 2", "CANCELED 3", "CANCELED 4", "CANCELED 1"}},
      {"cancel all", OrderEventStatus::FILLED, cancelAll, {"SUBMITTED 1", "ACCEPTED 1", "FILLED 1 1@100 taker", "CANCELED 2", "CANCELED 3", "CANCELED 4"}},
  };
  for (const auto& c : cases)
  {
    for (const int64_t cancelLatency : {0, 50})
    {
      SCOPED_TRACE(std::string(c.name) + " from " + nameOf(c.event) + ", cancel latency " +
                   std::to_string(cancelLatency));
      Simulator sim;
      sim.exec.setCancelAckLatency(cancelLatency, 0);
      sim.book(100.0, 101.0);
      const double price = c.event == OrderEventStatus::FILLED ? 102.0 : 80.0;
      sim.inBarCallback(
          [&]
          {
            sim.exec.submitOrder(limit(1, Side::BUY, 1.0, price));
            sim.exec.submitOrder(market(2, Side::BUY, 1.0));
            sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 80.0));
            sim.exec.submitOrder(limit(4, Side::SELL, 1.0, 95.0));
          });
      ASSERT_EQ(sim.take(), Trail{});
      sim.strategy = [&](const OrderEvent& ev)
      {
        if (ev.order.id == 1 && ev.status == c.event)
        {
          c.change(sim.exec);
        }
      };
      sim.at(10).flatBar(100.0);
      sim.at(100).flatBar(100.0);
      EXPECT_EQ(without(sim.take(), kInFlight), c.expected);
      EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
    }
  }
}

TEST(SimulatorRequestOrder, AnOrderHeldForTheOpenIsSentAsItWasReplaced)
{
  for (const bool fromTheOpen : {true, false})
  {
    for (const OrderId newId : {3, 9})
    {
      SCOPED_TRACE(std::string(fromTheOpen ? "from the callback of the order before it"
                                           : "in the bar that held it") +
                   ", new id " + std::to_string(newId));
      Simulator sim;
      sim.book(100.0, 101.0);
      const Order replacement = limit(newId, Side::BUY, 2.0, 80.0);
      sim.strategy = [&](const OrderEvent& ev)
      {
        if (fromTheOpen && ev.order.id == 1 && ev.status == OrderEventStatus::SUBMITTED)
        {
          sim.exec.replaceOrder(3, replacement);
        }
      };
      sim.inBarCallback(
          [&]
          {
            sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 81.0));
            sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 82.0));
            sim.exec.submitOrder(market(3, Side::BUY, 1.0));
            sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 83.0));
            if (!fromTheOpen)
            {
              sim.exec.replaceOrder(3, replacement);
            }
          });
      sim.at(10).flatBar(100.0);
      std::vector<OrderId> sent = idsWith(sim, OrderEventStatus::SUBMITTED);
      std::sort(sent.begin(), sent.end());
      EXPECT_EQ(sent, (newId == 3 ? std::vector<OrderId>{1, 2, 3, 4}
                                  : std::vector<OrderId>{1, 2, 4, 9}));
      EXPECT_EQ(sim.exec.heldOrderCount(), 0u);
      EXPECT_TRUE(sim.exec.fills().empty());
      EXPECT_DOUBLE_EQ(sim.left(newId), 2.0);
      EXPECT_EQ(sim.listed(3), newId == 3);

      sim.at(20).book(70.0, 71.0);
      EXPECT_DOUBLE_EQ(sim.filled(newId), 2.0);
    }
  }
}

// === Self-trade prevention ===

TEST(SimulatorRequestOrder, SelfTradePreventionLooksAtEveryOrderTheNewOneWouldTradeWith)
{
  struct Case
  {
    const char* name;
    STPMode mode;
    Order incoming;
    Trail expected;
    std::map<OrderId, double> left;  // of every order still live
  };
  // Resting: 1 buys two at 100, 2 two at 99, 3 four at 98.
  const std::vector<Case> cases{
      {"cancel oldest", STPMode::CancelOldest, limit(4, Side::SELL, 8.0, 99.0), {"CANCELED 1", "CANCELED 2", "ACCEPTED 4"}, {{3, 4.0}, {4, 8.0}}},
      {"cancel oldest, all", STPMode::CancelOldest, limit(4, Side::SELL, 8.0, 98.0), {"CANCELED 1", "CANCELED 2", "CANCELED 3", "ACCEPTED 4"}, {{4, 8.0}}},
      {"decrement, the new one ends", STPMode::Decrement, limit(4, Side::SELL, 5.0, 98.0), {"CANCELED 1", "CANCELED 2", "REJECTED 4 stp_decrement_newest"}, {{3, 3.0}}},
      {"decrement, the new one goes on", STPMode::Decrement, limit(4, Side::SELL, 10.0, 98.0), {"CANCELED 1", "CANCELED 2", "CANCELED 3", "ACCEPTED 4"}, {{4, 2.0}}},
      {"decrement, up to its limit", STPMode::Decrement, limit(4, Side::SELL, 5.0, 99.0), {"CANCELED 1", "CANCELED 2", "ACCEPTED 4"}, {{3, 4.0}, {4, 1.0}}},
  };
  for (const auto& c : cases)
  {
    for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB})
    {
      SCOPED_TRACE(std::string(c.name) + ", queue model " + std::to_string(static_cast<int>(model)));
      Simulator sim;
      sim.exec.setQueueModel(model, 1);
      sim.exec.setSTPMode(c.mode);
      sim.book(90.0, 110.0);
      sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 100.0));
      sim.exec.submitOrder(limit(2, Side::BUY, 2.0, 99.0));
      sim.exec.submitOrder(limit(3, Side::BUY, 4.0, 98.0));
      sim.take();

      sim.exec.submitOrder(c.incoming);
      EXPECT_EQ(without(sim.take(), {"SUBMITTED"}), c.expected);
      for (OrderId id = 1; id <= 4; ++id)
      {
        const auto live = c.left.find(id);
        EXPECT_EQ(sim.listed(id), live != c.left.end()) << "order " << id;
        EXPECT_DOUBLE_EQ(sim.left(id), live != c.left.end() ? live->second : 0.0)
            << "order " << id;
      }
      EXPECT_TRUE(sim.exec.fills().empty());
    }
  }
}

TEST(SimulatorRequestOrder, DecrementTakesTheBestPriceFirst)
{
  Simulator sim;
  sim.exec.setSTPMode(STPMode::Decrement);
  sim.book(90.0, 110.0);
  sim.exec.submitOrder(limit(1, Side::BUY, 4.0, 98.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 2.0, 100.0));
  sim.take();
  sim.exec.submitOrder(limit(3, Side::SELL, 3.0, 98.0));
  EXPECT_EQ(without(sim.take(), {"SUBMITTED"}),
            (Trail{"CANCELED 2", "REJECTED 3 stp_decrement_newest"}));
  EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
}

// The new order is still being submitted while the resting one is reported
// cancelled, and a request about it counts all the same.
TEST(SimulatorRequestOrder, TheNewOrderCanBeChangedFromTheEndOfTheOneItRemoves)
{
  struct Case
  {
    const char* name;
    std::function<void(SimulatedExecutor&)> change;
    std::string answer;
  };
  const std::vector<Case> cases{
      {"cancel", [](SimulatedExecutor& e)
       { e.cancelOrder(4); }, "CANCELED 4"},
      {"cancel all", [](SimulatedExecutor& e)
       { e.cancelAllOrders(SYM); }, "CANCELED 4"},
      {"replace", [](SimulatedExecutor& e)
       { e.replaceOrder(4, limit(4, Side::SELL, 3.0, 108.0)); }, "REPLACED 4->4"},
  };
  for (const auto& c : cases)
  {
    for (const STPMode mode : {STPMode::CancelOldest, STPMode::Decrement})
    {
      for (const int64_t latency : {0, 50})
      {
        SCOPED_TRACE(std::string(c.name) + ", mode " + std::to_string(static_cast<int>(mode)) +
                     ", submit latency " + std::to_string(latency));
        Simulator sim;
        sim.exec.setSTPMode(mode);
        sim.book(90.0, 110.0);
        sim.exec.submitOrder(limit(1, Side::BUY, 2.0, 100.0));
        sim.exec.submitOrder(limit(2, Side::BUY, 2.0, 99.0));
        sim.exec.setSubmitAckLatency(latency, 0);
        sim.strategy = [&](const OrderEvent& ev)
        {
          if (ev.order.id == 1 && ev.status == OrderEventStatus::CANCELED)
          {
            c.change(sim.exec);
          }
        };
        sim.exec.submitOrder(limit(4, Side::SELL, 8.0, 99.0));
        sim.at(50).book(90.0, 110.0);
        sim.at(100).book(90.0, 110.0);

        EXPECT_EQ(without(sim.trailOf(1), kInFlight),
                  (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
        EXPECT_EQ(without(sim.trailOf(2), kInFlight),
                  (Trail{"SUBMITTED 2", "ACCEPTED 2", "CANCELED 2"}));
        EXPECT_EQ(without(sim.trailOf(4), kInFlight),
                  (Trail{"SUBMITTED 4", "ACCEPTED 4", c.answer}));
        EXPECT_DOUBLE_EQ(sim.left(4), c.answer == "CANCELED 4" ? 0.0 : 3.0);
        EXPECT_TRUE(sim.exec.fills().empty());
      }
    }
  }
}

// === Fills counted before a callback changed the order ===

TEST(SimulatorRequestOrder, AnOrderAFillCallbackMovedOrCancelledGetsNoFillAtItsOldPrice)
{
  struct Case
  {
    const char* name;
    std::function<void(SimulatedExecutor&, OrderId)> change;
    std::string answer;  // followed by the id
    OrderId idAfter;     // 0 when the order keeps its own, or is gone
    bool survives;
  };
  const std::vector<Case> cases{
      {"cancel", [](SimulatedExecutor& e, OrderId id)
       { e.cancelOrder(id); }, "CANCELED ", 0, false},
      {"move", [](SimulatedExecutor& e, OrderId id)
       { e.replaceOrder(id, limit(id, Side::BUY, 1.0, 80.0)); }, "REPLACED ", 0, true},
      {"move under another id", [](SimulatedExecutor& e, OrderId id)
       { e.replaceOrder(id, limit(9, Side::BUY, 1.0, 80.0)); }, "REPLACED ", 9, true},
      {"other side, same price", [](SimulatedExecutor& e, OrderId id)
       { e.replaceOrder(id, limit(id, Side::SELL, 1.0, 99.0)); }, "REPLACED ", 0, true},
      {"other side, same price, under another id", [](SimulatedExecutor& e, OrderId id)
       { e.replaceOrder(id, limit(9, Side::SELL, 1.0, 99.0)); }, "REPLACED ", 9, true},
  };
  struct Event
  {
    const char* name;
    QueueModel model;
    std::function<void(Simulator&)> send;
  };
  const auto trade = [](Simulator& s)
  { s.trade(99.0, 100.0, Side::SELL); };
  const std::vector<Event> events{
      {"trade, top of book queue", QueueModel::TOB, trade},
      {"trade, full queue", QueueModel::FULL, trade},
      {"trade, pro rata", QueueModel::PRO_RATA, trade},
      {"trade, pro rata with fifo", QueueModel::PRO_RATA_WITH_FIFO, trade},
      {"book, no queue", QueueModel::NONE, [](Simulator& s)
       { s.book(90.0, 91.0); }},
  };
  for (const auto& event : events)
  {
    for (const auto& c : cases)
    {
      SCOPED_TRACE(std::string(event.name) + ", " + c.name);
      Simulator sim;
      restAt99(sim, event.model);
      sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 99.0));
      sim.book(98.0, 101.0);  // a sell at 99 crosses nothing
      sim.take();
      OrderId other = 0;
      sim.strategy = [&](const OrderEvent& ev)
      {
        if (ev.status == OrderEventStatus::FILLED && other == 0)
        {
          other = ev.order.id == 1 ? 2 : 1;
          c.change(sim.exec, other);
        }
      };
      event.send(sim.at(10));
      ASSERT_NE(other, 0u);
      const OrderId after = c.idAfter == 0 ? other : c.idAfter;
      const std::string id = std::to_string(other);
      EXPECT_EQ(sim.trailOf(other),
                Trail{c.answer + id + (c.survives ? "->" + std::to_string(after) : "")});
      ASSERT_EQ(sim.exec.fills().size(), 1u);
      EXPECT_EQ(sim.exec.fills()[0].orderId, 3 - other);
      EXPECT_EQ(sim.listed(after), c.survives);
      EXPECT_DOUBLE_EQ(sim.left(after), c.survives ? 1.0 : 0.0);
    }
  }
}

// Blocks of seven orders, of which the event reaches the second, fourth, fifth
// and sixth. The callback of each second one takes away its neighbours and
// the fifth, which is next to the fourth, the next to be handled.
TEST(SimulatorRequestOrder, AFillCallbackThatRemovesNeighboursSkipsNoOrder)
{
  constexpr OrderId kBlock = 7;
  constexpr OrderId kOrders = 20 * kBlock;
  constexpr OrderId kOtherIds = 1000;
  const auto placeOf = [](OrderId id)
  { return (id - 1) % kBlock + 1; };

  struct Event
  {
    std::string name;
    QueueModel model;
    std::function<Order(OrderId, bool reached)> make;
    std::function<void(Simulator&)> send;
  };
  const auto buy = [](OrderId id, bool reached)
  { return limit(id, Side::BUY, 1.0, reached ? 99.0 : 50.0); };
  const auto stop = [](OrderId id, bool reached)
  { return conditional(id, OrderType::STOP_MARKET, Side::SELL, 1.0, reached ? 95.0 : 50.0); };
  std::vector<Event> events{{"stops, trade", QueueModel::NONE, stop, [](Simulator& s)
                             { s.trade(94.0, 1.0, Side::SELL); }},
                            {"stops, bar", QueueModel::NONE, stop, [](Simulator& s)
                             { s.bar(94.0); }},
                            {"limits, trade, top of book queue", QueueModel::TOB, buy, [](Simulator& s)
                             { s.trade(99.0, 1000.0, Side::SELL); }},
                            {"limits, trade, full queue", QueueModel::FULL, buy, [](Simulator& s)
                             { s.trade(99.0, 1000.0, Side::SELL); }}};
  for (const auto& event : fillingEvents())
  {
    if (event.model == QueueModel::NONE)
    {
      events.push_back({std::string("limits, ") + event.name, event.model, buy, event.send});
    }
  }

  struct Change
  {
    const char* name;
    OrderEventStatus answer;
    OrderId idShift;
  };
  constexpr Change changes[] = {{"cancel", OrderEventStatus::CANCELED, 0},
                                {"replace", OrderEventStatus::REPLACED, 0},
                                {"replace under another id", OrderEventStatus::REPLACED, kOtherIds}};
  for (const auto& event : events)
  {
    for (const auto& change : changes)
    {
      SCOPED_TRACE(event.name + ", " + change.name);
      Simulator sim;
      sim.exec.setQueueModel(event.model, 4);
      sim.depth({{99.0, 0.0}, {50.0, 0.0}}, {{101.0, 1000.0}});
      std::vector<OrderId> filled;
      std::vector<OrderId> changed;
      for (OrderId id = 1; id <= kOrders; ++id)
      {
        const OrderId place = placeOf(id);
        sim.exec.submitOrder(event.make(id, place == 2 || (place >= 4 && place <= 6)));
        if (place == 2 || place == 4 || place == 6)
        {
          filled.push_back(id);
        }
        else if (place != 7)
        {
          changed.push_back(id);
        }
      }
      sim.take();

      sim.strategy = [&](const OrderEvent& ev)
      {
        if (ev.status != OrderEventStatus::FILLED || placeOf(ev.order.id) != 2)
        {
          return;
        }
        for (const OrderId id : {ev.order.id - 1, ev.order.id + 1, ev.order.id + 3})
        {
          if (change.answer == OrderEventStatus::CANCELED)
          {
            sim.exec.cancelOrder(id);
          }
          else
          {
            Order away = event.make(id + change.idShift, false);
            away.quantity = Quantity::fromDouble(2.0);
            sim.exec.replaceOrder(id, away);
          }
        }
      };
      event.send(sim.at(10));

      EXPECT_EQ(idsWith(sim, OrderEventStatus::FILLED), filled);
      EXPECT_EQ(idsWith(sim, change.answer), changed);
      EXPECT_EQ(sim.exec.fills().size(), filled.size());
      for (OrderId id = 1; id <= kOrders; ++id)
      {
        const bool leaves = placeOf(id) != 7;
        const bool sameId = change.answer == OrderEventStatus::REPLACED && change.idShift == 0;
        const bool moves = std::binary_search(changed.begin(), changed.end(), id);
        EXPECT_EQ(sim.listed(id), !leaves || (moves && sameId)) << "order " << id;
        EXPECT_EQ(sim.listed(id + kOtherIds), moves && change.idShift != 0) << "order " << id;
      }
    }
  }
}

// === Callbacks that do anything ===

namespace
{
struct StressSetup
{
  const char* name;
  QueueModel model;
  int64_t submitLatency;
  int64_t cancelLatency;
  int64_t replaceLatency;
  STPMode stp;
};

constexpr StressSetup kStressSetups[] = {
    {"no latency, no queue", QueueModel::NONE, 0, 0, 0, STPMode::None},
    {"no latency, top of book queue", QueueModel::TOB, 0, 0, 0, STPMode::None},
    {"no latency, full queue, self-trade prevention", QueueModel::FULL, 0, 0, 0,
     STPMode::CancelOldest},
    {"latency, no queue", QueueModel::NONE, 30, 20, 40, STPMode::None},
    {"latency, top of book queue, self-trade prevention", QueueModel::TOB, 7, 25, 15,
     STPMode::CancelOldest},
};

// A strategy that submits, cancels, replaces and cancels all from the events
// of a hundred and more orders in a random market, and a record of what each
// order has left to trade, kept from the events alone.
class StressRun
{
 public:
  StressRun(const StressSetup& setup, uint64_t seed) : _setup(setup), _random(seed)
  {
    _sim.exec.setQueueModel(setup.model, 5);
    _sim.exec.setSTPMode(setup.stp);
    setLatencies(_sim, setup.submitLatency, setup.cancelLatency, setup.replaceLatency);
    _sim.strategy = [this](const OrderEvent& ev)
    { onEvent(ev); };
  }

  void run(int steps)
  {
    move();
    for (int step = 0; step < steps && !testing::Test::HasFailure(); ++step)
    {
      _sim.at(_sim.clock.nowNs().raw() + static_cast<int64_t>(pick(10)));
      _acts = 20;
      while (liveCount() < 120)
      {
        submit();
      }
      _mostLive = std::max(_mostLive, liveCount());
      act();
      move();
      checkBetweenEvents();
    }
    // Lets every request that travels arrive, with the strategy silent.
    _acts = 0;
    for (int i = 0; i < 3; ++i)
    {
      _sim.at(_sim.clock.nowNs().raw() + 1000);
      _sim.trade(100.0, 1.0, Side::SELL);
      checkBetweenEvents();
    }
    for (const auto& [id, order] : _orders)
    {
      EXPECT_FALSE(order.change.has_value()) << "no answer to the replacement of order " << id;
    }
  }

  const Trail& trail() const { return _trail; }
  size_t mostLive() const { return _mostLive; }
  size_t endedWith(OrderEventStatus status) const
  {
    const auto it = _endings.find(status);
    return it == _endings.end() ? 0 : it->second;
  }

 private:
  struct Change
  {
    int64_t quantity;
    OrderId newId;
    int64_t filledSince{0};
  };
  struct Tracked
  {
    Order request;
    int64_t left{0};
    bool sent{false};
    bool ended{false};
    std::optional<Change> change{};
  };

  uint64_t pick(uint64_t n) { return _random() % n; }
  double pickPrice(double middle, uint64_t reach)
  {
    return middle - static_cast<double>(reach) + static_cast<double>(pick(2 * reach + 1));
  }

  size_t liveCount() const { return _live.size(); }
  OrderId pickLive()
  {
    auto it = _live.begin();
    std::advance(it, static_cast<std::ptrdiff_t>(pick(_live.size())));
    return *it;
  }

  Order randomOrder(OrderId id)
  {
    const Side side = pick(2) ? Side::BUY : Side::SELL;
    const double away = side == Side::BUY ? -1.0 : 1.0;
    const double qty = 1.0 + static_cast<double>(pick(9));
    Order order;
    switch (pick(10))
    {
      case 0:
        order = iceberg(id, side, qty + 4.0, 2.0, _middle + away * 3.0);
        break;
      case 1:
        order = conditional(id, OrderType::STOP_MARKET, side, qty, _middle - away * 6.0);
        break;
      case 2:
        order = conditional(id, OrderType::STOP_LIMIT, side, qty, _middle - away * 5.0,
                            _middle - away * 4.0);
        break;
      case 3:
        order = conditional(id, OrderType::TAKE_PROFIT_MARKET, side, qty, _middle + away * 6.0);
        break;
      case 4:
        order = trailing(id, side, qty, 4.0);
        break;
      case 5:
        return limit(id, side, qty, pickPrice(_middle, 4), TimeInForce::POST_ONLY);
      case 6:
        return limit(id, side, qty, pickPrice(_middle, 3), TimeInForce::IOC);
      default:
        order = limit(id, side, qty, pickPrice(_middle + away * 4.0, 5));
        break;
    }
    return pick(4) == 0 ? goodTill(order, _sim.clock.nowNs().raw() + 20 +
                                              static_cast<int64_t>(pick(400)))
                        : order;
  }

  Order track(const Order& order)
  {
    _orders[order.id] = Tracked{order, order.quantity.raw()};
    _live.insert(order.id);
    return order;
  }

  void submit()
  {
    if (pick(8) == 0)
    {
      const OrderId id = _nextId;
      _nextId += 2;
      const OCOParams pair{track(limit(id, Side::BUY, 2.0, _middle - 3.0)),
                           track(limit(id + 1, Side::SELL, 2.0, _middle + 3.0))};
      _sim.exec.submitOCO(pair);
      return;
    }
    const OrderId id = _nextId++;
    _sim.exec.submitOrder(track(randomOrder(id)));
  }

  void replace(OrderId id)
  {
    Tracked& order = _orders.at(id);
    if (order.change)
    {
      return;
    }
    Order replacement = order.request;
    replacement.id = pick(3) == 0 ? _nextId++ : id;
    replacement.quantity = Quantity::fromDouble(1.0 + static_cast<double>(pick(12)));
    if (order.request.type == OrderType::LIMIT || order.request.type == OrderType::ICEBERG)
    {
      replacement.price = Price::fromDouble(pickPrice(_middle, 6));
    }
    order.change = Change{replacement.quantity.raw(), replacement.id};
    order.request = replacement;
    _sim.exec.replaceOrder(id, replacement);
  }

  void cancelAll()
  {
    if (_setup.cancelLatency == 0 && _setup.submitLatency == 0)
    {
      std::copy_if(_live.begin(), _live.end(), std::back_inserter(_cancelled),
                   [this](OrderId id)
                   { return _orders.at(id).sent; });
    }
    _sim.exec.cancelAllOrders(SYM);
  }

  void act()
  {
    if (_live.empty())
    {
      submit();
      return;
    }
    switch (pick(40))
    {
      case 0:
        cancelAll();
        break;
      default:
        switch (pick(3))
        {
          case 0:
            submit();
            break;
          case 1:
            _sim.exec.cancelOrder(pickLive());
            break;
          default:
            replace(pickLive());
            break;
        }
    }
  }

  void move()
  {
    _middle = std::clamp(pickPrice(_middle, 2), 60.0, 140.0);
    const double size = 1.0 + static_cast<double>(pick(20));
    switch (pick(4))
    {
      case 0:
        _sim.depth({{_middle - 1.0, size}, {_middle - 2.0, 3.0}, {_middle - 30.0, 1e4}},
                   {{_middle + 1.0, size}, {_middle + 2.0, 3.0}, {_middle + 30.0, 1e4}});
        break;
      case 1:
        _sim.topOfBook(_middle - 1.0, _middle + 1.0, 1e4, 1e4);
        break;
      case 2:
        _sim.trade(_middle, size, pick(2) ? Side::BUY : Side::SELL);
        break;
      default:
        _sim.bar(_middle);
        break;
    }
  }

  void end(OrderId id, OrderEventStatus status)
  {
    Tracked& order = _orders.at(id);
    EXPECT_FALSE(order.ended) << "a second end of order " << id;
    order.ended = true;
    _live.erase(id);
    ++_endings[status];
    EXPECT_FALSE(_sim.listed(id)) << "order " << id << " is listed after its end";
  }

  void onEvent(const OrderEvent& ev)
  {
    _trail.push_back(describe(ev));
    const OrderId id = ev.order.id;
    if (ev.status == OrderEventStatus::REPLACE_REJECTED)
    {
      for (auto& [oldId, order] : _orders)
      {
        if (order.change && (oldId == id || order.change->newId == id))
        {
          order.change.reset();
        }
      }
      return;
    }
    const auto found = _orders.find(id);
    ASSERT_NE(found, _orders.end()) << _trail.back() << " is about an order nobody sent";
    Tracked& order = found->second;
    if (ev.status == OrderEventStatus::REJECTED && !isTerminal(ev))
    {
      EXPECT_TRUE(order.ended) << _trail.back() << " before the fill";
      return;
    }
    ASSERT_FALSE(order.ended) << _trail.back() << " after the end of the order";
    order.sent = true;

    switch (ev.status)
    {
      case OrderEventStatus::PARTIALLY_FILLED:
      case OrderEventStatus::FILLED:
        order.left -= ev.fillQty.raw();
        if (order.change)
        {
          order.change->filledSince += ev.fillQty.raw();
        }
        if (ev.status == OrderEventStatus::FILLED)
        {
          EXPECT_EQ(order.left, 0) << _trail.back();
        }
        else
        {
          EXPECT_GT(order.left, 0) << _trail.back();
        }
        break;
      case OrderEventStatus::REPLACED:
      {
        ASSERT_TRUE(order.change.has_value()) << _trail.back() << " that nobody asked for";
        const Change change = *order.change;
        ASSERT_EQ(ev.newOrder.id, change.newId);
        order.change.reset();
        order.left = std::max<int64_t>(0, change.quantity - change.filledSince);
        if (change.newId != id)
        {
          const Order request = order.request;
          const int64_t left = order.left;
          end(id, ev.status);
          track(request);
          _orders.at(change.newId).left = left;
        }
        break;
      }
      default:
        break;
    }
    if (isTerminal(ev))
    {
      // What waited for a cancelled order is dropped, a filled one answers.
      if (ev.status != OrderEventStatus::FILLED)
      {
        order.change.reset();
      }
      end(id, ev.status);
    }

    if (_acts > 0 && pick(3) == 0)
    {
      --_acts;
      act();
    }
  }

  void checkBetweenEvents()
  {
    for (const OrderId id : _cancelled)
    {
      EXPECT_TRUE(_orders.at(id).ended) << "cancel-all skipped order " << id;
    }
    _cancelled.clear();
    for (const OrderId id : _live)
    {
      const Tracked& order = _orders.at(id);
      EXPECT_TRUE(_sim.listed(id)) << "order " << id << " is lost";
      if (const Order* now = _sim.exec.findOrder(id))
      {
        EXPECT_EQ((now->quantity - now->filledQuantity).raw(), order.left) << "order " << id;
      }
    }
  }

  const StressSetup _setup;
  std::mt19937_64 _random;
  Simulator _sim;
  std::map<OrderId, Tracked> _orders;
  std::set<OrderId> _live;
  std::vector<OrderId> _cancelled;
  std::map<OrderEventStatus, size_t> _endings;
  Trail _trail;
  OrderId _nextId{1};
  double _middle{100.0};
  size_t _mostLive{0};
  int _acts{0};  // what the callbacks may still do before the next step
};
}  // namespace

TEST(SimulatorRequestOrder, CallbacksMayDoAnythingToAnyOrder)
{
  for (const auto& setup : kStressSetups)
  {
    for (const uint64_t seed : {1, 2})
    {
      SCOPED_TRACE(std::string(setup.name) + ", seed " + std::to_string(seed));
      StressRun run(setup, seed);
      run.run(350);
      ASSERT_FALSE(HasFailure());
      EXPECT_GE(run.mostLive(), 120u);
      for (const auto status : {OrderEventStatus::FILLED, OrderEventStatus::CANCELED,
                                OrderEventStatus::EXPIRED, OrderEventStatus::REPLACED})
      {
        EXPECT_GT(run.endedWith(status), 10u) << nameOf(status);
      }

      StressRun again(setup, seed);
      again.run(350);
      EXPECT_EQ(again.trail(), run.trail());
    }
  }
}

// Another market moves while the fills of the first are reported.
TEST(SimulatorRequestOrder, AnEventOfAnotherSymbolFromAFillLosesNoFill)
{
  constexpr SymbolId kOther = 2;
  for (const auto [here, there] : {std::pair{40, 3}, std::pair{3, 400}})
  {
    SCOPED_TRACE(std::to_string(here) + " and " + std::to_string(there));
    Simulator sim;
    sim.bar(110.0);
    sim.exec.onBar(kOther, Price::fromDouble(110.0));
    for (int i = 1; i <= here + there; ++i)
    {
      Order order = limit(static_cast<OrderId>(i), Side::BUY, 1.0, 100.0);
      order.symbol = i <= here ? SYM : kOther;
      sim.exec.submitOrder(order);
    }
    sim.take();
    bool moved = false;
    sim.strategy = [&](const OrderEvent&)
    {
      if (!std::exchange(moved, true))
      {
        sim.exec.onBar(kOther, Price::fromDouble(99.0));
      }
    };
    sim.bar(99.0);
    EXPECT_EQ(sim.take().size(), static_cast<size_t>(here + there));
    for (int i = 1; i <= here + there; ++i)
    {
      EXPECT_DOUBLE_EQ(sim.filled(static_cast<OrderId>(i)), 1.0) << i;
    }
  }
}

// === Memory ===

#if !LRVX_TEST_UNDER_SANITIZER
namespace
{
// One order for each way an order can end, from `id` on, and nothing left.
void liveAndEndAFewOrders(Simulator& sim, OrderId id)
{
  int64_t now = sim.clock.nowNs().raw();
  sim.exec.setSTPMode(STPMode::None);
  sim.book(100.0, 102.0, 0.0, 5.0);
  sim.trade(101.0, 1.0, Side::SELL);

  sim.exec.submitOrder(limit(id, Side::BUY, 1.0, 95.0));                          // cancelled
  sim.exec.submitOrder(limit(id + 1, Side::BUY, 1.0, 102.0));                     // fills
  sim.exec.submitOrder(goodTill(limit(id + 2, Side::BUY, 1.0, 95.0), now + 50));  // expires
  sim.exec.submitOrder(limit(id + 3, Side::BUY, 1.0, 95.0));                      // replaced
  sim.exec.submitOrder(limit(id + 5, Side::BUY, 1.0, 110.0, TimeInForce::POST_ONLY));
  sim.exec.submitOrder(iceberg(id + 6, Side::BUY, 6.0, 2.0, 100.0));
  sim.exec.submitOrder(conditional(id + 7, OrderType::STOP_MARKET, Side::SELL, 1.0, 97.0));
  sim.exec.submitOrder(trailing(id + 8, Side::SELL, 1.0, 20.0));
  sim.exec.submitOCO({limit(id + 9, Side::BUY, 1.0, 100.0), limit(id + 10, Side::SELL, 1.0, 120.0)});
  sim.at(now += 20).book(100.0, 102.0, 0.0, 5.0);
  sim.exec.replaceOrder(id + 3, limit(id + 4, Side::BUY, 1.0, 94.0));
  sim.exec.replaceOrder(id + 9, limit(id + 9, Side::BUY, 2.0, 100.0));
  sim.exec.cancelOrder(id);
  sim.at(now += 20).book(100.0, 102.0, 0.0, 5.0);
  sim.exec.replaceOrder(id + 6, iceberg(id + 6, Side::BUY, 5.0, 2.0, 100.0));
  sim.exec.cancelOrder(id + 9);
  sim.at(now += 1).trade(100.0, 50.0, Side::SELL);
  sim.at(now += 20).trade(96.0, 50.0, Side::SELL);
  sim.book(90.0, 91.0);
  sim.exec.setSTPMode(STPMode::CancelOldest);
  sim.exec.submitOrder(limit(id + 11, Side::BUY, 1.0, 90.5));
  sim.at(now += 20).book(90.0, 91.0);
  sim.exec.submitOrder(limit(id + 12, Side::SELL, 1.0, 90.5));
  sim.at(now += 20).book(90.0, 91.0);
  sim.exec.cancelAllOrders(SYM);
  sim.at(now += 20).book(90.0, 91.0);
  sim.exec.cancelAllOrders(SYM);
  sim.at(now += 20).book(90.0, 91.0);
  sim.events.clear();
  sim.queueUpdates.clear();
  sim.marketPositions.clear();
  sim.exec.extractFills();
}
constexpr OrderId kIdsPerRound = 13;
}  // namespace
#endif

TEST(SimulatorRequestOrder, FinishedOrdersTakeNoMemory)
{
#if LRVX_TEST_UNDER_SANITIZER
  GTEST_SKIP() << "sanitizer runtime owns the allocator";
#else
  for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL})
  {
    for (const int64_t latency : {0, 10})
    {
      SCOPED_TRACE("queue model " + std::to_string(static_cast<int>(model)) + ", latency " +
                   std::to_string(latency));
      Simulator sim;
      sim.exec.setQueueModel(model, 4);
      setLatencies(sim, latency, latency, latency);
      OrderId id = 1;
      const auto rounds = [&](int count)
      {
        for (int i = 0; i < count; ++i, id += kIdsPerRound)
        {
          liveAndEndAFewOrders(sim, id);
        }
      };
      rounds(200);
      for (OrderId last = id - kIdsPerRound; last < id; ++last)
      {
        ASSERT_FALSE(sim.listed(last)) << "order " << last - (id - kIdsPerRound) << " of a round";
      }
      const int64_t before = gLiveBytes;
      ASSERT_GT(before, 0);
      rounds(2000);
      // Less than two bytes for each of the 26,000 orders.
      EXPECT_LT(gLiveBytes - before, 50'000);
    }
  }
#endif
}
