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
    const auto amendment = tracker.onAmended(1, makeOrder(newId, 3.0), "");
    ASSERT_TRUE(amendment.has_value());
    EXPECT_TRUE(amendment->isOver);

    tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", 1);
    expectOrder(tracker, 1, Status::CANCELED, 1, "ex-1");
    tracker.onVenueEvent(said(Status::FILLED, 3), "ex-1", 1);
    expectOrder(tracker, 1, Status::FILLED, 3, "ex-1");
    EXPECT_EQ(tracker.totalOrderCount(), 1u);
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

// FILLED can be the count of onFilled(), against a size that the venue has
// changed since.
TEST(OrderTrackerVenueEvents, AnOrderFullByTheCountIsStillOpenToTheVenue)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 1.0), "ex-1"));
  ASSERT_TRUE(tracker.onFilled(1, qty(1)));
  expectOrder(tracker, 1, Status::FILLED, 1, "ex-1");

  // The same fill once more is no news.
  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", 1);
  expectOrder(tracker, 1, Status::FILLED, 1, "ex-1");

  // The venue has a bigger order than the one here, and it goes on.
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

        // Nor does the next one.
        for (const double size : {3.0, 4.0})
        {
          const auto amendment = tracker.onAmended(1, makeOrder(newId, size), "");
          ASSERT_TRUE(amendment.has_value());
          EXPECT_TRUE(amendment->isOver);
          EXPECT_EQ(amendment->order.id, 1u);
          EXPECT_EQ(amendment->order.quantity, qty(1));
          EXPECT_EQ(amendment->order.filledQuantity, qty(1));
          EXPECT_EQ(amendment->newOrder.id, newId);

          expectOrder(tracker, 1, end, 1, "ex-1");
          EXPECT_EQ(tracker.get(1)->localOrder.quantity, qty(1));
          EXPECT_EQ(tracker.totalOrderCount(), 1u);
          EXPECT_EQ(tracker.activeOrderCount(), 0u);
        }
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

constexpr OrderId kNewIds[] = {1, 2};

// Order 1 of size 1, 0.3 of it filled, with a request on its way to put an order
// of size 3 in its place.
struct Replacing
{
  OrderTracker tracker;
  OrderId newId;
  std::string text;

  explicit Replacing(OrderId newId)
      : tracker(16), newId(newId), text(newId == 1 ? "1-1" : std::to_string(newId))
  {
    EXPECT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "1"));
    sayOld(Status::PARTIALLY_FILLED, 0.3);
    EXPECT_TRUE(tracker.onPendingReplace(1, makeOrder(newId, 3.0), text));
  }

  VenueReport sayOld(Status status, double total)
  {
    return tracker.onVenueEvent(said(status, total), "ex-1", 1, "1");
  }

  VenueReport say(Status status, double total, double fill = 0)
  {
    return tracker.onVenueEvent(said(status, total, fill), "ex-2", newId, text);
  }

  // The answer to the request, which has to be known.
  ReplaceAnswer accept() { return answered(tracker.onReplaceAccepted(text, "ex-2")); }
  ReplaceAnswer refuse() { return answered(tracker.onReplaceRefused(text)); }

  ReplaceAnswer answered(std::optional<ReplaceAnswer> answer)
  {
    EXPECT_TRUE(answer.has_value());
    EXPECT_FALSE(tracker.isReplacePending(text));
    return answer.value_or(ReplaceAnswer{});
  }
};

void expectReplaced(const Order& order, const Order& newOrder, OrderId newId)
{
  EXPECT_EQ(order.id, 1u);
  EXPECT_EQ(order.quantity, qty(1));
  EXPECT_EQ(order.filledQuantity, qty(0.3));
  EXPECT_EQ(newOrder.id, newId);
  EXPECT_EQ(newOrder.quantity, qty(3));
}

using Action = VenueReport::Action;

}  // namespace

// The stream and the answer are on two connections, and either can be first.
TEST(OrderTrackerVenueEvents, TheFirstReportOfAReplacementMakesIt)
{
  struct Case
  {
    std::vector<std::pair<Status, double>> frames;
    Status status;
    double filled;
  };
  const Case cases[] = {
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
      EXPECT_TRUE(r.tracker.isReplacePending(r.text));
      bool isFirst = true;
      for (const auto& [status, total] : c.frames)
      {
        const VenueReport report = r.say(status, total);
        EXPECT_EQ(report.action, Action::Publish);
        EXPECT_EQ(report.id, std::optional<OrderId>(newId));
        ASSERT_EQ(report.replaced.has_value(), isFirst);
        if (isFirst)
        {
          expectReplaced(report.replaced->first, report.replaced->second, newId);
        }
        isFirst = false;
        EXPECT_FALSE(r.tracker.isReplacePending(r.text));
      }
      expectOrder(r.tracker, newId, c.status, c.filled, "ex-2");

      const ReplaceAnswer answer = r.accept();

      EXPECT_FALSE(answer.isNews);
      EXPECT_FALSE(answer.toCancel.has_value());
      expectOrder(r.tracker, newId, c.status, c.filled, "ex-2");
      EXPECT_EQ(r.tracker.get(newId)->localOrder.quantity, qty(3));
      if (newId != 1)
      {
        expectOrder(r.tracker, 1, Status::REPLACED, 0.3, "ex-1");
      }
      EXPECT_EQ(r.tracker.totalOrderCount(), newId);
    }
  }
}

