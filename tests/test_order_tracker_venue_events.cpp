/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the private stream of a venue says of an order, before, between and
 * after the answers to the requests.
 */

#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order_tracker.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

using Status = OrderEventStatus;

constexpr Status kEnds[] = {Status::FILLED, Status::CANCELED, Status::REJECTED, Status::EXPIRED};

Quantity qty(double v) { return Quantity::fromDouble(v); }

Order makeOrder(OrderId id, double quantity = 1.0)
{
  Order order;
  order.id = id;
  order.symbol = 7;
  order.side = Side::BUY;
  order.price = Price::fromDouble(100.0);
  order.quantity = qty(quantity);
  return order;
}

// `total` is all that the order has filled, zero when the venue does not say.
OrderEvent said(Status status, double total = 0, double fill = 0)
{
  OrderEvent ev;
  ev.status = status;
  ev.order = makeOrder(1);
  ev.order.filledQuantity = qty(total);
  ev.fillQty = qty(fill);
  return ev;
}

void expectOrder(const OrderTracker& tracker, OrderId id, Status status, double filled,
                 const std::string& exchangeId)
{
  const auto state = tracker.get(id);
  ASSERT_TRUE(state.has_value()) << "no order " << id;
  EXPECT_EQ(state->status, status);
  EXPECT_EQ(state->localOrder.id, id);
  EXPECT_EQ(state->filled, qty(filled));
  EXPECT_EQ(state->exchangeOrderId, exchangeId);
}

std::string name(Status status) { return "status " + std::to_string(static_cast<int>(status)); }

}  // namespace

TEST(OrderTrackerVenueEvents, OnlyFillsAndEndsChangeAnOrder)
{
  struct Case
  {
    Status said;
    Status expected;
    double filled;
  };
  const Case cases[] = {
      {Status::PARTIALLY_FILLED, Status::PARTIALLY_FILLED, 0.3},
      {Status::FILLED, Status::FILLED, 0.3},
      {Status::CANCELED, Status::CANCELED, 0.3},
      {Status::REJECTED, Status::REJECTED, 0.3},
      {Status::EXPIRED, Status::EXPIRED, 0.3},
      {Status::NEW, Status::SUBMITTED, 0},
      {Status::SUBMITTED, Status::SUBMITTED, 0},
      {Status::ACCEPTED, Status::SUBMITTED, 0},
      {Status::PENDING_CANCEL, Status::SUBMITTED, 0},
      {Status::REPLACED, Status::SUBMITTED, 0},
      {Status::PENDING_TRIGGER, Status::SUBMITTED, 0},
      {Status::TRIGGERED, Status::SUBMITTED, 0},
      {Status::TRAILING_UPDATED, Status::SUBMITTED, 0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(name(c.said));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));

    tracker.onVenueEvent(said(c.said, 0.3, 0.3), "ex-1", 1);

    expectOrder(tracker, 1, c.expected, c.filled, "ex-1");
  }
}

TEST(OrderTrackerVenueEvents, TheVenueIdSaysWhichOrderItIs)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), "ex-2"));

  // The client id is that of another order, or there is none.
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3), "ex-1", 2);
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.4), "ex-2", std::nullopt);

  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");
  expectOrder(tracker, 2, Status::PARTIALLY_FILLED, 0.4, "ex-2");
}

TEST(OrderTrackerVenueEvents, AnOrderWithoutAVenueIdGetsTheOneOfItsFirstEvent)
{
  // An event that changes nothing else gives the id too.
  for (const Status status : {Status::SUBMITTED, Status::PARTIALLY_FILLED, Status::CANCELED})
  {
    SCOPED_TRACE(name(status));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));

    tracker.onVenueEvent(said(status, 0.3), "ex-1", 1);

    expectOrder(tracker, 1, status, status == Status::SUBMITTED ? 0 : 0.3, "ex-1");
    EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("ex-1"), std::optional<OrderId>(1));
  }
}

