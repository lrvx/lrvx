/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A cancel or a replace is about the order that its id named when it was made,
// one that is only to come with it included, whatever becomes of the id until
// the request arrives.

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
const std::vector<std::string> kOnTheWay{"PENDING_CANCEL", "REPLACE_SUBMITTED",
                                         "REPLACE_ACCEPTED"};

size_t countOf(const Trail& trail, const std::string& line)
{
  return static_cast<size_t>(std::ranges::count(trail, line));
}

// Bids of ten under the ids 1 and 5, inside a market of 90 to 101, and an outage
// from 100 to 200.
struct Desk : Simulator
{
  explicit Desk(OutageType type, int64_t replaceLatency = 0)
  {
    exec.setQueueModel(QueueModel::TOB, 1);
    exec.setReplaceAckLatency(replaceLatency, 0);
    exec.setVenueAvailability(&venue);
    venue.scheduleOutageEx(100, 100, type, OnOutage::HOLD);
    at(1).book(90.0, 101.0);
    submit(1, 10.0, 95.0);
    submit(5);
    Simulator::take();
  }
  void submit(OrderId id, double qty = 10.0, double price = 94.0)
  {
    exec.submitOrder(limit(id, Side::BUY, qty, price));
  }
  void replace(OrderId id, OrderId by, double qty = 10.0)
  {
    exec.replaceOrder(id, limit(by, Side::BUY, qty, 94.0));
  }
  void cancel(OrderId id) { exec.cancelOrder(id); }
  void sellAt95(double qty) { trade(95.0, qty, Side::SELL); }

  // What happens until every request has its answer.
  Trail outcome()
  {
    for (const int64_t ns : {200, 300, 400})
    {
      at(ns).book(90.0, 101.0);
    }
    return without(take(), kOnTheWay);
  }
};

// What is asked for about order 1: a cancel, or a replace by order 3.
struct Request
{
  bool isCancel;
  void send(Desk& desk, OrderId id = 1) const
  {
    isCancel ? desk.cancel(id) : desk.replace(id, 3, 7.0);
  }
  std::string done(const std::string& id) const
  {
    return isCancel ? "CANCELED " + id : "REPLACED " + id + "->3";
  }
};

void onEitherRequest(const std::function<void(const Request&)>& test)
{
  for (const bool isCancel : {true, false})
  {
    SCOPED_TRACE(isCancel ? "cancel" : "replace");
    test(Request{isCancel});
  }
}

TEST(RequestTarget, FillsOfTheOrderThatHadTheIdBeforeDoNotCount)
{
  Desk desk(OutageType::CancelOnlyDown);
  desk.at(110);
  desk.cancel(1);
  desk.submit(1);
  desk.replace(1, 3);
  desk.at(150);
  desk.sellAt95(4.0);
  EXPECT_EQ(desk.outcome(), (Trail{"PARTIALLY_FILLED 1 4@95 maker", "CANCELED 1", "SUBMITTED 1",
                                   "ACCEPTED 1", "REPLACED 1->3"}));
  EXPECT_DOUBLE_EQ(desk.left(3), 10.0);
}

// The submit is refused, so the replace is about the order that kept the id.
TEST(RequestTarget, FillsOfTheOrderThatKeepsTheIdCount)
{
  Desk desk(OutageType::SubmitOnlyDown);
  desk.at(110);
  desk.submit(1);
  desk.replace(1, 3);
  desk.at(150);
  desk.sellAt95(4.0);
  EXPECT_EQ(desk.outcome(), (Trail{"PARTIALLY_FILLED 1 4@95 maker",
                                   "REJECTED 1 duplicate_order_id", "REPLACED 1->3"}));
  EXPECT_DOUBLE_EQ(desk.left(3), 6.0);
}

TEST(RequestTarget, ARequestAboutAnOrderThatEndedLeavesTheNextOneWithItsIdAlone)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::CancelOnlyDown);
        desk.at(110);
        desk.replace(1, 1, 8.0);
        request.send(desk);
        desk.at(150);
        desk.sellAt95(10.0);
        desk.submit(1, 4.0);
        desk.outcome();
        EXPECT_DOUBLE_EQ(desk.left(1), 4.0);
        EXPECT_FALSE(desk.listed(3));
      });
}

// The replace to 2 is on its way when the outage starts and leaves the id 1 free
// until the held one brings it back.
TEST(RequestTarget, ARequestAboutAFreeIdIsAboutTheOrderThatComesBackWithIt)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::CancelOnlyDown, 50);
        desk.at(90);
        desk.replace(1, 2);
        desk.at(110);
        desk.replace(1, 1);
        desk.at(150).book(90.0, 101.0);
        request.send(desk);
        EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 1->2", "REPLACED 2->1", request.done("1")}));
      });
}

TEST(RequestTarget, ARequestAboutAFreeIdIsAboutNothingWhenAnotherOrderTakesIt)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::CancelOnlyDown, 50);
        desk.at(90);
        desk.replace(1, 2);
        desk.at(110);
        desk.replace(1, 1);
        desk.at(150).book(90.0, 101.0);
        request.send(desk);
        desk.submit(1, 4.0);
        desk.outcome();
        EXPECT_DOUBLE_EQ(desk.left(1), 4.0);
        EXPECT_DOUBLE_EQ(desk.left(2), 10.0);
        EXPECT_FALSE(desk.listed(3));
      });
}

// The first replace of 5 is refused, as order 1 still has the id, and the second
// one brings it.
TEST(RequestTarget, ARequestGoesToTheReplaceThatDoesBringTheId)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total);
        desk.at(110);
        desk.replace(5, 1);
        desk.replace(1, 2);
        desk.replace(5, 1, 8.0);
        request.send(desk);
        EXPECT_EQ(desk.outcome(), (Trail{"REPLACE_REJECTED 5 duplicate_order_id", "REPLACED 1->2",
                                         "REPLACED 5->1", request.done("1")}));
        EXPECT_DOUBLE_EQ(desk.left(2), 10.0);
      });
}

// If the first replace went through, 5 would be order 1, and the last request
// would be about it too. It is refused, and 5 is another order.
TEST(RequestTarget, ARefusedReplaceLeavesARequestToTheOrderThatHasTheId)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total);
        desk.at(110);
        desk.replace(1, 5);
        desk.replace(1, 2);
        desk.replace(5, 1);
        request.send(desk);
        EXPECT_EQ(desk.outcome(), (Trail{"REPLACE_REJECTED 1 duplicate_order_id", "REPLACED 1->2",
                                         "REPLACED 5->1", request.done("1")}));
        EXPECT_DOUBLE_EQ(desk.left(2), 10.0);
      });
}

TEST(RequestTarget, ARequestFollowsItsOrderThroughAllTheReplacesOnTheirWay)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total, 50);
        desk.at(80);
        desk.replace(1, 7);
        desk.replace(1, 8);
        desk.at(110);
        desk.replace(5, 7);
        request.send(desk);
        const Trail trail = desk.outcome();
        EXPECT_EQ(countOf(trail, request.done("8")), 1u) << testing::PrintToString(trail);
        EXPECT_EQ(countOf(trail, "REPLACED 5->7"), 1u);
        EXPECT_DOUBLE_EQ(desk.left(7), 10.0);
      });
}