TEST(OrderTrackerVenueEvents, TheAnswerMakesTheReplacementWhenItIsFirst)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");

    const ReplaceAnswer answer = r.accept();

    EXPECT_TRUE(answer.isNews);
    expectReplaced(answer.order, answer.newOrder, newId);
    expectOrder(r.tracker, newId, Status::SUBMITTED, 0, "ex-2");
    EXPECT_EQ(r.tracker.get(newId)->clientOrderId, r.text);

    const VenueReport report = r.say(Status::PARTIALLY_FILLED, 1);
    EXPECT_FALSE(report.replaced.has_value());
    EXPECT_EQ(report.action, Action::Publish);
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");

    EXPECT_FALSE(r.tracker.onReplaceAccepted(r.text, "ex-2").has_value());
    EXPECT_FALSE(r.tracker.onReplaceRefused(r.text).has_value());
  }
}

TEST(OrderTrackerVenueEvents, FillsBeforeAndAfterTheAnswerAreOneTotal)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    // This venue gives no total.
    r.say(Status::PARTIALLY_FILLED, 0, 1);
    r.accept();
    r.say(Status::PARTIALLY_FILLED, 0, 1);
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 2, "ex-2");
    r.say(Status::FILLED, 0, 1);
    expectOrder(r.tracker, newId, Status::FILLED, 3, "ex-2");
  }
}

// The size is that of the new order, although its entry was not there yet.
TEST(OrderTrackerVenueEvents, AnOrderFullBeforeTheAnswerHasItsOwnSizeFilled)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    OrderEvent full = said(Status::FILLED);
    full.order = makeOrder(newId, 3.0);
    r.tracker.onVenueEvent(full, "ex-2", newId, r.text);

    r.accept();

    expectOrder(r.tracker, newId, Status::FILLED, 3, "ex-2");
  }
}

// CANCELED of the old order can be its replacement or a cancel. Only the answer
// tells.
TEST(OrderTrackerVenueEvents, TheEndOfAnOrderBeingReplacedIsHeld)
{
  for (const Status end : {Status::CANCELED, Status::EXPIRED})
  {
    for (const OrderId newId : kNewIds)
    {
      SCOPED_TRACE(name(end) + ", id " + std::to_string(newId));
      Replacing replaced(newId);
      EXPECT_EQ(replaced.sayOld(end, 0.3).action, Action::Hold);
      const ReplaceAnswer yes = replaced.accept();
      EXPECT_TRUE(yes.isNews);
      EXPECT_FALSE(yes.heldEnd.has_value());
      expectOrder(replaced.tracker, newId, Status::SUBMITTED, 0, "ex-2");

      Replacing refused(newId);
      EXPECT_EQ(refused.sayOld(end, 0.4).action, Action::Hold);
      const ReplaceAnswer no = refused.refuse();
      EXPECT_TRUE(no.isNews);
      EXPECT_EQ(no.order.id, 1u);
      EXPECT_EQ(no.order.filledQuantity, qty(0.4));
      ASSERT_TRUE(no.heldEnd.has_value());
      EXPECT_EQ(no.heldEnd->status, end);
      EXPECT_FALSE(no.toCancel.has_value());
      expectOrder(refused.tracker, 1, end, 0.4, "ex-1");
      EXPECT_EQ(refused.tracker.activeOrderCount(), 0u);
    }
  }
}

// A filled order is not replaced.
TEST(OrderTrackerVenueEvents, AFullOrderIsNotHeldForAReplace)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    EXPECT_EQ(r.sayOld(Status::FILLED, 1).action, Action::Publish);
    expectOrder(r.tracker, 1, Status::FILLED, 1, "ex-1");

    const ReplaceAnswer answer = r.refuse();

    EXPECT_TRUE(answer.isNews);
    EXPECT_FALSE(answer.heldEnd.has_value());
    expectOrder(r.tracker, 1, Status::FILLED, 1, "ex-1");
  }
}