TEST(OrderTrackerVenueEvents, EventsOfOtherOrdersChangeNothing)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), ""));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(3), ""));
  ASSERT_TRUE(tracker.onRejected(3, "refused"));

  tracker.onVenueEvent(said(Status::FILLED, 1), "", 1);
  tracker.onVenueEvent(said(Status::FILLED, 1), "", 2);
  tracker.onVenueEvent(said(Status::FILLED, 1), "ex-9", std::nullopt);
  tracker.onVenueEvent(said(Status::FILLED, 1), "ex-9", 9);
  // Order 1 has another venue id, and order 3 is over.
  tracker.onVenueEvent(said(Status::FILLED, 1), "ex-9", 1);
  tracker.onVenueEvent(said(Status::FILLED, 1), "ex-9", 3);

  expectOrder(tracker, 1, Status::SUBMITTED, 0, "ex-1");
  expectOrder(tracker, 2, Status::SUBMITTED, 0, "");
  expectOrder(tracker, 3, Status::REJECTED, 0, "");
  EXPECT_EQ(tracker.totalOrderCount(), 3u);
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("ex-9").has_value());
}

TEST(OrderTrackerVenueEvents, TheTotalOfTheVenueIsWhatHasFilled)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));

  // What is new does not count when there is a total, and a total that comes
  // twice or late does not count either.
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3, 0.1), "ex-1", 1);
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3, 0.3), "ex-1", 1);
  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.2, 0.2), "ex-1", 1);
  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");

  tracker.onVenueEvent(said(Status::CANCELED, 0.5), "ex-1", 1);
  expectOrder(tracker, 1, Status::CANCELED, 0.5, "ex-1");
}

TEST(OrderTrackerVenueEvents, WithoutATotalTheFillsAreAddedUp)
{
  struct Case
  {
    Status end;
    double fill;
    double filled;
  };
  const Case cases[] = {
      {Status::FILLED, 0.5, 1.0},
      // A part of the fills was missed, or the order filled more than its size.
      {Status::FILLED, 0.1, 1.0},
      {Status::FILLED, 0, 1.0},
      {Status::FILLED, 0.7, 1.2},
      {Status::CANCELED, 0, 0.5},
      {Status::EXPIRED, 0, 0.5},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(name(c.end) + ", " + std::to_string(c.fill));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0, 0.2), "ex-1", 1);
    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0, 0.3), "ex-1", 1);
    expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.5, "ex-1");

    tracker.onVenueEvent(said(c.end, 0, c.fill), "ex-1", 1);

    expectOrder(tracker, 1, c.end, c.filled, "ex-1");
  }
}

TEST(OrderTrackerVenueEvents, AnOrderIsOverWhenTheVenueSaysSo)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));

  // The venue has the new size already, the answer to the amend is on its way.
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", 1);
  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 1, "ex-1");
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1.5), "ex-1", 1);
  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 1.5, "ex-1");
  EXPECT_TRUE(tracker.isActive(1));

  const TimePoint before = now();
  tracker.onVenueEvent(said(Status::FILLED, 2), "ex-1", 1);
  EXPECT_GE(tracker.get(1)->lastUpdate, before);
  expectOrder(tracker, 1, Status::FILLED, 2, "ex-1");
}

TEST(OrderTrackerVenueEvents, NothingComesAfterTheEnd)
{
  for (const Status end : kEnds)
  {
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    tracker.onVenueEvent(said(end, 0.5), "ex-1", 1);
    const auto over = tracker.get(1);

    for (const Status later : {Status::PARTIALLY_FILLED, Status::FILLED, Status::CANCELED,
                               Status::REJECTED, Status::EXPIRED})
    {
      SCOPED_TRACE(name(end) + ", then " + name(later));
      tracker.onVenueEvent(said(later, 0.8), "ex-1", 1);
      expectOrder(tracker, 1, end, 0.5, "ex-1");
    }
    EXPECT_EQ(tracker.get(1)->lastUpdate, over->lastUpdate);
  }
}