// Order 1 is 2 for a while and then 1 again. By the time the last request goes
// out no order has the id 2.
TEST(RequestTarget, ARequestAboutAnIdThatIsGivenUpIsAboutNothing)
{
  Desk desk(OutageType::Total, 50);
  desk.at(80);
  desk.replace(1, 2);
  desk.replace(1, 1);
  desk.at(110);
  desk.cancel(1);
  desk.replace(5, 1);
  desk.replace(2, 7, 3.0);
  EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 1->2", "REPLACED 2->1", "CANCELED 1",
                                   "REPLACE_REJECTED 1 unknown_order", "REPLACED 5->1"}));
  EXPECT_DOUBLE_EQ(desk.left(1), 10.0);
}

// The replace is due at the moment the outage starts, and nothing happens until
// the request is made.
TEST(RequestTarget, ARequestFollowsItsOrderThroughAReplaceThatIsDue)
{
  for (const OutageType type : {OutageType::Total, OutageType::CancelOnlyDown})
  {
    for (const int64_t madeNs : {40, 50})
    {
      SCOPED_TRACE(std::to_string(static_cast<int>(type)) + ", made at " + std::to_string(madeNs));
      onEitherRequest(
          [&](const Request& request)
          {
            Desk desk(type, 50);
            desk.at(madeNs);
            desk.replace(1, 2);
            desk.at(110);
            request.send(desk);
            EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 1->2", request.done("2")}));
          });
    }
  }
}

// Order 1 is filled and keeps the id until its late cancel is answered. Nothing
// can be done about it any more, so the id stands for the order to come.
TEST(RequestTarget, AFilledOrderGivesWayToTheOneThatComesWithItsId)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total, 50);
        desk.exec.setCancelAckLatency(20, 0);
        desk.at(10);
        desk.replace(5, 1);
        desk.cancel(1);
        desk.on("FILLED 1 10@95 maker", [&]
                { request.send(desk); });
        desk.at(20);
        desk.sellAt95(10.0);
        for (const int64_t ns : {30, 60, 90})
        {
          desk.at(ns).book(90.0, 101.0);
        }
        EXPECT_EQ(desk.outcome(),
                  (Trail{"FILLED 1 10@95 maker", "REJECTED 1 late_cancel_after_fill",
                         "REPLACED 5->1", request.done("1")}));
      });
}

// The held replace frees the id while the submit is being made.
TEST(RequestTarget, AnEventInsideASubmitCanNameTheNewOrder)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total);
        desk.at(110);
        desk.replace(1, 2);
        desk.on("REPLACED 1->2", [&]
                { request.send(desk); });
        desk.at(200);
        desk.submit(1);
        EXPECT_EQ(desk.outcome(),
                  (Trail{"REPLACED 1->2", "SUBMITTED 1", "ACCEPTED 1", request.done("1")}));
        EXPECT_DOUBLE_EQ(desk.left(2), 10.0);
      });
}

TEST(RequestTarget, ACancelOfAllInsideASubmitReachesTheNewOrder)
{
  Desk desk(OutageType::Total);
  desk.at(110);
  desk.replace(1, 2);
  desk.on("REPLACED 1->2", [&]
          { desk.exec.cancelAllOrders(SYM); });
  desk.at(200);
  desk.submit(1);
  const Trail trail = desk.outcome();
  for (const char* line : {"CANCELED 1", "CANCELED 2", "CANCELED 5"})
  {
    EXPECT_EQ(countOf(trail, line), 1u) << line;
  }
}

// The venue has accepted the first replace: the second one is about what it
// makes of the order, under either id.
TEST(RequestTarget, AReplaceFromTheAcceptanceOfAnotherComesAfterIt)
{
  for (const OrderId named : {1, 2})
  {
    for (const int64_t latency : {0, 30})
    {
      SCOPED_TRACE(std::to_string(named) + ", latency " + std::to_string(latency));
      Desk desk(OutageType::Total, 50);
      desk.on("REPLACE_ACCEPTED 1->2", [&]
              {
                desk.exec.setReplaceAckLatency(latency, 0);
                desk.replace(named, 3, 7.0); });
      desk.at(10);
      desk.replace(1, 2);
      desk.at(60).book(90.0, 101.0);
      desk.at(90).book(90.0, 101.0);
      EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 1->2", "REPLACED 2->3"}));
      EXPECT_DOUBLE_EQ(desk.left(3), 7.0);
    }
  }
}

// The book makes the replace of 5 due inside the acceptance of the other one, and
// it goes through first.
TEST(RequestTarget, AReplaceComesAfterTheOneAcceptedLast)
{
  Desk desk(OutageType::Total, 50);
  desk.on("REPLACE_ACCEPTED 1->2", [&]
          { desk.book(90.0, 101.0); });
  desk.on("REPLACE_ACCEPTED 5->2", [&]
          {
            desk.exec.setReplaceAckLatency(0, 0);
            desk.replace(2, 3, 7.0); });
  desk.at(10);
  desk.replace(1, 2);
  desk.replace(5, 2);
  desk.at(60).book(90.0, 101.0);
  EXPECT_EQ(without(desk.take(), kOnTheWay),
            (Trail{"REPLACED 5->2", "REPLACE_REJECTED 1 duplicate_order_id", "REPLACED 2->3"}));
  EXPECT_DOUBLE_EQ(desk.left(3), 7.0);
}

// Order 1 has the id 9 first and moves on, and then order 5 gets it.
TEST(RequestTarget, ARequestIsAboutTheLastOrderThatAskedForTheId)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total);
        desk.at(110);
        desk.replace(1, 9);
        desk.replace(9, 7);
        desk.replace(5, 9);
        request.send(desk, 9);
        EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 1->9", "REPLACED 9->7", "REPLACED 5->9",
                                         request.done("9")}));
        EXPECT_DOUBLE_EQ(desk.left(7), 10.0);
      });
}

// A new order gets the free id at once, ahead of the held replace that asks for
// it too, and goes away before the venue sees it.
TEST(RequestTarget, ANewOrderCanGetTheIdAheadOfAnOlderReplace)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total);
        desk.at(110);
        desk.replace(5, 7);
        desk.replace(1, 9);
        desk.on("REPLACED 5->7", [&]
                { request.send(desk, 9); });
        desk.at(200);
        desk.submit(9);
        const Trail expected = request.isCancel ? Trail{"REPLACED 5->7", "CANCELED 9", "REPLACED 1->9"}
                                                : Trail{"REPLACED 5->7", "REPLACED 9->3", "REPLACED 1->9",
                                                        "SUBMITTED 3", "ACCEPTED 3"};
        EXPECT_EQ(desk.outcome(), expected);
        EXPECT_DOUBLE_EQ(desk.left(9), 10.0);
      });
}