// Once an order is replaced, only its fills are news, and they are not of the
// order that has its id now.
TEST(OrderTrackerVenueEvents, WhatComesLateOfAReplacedOrderChangesNoOther)
{
  for (const OrderId newId : kNewIds)
  {
    for (const bool isReportFirst : {false, true})
    {
      SCOPED_TRACE("id " + std::to_string(newId) + (isReportFirst ? ", report first" : ""));
      Replacing r(newId);
      if (isReportFirst)
      {
        r.say(Status::PARTIALLY_FILLED, 1);
      }
      r.accept();
      r.say(Status::PARTIALLY_FILLED, 1);

      for (const auto& [status, total] :
           {std::pair{Status::PARTIALLY_FILLED, 0.5}, std::pair{Status::CANCELED, 0.5}})
      {
        const VenueReport report = r.sayOld(status, total);
        EXPECT_EQ(report.action, Action::PublishFillOnly);
        EXPECT_EQ(report.id, std::optional<OrderId>(1));
        EXPECT_EQ(report.isOfEarlierOrder, newId == 1);
        EXPECT_FALSE(report.replaced.has_value());
      }
      EXPECT_FALSE(r.say(Status::PARTIALLY_FILLED, 1).isOfEarlierOrder);
      expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
      if (newId != 1)
      {
        expectOrder(r.tracker, 1, Status::REPLACED, 0.5, "ex-1");
      }
    }
  }
}

// The answer to order 1 was lost, and it is replaced before anything names it.
TEST(OrderTrackerVenueEvents, TheTextTellsAnOrderFromTheOneThatTookItsId)
{
  for (const bool isOfTheNew : {false, true})
  {
    SCOPED_TRACE(isOfTheNew ? "of the new one" : "of the old one");
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "", "1"));
    ASSERT_TRUE(tracker.onPendingReplace(1, makeOrder(1, 3.0), "1-1"));

    const VenueReport report = tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.5), "ex-x", 1,
                                                    isOfTheNew ? "1-1" : "1");

    EXPECT_EQ(report.action, Action::Publish);
    EXPECT_FALSE(report.isOfEarlierOrder);
    EXPECT_EQ(report.replaced.has_value(), isOfTheNew);
    expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.5, "ex-x");
    EXPECT_EQ(tracker.get(1)->localOrder.quantity, qty(isOfTheNew ? 3 : 1));

    const auto answer = tracker.onReplaceAccepted("1-1", isOfTheNew ? "ex-x" : "ex-2");
    ASSERT_TRUE(answer.has_value());
    EXPECT_EQ(answer->isNews, !isOfTheNew);
    expectOrder(tracker, 1, isOfTheNew ? Status::PARTIALLY_FILLED : Status::SUBMITTED,
                isOfTheNew ? 0.5 : 0, isOfTheNew ? "ex-x" : "ex-2");

    // The first order is heard of again, under a venue id that is new here.
    const VenueReport late =
        tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.6), "ex-late", 1, "1");
    EXPECT_EQ(late.action, Action::PublishFillOnly);
    EXPECT_TRUE(late.isOfEarlierOrder);
    EXPECT_EQ(tracker.get(1)->localOrder.quantity, qty(3));
    EXPECT_NE(tracker.get(1)->exchangeOrderId, "ex-late");
  }
}

// The cancel goes out for the order as it is, and it is the replacement that is
// left at the venue.
TEST(OrderTrackerVenueEvents, ACancelDuringAReplaceReachesTheReplacement)
{
  enum class Answer
  {
    None,
    Accepted,
    Refused,
  };
  for (const OrderId newId : kNewIds)
  {
    for (const Answer toCancel : {Answer::None, Answer::Accepted, Answer::Refused})
    {
      for (const bool isReportFirst : {false, true})
      {
        SCOPED_TRACE("id " + std::to_string(newId) + ", answer to the cancel " +
                     std::to_string(static_cast<int>(toCancel)) +
                     (isReportFirst ? ", report first" : ""));
        Replacing r(newId);
        const CancelRequest request = r.tracker.onCancelRequested(1);
        ASSERT_EQ(request.action, CancelRequest::Action::Send);
        EXPECT_EQ(request.order.exchangeOrderId, "ex-1");
        if (toCancel == Answer::Accepted)
        {
          EXPECT_TRUE(r.tracker.onCanceled(1, request.order.generation));
        }
        else if (toCancel == Answer::Refused)
        {
          EXPECT_FALSE(r.tracker.onCancelRefused(1, request.order.generation));
        }
        if (isReportFirst)
        {
          r.say(Status::SUBMITTED, 0);
        }

        const ReplaceAnswer answer = r.accept();

        EXPECT_EQ(answer.toCancel, std::optional<OrderId>(newId));
        expectOrder(r.tracker, newId, Status::SUBMITTED, 0, "ex-2");
        EXPECT_EQ(r.sayOld(Status::CANCELED, 0.3).action, Action::PublishFillOnly);
        if (newId != 1)
        {
          EXPECT_EQ(r.tracker.getStatus(1), Status::REPLACED);
        }
        if (toCancel == Answer::None)
        {
          // What the venue says of the cancel now is not of the new order.
          EXPECT_FALSE(r.tracker.onCanceled(1, request.order.generation));
          EXPECT_FALSE(r.tracker.onCancelRefused(1, request.order.generation));
          expectOrder(r.tracker, newId, Status::SUBMITTED, 0, "ex-2");
        }
      }
    }
  }
}

