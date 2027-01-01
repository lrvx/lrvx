/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The id of a rejected order is free again: the order never worked at the venue.
 * The id of any other order the tracker holds is taken.
 */

#include "lrvx/execution/order_tracker.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

Order makeOrder(OrderId id, double price = 100.0, double quantity = 1.0)
{
  Order o;
  o.id = id;
  o.symbol = 7;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(quantity);
  return o;
}

using Step = std::function<void(OrderTracker&)>;

// Every state of order 1 in which its id is taken, and how to reach it from a
// submitted order of size 1.
std::vector<std::pair<std::string, Step>> takenStates()
{
  return {
      {"submitted",
       [](OrderTracker&) {
       }},
      {"partly filled",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onFilled(1, Quantity::fromDouble(0.4)));
       }},
      {"being canceled",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onPendingCancel(1));
       }},
      {"filled",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onFilled(1, Quantity::fromDouble(1.0)));
       }},
      {"canceled",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onCanceled(1));
       }},
      {"expired",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onExpired(1));
       }},
      {"replaced",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onReplaced(1, makeOrder(2), "X-2", "2"));
       }},
  };
}

// The clock has moved on when this returns.
void waitPast(TimePoint t)
{
  while (now() <= t)
  {
    std::this_thread::yield();
  }
}

void expectSameEntry(const std::optional<OrderState>& now, const std::optional<OrderState>& before)
{
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(now.has_value());
  EXPECT_EQ(now->status, before->status);
  EXPECT_EQ(now->filled, before->filled);
  EXPECT_EQ(now->exchangeOrderId, before->exchangeOrderId);
  EXPECT_EQ(now->clientOrderId, before->clientOrderId);
  EXPECT_EQ(now->localOrder.price, before->localOrder.price);
  EXPECT_EQ(now->localOrder.quantity, before->localOrder.quantity);
  EXPECT_EQ(now->createdAt, before->createdAt);
  EXPECT_EQ(now->lastUpdate, before->lastUpdate);
}

}  // namespace

TEST(OrderTrackerReuse, TheIdOfARejectedOrderStartsANewEntry)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "X-old", "c-old"));
  ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.4)));
  ASSERT_TRUE(tracker.onRejected(1, "refused"));
  const auto old = tracker.get(1);
  ASSERT_EQ(old->status, OrderEventStatus::REJECTED);

  const TimePoint before = now();
  EXPECT_TRUE(tracker.onSubmitted(makeOrder(1, 200.0, 5.0), "X-new", "c-new"));

  const auto state = tracker.get(1);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(state->filled, Quantity{});
  EXPECT_EQ(state->exchangeOrderId, "X-new");
  EXPECT_EQ(state->clientOrderId, "c-new");
  EXPECT_EQ(state->localOrder.price, Price::fromDouble(200.0));
  EXPECT_EQ(state->localOrder.quantity, Quantity::fromDouble(5.0));
  EXPECT_GE(state->createdAt, before);
  EXPECT_GE(state->lastUpdate, before);
  EXPECT_TRUE(tracker.isActive(1));
  EXPECT_EQ(tracker.totalOrderCount(), 1u);
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-old").has_value());
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-new"), std::make_optional<OrderId>(1));

  // And it lives a life of its own.
  EXPECT_TRUE(tracker.onFilled(1, Quantity::fromDouble(4.8)));
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.2)));
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::FILLED);
}

TEST(OrderTrackerReuse, TheNewEntryCanStartWithoutAVenueId)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X-old", "1"));
  ASSERT_TRUE(tracker.onRejected(1, "refused"));

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "", "1"));

  EXPECT_EQ(tracker.get(1)->exchangeOrderId, "");
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-old").has_value());
  EXPECT_TRUE(tracker.onExchangeOrderId(1, "X-new"));
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-new"), std::make_optional<OrderId>(1));
}