// The submit took the id after the replace of 1 had asked for it, so what the
// replace makes of 1 is not the order that had the id before.
TEST(RequestTarget, AnOlderReplaceThatComesLaterIsNotWhatTheIdMeant)
{
  Desk desk(OutageType::Total);
  desk.at(110);
  desk.replace(5, 7);
  desk.replace(1, 9);
  desk.on("REPLACED 5->7", [&]
          {
            desk.replace(77, 9);
            desk.replace(9, 3);
            desk.exec.cancelAllOrders(SYM); });
  desk.at(200);
  desk.submit(9);
  EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 5->7", "CANCELED 9", "REPLACED 1->9",
                                   "REPLACE_REJECTED 77 unknown_order",
                                   "REPLACE_REJECTED 9 unknown_order", "CANCELED 9", "CANCELED 7"}));
}

// The replace of 6 waits until the submit of 6 is over. The one of 7 does not.
TEST(RequestTarget, AReplacedOrderCanGetTheIdAheadOfAnOlderReplace)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total);
        desk.on("SUBMITTED 6", [&]
                { desk.replace(6, 9); });
        desk.on("ACCEPTED 6", [&]
                { desk.submit(7); });
        desk.on("SUBMITTED 7", [&]
                { desk.replace(7, 9); });
        desk.on("REPLACED 7->9", [&]
                { request.send(desk, 9); });
        desk.at(10);
        desk.submit(6);
        EXPECT_EQ(desk.outcome(),
                  (Trail{"SUBMITTED 6", "ACCEPTED 6", "SUBMITTED 7", "ACCEPTED 7", "REPLACED 7->9",
                         request.done("9"), "REPLACED 6->9"}));
        EXPECT_DOUBLE_EQ(desk.left(9), 10.0);
      });
}

// Whatever a replace is refused for, the order that has the id keeps it.
TEST(RequestTarget, ARefusedReplaceIsOutOfTheWay)
{
  struct Refusal
  {
    std::string answer;
    bool isLimit;
    OrderId of;
  };
  for (const Refusal& refusal :
       {Refusal{"REPLACE_REJECTED 8 unknown_order", false, 8},
        Refusal{"REPLACE_REJECTED 6 replace_changes_order_type", false, 6},
        Refusal{"REJECTED_RATE_LIMIT 1", true, 1}})
  {
    SCOPED_TRACE(refusal.answer);
    Desk desk(OutageType::Total);
    Order stop = limit(6, Side::SELL, 1.0, 80.0);
    stop.type = OrderType::STOP_MARKET;
    stop.triggerPrice = Price::fromDouble(80.0);
    desk.exec.submitOrder(stop);
    desk.take();
    if (refusal.isLimit)
    {
      desk.exec.setRateLimitPolicy(budget(1, 1000));
    }
    desk.at(110);
    desk.replace(refusal.of, 5);
    desk.cancel(5);
    EXPECT_EQ(desk.outcome(), (Trail{refusal.answer, "CANCELED 5"}));
  }
}

// The cancel is about order 5 and over the limit too.
TEST(RequestTarget, ASubmitOverTheRateLimitIsOutOfTheWay)
{
  Desk desk(OutageType::Total);
  desk.exec.setRateLimitPolicy(budget(1, 1000));
  desk.at(110);
  desk.cancel(1);
  desk.submit(5);
  desk.cancel(5);
  EXPECT_EQ(desk.outcome(),
            (Trail{"CANCELED 1", "REJECTED_RATE_LIMIT 5", "REJECTED_RATE_LIMIT 5"}));
  EXPECT_DOUBLE_EQ(desk.left(5), 10.0);
}

// The cancel is due when the outage starts, and frees the id once the submit is
// made. A replacement that is still on its way does not get it.
TEST(RequestTarget, AHeldSubmitTakesAnIdThatIsFreeByThen)
{
  onEitherRequest(
      [](const Request& request)
      {
        Desk desk(OutageType::Total, 100);
        desk.exec.setCancelAckLatency(50, 0);
        desk.at(50);
        desk.cancel(1);
        desk.at(60);
        desk.replace(5, 1);
        desk.at(110);
        desk.submit(1);
        request.send(desk);
        EXPECT_EQ(without(desk.take(), kOnTheWay), Trail{"CANCELED 1"});
        EXPECT_EQ(desk.outcome(), (Trail{"REPLACE_REJECTED 5 duplicate_order_id", "SUBMITTED 1",
                                         "ACCEPTED 1", request.done("1")}));
      });
}

// The id does not come free, and the answer does not wait for the end of the
// outage.
TEST(RequestTarget, ASubmitUnderTheIdOfAnOrderThatIsBeingAcceptedDoesNotWait)
{
  Desk desk(OutageType::SubmitOnlyDown);
  desk.exec.setSubmitAckLatency(50, 0);
  desk.at(60);
  desk.submit(6);
  desk.on("ACCEPTED 6", [&]
          { desk.submit(6); });
  desk.at(110).book(90.0, 101.0);
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 6", "ACCEPTED 6", "REJECTED 6 duplicate_order_id"}));
  EXPECT_EQ(desk.outcome(), Trail{});
  EXPECT_DOUBLE_EQ(desk.left(6), 10.0);
}

TEST(RequestTarget, ACancelIsNotAboutTheOrderThatGetsTheIdFromAFilledOne)
{
  Desk desk(OutageType::CancelOnlyDown, 50);
  desk.at(90);
  desk.replace(5, 1);
  desk.at(110);
  desk.cancel(1);
  desk.at(120);
  desk.sellAt95(10.0);
  EXPECT_EQ(desk.outcome(), (Trail{"FILLED 1 10@95 maker", "REPLACED 5->1"}));
  EXPECT_DOUBLE_EQ(desk.left(1), 10.0);
}

// Order 1 is gone, so what the venue has accepted for it holds nothing back. The
// id stands for what the second replace was to bring.
TEST(RequestTarget, AReplaceAboutAnEndedOrderDoesNotWaitForWhatWasAcceptedForIt)
{
  Desk desk(OutageType::Total, 50);
  desk.on("REPLACE_ACCEPTED 1->2", [&]
          { desk.cancel(1); });
  desk.on("CANCELED 1", [&]
          {
            desk.take();
            desk.replace(1, 3);
            desk.cancel(5); });
  desk.at(10);
  desk.replace(1, 2);
  desk.replace(2, 1);
  desk.at(60).book(90.0, 101.0);
  EXPECT_EQ(desk.take(),
            (Trail{"REPLACE_SUBMITTED 1->3", "CANCELED 5", "REPLACE_REJECTED 1 unknown_order",
                   "REPLACE_REJECTED 2 unknown_order"}));
  EXPECT_EQ(desk.outcome(), Trail{"REPLACE_REJECTED 1 unknown_order"});
}