TEST(OrderTrackerVenueEvents, ACancelDuringARefusedReplaceStands)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing accepted(newId);
    CancelRequest request = accepted.tracker.onCancelRequested(1);
    ASSERT_TRUE(accepted.tracker.onCanceled(1, request.order.generation));
    EXPECT_FALSE(accepted.refuse().toCancel.has_value());
    expectOrder(accepted.tracker, 1, Status::CANCELED, 0.3, "ex-1");

    // The venue was busy with the replace: the cancel has to be sent again.
    Replacing refused(newId);
    request = refused.tracker.onCancelRequested(1);
    EXPECT_FALSE(refused.tracker.onCancelRefused(1, request.order.generation));
    EXPECT_EQ(refused.refuse().toCancel, std::optional<OrderId>(1));
    request = refused.tracker.onCancelRequested(1);
    EXPECT_EQ(request.action, CancelRequest::Action::Send);
    EXPECT_TRUE(refused.tracker.onCancelRefused(1, request.order.generation));

    // Its answer is still to come, and is published like any other.
    Replacing pending(newId);
    request = pending.tracker.onCancelRequested(1);
    EXPECT_FALSE(pending.refuse().toCancel.has_value());
    EXPECT_TRUE(pending.tracker.onCancelRefused(1, request.order.generation));
    expectOrder(pending.tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");
  }
}

TEST(OrderTrackerVenueEvents, ACancelOfAnOrderThatIsNotThereYetWaits)
{
  Replacing accepted(2);
  CancelRequest request = accepted.tracker.onCancelRequested(2);
  EXPECT_EQ(request.action, CancelRequest::Action::Wait);
  EXPECT_EQ(request.order.localOrder.id, 2u);
  EXPECT_EQ(accepted.accept().toCancel, std::optional<OrderId>(2));

  Replacing refused(2);
  refused.tracker.onCancelRequested(2);
  const ReplaceAnswer answer = refused.refuse();
  EXPECT_TRUE(answer.isCancelRefused);
  EXPECT_FALSE(answer.toCancel.has_value());
  expectOrder(refused.tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");
}

// The old order is gone from the venue, so there is nothing to send a cancel for
// until it is known whether another one has taken its place.
TEST(OrderTrackerVenueEvents, ACancelAfterAHeldEndWaits)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing accepted(newId);
    accepted.sayOld(Status::CANCELED, 0.3);
    EXPECT_EQ(accepted.tracker.onCancelRequested(1).action, CancelRequest::Action::Wait);
    EXPECT_EQ(accepted.accept().toCancel, std::optional<OrderId>(newId));

    Replacing refused(newId);
    refused.sayOld(Status::CANCELED, 0.3);
    EXPECT_EQ(refused.tracker.onCancelRequested(1).action, CancelRequest::Action::Wait);
    const ReplaceAnswer answer = refused.refuse();
    EXPECT_TRUE(answer.heldEnd.has_value());
    EXPECT_FALSE(answer.toCancel.has_value());
    EXPECT_FALSE(answer.isCancelRefused);
  }
}

TEST(OrderTrackerVenueEvents, ThereIsNothingToCancelOfAReplacedOrAnUnknownOrder)
{
  Replacing r(2);
  r.accept();
  CancelRequest request = r.tracker.onCancelRequested(1);
  EXPECT_EQ(request.action, CancelRequest::Action::Refuse);
  EXPECT_EQ(request.order.localOrder.quantity, qty(1));

  request = r.tracker.onCancelRequested(9);
  EXPECT_EQ(request.action, CancelRequest::Action::Refuse);
  EXPECT_EQ(request.order.localOrder.id, 9u);
}

// An order of an earlier run can have been given the same text.
TEST(OrderTrackerVenueEvents, TheAnswerSaysWhichOrderTheReplacementIs)
{
  for (const OrderId newId : kNewIds)
  {
    for (const bool isCancelAsked : {false, true})
    {
      SCOPED_TRACE("id " + std::to_string(newId) + (isCancelAsked ? ", with a cancel" : ""));
      Replacing r(newId);
      r.tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-old", newId, r.text);
      r.tracker.onVenueEvent(said(Status::CANCELED, 1), "ex-old", newId, r.text);
      if (isCancelAsked)
      {
        r.tracker.onCancelRequested(newId);
      }

      const ReplaceAnswer answer = r.accept();

      EXPECT_FALSE(answer.isNews);
      EXPECT_EQ(answer.toCancel,
                isCancelAsked ? std::optional<OrderId>(newId) : std::nullopt);
      expectOrder(r.tracker, newId, Status::SUBMITTED, 0, "ex-2");
      EXPECT_EQ(r.tracker.get(newId)->localOrder.quantity, qty(3));
      r.tracker.onVenueEvent(said(Status::CANCELED, 2), "ex-old", newId, r.text);
      r.say(Status::PARTIALLY_FILLED, 2);
      expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 2, "ex-2");
    }
  }
}

