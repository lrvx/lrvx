/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include <gtest/gtest.h>
#include "lrvx/execution/order_tracker.h"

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

Order makeOrder(OrderId id)
{
  Order order;
  order.id = id;
  order.quantity = Quantity::fromDouble(1.0);
  return order;
}

// The clock has moved on when this returns.
void waitPast(TimePoint t)
{
  while (now() <= t)
  {
    std::this_thread::yield();
  }
}

}  // namespace

TEST(OrderTrackerExchangeLookup, FindsAfterSubmitAndMissesUnknown)
{
  OrderTracker tracker;

  tracker.onSubmitted(makeOrder(42), "hl-oid-777");

  auto hit = tracker.findLocalIdByExchangeOrderId("hl-oid-777");
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(*hit, 42u);

  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("hl-oid-778").has_value());
}

TEST(OrderTrackerExchangeLookup, EmptyIdIsNeverIndexed)
{
  OrderTracker tracker;

  // A pre-ack or paper submit carries no exchange id. It must not become a
  // "" key that every other id-less order would then collide with.
  tracker.onSubmitted(makeOrder(1), "");

  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("").has_value());
}

TEST(OrderTrackerExchangeLookup, TerminalEntryResolvesUntilPruned)
{
  OrderTracker tracker;

  tracker.onSubmitted(makeOrder(7), "x-100");
  tracker.onCanceled(7);

  // A late report keyed by the venue id must still find the order while the
  // tracker remembers it...
  auto hit = tracker.findLocalIdByExchangeOrderId("x-100");
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(*hit, 7u);

  // ...and stop resolving exactly when the entry itself is gone.
  tracker.pruneTerminal();
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("x-100").has_value());
  EXPECT_FALSE(tracker.get(7).has_value());
}

TEST(OrderTrackerExchangeLookup, ReplaceIndexesNewIdAndKeepsOldUntilPrune)
{
  OrderTracker tracker;

  tracker.onSubmitted(makeOrder(1), "old-id");
  tracker.onReplaced(1, makeOrder(2), "new-id");

  // Late fills on the superseded order arrive keyed by the old id.
  auto oldHit = tracker.findLocalIdByExchangeOrderId("old-id");
  ASSERT_TRUE(oldHit.has_value());
  EXPECT_EQ(*oldHit, 1u);

  auto newHit = tracker.findLocalIdByExchangeOrderId("new-id");
  ASSERT_TRUE(newHit.has_value());
  EXPECT_EQ(*newHit, 2u);

  tracker.pruneTerminal();
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("old-id").has_value());
  auto survivor = tracker.findLocalIdByExchangeOrderId("new-id");
  ASSERT_TRUE(survivor.has_value());
  EXPECT_EQ(*survivor, 2u);
}

TEST(OrderTrackerExchangeLookup, ReusedExchangeIdPointsAtNewestHolder)
{
  OrderTracker tracker;

  tracker.onSubmitted(makeOrder(1), "shared");
  tracker.onCanceled(1);
  tracker.onSubmitted(makeOrder(2), "shared");

  auto hit = tracker.findLocalIdByExchangeOrderId("shared");
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(*hit, 2u);

  // Pruning the old holder must not take the new mapping with it.
  tracker.pruneTerminal();
  auto stillThere = tracker.findLocalIdByExchangeOrderId("shared");
  ASSERT_TRUE(stillThere.has_value());
  EXPECT_EQ(*stillThere, 2u);
}

TEST(OrderTrackerExchangeLookup, CapacityEvictionDropsIndexEntriesWithTheirOrders)
{
  OrderTracker tracker(2);

  tracker.onSubmitted(makeOrder(1), "a");
  tracker.onCanceled(1);
  tracker.onSubmitted(makeOrder(2), "b");
  tracker.onCanceled(2);

  // Full of terminal history; this insert recycles it via makeRoomLocked().
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(3), "c"));
  EXPECT_EQ(tracker.totalOrderCount(), 1u);

  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("a").has_value());
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("b").has_value());
  auto hit = tracker.findLocalIdByExchangeOrderId("c");
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(*hit, 3u);
}