// The two about order 7 wait for the end of its event, the others do not.
TEST(RequestTarget, ARequestAboutNothingWaitsForNothing)
{
  Desk desk(OutageType::Total);
  desk.on("ACCEPTED 7", [&]
          {
            desk.cancel(7);
            desk.submit(7);
            desk.replace(9, 9);
            desk.cancel(5); });
  desk.at(10);
  desk.submit(7);
  EXPECT_EQ(without(desk.take(), kOnTheWay),
            (Trail{"SUBMITTED 7", "ACCEPTED 7", "REPLACE_REJECTED 9 unknown_order", "CANCELED 5",
                   "CANCELED 7", "SUBMITTED 7", "ACCEPTED 7"}));
}

// Order 6 is on its way to the venue. Its cancel in the cancel-all stands behind
// the one that waits for both replaces.
TEST(RequestTarget, ACancelDoesNotOvertakeOneThatWaitsForTheReplacesOfItsOrder)
{
  Desk desk(OutageType::SubmitOnlyDown);
  desk.exec.setSubmitAckLatency(30, 0);
  desk.at(90);
  desk.submit(6);
  desk.at(110);
  desk.replace(6, 2);
  desk.replace(2, 3);
  desk.cancel(3);
  desk.exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.outcome(),
            (Trail{"SUBMITTED 6", "CANCELED 1", "CANCELED 5", "ACCEPTED 6", "REPLACED 6->2",
                   "REPLACED 2->3", "CANCELED 3"}));
}

// The id 2 comes with the replace of 1, and the replace of 2 by itself keeps it.
TEST(RequestTarget, AReplaceUnderTheSameIdDoesNotHoldTheCancelBack)
{
  Desk desk(OutageType::SubmitOnlyDown, 50);
  desk.at(90);
  desk.replace(1, 2);
  desk.at(110);
  desk.replace(2, 2, 7.0);
  desk.cancel(2);
  desk.at(150).book(90.0, 101.0);
  EXPECT_EQ(without(desk.take(), kOnTheWay), (Trail{"REPLACED 1->2", "CANCELED 2"}));
  EXPECT_EQ(desk.outcome(), Trail{"REPLACE_REJECTED 2 unknown_order"});
}

// Both replaces ask for the id 2, and the one of 5 would bring it if the other
// were not there.
TEST(RequestTarget, ACancelGoesToTheReplaceThatIsTheFirstToBringTheId)
{
  for (const bool isInOutage : {true, false})
  {
    for (const int64_t second : {30, 10})
    {
      SCOPED_TRACE(std::string(isInOutage ? "held" : "from the event") + ", latency " +
                   std::to_string(second));
      Desk desk(OutageType::Total, 30);
      desk.on("REPLACE_SUBMITTED 1->2", [&]
              {
                desk.exec.setReplaceAckLatency(second, 0);
                if (!isInOutage)
                {
                  desk.cancel(2);
                } });
      desk.at(110);
      desk.replace(1, 2);
      desk.replace(5, 2);
      if (isInOutage)
      {
        desk.cancel(2);
      }
      const Trail expected =
          second == 30 ? Trail{"REPLACED 1->2", "REPLACE_REJECTED 5 duplicate_order_id", "CANCELED 2"}
                       : Trail{"REPLACED 5->2", "CANCELED 2", "REPLACED 1->2"};
      EXPECT_EQ(desk.outcome(), expected);
    }
  }
}

// The replace of 5 travels, and the held one of 1 is refused as 5 gets the id.
TEST(RequestTarget, ACancelBehindARefusedReplaceFollowsTheOneThatWasOnItsWay)
{
  Desk desk(OutageType::CancelOnlyDown, 50);
  desk.at(90);
  desk.replace(5, 2);
  desk.exec.setReplaceAckLatency(0, 0);
  desk.at(110);
  desk.replace(1, 2);
  desk.cancel(2);
  EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 5->2", "REPLACE_REJECTED 1 duplicate_order_id",
                                   "CANCELED 2"}));
}

// Every replace here asks for the id that the other leg has.
TEST(RequestTarget, ACancelOutlivesEveryRefusedReplaceInFrontOfIt)
{
  Desk desk(OutageType::Total);
  desk.on("SUBMITTED 4", [&]
          { desk.replace(4, 2); });
  desk.on("ACCEPTED 4", [&]
          { desk.submit(3); });
  desk.on("SUBMITTED 3", [&]
          { desk.replace(3, 2); });
  desk.on("ACCEPTED 3", [&]
          { desk.cancel(2); });
  OCOParams pair = restingPair();
  pair.order1.id = 4;
  pair.order2.id = 2;
  desk.at(10).exec.submitOCO(pair);
  EXPECT_EQ(without(desk.take(), kOnTheWay),
            (Trail{"SUBMITTED 4", "ACCEPTED 4", "SUBMITTED 3", "ACCEPTED 3",
                   "REPLACE_REJECTED 3 duplicate_order_id", "REPLACE_REJECTED 4 duplicate_order_id",
                   "CANCELED 2", "CANCELED 4"}));
}

// The second leg has its id since the pair was sent, before the replace asked
// for it, and goes out behind that replace.
TEST(RequestTarget, ACancelReachesTheLegThatHadTheIdBeforeAReplaceAskedForIt)
{
  Desk desk(OutageType::CancelOnlyDown);
  desk.on("SUBMITTED 4", [&]
          { desk.replace(8, 2); });
  desk.at(110);
  desk.replace(2, 9);
  OCOParams pair = restingPair();
  pair.order1.id = 4;
  pair.order2.id = 2;
  desk.exec.submitOCO(pair);
  desk.cancel(2);
  EXPECT_EQ(desk.outcome(),
            (Trail{"SUBMITTED 4", "ACCEPTED 4", "REPLACE_REJECTED 2 unknown_order",
                   "REPLACE_REJECTED 8 unknown_order", "SUBMITTED 2", "ACCEPTED 2", "CANCELED 2",
                   "CANCELED 4"}));
}

// The first order 7 is reported inside the second submit under its id, and fills.
// The cancel of all sent from its event is about the second one too.
TEST(RequestTarget, ACancelOfAllReachesTheSubmitThatWaitsForItsId)
{
  Desk desk(OutageType::Total);
  desk.exec.setSubmitAckLatency(10, 0);
  desk.at(85);
  desk.exec.submitOrder(limit(7, Side::BUY, 5.0, 101.0));
  desk.on("ACCEPTED 7", [&]
          { desk.exec.cancelAllOrders(SYM); });
  desk.at(110);
  desk.submit(7);
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 7", "ACCEPTED 7", "FILLED 7 5@101 taker"}));
  EXPECT_EQ(desk.outcome(), (Trail{"SUBMITTED 7", "CANCELED 1", "CANCELED 5", "ACCEPTED 7",
                                   "CANCELED 7"}));
}

