/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What an outage of the venue does to the orders the simulator holds and to
// the requests it is given meanwhile.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <optional>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr int64_t kStart = 1000;
constexpr int64_t kEnd = 1500;
constexpr int64_t kDuration = kEnd - kStart;

struct OutageSimulator : Simulator
{
  OutageSimulator() { exec.setVenueAvailability(&venue); }

  // The market is at 100/101 from the first event on.
  void open(int64_t ns = 0) { at(ns).book(100.0, 101.0); }
};

struct OutageKind
{
  const char* name;
  OutageType type;
  bool takesVenueDown;
  bool takesSubmits;
  bool takesCancels;
};

constexpr OutageKind kOutageKinds[] = {
    {"total", OutageType::Total, true, false, false},
    {"wrong side recovery", OutageType::WrongSideRecovery, true, false, false},
    {"submit only down", OutageType::SubmitOnlyDown, false, false, true},
    {"cancel only down", OutageType::CancelOnlyDown, false, true, false},
    {"slow degradation", OutageType::SlowDegradation, false, true, true},
    {"stale book", OutageType::StaleBook, false, true, true},
};

Trail everyKind(const std::string& status)
{
  Trail lines;
  for (OrderId id = 1; id <= workingOrderKinds().size(); ++id)
  {
    lines.push_back(status + " " + std::to_string(id));
  }
  return lines;
}

// Ids 1, 2, ... in the order of workingOrderKinds().
void submitEveryKind(Simulator& sim)
{
  OrderId id = 0;
  for (const auto& kind : workingOrderKinds())
  {
    sim.exec.submitOrder(kind.make(++id));
  }
}
}  // namespace

// === The wrong-side recovery offset ===

TEST(SimulatorOutages, WrongSideRecoveryIsReportedOnceTheSimulatorSawTheEnd)
{
  OutageSimulator sim;
  sim.venue.scheduleOutageEx(kStart, kDuration, OutageType::WrongSideRecovery, OnOutage::HOLD, 0,
                             1.0, 25.0);
  sim.open();
  sim.at(1200).book(100.0, 101.0);
  EXPECT_DOUBLE_EQ(sim.venue.consumeWrongSideRecoveryBps(), 0.0);

  sim.at(1600).book(100.0, 101.0);
  EXPECT_DOUBLE_EQ(sim.venue.consumeWrongSideRecoveryBps(), 25.0);

  sim.at(1700).book(100.0, 101.0);
  EXPECT_DOUBLE_EQ(sim.venue.consumeWrongSideRecoveryBps(), 0.0);
}

TEST(SimulatorOutages, WrongSideRecoveryOfOutagesBetweenTwoEventsAddsUp)
{
  for (const Feed kind : kFeeds)
  {
    SCOPED_TRACE(nameOf(kind));
    OutageSimulator sim;
    sim.venue.scheduleOutageEx(1000, 500, OutageType::WrongSideRecovery, OnOutage::HOLD, 0, 1.0,
                               25.0);
    sim.venue.scheduleOutageEx(1500, 500, OutageType::WrongSideRecovery, OnOutage::HOLD, 0, 1.0,
                               -10.0);
    sim.open();
    sim.at(5000).feed(kind, 100.0);
    EXPECT_DOUBLE_EQ(sim.venue.consumeWrongSideRecoveryBps(), 15.0);
  }
}

TEST(SimulatorOutages, WrongSideRecoveryInsideALongerOutageIsReported)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(900, 2100, OnOutage::HOLD);
  sim.venue.scheduleOutageEx(kStart, kDuration, OutageType::WrongSideRecovery, OnOutage::HOLD, 0,
                             1.0, 25.0);
  sim.open();
  sim.at(3100).book(100.0, 101.0);
  EXPECT_DOUBLE_EQ(sim.venue.consumeWrongSideRecoveryBps(), 25.0);
}

// === reset() ===

namespace
{
// Two days of a quote every ten minutes, under random outages and one
// scheduled outage: everything the strategy saw, with its time, and the
// offsets of the recoveries.
Trail runTwoDays(Simulator& sim)
{
  constexpr int64_t kStep = 600'000'000'000;
  Trail seen;
  OrderId id = 0;
  for (int64_t t = 0; t < 288 * kStep; t += kStep)
  {
    sim.at(t).book(100.0, 101.0);
    sim.exec.submitOrder(limit(++id, Side::BUY, 1.0, 99.0));
    for (const auto& line : sim.take())
    {
      seen.push_back(std::to_string(t / kStep) + " " + line);
    }
    seen.push_back("bps " + std::to_string(sim.venue.consumeWrongSideRecoveryBps()));
  }
  return seen;
}
}  // namespace

TEST(SimulatorOutages, ResetRepeatsTheRunWithItsOutages)
{
  OutageSimulator sim;
  sim.venue.autoRandomOutages(12.0, 1'200'000'000'000, OnOutage::CANCEL_ALL, 7);
  sim.venue.scheduleOutageEx(9'000'000'000'000, 1'000'000'000'000, OutageType::WrongSideRecovery,
                             OnOutage::CANCEL_ALL, 0, 1.0, 12.0);
  const Trail first = runTwoDays(sim);

  sim.exec.reset();
  sim.clock.reset();
  const Trail second = runTwoDays(sim);

  EXPECT_EQ(second, first);
  EXPECT_NE(std::find(first.begin(), first.end(), "bps 12.000000"), first.end());
  EXPECT_GT(std::count_if(first.begin(), first.end(), [](const std::string& line)
                          { return line.find("CANCELED") != std::string::npos; }),
            0);
}

TEST(SimulatorOutages, ResetForgetsTheRequestsAnOutageHeld)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  sim.open();
  sim.at(1100).exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));

  sim.exec.reset();
  sim.clock.reset();
  sim.open();
  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), Trail{});
  EXPECT_FALSE(sim.listed(1));
}

TEST(SimulatorOutages, ResetForgetsThatTheMarketWasSeen)
{
  Simulator sim;
  sim.book(100.0, 101.0);

  sim.exec.reset();
  sim.clock.reset();
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
  sim.exec.setVenueAvailability(&sim.venue);
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.at(2000).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
}

TEST(SimulatorOutages, ResetAppliesThePolicyOfAnActiveOutageAgain)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
  for (const char* run : {"first run", "second run"})
  {
    SCOPED_TRACE(run);
    sim.at(500).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.open(1200);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
    sim.exec.reset();
    sim.clock.reset();
  }
}

// === The policy for the open orders ===

TEST(SimulatorOutages, OnlyAnOutageThatTakesTheVenueDownTouchesOpenOrders)
{
  for (const auto& kind : kOutageKinds)
  {
    for (const OnOutage policy : {OnOutage::CANCEL_ALL, OnOutage::EXPIRE_GTC_AFTER})
    {
      SCOPED_TRACE(std::string(kind.name) +
                   (policy == OnOutage::CANCEL_ALL ? ", cancel all" : ", expire"));
      OutageSimulator sim;
      sim.venue.scheduleOutageEx(kStart, kDuration, kind.type, policy, /*gtcTtlNs=*/100);
      sim.open();
      submitEveryKind(sim);
      sim.take();

      sim.at(1200).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), kind.takesVenueDown ? everyKind("CANCELED") : Trail{});
      sim.at(1600).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});
      for (OrderId id = 1; id <= workingOrderKinds().size(); ++id)
      {
        EXPECT_EQ(sim.listed(id), !kind.takesVenueDown) << "order " << id;
      }
    }
  }
}