// The answer to a cancel says that the venue took the request. What the order
// filled before that can come after it.
TEST(OrderTrackerVenueEvents, WhatFilledBeforeACancelCountsAfterItsAnswer)
{
  const std::pair<Status, bool (OrderTracker::*)(OrderId)> closings[] = {
      {Status::CANCELED, &OrderTracker::onCanceled}, {Status::EXPIRED, &OrderTracker::onExpired}};
  for (const auto& [closed, close] : closings)
  {
    for (const Status end : kEnds)
    {
      SCOPED_TRACE(name(closed) + ", then " + name(end));
      OrderTracker tracker;
      ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
      ASSERT_TRUE((tracker.*close)(1));

      // A fill does not open the order again.
      tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3), "ex-1", 1);
      expectOrder(tracker, 1, closed, 0.3, "ex-1");
      tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.4), "ex-1", 1);
      expectOrder(tracker, 1, closed, 0.4, "ex-1");

      tracker.onVenueEvent(said(end, 0.5), "ex-1", 1);
      expectOrder(tracker, 1, end, 0.5, "ex-1");
      tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.8), "ex-1", 1);
      expectOrder(tracker, 1, end, 0.5, "ex-1");
    }
  }
}

TEST(OrderTrackerVenueEvents, WhatFilledBeforeAReplaceCountsOnTheOldOrder)
{
  for (const Status end : kEnds)
  {
    SCOPED_TRACE(name(end));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2), "ex-2"));

    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3), "ex-1", 1);
    expectOrder(tracker, 1, Status::REPLACED, 0.3, "ex-1");
    tracker.onVenueEvent(said(end, 0.5), "ex-1", 1);
    expectOrder(tracker, 1, Status::REPLACED, 0.5, "ex-1");
    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.8), "ex-1", 1);
    expectOrder(tracker, 1, Status::REPLACED, 0.5, "ex-1");

    expectOrder(tracker, 2, Status::SUBMITTED, 0, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, WhatFilledBeforeACancelCountsAfterAnAmend)
{
  for (const OrderId newId : {OrderId{1}, OrderId{2}})
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    ASSERT_TRUE(tracker.onCanceled(1));
    ASSERT_TRUE(tracker.onAmended(1, makeOrder(newId, 3.0), ""));

    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", 1);
    expectOrder(tracker, newId, Status::CANCELED, 1, "ex-1");
    tracker.onVenueEvent(said(Status::FILLED, 3), "ex-1", 1);
    expectOrder(tracker, newId, Status::FILLED, 3, "ex-1");
  }
}

// The cancel or the replace named the order by its client id, and the answer to
// the submit is still on its way.
TEST(OrderTrackerVenueEvents, AClosedOrderWithoutAVenueIdGetsTheOneOfItsFirstEvent)
{
  for (const bool isReplaced : {false, true})
  {
    SCOPED_TRACE(isReplaced ? "replaced" : "canceled");
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
    ASSERT_TRUE(isReplaced ? tracker.onReplaced(1, makeOrder(2), "ex-2") : tracker.onCanceled(1));

    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3), "ex-1", 1);

    expectOrder(tracker, 1, isReplaced ? Status::REPLACED : Status::CANCELED, 0.3, "ex-1");
    EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("ex-1"), std::optional<OrderId>(1));
  }
}

// Order 1 is canceled while its replacement under the same id is on its way. The
// event is about the one or the other, and the answer tells which.
TEST(OrderTrackerVenueEvents, AnEventOfAClosedOrderOrOfItsReplacementIsKept)
{
  for (const bool isReplaced : {true, false})
  {
    SCOPED_TRACE(isReplaced ? "replaced" : "refused");
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
    tracker.onPendingReplace(1);
    ASSERT_TRUE(tracker.onCanceled(1));
    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.5), "ex-x", 1);

    if (isReplaced)
    {
      ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1, 3.0), "ex-x"));
      expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.5, "ex-x");
    }
    else
    {
      tracker.onReplaceRejected(1);
      expectOrder(tracker, 1, Status::CANCELED, 0.5, "ex-x");
    }
  }
}

