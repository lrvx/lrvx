/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Review finding 6 behind the execution tracker fix.
//
// OrderState::isTerminal() lists FILLED / CANCELED / REJECTED / EXPIRED but
// not REPLACED, which is the status OrderTracker::onReplaced() writes on the
// superseded order. A replaced order therefore stays "active" for the rest of
// the process: isActive() reports true, activeOrderCount() counts it, and
// pruneTerminal() refuses to drop it, so _orders grows by one entry per
// replace on a quoting strategy that amends continuously.

#include "lrvx/engine/engine_config.h"
#include "lrvx/execution/order_tracker.h"

#include <gtest/gtest.h>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

Order makeOrder(OrderId id, double price = 100.0, double quantity = 1.0)
{
  Order order;
  order.id = id;
  order.symbol = 7;
  order.side = Side::BUY;
  order.price = Price::fromDouble(price);
  order.quantity = Quantity::fromDouble(quantity);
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

// What an entry of the tracker should hold.
struct Entry
{
  OrderEventStatus status{};
  double price{0};
  double quantity{0};
  double filled{0};
  std::string exchangeOrderId;
  std::string clientOrderId;
};

void expectEntry(const OrderTracker& tracker, OrderId id, const Entry& expected)
{
  const auto state = tracker.get(id);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, expected.status);
  EXPECT_EQ(state->localOrder.id, id);
  EXPECT_EQ(state->localOrder.price, Price::fromDouble(expected.price));
  EXPECT_EQ(state->localOrder.quantity, Quantity::fromDouble(expected.quantity));
  EXPECT_EQ(state->filled, Quantity::fromDouble(expected.filled));
  EXPECT_EQ(state->exchangeOrderId, expected.exchangeOrderId);
  EXPECT_EQ(state->clientOrderId, expected.clientOrderId);
}

std::optional<OrderId> holderOf(const OrderTracker& tracker, std::string_view exchangeOrderId)
{
  return tracker.findLocalIdByExchangeOrderId(exchangeOrderId);
}

// Every entry that is there, compared by all it holds but the times.
void expectSameOrders(const OrderTracker& tracker, const OrderTracker& expected, OrderId last)
{
  EXPECT_EQ(tracker.totalOrderCount(), expected.totalOrderCount());
  EXPECT_EQ(tracker.activeOrderCount(), expected.activeOrderCount());
  for (OrderId id = 1; id <= last; ++id)
  {
    SCOPED_TRACE("order " + std::to_string(id));
    const auto state = expected.get(id);
    ASSERT_EQ(tracker.exists(id), state.has_value());
    if (state)
    {
      expectEntry(tracker, id,
                  {state->status, state->localOrder.price.toDouble(),
                   state->localOrder.quantity.toDouble(), state->filled.toDouble(),
                   state->exchangeOrderId, state->clientOrderId});
    }
  }
}

}  // namespace

TEST(OrderTrackerReplacedTest, ReplacedOrderIsTerminal)
{
  OrderTracker tracker;

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2), "ex-2"));

  auto superseded = tracker.get(1);
  ASSERT_TRUE(superseded.has_value());
  EXPECT_EQ(superseded->status, OrderEventStatus::REPLACED);
  EXPECT_TRUE(superseded->isTerminal());

  EXPECT_FALSE(tracker.isActive(1));
  EXPECT_TRUE(tracker.isActive(2));
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  EXPECT_EQ(tracker.totalOrderCount(), 2u);
}

// A replaced order is terminal, so no further lifecycle event may move it.
TEST(OrderTrackerReplacedTest, ReplacedOrderRefusesFurtherTransitions)
{
  OrderTracker tracker;

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2), "ex-2"));

  EXPECT_FALSE(tracker.onFilled(1, Quantity::fromDouble(0.5)));
  EXPECT_FALSE(tracker.onCanceled(1));
  EXPECT_FALSE(tracker.onExpired(1));
  EXPECT_FALSE(tracker.onPendingCancel(1));
  EXPECT_FALSE(tracker.onRejected(1, "late reject"));
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);

  // onFilled() has to ask isTerminal() rather than carry its own list of
  // terminal statuses: a private list is what let a replaced order keep
  // accumulating fills.
  auto superseded = tracker.get(1);
  ASSERT_TRUE(superseded.has_value());
  EXPECT_EQ(superseded->filled.raw(), 0);
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
}

// The same private-list hazard on the other status onFilled() used to miss.
TEST(OrderTrackerReplacedTest, FilledOrderRefusesAnotherFill)
{
  OrderTracker tracker;

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(1.0)));
  ASSERT_EQ(tracker.getStatus(1), OrderEventStatus::FILLED);

  EXPECT_FALSE(tracker.onFilled(1, Quantity::fromDouble(0.5)));

  auto state = tracker.get(1);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, OrderEventStatus::FILLED);
  EXPECT_EQ(state->filled.raw(), Quantity::fromDouble(1.0).raw());
}

// An amend on a tracker saturated with live orders succeeds by recycling the
// entry it supersedes. The superseded order has to be marked REPLACED before
// room is requested: ask first and the old order is still counted as live, so
// pruning cannot reclaim it and the replace is refused - which drops the
// venue's acknowledgement of an order that is already working.
TEST(OrderTrackerReplacedTest, AmendAtCapacityRecyclesTheSupersededOrder)
{
  OrderTracker tracker{4};

  for (OrderId id = 1; id <= 4; ++id)
  {
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(id), "ex"));
  }
  ASSERT_EQ(tracker.totalOrderCount(), 4u);
  ASSERT_EQ(tracker.activeOrderCount(), 4u);

  EXPECT_TRUE(tracker.onReplaced(1, makeOrder(5), "ex-5"));

  EXPECT_EQ(tracker.totalOrderCount(), 4u);
  EXPECT_EQ(tracker.activeOrderCount(), 4u);
  EXPECT_TRUE(tracker.isActive(5));
  EXPECT_FALSE(tracker.isActive(1));
  for (OrderId id = 2; id <= 4; ++id)
  {
    EXPECT_TRUE(tracker.isActive(id)) << "live order " << id << " was lost to the amend";
  }
}