TEST(SimulatorOutages, CancelAllReachesEveryKindOfOrderAtTheStart)
{
  for (const Feed event : kFeeds)
  {
    for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL})
    {
      for (const int64_t latency : {0, 100})
      {
        SCOPED_TRACE(std::string(nameOf(event)) + ", queue model " +
                     std::to_string(static_cast<int>(model)) + ", cancel latency " +
                     std::to_string(latency));
        OutageSimulator sim;
        sim.exec.setQueueModel(model, 1);
        sim.exec.setCancelAckLatency(latency, 0);
        sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
        sim.open();
        submitEveryKind(sim);
        sim.at(999).book(100.0, 101.0);
        sim.take();

        sim.at(kStart).feed(event, 100.0);
        for (const auto& ev : sim.events)
        {
          EXPECT_EQ(ev.timestamps.canceledAtNs.raw(), kStart);
        }
        EXPECT_EQ(sim.take(), everyKind("CANCELED"));

        sim.at(2000).book(100.0, 101.0);
        EXPECT_EQ(sim.take(), Trail{});
      }
    }
  }
}

TEST(SimulatorOutages, HoldLeavesEveryKindOfOrderWorking)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  sim.open();
  submitEveryKind(sim);
  sim.take();
  sim.at(1200).book(100.0, 101.0);
  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), Trail{});

  // The market falls through the stop market, 90, and the limit, 95.
  sim.at(1700).trade(88.0, 1.0, Side::SELL);
  sim.at(1800).book(88.0, 89.0);
  EXPECT_DOUBLE_EQ(sim.filled(1), 1.0);
  EXPECT_DOUBLE_EQ(sim.filled(3), 1.0);
}

TEST(SimulatorOutages, OrdersAreCancelledAsTheyReachTheTtl)
{
  for (const auto& kind : workingOrderKinds())
  {
    SCOPED_TRACE(kind.name);
    OutageSimulator sim;
    sim.venue.scheduleOutage(2000, 1000, OnOutage::EXPIRE_GTC_AFTER, /*gtcTtlNs=*/1500);
    sim.open();
    sim.at(100).exec.submitOrder(kind.make(1));   // 1900 old at the start
    sim.at(1000).exec.submitOrder(kind.make(2));  // reaches the TTL at 2500
    sim.at(1990).exec.submitOrder(kind.make(3));  // reaches it at 3490
    sim.take();

    sim.at(2000).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
    sim.at(2490).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{});
    sim.at(2500).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{"CANCELED 2"});

    sim.at(3000).book(100.0, 101.0);
    sim.at(9000).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{});
    EXPECT_FALSE(sim.listed(1));
    EXPECT_FALSE(sim.listed(2));
    EXPECT_TRUE(sim.listed(3));
  }
}

// The TTL counts from the moment the venue got the order, whatever the caller
// wrote into createdAt.
TEST(SimulatorOutages, TheTtlCountsFromTheMomentTheOrderWasSent)
{
  constexpr int64_t kSecond = 1'000'000'000;
  const auto seconds = [](int64_t n)
  { return TimePoint(std::chrono::nanoseconds(n * kSecond)); };
  struct Case
  {
    const char* name;
    int64_t requestedAt;  // held until 10 s when before that
    bool venueHoldsIt;
    TimePoint createdAt;
    bool reachesTheTtl;
  };
  // A TTL of five seconds, and the venue goes down at 12 s for two.
  const std::vector<Case> cases{
      {"held until 10 s", 1, true, TimePoint{}, false},
      {"held until 10 s, dated 1 s", 1, true, seconds(1), false},
      {"sent at 10 s, dated 1 s", 10, false, seconds(1), false},
      {"sent at 1 s", 1, false, TimePoint{}, true},
      {"sent at 1 s, dated 12 s", 1, false, seconds(12), true},
  };
  for (const auto& kind : workingOrderKinds())
  {
    for (const auto& c : cases)
    {
      SCOPED_TRACE(std::string(kind.name) + ", " + c.name);
      OutageSimulator sim;
      if (c.venueHoldsIt)
      {
        sim.venue.scheduleOutageEx(0, 10 * kSecond, OutageType::SubmitOnlyDown, OnOutage::HOLD);
      }
      sim.venue.scheduleOutage(12 * kSecond, 2 * kSecond, OnOutage::EXPIRE_GTC_AFTER,
                               /*gtcTtlNs=*/5 * kSecond);
      sim.open();
      Order order = kind.make(1);
      order.createdAt = c.createdAt;
      sim.at(c.requestedAt * kSecond).exec.submitOrder(order);
      EXPECT_EQ(sim.take().empty(), c.venueHoldsIt);
      sim.at(10 * kSecond).book(100.0, 101.0);
      sim.take();

      for (const int64_t t : {12, 13, 14, 20})
      {
        sim.at(t * kSecond).book(100.0, 101.0);
      }
      EXPECT_EQ(sim.take(), c.reachesTheTtl ? Trail{"CANCELED 1"} : Trail{});
      EXPECT_EQ(sim.listed(1), !c.reachesTheTtl);
    }
  }
}

TEST(SimulatorOutages, TheTtlIsMeasuredByTheClockOfTheSimulator)
{
  constexpr int64_t kSecond = 1'000'000'000;
  struct Case
  {
    int64_t ttl;
    int64_t cancelledAt;  // seconds after the submit, 0 for never
  };
  // The order is five seconds old when the venue goes down for ten.
  constexpr Case cases[] = {{1, 5}, {5, 5}, {7, 7}, {1000, 0}};
  for (const int64_t offset : kTimebaseOffsets)
  {
    const TimebaseOffset anchored(offset);
    for (const int64_t start : {int64_t{0}, 1'767'225'600 * kSecond})
    {
      for (const auto& [ttl, cancelledAt] : cases)
      {
        SCOPED_TRACE("offset " + std::to_string(offset) + ", started at " +
                     std::to_string(start) + ", TTL " + std::to_string(ttl) + " s");
        OutageSimulator sim;
        sim.venue.scheduleOutage(start + 5 * kSecond, 10 * kSecond, OnOutage::EXPIRE_GTC_AFTER,
                                 ttl * kSecond);
        sim.open(start);
        submitEveryKind(sim);
        sim.take();
        for (int64_t s = 1; s <= 20; ++s)
        {
          sim.at(start + s * kSecond).book(100.0, 101.0);
          EXPECT_EQ(sim.take(), s == cancelledAt ? everyKind("CANCELED") : Trail{})
              << s << " s after the submit";
        }
      }
    }
  }
}

TEST(SimulatorOutages, AnOrderThatRanOutBeforeTheOutageIsExpiredNotCancelled)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const int64_t deadline : {900, 1200})
    {
      for (const int64_t next : {1300, 5000})
      {
        SCOPED_TRACE(std::string(kind.name) + ", good till " + std::to_string(deadline) +
                     ", next event at " + std::to_string(next));
        OutageSimulator sim;
        sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
        sim.open();
        sim.exec.submitOrder(goodTill(kind.make(1), deadline));
        sim.take();
        sim.at(next).book(100.0, 101.0);
        EXPECT_EQ(sim.take(), Trail{deadline < kStart ? "EXPIRED 1" : "CANCELED 1"});
        sim.at(6000).book(100.0, 101.0);
        EXPECT_EQ(sim.take(), Trail{});
      }
    }
  }
}