TEST(OrderTrackerVenueEvents, ARejectedOrderStaysAsItIs)
{
  for (const Status later : {Status::PARTIALLY_FILLED, Status::FILLED, Status::CANCELED})
  {
    SCOPED_TRACE(name(later));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    ASSERT_TRUE(tracker.onRejected(1, "refused"));
    tracker.onVenueEvent(said(later, 0.5), "ex-1", 1);
    expectOrder(tracker, 1, Status::REJECTED, 0, "ex-1");
  }
}

// FILLED can be the count of this process: after onFilled(), or after an amend
// to what the order has filled.
TEST(OrderTrackerVenueEvents, AnOrderFullByTheCountIsStillOpenToTheVenue)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 2.0), "ex-1"));
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", 1);
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(1, 1.0), ""));
  expectOrder(tracker, 1, Status::FILLED, 1, "ex-1");

  // The same fill once more is no news.
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", 1);
  expectOrder(tracker, 1, Status::FILLED, 1, "ex-1");

  // The venue has not made the change, and the order goes on.
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1.5), "ex-1", 1);
  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 1.5, "ex-1");
  tracker.onVenueEvent(said(Status::FILLED, 2), "ex-1", 1);
  expectOrder(tracker, 1, Status::FILLED, 2, "ex-1");
}

TEST(OrderTrackerVenueEvents, AnAmendDoesNotOpenAnOrderTheVenueHasEnded)
{
  for (const Status end : kEnds)
  {
    for (const OrderId newId : {OrderId{1}, OrderId{2}})
    {
      for (const bool isFullBefore : {false, true})
      {
        SCOPED_TRACE(name(end) + ", id " + std::to_string(newId) +
                     (isFullBefore ? ", full by the count before" : ""));
        OrderTracker tracker;
        ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
        if (isFullBefore)
        {
          ASSERT_TRUE(tracker.onFilled(1, qty(1)));
        }
        tracker.onVenueEvent(said(end, 1), "ex-1", 1);

        EXPECT_TRUE(tracker.onAmended(1, makeOrder(newId, 3.0), ""));

        expectOrder(tracker, newId, end, 1, "ex-1");
        EXPECT_EQ(tracker.activeOrderCount(), 0u);

        // And neither does the next one.
        EXPECT_TRUE(tracker.onAmended(newId, makeOrder(newId, 4.0), ""));
        expectOrder(tracker, newId, end, 1, "ex-1");
      }
    }
  }
}

TEST(OrderTrackerVenueEvents, TheNextOrderUnderARejectedIdStartsAnew)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  tracker.onVenueEvent(said(Status::REJECTED), "ex-1", 1);

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-2"));
  ASSERT_TRUE(tracker.onFilled(1, qty(1)));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(1, 3.0), ""));

  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 1, "ex-2");
}

namespace
{

// Order 1 of size 1, 0.3 of it filled, with a request on its way to put an order
// of size 3 in its place.
struct Replacing
{
  OrderTracker tracker;
  OrderId newId;

  explicit Replacing(OrderId newId, size_t capacity = 16) : tracker(capacity), newId(newId)
  {
    EXPECT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.3), "ex-1", 1);
    tracker.onPendingReplace(newId);
  }

  void say(Status status, double total, const std::string& exchangeId = "ex-2")
  {
    tracker.onVenueEvent(said(status, total), exchangeId, newId);
  }

  bool accept(const std::string& exchangeId = "ex-2")
  {
    return tracker.onReplaced(1, makeOrder(newId, 3.0), exchangeId);
  }
};

constexpr OrderId kNewIds[] = {1, 2};

}  // namespace