// isTerminal() must stay narrow: a live order is not swept away by a fix that
// simply returns true for everything.
TEST(OrderTrackerReplacedTest, LiveOrdersStayActiveAndSurvivePruning)
{
  OrderTracker tracker;

  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), "ex-2"));
  ASSERT_TRUE(tracker.onFilled(2, Quantity::fromDouble(0.25)));
  ASSERT_TRUE(tracker.onPendingCancel(1));

  EXPECT_EQ(tracker.getStatus(2), OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(tracker.activeOrderCount(), 2u);

  tracker.pruneTerminal();

  EXPECT_EQ(tracker.totalOrderCount(), 2u);
  EXPECT_TRUE(tracker.exists(1));
  EXPECT_TRUE(tracker.exists(2));
}

TEST(OrderTrackerReplacedTest, PruneTerminalCollapsesAReplaceChain)
{
  OrderTracker tracker;

  constexpr int kAmends = 64;

  OrderId current = 1;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(current), "ex-1"));
  for (int i = 0; i < kAmends; ++i)
  {
    const OrderId next = current + 1;
    ASSERT_TRUE(tracker.onReplaced(current, makeOrder(next), "ex"));
    current = next;
  }

  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  EXPECT_EQ(tracker.totalOrderCount(), static_cast<size_t>(kAmends) + 1u);

  tracker.pruneTerminal();

  EXPECT_EQ(tracker.totalOrderCount(), 1u);
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  ASSERT_TRUE(tracker.exists(current));
  EXPECT_EQ(tracker.getStatus(current), OrderEventStatus::SUBMITTED);
  EXPECT_FALSE(tracker.exists(1));
}

// Nothing calls pruneTerminal() on the live path, so the tracker has to bound
// itself: a long amend chain must not push the map past the configured
// capacity, and the one live order must survive the trimming.
TEST(OrderTrackerReplacedTest, ReplaceChainStaysWithinDefaultCapacity)
{
  OrderTracker tracker;

  const size_t capacity = static_cast<size_t>(config::ORDER_TRACKER_CAPACITY);
  const size_t amends = capacity * 2;

  OrderId current = 1;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(current), "ex-1"));
  for (size_t i = 0; i < amends; ++i)
  {
    const OrderId next = current + 1;
    ASSERT_TRUE(tracker.onReplaced(current, makeOrder(next), "ex"));
    current = next;
    ASSERT_LE(tracker.totalOrderCount(), capacity) << "after " << (i + 1) << " amends";
  }

  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  ASSERT_TRUE(tracker.exists(current));
  EXPECT_EQ(tracker.getStatus(current), OrderEventStatus::SUBMITTED);
}

// Same bound on the plain submit/cancel cycle: terminal entries are recycled,
// never accumulated.
TEST(OrderTrackerReplacedTest, SubmitCancelCyclesStayWithinDefaultCapacity)
{
  OrderTracker tracker;

  const size_t capacity = static_cast<size_t>(config::ORDER_TRACKER_CAPACITY);
  const size_t cycles = capacity * 2;

  for (size_t i = 0; i < cycles; ++i)
  {
    const OrderId id = static_cast<OrderId>(i) + 1;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(id), "ex"));
    ASSERT_TRUE(tracker.onCanceled(id));
    ASSERT_LE(tracker.totalOrderCount(), capacity) << "after " << (i + 1) << " cycles";
  }

  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}

// ----- A replacement under the id of the order it replaces -----

TEST(OrderTrackerReplacedTest, AReplacementUnderTheSameIdTakesOverTheEntry)
{
  using Step = std::function<void(OrderTracker&)>;
  const std::vector<std::pair<std::string, Step>> states = {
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
      // The venue reports the end of the old order before it answers the replace.
      {"canceled",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onCanceled(1));
       }},
      {"partly filled, then canceled",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onFilled(1, Quantity::fromDouble(0.4)));
         ASSERT_TRUE(t.onCanceled(1));
       }},
  };

  for (const auto& [name, reach] : states)
  {
    SCOPED_TRACE(name);
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
    ASSERT_NO_FATAL_FAILURE(reach(tracker));
    const auto before = tracker.get(1);
    waitPast(before->lastUpdate);

    EXPECT_TRUE(tracker.onReplaced(1, makeOrder(1, 101.0, 3.0), "ex-2", "c-2"));

    expectEntry(tracker, 1, {OrderEventStatus::SUBMITTED, 101.0, 3.0, 0.0, "ex-2", "c-2"});
    EXPECT_TRUE(tracker.isActive(1));
    EXPECT_EQ(tracker.totalOrderCount(), 1u);
    EXPECT_EQ(tracker.activeOrderCount(), 1u);
    EXPECT_EQ(holderOf(tracker, "ex-2"), std::make_optional<OrderId>(1));
    EXPECT_FALSE(holderOf(tracker, "ex-1").has_value());
    EXPECT_EQ(tracker.get(1)->createdAt, before->createdAt);
    EXPECT_GE(tracker.get(1)->lastUpdate, before->lastUpdate);
  }
}