// Expiry is the order's own time running out, not the patience of the venue.
TEST(SimulatorOutages, AnOrderPastTheTtlIsNotReportedExpired)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::EXPIRE_GTC_AFTER, /*gtcTtlNs=*/500);
  sim.open();
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.take();
  sim.at(kStart).book(100.0, 101.0);
  ASSERT_EQ(sim.events.size(), 1u);
  EXPECT_EQ(sim.events[0].timestamps.canceledAtNs.raw(), kStart);
  EXPECT_EQ(sim.events[0].timestamps.expiredAtNs.raw(), 0);
  EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
}

// A cancel on its way when the outage cancels the order has nothing left to
// answer.
TEST(SimulatorOutages, ThePolicyAnswersACancelThatWasOnItsWay)
{
  OutageSimulator sim;
  sim.exec.setCancelAckLatency(100, 0);
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
  sim.open();
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.at(950).exec.cancelOrder(1);
  sim.take();

  sim.at(1010).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
  sim.at(1200).book(100.0, 101.0);
  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), Trail{});
}

// === Outages no event fell into ===

TEST(SimulatorOutages, AnOutageBetweenTwoEventsAppliesItsPolicyAtTheSecond)
{
  for (const Feed event : kFeeds)
  {
    SCOPED_TRACE(nameOf(event));
    OutageSimulator sim;
    sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
    sim.open();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.exec.submitOrder(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 95.0));
    sim.take();

    // Below both prices: neither order may trade on the way out.
    sim.at(5000).feed(event, 90.0);
    for (const auto& ev : sim.events)
    {
      EXPECT_EQ(ev.timestamps.canceledAtNs.raw(), 5000);
    }
    EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "CANCELED 2"}));
    EXPECT_TRUE(sim.exec.fills().empty());
  }
}

TEST(SimulatorOutages, AnOutageBetweenTwoEventsCancelsWhatReachedTheTtlInsideIt)
{
  struct Case
  {
    int64_t ttl;
    bool reached;
  };
  // Submitted at 0, the outage lasts from 1000 to 1500.
  for (const auto& [ttl, reached] : {Case{900, true}, Case{1200, true}, Case{2000, false}})
  {
    SCOPED_TRACE(ttl);
    OutageSimulator sim;
    sim.venue.scheduleOutage(kStart, kDuration, OnOutage::EXPIRE_GTC_AFTER, ttl);
    sim.open();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.take();

    sim.at(5000).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), reached ? Trail{"CANCELED 1"} : Trail{});
    EXPECT_EQ(sim.listed(1), !reached);
  }
}

TEST(SimulatorOutages, RequestsHeldByAnOutageBetweenTwoEventsAreSentOn)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  sim.open();
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.take();
  sim.at(1100).exec.cancelOrder(1);
  sim.at(1100).exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
  EXPECT_EQ(sim.take(), Trail{});

  sim.at(5000).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "SUBMITTED 2", "ACCEPTED 2"}));
}

TEST(SimulatorOutages, AnOutageRightAfterAnotherAppliesItsOwnPolicy)
{
  // An event in each outage, only in the first, only in the second, in none.
  for (const std::vector<int64_t>& events :
       {std::vector<int64_t>{1200, 1700}, {1200, 5000}, {1700}, {5000}})
  {
    SCOPED_TRACE(testing::PrintToString(events));
    OutageSimulator sim;
    sim.venue.scheduleOutage(1000, 500, OnOutage::HOLD);
    sim.venue.scheduleOutage(1500, 500, OnOutage::CANCEL_ALL);
    sim.open();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.take();

    for (const int64_t t : events)
    {
      sim.at(t).book(100.0, 101.0);
    }
    ASSERT_EQ(sim.events.size(), 1u);
    EXPECT_EQ(sim.events[0].timestamps.canceledAtNs.raw(), events.back());
    EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});
  }
}

TEST(SimulatorOutages, AnOutageThatEndedBeforeTheFirstEventTouchesNoOrder)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
  sim.at(500).exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.exec.submitOrder(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
  sim.take();

  sim.open(5000);
  EXPECT_EQ(sim.take(), Trail{});
  EXPECT_TRUE(sim.listed(1));
  EXPECT_TRUE(sim.listed(2));
}

TEST(SimulatorOutages, AnOutageActiveAtTheFirstEventAppliesItsPolicy)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
  sim.at(500).exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.exec.submitOrder(conditional(2, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
  sim.take();

  sim.open(1200);
  EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "CANCELED 2"}));
}

TEST(SimulatorOutages, AnOutageRightAfterTheVenueWasAttachedIsApplied)
{
  for (const bool orderFirst : {true, false})
  {
    for (const bool requestMeanwhile : {true, false})
    {
      // The second one is under way when the venue is attached.
      for (const int64_t start : {1000, 400})
      {
        SCOPED_TRACE(std::string(orderFirst ? "order before" : "order after") + " the attachment" +
                     (requestMeanwhile ? ", a request before the next event" : "") +
                     ", outage from " + std::to_string(start));
        Simulator sim;
        VenueAvailability venue;
        venue.scheduleOutage(start, 500, OnOutage::CANCEL_ALL);
        sim.book(100.0, 101.0);
        if (orderFirst)
        {
          sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
        }
        sim.at(500).exec.setVenueAvailability(&venue);
        if (!orderFirst)
        {
          sim.at(900).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
        }
        if (requestMeanwhile)
        {
          sim.at(950).exec.cancelOrder(77);
        }
        sim.at(2100).book(100.0, 101.0);
        const bool taken = orderFirst || start == 1000;
        EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), taken ? Trail{"CANCELED 1"} : Trail{});
      }
    }
  }
}

TEST(SimulatorOutages, AnOutageWhileNoVenueWasAttachedTouchesNoOrder)
{
  for (const bool eventMeanwhile : {true, false})
  {
    for (const int64_t attachedAt : {1200, 2000})
    {
      SCOPED_TRACE("attached at " + std::to_string(attachedAt) +
                   (eventMeanwhile ? ", an event meanwhile" : ", no event meanwhile"));
      OutageSimulator sim;
      sim.open();
      submitEveryKind(sim);
      sim.take();
      sim.at(500).exec.setVenueAvailability(nullptr);
      if (eventMeanwhile)
      {
        sim.at(800).book(100.0, 101.0);
      }

      VenueAvailability another;
      another.scheduleOutage(kStart, kDuration, OnOutage::CANCEL_ALL);
      another.scheduleOutage(3000, 500, OnOutage::CANCEL_ALL);
      sim.at(attachedAt).exec.setVenueAvailability(&another);
      sim.at(attachedAt + 100).book(100.0, 101.0);
      // One that still lasts is met like at the first event of a run.
      const bool stillLasts = attachedAt < kEnd;
      EXPECT_EQ(sim.take(), stillLasts ? everyKind("CANCELED") : Trail{});

      sim.at(4000).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), stillLasts ? Trail{} : everyKind("CANCELED"));
    }
  }
}