// The answer to the first request comes when the second has been carried out.
TEST(OrderTrackerVenueEvents, AnAnswerDoesNotUndoTheReplaceThatCameAfterIt)
{
  Replacing r(1);
  r.say(Status::SUBMITTED, 0);
  ASSERT_TRUE(r.tracker.onPendingReplace(1, makeOrder(1, 5.0), "1-2"));
  r.tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-3", 1, "1-2");

  EXPECT_FALSE(r.accept().isNews);

  expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 1, "ex-3");
  EXPECT_EQ(r.tracker.get(1)->localOrder.quantity, qty(5));
}

// A report is proof that the venue has the order, whatever its answer says.
TEST(OrderTrackerVenueEvents, ARefusalAfterAReportOfTheNewOrderChangesNothing)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.say(Status::PARTIALLY_FILLED, 1);

    const ReplaceAnswer answer = r.refuse();

    EXPECT_FALSE(answer.isNews);
    EXPECT_FALSE(answer.heldEnd.has_value());
    EXPECT_FALSE(answer.isCancelRefused);
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, EachOfTwoRequestsHasItsOwnEnd)
{
  for (const bool isFirstTaken : {true, false})
  {
    SCOPED_TRACE(isFirstTaken ? "the first is taken" : "the second is taken");
    Replacing r(1);
    ASSERT_TRUE(r.tracker.onPendingReplace(1, makeOrder(1, 5.0), "1-2"));
    EXPECT_EQ(r.sayOld(Status::CANCELED, 0.3).action, Action::Hold);

    const std::string taken = isFirstTaken ? "1-1" : "1-2";
    const std::string refused = isFirstTaken ? "1-2" : "1-1";
    EXPECT_EQ(r.tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-2", 1, taken)
                  .replaced.has_value(),
              true);
    const auto no = r.tracker.onReplaceRefused(refused);
    ASSERT_TRUE(no.has_value());
    EXPECT_TRUE(no->isNews);
    EXPECT_FALSE(no->heldEnd.has_value());
    // The order that stays is the replacement.
    EXPECT_EQ(no->order.quantity, qty(isFirstTaken ? 3 : 5));
    EXPECT_FALSE(r.tracker.onReplaceAccepted(taken, "ex-2")->isNews);

    expectOrder(r.tracker, 1, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

// The end is held until the last of the requests is refused.
TEST(OrderTrackerVenueEvents, TwoRefusedRequestsGiveTheHeldEndOnce)
{
  Replacing r(1);
  ASSERT_TRUE(r.tracker.onPendingReplace(1, makeOrder(2, 5.0), "2"));
  r.sayOld(Status::CANCELED, 0.3);

  EXPECT_FALSE(r.refuse().heldEnd.has_value());
  EXPECT_TRUE(r.tracker.isActive(1));
  const auto last = r.tracker.onReplaceRefused("2");
  ASSERT_TRUE(last.has_value());
  EXPECT_TRUE(last->heldEnd.has_value());
  expectOrder(r.tracker, 1, Status::CANCELED, 0.3, "ex-1");
}

TEST(OrderTrackerVenueEvents, AReplaceNeedsAnOrderAFreeIdAndATextOfItsOwn)
{
  Replacing r(2);
  ASSERT_TRUE(r.tracker.onSubmitted(makeOrder(5), "ex-5", "5"));

  EXPECT_FALSE(r.tracker.onPendingReplace(9, makeOrder(10), "10"));
  EXPECT_FALSE(r.tracker.onPendingReplace(1, makeOrder(5), "5-1"));
  EXPECT_FALSE(r.tracker.onPendingReplace(5, makeOrder(2), "2-1"));
  EXPECT_FALSE(r.tracker.onPendingReplace(1, makeOrder(6), r.text));
  EXPECT_TRUE(r.tracker.isIdTaken(2));
  // None of them has left a request behind: the next one is free to go.
  EXPECT_TRUE(r.tracker.onPendingReplace(5, makeOrder(5, 2.0), "5-1"));

  r.refuse();
  EXPECT_FALSE(r.tracker.isIdTaken(2));
}

TEST(OrderTrackerVenueEvents, AnAnswerNobodyWaitsForIsHarmless)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  EXPECT_FALSE(tracker.hearsTheVenue());
  EXPECT_FALSE(tracker.onReplaceAccepted("1-1", "ex-2").has_value());
  EXPECT_FALSE(tracker.onReplaceRefused("1-1").has_value());
  EXPECT_FALSE(tracker.isReplacePending("1-1"));

  const VenueReport report = tracker.onVenueEvent(said(Status::FILLED, 3), "ex-2", 2);
  EXPECT_TRUE(tracker.hearsTheVenue());
  EXPECT_EQ(report.action, Action::Publish);
  EXPECT_FALSE(report.id.has_value());
  EXPECT_EQ(tracker.totalOrderCount(), 1u);

  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2, 3.0), "ex-2"));
  expectOrder(tracker, 2, Status::SUBMITTED, 0, "ex-2");
}