TEST(OrderTrackerExchangeLookup, AnIdLearntAfterEntryIsSetAndIndexed)
{
  OrderTracker tracker;

  // Entered before the venue named its id.
  tracker.onSubmitted(makeOrder(3), "", "cloid-3");
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("x-300").has_value());

  EXPECT_TRUE(tracker.onExchangeOrderId(3, "x-300"));
  EXPECT_EQ(tracker.get(3)->exchangeOrderId, "x-300");
  EXPECT_EQ(tracker.get(3)->clientOrderId, "cloid-3");
  auto hit = tracker.findLocalIdByExchangeOrderId("x-300");
  ASSERT_TRUE(hit.has_value());
  EXPECT_EQ(*hit, 3u);

  // The same id again is not a change.
  EXPECT_TRUE(tracker.onExchangeOrderId(3, "x-300"));
}

TEST(OrderTrackerExchangeLookup, AnIdLearntNeverOverwritesOne)
{
  OrderTracker tracker;
  tracker.onSubmitted(makeOrder(4), "x-400");

  EXPECT_FALSE(tracker.onExchangeOrderId(4, "x-401"));
  EXPECT_EQ(tracker.get(4)->exchangeOrderId, "x-400");
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("x-401").has_value());
}

TEST(OrderTrackerExchangeLookup, AnIdLearntForNothingOrEmptyChangesNothing)
{
  OrderTracker tracker;
  EXPECT_FALSE(tracker.onExchangeOrderId(5, "x-500"));
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("x-500").has_value());

  tracker.onSubmitted(makeOrder(6), "");
  EXPECT_FALSE(tracker.onExchangeOrderId(6, ""));
  EXPECT_TRUE(tracker.get(6)->exchangeOrderId.empty());
}

TEST(OrderTrackerExchangeLookup, AnIdLearntForAReplacementAndATerminalOrder)
{
  OrderTracker tracker;
  tracker.onSubmitted(makeOrder(1), "old-id", "c");
  tracker.onReplaced(1, makeOrder(2), "", "c");

  EXPECT_TRUE(tracker.onExchangeOrderId(2, "new-id"));
  EXPECT_EQ(*tracker.findLocalIdByExchangeOrderId("new-id"), 2u);
  EXPECT_EQ(*tracker.findLocalIdByExchangeOrderId("old-id"), 1u);

  // A late answer can name the id of an order that has ended meanwhile.
  tracker.onSubmitted(makeOrder(8), "");
  tracker.onCanceled(8);
  EXPECT_TRUE(tracker.onExchangeOrderId(8, "x-800"));
  EXPECT_EQ(*tracker.findLocalIdByExchangeOrderId("x-800"), 8u);
  EXPECT_EQ(tracker.getStatus(8), OrderEventStatus::CANCELED);

  // Pruned with its entry.
  tracker.pruneTerminal();
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("x-800").has_value());
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("old-id").has_value());
  EXPECT_EQ(*tracker.findLocalIdByExchangeOrderId("new-id"), 2u);
}

TEST(OrderTrackerExchangeLookup, AnIdForAnOrderEnteredBeforeChangesNothing)
{
  const TimePoint early = now();
  waitPast(early);
  OrderTracker tracker;
  tracker.onSubmitted(makeOrder(1), "", "c-1");
  tracker.onSubmitted(makeOrder(2), "x-2", "c-2");
  const TimePoint updated = tracker.get(1)->lastUpdate;
  waitPast(updated);

  EXPECT_FALSE(tracker.onExchangeOrderId(1, "x-late", early));
  EXPECT_FALSE(tracker.onExchangeOrderId(
      1, "x-late", tracker.get(1)->createdAt - LrvxClock::duration(1)));
  EXPECT_FALSE(tracker.onExchangeOrderId(2, "x-2", early)) << "the id it has already";

  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::SUBMITTED);
  EXPECT_EQ(tracker.get(1)->exchangeOrderId, "");
  EXPECT_EQ(tracker.get(1)->lastUpdate, updated);
  EXPECT_FALSE(tracker.findLocalIdByExchangeOrderId("x-late").has_value());
  EXPECT_EQ(tracker.get(2)->exchangeOrderId, "x-2");
  EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("x-2"), std::make_optional<OrderId>(2));
}