// === Acknowledgements ===

TEST(SimulatorOutages, SlowDegradationMultipliesTheLatencyOfEachRequest)
{
  constexpr int64_t kMs = 1'000'000;
  struct Case
  {
    const char* name;
    std::function<void(SimulatedExecutor&)> send;
    Trail asked;
    Trail answered;
  };
  const std::vector<Case> cases{
      {"submit", [](SimulatedExecutor& e)
       { e.submitOrder(limit(2, Side::BUY, 1.0, 98.0)); },
       {"SUBMITTED 2"},
       {"ACCEPTED 2"}},
      {"cancel", [](SimulatedExecutor& e)
       { e.cancelOrder(1); },
       {"PENDING_CANCEL 1"},
       {"CANCELED 1"}},
      {"replace", [](SimulatedExecutor& e)
       { e.replaceOrder(1, limit(1, Side::BUY, 1.0, 97.0)); },
       {"REPLACE_SUBMITTED 1->1"},
       {"REPLACE_ACCEPTED 1->1", "REPLACED 1->1"}},
  };
  for (const auto& c : cases)
  {
    // The outage lasts from 100 to 200 ms.
    for (const auto& [sentAt, latency] : {std::pair{90, 10}, {100, 50}, {190, 50}, {200, 10}})
    {
      SCOPED_TRACE(std::string(c.name) + " at " + std::to_string(sentAt) + " ms");
      OutageSimulator sim;
      sim.venue.scheduleOutageEx(100 * kMs, 100 * kMs, OutageType::SlowDegradation,
                                 OnOutage::HOLD, 0, /*degradationLatencyMultiplier=*/5.0);
      sim.open();
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
      sim.exec.setSubmitAckLatency(10 * kMs, 0);
      sim.exec.setCancelAckLatency(10 * kMs, 0);
      sim.exec.setReplaceAckLatency(10 * kMs, 0);
      sim.take();

      sim.at(sentAt * kMs);
      c.send(sim.exec);
      EXPECT_EQ(sim.take(), c.asked);
      const int64_t due = (sentAt + latency) * kMs;
      sim.at(due - 1).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), Trail{});
      sim.at(due).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), c.answered);
    }
  }
}

TEST(SimulatorOutages, AnAckFromBeforeTheOutageComesAheadOfTheHeldRequests)
{
  for (const Feed event : kFeeds)
  {
    for (const OutageType type : {OutageType::Total, OutageType::SubmitOnlyDown})
    {
      SCOPED_TRACE(std::string(nameOf(event)) + ", outage type " +
                   std::to_string(static_cast<int>(type)));
      OutageSimulator sim;
      sim.venue.scheduleOutageEx(kStart, kDuration, type, OnOutage::HOLD);
      sim.open();
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
      sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 94.0));
      sim.exec.setCancelAckLatency(60, 0);
      sim.exec.setReplaceAckLatency(50, 0);
      sim.at(900).exec.cancelOrder(1);
      sim.exec.replaceOrder(2, limit(2, Side::BUY, 1.0, 93.0));
      sim.take();

      sim.at(1100).exec.submitOrder(limit(3, Side::BUY, 1.0, 92.0));
      sim.at(1600).feed(event, 100.0);
      EXPECT_EQ(sim.take(), (Trail{"REPLACE_ACCEPTED 2->2", "REPLACED 2->2", "CANCELED 1",
                                   "SUBMITTED 3", "ACCEPTED 3"}));
    }
  }
}

// At 1500 a single outage starts, or the second of two takes over from the
// first; the venue still answers in the first case only.
TEST(SimulatorOutages, AnAckDueBetweenTwoOutagesWaitsForTheEndOfTheSecond)
{
  struct Case
  {
    const char* name;
    std::function<void(SimulatedExecutor&)> send;
    Trail answered;
  };
  const std::vector<Case> cases{
      {"submit", [](SimulatedExecutor& e)
       { e.submitOrder(limit(2, Side::BUY, 1.0, 98.0)); },
       {"ACCEPTED 2"}},
      {"cancel", [](SimulatedExecutor& e)
       { e.cancelOrder(1); },
       {"CANCELED 1"}},
      {"replace", [](SimulatedExecutor& e)
       { e.replaceOrder(1, limit(1, Side::BUY, 1.0, 97.0)); },
       {"REPLACE_ACCEPTED 1->1", "REPLACED 1->1"}},
  };
  for (const auto& c : cases)
  {
    for (const bool downBefore : {true, false})
    {
      for (const std::vector<int64_t>& events :
           {std::vector<int64_t>{1200, 1500, 1700, 1999}, {1700}, {}})
      {
        SCOPED_TRACE(std::string(c.name) + (downBefore ? ", two outages" : ", one outage") +
                     ", events at " + testing::PrintToString(events));
        OutageSimulator sim;
        if (downBefore)
        {
          sim.venue.scheduleOutage(1000, 500, OnOutage::HOLD);
        }
        sim.venue.scheduleOutage(1500, 500, OnOutage::HOLD);
        sim.open();
        sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
        sim.exec.setSubmitAckLatency(600, 0);
        sim.exec.setCancelAckLatency(600, 0);
        sim.exec.setReplaceAckLatency(600, 0);
        sim.at(900);
        c.send(sim.exec);
        sim.take();

        for (const int64_t t : events)
        {
          sim.at(t).book(100.0, 101.0);
        }
        EXPECT_EQ(sim.take(), downBefore || events.empty() ? Trail{} : c.answered);
        sim.at(2000).book(100.0, 101.0);
        EXPECT_EQ(sim.take(), downBefore || events.empty() ? c.answered : Trail{});
      }
    }
  }
}