// The answer is that the id is taken: the replace is about the second order.
TEST(RequestTarget, AReplaceOfTheNextOrderUnderTheIdDoesNotFreeIt)
{
  Desk desk(OutageType::Total);
  desk.on("SUBMITTED 7", [&]
          { desk.submit(7); });
  desk.at(110);
  desk.submit(7);
  desk.submit(7);
  desk.replace(7, 8);
  EXPECT_EQ(desk.outcome(),
            (Trail{"SUBMITTED 7", "REJECTED 7 duplicate_order_id", "ACCEPTED 7",
                   "REJECTED 7 duplicate_order_id", "REPLACED 7->8"}));
}

// The cancel of all is made before order 7 is reported, so the next order under
// the id waits for it to come free.
TEST(RequestTarget, ASubmitFromAnEventInsideACancelOfAllStandsBehindIt)
{
  Desk desk(OutageType::Total);
  desk.exec.setSubmitAckLatency(10, 0);
  desk.at(85);
  desk.submit(7);
  desk.on("ACCEPTED 7", [&]
          { desk.submit(7); });
  desk.at(110).exec.cancelAllOrders(SYM);
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 7", "ACCEPTED 7"}));
  EXPECT_EQ(desk.outcome(), (Trail{"CANCELED 1", "CANCELED 5", "CANCELED 7", "SUBMITTED 7",
                                   "ACCEPTED 7"}));
}

// A book waits behind the acceptance of 6 and brings the acceptance of 7 before
// its prices.
struct RequestsAheadOfABook : Desk
{
  explicit RequestsAheadOfABook(bool hasVenue) : Desk(OutageType::Total)
  {
    exec.setVenueAvailability(hasVenue ? &venue : nullptr);
    exec.setSubmitAckLatency(10, 0);
    at(20);
    submit(6);
    submit(7);
  }
  void cancelAll() { at(50).exec.cancelAllOrders(SYM); }
  Trail run(std::function<void()> onSecondAcceptance)
  {
    return run([this]
               { cancelAll(); }, std::move(onSecondAcceptance));
  }
  Trail run(std::function<void()> onFirstAcceptance, std::function<void()> onSecondAcceptance)
  {
    on("ACCEPTED 6", std::move(onFirstAcceptance));
    on("ACCEPTED 7", std::move(onSecondAcceptance));
    for (const int64_t ns : {40, 60, 80, 99})
    {
      at(ns).book(90.0, 101.0);
    }
    Trail trail = without(take(), kOnTheWay);
    std::ranges::sort(trail);
    return trail;
  }
};

void withAndWithoutAVenue(const std::function<void(RequestsAheadOfABook&)>& test)
{
  for (const bool hasVenue : {true, false})
  {
    SCOPED_TRACE(hasVenue ? "venue" : "no venue");
    RequestsAheadOfABook desk(hasVenue);
    test(desk);
  }
}

TEST(RequestTarget, ACancelOfAllLeavesWhatIsSubmittedWhileTheMarketComesUpToIt)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        EXPECT_EQ(desk.run([&]
                           { desk.submit(8); }),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "ACCEPTED 8", "CANCELED 1", "CANCELED 5",
                         "CANCELED 6", "CANCELED 7", "SUBMITTED 6", "SUBMITTED 7",
                         "SUBMITTED 8"}));
        EXPECT_DOUBLE_EQ(desk.left(8), 10.0);
      });
}

TEST(RequestTarget, ACancelOfAllFollowsWhatIsReplacedWhileTheMarketComesUpToIt)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        desk.exec.setReplaceAckLatency(10, 0);
        desk.replace(1, 2);
        EXPECT_EQ(desk.run([] {}),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "CANCELED 2", "CANCELED 5", "CANCELED 6",
                         "CANCELED 7", "REPLACED 1->2", "SUBMITTED 6", "SUBMITTED 7"}));
      });
}

TEST(RequestTarget, ACancelOfAllStandsBeforeTheReplacesMadeWhileTheMarketComesUpToIt)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        EXPECT_EQ(desk.run([&]
                           { desk.replace(1, 2); }),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "CANCELED 1", "CANCELED 5", "CANCELED 6",
                         "CANCELED 7", "REPLACE_REJECTED 1 unknown_order", "SUBMITTED 6",
                         "SUBMITTED 7"}));
      });
}

// An order sent from a bar callback waits for the next open.
TEST(RequestTarget, ACancelOfAllTakesTheUnsentOrdersThatWereThere)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        desk.at(30).inBarCallback([&]
                                  { desk.submit(8); });
        EXPECT_EQ(desk.run([&]
                           { desk.inBarCallback([&]
                                                { desk.submit(9); }); }),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "CANCELED 1", "CANCELED 5", "CANCELED 6",
                         "CANCELED 7", "CANCELED 8", "SUBMITTED 6", "SUBMITTED 7"}));
        EXPECT_EQ(desk.exec.heldOrderCount(), 1u);
      });
}

// The bar comes at 45 and sends the orders held for it. The request is made at
// 50, while the bar still waits behind the book.
TEST(RequestTarget, ACancelAheadOfABarReachesTheOrderThatTheBarSends)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        desk.at(30).inBarCallback([&]
                                  { desk.submit(8); });
        EXPECT_EQ(desk.run([&]
                           { desk.at(45).flatBar(96.0); },
                           [&]
                           { desk.at(50).exec.cancelOrder(8); }),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "ACCEPTED 8", "CANCELED 8", "SUBMITTED 6",
                         "SUBMITTED 7", "SUBMITTED 8"}));
      });
}

TEST(RequestTarget, AReplaceAheadOfABarReachesTheOrderThatTheBarSends)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        desk.at(30).inBarCallback([&]
                                  { desk.submit(8); });
        EXPECT_EQ(desk.run([&]
                           { desk.at(45).flatBar(96.0); },
                           [&]
                           {
                             desk.at(50);
 desk.replace(8, 9);
                             desk.replace(9, 10); }),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "ACCEPTED 8", "REPLACED 8->9",
                         "REPLACED 9->10", "SUBMITTED 6", "SUBMITTED 7", "SUBMITTED 8"}));
        EXPECT_DOUBLE_EQ(desk.left(10), 10.0);
      });
}

TEST(RequestTarget, ACancelOfAllTakesTheOrdersThatABarAheadOfItSends)
{
  withAndWithoutAVenue(
      [](RequestsAheadOfABook& desk)
      {
        desk.at(30).inBarCallback([&]
                                  { desk.submit(8); });
        EXPECT_EQ(desk.run([&]
                           { desk.at(45).flatBar(96.0); },
                           [&]
                           { desk.cancelAll(); }),
                  (Trail{"ACCEPTED 6", "ACCEPTED 7", "ACCEPTED 8", "CANCELED 1", "CANCELED 5",
                         "CANCELED 6", "CANCELED 7", "CANCELED 8", "SUBMITTED 6", "SUBMITTED 7",
                         "SUBMITTED 8"}));
      });
}