// Bybit keeps both of its ids of an order that an amend gives another one here.
TEST(OrderTrackerVenueEvents, AnAmendedOrderIsFoundByItsFirstClientId)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(2, 3.0), ""));
  ASSERT_TRUE(tracker.onAmended(2, makeOrder(3, 4.0), ""));

  const VenueReport report =
      tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.5), "ex-1", 1);

  EXPECT_EQ(report.action, Action::Publish);
  EXPECT_EQ(report.id, std::optional<OrderId>(3));
  expectOrder(tracker, 3, Status::PARTIALLY_FILLED, 0.5, "ex-1");
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
}

// The answer to its submit comes after the amend.
TEST(OrderTrackerVenueEvents, AnAmendedOrderGetsTheVenueIdOfItsSubmit)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(2, 3.0), ""));

  ASSERT_TRUE(tracker.onExchangeOrderId(1, "ex-1"));

  tracker.onVenueEvent(said(Status::FILLED, 3), "ex-1", 1);
  expectOrder(tracker, 2, Status::FILLED, 3, "ex-1");
  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}

// The venue has changed the order in place: what had filled still counts.
TEST(OrderTrackerVenueEvents, AReplacementWithTheVenueIdOfTheOrderGoesOn)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onFilled(1, qty(0.3)));

  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1, 3.0), "ex-1"));

  expectOrder(tracker, 1, Status::PARTIALLY_FILLED, 0.3, "ex-1");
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

namespace
{

// Nobody has asked for a cancel since: a replace that goes through cancels nothing.
void expectTheNextReplaceCancelsNothing(OrderTracker& tracker, OrderId id)
{
  ASSERT_TRUE(tracker.onPendingReplace(id, makeOrder(9, 2.0), "9"));
  const auto answer = tracker.onReplaceAccepted("9", "ex-9");
  ASSERT_TRUE(answer.has_value());
  EXPECT_FALSE(answer->toCancel.has_value());
}

}  // namespace

// A cancel that has been answered is over, whatever the answer was.
TEST(OrderTrackerVenueEvents, AnAnsweredCancelDoesNotReachALaterReplacement)
{
  for (const bool isAccepted : {false, true})
  {
    SCOPED_TRACE(isAccepted ? "accepted" : "refused");
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "1"));
    const uint64_t generation = tracker.onCancelRequested(1).order.generation;
    if (isAccepted)
    {
      EXPECT_TRUE(tracker.onCanceled(1, generation));
    }
    else
    {
      EXPECT_TRUE(tracker.onCancelRefused(1, generation));
    }
    expectTheNextReplaceCancelsNothing(tracker, 1);
    EXPECT_EQ(tracker.getStatus(1), isAccepted ? Status::CANCELED : Status::REPLACED);
  }
}

// The cancel that the venue refused during a replace is given back once.
TEST(OrderTrackerVenueEvents, ACancelGivenBackByARefusedReplaceIsNotGivenBackAgain)
{
  Replacing r(2);
  const uint64_t generation = r.tracker.onCancelRequested(1).order.generation;
  EXPECT_FALSE(r.tracker.onCancelRefused(1, generation));
  EXPECT_EQ(r.refuse().toCancel, std::optional<OrderId>(1));

  expectTheNextReplaceCancelsNothing(r.tracker, 1);
}

TEST(OrderTrackerVenueEvents, ARefusedCancelOfAnUnknownOrderIsReported)
{
  OrderTracker tracker;
  EXPECT_TRUE(tracker.onCancelRefused(1, 1));
}

// The answer to a cancel is about the order that it was asked for.
TEST(OrderTrackerVenueEvents, TheAnswerToACancelDoesNotTouchTheNextOrderUnderTheId)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  const uint64_t generation = tracker.onCancelRequested(1).order.generation;
  ASSERT_TRUE(tracker.onRejected(1, "refused"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-2"));

  EXPECT_FALSE(tracker.onCanceled(1, generation));
  EXPECT_FALSE(tracker.onCancelRefused(1, generation));

  EXPECT_TRUE(tracker.isActive(1));
}

// An amend under the same id leaves the order what it was.
TEST(OrderTrackerVenueEvents, TheAnswerToACancelFindsAnOrderAmendedInTheMeantime)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  const uint64_t generation = tracker.onCancelRequested(1).order.generation;
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(1, 3.0), "ex-1"));

  EXPECT_TRUE(tracker.onCanceled(1, generation));

  expectOrder(tracker, 1, Status::CANCELED, 0, "ex-1");
}

// The cancelled order is the only one that knows of the cancel.
TEST(OrderTrackerVenueEvents, ACanceledOrderIsKeptUntilItsReplaceIsAnswered)
{
  Replacing r(2);
  const uint64_t generation = r.tracker.onCancelRequested(1).order.generation;
  ASSERT_TRUE(r.tracker.onCanceled(1, generation));

  r.tracker.pruneTerminal();

  EXPECT_EQ(r.accept().toCancel, std::optional<OrderId>(2));
  r.tracker.pruneTerminal();
  EXPECT_FALSE(r.tracker.exists(1));
}