TEST(SimulatorOutages, ADroppedBookUpdateStillDeliversWhatIsDue)
{
  OutageSimulator sim;
  sim.venue.scheduleOutageEx(kStart, kDuration, OutageType::StaleBook, OnOutage::HOLD);
  sim.venue.scheduleOutageEx(kStart, 200, OutageType::SubmitOnlyDown, OnOutage::HOLD);
  sim.open();
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 95.0));
  sim.exec.setCancelAckLatency(150, 0);
  sim.at(1100).exec.cancelOrder(1);
  sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 102.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2",
                               "PENDING_CANCEL 1"}));

  // The market is at 90/91, the frozen book at 100/101.
  sim.at(1300).book(90.0, 91.0);
  EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "SUBMITTED 3", "ACCEPTED 3", "FILLED 3 1@101 taker"}));
  sim.at(1310).exec.submitOrder(market(4, Side::SELL, 1.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 4", "ACCEPTED 4", "FILLED 4 1@100 taker"}));

  sim.at(1600).book(90.0, 91.0);
  EXPECT_EQ(sim.take(), Trail{"FILLED 2 1@95 maker"});
}

// === Which requests wait, and until when ===

namespace
{
struct RequestKind
{
  const char* name;
  bool submits;  // blocked where submits are
  bool cancels;  // blocked where cancels are
  std::function<void(SimulatedExecutor&)> send;
  Trail outcome;
};

// On top of the resting orders 1 and 2.
const std::vector<RequestKind>& requestKinds()
{
  static const std::vector<RequestKind> kinds{
      {"submit", true, false, [](SimulatedExecutor& e)
       { e.submitOrder(limit(10, Side::BUY, 1.0, 97.0)); },
       {"SUBMITTED 10", "ACCEPTED 10"}},
      {"submit oco", true, false, [](SimulatedExecutor& e)
       { e.submitOCO({limit(10, Side::BUY, 1.0, 97.0), limit(11, Side::BUY, 1.0, 96.0)}); },
       {"SUBMITTED 10", "ACCEPTED 10", "SUBMITTED 11", "ACCEPTED 11"}},
      {"cancel", false, true, [](SimulatedExecutor& e)
       { e.cancelOrder(1); },
       {"CANCELED 1"}},
      {"cancel all", false, true, [](SimulatedExecutor& e)
       { e.cancelAllOrders(SYM); },
       {"CANCELED 1", "CANCELED 2"}},
      {"replace", true, true, [](SimulatedExecutor& e)
       { e.replaceOrder(1, limit(1, Side::BUY, 1.0, 97.0)); },
       {"REPLACED 1->1"}},
  };
  return kinds;
}
}  // namespace

TEST(SimulatorOutages, ARequestWaitsForTheEndOfAnOutageThatDoesNotLetItThrough)
{
  for (const auto& outage : kOutageKinds)
  {
    for (const auto& request : requestKinds())
    {
      SCOPED_TRACE(std::string(outage.name) + ", " + request.name);
      OutageSimulator sim;
      sim.venue.scheduleOutageEx(kStart, kDuration, outage.type, OnOutage::HOLD);
      sim.venue.scheduleOutage(5000, 500, OnOutage::HOLD);
      sim.open();
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
      sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
      sim.take();

      const bool taken = (outage.takesSubmits || !request.submits) &&
                         (outage.takesCancels || !request.cancels);
      sim.at(1100);
      request.send(sim.exec);
      EXPECT_EQ(sim.take(), taken ? request.outcome : Trail{});
      sim.at(1200).book(100.0, 101.0);
      sim.at(1300).trade(101.0, 1.0, Side::BUY);
      EXPECT_EQ(sim.take(), Trail{});

      sim.at(1600).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), taken ? Trail{} : request.outcome);

      // Nothing is left over for the next outage.
      for (const int64_t t : {5100, 5600, 6000})
      {
        sim.at(t).book(100.0, 101.0);
      }
      EXPECT_EQ(sim.take(), Trail{});
    }
  }
}

TEST(SimulatorOutages, AHeldRequestWaitsForTheLastOfOverlappingOutages)
{
  OutageSimulator sim;
  sim.venue.scheduleOutageEx(1000, 500, OutageType::SubmitOnlyDown, OnOutage::HOLD);
  sim.venue.scheduleOutage(1400, 400, OnOutage::HOLD);
  sim.open();
  sim.at(1100).exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.at(1200).book(100.0, 101.0);
  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), Trail{});

  sim.at(1900).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
}

TEST(SimulatorOutages, HeldRequestsGoAheadOfTheNextOne)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  sim.open();
  sim.at(1100).exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.at(1600).exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "SUBMITTED 2", "ACCEPTED 2"}));
}

// === The order they are sent in ===

TEST(SimulatorOutages, HeldRequestsAreSentInTheOrderTheyWereMade)
{
  for (const Feed event : kFeeds)
  {
    SCOPED_TRACE(nameOf(event));
    OutageSimulator sim;
    sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
    sim.open();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.take();

    sim.at(1100);
    sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
    sim.exec.cancelOrder(1);
    sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 97.0));
    sim.exec.replaceOrder(2, limit(2, Side::BUY, 2.0, 96.0));
    sim.exec.cancelOrder(3);
    sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 95.0));

    sim.at(1600).feed(event, 100.0);
    EXPECT_EQ(sim.take(),
              (Trail{"SUBMITTED 2", "ACCEPTED 2", "CANCELED 1", "SUBMITTED 3", "ACCEPTED 3",
                     "REPLACED 2->2", "CANCELED 3", "SUBMITTED 4", "ACCEPTED 4"}));
    ASSERT_NE(sim.exec.findOrder(2), nullptr);
    EXPECT_DOUBLE_EQ(sim.exec.findOrder(2)->price.toDouble(), 96.0);
    EXPECT_DOUBLE_EQ(sim.left(2), 2.0);
  }
}

// The venue takes cancels all the time, but it has not heard of the order yet.
TEST(SimulatorOutages, ACancelWaitsBehindTheHeldSubmitOfItsOrder)
{
  for (const auto& kind : workingOrderKinds())
  {
    SCOPED_TRACE(kind.name);
    OutageSimulator sim;
    sim.venue.scheduleOutageEx(kStart, kDuration, OutageType::SubmitOnlyDown, OnOutage::HOLD);
    sim.open();
    sim.at(1100).exec.submitOrder(kind.make(1));
    sim.exec.cancelOrder(1);
    EXPECT_EQ(sim.take(), Trail{});

    sim.at(1600).book(100.0, 101.0);
    EXPECT_EQ(without(sim.take(), {"ACCEPTED", "PENDING_TRIGGER"}),
              (Trail{"SUBMITTED 1", "CANCELED 1"}));
    EXPECT_FALSE(sim.listed(1));
  }
}

TEST(SimulatorOutages, AHeldReplacementDoesNotHoldBackACancelTheVenueTakes)
{
  for (const auto& kind : workingOrderKinds())
  {
    SCOPED_TRACE(kind.name);
    OutageSimulator sim;
    sim.venue.scheduleOutageEx(kStart, kDuration, OutageType::SubmitOnlyDown, OnOutage::HOLD);
    sim.open();
    sim.exec.submitOrder(kind.make(1));
    sim.take();

    Order moved = kind.make(1);
    moved.quantity = Quantity::fromDouble(12.0);
    sim.at(1100).exec.replaceOrder(1, moved);
    EXPECT_EQ(sim.take(), Trail{});
    sim.exec.cancelOrder(1);
    EXPECT_EQ(sim.take(), Trail{"CANCELED 1"});

    // The replacement does not bring the order back.
    sim.at(1600).book(100.0, 101.0);
    EXPECT_EQ(without(sim.take(), {"REPLACE_REJECTED"}), Trail{});
    EXPECT_FALSE(sim.listed(1));
  }
}

// The id is free for a new order only after the old one is out.
TEST(SimulatorOutages, ASubmitUnderTheIdOfAHeldCancelWaitsBehindIt)
{
  for (const OutageType type : {OutageType::CancelOnlyDown, OutageType::Total})
  {
    SCOPED_TRACE(static_cast<int>(type));
    OutageSimulator sim;
    sim.venue.scheduleOutageEx(kStart, kDuration, type, OnOutage::HOLD);
    sim.open();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
    sim.take();
    sim.at(1100).exec.cancelOrder(1);
    sim.exec.submitOrder(limit(1, Side::BUY, 3.0, 98.0));
    sim.at(1200).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{});
    EXPECT_DOUBLE_EQ(sim.left(1), 1.0);

    sim.at(1600).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"CANCELED 1", "SUBMITTED 1", "ACCEPTED 1"}));
    EXPECT_DOUBLE_EQ(sim.left(1), 3.0);
  }
}