TEST(OrderTrackerReplacedTest, AnOrderReplacedUnderItsOwnIdLivesOn)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
  const TimePoint created = tracker.get(1)->createdAt;
  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(1, 101.0, 3.0), "ex-2", "c-2"));

  // Its own size counts, not the one of the old order.
  EXPECT_TRUE(tracker.onFilled(1, Quantity::fromDouble(1.0)));
  expectEntry(tracker, 1, {OrderEventStatus::PARTIALLY_FILLED, 101.0, 3.0, 1.0, "ex-2", "c-2"});

  EXPECT_TRUE(tracker.onReplaced(1, makeOrder(1, 102.0, 2.0), "ex-3", "c-3"));
  expectEntry(tracker, 1, {OrderEventStatus::SUBMITTED, 102.0, 2.0, 0.0, "ex-3", "c-3"});
  EXPECT_EQ(tracker.get(1)->createdAt, created);
  EXPECT_FALSE(holderOf(tracker, "ex-2").has_value());
  EXPECT_EQ(holderOf(tracker, "ex-3"), std::make_optional<OrderId>(1));

  EXPECT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.5)));
  EXPECT_TRUE(tracker.onPendingCancel(1));
  EXPECT_TRUE(tracker.onCanceled(1));
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_EQ(tracker.totalOrderCount(), 1u);
  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}

TEST(OrderTrackerReplacedTest, AReplacementUnderTheSameIdCanKeepTheVenuesId)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "c-1"));

  EXPECT_TRUE(tracker.onReplaced(1, makeOrder(1, 101.0, 3.0), "ex-1", "c-1"));

  EXPECT_EQ(tracker.get(1)->exchangeOrderId, "ex-1");
  EXPECT_EQ(holderOf(tracker, "ex-1"), std::make_optional<OrderId>(1));
}

// It needs no room, so nothing is refused and no history is dropped for it.
TEST(OrderTrackerReplacedTest, AReplacementUnderTheSameIdFitsAFullTracker)
{
  for (const bool inPlace : {false, true})
  {
    SCOPED_TRACE(inPlace ? "amended" : "replaced");
    const auto replace = [&](OrderTracker& tracker, OrderId id)
    {
      const Order order = makeOrder(id, 101.0, 3.0);
      return inPlace ? tracker.onAmended(id, order, "ex-new").has_value()
                     : tracker.onReplaced(id, order, "ex-new");
    };

    OrderTracker live(2);
    ASSERT_TRUE(live.onSubmitted(makeOrder(1), "ex-1"));
    ASSERT_TRUE(live.onSubmitted(makeOrder(2), "ex-2"));
    EXPECT_TRUE(replace(live, 1));
    EXPECT_TRUE(live.isActive(1));
    EXPECT_TRUE(live.isActive(2));
    EXPECT_EQ(live.get(1)->exchangeOrderId, "ex-new");
    EXPECT_EQ(live.totalOrderCount(), 2u);

    OrderTracker withHistory(2);
    ASSERT_TRUE(withHistory.onSubmitted(makeOrder(1), "ex-1"));
    ASSERT_TRUE(withHistory.onSubmitted(makeOrder(2), "ex-2"));
    ASSERT_TRUE(withHistory.onCanceled(2));
    EXPECT_TRUE(replace(withHistory, 1));
    EXPECT_TRUE(withHistory.isActive(1));
    EXPECT_EQ(withHistory.getStatus(2), OrderEventStatus::CANCELED);
    EXPECT_EQ(holderOf(withHistory, "ex-2"), std::make_optional<OrderId>(2));
  }

  // The entry itself is the only one that has ended.
  OrderTracker tracker(2);
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1"));
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), "ex-2"));
  ASSERT_TRUE(tracker.onCanceled(1));
  const TimePoint created = tracker.get(1)->createdAt;
  waitPast(created);
  EXPECT_TRUE(tracker.onReplaced(1, makeOrder(1), "ex-new"));
  EXPECT_EQ(tracker.activeOrderCount(), 2u);
  EXPECT_EQ(tracker.get(1)->createdAt, created);
}

// ----- An order the venue changes in place -----

TEST(OrderTrackerAmendedTest, TheNewOrderCarriesWhatTheOldOneFilled)
{
  struct Case
  {
    std::string name;
    std::string given;
    std::string held;
  };
  const Case cases[] = {
      {"the id stays", "", "ex-1"},
      {"the same id is named", "ex-1", "ex-1"},
      {"another id is named", "ex-2", "ex-2"},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
    ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.3)));

    EXPECT_TRUE(tracker.onAmended(1, makeOrder(2, 101.0, 2.0), c.given, "c-1"));

    EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
    expectEntry(tracker, 2, {OrderEventStatus::PARTIALLY_FILLED, 101.0, 2.0, 0.3, c.held, "c-1"});
    EXPECT_FALSE(tracker.isActive(1));
    EXPECT_TRUE(tracker.isActive(2));
    EXPECT_EQ(tracker.totalOrderCount(), 2u);
    EXPECT_EQ(holderOf(tracker, c.held), std::make_optional<OrderId>(2));

    // The old entry goes, and the id it had passed on stays with the new one.
    tracker.pruneTerminal();
    EXPECT_FALSE(tracker.exists(1));
    EXPECT_EQ(holderOf(tracker, c.held), std::make_optional<OrderId>(2));

    EXPECT_TRUE(tracker.onFilled(2, Quantity::fromDouble(1.6)));
    EXPECT_EQ(tracker.getStatus(2), OrderEventStatus::PARTIALLY_FILLED);
    EXPECT_TRUE(tracker.onFilled(2, Quantity::fromDouble(0.1)));
    EXPECT_EQ(tracker.getStatus(2), OrderEventStatus::FILLED);
  }
}