TEST(OrderTrackerReuse, AnIdCanBeRejectedAndUsedManyTimes)
{
  OrderTracker tracker(1);
  for (int i = 0; i < 100; ++i)
  {
    const std::string venueId = "X-" + std::to_string(i);
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), venueId, "1"));
    EXPECT_FALSE(tracker.onSubmitted(makeOrder(1), "X-again", "1"));
    EXPECT_EQ(tracker.get(1)->exchangeOrderId, venueId);
    ASSERT_TRUE(tracker.onRejected(1, "refused"));
  }
  EXPECT_EQ(tracker.totalOrderCount(), 1u);
}

// The venue gave the same order id to a newer order of ours in the meantime.
TEST(OrderTrackerReuse, AVenueIdThatHasMovedToAnotherOrderStaysWithIt)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X", "1"));
  ASSERT_TRUE(tracker.onRejected(1, "refused"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), "X", "2"));

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "Y", "1"));

  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X"), std::make_optional<OrderId>(2));
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("Y"), std::make_optional<OrderId>(1));
}

TEST(OrderTrackerReuse, AFullTrackerStillTakesTheIdOfARejectedOrder)
{
  OrderTracker tracker(2);
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X-1", "1"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), "X-2", "2"));
  ASSERT_TRUE(tracker.onRejected(1, "refused"));

  EXPECT_TRUE(tracker.onSubmitted(makeOrder(1), "X-3", "1"));

  EXPECT_TRUE(tracker.isActive(1));
  EXPECT_TRUE(tracker.isActive(2));
  EXPECT_FALSE(tracker.onSubmitted(makeOrder(3), "X-4", "3"));
  EXPECT_EQ(tracker.totalOrderCount(), 2u);
}

TEST(OrderTrackerReuse, TheIdOfAnyOtherOrderIsTakenAndItsEntryDoesNotChange)
{
  for (const auto& [name, reach] : takenStates())
  {
    SCOPED_TRACE(name);
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "X-1", "c-1"));
    ASSERT_NO_FATAL_FAILURE(reach(tracker));
    const auto before = tracker.get(1);
    const std::size_t total = tracker.totalOrderCount();

    EXPECT_FALSE(tracker.onSubmitted(makeOrder(1, 200.0, 5.0), "X-other", "c-other"));

    const auto after = tracker.get(1);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->status, before->status);
    EXPECT_EQ(after->filled, before->filled);
    EXPECT_EQ(after->exchangeOrderId, "X-1");
    EXPECT_EQ(after->clientOrderId, "c-1");
    EXPECT_EQ(after->localOrder.price, before->localOrder.price);
    EXPECT_EQ(after->localOrder.quantity, before->localOrder.quantity);
    EXPECT_EQ(after->createdAt, before->createdAt);
    EXPECT_EQ(after->lastUpdate, before->lastUpdate);
    EXPECT_EQ(tracker.totalOrderCount(), total);
    EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-1"), std::make_optional<OrderId>(1));
    EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-other").has_value());
  }
}

TEST(OrderTrackerReuse, OnlyOneOfManyThreadsGetsTheId)
{
  OrderTracker tracker;
  for (int round = 0; round < 200; ++round)
  {
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X", "1"));
    ASSERT_TRUE(tracker.onRejected(1, "refused"));
    std::atomic<int> taken{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
    {
      threads.emplace_back(
          [&, t]
          {
            taken += tracker.onSubmitted(makeOrder(1), "T-" + std::to_string(t), "1");
          });
    }
    for (std::thread& t : threads)
    {
      t.join();
    }
    ASSERT_EQ(taken.load(), 1);
    ASSERT_TRUE(tracker.onRejected(1, "refused"));
  }
}

// ----- A replacement -----

TEST(OrderTrackerReuse, AReplacementCanHaveTheIdOfARejectedOrder)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2, 90.0, 9.0), "X-refused", "c-refused"));
  ASSERT_TRUE(tracker.onFilled(2, Quantity::fromDouble(0.4)));
  ASSERT_TRUE(tracker.onRejected(2, "refused"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "X-1", "c-1"));
  const TimePoint before = now();
  waitPast(before);

  EXPECT_TRUE(tracker.onReplaced(1, makeOrder(2, 200.0, 5.0), "X-2", "c-2"));

  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
  const auto state = tracker.get(2);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(state->filled, Quantity{});
  EXPECT_EQ(state->exchangeOrderId, "X-2");
  EXPECT_EQ(state->clientOrderId, "c-2");
  EXPECT_EQ(state->localOrder.price, Price::fromDouble(200.0));
  EXPECT_EQ(state->localOrder.quantity, Quantity::fromDouble(5.0));
  EXPECT_GT(state->createdAt, before);
  EXPECT_GT(state->lastUpdate, before);
  EXPECT_EQ(tracker.totalOrderCount(), 2u);
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-refused").has_value());
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-2"), std::make_optional<OrderId>(2));
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-1"), std::make_optional<OrderId>(1));

  EXPECT_TRUE(tracker.onFilled(2, Quantity::fromDouble(5.0)));
  EXPECT_EQ(tracker.getStatus(2), OrderEventStatus::FILLED);
}