// === Orders that run out while requests are held ===

TEST(SimulatorOutages, AHeldReplacementDoesNotSaveAnOrderThatRanOut)
{
  for (const auto& kind : workingOrderKinds())
  {
    for (const OutageType type : {OutageType::Total, OutageType::SubmitOnlyDown})
    {
      for (const bool eventMeanwhile : {true, false})
      {
        SCOPED_TRACE(std::string(kind.name) + ", outage type " +
                     std::to_string(static_cast<int>(type)) +
                     (eventMeanwhile ? ", an event meanwhile" : ", no event meanwhile"));
        OutageSimulator sim;
        sim.venue.scheduleOutageEx(kStart, kDuration, type, OnOutage::HOLD);
        sim.open();
        sim.exec.submitOrder(goodTill(kind.make(1), 1200));
        sim.take();
        sim.at(1100).exec.replaceOrder(1, goodTill(kind.make(1), 9000));
        if (eventMeanwhile)
        {
          sim.at(1300).book(100.0, 101.0);
        }

        sim.at(1600).book(100.0, 101.0);
        EXPECT_EQ(sim.take(), (Trail{"EXPIRED 1", "REPLACE_REJECTED 1 unknown_order"}));
        EXPECT_FALSE(sim.listed(1));
        sim.at(1700).book(100.0, 101.0);
        EXPECT_EQ(sim.take(), Trail{});
      }
    }
  }
}

TEST(SimulatorOutages, AHeldOrderThatRanOutIsSentAndExpiresUnfilled)
{
  // At 90 the market is through the price of the order.
  for (const auto& [event, price] :
       {std::pair{Feed::Book, 100.0}, {Feed::Book, 90.0}, {Feed::TopOfBook, 100.0}, {Feed::TopOfBook, 90.0}, {Feed::Bar, 100.0}, {Feed::Bar, 90.0}, {Feed::Trade, 100.0}, {Feed::Trade, 90.0}})
  {
    for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB, QueueModel::FULL})
    {
      SCOPED_TRACE(std::string(nameOf(event)) + " at " + std::to_string(price) +
                   ", queue model " + std::to_string(static_cast<int>(model)));
      OutageSimulator sim;
      sim.exec.setQueueModel(model, 4);
      sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
      sim.open();
      sim.at(1100).exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 99.0), 1200));
      sim.at(1600).feed(event, price);
      EXPECT_EQ(without(sim.take(), {"ACCEPTED"}), (Trail{"SUBMITTED 1", "EXPIRED 1"}));
      EXPECT_TRUE(sim.exec.fills().empty());
      EXPECT_FALSE(sim.listed(1));
    }
  }
}

TEST(SimulatorOutages, ARequestSentAtTheDeadlineIsFollowedByTheExpiry)
{
  for (const Feed event : kFeeds)
  {
    for (const bool replaces : {false, true})
    {
      SCOPED_TRACE(std::string(nameOf(event)) + (replaces ? ", a replacement" : ", a new order"));
      OutageSimulator sim;
      sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
      sim.open();
      if (replaces)
      {
        sim.exec.submitOrder(goodTill(limit(1, Side::BUY, 1.0, 95.0), 9000));
      }
      sim.take();
      const Order order = goodTill(limit(1, Side::BUY, 1.0, 95.0), 1600);
      sim.at(1100);
      replaces ? sim.exec.replaceOrder(1, order) : sim.exec.submitOrder(order);
      EXPECT_EQ(sim.take(), Trail{});

      sim.at(1600).feed(event, 100.0);
      EXPECT_EQ(sim.take(), replaces ? (Trail{"REPLACED 1->1", "EXPIRED 1"})
                                     : (Trail{"SUBMITTED 1", "ACCEPTED 1", "EXPIRED 1"}));
      EXPECT_FALSE(sim.listed(1));
    }
  }
}

// === The rate limit ===

TEST(SimulatorOutages, AHeldCancelSpendsItsTokenWhenItIsSent)
{
  for (const OutageType type : {OutageType::Total, OutageType::CancelOnlyDown})
  {
    for (const bool cancelsAll : {false, true})
    {
      SCOPED_TRACE("outage type " + std::to_string(static_cast<int>(type)) +
                   (cancelsAll ? ", cancel all" : ", two cancels"));
      OutageSimulator sim;
      sim.venue.scheduleOutageEx(kStart, kDuration, type, OnOutage::HOLD);
      sim.open();
      sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
      sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
      sim.take();
      sim.exec.setRateLimitPolicy(budget(1));
      sim.at(1100);
      if (cancelsAll)
      {
        sim.exec.cancelAllOrders(SYM);
      }
      else
      {
        sim.exec.cancelOrder(1);
        sim.exec.cancelOrder(2);
      }
      EXPECT_EQ(spent(sim), 0u);

      sim.at(1600).book(100.0, 101.0);
      EXPECT_EQ(sim.take(), cancelsAll ? (Trail{"CANCELED 1", "CANCELED 2"})
                                       : (Trail{"CANCELED 1", "REJECTED_RATE_LIMIT 2"}));
      EXPECT_EQ(spent(sim), cancelsAll ? 0u : 1u);
      EXPECT_EQ(sim.listed(2), !cancelsAll);
    }
  }
}

// === The market they meet ===

TEST(SimulatorOutages, AHeldMarketOrderTradesInTheMarketAfterTheOutage)
{
  struct Case
  {
    Feed event;
    double ask;  // after an event that puts the market at 90
  };
  for (const auto& [event, ask] :
       {Case{Feed::Book, 91.0}, Case{Feed::TopOfBook, 91.0}, Case{Feed::Bar, 90.0}})
  {
    SCOPED_TRACE(nameOf(event));
    OutageSimulator sim;
    sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
    sim.open();
    sim.at(1100).exec.submitOrder(market(1, Side::BUY, 1.0));

    sim.at(1600).feed(event, 90.0);
    ASSERT_EQ(sim.exec.fills().size(), 1u);
    EXPECT_DOUBLE_EQ(sim.exec.fills()[0].price.toDouble(), ask);
    EXPECT_FALSE(sim.exec.fills()[0].isMaker);
    EXPECT_EQ(sim.exec.fills()[0].timestampNs.raw(), 1600);
  }
}

TEST(SimulatorOutages, AHeldLimitOrderCrossesTheBookAfterTheOutageOnly)
{
  for (const QueueModel model : {QueueModel::NONE, QueueModel::TOB})
  {
    SCOPED_TRACE(static_cast<int>(model));
    OutageSimulator sim;
    sim.exec.setQueueModel(model, 1);
    sim.venue.scheduleOutage(1000, 500, OnOutage::HOLD);
    sim.venue.scheduleOutage(2000, 500, OnOutage::HOLD);
    sim.open();

    // Crosses 100/101, rests under 104/105.
    sim.at(1100).exec.submitOrder(limit(1, Side::BUY, 1.0, 102.0));
    sim.at(1600).book(104.0, 105.0);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));

    // Rests under 104/105, crosses 97/98.
    sim.exec.cancelOrder(1);
    sim.take();
    sim.at(2100).exec.submitOrder(limit(2, Side::BUY, 1.0, 102.0));
    sim.at(2600).book(97.0, 98.0);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "FILLED 2 1@98 taker"}));
  }
}