TEST(OrderTrackerAmendedTest, AnOrderWithoutAVenueIdPassesNoneOn)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "", "c-1"));

  EXPECT_TRUE(tracker.onAmended(1, makeOrder(2), "", "c-1"));

  EXPECT_EQ(tracker.get(2)->exchangeOrderId, "");
  EXPECT_FALSE(holderOf(tracker, "").has_value());
  EXPECT_TRUE(tracker.onExchangeOrderId(2, "ex-1"));
  EXPECT_EQ(holderOf(tracker, "ex-1"), std::make_optional<OrderId>(2));
}

TEST(OrderTrackerAmendedTest, AnOrderAmendedUnderItsOwnIdKeepsItsEntry)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.3)));
  const auto before = tracker.get(1);
  waitPast(before->lastUpdate);

  EXPECT_TRUE(tracker.onAmended(1, makeOrder(1, 101.0, 2.0), "", "c-1"));

  expectEntry(tracker, 1, {OrderEventStatus::PARTIALLY_FILLED, 101.0, 2.0, 0.3, "ex-1", "c-1"});
  EXPECT_TRUE(tracker.isActive(1));
  EXPECT_EQ(tracker.totalOrderCount(), 1u);
  EXPECT_EQ(tracker.activeOrderCount(), 1u);
  EXPECT_EQ(holderOf(tracker, "ex-1"), std::make_optional<OrderId>(1));
  EXPECT_EQ(tracker.get(1)->createdAt, before->createdAt);
  EXPECT_GE(tracker.get(1)->lastUpdate, before->lastUpdate);

  // What fills between the two amends counts towards the size of the second.
  EXPECT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.5)));
  EXPECT_TRUE(tracker.onAmended(1, makeOrder(1, 102.0, 4.0), "ex-2", "c-1"));
  expectEntry(tracker, 1, {OrderEventStatus::PARTIALLY_FILLED, 102.0, 4.0, 0.8, "ex-2", "c-1"});
  EXPECT_EQ(holderOf(tracker, "ex-2"), std::make_optional<OrderId>(1));
  EXPECT_FALSE(holderOf(tracker, "ex-1").has_value());
  EXPECT_EQ(tracker.get(1)->createdAt, before->createdAt);

  EXPECT_TRUE(tracker.onCanceled(1));
  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}

TEST(OrderTrackerAmendedTest, TheStatusFollowsTheNewSize)
{
  struct Case
  {
    double filled;
    double newSize;
    OrderEventStatus status;
  };
  const Case cases[] = {
      {0.0, 2.0, OrderEventStatus::SUBMITTED},
      {0.0, 0.5, OrderEventStatus::SUBMITTED},
      {0.3, 2.0, OrderEventStatus::PARTIALLY_FILLED},
      {0.3, 0.4, OrderEventStatus::PARTIALLY_FILLED},
      // A later amend can have made it bigger, so the venue says when it is full.
      {0.3, 0.3, OrderEventStatus::PARTIALLY_FILLED},
      {0.3, 0.2, OrderEventStatus::PARTIALLY_FILLED},
      // It was full, and the amend gives it more to do.
      {1.0, 2.0, OrderEventStatus::PARTIALLY_FILLED},
  };
  for (const Case& c : cases)
  {
    for (const OrderId newId : {OrderId{1}, OrderId{2}})
    {
      SCOPED_TRACE(std::to_string(c.filled) + " filled, new size " + std::to_string(c.newSize) +
                   ", id " + std::to_string(newId));
      OrderTracker tracker;
      ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
      if (c.filled > 0)
      {
        ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(c.filled)));
      }

      EXPECT_TRUE(tracker.onAmended(1, makeOrder(newId, 100.0, c.newSize), "", "c-1"));

      expectEntry(tracker, newId, {c.status, 100.0, c.newSize, c.filled, "ex-1", "c-1"});
      EXPECT_TRUE(tracker.isActive(newId));
    }
  }
}

// The answer to the amend comes when the order is over.
TEST(OrderTrackerAmendedTest, AnOrderThatHasEndedStaysEnded)
{
  using End = std::function<bool(OrderTracker&)>;
  const std::vector<std::pair<OrderEventStatus, End>> ends = {
      {OrderEventStatus::CANCELED,
       [](OrderTracker& t)
       {
         return t.onCanceled(1);
       }},
      {OrderEventStatus::EXPIRED,
       [](OrderTracker& t)
       {
         return t.onExpired(1);
       }},
  };
  for (const auto& [status, end] : ends)
  {
    for (const double filled : {0.0, 0.3})
    {
      for (const OrderId newId : {OrderId{1}, OrderId{2}})
      {
        SCOPED_TRACE(std::string(status == OrderEventStatus::CANCELED ? "canceled, " : "expired, ") +
                     std::to_string(filled) + " filled, id " + std::to_string(newId));
        OrderTracker tracker;
        ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
        if (filled > 0)
        {
          ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(filled)));
        }
        ASSERT_TRUE(end(tracker));

        const auto amendment = tracker.onAmended(1, makeOrder(newId, 101.0, 2.0), "", "c-1");

        ASSERT_TRUE(amendment.has_value());
        EXPECT_TRUE(amendment->isOver);
        EXPECT_EQ(amendment->order.id, 1u);
        EXPECT_EQ(amendment->order.filledQuantity, Quantity::fromDouble(filled));
        EXPECT_EQ(amendment->newOrder.id, newId);
        expectEntry(tracker, 1, {status, 100.0, 1.0, filled, "ex-1", "c-1"});
        EXPECT_EQ(tracker.totalOrderCount(), 1u);
        EXPECT_EQ(tracker.activeOrderCount(), 0u);
        EXPECT_FALSE(tracker.onFilled(1, Quantity::fromDouble(0.1)));
      }
    }
  }
}