TEST(OrderTrackerExchangeLookup, AnIdForAnOrderEnteredByThenIsSetAndIndexed)
{
  const std::vector<std::pair<std::string, std::chrono::seconds>> moments = {
      {"at the very moment", std::chrono::seconds(0)},
      {"later", std::chrono::seconds(1)},
  };
  for (const auto& [name, after] : moments)
  {
    SCOPED_TRACE(name);
    OrderTracker tracker;
    tracker.onSubmitted(makeOrder(1), "");
    tracker.onSubmitted(makeOrder(2), "x-2");
    const TimePoint enteredBy = tracker.get(2)->createdAt + after;

    EXPECT_TRUE(tracker.onExchangeOrderId(1, "x-1", enteredBy));
    EXPECT_EQ(tracker.get(1)->exchangeOrderId, "x-1");
    EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("x-1"), std::make_optional<OrderId>(1));

    // Everything else is as without a time.
    EXPECT_TRUE(tracker.onExchangeOrderId(1, "x-1", enteredBy));
    EXPECT_FALSE(tracker.onExchangeOrderId(1, "x-other", enteredBy));
    EXPECT_FALSE(tracker.onExchangeOrderId(1, "", enteredBy));
    EXPECT_FALSE(tracker.onExchangeOrderId(3, "x-3", enteredBy));
    EXPECT_TRUE(tracker.onExchangeOrderId(2, "x-2", enteredBy)) << "the very moment it was entered";
  }
}

// An amend passes the venue's id to the new order, and the answer to the submit
// of the old one brings the same id afterwards.
TEST(OrderTrackerExchangeLookup, AnIdForAnOrderThatHasEndedStaysWithTheLiveOrderThatHasIt)
{
  using End = std::function<bool(OrderTracker&)>;
  const std::vector<std::pair<std::string, End>> ends = {
      {"replaced",
       [](OrderTracker& t)
       {
         return t.onReplaced(1, makeOrder(3), "x-3");
       }},
      {"canceled",
       [](OrderTracker& t)
       {
         return t.onCanceled(1);
       }},
      {"expired",
       [](OrderTracker& t)
       {
         return t.onExpired(1);
       }},
      {"filled",
       [](OrderTracker& t)
       {
         return t.onFilled(1, Quantity::fromDouble(1.0));
       }},
      {"rejected",
       [](OrderTracker& t)
       {
         return t.onRejected(1, "refused");
       }},
  };
  for (const auto& [name, end] : ends)
  {
    SCOPED_TRACE(name);
    OrderTracker tracker;
    tracker.onSubmitted(makeOrder(1), "");
    ASSERT_TRUE(end(tracker));
    const auto status = tracker.getStatus(1);
    tracker.onSubmitted(makeOrder(2), "x-live");

    tracker.onExchangeOrderId(1, "x-live");

    EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("x-live"), std::make_optional<OrderId>(2));
    EXPECT_EQ(tracker.get(2)->exchangeOrderId, "x-live");
    EXPECT_EQ(tracker.getStatus(1), status);
    EXPECT_TRUE(tracker.isActive(2));
    tracker.pruneTerminal();
    EXPECT_EQ(tracker.findLocalIdByExchangeOrderId("x-live"), std::make_optional<OrderId>(2));

    OrderTracker alone;
    alone.onSubmitted(makeOrder(1), "");
    ASSERT_TRUE(end(alone));
    EXPECT_TRUE(alone.onExchangeOrderId(1, "x-free"));
    EXPECT_EQ(alone.get(1)->exchangeOrderId, "x-free");
    EXPECT_EQ(alone.findLocalIdByExchangeOrderId("x-free"), std::make_optional<OrderId>(1));
    EXPECT_EQ(alone.getStatus(1), status);
  }
}