// REPLACED is for an order that was open at the venue until then.
TEST(OrderTrackerVenueEvents, AnOrderThatWasOverIsNotReplaced)
{
  struct Case
  {
    Status ended;
    bool isCancelAsked;
  };
  for (const Case& c : {Case{Status::CANCELED, false}, Case{Status::EXPIRED, false},
                        Case{Status::FILLED, false}, Case{Status::FILLED, true}})
  {
    SCOPED_TRACE(name(c.ended) + (c.isCancelAsked ? ", with a cancel" : ""));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "1"));
    if (c.isCancelAsked)
    {
      tracker.onCancelRequested(1);
    }
    tracker.onVenueEvent(said(c.ended, 1), "ex-1", 1, "1");
    ASSERT_TRUE(tracker.onPendingReplace(1, makeOrder(2), "2"));

    ASSERT_TRUE(tracker.onReplaceAccepted("2", "ex-2").has_value());

    EXPECT_EQ(tracker.getStatus(1), c.ended);
    expectOrder(tracker, 2, Status::SUBMITTED, 0, "ex-2");
  }
}

// An end that was held back is that of the replace, whoever had closed the
// order here.
TEST(OrderTrackerVenueEvents, AnOrderWithAHeldEndIsReplacedThoughItWasClosed)
{
  Replacing r(2);
  ASSERT_TRUE(r.tracker.onCanceled(1));
  ASSERT_EQ(r.sayOld(Status::CANCELED, 0.3).action, Action::Hold);

  r.accept();

  expectOrder(r.tracker, 1, Status::REPLACED, 0.3, "ex-1");
}

TEST(OrderTrackerVenueEvents, AHeldEndIsGivenAtMostOnce)
{
  for (const bool isAccepted : {false, true})
  {
    SCOPED_TRACE(isAccepted ? "accepted" : "refused");
    Replacing r(2);
    ASSERT_EQ(r.sayOld(Status::CANCELED, 0.3).action, Action::Hold);
    const ReplaceAnswer answer = isAccepted ? r.accept() : r.refuse();
    EXPECT_EQ(answer.heldEnd.has_value(), !isAccepted);

    ASSERT_TRUE(r.tracker.onPendingReplace(1, makeOrder(3), "3"));
    const auto next = r.tracker.onReplaceRefused("3");

    ASSERT_TRUE(next.has_value());
    EXPECT_FALSE(next->heldEnd.has_value());
    expectOrder(r.tracker, 1, isAccepted ? Status::REPLACED : Status::CANCELED, 0.3, "ex-1");
  }
}

// The venue has said the last word of the order, and it can answer a cancel.
TEST(OrderTrackerVenueEvents, AnOrderIsOverWithTheHeldEndOfARefusedReplace)
{
  Replacing r(2);
  ASSERT_EQ(r.sayOld(Status::CANCELED, 0.3).action, Action::Hold);
  r.refuse();

  r.sayOld(Status::PARTIALLY_FILLED, 0.5);

  expectOrder(r.tracker, 1, Status::CANCELED, 0.3, "ex-1");
  EXPECT_EQ(r.tracker.onCancelRequested(1).action, CancelRequest::Action::Send);
}

// The venue knows an amended order by the client id it was submitted with.
TEST(OrderTrackerVenueEvents, AHeldEndHasTheIdOfTheOrderHere)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "1"));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(2), "ex-1", "1"));
  ASSERT_TRUE(tracker.onPendingReplace(2, makeOrder(3), "3"));
  ASSERT_EQ(tracker.onVenueEvent(said(Status::CANCELED), "ex-1", 1, "1").action, Action::Hold);

  const auto answer = tracker.onReplaceRefused("3");

  ASSERT_TRUE(answer.has_value() && answer->heldEnd.has_value());
  EXPECT_EQ(answer->heldEnd->order.id, 2u);
}

// An answer can come without the venue's id for the new order.
TEST(OrderTrackerVenueEvents, AnAnswerWithoutAVenueIdKeepsTheOneReported)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.say(Status::PARTIALLY_FILLED, 1);

    ASSERT_TRUE(r.tracker.onReplaceAccepted(r.text, "").has_value());

    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

TEST(OrderTrackerVenueEvents, ARefusalAfterAReportTellsOfTheOrderThatWasReplaced)
{
  Replacing same(1);
  same.say(Status::PARTIALLY_FILLED, 1);
  const ReplaceAnswer answer = same.refuse();
  expectReplaced(answer.order, answer.newOrder, 1);

  // The cancel that waited for the new order is sent, not refused.
  Replacing other(2);
  ASSERT_EQ(other.tracker.onCancelRequested(2).action, CancelRequest::Action::Wait);
  other.say(Status::PARTIALLY_FILLED, 1);
  const ReplaceAnswer withCancel = other.refuse();
  EXPECT_EQ(withCancel.toCancel, std::optional<OrderId>(2));
  EXPECT_FALSE(withCancel.isCancelRefused);
}