// Two amends are sent while the order has the id 1: one gives it the id 2, the
// other keeps the 1. The venue has one order, whichever answer comes first.
TEST(OrderTrackerAmendedTest, TwoAmendsOnTheirWayLeaveOneOrder)
{
  for (const char* named : {"", "ex-1"})
  {
    for (const OrderId first : {OrderId{2}, OrderId{1}})
    {
      SCOPED_TRACE("venue id '" + std::string(named) + "', first id " + std::to_string(first));
      OrderTracker tracker;
      ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
      ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.3)));

      EXPECT_TRUE(tracker.onAmended(1, makeOrder(first, 101.0, 2.0), named, "c-1"));
      ASSERT_TRUE(tracker.onFilled(first, Quantity::fromDouble(0.2)));
      const auto before = tracker.get(first);
      waitPast(before->lastUpdate);
      EXPECT_TRUE(tracker.onAmended(1, makeOrder(3 - first, 102.0, 3.0), named, "c-1"));

      expectEntry(tracker, 2,
                  {OrderEventStatus::PARTIALLY_FILLED, 102.0, 3.0, 0.5, "ex-1", "c-1"});
      EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
      EXPECT_EQ(tracker.activeOrderCount(), 1u);
      EXPECT_EQ(tracker.totalOrderCount(), 2u);
      EXPECT_EQ(holderOf(tracker, "ex-1"), std::make_optional<OrderId>(2));
      if (first == 2)
      {
        EXPECT_EQ(tracker.get(2)->createdAt, before->createdAt);
        EXPECT_GT(tracker.get(2)->lastUpdate, before->lastUpdate);
      }

      // The venue names the order by the client id it was placed with.
      OrderEvent filled;
      filled.status = OrderEventStatus::FILLED;
      filled.order = makeOrder(1, 102.0, 3.0);
      filled.order.filledQuantity = Quantity::fromDouble(3.0);
      tracker.onVenueEvent(filled, "ex-1", OrderId{1});
      expectEntry(tracker, 2, {OrderEventStatus::FILLED, 102.0, 3.0, 3.0, "ex-1", "c-1"});
      EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
      EXPECT_EQ(tracker.activeOrderCount(), 0u);
    }
  }
}

// The venue made the order 6 and then 7 and has filled 6 of it. The answers come
// the other way round.
TEST(OrderTrackerAmendedTest, AnOlderSizeDoesNotCloseTheOrder)
{
  for (const OrderId second : {OrderId{1}, OrderId{2}})
  {
    SCOPED_TRACE("second id " + std::to_string(second));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 5.0), "ex-1", "c-1"));
    OrderEvent part;
    part.status = OrderEventStatus::PARTIALLY_FILLED;
    part.order = makeOrder(1, 100.0, 7.0);
    part.order.filledQuantity = Quantity::fromDouble(6.0);
    tracker.onVenueEvent(part, "ex-1", OrderId{1});

    EXPECT_TRUE(tracker.onAmended(1, makeOrder(second, 100.0, 7.0), "ex-1", "c-1"));
    EXPECT_TRUE(tracker.onAmended(1, makeOrder(1, 100.0, 6.0), "ex-1", "c-1"));

    EXPECT_EQ(tracker.getStatus(second), OrderEventStatus::PARTIALLY_FILLED);
    EXPECT_EQ(tracker.activeOrderCount(), 1u);

    OrderEvent filled = part;
    filled.status = OrderEventStatus::FILLED;
    filled.order.filledQuantity = Quantity::fromDouble(7.0);
    tracker.onVenueEvent(filled, "ex-1", OrderId{1});
    EXPECT_EQ(tracker.getStatus(second), OrderEventStatus::FILLED);
    EXPECT_EQ(tracker.get(second)->filled, Quantity::fromDouble(7.0));
    EXPECT_EQ(tracker.activeOrderCount(), 0u);
  }
}

// Both amends give the order a new id. It goes by the one whose answer is last.
TEST(OrderTrackerAmendedTest, TwoNewIdsLeaveOneOrder)
{
  for (const OrderId first : {OrderId{2}, OrderId{3}})
  {
    SCOPED_TRACE("first id " + std::to_string(first));
    const OrderId last = 5 - first;
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));

    EXPECT_TRUE(tracker.onAmended(1, makeOrder(first, 101.0, 2.0), "ex-1", "c-1"));
    ASSERT_TRUE(tracker.onFilled(first, Quantity::fromDouble(0.4)));
    EXPECT_TRUE(tracker.onAmended(1, makeOrder(last, 102.0, 3.0), "ex-1", "c-1"));

    expectEntry(tracker, last,
                {OrderEventStatus::PARTIALLY_FILLED, 102.0, 3.0, 0.4, "ex-1", "c-1"});
    EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
    EXPECT_EQ(tracker.getStatus(first), OrderEventStatus::REPLACED);
    EXPECT_EQ(tracker.activeOrderCount(), 1u);
    EXPECT_EQ(holderOf(tracker, "ex-1"), std::make_optional<OrderId>(last));
  }
}