TEST(OrderTrackerReuse, AnAmendedOrderCanHaveTheIdOfARejectedOne)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2, 90.0, 9.0), "X-refused", "c-refused"));
  ASSERT_TRUE(tracker.onRejected(2, "refused"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "X-1", "c-1"));
  ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.3)));

  EXPECT_TRUE(tracker.onAmended(1, makeOrder(2, 200.0, 5.0), "", "c-1"));

  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_EQ(tracker.getStatus(2), OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(tracker.get(2)->filled, Quantity::fromDouble(0.3));
  EXPECT_EQ(tracker.get(2)->exchangeOrderId, "X-1");
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-refused").has_value());
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-1"), std::make_optional<OrderId>(2));
}

TEST(OrderTrackerReuse, AReplacementCannotHaveTheIdOfAnyOtherOrder)
{
  constexpr OrderId kOld = 10;
  for (const auto& [name, reach] : takenStates())
  {
    for (const bool inPlace : {false, true})
    {
      SCOPED_TRACE(name + (inPlace ? ", amended" : ", replaced"));
      OrderTracker tracker;
      ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "X-1", "c-1"));
      ASSERT_NO_FATAL_FAILURE(reach(tracker));
      ASSERT_TRUE(tracker.onSubmitted(makeOrder(kOld), "X-10", "c-10"));
      const auto before = tracker.get(1);
      const auto old = tracker.get(kOld);
      const std::size_t total = tracker.totalOrderCount();
      const Order replacement = makeOrder(1, 200.0, 5.0);
      waitPast(now());

      if (inPlace)
      {
        // The venue has changed this order, and only this id leads to it.
        const auto amendment = tracker.onAmended(kOld, replacement, "", "c-10");
        ASSERT_TRUE(amendment);
        EXPECT_FALSE(amendment->isOver);
        EXPECT_EQ(amendment->order.id, kOld);
        EXPECT_EQ(amendment->order.quantity, old->localOrder.quantity);
        EXPECT_EQ(amendment->newOrder.id, kOld);
        EXPECT_EQ(amendment->newOrder.quantity, replacement.quantity);
        EXPECT_TRUE(tracker.isActive(kOld));
        EXPECT_EQ(tracker.get(kOld)->localOrder.id, kOld);
        EXPECT_EQ(tracker.get(kOld)->localOrder.price, replacement.price);
        EXPECT_EQ(tracker.get(kOld)->localOrder.quantity, replacement.quantity);
        EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-10"), std::make_optional(kOld));
      }
      else
      {
        EXPECT_FALSE(tracker.onReplaced(kOld, replacement, "X-other", "c-other"));
        EXPECT_EQ(tracker.getStatus(kOld), OrderEventStatus::REPLACED);
        EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-other").has_value());
      }
      expectSameEntry(tracker.get(1), before);
      EXPECT_EQ(tracker.totalOrderCount(), total);
      EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-1"), std::make_optional<OrderId>(1));
    }
  }
}