// === A held cancel-all ===

namespace
{
// Order 1 is a stop, 2 a limit and both work; in the outage the strategy
// submits 3, cancels all and submits 4, with `before` and `after` around the
// cancel-all.
void holdACancelAll(
    OutageSimulator& sim, const std::function<void(SimulatedExecutor&)>& before = [](auto&) {},
    const std::function<void(SimulatedExecutor&)>& after = [](auto&) {})
{
  sim.open();
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 90.0));
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 99.0));
  sim.take();
  sim.at(1100).exec.submitOrder(limit(3, Side::BUY, 1.0, 98.0));
  before(sim.exec);
  sim.exec.cancelAllOrders(SYM);
  sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 97.0));
  after(sim.exec);
}
}  // namespace

TEST(SimulatorOutages, AHeldCancelAllTakesTheOrdersOfItsMoment)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  holdACancelAll(sim);
  EXPECT_EQ(sim.take(), Trail{});

  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 3", "ACCEPTED 3", "CANCELED 2", "CANCELED 1",
                               "CANCELED 3", "SUBMITTED 4", "ACCEPTED 4"}));
  EXPECT_TRUE(sim.listed(4));
}

TEST(SimulatorOutages, AHeldCancelAllCancelsEachOrderAsSoonAsItsOwnTurnComes)
{
  using Requests = std::function<void(SimulatedExecutor&)>;
  struct Case
  {
    const char* name;
    Requests before;     // held ahead of the cancel-all
    Requests after;      // held behind it
    Requests meanwhile;  // sent when the venue takes cancels, but no submits yet
    bool takesFour = false;
  };
  const Requests nothing = [](SimulatedExecutor&) {};
  const Requests cancelThree = [](SimulatedExecutor& e)
  { e.cancelOrder(3); };
  const std::vector<Case> cases{
      {"nothing else", nothing, nothing, nothing},
      {"an earlier replacement of an order in the book", [](SimulatedExecutor& e)
       { e.replaceOrder(2, limit(2, Side::BUY, 1.0, 94.0)); }, nothing, nothing},
      {"an earlier replacement under another id", [](SimulatedExecutor& e)
       { e.replaceOrder(2, limit(9, Side::BUY, 1.0, 94.0)); }, nothing, nothing},
      {"a later cancel of an order in the book", nothing, [](SimulatedExecutor& e)
       { e.cancelOrder(2); }, nothing},
      {"a later cancel of the held order", nothing, cancelThree, nothing},
      {"a cancel of the held order once cancels go through", nothing, nothing, cancelThree},
      {"a second cancel-all", nothing, [](SimulatedExecutor& e)
       { e.cancelAllOrders(SYM); }, nothing, true},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    OutageSimulator sim;
    sim.venue.scheduleOutage(1000, 500, OnOutage::HOLD);
    sim.venue.scheduleOutageEx(1500, 500, OutageType::SubmitOnlyDown, OnOutage::HOLD);
    holdACancelAll(sim, c.before, c.after);

    sim.at(1600).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), (Trail{"CANCELED 2", "CANCELED 1"}));
    c.meanwhile(sim.exec);
    sim.at(1700).book(100.0, 101.0);
    EXPECT_EQ(sim.take(), Trail{});

    sim.at(2100).book(100.0, 101.0);
    EXPECT_EQ(sim.trailOf(3), (Trail{"SUBMITTED 3", "ACCEPTED 3", "CANCELED 3"}));
    EXPECT_EQ(sim.trailOf(4), concat({{"SUBMITTED 4", "ACCEPTED 4"},
                                      c.takesFour ? Trail{"CANCELED 4"} : Trail{}}));
    for (const OrderId id : {1, 2, 9})
    {
      EXPECT_EQ(without(sim.trailOf(id), {"REPLACE_REJECTED"}), Trail{}) << "order " << id;
      EXPECT_FALSE(sim.listed(id)) << "order " << id;
    }
    EXPECT_FALSE(sim.listed(3));
  }
}

// It is one sweep: by its first event all that it takes at that moment is out.
TEST(SimulatorOutages, TheOrdersACancelAllTakesAreGoneByItsFirstEvent)
{
  struct Case
  {
    const char* name;
    std::vector<OutageType> outages;  // one after another
    std::vector<OrderId> takenAtOnce;
  };
  // Orders 1 to 7 work, 10 is held where there is an outage.
  const std::vector<Case> cases{
      {"no outage", {}, {1, 2, 3, 4, 5, 6, 7}},
      {"after an outage", {OutageType::Total}, {1, 2, 3, 4, 5, 6, 7, 10}},
      {"when cancels go through again",
       {OutageType::Total, OutageType::SubmitOnlyDown},
       {1, 2, 3, 4, 5, 6, 7}},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    OutageSimulator sim;
    int64_t end = kStart;
    for (const OutageType type : c.outages)
    {
      sim.venue.scheduleOutageEx(end, kDuration, type, OnOutage::HOLD);
      end += kDuration;
    }
    sim.open();
    submitEveryKind(sim);
    sim.take();

    size_t cancelled = 0;
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status != OrderEventStatus::CANCELED)
      {
        return;
      }
      if (++cancelled == 1)
      {
        for (const OrderId id : c.takenAtOnce)
        {
          EXPECT_FALSE(sim.listed(id)) << "order " << id;
        }
        // Nothing is left for these to reach.
        sim.exec.cancelOrder(7);
        sim.exec.cancelAllOrders(SYM);
      }
    };
    sim.at(1100);
    if (!c.outages.empty())
    {
      sim.exec.submitOrder(limit(10, Side::BUY, 1.0, 93.0));
    }
    sim.exec.cancelAllOrders(SYM);
    for (const int64_t t : {1600, 2100, 2200})
    {
      sim.at(t).book(100.0, 101.0);
    }
    Trail expected = everyKind("CANCELED");
    if (!c.outages.empty())
    {
      expected.push_back("CANCELED 10");
    }
    EXPECT_EQ(without(sim.take(), {"SUBMITTED", "ACCEPTED"}), expected);
  }
}