// The answer to the submit has not come, so only the amends name the order.
TEST(OrderTrackerAmendedTest, TheAnswerToTheAmendNamesAnOrderThatHadNoVenueId)
{
  for (const OrderId second : {OrderId{1}, OrderId{3}})
  {
    SCOPED_TRACE("second id " + std::to_string(second));
    const OrderId live = second == 1 ? 2 : 3;
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "", "c-1"));
    ASSERT_TRUE(tracker.onAmended(1, makeOrder(2, 101.0, 2.0), "ex-1", "c-1"));

    EXPECT_TRUE(tracker.onAmended(1, makeOrder(second, 102.0, 3.0), "ex-1", "c-1"));

    expectEntry(tracker, live, {OrderEventStatus::SUBMITTED, 102.0, 3.0, 0.0, "ex-1", "c-1"});
    EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
    EXPECT_EQ(tracker.activeOrderCount(), 1u);
  }
}

TEST(OrderTrackerAmendedTest, AnAmendOfAReplacedOrderIsAboutTheEntryThatHasItNow)
{
  using Before = std::function<void(OrderTracker&)>;
  struct Case
  {
    std::string name;
    Before before;
    OrderId newId;
    OrderId live;
  };
  const Before nothing = [](OrderTracker&) {
  };
  const Case cases[] = {
      {"its own id", nothing, 1, 2},
      {"the id it has now", nothing, 2, 2},
      {"a third id", nothing, 3, 3},
      {"its own id, replaced twice",
       [](OrderTracker& t)
       {
         ASSERT_TRUE(t.onAmended(2, makeOrder(3), "ex-1", "c-1"));
       },
       1, 3},
      {"its own id, the entry is gone",
       [](OrderTracker& t)
       {
         t.pruneTerminal();
         ASSERT_FALSE(t.exists(1));
       },
       1, 2},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
    ASSERT_TRUE(tracker.onFilled(1, Quantity::fromDouble(0.3)));
    ASSERT_TRUE(tracker.onAmended(1, makeOrder(2, 101.0, 2.0), "ex-1", "c-1"));
    c.before(tracker);

    EXPECT_TRUE(tracker.onAmended(1, makeOrder(c.newId, 102.0, 3.0), "ex-1", "c-1"));

    expectEntry(tracker, c.live,
                {OrderEventStatus::PARTIALLY_FILLED, 102.0, 3.0, 0.3, "ex-1", "c-1"});
    EXPECT_EQ(tracker.activeOrderCount(), 1u);
    EXPECT_EQ(holderOf(tracker, "ex-1"), std::make_optional<OrderId>(c.live));
    for (OrderId id = 1; id < c.live; ++id)
    {
      EXPECT_FALSE(tracker.isActive(id)) << id;
    }
  }
}

// An order can keep its venue id through a replace too.
TEST(OrderTrackerAmendedTest, AnAmendThatNamesNoVenueIdIsAboutTheOneOfTheEntry)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2, 101.0, 2.0), "ex-1", "c-1"));

  EXPECT_TRUE(tracker.onAmended(1, makeOrder(1, 102.0, 3.0), "", "c-1"));

  expectEntry(tracker, 2, {OrderEventStatus::SUBMITTED, 102.0, 3.0, 0.0, "ex-1", "c-1"});
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
}

// The answer to the second amend comes when the order is over.
TEST(OrderTrackerAmendedTest, AnAmendOfAReplacedOrderDoesNotReopenTheOneThatHasEnded)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1), "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onAmended(1, makeOrder(2, 101.0, 2.0), "", "c-1"));
  ASSERT_TRUE(tracker.onCanceled(2));

  const auto amendment = tracker.onAmended(1, makeOrder(1, 102.0, 3.0), "", "c-1");

  ASSERT_TRUE(amendment.has_value());
  EXPECT_TRUE(amendment->isOver);
  EXPECT_EQ(amendment->order.id, 2u);
  EXPECT_EQ(amendment->newOrder.id, 2u);
  EXPECT_EQ(tracker.getStatus(1), OrderEventStatus::REPLACED);
  expectEntry(tracker, 2, {OrderEventStatus::CANCELED, 101.0, 2.0, 0.0, "ex-1", "c-1"});
  EXPECT_EQ(tracker.activeOrderCount(), 0u);
}

// The end came before both answers, so neither amend has changed the order.
TEST(OrderTrackerAmendedTest, TwoAmendsOfAnOrderThatHasEndedLeaveItAsItIs)
{
  for (const OrderId second : {OrderId{1}, OrderId{2}})
  {
    SCOPED_TRACE("second id " + std::to_string(second));
    OrderTracker tracker;
    ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
    ASSERT_TRUE(tracker.onCanceled(1));

    for (const Order& order : {makeOrder(2, 101.0, 2.0), makeOrder(second, 102.0, 3.0)})
    {
      const auto amendment = tracker.onAmended(1, order, "ex-1", "c-1");
      ASSERT_TRUE(amendment.has_value());
      EXPECT_TRUE(amendment->isOver);
      EXPECT_EQ(amendment->order.id, 1u);
      EXPECT_EQ(amendment->newOrder.id, order.id);
    }

    expectEntry(tracker, 1, {OrderEventStatus::CANCELED, 100.0, 1.0, 0.0, "ex-1", "c-1"});
    EXPECT_EQ(tracker.totalOrderCount(), 1u);
  }
}