TEST(OrderTrackerVenueEvents, WhatIsSaidOfTheNewOrderWaitsForTheAnswer)
{
  struct Case
  {
    std::vector<std::pair<Status, double>> frames;
    Status status;
    double filled;
  };
  const Case cases[] = {
      {{}, Status::SUBMITTED, 0},
      {{{Status::SUBMITTED, 0}}, Status::SUBMITTED, 0},
      {{{Status::PARTIALLY_FILLED, 1}}, Status::PARTIALLY_FILLED, 1},
      {{{Status::PARTIALLY_FILLED, 1}, {Status::PARTIALLY_FILLED, 2}}, Status::PARTIALLY_FILLED, 2},
      {{{Status::PARTIALLY_FILLED, 1}, {Status::FILLED, 3}}, Status::FILLED, 3},
      {{{Status::FILLED, 3}, {Status::PARTIALLY_FILLED, 1}}, Status::FILLED, 3},
      {{{Status::PARTIALLY_FILLED, 1}, {Status::CANCELED, 1}}, Status::CANCELED, 1},
      {{{Status::REJECTED, 0}}, Status::REJECTED, 0},
      {{{Status::EXPIRED, 0}}, Status::EXPIRED, 0},
  };
  for (const Case& c : cases)
  {
    for (const OrderId newId : kNewIds)
    {
      SCOPED_TRACE(std::to_string(c.frames.size()) + " frames, " + name(c.status) + ", id " +
                   std::to_string(newId));
      Replacing r(newId);
      for (const auto& [status, total] : c.frames)
      {
        r.say(status, total);
      }
      // The order it replaces is as it was, and no entry has been added.
      expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");
      EXPECT_EQ(r.tracker.totalOrderCount(), 1u);

      EXPECT_TRUE(r.accept());

      expectOrder(r.tracker, newId, c.status, c.filled, "ex-2");
      EXPECT_EQ(r.tracker.get(newId)->localOrder.quantity, qty(3));
    }
  }
}

TEST(OrderTrackerVenueEvents, FillsBeforeAndAfterTheAnswerAreOneTotal)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    // This venue gives no total.
    r.tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0, 1), "ex-2", newId);
    ASSERT_TRUE(r.accept());
    r.tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0, 1), "ex-2", newId);
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 2, "ex-2");
    r.tracker.onVenueEvent(said(Status::FILLED, 0, 1), "ex-2", newId);
    expectOrder(r.tracker, newId, Status::FILLED, 3, "ex-2");
  }
}

// The size is that of the new order, although its entry is not there yet.
TEST(OrderTrackerVenueEvents, AnOrderFullBeforeTheAnswerHasItsOwnSizeFilled)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    OrderEvent full = said(Status::FILLED);
    full.order = makeOrder(newId, 3.0);
    r.tracker.onVenueEvent(full, "ex-2", newId);

    ASSERT_TRUE(r.accept());

    expectOrder(r.tracker, newId, Status::FILLED, 3, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, AnAmendDoesNotEndTheWait)
{
  Replacing r(1);
  r.say(Status::PARTIALLY_FILLED, 1);
  ASSERT_TRUE(r.tracker.onAmended(1, makeOrder(1, 2.0), ""));
  expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");

  ASSERT_TRUE(r.accept());
  expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 1, "ex-2");
}