TEST(SimulatorOutages, AHeldCancelAllTakesAnOrderThatWaitedForItsAck)
{
  OutageSimulator sim;
  sim.exec.setSubmitAckLatency(100, 0);
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  sim.open();
  sim.at(950).exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));  // acknowledged after the outage
  sim.at(1100).exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
  sim.exec.cancelAllOrders(SYM);
  sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 97.0));

  sim.at(1600).book(100.0, 101.0);
  sim.at(1700).book(100.0, 101.0);
  sim.at(1800).book(100.0, 101.0);
  EXPECT_EQ(without(sim.trailOf(1), {"PENDING_CANCEL"}),
            (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
  EXPECT_EQ(without(sim.trailOf(2), {"PENDING_CANCEL"}),
            (Trail{"SUBMITTED 2", "ACCEPTED 2", "CANCELED 2"}));
  EXPECT_EQ(sim.trailOf(3), (Trail{"SUBMITTED 3", "ACCEPTED 3"}));
  EXPECT_TRUE(sim.listed(3));
}

// === Callbacks while they are sent ===

TEST(SimulatorOutages, ARequestFromACallbackGoesBehindTheHeldOnes)
{
  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
  sim.open();
  sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 99.0));
  sim.take();
  sim.at(1100);
  sim.exec.submitOrder(limit(2, Side::BUY, 1.0, 98.0));
  sim.exec.submitOrder(limit(3, Side::BUY, 1.0, 97.0));
  sim.exec.replaceOrder(1, limit(1, Side::BUY, 2.0, 99.0));

  sim.strategy = [&](const OrderEvent& ev)
  {
    if (ev.status == OrderEventStatus::SUBMITTED && ev.order.id == 2)
    {
      sim.exec.submitOrder(limit(4, Side::BUY, 1.0, 96.0));
      sim.exec.cancelOrder(3);
      sim.exec.cancelOrder(1);
    }
  };
  sim.at(1600).book(100.0, 101.0);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 2", "ACCEPTED 2", "SUBMITTED 3", "ACCEPTED 3",
                               "REPLACED 1->1", "SUBMITTED 4", "ACCEPTED 4", "CANCELED 3",
                               "CANCELED 1"}));
}

// === Detaching the venue ===

// Both orders would have traded at 101, where the market was before the event.
TEST(SimulatorOutages, ARequestFromThePolicyGoesOutBehindTheHeldOnesAfterTheEvent)
{
  for (const bool attached : {false, true})
  {
    SCOPED_TRACE(attached ? "another venue attached" : "two outages of one venue");
    OutageSimulator sim;
    sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
    sim.open();
    sim.exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.take();
    sim.strategy = [&](const OrderEvent& ev)
    {
      if (ev.status == OrderEventStatus::CANCELED)
      {
        sim.exec.submitOrder(limit(6, Side::BUY, 1.0, 102.0));
      }
    };
    sim.at(1100).exec.submitOrder(limit(5, Side::BUY, 1.0, 102.0));

    VenueAvailability another;
    VenueAvailability& cancelling = attached ? another : sim.venue;
    cancelling.scheduleOutage(1600, 100, OnOutage::CANCEL_ALL);
    if (attached)
    {
      sim.at(1650).exec.setVenueAvailability(&another);
    }
    sim.at(1800).book(110.0, 111.0);
    EXPECT_EQ(without(sim.take(), {"ACCEPTED"}), (Trail{"CANCELED 1", "SUBMITTED 5", "SUBMITTED 6"}));
    EXPECT_DOUBLE_EQ(sim.left(5), 1.0);
    EXPECT_DOUBLE_EQ(sim.left(6), 1.0);
    sim.exec.setVenueAvailability(nullptr);
  }
}

TEST(SimulatorOutages, DetachingTheVenueSendsWhatWasHeldAtTheNextEventOrRequest)
{
  for (const Feed event : kFeeds)
  {
    SCOPED_TRACE(nameOf(event));
    OutageSimulator sim;
    sim.venue.scheduleOutage(kStart, 1'000'000, OnOutage::HOLD);
    sim.open();
    sim.at(1100).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
    sim.exec.setVenueAvailability(nullptr);
    EXPECT_EQ(sim.take(), Trail{});

    sim.at(1200).feed(event, 100.0);
    EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1"}));
  }

  OutageSimulator sim;
  sim.venue.scheduleOutage(kStart, 1'000'000, OnOutage::HOLD);
  sim.open();
  sim.at(1100).exec.submitOrder(limit(1, Side::BUY, 1.0, 95.0));
  sim.exec.setVenueAvailability(nullptr);
  sim.exec.cancelOrder(1);
  EXPECT_EQ(sim.take(), (Trail{"SUBMITTED 1", "ACCEPTED 1", "CANCELED 1"}));
}

// === A trailing stop the outage held ===

// It starts from the last trade or bar the simulator knows when it is sent,
// from the touch it would fill at when there was none; the trigger is five away
// from it.
TEST(SimulatorOutages, AHeldTrailingStopStartsFromTheLastTradeWhenItIsSent)
{
  struct Case
  {
    const char* before;  // the market at 100
    std::optional<Feed> lastBefore;
    Feed firstAfter;  // the market at 80, a book with an ask of 81
    double startsFrom;
    double buyStartsFrom = startsFrom;
  };
  constexpr Case cases[] = {
      {"trade", Feed::Trade, Feed::Trade, 80.0},
      {"trade", Feed::Trade, Feed::Bar, 80.0},
      {"trade", Feed::Trade, Feed::Book, 100.0},
      {"trade", Feed::Trade, Feed::TopOfBook, 100.0},
      {"bar", Feed::Bar, Feed::Trade, 80.0},
      {"bar", Feed::Bar, Feed::Bar, 80.0},
      {"bar", Feed::Bar, Feed::Book, 100.0},
      {"bar", Feed::Bar, Feed::TopOfBook, 100.0},
      {"no trade", std::nullopt, Feed::Trade, 80.0},
      {"no trade", std::nullopt, Feed::Bar, 80.0},
      {"no trade", std::nullopt, Feed::Book, 80.0, 81.0},
      {"no trade", std::nullopt, Feed::TopOfBook, 80.0, 81.0},
  };
  for (const auto& c : cases)
  {
    for (const Side side : {Side::SELL, Side::BUY})
    {
      SCOPED_TRACE(std::string(c.before) + " before the outage, " + nameOf(c.firstAfter) +
                   " after it, " + (side == Side::SELL ? "sell" : "buy"));
      OutageSimulator sim;
      sim.venue.scheduleOutage(kStart, kDuration, OnOutage::HOLD);
      sim.open();
      if (c.lastBefore)
      {
        sim.feed(*c.lastBefore, 100.0);
      }
      sim.at(1100).exec.submitOrder(trailing(1, side, 1.0, 5.0));

      sim.at(1600).feed(c.firstAfter, 80.0);
      EXPECT_EQ(without(sim.take(), {"ACCEPTED", "PENDING_TRIGGER", "TRAILING_UPDATED"}),
                Trail{"SUBMITTED 1"});
      const std::optional<Order> working = sim.exec.orderAsRequested(1);
      ASSERT_TRUE(working.has_value());
      const double towards = side == Side::SELL ? -1.0 : 1.0;
      const double startsFrom = side == Side::SELL ? c.startsFrom : c.buyStartsFrom;
      const double trigger = startsFrom + 5.0 * towards;
      EXPECT_DOUBLE_EQ(working->triggerPrice.toDouble(), trigger);

      sim.at(1700).trade(trigger - towards, 1.0, Side::SELL);
      EXPECT_EQ(sim.take(), Trail{});
      sim.at(1800).trade(trigger + towards, 1.0, Side::SELL);
      ASSERT_EQ(sim.events.size(), 2u);
      EXPECT_EQ(sim.events[0].status, OrderEventStatus::TRIGGERED);
      EXPECT_EQ(sim.events[1].status, OrderEventStatus::FILLED);
    }
  }
}