// Another order of the venue took its place, and no entry has the first one.
TEST(OrderTrackerAmendedTest, AReplacedOrderThatNoEntryHasIsNotReopened)
{
  for (const auto& [named, newId] : std::initializer_list<std::pair<const char*, OrderId>>{
           {"", 1}, {"ex-1", 1}, {"ex-9", 1}, {"", 3}, {"ex-1", 3}, {"ex-9", 3}})
  {
    SCOPED_TRACE("venue id '" + std::string(named) + "', new id " + std::to_string(newId));
    OrderTracker tracker;
    OrderTracker expected;
    for (OrderTracker* t : {&tracker, &expected})
    {
      ASSERT_TRUE(t->onSubmitted(makeOrder(1), "ex-1", "c-1"));
      ASSERT_TRUE(t->onReplaced(1, makeOrder(2, 101.0, 2.0), "ex-2", "c-2"));
    }

    EXPECT_FALSE(tracker.onAmended(1, makeOrder(newId, 102.0, 3.0), named, "c-1"));

    expectSameOrders(tracker, expected, 3);
    for (const char* id : {"ex-1", "ex-2", "ex-9"})
    {
      EXPECT_EQ(holderOf(tracker, id), holderOf(expected, id)) << id;
    }
  }
}

// A venue that places a new order has two of them after two replaces.
TEST(OrderTrackerReplacedTest, ASecondReplaceOfAnOrderHasAnEntryOfItsOwn)
{
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(1, 100.0, 1.0), "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onReplaced(1, makeOrder(2, 101.0, 2.0), "ex-2", "c-2"));

  EXPECT_TRUE(tracker.onReplaced(1, makeOrder(1, 102.0, 3.0), "ex-3", "c-3"));

  expectEntry(tracker, 1, {OrderEventStatus::SUBMITTED, 102.0, 3.0, 0.0, "ex-3", "c-3"});
  expectEntry(tracker, 2, {OrderEventStatus::SUBMITTED, 101.0, 2.0, 0.0, "ex-2", "c-2"});
  EXPECT_EQ(tracker.activeOrderCount(), 2u);
}