TEST(OrderTrackerVenueEvents, OnlyTheOrderOfTheAnswerIsTaken)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.say(Status::FILLED, 3, "ex-7");
    r.say(Status::PARTIALLY_FILLED, 1);

    ASSERT_TRUE(r.accept());

    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, TheOldOrderCanEndBeforeTheAnswer)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.tracker.onVenueEvent(said(Status::CANCELED, 0.3), "ex-1", 1);
    r.say(Status::PARTIALLY_FILLED, 1);
    expectOrder(r.tracker, 1, Status::CANCELED, 0.3, "ex-1");

    ASSERT_TRUE(r.accept());

    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
    // The end of the old one comes once more.
    r.tracker.onVenueEvent(said(Status::CANCELED, 0.3), "ex-1", 1);
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, ARefusedReplaceForgetsWhatWasSaid)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.say(Status::FILLED, 3);
    r.tracker.onReplaceRejected(newId);
    expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");

    // Nothing is waited for now.
    r.say(Status::FILLED, 3);
    r.tracker.onPendingReplace(newId);
    ASSERT_TRUE(r.accept());

    expectOrder(r.tracker, newId, Status::SUBMITTED, 0, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, EachOfTwoRequestsHasItsOwnEnd)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.tracker.onPendingReplace(newId);
    r.say(Status::PARTIALLY_FILLED, 1);

    r.tracker.onReplaceRejected(newId);
    ASSERT_TRUE(r.accept());
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, AReplaceThatCannotBeEnteredEndsTheWaitToo)
{
  // Order 2 is live by the time of the answer.
  Replacing r(2);
  ASSERT_TRUE(r.tracker.onSubmitted(makeOrder(2), "ex-5"));
  r.say(Status::FILLED, 3);
  EXPECT_FALSE(r.accept());
  expectOrder(r.tracker, 2, Status::SUBMITTED, 0, "ex-5");

  ASSERT_TRUE(r.tracker.onRejected(2, "refused"));
  ASSERT_TRUE(r.tracker.onReplaced(1, makeOrder(2, 3.0), "ex-2"));
  expectOrder(r.tracker, 2, Status::SUBMITTED, 0, "ex-2");
}

TEST(OrderTrackerVenueEvents, AnAnswerNobodyWaitsForIsHarmless)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  tracker.onReplaceRejected(1);
  tracker.onReplaceRejected(2);
  tracker.onVenueEvent(said(Status::FILLED, 3), "ex-2", 2);
  EXPECT_EQ(tracker.totalOrderCount(), 1u);

  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2, 3.0), "ex-2"));
  expectOrder(tracker, 2, Status::SUBMITTED, 0, "ex-2");
}

// Two orders without a venue id are not the same order.
TEST(OrderTrackerVenueEvents, AReplacementWithoutAVenueIdStartsAnew)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
  ASSERT_TRUE(tracker.onFilled(1, qty(0.3)));

  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1, 3.0), ""));

  expectOrder(tracker, 1, Status::SUBMITTED, 0, "");
}

// The answer to the order was lost, so it has no venue id, and the first event
// under its client id is about the order that replaced it.
TEST(OrderTrackerVenueEvents, AnOrderWithoutAVenueIdCanGetThatOfItsReplacement)
{
  struct Case
  {
    Status said;
    double total;
  };
  for (const Case& c : {Case{Status::PARTIALLY_FILLED, 1}, Case{Status::FILLED, 3},
                        Case{Status::CANCELED, 1}})
  {
    SCOPED_TRACE(name(c.said));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
    tracker.onPendingReplace(1);
    tracker.onVenueEvent(said(c.said, c.total), "ex-2", 1);

    ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1, 3.0), "ex-2"));

    expectOrder(tracker, 1, c.said, c.total, "ex-2");
  }
}

// The stream and the answer are on two threads, and the answer gives the order
// a new local id.
TEST(OrderTrackerVenueEvents, NoFillIsLostWhileTheOrderGetsANewId)
{
  constexpr OrderId kOrders = 5000;
  OrderTracker tracker(2 * kOrders);
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(id), "ex-" + std::to_string(id)));
  }

  std::thread stream(
      [&tracker]
      {
        for (OrderId id = 1; id <= kOrders; ++id)
        {
          tracker.onVenueEvent(said(Status::FILLED, 2), "ex-" + std::to_string(id), id);
        }
      });
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    ASSERT_TRUE(tracker.onAmended(id, makeOrder(id + kOrders, 2.0), ""));
  }
  stream.join();

  for (OrderId id = 1; id <= kOrders; ++id)
  {
    expectOrder(tracker, id + kOrders, Status::FILLED, 2, "ex-" + std::to_string(id));
  }
  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}