// The venue refuses submits when the bar comes, so they wait, and the cancels
// of their orders wait behind them.
TEST(RequestTarget, TheOrdersThatABarSendsIntoAnOutageStandBeforeTheirCancels)
{
  for (const bool all : {true, false})
  {
    SCOPED_TRACE(all ? "cancel of all" : "one by one");
    RequestsAheadOfABook desk(/*hasVenue=*/true);
    desk.venue.scheduleOutageEx(45, 20, OutageType::SubmitOnlyDown, OnOutage::HOLD);
    desk.at(30).inBarCallback([&]
                              {
                                desk.submit(8);
                                desk.submit(9); });
    const Trail trail = desk.run([&]
                                 { desk.at(45).flatBar(96.0); },
                                 [&]
                                 {
                                   desk.at(50);
                                   if (all)
                                   {
                                     desk.exec.cancelAllOrders(SYM);
                                     return;
                                   }
                                   desk.cancel(9);
                                   desk.cancel(8); });
    for (const char* line : {"SUBMITTED 8", "SUBMITTED 9", "ACCEPTED 8", "ACCEPTED 9",
                             "CANCELED 8", "CANCELED 9"})
    {
      EXPECT_EQ(countOf(trail, line), 1u) << line;
    }
  }
}

TEST(RequestTarget, AnOrderThatABarSendsIntoAnOutageStandsBeforeItsReplace)
{
  RequestsAheadOfABook desk(/*hasVenue=*/true);
  desk.venue.scheduleOutageEx(25, 40, OutageType::SubmitOnlyDown, OnOutage::HOLD);
  desk.at(30);
  desk.submit(10);
  desk.inBarCallback([&]
                     { desk.submit(8); });
  EXPECT_EQ(desk.run([&]
                     { desk.at(45).flatBar(96.0); },
                     [&]
                     {
                       desk.at(50);
                       desk.replace(8, 9);
                       desk.cancel(9); }),
            (Trail{"ACCEPTED 10", "ACCEPTED 6", "ACCEPTED 7", "ACCEPTED 8", "CANCELED 9", "REPLACED 8->9",
                   "SUBMITTED 10", "SUBMITTED 6", "SUBMITTED 7", "SUBMITTED 8"}));
}

TEST(RequestTarget, ACancelOfAllLeavesTheUnsentOrdersOfOtherSymbols)
{
  Desk desk(OutageType::Total);
  desk.at(20).inBarCallback([&]
                            {
                              Order other = limit(7, Side::BUY, 10.0, 94.0);
                              other.symbol = SYM + 1;
                              desk.submit(6);
                              desk.exec.submitOrder(other); });
  desk.exec.cancelAllOrders(SYM);
  const Trail trail = desk.take();
  EXPECT_EQ(countOf(trail, "CANCELED 6"), 1u);
  EXPECT_EQ(countOf(trail, "CANCELED 7"), 0u);
  EXPECT_EQ(desk.exec.heldOrderCount(), 1u);
}

TEST(RequestTarget, ACancelOfAllFromTheEventOfAHeldRequestTakesEffectWithinTheCall)
{
  Desk desk(OutageType::Total);
  desk.on("REPLACED 1->2", [&]
          {
            desk.exec.cancelAllOrders(SYM);
            EXPECT_FALSE(desk.listed(5)); });
  desk.at(110);
  desk.replace(1, 2);
  EXPECT_EQ(desk.outcome(), (Trail{"REPLACED 1->2", "CANCELED 5", "CANCELED 2"}));
}

// Order 7 is sent from a bar callback and waits for the next open. The replace
// of 8 would have brought another order under its id.
TEST(RequestTarget, RequestsAboutAnUnsentOrderKeepTheirOrder)
{
  Desk desk(OutageType::Total);
  desk.on("REPLACE_REJECTED 8 unknown_order", [&]
          { desk.replace(7, 7, 3.0); });
  desk.at(110).inBarCallback([&]
                             { desk.submit(7); });
  desk.replace(8, 7);
  desk.replace(7, 7, 6.0);
  EXPECT_EQ(desk.outcome(), (Trail{"REPLACE_REJECTED 8 unknown_order", "REPLACED 7->7",
                                   "REPLACED 7->7"}));
  desk.at(410).flatBar(96.0);
  EXPECT_DOUBLE_EQ(desk.left(7), 3.0);
}

TEST(RequestTarget, ACancelFollowsAnUnsentOrderThroughAHeldReplace)
{
  Desk desk(OutageType::Total);
  desk.at(110).inBarCallback([&]
                             { desk.submit(7); });
  desk.replace(8, 7);
  desk.replace(7, 9);
  desk.cancel(9);
  EXPECT_EQ(desk.outcome(), (Trail{"REPLACE_REJECTED 8 unknown_order", "REPLACED 7->9",
                                   "CANCELED 9"}));
}

// The acceptance of 6 is reported inside the first replace, and the second one
// comes after it without waiting for the venue.
TEST(RequestTarget, ARequestMadeInsideAnotherAboutAnUnsentOrderFollowsIt)
{
  Desk desk(OutageType::Total);
  desk.exec.setSubmitAckLatency(20, 0);
  desk.at(75);
  desk.submit(6);
  desk.on("ACCEPTED 6", [&]
          { desk.replace(8, 8, 3.0); });
  desk.at(80).inBarCallback([&]
                            { desk.submit(7); });
  desk.at(110);
  desk.replace(7, 8);
  EXPECT_EQ(desk.take(), (Trail{"SUBMITTED 6", "ACCEPTED 6", "REPLACED 7->8", "REPLACED 8->8"}));
}

// The replace of 8 has asked for the id 2 before order 7 got it at once.
TEST(RequestTarget, ARequestAboutARenamedOrderIsNotAboutAnOlderReplace)
{
  Desk desk(OutageType::Total);
  desk.at(110).inBarCallback([&]
                             { desk.submit(7); });
  desk.replace(8, 2);
  desk.replace(7, 2);
  desk.replace(2, 7);
  EXPECT_EQ(without(desk.take(), kOnTheWay), (Trail{"REPLACED 7->2", "REPLACED 2->7"}));
}

// The cancel of all reports the unsent orders first, whatever is asked for from
// their events.
TEST(RequestTarget, ARequestFromACancelOfAllDoesNotCarryTheRestOfItOut)
{
  Desk desk(OutageType::Total);
  desk.on("CANCELED 7", [&]
          { desk.replace(5, 3); });
  desk.at(10).inBarCallback([&]
                            {
                              desk.submit(7);
                              desk.submit(8); });
  desk.exec.cancelAllOrders(SYM);
  EXPECT_EQ(without(desk.take(), kOnTheWay),
            (Trail{"CANCELED 7", "CANCELED 8", "CANCELED 1", "CANCELED 5",
                   "REPLACE_REJECTED 5 unknown_order"}));
}

constexpr OutageType kOutages[] = {OutageType::SubmitOnlyDown, OutageType::Total,
                                   OutageType::CancelOnlyDown};

// A strategy that gives ids to one order after another and names orders that
// are still to come, through outages and from its callbacks. Every order it
// sends is tagged, so an event tells which request it is about. What each
// request was about is worked out from the events alone.
class RandomIds
{
 public:
  explicit RandomIds(uint64_t seed)
      : _random(seed), _sim(seed % 2 == 0 ? Side::BUY : Side::SELL, kEveryModel[seed / 2 % 7])
  {
  }