// Whether the venue has to be told a trigger: it may have another one.
TEST(OrderTrackerAmendedTest, ATriggerIsToldOnceAnotherHasBeenAskedFor)
{
  const auto stop = [](OrderId id, double trigger)
  {
    Order order = makeOrder(id);
    order.type = OrderType::STOP_LIMIT;
    order.triggerPrice = Price::fromDouble(trigger);
    return order;
  };
  const Price had = Price::fromDouble(90.0);
  const Price other = Price::fromDouble(95.0);
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(stop(1, 90.0), "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onSubmitted(stop(5, 90.0), "ex-5", "c-5"));

  EXPECT_FALSE(tracker.onTriggerAsked(1, had));
  EXPECT_FALSE(tracker.onTriggerAsked(1, had));
  ASSERT_TRUE(tracker.onAmended(1, stop(2, 90.0), "", "c-1"));
  EXPECT_FALSE(tracker.onTriggerAsked(2, had));

  // The order has another id by now.
  EXPECT_TRUE(tracker.onTriggerAsked(1, other));
  EXPECT_TRUE(tracker.onTriggerAsked(2, had));
  ASSERT_TRUE(tracker.onAmended(2, stop(3, 90.0), "", "c-1"));
  EXPECT_TRUE(tracker.onTriggerAsked(3, had));

  EXPECT_FALSE(tracker.onTriggerAsked(5, had)) << "another order";
  EXPECT_TRUE(tracker.onTriggerAsked(9, had)) << "nothing is known of this one";
}

// Past its trigger the order can have been anywhere between the two.
TEST(OrderTrackerAmendedTest, AfterTheTriggerOnlyANewOneIsTold)
{
  using Status = OrderEventStatus;
  const Price had = Price::fromDouble(90.0);
  const Price asked = Price::fromDouble(95.0);
  const Price other = Price::fromDouble(97.0);
  Order stop = makeOrder(1);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = had;
  const auto hear = [](OrderTracker& tracker, Status status, double filled = 0.0)
  {
    OrderEvent ev;
    ev.status = status;
    ev.order.filledQuantity = Quantity::fromDouble(filled);
    tracker.onVenueEvent(ev, "ex-1", std::nullopt);
  };
  struct Case
  {
    std::vector<Status> reports;
    double filled;
    bool isOver;
  };
  for (const Case& c : {Case{{Status::TRIGGERED}, 0.0, true},
                        Case{{Status::PENDING_TRIGGER, Status::SUBMITTED}, 0.0, true},
                        Case{{Status::PENDING_TRIGGER, Status::TRIGGERED, Status::SUBMITTED}, 0.0, true},
                        Case{{Status::PARTIALLY_FILLED}, 0.2, true},
                        Case{{}, 0.0, false},
                        Case{{Status::SUBMITTED}, 0.0, false},
                        Case{{Status::SUBMITTED, Status::PENDING_TRIGGER}, 0.0, false}})
  {
    for (const bool isAskedBefore : {true, false})
    {
      SCOPED_TRACE(std::to_string(c.reports.size()) + " reports, the last " +
                   std::to_string(c.reports.empty() ? -1 : static_cast<int>(c.reports.back())) +
                   (isAskedBefore ? ", asked before" : ""));
      OrderTracker tracker;
      ASSERT_TRUE(tracker.onSubmitted(stop, "ex-1", "c-1"));
      if (isAskedBefore)
      {
        ASSERT_TRUE(tracker.onTriggerAsked(1, asked));
      }
      for (const Status status : c.reports)
      {
        hear(tracker, status, c.filled);
      }

      EXPECT_EQ(tracker.onTriggerAsked(1, had), !c.isOver && isAskedBefore);
      if (isAskedBefore)
      {
        EXPECT_EQ(tracker.onTriggerAsked(1, asked), !c.isOver);
      }
      // The order takes what is known of it along to another id.
      Order moved = stop;
      moved.id = 2;
      ASSERT_TRUE(tracker.onAmended(1, moved, "", "c-1"));
      EXPECT_EQ(tracker.onTriggerAsked(2, had), !c.isOver && isAskedBefore);
      if (isAskedBefore)
      {
        EXPECT_EQ(tracker.onTriggerAsked(2, asked), !c.isOver);
      }
      EXPECT_TRUE(tracker.onTriggerAsked(2, other));
      EXPECT_TRUE(tracker.onTriggerAsked(2, other)) << "the venue has refused it";
    }
  }
}

// Two amends were on their way when it triggered, and one has been answered.
TEST(OrderTrackerAmendedTest, AfterTheTriggerTheOneAskedForLastIsNotNew)
{
  Order stop = makeOrder(1);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = Price::fromDouble(90.0);
  Order moved = stop;
  moved.triggerPrice = Price::fromDouble(95.0);
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(stop, "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onTriggerAsked(1, moved.triggerPrice));
  ASSERT_TRUE(tracker.onTriggerAsked(1, stop.triggerPrice));
  OrderEvent ev;
  ev.status = OrderEventStatus::TRIGGERED;
  tracker.onVenueEvent(ev, "ex-1", std::nullopt);
  ASSERT_TRUE(tracker.onAmended(1, moved, "", "c-1"));

  EXPECT_FALSE(tracker.onTriggerAsked(1, stop.triggerPrice));
  EXPECT_FALSE(tracker.onTriggerAsked(1, moved.triggerPrice));
}

TEST(OrderTrackerAmendedTest, AnOrderThatWaitsForItsTriggerDoesSoUnderAnotherId)
{
  Order stop = makeOrder(1);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = Price::fromDouble(90.0);
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(stop, "ex-1", "c-1"));
  ASSERT_TRUE(tracker.onTriggerAsked(1, Price::fromDouble(95.0)));
  OrderEvent ev;
  ev.status = OrderEventStatus::PENDING_TRIGGER;
  tracker.onVenueEvent(ev, "ex-1", std::nullopt);
  stop.id = 2;
  ASSERT_TRUE(tracker.onAmended(1, stop, "", "c-1"));
  ASSERT_TRUE(tracker.onTriggerAsked(2, stop.triggerPrice));

  ev.status = OrderEventStatus::SUBMITTED;
  tracker.onVenueEvent(ev, "ex-1", std::nullopt);

  EXPECT_FALSE(tracker.onTriggerAsked(2, stop.triggerPrice));
}

// An order that the venue puts in the place of another one starts anew.
TEST(OrderTrackerAmendedTest, AnotherOrderHasATriggerOfItsOwn)
{
  Order stop = makeOrder(1);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = Price::fromDouble(90.0);
  OrderTracker tracker;
  ASSERT_TRUE(tracker.onSubmitted(stop, "ex-1", "c-1"));
  OrderEvent ev;
  ev.status = OrderEventStatus::TRIGGERED;
  tracker.onVenueEvent(ev, "ex-1", std::nullopt);

  ASSERT_TRUE(tracker.onReplaced(1, stop, "ex-2", "c-2"));

  EXPECT_TRUE(tracker.onTriggerAsked(1, Price::fromDouble(95.0)));
  EXPECT_TRUE(tracker.onTriggerAsked(1, stop.triggerPrice));
}

TEST(OrderTrackerAmendedTest, AnAmendOfAnUnknownOrderIsAReplacementOfOne)
{
  constexpr OrderId kUnknown = 9;
  struct Case
  {
    std::string name;
    std::size_t capacity;
    OrderId newId;
    std::string exchangeOrderId;
  };
  const Case cases[] = {
      {"a new id", 8, 5, "ex-5"},
      {"a new id, no venue id", 8, 5, ""},
      {"the unknown id itself", 8, kUnknown, "ex-9"},
      {"the id of a live order", 8, 1, "ex-5"},
      {"the id of a rejected order", 8, 2, "ex-5"},
      {"no room", 2, 5, "ex-5"},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    OrderTracker amended(c.capacity);
    OrderTracker replaced(c.capacity);
    for (OrderTracker* tracker : {&amended, &replaced})
    {
      ASSERT_TRUE(tracker->onSubmitted(makeOrder(1), "ex-1", "c-1"));
      ASSERT_TRUE(tracker->onSubmitted(makeOrder(2), "ex-2", "c-2"));
      if (c.newId == 2)
      {
        ASSERT_TRUE(tracker->onRejected(2, "refused"));
      }
    }
    const Order order = makeOrder(c.newId, 101.0, 2.0);

    const bool taken = replaced.onReplaced(kUnknown, order, c.exchangeOrderId, "c-5");
    const auto amendment = amended.onAmended(kUnknown, order, c.exchangeOrderId, "c-5");
    ASSERT_EQ(amendment.has_value(), taken);
    if (amendment)
    {
      EXPECT_EQ(amendment->order.id, kUnknown);
      EXPECT_EQ(amendment->newOrder.id, c.newId);
    }

    expectSameOrders(amended, replaced, kUnknown);
    for (const char* id : {"ex-1", "ex-2", "ex-5", "ex-9"})
    {
      EXPECT_EQ(holderOf(amended, id), holderOf(replaced, id)) << id;
    }
  }
}