// A report under yet another venue id is of an earlier run's order.
TEST(OrderTrackerVenueEvents, AReplacementIsMadeOnce)
{
  for (const OrderId newId : kNewIds)
  {
    SCOPED_TRACE("id " + std::to_string(newId));
    Replacing r(newId);
    r.say(Status::PARTIALLY_FILLED, 1);

    const VenueReport report =
        r.tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 2), "ex-9", newId, r.text);

    EXPECT_FALSE(report.replaced.has_value());
    expectOrder(r.tracker, newId, Status::PARTIALLY_FILLED, 1, "ex-2");
  }
}

// The id of the new order is not free while it is on its way, and it is as free
// as any other once the order has been refused.
TEST(OrderTrackerVenueEvents, TheIdOfAReplacementIsTakenUntilItIsRejected)
{
  Replacing r(2);
  EXPECT_TRUE(r.tracker.isIdTaken(2));
  EXPECT_FALSE(r.tracker.onSubmitted(makeOrder(2), "ex-3"));
  EXPECT_FALSE(r.tracker.exists(2));

  r.say(Status::REJECTED, 0);

  EXPECT_FALSE(r.tracker.isIdTaken(2));
  EXPECT_TRUE(r.tracker.onSubmitted(makeOrder(2), "ex-3"));
}

// A replace under the same id takes nothing that the order itself does not.
TEST(OrderTrackerVenueEvents, TheIdOfARejectedOrderIsFreeWithAReplaceOnItsWay)
{
  Replacing r(1);
  r.sayOld(Status::REJECTED, 0.3);

  EXPECT_FALSE(r.tracker.isIdTaken(1));
  EXPECT_TRUE(r.tracker.onSubmitted(makeOrder(1), "ex-3"));
}

// The venue's id alone tells a report of an earlier order under an id.
TEST(OrderTrackerVenueEvents, TheVenueIdOfAnEarlierOrderUnderTheIdIsRemembered)
{
  for (const bool isRejected : {false, true})
  {
    SCOPED_TRACE(isRejected ? "rejected" : "replaced");
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
    if (isRejected)
    {
      ASSERT_TRUE(tracker.onRejected(1, "refused"));
      ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), ""));
    }
    else
    {
      ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1, 3.0), ""));
    }

    for (const std::optional<OrderId> clientId : {std::optional<OrderId>{}, std::optional<OrderId>{1}})
    {
      const VenueReport report =
          tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.5), "ex-1", clientId);
      EXPECT_EQ(report.action, Action::PublishFillOnly);
      EXPECT_EQ(report.id, std::optional<OrderId>(1));
      EXPECT_TRUE(report.isOfEarlierOrder);
    }
    expectOrder(tracker, 1, Status::SUBMITTED, 0, "");
  }
}

// As many of them as the tracker has orders, the latest.
TEST(OrderTrackerVenueEvents, TheVenueIdsOfEarlierOrdersAreBounded)
{
  OrderTracker tracker(2);
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  for (const char* next : {"ex-2", "ex-3", "ex-4"})
  {
    ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1), next));
  }

  const auto knows = [&](const char* exchangeId)
  { return tracker.onVenueEvent(said(Status::ACCEPTED), exchangeId, std::nullopt).id.has_value(); };
  EXPECT_FALSE(knows("ex-1"));
  EXPECT_TRUE(knows("ex-2"));
  EXPECT_TRUE(knows("ex-3"));
  EXPECT_TRUE(knows("ex-4"));
}

// The venue's id of an amended order is its own, not that of an earlier one.
TEST(OrderTrackerVenueEvents, AnAmendedOrderIsForgottenWithItsVenueId)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(1, 3.0), "ex-1"));
  tracker.onVenueEvent(said(Status::FILLED, 3), "ex-1", 1);
  tracker.pruneTerminal();
  ASSERT_FALSE(tracker.exists(1));

  const VenueReport report =
      tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 1), "ex-1", std::nullopt);

  EXPECT_FALSE(report.id.has_value());
  EXPECT_EQ(report.action, Action::Publish);
}

// The id that an order was amended to can be given to an unrelated one later.
TEST(OrderTrackerVenueEvents, AnAmendIsNotFollowedToAnotherOrder)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(2), "ex-1"));
  ASSERT_TRUE(tracker.onRejected(2, "refused"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), ""));

  tracker.onVenueEvent(said(Status::PARTIALLY_FILLED, 0.5), "ex-9", 1);

  expectOrder(tracker, 2, Status::SUBMITTED, 0, "");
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
  // An order that is over before its amend keeps its id.
  std::vector<OrderId> ids;
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    const auto amendment = tracker.onAmended(id, makeOrder(id + kOrders, 2.0), "");
    ids.push_back(amendment && !amendment->isOver ? id + kOrders : id);
  }
  stream.join();

  for (OrderId id = 1; id <= kOrders; ++id)
  {
    expectOrder(tracker, ids[id - 1], Status::FILLED, 2, "ex-" + std::to_string(id));
  }
  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}