  void run()
  {
    scheduleOutages();
    _hasLatency = pick(2) == 0;
    _callbacks = pick(2) == 0 ? 2 + pick(8) : 0;
    _sim.strategy = [this](const OrderEvent& ev)
    { onEvent(ev); };
    later(10);
    quietBook();
    submit();
    while (_at < 600)
    {
      later(10);
      drawLatencies();
      if (pick(2) == 0)
      {
        request();
      }
      market();
    }
    finish();
    check();
  }

  size_t cancelsOfOrdersToCome() const { return _cancelsOfOrdersToCome; }
  size_t replacesInForce() const { return _replacesInForce; }

 private:
  static constexpr size_t kNone = std::numeric_limits<size_t>::max();
  static constexpr int kNever = std::numeric_limits<int>::max();

  // What brings an order under an id: a submit or a replace.
  struct Ask
  {
    OrderId id{};
    int64_t quantity{0};
    int made{0};
    // The asks that the id it names could stand for, the latest first.
    std::vector<size_t> about{};
    bool isSubmit{false};
    // The order it is for, known once it is in force.
    size_t order{kNone};
    // The order has moved on to another ask.
    bool isOver{false};
    bool isRefused{false};
    std::string answer{};
    int answers{0};
  };
  struct Fill
  {
    int at;
    int64_t quantity;
  };
  struct Placed
  {
    size_t last{0};  // the ask in force
    std::vector<Fill> fills{};
    int ended{kNever};
    OrderEventStatus how{};
  };
  struct Cancel
  {
    int made{0};
    std::vector<size_t> about{};
    std::set<size_t> orders{};  // of a cancel-all
  };

  uint64_t pick(uint64_t n) { return _random() % n; }
  void later(int64_t ns) { _sim.at(_at += ns); }
  void quietBook() { _sim.levels({{80.0, 50.0}}, {{120.0, 50.0}}); }

  void scheduleOutages()
  {
    const uint64_t count = pick(4);
    if (count > 0)
    {
      _sim.exec.setVenueAvailability(&_sim.venue);
    }
    for (uint64_t i = 0; i < count; ++i)
    {
      const auto start = static_cast<int64_t>(60 + 200 * i + 10 * pick(6));
      _sim.venue.scheduleOutageEx(start, static_cast<int64_t>(20 + 10 * pick(11)),
                                  kOutages[pick(3)], OnOutage::HOLD);
    }
  }

  void drawLatencies()
  {
    const auto draw = [this]
    { return _hasLatency ? static_cast<int64_t>(10 * pick(8)) : 0; };
    if (pick(5) == 0)
    {
      _sim.exec.setSubmitAckLatency(draw(), 0);
      _sim.exec.setCancelAckLatency(draw(), 0);
      _sim.exec.setReplaceAckLatency(draw(), 0);
    }
  }

  void market()
  {
    const double price = 97.0 + 0.5 * static_cast<double>(pick(7));
    switch (pick(3))
    {
      case 0:
        quietBook();
        break;
      case 1:
        _sim.print(110.0, 1.0);
        break;
      default:
        _sim.print(price, 0.5 * static_cast<double>(1 + pick(6)));
        break;
    }
  }

  // Everything that travels arrives, and then everything that rests trades.
  void finish()
  {
    _callbacks = 0;
    for (int i = 0; i < 6; ++i)
    {
      later(1000);
      quietBook();
    }
    _swept = ++_now;
    for (int i = 0; i < 20; ++i)
    {
      later(1000);
      _sim.levels({{50.0, 1000.0}}, {{60.0, 1000.0}});
    }
  }

  // The asks that `id` can stand for, the latest first.
  std::vector<size_t> named(OrderId id) const
  {
    std::vector<size_t> asks;
    for (size_t i = _asks.size(); i > 0; --i)
    {
      const Ask& ask = _asks[i - 1];
      const bool hasEnded = ask.order != kNone && _orders[ask.order].ended != kNever;
      if (ask.id == id && !ask.isOver && !ask.isRefused && !hasEnded)
      {
        asks.push_back(i - 1);
      }
    }
    return asks;
  }

  // The order an ask is for as far as the strategy can tell.
  size_t orderOf(size_t ask) const
  {
    while (_asks[ask].order == kNone && !_asks[ask].about.empty())
    {
      ask = _asks[ask].about.front();
    }
    return _asks[ask].order;
  }

  // An id for a request. Without latency requests arrive in the order they were
  // made, and an id stands for the last ask for it. With latency the strategy
  // cannot tell which of two orders has the id first, and does not name it.
  std::optional<OrderId> pickNamed()
  {
    const OrderId id = pickUsed();
    const std::vector<size_t> asks = named(id);
    const auto isForAnother = [&](size_t ask)
    { return orderOf(ask) != orderOf(asks.front()); };
    if (_hasLatency && std::ranges::any_of(asks, isForAnother))
    {
      return std::nullopt;
    }
    return id;
  }
  OrderId pickUsed()
  {
    const size_t back = pick(std::min<size_t>(4, _asks.size()));
    return _asks[_asks.size() - 1 - back].id;
  }

  Order make(OrderId id, uint64_t halves)
  {
    Order order = _sim.order(id, 0.5 * static_cast<double>(halves),
                             97.0 + 0.5 * static_cast<double>(pick(7)));
    order.clientOrderId = _asks.size() + 1;
    return order;
  }

  void submit()
  {
    if (_orders.size() == 5)
    {
      return;
    }
    const OrderId id = !_asks.empty() && pick(3) != 0 ? pickUsed() : _nextId++;
    const Order order = make(id, 6 + pick(18));
    _asks.push_back({.id = id,
                     .quantity = order.quantity.raw(),
                     .made = ++_now,
                     .isSubmit = true,
                     .order = _orders.size()});
    const size_t ask = _asks.size() - 1;
    _orders.push_back({.last = ask});
    _sim.exec.submitOrder(order);
  }

  void replace()
  {
    const std::optional<OrderId> old = pickNamed();
    if (!old || _asks.size() == 25)
    {
      return;
    }
    const uint64_t kind = pick(6);
    const OrderId id = kind == 0 ? *old : kind <= 3 ? pickUsed()
                                                    : _nextId++;
    const Order order = make(id, 1 + pick(24));
    _asks.push_back(
        {.id = id, .quantity = order.quantity.raw(), .made = ++_now, .about = named(*old)});
    _sim.exec.replaceOrder(*old, order);
  }

  void cancel()
  {
    if (pick(5) == 0)
    {
      Cancel all{.made = ++_now};
      for (size_t i = 0; i < _orders.size(); ++i)
      {
        if (_orders[i].ended == kNever)
        {
          all.orders.insert(i);
        }
      }
      _cancels.push_back(std::move(all));
      _sim.exec.cancelAllOrders(_sim.symbol);
      return;
    }
    if (const std::optional<OrderId> id = pickNamed())
    {
      _cancels.push_back({.made = ++_now, .about = named(*id)});
      _sim.exec.cancelOrder(*id);
    }
  }