// ----- Whether an id is taken -----

TEST(OrderTrackerReuse, AnIdIsTakenUnlessItsOrderWasRejected)
{
  OrderTracker tracker;
  EXPECT_FALSE(tracker.isIdTaken(1)) << "no such order";
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X-1", "c-1"));
  EXPECT_TRUE(tracker.isIdTaken(1));
  EXPECT_FALSE(tracker.isIdTaken(2)) << "the id of another order";
  ASSERT_TRUE(tracker.onRejected(1, "refused"));
  EXPECT_FALSE(tracker.isIdTaken(1)) << "rejected";
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X-2", "c-2"));
  EXPECT_TRUE(tracker.isIdTaken(1)) << "used again";

  for (const auto& [name, reach] : takenStates())
  {
    SCOPED_TRACE(name);
    OrderTracker other;
    ASSERT_TRUE(other.onSubmitted(makeOrder(1, 100.0, 1.0), "X-1", "c-1"));
    ASSERT_NO_FATAL_FAILURE(reach(other));
    EXPECT_TRUE(other.isIdTaken(1));
  }
}

// ----- An answer about the order that had the id before -----

TEST(OrderTrackerReuse, ALateRefusalDoesNotTouchAnOrderEnteredAfterIt)
{
  OrderTracker tracker;
  const TimePoint early = now();
  waitPast(early);
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X-1", "c-1"));
  const auto before = tracker.get(1);
  waitPast(now());

  EXPECT_FALSE(tracker.onRejected(1, "late", early));
  EXPECT_FALSE(tracker.onRejected(1, "late", before->createdAt - LrvxClock::duration(1)));

  expectSameEntry(tracker.get(1), before);
  EXPECT_TRUE(tracker.isActive(1));
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-1"), std::make_optional<OrderId>(1));
}

TEST(OrderTrackerReuse, ARefusalOfAnOrderEnteredByThenRejectsIt)
{
  using Refuse = std::function<bool(OrderTracker&, TimePoint createdAt)>;
  const std::vector<std::pair<std::string, Refuse>> refusals = {
      {"at the very moment",
       [](OrderTracker& t, TimePoint createdAt)
       {
         return t.onRejected(1, "refused", createdAt);
       }},
      {"later",
       [](OrderTracker& t, TimePoint createdAt)
       {
         return t.onRejected(1, "refused", createdAt + std::chrono::seconds(1));
       }},
      {"without a time",
       [](OrderTracker& t, TimePoint)
       {
         return t.onRejected(1, "refused");
       }},
  };

  for (const auto& [name, refuse] : refusals)
  {
    SCOPED_TRACE(name);
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "X-1", "c-1"));
    EXPECT_TRUE(refuse(tracker, tracker.get(1)->createdAt));
    EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REJECTED);
    EXPECT_FALSE(refuse(tracker, tracker.get(1)->createdAt)) << "it has ended";
  }
}

TEST(OrderTrackerReuse, AnswersFindTheOrderTheyAreAboutByTheTimeItWasEntered)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "", "1"));
  const TimePoint first = tracker.get(1)->createdAt;
  ASSERT_TRUE(tracker.onRejected(1, "by the stream"));
  waitPast(first);
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "", "1"));
  const auto second = tracker.get(1);
  ASSERT_GT(second->createdAt, first);

  EXPECT_FALSE(tracker.onRejected(1, "late", first));
  EXPECT_FALSE(tracker.onExchangeOrderId(1, "X-first", first));
  expectSameEntry(tracker.get(1), second);
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("X-first").has_value());

  EXPECT_TRUE(tracker.onExchangeOrderId(1, "X-second", second->createdAt));
  EXPECT_EQ(tracker.get(1)->exchangeOrderId, "X-second");
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("X-second"), std::make_optional<OrderId>(1));
  EXPECT_TRUE(tracker.onRejected(1, "refused", second->createdAt));
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REJECTED);
}