  void request()
  {
    const uint64_t kind = pick(10);
    if (kind < 2)
    {
      submit();
    }
    else if (kind < 7)
    {
      replace();
    }
    else
    {
      cancel();
    }
  }

  void onEvent(const OrderEvent& ev)
  {
    ++_now;
    if (ev.status == OrderEventStatus::REPLACED ||
        ev.status == OrderEventStatus::REPLACE_REJECTED)
    {
      Ask& ask = _asks[ev.newOrder.clientOrderId - 1];
      ++ask.answers;
      ask.answer = ev.rejectReason;
      ask.isRefused = ev.status == OrderEventStatus::REPLACE_REJECTED;
      if (!ask.isRefused)
      {
        ask.order = _asks[ev.order.clientOrderId - 1].order;
        ASSERT_NE(ask.order, kNone) << describe(ev) << " of an order that is not there";
        Placed& order = _orders[ask.order];
        _asks[order.last].isOver = true;
        order.last = static_cast<size_t>(ev.newOrder.clientOrderId - 1);
      }
    }
    else if (ev.fillQty.raw() > 0 || isTerminal(ev))
    {
      Ask& ask = _asks[ev.order.clientOrderId - 1];
      ASSERT_NE(ask.order, kNone) << describe(ev) << " of an order that is not there";
      Placed& order = _orders[ask.order];
      if (ev.fillQty.raw() > 0)
      {
        order.fills.push_back({_now, ev.fillQty.raw()});
      }
      if (isTerminal(ev))
      {
        EXPECT_EQ(order.ended, kNever) << describe(ev) << " is a second end";
        order.ended = _now;
        order.how = ev.status;
        ask.isRefused = ev.status == OrderEventStatus::REJECTED;
      }
    }
    if (_callbacks > 0 && _depth < 3 && pick(_callbacks) == 0)
    {
      ++_depth;
      if (pick(4) == 0)
      {
        later(static_cast<int64_t>(10 * pick(4)));
        market();
      }
      else
      {
        request();
      }
      --_depth;
    }
  }

  // The order that was meant, nothing when there was none. With latency a
  // request goes with the first of the replaces that bring the id, and it is not
  // certain which that was once one of them is refused.
  struct Meant
  {
    size_t order{kNone};
    bool isCertain{true};
  };
  Meant meant(const std::vector<size_t>& asks) const
  {
    const auto isRefused = [this](size_t ask)
    { return _asks[ask].isRefused; };
    const bool isCertain =
        !_hasLatency || asks.size() < 2 || std::ranges::none_of(asks, isRefused);
    const auto stands = std::ranges::find_if_not(asks, isRefused);
    if (stands == asks.end())
    {
      return {.isCertain = isCertain};
    }
    // A replace without an answer went with the order it was for.
    const Ask& ask = _asks[*stands];
    const Meant target = ask.order != kNone ? Meant{ask.order} : meant(ask.about);
    return {.order = target.order, .isCertain = isCertain && target.isCertain};
  }

  int64_t soldSince(const Placed& order, int when) const
  {
    int64_t sold = 0;
    for (const Fill& fill : order.fills)
    {
      sold += fill.at > when ? fill.quantity : 0;
    }
    return sold;
  }

  void check()
  {
    std::set<size_t> mayEnd;
    for (const Cancel& cancel : _cancels)
    {
      std::set<size_t> orders = cancel.orders;
      if (!cancel.about.empty())
      {
        const Meant target = meant(cancel.about);
        for (const size_t ask : cancel.about)
        {
          if (!target.isCertain && _asks[ask].order != kNone)
          {
            mayEnd.insert(_asks[ask].order);
          }
        }
        if (target.isCertain && target.order != kNone)
        {
          orders.insert(target.order);
          _cancelsOfOrdersToCome +=
              _asks[cancel.about.front()].made < cancel.made && !_asks[cancel.about.front()].isSubmit;
        }
      }
      for (const size_t i : orders)
      {
        mayEnd.insert(i);
        EXPECT_LT(_orders[i].ended, _swept) << "a cancel of order " << i << " is lost";
      }
    }
    for (size_t i = 0; i < _orders.size(); ++i)
    {
      const Placed& order = _orders[i];
      SCOPED_TRACE("order " + std::to_string(i) + ", " + nameOf(order.how));
      ASSERT_NE(order.ended, kNever) << "it is still there";
      const Ask& last = _asks[order.last];
      const int64_t sold = soldSince(order, last.isSubmit ? 0 : last.made);
      const bool isDone = sold >= last.quantity;
      if (order.how == OrderEventStatus::FILLED)
      {
        EXPECT_EQ(sold, last.quantity) << "it trades what the last replace asks for";
      }
      if (order.how == OrderEventStatus::CANCELED && !isDone)
      {
        EXPECT_TRUE(mayEnd.contains(i)) << "nobody cancelled it";
      }
    }
    for (const Ask& ask : _asks)
    {
      if (ask.isSubmit)
      {
        continue;
      }
      SCOPED_TRACE("the replace to " + std::to_string(ask.id) + ", made at " +
                   std::to_string(ask.made));
      EXPECT_EQ(ask.answers, 1);
      const Meant target = meant(ask.about);
      if (!target.isCertain)
      {
        continue;
      }
      if (ask.order != kNone)
      {
        EXPECT_EQ(ask.order, target.order) << "it changed another order";
        ++_replacesInForce;
      }
      if (target.order == kNone || _orders[target.order].ended > _swept)
      {
        EXPECT_EQ(ask.answer == "unknown_order", target.order == kNone) << ask.answer;
      }
    }
  }

  std::mt19937_64 _random;
  SidedSimulator _sim;
  bool _hasLatency{false};
  uint64_t _callbacks{0};  // one event in so many has a request, 0 for none
  int _depth{0};
  int64_t _at{0};
  int _now{0};  // counts requests and events
  int _swept{kNever};
  OrderId _nextId{1000};
  std::vector<Ask> _asks;
  std::vector<Placed> _orders;
  std::vector<Cancel> _cancels;
  size_t _cancelsOfOrdersToCome{0};
  size_t _replacesInForce{0};
};
}  // namespace

TEST(RequestTargetRandom, EveryRequestReachesTheOrderItWasMadeFor)
{
  constexpr uint64_t kHistories = 20000;
  size_t cancelsOfOrdersToCome = 0;
  size_t replacesInForce = 0;
  for (uint64_t seed = 0; seed < kHistories; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    RandomIds run(seed);
    run.run();
    if (HasFailure())
    {
      return;
    }
    cancelsOfOrdersToCome += run.cancelsOfOrdersToCome();
    replacesInForce += run.replacesInForce();
  }
  EXPECT_GT(cancelsOfOrdersToCome, kHistories / 6);
  EXPECT_GT(replacesInForce, kHistories);
}
