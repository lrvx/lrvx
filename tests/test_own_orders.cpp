/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/order_tracker.h"
#include "lrvx/strategy/own_orders.h"
#include "lrvx/strategy/strategy.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace lrvx;

namespace
{

using S = OrderEventStatus;

constexpr SymbolId kSymbol = 1;
constexpr int64_t kStartNs = 1'700'000'000'000'000'000;
constexpr size_t kStatuses = static_cast<size_t>(S::REPLACED_GAS) + 1;

UnixNanos second(int64_t n)
{
  return UnixNanos::fromRaw(kStartNs + n * 1'000'000'000);
}

TimePoint at(int64_t n)
{
  return fromUnixNs(second(n));
}

Order makeOrder(OrderId id, double price = 100.0, double qty = 3.0)
{
  Order order;
  order.id = id;
  order.symbol = kSymbol;
  order.side = Side::BUY;
  order.type = OrderType::LIMIT;
  order.price = Price::fromDouble(price);
  order.quantity = Quantity::fromDouble(qty);
  return order;
}

OrderEvent event(S status, const Order& order, int64_t atSecond = 0)
{
  OrderEvent ev;
  ev.status = status;
  ev.order = order;
  ev.exchangeTsNs = second(atSecond);
  return ev;
}

OrderEvent event(S status, OrderId id, int64_t atSecond = 0)
{
  return event(status, makeOrder(id), atSecond);
}

OrderEvent fill(S status, OrderId id, double qty, int64_t atSecond = 0)
{
  OrderEvent ev = event(status, id, atSecond);
  ev.fillQty = Quantity::fromDouble(qty);
  ev.fillPrice = ev.order.price;
  return ev;
}

OrderEvent replaced(const Order& order, const Order& newOrder, int64_t atSecond = 0)
{
  OrderEvent ev = event(S::REPLACED, order, atSecond);
  ev.newOrder = newOrder;
  return ev;
}

OrderEvent moved(OrderId from, OrderId to, int64_t atSecond = 0)
{
  return replaced(makeOrder(from), makeOrder(to), atSecond);
}

// Everything an entry holds, so that one comparison covers all of it.
std::string text(const std::optional<OrderState>& state)
{
  if (!state)
  {
    return "unknown";
  }
  const Order& o = state->localOrder;
  std::ostringstream out;
  out << "status " << static_cast<int>(state->status) << " filled " << state->filled.toDouble()
      << " exchangeId '" << state->exchangeOrderId << "' clientId '" << state->clientOrderId
      << "' created " << state->createdAt.time_since_epoch().count() << " updated "
      << state->lastUpdate.time_since_epoch().count() << " order " << o.id << " symbol "
      << o.symbol << " side " << static_cast<int>(o.side) << " type " << static_cast<int>(o.type)
      << " price " << o.price.toDouble() << " qty " << o.quantity.toDouble() << " filledQty "
      << o.filledQuantity.toDouble();
  return out.str();
}

std::optional<S> only(S status)
{
  return status;
}

class AskingStrategy : public Strategy
{
 public:
  explicit AskingStrategy(const SymbolRegistry& registry)
      : Strategy(1, std::vector<SymbolId>{kSymbol}, registry)
  {
  }

  using Strategy::getOrder;
  using Strategy::getOrderStatus;

  void start() override {}
  void stop() override {}

  std::vector<std::optional<S>> inHook;
  std::vector<double> filledInHook;

 protected:
  void onSymbolFill(SymbolContext&, const OrderEvent& ev) override { ask(ev); }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent& ev) override { ask(ev); }

 private:
  void ask(const OrderEvent& ev)
  {
    inHook.push_back(getOrderStatus(ev.order.id));
    const auto state = getOrder(ev.order.id);
    filledInHook.push_back(state ? state->filled.toDouble() : -1.0);
  }
};

class OwnOrdersOfStrategy : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    SymbolInfo info;
    info.exchange = "TEST";
    info.symbol = "BTCUSDT";
    info.tickSize = Price::fromDouble(0.5);
    ASSERT_EQ(registry.registerSymbol(info), kSymbol);
    strategy.emplace(registry);
  }

  SymbolRegistry registry;
  std::optional<AskingStrategy> strategy;
};

struct StatusCase
{
  S status;
  S ofWorkingOrder;
  std::optional<S> ofUnknownOrder;
};

// The order is ACCEPTED when the event comes. REPLACED carries no new order.
const std::vector<StatusCase> kStatusCases{
    {S::NEW, S::NEW, S::NEW},
    {S::SUBMITTED, S::SUBMITTED, S::SUBMITTED},
    {S::ACCEPTED, S::ACCEPTED, S::ACCEPTED},
    {S::PARTIALLY_FILLED, S::PARTIALLY_FILLED, S::PARTIALLY_FILLED},
    {S::FILLED, S::FILLED, S::FILLED},
    {S::PENDING_CANCEL, S::PENDING_CANCEL, std::nullopt},
    {S::CANCELED, S::CANCELED, S::CANCELED},
    {S::EXPIRED, S::EXPIRED, S::EXPIRED},
    {S::REJECTED, S::REJECTED, S::REJECTED},
    {S::REPLACED, S::ACCEPTED, S::ACCEPTED},
    {S::PENDING_TRIGGER, S::PENDING_TRIGGER, S::PENDING_TRIGGER},
    {S::TRIGGERED, S::TRIGGERED, S::TRIGGERED},
    {S::TRAILING_UPDATED, S::ACCEPTED, std::nullopt},
    {S::QUEUE_POSITION_UPDATED, S::ACCEPTED, std::nullopt},
    {S::MARKET_POSITION_CHANGED, S::ACCEPTED, std::nullopt},
    {S::REPLACE_SUBMITTED, S::ACCEPTED, std::nullopt},
    {S::REPLACE_ACCEPTED, S::ACCEPTED, std::nullopt},
    {S::REPLACE_REJECTED, S::ACCEPTED, std::nullopt},
    {S::REJECTED_RATE_LIMIT, S::ACCEPTED, S::REJECTED_RATE_LIMIT},
    {S::PENDING_ONCHAIN, S::PENDING_ONCHAIN, S::PENDING_ONCHAIN},
    {S::REVERTED, S::REVERTED, S::REVERTED},
    {S::REPLACED_GAS, S::REPLACED_GAS, S::REPLACED_GAS},
};

const std::vector<S> kFinal{S::FILLED, S::CANCELED, S::EXPIRED,
                            S::REJECTED, S::REPLACED, S::REVERTED};

const std::vector<S> kWorking{S::NEW, S::SUBMITTED, S::ACCEPTED,
                              S::PARTIALLY_FILLED, S::PENDING_TRIGGER, S::TRIGGERED,
                              S::PENDING_ONCHAIN, S::REPLACED_GAS};

// Brings `id` to the final status `last` at second 1.
void finish(OwnOrders& orders, OrderId id, S last)
{
  orders.note(event(S::ACCEPTED, id, 0));
  if (last == S::REPLACED)
  {
    orders.note(replaced(makeOrder(id), makeOrder(id + 1'000'000), 1));
    return;
  }
  orders.note(fill(last, id, last == S::FILLED ? 3.0 : 0.0, 1));
}

OrderEvent refusedCancel(OrderId id, int64_t atSecond)
{
  OrderEvent ev = event(S::REJECTED, makeOrder(id, 90.0, 9.0), atSecond);
  ev.rejectReason = std::string(kCancelRejectedPrefix) + "unknown order";
  return ev;
}

// A cancel is refused under the id `named`, and then once more. The order that
// has the id `now` takes back the status `after`; nothing else of the orders 1 to
// 5 changes. Without `after` nothing changes at all.
void expectRefused(OwnOrders& orders, OrderId named, OrderId now, std::optional<S> after)
{
  std::vector<std::optional<OrderState>> expected;
  for (OrderId id = 0; id <= 5; ++id)
  {
    expected.push_back(orders.get(id));
  }
  if (after)
  {
    ASSERT_EQ(orders.getStatus(now), only(S::PENDING_CANCEL));
    expected[now]->status = *after;
  }
  for (const char* time : {"refused once", "refused twice"})
  {
    orders.note(refusedCancel(named, 9));
    for (OrderId id = 0; id <= 5; ++id)
    {
      EXPECT_EQ(text(orders.get(id)), text(expected[id])) << time << ", order " << id;
    }
  }
}

}  // namespace

// Refusals that may be of another request than the order under this id.
std::vector<OrderEvent> refusalsOfAnother(const Order& order, int64_t atSecond = 0)
{
  std::vector<OrderEvent> refusals{event(S::REJECTED_RATE_LIMIT, order, atSecond),
                                   event(S::REJECTED, order, atSecond)};
  refusals[1].rejectReason = kRejectDuplicateOrderId;
  return refusals;
}

TEST_F(OwnOrdersOfStrategy, EveryStatusOfAWorkingAndOfAnUnknownOrder)
{
  ASSERT_EQ(kStatusCases.size(), kStatuses);
  for (size_t i = 0; i < kStatusCases.size(); ++i)
  {
    const StatusCase& c = kStatusCases[i];
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(c.status)));
    ASSERT_EQ(static_cast<size_t>(c.status), i);
    const OrderId working = 100 + i;
    const OrderId unknown = 200 + i;

    strategy->onOrderEvent(event(S::ACCEPTED, working));
    strategy->onOrderEvent(event(c.status, working));
    strategy->onOrderEvent(event(c.status, unknown));

    EXPECT_EQ(strategy->getOrderStatus(working), only(c.ofWorkingOrder));
    EXPECT_EQ(strategy->getOrderStatus(unknown), c.ofUnknownOrder);
    EXPECT_EQ(strategy->getOrder(unknown).has_value(), c.ofUnknownOrder.has_value());
  }
}

TEST_F(OwnOrdersOfStrategy, HookReadsTheStatusOfItsOwnEvent)
{
  strategy->onOrderEvent(event(S::SUBMITTED, 7));
  strategy->onOrderEvent(event(S::ACCEPTED, 7));
  strategy->onOrderEvent(fill(S::PARTIALLY_FILLED, 7, 1.0));
  strategy->onOrderEvent(fill(S::FILLED, 7, 2.0));

  EXPECT_EQ(strategy->inHook,
            (std::vector<std::optional<S>>{S::SUBMITTED, S::ACCEPTED, S::PARTIALLY_FILLED,
                                           S::FILLED}));
}

TEST_F(OwnOrdersOfStrategy, HookOfAFillAfterTheEndSeesItCounted)
{
  strategy->onOrderEvent(event(S::SUBMITTED, 7));
  strategy->onOrderEvent(event(S::CANCELED, 7));
  strategy->onOrderEvent(fill(S::PARTIALLY_FILLED, 7, 0.4));

  EXPECT_EQ(strategy->inHook,
            (std::vector<std::optional<S>>{S::SUBMITTED, S::CANCELED, S::CANCELED}));
  EXPECT_EQ(strategy->filledInHook, (std::vector<double>{0.0, 0.0, 0.4}));
}

TEST_F(OwnOrdersOfStrategy, OrderOnASymbolTheStrategyDoesNotFollowIsKnown)
{
  Order order = makeOrder(7);
  order.symbol = kSymbol + 1;

  strategy->onOrderEvent(event(S::ACCEPTED, order));

  EXPECT_TRUE(strategy->inHook.empty());
  EXPECT_EQ(strategy->getOrderStatus(7), only(S::ACCEPTED));
}

TEST_F(OwnOrdersOfStrategy, EventWithoutAnOrderIdReachesOnlyTheHook)
{
  strategy->onOrderEvent(event(S::ACCEPTED, 1));
  strategy->inHook.clear();

  for (size_t status = 0; status < kStatuses; ++status)
  {
    SCOPED_TRACE("status " + std::to_string(status));
    strategy->onOrderEvent(event(static_cast<S>(status), 0));
    EXPECT_EQ(strategy->getOrderStatus(0), std::nullopt);
    EXPECT_FALSE(strategy->getOrder(0).has_value());
  }

  // The queue and the market position have hooks of their own.
  EXPECT_EQ(strategy->inHook, std::vector<std::optional<S>>(kStatuses - 2));
  EXPECT_EQ(strategy->getOrderStatus(1), only(S::ACCEPTED));
}

TEST_F(OwnOrdersOfStrategy, AttachedTrackerAnswersAndNothingElseIsKept)
{
  strategy->onOrderEvent(event(S::ACCEPTED, 1));

  OrderTracker tracker;
  strategy->setOrderTracker(&tracker);
  ASSERT_TRUE(tracker.onSubmitted(makeOrder(2), "venue-2"));
  strategy->onOrderEvent(event(S::CANCELED, 1));
  strategy->onOrderEvent(event(S::ACCEPTED, 2));
  strategy->onOrderEvent(event(S::ACCEPTED, 3));

  EXPECT_EQ(strategy->getOrderStatus(1), std::nullopt);
  EXPECT_FALSE(strategy->getOrder(1).has_value());
  EXPECT_EQ(strategy->getOrderStatus(2), only(S::SUBMITTED));
  EXPECT_EQ(strategy->getOrder(2)->exchangeOrderId, "venue-2");
  EXPECT_FALSE(strategy->getOrder(3).has_value());

  strategy->setOrderTracker(nullptr);
  EXPECT_EQ(strategy->getOrderStatus(1), only(S::ACCEPTED));
  EXPECT_EQ(strategy->getOrderStatus(2), std::nullopt);
  EXPECT_EQ(strategy->getOrderStatus(3), std::nullopt);
}

TEST_F(OwnOrdersOfStrategy, ResetForgetsWorkingAndFinishedOrders)
{
  const OrderId finished = OwnOrders::kFinishedKept + 10;
  for (OrderId id = 1; id <= finished; ++id)
  {
    strategy->onOrderEvent(event(S::CANCELED, id));
  }
  strategy->onOrderEvent(event(S::ACCEPTED, 5000));

  strategy->resetMarketState();

  for (OrderId id = 1; id <= finished; ++id)
  {
    ASSERT_EQ(strategy->getOrderStatus(id), std::nullopt) << id;
  }
  EXPECT_EQ(strategy->getOrderStatus(5000), std::nullopt);
  EXPECT_FALSE(strategy->getOrder(5000).has_value());
}

// Two readers, because one that also takes the lock for getOrder() would hide a
// status read without it. The second checks that a copy is of one moment: the
// filled quantity belongs to the status beside it.
TEST_F(OwnOrdersOfStrategy, StatusIsReadFromAnotherThreadWhileEventsArrive)
{
  constexpr OrderId kOrders = 3000;
  std::atomic<OrderId> newest{1};
  std::atomic<bool> done{false};
  std::atomic<int> torn{0};

  std::thread statusReader(
      [&]
      {
        while (!done.load())
        {
          const auto status = strategy->getOrderStatus(newest.load());
          if (status && *status != S::ACCEPTED && *status != S::PARTIALLY_FILLED &&
              *status != S::FILLED)
          {
            ++torn;
          }
        }
      });
  std::thread reader(
      [&]
      {
        bool last = false;
        while (!last)
        {
          last = done.load();
          const OrderId top = newest.load();
          for (OrderId id = top > 4 ? top - 4 : 1; id <= top; ++id)
          {
            const auto state = strategy->getOrder(id);
            if (!state)
            {
              continue;
            }
            const double expected = state->status == S::FILLED             ? 3.0
                                    : state->status == S::PARTIALLY_FILLED ? 1.0
                                                                           : 0.0;
            if (state->filled.toDouble() != expected || state->localOrder.id != id)
            {
              ++torn;
            }
          }
        }
      });

  for (OrderId id = 1; id <= kOrders; ++id)
  {
    newest.store(id);
    strategy->onOrderEvent(event(S::ACCEPTED, id));
    strategy->onOrderEvent(fill(S::PARTIALLY_FILLED, id, 1.0));
    strategy->onOrderEvent(fill(S::FILLED, id, 2.0));
    // Then enough orders for the oldest to be dropped.
    if (id <= kOrders / 2 && id % 10 == 0)
    {
      strategy->resetMarketState();
    }
  }
  done.store(true);
  statusReader.join();
  reader.join();

  EXPECT_EQ(torn.load(), 0);
  EXPECT_EQ(strategy->getOrderStatus(kOrders), only(S::FILLED));
}

// One order is modified, canceled in vain and moved between the ids 1 and 2 all
// the time, and 3 rests beside it. Every order has the price 100 + n where n has
// filled. One reader asks for the status only, so no other call of its own takes
// the lock for it.
TEST_F(OwnOrdersOfStrategy, KnownOrdersStayKnownWhileOtherThreadsAsk)
{
  constexpr int kRounds = 20'000;
  for (OrderId id : {1, 3})
  {
    strategy->onOrderEvent(event(S::ACCEPTED, id));
  }
  strategy->onOrderEvent(moved(1, 2));
  strategy->onOrderEvent(moved(2, 1));
  std::atomic<int> started{0};
  std::atomic<bool> done{false};
  std::atomic<int> wrong{0};

  std::thread statusReader(
      [&]
      {
        ++started;
        while (!done.load())
        {
          const auto status = strategy->getOrderStatus(1);
          wrong += status != S::ACCEPTED && status != S::PENDING_CANCEL && status != S::REPLACED;
          wrong += strategy->getOrderStatus(3) != S::ACCEPTED;
        }
      });
  std::thread reader(
      [&]
      {
        ++started;
        while (!done.load())
        {
          for (OrderId id : {1, 2, 3})
          {
            const auto state = strategy->getOrder(id);
            wrong += !state || state->localOrder.id != id ||
                     state->filled != state->localOrder.filledQuantity ||
                     state->localOrder.price.toDouble() != 100.0 + state->filled.toDouble();
          }
        }
      });
  while (started.load() < 2)
  {
    std::this_thread::yield();
  }

  OrderId id = 1;
  for (int round = 0; round < kRounds; ++round)
  {
    const double filled = round % 8;
    Order order = makeOrder(id, 100.0 + filled);
    order.filledQuantity = Quantity::fromDouble(filled);
    Order next = order;
    next.id = 3 - id;
    strategy->onOrderEvent(replaced(makeOrder(id), order));
    strategy->onOrderEvent(event(S::PENDING_CANCEL, order));
    strategy->onOrderEvent(refusedCancel(id, 0));
    strategy->onOrderEvent(replaced(order, next));
    id = next.id;
  }
  done.store(true);
  statusReader.join();
  reader.join();

  EXPECT_EQ(wrong.load(), 0);
  EXPECT_EQ(strategy->getOrderStatus(1), only(S::ACCEPTED));
  EXPECT_EQ(strategy->getOrderStatus(2), only(S::REPLACED));
}

TEST(OwnOrders, NewsThatLeaveTheStatusLeaveTheWholeEntry)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1, 0));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0, 1));
  const std::string before = text(orders.get(1));

  for (S status : {S::TRAILING_UPDATED, S::QUEUE_POSITION_UPDATED, S::MARKET_POSITION_CHANGED,
                   S::REPLACE_SUBMITTED, S::REPLACE_ACCEPTED, S::REPLACE_REJECTED,
                   S::REJECTED_RATE_LIMIT})
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)));
    OrderEvent ev = event(status, makeOrder(1, 90.0, 9.0), 5);
    ev.newOrder = makeOrder(2, 80.0, 8.0);
    ev.fillQty = Quantity::fromDouble(1.0);
    orders.note(ev);
    EXPECT_EQ(text(orders.get(1)), before);
    EXPECT_FALSE(orders.get(2).has_value());
  }
}

TEST(OwnOrders, EventsWithoutAnOrderIdAreNotRecorded)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  const std::string before = text(orders.get(1));

  for (size_t status = 0; status < kStatuses; ++status)
  {
    for (const std::string& reason :
         {std::string(), std::string(kRejectDuplicateOrderId), std::string(kCancelRejectedPrefix)})
    {
      for (OrderId newId : {0, 1, 2})
      {
        SCOPED_TRACE("status " + std::to_string(status) + " reason '" + reason + "' new id " +
                     std::to_string(newId));
        OrderEvent ev = fill(static_cast<S>(status), 0, 1.0, 5);
        ev.rejectReason = reason;
        ev.newOrder = makeOrder(newId, 80.0, 8.0);
        orders.note(ev);

        EXPECT_EQ(orders.getStatus(0), std::nullopt);
        EXPECT_FALSE(orders.get(0).has_value());
        EXPECT_EQ(text(orders.get(1)), before);
        EXPECT_FALSE(orders.get(2).has_value());
      }
    }
  }
}

TEST(OwnOrders, FinishedOrderDoesNotChangeAgain)
{
  for (S last : kFinal)
  {
    OwnOrders orders;
    finish(orders, 1, last);
    ASSERT_EQ(orders.getStatus(1), only(last));
    const std::string before = text(orders.get(1));

    for (size_t late = 0; late < kStatuses; ++late)
    {
      const S status = static_cast<S>(late);
      if (status == S::PARTIALLY_FILLED || status == S::FILLED)
      {
        continue;
      }
      SCOPED_TRACE("status " + std::to_string(late) + " after " +
                   std::to_string(static_cast<int>(last)));
      OrderEvent ev = event(status, makeOrder(1, 90.0, 9.0), 5);
      ev.newOrder = makeOrder(2, 80.0, 8.0);
      ev.fillQty = Quantity::fromDouble(1.0);
      ev.rejectReason = "late_cancel_after_fill";
      orders.note(ev);
      EXPECT_EQ(text(orders.get(1)), before);
      EXPECT_FALSE(orders.get(2).has_value());
    }
  }
}

// docs/explanation/connectors.md: a fill reported after the cancel was
// confirmed still counts.
TEST(OwnOrders, FillAfterTheEndCountsAndLeavesTheStatus)
{
  for (S last : kFinal)
  {
    for (S late : {S::PARTIALLY_FILLED, S::FILLED})
    {
      SCOPED_TRACE("status " + std::to_string(static_cast<int>(late)) + " after " +
                   std::to_string(static_cast<int>(last)));
      OwnOrders orders;
      finish(orders, 1, last);
      const OrderState before = orders.get(1).value();
      ASSERT_EQ(before.status, last);

      OrderEvent ev = event(late, makeOrder(1, 90.0, 9.0), 5);
      ev.fillQty = Quantity::fromDouble(0.25);
      orders.note(ev);
      ev.fillQty = Quantity::fromDouble(0.5);
      ev.exchangeTsNs = event(late, 1, 6).exchangeTsNs;
      orders.note(ev);

      const OrderState after = orders.get(1).value();
      EXPECT_EQ(after.status, last);
      EXPECT_EQ((after.filled - before.filled).toDouble(), 0.75);
      EXPECT_EQ(after.createdAt, before.createdAt);
      EXPECT_EQ(after.lastUpdate, at(6));
      EXPECT_EQ(after.localOrder.price.toDouble(), 90.0);
    }
  }
}

TEST(OwnOrders, FillUnderTheOldIdStaysWithTheOldOrder)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(moved(1, 2));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 0.4));

  EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.4);
  EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(2)->filled, Quantity{});
}

// Some venues make a new order of every change, and the one before it can still
// report a fill under the same id.
TEST(OwnOrders, FillOfTheOrderThatHadTheIdBeforeIsNotCounted)
{
  for (S status : {S::PARTIALLY_FILLED, S::FILLED})
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)));
    OrderEvent late = fill(status, 1, 0.5, 9);
    late.order.price = Price::fromDouble(90.0);
    late.isOfEarlierOrder = true;
    OwnOrders orders;
    const auto leavesAll = [&]
    {
      const std::string before = text(orders.get(1));
      orders.note(late);
      EXPECT_EQ(text(orders.get(1)), before);
    };

    leavesAll();
    EXPECT_FALSE(orders.get(1).has_value());
    orders.note(event(S::ACCEPTED, 1));
    orders.note(moved(1, 1));
    leavesAll();
    EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));

    orders.note(fill(S::PARTIALLY_FILLED, 1, 0.25, 10));
    leavesAll();
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.25);

    orders.note(fill(S::FILLED, 1, 2.75, 11));
    leavesAll();
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 3.0);
  }
}

// A late fill does not put the order among the finished ones a second time.
TEST(OwnOrders, FillAfterTheEndDoesNotDropOthers)
{
  OwnOrders orders;
  for (OrderId id = 1; id <= OwnOrders::kFinishedKept; ++id)
  {
    finish(orders, id, S::CANCELED);
  }
  for (int i = 0; i < 3; ++i)
  {
    orders.note(fill(S::PARTIALLY_FILLED, 2, 0.5));
  }
  EXPECT_EQ(orders.getStatus(1), only(S::CANCELED));
  EXPECT_EQ(orders.get(2)->filled.toDouble(), 1.5);

  finish(orders, OwnOrders::kFinishedKept + 1, S::CANCELED);
  finish(orders, OwnOrders::kFinishedKept + 2, S::CANCELED);
  EXPECT_FALSE(orders.get(1).has_value());
  EXPECT_FALSE(orders.get(2).has_value());
  EXPECT_TRUE(orders.get(3).has_value());
}

// The execution of an order may come before the news that it was taken.
TEST(OwnOrders, OrderTakenAfterAFillIsPartiallyFilled)
{
  for (S late : {S::SUBMITTED, S::ACCEPTED})
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(late)));
    OwnOrders orders;
    orders.note(fill(S::PARTIALLY_FILLED, 1, 0.4, 1));
    orders.note(event(late, 1, 2));
    EXPECT_EQ(orders.getStatus(1), only(S::PARTIALLY_FILLED));
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.4);
    EXPECT_EQ(orders.get(1)->lastUpdate, at(2));

    // What the new order has filled is counted anew.
    orders.note(moved(1, 2));
    orders.note(event(late, 2));
    EXPECT_EQ(orders.getStatus(2), only(late));
  }
}

// docs/explanation/connectors.md, "Refusals reach the strategy": a cancel the
// venue refuses comes as REJECTED on the order, which is still live.
TEST(OwnOrders, OrderWhoseCancelTheVenueRefusedGoesOnWorking)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  OrderEvent refused = event(S::REJECTED, 1);
  refused.rejectReason = "cancel rejected: too many requests";
  orders.note(refused);
  EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));

  orders.note(fill(S::FILLED, 1, 3.0));

  EXPECT_EQ(orders.getStatus(1), only(S::FILLED));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 3.0);
}

TEST(OwnOrders, RefusedCancelTakesBackThePendingCancel)
{
  for (S before : kWorking)
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(before)));
    OwnOrders orders;
    orders.note(fill(before, 1, 1.0, 0));
    orders.note(event(S::PENDING_CANCEL, 1, 1));
    orders.note(event(S::PENDING_CANCEL, 1, 2));
    ASSERT_EQ(orders.getStatus(1), only(S::PENDING_CANCEL));

    orders.note(refusedCancel(1, 5));

    EXPECT_EQ(orders.getStatus(1), only(before));
    EXPECT_EQ(orders.get(1)->localOrder.price.toDouble(), 100.0);
    EXPECT_EQ(orders.get(1)->filled.toDouble(), before == S::PARTIALLY_FILLED ? 1.0 : 0.0);
  }
}

TEST(OwnOrders, RefusedCancelLeavesEveryOtherStatus)
{
  for (const auto& statuses : {kWorking, kFinal})
  {
    for (S status : statuses)
    {
      for (bool canceling : {false, true})
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)) +
                     (canceling ? " after PENDING_CANCEL" : ""));
        OwnOrders orders;
        orders.note(event(S::ACCEPTED, 1, 0));
        if (canceling)
        {
          orders.note(event(S::PENDING_CANCEL, 1, 1));
        }
        OrderEvent ev = event(status, 1, 2);
        ev.newOrder = makeOrder(2);
        orders.note(ev);
        const std::string before = text(orders.get(1));
        ASSERT_EQ(orders.getStatus(1), only(status));
        orders.note(refusedCancel(1, 5));
        EXPECT_EQ(text(orders.get(1)), before);
      }
    }
  }

  // The limit may have refused the order itself.
  OwnOrders orders;
  orders.note(event(S::REJECTED_RATE_LIMIT, 1));
  orders.note(refusedCancel(1, 5));
  EXPECT_EQ(orders.getStatus(1), only(S::REJECTED_RATE_LIMIT));

  orders.note(refusedCancel(2, 5));
  EXPECT_EQ(orders.getStatus(2), std::nullopt);
}

TEST(OwnOrders, RefusedCancelOfAModifiedOrderShowsItPartiallyFilled)
{
  for (bool cancelFirst : {false, true})
  {
    SCOPED_TRACE(cancelFirst ? "canceled, then modified" : "modified, then canceled");
    OwnOrders orders;
    orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0));
    const OrderEvent modify = replaced(makeOrder(1), makeOrder(1, 99.0, 2.0));
    const OrderEvent cancel = event(S::PENDING_CANCEL, makeOrder(1, 99.0, 2.0));
    orders.note(cancelFirst ? cancel : modify);
    orders.note(cancelFirst ? modify : cancel);
    ASSERT_EQ(orders.getStatus(1), only(S::PENDING_CANCEL));

    orders.note(refusedCancel(1, 5));

    EXPECT_EQ(orders.getStatus(1), only(S::PARTIALLY_FILLED));
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.0);
    EXPECT_EQ(orders.get(1)->localOrder.price.toDouble(), 99.0);
  }
}

TEST(OwnOrders, RefusalOfAnotherRequestLeavesAKnownOrder)
{
  std::vector<S> known = kWorking;
  known.insert(known.end(), {S::PENDING_CANCEL, S::FILLED, S::REJECTED, S::REJECTED_RATE_LIMIT});
  for (S status : known)
  {
    for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1, 90.0, 9.0), 5))
    {
      SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)) + " refusal " +
                   std::to_string(static_cast<int>(refusal.status)));
      OwnOrders orders;
      if (status == S::PENDING_CANCEL)
      {
        orders.note(event(S::ACCEPTED, 1));
      }
      orders.note(fill(status, 1, 1.0, 1));
      const std::string before = text(orders.get(1));

      orders.note(refusal);
      EXPECT_EQ(text(orders.get(1)), before);
      orders.note(refusal);
      EXPECT_EQ(text(orders.get(1)), before) << "refused twice";
    }
  }
}

TEST(OwnOrders, RefusalOfAnotherRequestLeavesWhatHasFilled)
{
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1)))
  {
    SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)));
    OwnOrders orders;
    Order order = makeOrder(1);
    order.filledQuantity = Quantity::fromDouble(1.0);
    orders.note(replaced(makeOrder(9), order));

    orders.note(refusal);
    ASSERT_EQ(orders.getStatus(1), only(refusal.status));
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 1.0);

    orders.note(fill(S::PARTIALLY_FILLED, 1, 0.5));
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 1.5);
  }
}

// The limit had refused a cancel sent before the venue spoke of the order, or
// the venue a second order that came under the id meanwhile.
TEST(OwnOrders, NextEventTakesBackARefusalThatCameFirst)
{
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1), 1))
  {
    for (S next : {S::SUBMITTED, S::ACCEPTED, S::PARTIALLY_FILLED, S::FILLED, S::CANCELED,
                   S::REJECTED})
    {
      SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)) + " status " +
                   std::to_string(static_cast<int>(next)));
      OwnOrders orders;
      orders.note(refusal);
      ASSERT_EQ(orders.getStatus(1), only(refusal.status));

      OrderEvent ev = event(next, makeOrder(1, 99.0), 2);
      ev.fillQty = Quantity::fromDouble(1.0);
      orders.note(ev);

      const auto state = orders.get(1);
      ASSERT_TRUE(state.has_value());
      EXPECT_EQ(state->status, next);
      EXPECT_EQ(state->filled.toDouble(),
                next == S::PARTIALLY_FILLED || next == S::FILLED ? 1.0 : 0.0);
      EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
      EXPECT_EQ(state->createdAt, at(1));
      EXPECT_EQ(state->lastUpdate, at(2));

      // What the venue says of the order itself is final.
      orders.note(event(S::ACCEPTED, 1, 3));
      const bool ended = next == S::FILLED || next == S::CANCELED || next == S::REJECTED;
      const bool hasFilled = next == S::PARTIALLY_FILLED;
      EXPECT_EQ(orders.getStatus(1), only(ended || hasFilled ? next : S::ACCEPTED));
    }

    // The next cancel does not tell that there is an order.
    OwnOrders orders;
    orders.note(refusal);
    orders.note(event(S::PENDING_CANCEL, 1));
    EXPECT_EQ(orders.getStatus(1), only(refusal.status));
    orders.note(refusedCancel(1, 5));
    EXPECT_EQ(orders.getStatus(1), only(refusal.status));
  }
}

TEST(OwnOrders, ReplacedTakesBackARefusalThatCameFirst)
{
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1), 1))
  {
    for (OrderId newId : {0, 1, 2})
    {
      SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)) + " new id " +
                   std::to_string(newId));
      OwnOrders orders;
      orders.note(refusal);

      orders.note(replaced(makeOrder(1), newId == 0 ? Order{} : makeOrder(newId, 99.0), 2));

      EXPECT_EQ(orders.getStatus(1), only(newId == 2 ? S::REPLACED : S::ACCEPTED));
      EXPECT_EQ(orders.get(1)->createdAt, at(1));
      EXPECT_EQ(orders.get(1)->lastUpdate, at(2));
      if (newId == 2)
      {
        EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
      }
    }
  }
}

// An order that still waits to be sent can be replaced too, so after REPLACED
// alone the refusal may be of the order itself.
TEST(OwnOrders, RefusalOfAnOrderOnlyReplacedSoFarIsShownUntilTheNextEvent)
{
  const auto noteQuietNews = [](OwnOrders& orders)
  {
    orders.note(refusedCancel(1, 9));
    for (S status : {S::TRAILING_UPDATED, S::QUEUE_POSITION_UPDATED, S::MARKET_POSITION_CHANGED,
                     S::REPLACE_SUBMITTED, S::REPLACE_ACCEPTED, S::REPLACE_REJECTED})
    {
      orders.note(event(status, 1, 9));
    }
  };
  for (size_t kind : {0, 1})
  {
    const OrderEvent refusal = refusalsOfAnother(makeOrder(1), 2)[kind];
    const OrderEvent refusalOf9 = refusalsOfAnother(makeOrder(9), 2)[kind];
    const std::vector<std::vector<OrderEvent>> histories{
        {moved(1, 1)},
        {moved(1, 1), moved(1, 1)},
        {replaced(makeOrder(1), Order{})},
        {moved(9, 1)},
        {moved(9, 9), moved(9, 1), moved(1, 1)},
        {moved(8, 9), moved(9, 1)},
        {moved(1, 2), moved(2, 1)},
        {refusal, moved(1, 1)},
        {refusal, moved(9, 1)},
        {refusalOf9, moved(9, 1)}};
    for (size_t i = 0; i < histories.size(); ++i)
    {
      for (S next : {S::SUBMITTED, S::ACCEPTED, S::PARTIALLY_FILLED, S::FILLED, S::CANCELED,
                     S::REJECTED, S::REPLACED})
      {
        for (bool quietNews : {false, true})
        {
          SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)) +
                       " history " + std::to_string(i) + " next " +
                       std::to_string(static_cast<int>(next)) + (quietNews ? " quiet news" : ""));
          OwnOrders orders;
          for (const OrderEvent& ev : histories[i])
          {
            orders.note(ev);
          }
          ASSERT_EQ(orders.getStatus(1), only(S::ACCEPTED));
          const TimePoint created = orders.get(1)->createdAt;
          if (quietNews)
          {
            noteQuietNews(orders);
          }

          orders.note(refusal);
          EXPECT_EQ(orders.getStatus(1), only(refusal.status));
          EXPECT_TRUE(orders.get(1)->isTerminal());
          EXPECT_EQ(orders.get(1)->lastUpdate, at(2));
          if (quietNews)
          {
            noteQuietNews(orders);
            EXPECT_EQ(orders.getStatus(1), only(refusal.status));
          }

          OrderEvent ev = replaced(makeOrder(1, 99.0), makeOrder(1, 99.0), 3);
          ev.status = next;
          ev.fillQty = Quantity::fromDouble(1.0);
          orders.note(ev);
          const auto state = orders.get(1);
          EXPECT_EQ(state->status, next == S::REPLACED ? S::ACCEPTED : next);
          EXPECT_EQ(state->filled.toDouble(),
                    next == S::PARTIALLY_FILLED || next == S::FILLED ? 1.0 : 0.0);
          EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
          EXPECT_EQ(state->createdAt, created);
          EXPECT_EQ(state->lastUpdate, at(3));

          // Only another REPLACED leaves it open whose the next refusal is.
          orders.note(refusal);
          EXPECT_EQ(orders.getStatus(1), only(next == S::REPLACED ? refusal.status : next));
        }
      }
    }
  }
}

TEST(OwnOrders, RefusalOfAReplacedOrderTheVenueSpokeOfIsIgnored)
{
  for (S status : kWorking)
  {
    const auto spoke = [&](OrderId id)
    { return fill(status, id, 1.0); };
    for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1, 90.0, 9.0), 5))
    {
      const std::vector<std::vector<OrderEvent>> histories{
          {spoke(1), moved(1, 1)},
          {moved(1, 1), spoke(1)},
          {moved(1, 1), spoke(1), moved(1, 1)},
          {moved(1, 1), refusal, spoke(1), moved(1, 1)},
          {spoke(9), moved(9, 1)},
          {spoke(1), moved(9, 1)},
          {moved(9, 1), spoke(1)},
          {refusal, spoke(9), moved(9, 1)},
          {spoke(8), moved(8, 9), moved(9, 1)},
          {moved(8, 9), spoke(9), moved(9, 1)},
          {spoke(1), moved(1, 2), moved(2, 1)},
          {moved(1, 2), spoke(2), moved(2, 1)},
          {moved(1, 1), spoke(9), moved(9, 1)}};
      for (size_t i = 0; i < histories.size(); ++i)
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)) + " refusal " +
                     std::to_string(static_cast<int>(refusal.status)) + " history " +
                     std::to_string(i));
        OwnOrders orders;
        for (const OrderEvent& ev : histories[i])
        {
          orders.note(ev);
        }
        ASSERT_FALSE(orders.get(1)->isTerminal());
        const std::string before = text(orders.get(1));

        orders.note(refusal);

        EXPECT_EQ(text(orders.get(1)), before);
      }
    }
  }
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1, 90.0, 9.0), 5))
  {
    SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)));
    OwnOrders orders;
    orders.note(moved(1, 1));
    orders.note(event(S::PENDING_CANCEL, 1, 3));
    const std::string before = text(orders.get(1));

    orders.note(refusal);

    EXPECT_EQ(text(orders.get(1)), before);
    EXPECT_EQ(orders.getStatus(1), only(S::PENDING_CANCEL));
  }
}

TEST(OwnOrders, OrderReplacedUnderANewIdStaysReplacedWhateverIsRefusedLater)
{
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(1, 90.0, 9.0), 5))
  {
    const std::vector<std::vector<OrderEvent>> histories{
        {moved(1, 2)},
        {event(S::ACCEPTED, 1), moved(1, 2)},
        {refusal, moved(1, 2)},
        {moved(1, 1), refusal, moved(1, 2)},
        {moved(1, 3), moved(3, 1), moved(1, 2)}};
    for (size_t i = 0; i < histories.size(); ++i)
    {
      SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)) + " history " +
                   std::to_string(i));
      OwnOrders orders;
      for (const OrderEvent& ev : histories[i])
      {
        orders.note(ev);
      }
      ASSERT_EQ(orders.getStatus(1), only(S::REPLACED));
      ASSERT_EQ(orders.getStatus(2), only(S::ACCEPTED));
      const std::string before = text(orders.get(1)) + text(orders.get(2));

      orders.note(refusal);

      EXPECT_EQ(text(orders.get(1)) + text(orders.get(2)), before);
    }
  }
}

TEST(OwnOrders, OnlyTheReasonOfARefusedCancelSparesTheOrder)
{
  for (const char* reason : {"", "cancel rejected", "insufficient margin", "order cancel rejected: x"})
  {
    SCOPED_TRACE(reason);
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1));
    OrderEvent ev = event(S::REJECTED, 1);
    ev.rejectReason = reason;
    EXPECT_FALSE(ev.isRefusedCancel());
    orders.note(ev);
    EXPECT_EQ(orders.getStatus(1), only(S::REJECTED));
  }

  OrderEvent canceled = event(S::CANCELED, 1);
  canceled.rejectReason = std::string(kCancelRejectedPrefix) + "x";
  EXPECT_FALSE(canceled.isRefusedCancel());
}

TEST(OwnOrders, FillsAddUp)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.0);
  orders.note(fill(S::PARTIALLY_FILLED, 1, 0.5));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.5);
  orders.note(fill(S::PARTIALLY_FILLED, 1, 0.75));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 1.25);

  // Only a fill counts, whatever quantity another event carries.
  orders.note(fill(S::PENDING_CANCEL, 1, 1.0));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 1.25);

  orders.note(fill(S::FILLED, 1, 1.75));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 3.0);
  EXPECT_EQ(orders.getStatus(1), only(S::FILLED));
}

// A venue may count what filled before the replacement too.
TEST(OwnOrders, OnlyFillsSinceTheReplacementCount)
{
  OwnOrders orders;
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0));
  orders.note(moved(1, 1));

  OrderEvent ev = fill(S::PARTIALLY_FILLED, 1, 0.5);
  ev.order.filledQuantity = Quantity::fromDouble(1.5);
  orders.note(ev);

  EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.5);
}

TEST(OwnOrders, OrderIsShownAsItsLastEventHasIt)
{
  OwnOrders orders;
  orders.note(event(S::SUBMITTED, makeOrder(1, 100.0, 3.0)));
  Order later = makeOrder(1, 99.5, 2.0);
  later.filledQuantity = Quantity::fromDouble(1.0);
  orders.note(event(S::PENDING_CANCEL, later));

  const auto state = orders.get(1);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->localOrder.price.toDouble(), 99.5);
  EXPECT_EQ(state->localOrder.quantity.toDouble(), 2.0);
  EXPECT_EQ(state->localOrder.filledQuantity.toDouble(), 1.0);
}

TEST(OwnOrders, CanceledAfterAPartialFillKeepsWhatFilled)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0));
  orders.note(event(S::CANCELED, 1));

  EXPECT_EQ(orders.getStatus(1), only(S::CANCELED));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 1.0);
}

TEST(OwnOrders, ReplacedUnderTheSameIdGoesOnAsItWas)
{
  for (S working : {S::ACCEPTED, S::PARTIALLY_FILLED, S::PENDING_TRIGGER, S::PENDING_CANCEL})
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(working)));
    OwnOrders orders;
    orders.note(event(S::SUBMITTED, 1, 0));
    orders.note(fill(working, 1, working == S::PARTIALLY_FILLED ? 1.0 : 0.0, 1));

    Order next = makeOrder(1, 99.0, 5.0);
    next.filledQuantity = Quantity::fromDouble(0.25);
    orders.note(replaced(makeOrder(1, 100.0, 3.0), next, 2));

    const auto state = orders.get(1);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->status, working);
    EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
    EXPECT_EQ(state->localOrder.quantity.toDouble(), 5.0);
    // The new quantity is what was left to fill, so only what filled since counts.
    EXPECT_EQ(state->filled.toDouble(), 0.25);
    EXPECT_EQ(state->createdAt, at(0));
    EXPECT_EQ(state->lastUpdate, at(2));

    orders.note(fill(S::FILLED, 1, 4.75, 3));
    EXPECT_EQ(orders.get(1)->filled.toDouble(), 5.0);
  }
}

TEST(OwnOrders, ReplacedWithoutANewOrderShowsTheOrderOfTheEvent)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1, 0));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0, 1));

  orders.note(replaced(makeOrder(1, 99.0, 5.0), Order{}, 2));

  const auto state = orders.get(1);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, S::PARTIALLY_FILLED);
  EXPECT_EQ(state->localOrder.id, 1u);
  EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
  EXPECT_EQ(state->localOrder.quantity.toDouble(), 5.0);
  EXPECT_EQ(state->filled.toDouble(), 1.0);
  EXPECT_EQ(state->lastUpdate, at(2));
  EXPECT_EQ(orders.getStatus(0), std::nullopt);
}

TEST(OwnOrders, ReplacedUnderANewIdEndsTheOldOrderAndStartsTheNew)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1, 0));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0, 1));
  Order last = makeOrder(1, 100.0, 3.0);
  last.filledQuantity = Quantity::fromDouble(1.0);
  Order next = makeOrder(2, 99.0, 3.0);
  next.filledQuantity = Quantity::fromDouble(1.0);

  orders.note(replaced(last, next, 2));

  const auto old = orders.get(1);
  ASSERT_TRUE(old.has_value());
  EXPECT_EQ(old->status, S::REPLACED);
  EXPECT_EQ(old->localOrder.price.toDouble(), 100.0);
  EXPECT_EQ(old->localOrder.filledQuantity.toDouble(), 1.0);
  EXPECT_EQ(old->filled.toDouble(), 1.0);
  EXPECT_EQ(old->createdAt, at(0));
  EXPECT_EQ(old->lastUpdate, at(2));

  const auto state = orders.get(2);
  ASSERT_TRUE(state.has_value());
  EXPECT_EQ(state->status, S::PARTIALLY_FILLED);
  EXPECT_EQ(state->localOrder.id, 2u);
  EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
  EXPECT_EQ(state->filled.toDouble(), 1.0);
  EXPECT_EQ(state->createdAt, at(2));
  EXPECT_EQ(state->lastUpdate, at(2));

  orders.note(fill(S::FILLED, 2, 2.0, 3));
  EXPECT_EQ(orders.getStatus(2), only(S::FILLED));
  EXPECT_EQ(orders.get(2)->filled.toDouble(), 3.0);
  EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
}

TEST(OwnOrders, ReplacedUnderANewIdFromAcceptedStartsTheNewAsAccepted)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));

  orders.note(replaced(makeOrder(1), makeOrder(2, 99.0)));

  EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
  EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(2)->filled.toDouble(), 0.0);
}

TEST(OwnOrders, ReplacementThatHasFilledNothingIsAccepted)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0));

  orders.note(replaced(makeOrder(1), makeOrder(2, 99.0, 2.0)));

  EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 1.0);
  EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(2)->filled.toDouble(), 0.0);
}

TEST(OwnOrders, ReplacedUnderANewIdWhileTheCancelIsOnItsWay)
{
  for (S before : kWorking)
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(before)));
    OwnOrders orders;
    orders.note(fill(before, 1, 1.0));
    orders.note(event(S::PENDING_CANCEL, 1));
    Order next = makeOrder(2, 99.0);
    next.filledQuantity = Quantity::fromDouble(1.0);

    orders.note(replaced(makeOrder(1), next));
    EXPECT_EQ(orders.getStatus(2), only(S::PENDING_CANCEL));
    orders.note(refusedCancel(2, 5));

    EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
    EXPECT_EQ(orders.getStatus(2), only(before));
  }

  OwnOrders orders;
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0));
  orders.note(event(S::PENDING_CANCEL, 1));
  orders.note(replaced(makeOrder(1), makeOrder(2, 99.0, 2.0)));
  orders.note(refusedCancel(2, 5));
  EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
}

TEST(OwnOrders, CancelGoesOnThroughAChainOfReplacements)
{
  struct Case
  {
    S before;
    double filledOf2;
    double filledOf3;
    S afterRefusal;
  };
  for (const Case& c : {Case{S::ACCEPTED, 0.0, 0.0, S::ACCEPTED},
                        Case{S::PENDING_TRIGGER, 0.0, 0.0, S::PENDING_TRIGGER},
                        Case{S::PARTIALLY_FILLED, 1.0, 0.5, S::PARTIALLY_FILLED},
                        Case{S::PARTIALLY_FILLED, 1.0, 0.0, S::ACCEPTED},
                        Case{S::PARTIALLY_FILLED, 0.0, 0.0, S::ACCEPTED}})
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(c.before)) + " filled " +
                 std::to_string(c.filledOf2) + ", " + std::to_string(c.filledOf3));
    for (bool refused : {true, false})
    {
      OwnOrders orders;
      orders.note(fill(c.before, 1, 1.0));
      orders.note(event(S::PENDING_CANCEL, 1));
      Order second = makeOrder(2, 99.0);
      second.filledQuantity = Quantity::fromDouble(c.filledOf2);
      Order third = makeOrder(3, 98.0);
      third.filledQuantity = Quantity::fromDouble(c.filledOf3);

      orders.note(replaced(makeOrder(1), second));
      EXPECT_EQ(orders.getStatus(2), only(S::PENDING_CANCEL));
      orders.note(replaced(second, third));

      EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
      EXPECT_EQ(orders.getStatus(2), only(S::REPLACED));
      EXPECT_EQ(orders.getStatus(3), only(S::PENDING_CANCEL));
      EXPECT_EQ(orders.get(3)->filled.toDouble(), c.filledOf3);

      orders.note(refused ? refusedCancel(3, 5) : event(S::CANCELED, 3));
      EXPECT_EQ(orders.getStatus(3), only(refused ? c.afterRefusal : S::CANCELED));
    }
  }
}

// The cancel is sent to every id of a chain in turn, and its refusal names that
// id or a later one.
TEST(OwnOrders, RefusedCancelMayNameAnyIdSinceTheCancel)
{
  constexpr OrderId kLast = 4;
  for (S before : {S::ACCEPTED, S::PENDING_TRIGGER})
  {
    for (OrderId sentTo = 1; sentTo <= kLast; ++sentTo)
    {
      for (OrderId named = sentTo; named <= kLast; ++named)
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(before)) + " sent to " +
                     std::to_string(sentTo) + " refused for " + std::to_string(named));
        OwnOrders orders;
        orders.note(event(before, 1));
        for (OrderId id = 1; id <= kLast; ++id)
        {
          if (id == sentTo)
          {
            orders.note(event(S::PENDING_CANCEL, id, 1));
          }
          if (id < kLast)
          {
            orders.note(moved(id, id + 1, 2));
          }
        }

        expectRefused(orders, named, kLast, before);
      }
    }
  }
}

TEST(OwnOrders, RefusedCancelMayNameAnIdOfManyReplacementsAgo)
{
  constexpr OrderId kLast = 300;
  for (OrderId named : {OrderId{1}, OrderId{2}, OrderId{150}, kLast - 1, kLast})
  {
    SCOPED_TRACE(named);
    OwnOrders orders;
    orders.note(event(S::PENDING_TRIGGER, 1));
    orders.note(event(S::PENDING_CANCEL, 1));
    for (OrderId id = 1; id < kLast; ++id)
    {
      orders.note(moved(id, id + 1));
    }
    ASSERT_EQ(orders.getStatus(kLast), only(S::PENDING_CANCEL));

    orders.note(refusedCancel(named, 5));

    EXPECT_EQ(orders.getStatus(kLast), only(S::PENDING_TRIGGER));
    for (OrderId id = 1; id < kLast; ++id)
    {
      ASSERT_EQ(orders.getStatus(id), only(S::REPLACED)) << id;
    }
  }
}

TEST(OwnOrders, RefusedCancelIsToldFromTheCancelOfAnotherOrder)
{
  OwnOrders orders;
  orders.note(event(S::PENDING_TRIGGER, 1));
  orders.note(event(S::ACCEPTED, 11));
  orders.note(event(S::PENDING_CANCEL, 1));
  orders.note(event(S::PENDING_CANCEL, 11));
  orders.note(moved(1, 2));
  orders.note(moved(11, 12));

  orders.note(refusedCancel(1, 5));
  EXPECT_EQ(orders.getStatus(2), only(S::PENDING_TRIGGER));
  EXPECT_EQ(orders.getStatus(12), only(S::PENDING_CANCEL));

  orders.note(refusedCancel(11, 6));
  EXPECT_EQ(orders.getStatus(12), only(S::ACCEPTED));
}

TEST(OwnOrders, RefusalOfAnEarlierCancelLeavesTheLaterOneOnItsWay)
{
  constexpr OrderId kLast = 4;
  for (OrderId first = 1; first < kLast; ++first)
  {
    for (OrderId second = first + 1; second <= kLast; ++second)
    {
      for (OrderId earlier = first; earlier < second; ++earlier)
      {
        for (OrderId later = second; later <= kLast; ++later)
        {
          SCOPED_TRACE("sent to " + std::to_string(first) + " and " + std::to_string(second) +
                       ", refused for " + std::to_string(earlier) + " and " +
                       std::to_string(later));
          OwnOrders orders;
          orders.note(event(S::PENDING_TRIGGER, 1));
          for (OrderId id = 1; id <= kLast; ++id)
          {
            if (id == first || id == second)
            {
              orders.note(event(S::PENDING_CANCEL, id, 1));
            }
            if (id < kLast)
            {
              orders.note(moved(id, id + 1, 2));
            }
          }

          expectRefused(orders, earlier, kLast, std::nullopt);
          EXPECT_EQ(orders.getStatus(kLast), only(S::PENDING_CANCEL));
          expectRefused(orders, later, kLast, S::PENDING_TRIGGER);
        }
      }
    }
  }
}

TEST(OwnOrders, RefusedCancelLeavesAReplacementWithNoneOnItsWay)
{
  for (const auto& statuses : {kWorking, kFinal})
  {
    for (S status : statuses)
    {
      for (bool canceling : {false, true})
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)) +
                     (canceling ? " after PENDING_CANCEL" : ""));
        OwnOrders orders;
        orders.note(event(S::ACCEPTED, 1, 0));
        orders.note(moved(1, 2, 1));
        if (canceling)
        {
          orders.note(event(S::PENDING_CANCEL, 2, 2));
          orders.note(event(S::ACCEPTED, 2, 3));
        }
        orders.note(status == S::REPLACED ? moved(2, 3, 4) : fill(status, 2, 1.0, 4));
        ASSERT_EQ(orders.getStatus(2), only(status));

        expectRefused(orders, 1, 2, std::nullopt);
        expectRefused(orders, 2, 2, std::nullopt);
      }
    }
  }
}

TEST(OwnOrders, RefusedCancelThatNamesAForgottenIdChangesNothing)
{
  OwnOrders orders;
  orders.note(event(S::PENDING_TRIGGER, 1));
  orders.note(event(S::PENDING_CANCEL, 1));
  orders.note(moved(1, 2));
  orders.note(moved(2, 3));
  for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept - 1; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  ASSERT_EQ(orders.getStatus(1), std::nullopt);
  ASSERT_EQ(orders.getStatus(2), only(S::REPLACED));

  expectRefused(orders, 1, 3, std::nullopt);
  EXPECT_EQ(orders.getStatus(3), only(S::PENDING_CANCEL));
  expectRefused(orders, 2, 3, S::PENDING_TRIGGER);
}

// 2 went on to 3, which had ended before that and is forgotten first.
TEST(OwnOrders, RefusedCancelOfAnOrderThatWentToAForgottenOneChangesNothing)
{
  OwnOrders orders;
  orders.note(event(S::CANCELED, 3));
  orders.note(event(S::PENDING_CANCEL, 2));
  orders.note(moved(2, 3));
  for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept - 1; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  ASSERT_EQ(orders.getStatus(3), std::nullopt);
  ASSERT_EQ(orders.getStatus(2), only(S::REPLACED));

  expectRefused(orders, 2, 3, std::nullopt);
}

TEST(OwnOrders, RefusedCancelOfAnOrderThatWentBackToAnEarlierId)
{
  struct Case
  {
    std::vector<OrderEvent> history;
    OrderId named;
    std::optional<S> after;
  };
  const OrderEvent cancel1 = event(S::PENDING_CANCEL, 1);
  const OrderEvent cancel2 = event(S::PENDING_CANCEL, 2);
  const std::vector<Case> cases{
      {{cancel1, moved(1, 2), moved(2, 1)}, 1, S::PENDING_TRIGGER},
      {{moved(1, 2), cancel2, moved(2, 1)}, 2, S::PENDING_TRIGGER},
      {{moved(1, 2), cancel2, moved(2, 1)}, 1, S::PENDING_TRIGGER},
      {{moved(1, 2), moved(2, 1), cancel1}, 1, S::PENDING_TRIGGER},
      // Another was sent since, when the order was back under 1.
      {{cancel1, moved(1, 2), moved(2, 1), cancel1}, 2, std::nullopt},
      {{cancel1, moved(1, 2), moved(2, 1), cancel1}, 1, S::PENDING_TRIGGER},
      {{cancel1, moved(1, 2), cancel2, moved(2, 1)}, 2, S::PENDING_TRIGGER}};
  for (size_t i = 0; i < cases.size(); ++i)
  {
    SCOPED_TRACE("case " + std::to_string(i));
    OwnOrders orders;
    orders.note(event(S::PENDING_TRIGGER, 1));
    for (const OrderEvent& ev : cases[i].history)
    {
      orders.note(ev);
    }
    ASSERT_EQ(orders.getStatus(1), only(S::PENDING_CANCEL));

    expectRefused(orders, cases[i].named, 1, cases[i].after);
  }
}

// The refusal names an id the order had after the cancel and before it went back
// to the id the cancel was sent to.
TEST(OwnOrders, RefusedCancelMayNameAnIdFromBeforeTheWayBack)
{
  struct Case
  {
    std::vector<OrderEvent> history;
    OrderId named;
    OrderId now;
  };
  const OrderEvent cancel1 = event(S::PENDING_CANCEL, 1);
  const OrderEvent cancel2 = event(S::PENDING_CANCEL, 2);
  const std::vector<Case> cases{
      {{cancel1, moved(1, 2), moved(2, 1)}, 2, 1},
      {{cancel1, moved(1, 2), moved(2, 3), moved(3, 1)}, 2, 1},
      {{cancel1, moved(1, 2), moved(2, 3), moved(3, 1)}, 3, 1},
      {{cancel1, moved(1, 2), moved(2, 1), moved(1, 3)}, 2, 3},
      {{moved(1, 2), cancel2, moved(2, 1), moved(1, 2)}, 1, 2}};
  for (size_t i = 0; i < cases.size(); ++i)
  {
    SCOPED_TRACE("case " + std::to_string(i));
    OwnOrders orders;
    orders.note(event(S::PENDING_TRIGGER, 1));
    for (const OrderEvent& ev : cases[i].history)
    {
      orders.note(ev);
    }

    expectRefused(orders, cases[i].named, cases[i].now, S::PENDING_TRIGGER);
  }
}

// 1 went to 2 and 3, where another cancel was sent, and then back to 2.
TEST(OwnOrders, RefusalOfAnEarlierCancelLeavesTheLaterOneAfterTheWayBack)
{
  OwnOrders orders;
  orders.note(event(S::PENDING_TRIGGER, 1));
  orders.note(event(S::PENDING_CANCEL, 1));
  orders.note(moved(1, 2));
  orders.note(moved(2, 3));
  orders.note(event(S::PENDING_CANCEL, 3));
  orders.note(moved(3, 2));

  expectRefused(orders, 1, 2, std::nullopt);
  EXPECT_EQ(orders.getStatus(2), only(S::PENDING_CANCEL));
  expectRefused(orders, 3, 2, S::PENDING_TRIGGER);
}

TEST(OwnOrders, ReplacementHeardOfBeforeItsReplacedKeepsWhatItHas)
{
  std::vector<S> known = kWorking;
  known.push_back(S::PENDING_CANCEL);
  known.insert(known.end(), kFinal.begin(), kFinal.end());
  for (S status : known)
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)));
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1, 0));
    finish(orders, 2, status);
    ASSERT_EQ(orders.getStatus(2), only(status));
    const std::string before = text(orders.get(2));

    orders.note(replaced(makeOrder(1), makeOrder(2, 99.0), 3));

    EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
    EXPECT_EQ(text(orders.get(2)), before);
  }
}

TEST(OwnOrders, CancelGoesOnToAReplacementAlreadyAtWork)
{
  for (S ofOld : {S::ACCEPTED, S::PENDING_TRIGGER})
  {
    for (S ofNew : kWorking)
    {
      for (OrderId named : {1, 2, 3})
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(ofOld)) + ", of the new order " +
                     std::to_string(static_cast<int>(ofNew)) + ", refused for " +
                     std::to_string(named));
        // The order is 1, then 2; the venue speaks of 3 before its REPLACED.
        OwnOrders orders;
        orders.note(event(ofOld, 1, 0));
        orders.note(event(S::PENDING_CANCEL, 1, 1));
        orders.note(moved(1, 2, 2));
        orders.note(event(S::ACCEPTED, 3, 3));
        orders.note(fill(ofNew, 3, 1.0, 4));
        OrderState expected = *orders.get(3);

        orders.note(replaced(makeOrder(2), makeOrder(3, 99.0, 5.0), 5));

        EXPECT_EQ(orders.getStatus(2), only(S::REPLACED));
        expected.status = S::PENDING_CANCEL;
        EXPECT_EQ(text(orders.get(3)), text(expected));
        expectRefused(orders, named, 3, ofNew);
      }
    }
  }
}

TEST(OwnOrders, CancelDoesNotGoOnToAReplacementThatHasEnded)
{
  for (S last : kFinal)
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(last)));
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1, 0));
    orders.note(event(S::ACCEPTED, 2, 0));
    orders.note(last == S::REPLACED ? moved(2, 3, 1) : fill(last, 2, 1.0, 1));
    orders.note(event(S::PENDING_CANCEL, 1, 2));
    const std::string before = text(orders.get(2)) + text(orders.get(3));

    orders.note(replaced(makeOrder(1), makeOrder(2, 99.0, 5.0), 3));

    EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
    EXPECT_EQ(text(orders.get(2)) + text(orders.get(3)), before);
    expectRefused(orders, 1, 2, std::nullopt);
  }
}

// The cancel of 2 is sent before the late REPLACED of 1 or after it, or 2 has
// gone on to 3 by then.
TEST(OwnOrders, ReplacementAlreadyAtWorkKeepsTheCancelOfItsOwn)
{
  struct Case
  {
    std::vector<OrderEvent> history;
    OrderId named;
    OrderId now;
  };
  const OrderEvent cancel2 = event(S::PENDING_CANCEL, 2, 3);
  const OrderEvent cancel3 = event(S::PENDING_CANCEL, 3, 3);
  const OrderEvent late = moved(1, 2, 5);
  const std::vector<Case> cases{{{cancel2, late}, 2, 2},
                                {{late, cancel2}, 2, 2},
                                {{cancel2, late, moved(2, 3)}, 2, 3},
                                {{cancel2, late, moved(2, 3)}, 3, 3},
                                {{cancel2, moved(2, 3), late}, 2, 3},
                                {{cancel2, moved(2, 3), late}, 3, 3},
                                {{moved(2, 3), cancel3, late}, 3, 3},
                                {{moved(2, 3), late, cancel3}, 3, 3}};
  for (size_t i = 0; i < cases.size(); ++i)
  {
    SCOPED_TRACE("case " + std::to_string(i));
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1, 0));
    orders.note(event(S::PENDING_CANCEL, 1, 1));
    orders.note(event(S::PENDING_TRIGGER, 2, 2));
    for (const OrderEvent& ev : cases[i].history)
    {
      const std::string before = text(orders.get(2)) + text(orders.get(3));
      const bool takesCancel = orders.getStatus(2) == S::PENDING_TRIGGER;
      orders.note(ev);
      if (ev.order.id == 1 && !takesCancel)
      {
        EXPECT_EQ(text(orders.get(2)) + text(orders.get(3)), before);
      }
    }

    expectRefused(orders, 1, cases[i].now, std::nullopt);
    expectRefused(orders, cases[i].named, cases[i].now, S::PENDING_TRIGGER);
  }
}

// A strategy may cancel the order a replacement is to bring before it comes. It
// is no order yet, and becomes one with its cancel on the way.
TEST(OwnOrders, CancelOfAnOrderStillToComeWaitsForIt)
{
  for (S before : kWorking)
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(before)));
    OwnOrders orders;
    orders.note(fill(before, 1, 1.0, 1));
    const std::string old = text(orders.get(1));

    orders.note(event(S::PENDING_CANCEL, 2, 2));
    EXPECT_EQ(orders.getStatus(2), std::nullopt);
    EXPECT_FALSE(orders.get(2).has_value());
    EXPECT_EQ(text(orders.get(1)), old);

    Order next = makeOrder(2, 99.0);
    next.filledQuantity = Quantity::fromDouble(1.0);
    orders.note(replaced(makeOrder(1), next, 3));
    const auto state = orders.get(2);
    ASSERT_TRUE(state.has_value());
    EXPECT_EQ(state->status, S::PENDING_CANCEL);
    EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
    EXPECT_EQ(state->filled.toDouble(), 1.0);
    EXPECT_EQ(state->createdAt, at(3));
    EXPECT_EQ(state->lastUpdate, at(3));

    orders.note(refusedCancel(2, 4));
    EXPECT_EQ(orders.getStatus(2), only(before));
  }

  // The replacement may be heard of before its REPLACED.
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(event(S::PENDING_CANCEL, 2));
  orders.note(event(S::ACCEPTED, 2));
  orders.note(moved(1, 2));
  EXPECT_EQ(orders.getStatus(2), only(S::PENDING_CANCEL));
}

TEST(OwnOrders, CancelOfAnOrderToComeAfterSeveralReplacementsWaitsForTheLast)
{
  for (OrderId last : {4, 1})
  {
    SCOPED_TRACE("last id " + std::to_string(last));
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1));
    orders.note(moved(1, 2));
    orders.note(event(S::PENDING_CANCEL, last));
    EXPECT_EQ(orders.getStatus(last), last == 1 ? only(S::REPLACED) : std::nullopt);

    orders.note(moved(2, 3));
    EXPECT_EQ(orders.getStatus(3), only(S::ACCEPTED));
    orders.note(moved(3, last));
    EXPECT_EQ(orders.getStatus(last), only(S::PENDING_CANCEL));

    // A cancel is of one order: the id shows it once.
    orders.note(event(S::ACCEPTED, last));
    orders.note(moved(last, 5));
    orders.note(moved(5, last));
    EXPECT_EQ(orders.getStatus(last), only(S::ACCEPTED));
  }
}

TEST(OwnOrders, OrderThatNeverComesIsNotKnownForItsCancel)
{
  for (S status : {S::REPLACE_REJECTED, S::REPLACE_SUBMITTED, S::REJECTED})
  {
    SCOPED_TRACE("status " + std::to_string(static_cast<int>(status)));
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1));
    orders.note(event(S::PENDING_CANCEL, 2));

    // The replacement is refused, another one is asked for, the cancel is refused.
    OrderEvent ev = status == S::REJECTED ? refusedCancel(2, 5) : moved(1, 2);
    ev.status = status;
    orders.note(ev);
    EXPECT_EQ(orders.getStatus(2), std::nullopt);

    orders.note(moved(1, 2));
    EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
  }

  for (S last : kFinal)
  {
    SCOPED_TRACE("last " + std::to_string(static_cast<int>(last)));
    OwnOrders orders;
    finish(orders, 1, last);
    const std::string before = text(orders.get(1));
    orders.note(event(S::PENDING_CANCEL, 1, 5));
    orders.note(event(S::PENDING_CANCEL, 2, 5));
    EXPECT_EQ(text(orders.get(1)), before);
    EXPECT_EQ(orders.getStatus(2), std::nullopt);
  }
}

TEST(OwnOrders, RefusalOfTheCancelOfTheOldOrderLeavesThatOfTheOrderToCome)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(event(S::PENDING_CANCEL, 1));
  orders.note(event(S::PENDING_CANCEL, 2));
  orders.note(moved(1, 2));

  orders.note(refusedCancel(1, 5));
  EXPECT_EQ(orders.getStatus(2), only(S::PENDING_CANCEL));
  orders.note(refusedCancel(2, 5));
  EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
}

TEST(OwnOrders, CancelsOfOrdersThatNeverComeDoNotPileUp)
{
  constexpr OrderId kKept = 64;
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(event(S::ACCEPTED, 2));
  for (OrderId id = 100; id < 100 + kKept; ++id)
  {
    orders.note(event(S::PENDING_CANCEL, id));
  }
  orders.note(event(S::PENDING_CANCEL, 99 + kKept));
  orders.note(event(S::PENDING_CANCEL, 99 + kKept));
  orders.note(moved(1, 100));
  EXPECT_EQ(orders.getStatus(100), only(S::PENDING_CANCEL)) << "one cancel for each id";

  // The oldest gives way.
  orders.note(event(S::PENDING_CANCEL, 300));
  orders.note(event(S::PENDING_CANCEL, 301));
  orders.note(moved(2, 101));
  EXPECT_EQ(orders.getStatus(101), only(S::ACCEPTED));
  orders.note(moved(101, 102));
  EXPECT_EQ(orders.getStatus(102), only(S::PENDING_CANCEL));
}

TEST(OwnOrders, OrderGoesBackToTheIdItHadBefore)
{
  struct Case
  {
    S before;
    double filled;
    S after;
  };
  for (const Case& c :
       {Case{S::ACCEPTED, 0.0, S::ACCEPTED}, Case{S::PENDING_TRIGGER, 0.0, S::PENDING_TRIGGER},
        Case{S::PARTIALLY_FILLED, 1.0, S::PARTIALLY_FILLED},
        Case{S::PARTIALLY_FILLED, 0.0, S::ACCEPTED}})
  {
    for (OrderId heardUnder : {1, 2})
    {
      for (bool canceling : {false, true})
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(c.before)) + " under " +
                     std::to_string(heardUnder) + " filled " + std::to_string(c.filled) +
                     (canceling ? " canceling" : ""));
        OwnOrders orders;
        const auto hear = [&](OrderId id)
        {
          if (id == heardUnder)
          {
            orders.note(fill(c.before, id, 1.0, 1));
            if (canceling)
            {
              orders.note(event(S::PENDING_CANCEL, id, 1));
            }
          }
        };
        Order second = makeOrder(2, 99.0);
        second.filledQuantity = Quantity::fromDouble(c.filled);
        Order back = makeOrder(1, 98.0, 2.0);
        back.filledQuantity = Quantity::fromDouble(c.filled);

        orders.note(event(S::ACCEPTED, 1, 0));
        hear(1);
        orders.note(replaced(makeOrder(1), second, 2));
        hear(2);
        orders.note(replaced(second, back, 4));

        const auto state = orders.get(1);
        ASSERT_TRUE(state.has_value());
        EXPECT_EQ(state->status, canceling ? S::PENDING_CANCEL : c.after);
        EXPECT_EQ(state->filled.toDouble(), c.filled);
        EXPECT_EQ(state->localOrder.price.toDouble(), 98.0);
        EXPECT_EQ(state->localOrder.quantity.toDouble(), 2.0);
        EXPECT_EQ(state->createdAt, at(0));
        EXPECT_EQ(state->lastUpdate, at(4));
        EXPECT_EQ(orders.getStatus(2), only(S::REPLACED));
        EXPECT_EQ(orders.get(2)->createdAt, at(2));
        EXPECT_EQ(orders.get(2)->lastUpdate, at(4));
        if (canceling)
        {
          orders.note(refusedCancel(1, 5));
          EXPECT_EQ(orders.getStatus(1), only(c.after));
        }

        orders.note(fill(S::FILLED, 1, 1.0, 6));
        EXPECT_EQ(orders.getStatus(1), only(S::FILLED));
        EXPECT_EQ(orders.get(1)->filled.toDouble(), c.filled + 1.0);
      }
    }
  }
}

TEST(OwnOrders, OrderGoesBackToAnIdItHadManyReplacementsAgo)
{
  constexpr OrderId kLast = 300;
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  for (OrderId id = 1; id < kLast; ++id)
  {
    orders.note(moved(id, id + 1));
  }

  orders.note(moved(kLast, 1));

  EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));
  for (OrderId id = 2; id <= kLast; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), only(S::REPLACED)) << id;
  }
}

// 2 went on to 3, which had ended before that and is forgotten first.
TEST(OwnOrders, ReplacementThatWentToAForgottenOrderStaysReplaced)
{
  OwnOrders orders;
  for (OrderId id : {3, 4})
  {
    orders.note(event(S::CANCELED, id));
  }
  orders.note(moved(2, 3));
  for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept - 2; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  ASSERT_EQ(orders.getStatus(3), std::nullopt);
  ASSERT_EQ(orders.getStatus(4), only(S::CANCELED));
  ASSERT_EQ(orders.getStatus(2), only(S::REPLACED));
  const std::string before = text(orders.get(2));

  orders.note(moved(1, 2, 7));

  EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
  EXPECT_EQ(text(orders.get(2)), before);
}

// 1 went to 2 and back. After 2 is forgotten its id comes with another order.
TEST(OwnOrders, ForgottenIdThatComesAgainIsNotTheOrderThatHadIt)
{
  OwnOrders orders;
  orders.note(moved(1, 2));
  orders.note(moved(2, 1));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0));
  for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  ASSERT_EQ(orders.getStatus(2), std::nullopt);
  orders.note(event(S::ACCEPTED, 2));
  const std::string before = text(orders.get(1));

  orders.note(moved(2, 1, 7));

  EXPECT_EQ(orders.getStatus(2), only(S::REPLACED));
  EXPECT_EQ(text(orders.get(1)), before);
}

// The late REPLACED of 1 comes when 2 has gone on to an id that is not 1.
TEST(OwnOrders, ReplacementThatWentElsewhereStaysReplaced)
{
  const std::vector<std::vector<OrderEvent>> histories{
      {moved(2, 3)},
      {moved(2, 3), moved(3, 4)},
      {moved(2, 3), event(S::CANCELED, 3)},
      {moved(2, 3), moved(3, 2), moved(2, 4)},
      // 3 ended for good, though it had once gone back to 2.
      {moved(3, 2), moved(2, 3), event(S::FILLED, 3)}};
  for (size_t i = 0; i < histories.size(); ++i)
  {
    for (bool knownBefore : {false, true})
    {
      SCOPED_TRACE("history " + std::to_string(i) + (knownBefore ? " known before" : ""));
      OwnOrders orders;
      if (knownBefore)
      {
        orders.note(event(S::ACCEPTED, 1));
      }
      for (const OrderEvent& ev : histories[i])
      {
        orders.note(ev);
      }
      const auto others = [&]
      { return text(orders.get(2)) + text(orders.get(3)) + text(orders.get(4)); };
      ASSERT_EQ(orders.getStatus(2), only(S::REPLACED));
      const std::string before = others();

      orders.note(moved(1, 2, 7));

      EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
      EXPECT_EQ(others(), before);
    }
  }
}

// The limit had refused a request for the replacement before REPLACED came.
TEST(OwnOrders, ReplacementHeardOfThroughARefusalWorksOnAsTheOldOrder)
{
  struct Case
  {
    S before;
    double filled;
    S after;
  };
  for (const Case& c :
       {Case{S::ACCEPTED, 0.0, S::ACCEPTED}, Case{S::PENDING_TRIGGER, 0.0, S::PENDING_TRIGGER},
        Case{S::PARTIALLY_FILLED, 1.0, S::PARTIALLY_FILLED},
        Case{S::PARTIALLY_FILLED, 0.0, S::ACCEPTED}})
  {
    for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(2), 1))
    {
      for (bool canceling : {false, true})
      {
        SCOPED_TRACE("status " + std::to_string(static_cast<int>(c.before)) + " filled " +
                     std::to_string(c.filled) + (canceling ? " canceling" : ""));
        OwnOrders orders;
        orders.note(fill(c.before, 1, 1.0, 0));
        orders.note(refusal);
        if (canceling)
        {
          orders.note(event(S::PENDING_CANCEL, 1, 2));
        }
        Order next = makeOrder(2, 99.0, 2.0);
        next.filledQuantity = Quantity::fromDouble(c.filled);

        orders.note(replaced(makeOrder(1), next, 3));

        EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
        const auto state = orders.get(2);
        ASSERT_TRUE(state.has_value());
        EXPECT_EQ(state->status, canceling ? S::PENDING_CANCEL : c.after);
        EXPECT_EQ(state->filled.toDouble(), c.filled);
        EXPECT_EQ(state->localOrder.price.toDouble(), 99.0);
        EXPECT_EQ(state->createdAt, at(1));
        EXPECT_EQ(state->lastUpdate, at(3));
        if (canceling)
        {
          orders.note(refusedCancel(2, 4));
          EXPECT_EQ(orders.getStatus(2), only(c.after));
        }

        for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept; ++id)
        {
          orders.note(event(S::CANCELED, id));
        }
        EXPECT_EQ(orders.getStatus(2), only(c.after));
        orders.note(fill(S::FILLED, 2, 1.0, 5));
        orders.note(event(S::CANCELED, 2, 6));
        EXPECT_EQ(orders.getStatus(2), only(S::FILLED));
        EXPECT_EQ(orders.get(2)->filled.toDouble(), c.filled + 1.0);
        EXPECT_EQ(orders.get(2)->lastUpdate, at(5));
      }
    }
  }
}

// It is the next event that takes back such a refusal, not every later one.
TEST(OwnOrders, OrderHeardOfThroughARefusalStaysReplaced)
{
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(2), 1))
  {
    for (bool knownBefore : {false, true})
    {
      SCOPED_TRACE(knownBefore ? "replaces a known order" : "is replaced first");
      OwnOrders orders;
      orders.note(refusal);
      if (knownBefore)
      {
        orders.note(event(S::ACCEPTED, 1, 2));
        orders.note(replaced(makeOrder(1), makeOrder(2), 3));
      }
      orders.note(replaced(makeOrder(2), makeOrder(3), 4));

      orders.note(event(S::CANCELED, 2, 5));

      EXPECT_EQ(orders.getStatus(2), only(S::REPLACED));
      EXPECT_EQ(orders.getStatus(3), only(S::ACCEPTED));
    }
  }
}

TEST(OwnOrders, ReplacedOfAnUnknownOrder)
{
  OwnOrders orders;

  orders.note(replaced(makeOrder(1), makeOrder(1, 99.0, 5.0), 1));
  EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(1)->localOrder.price.toDouble(), 99.0);
  EXPECT_EQ(orders.get(1)->createdAt, at(1));

  orders.note(replaced(makeOrder(3), makeOrder(4, 98.0), 2));
  EXPECT_EQ(orders.getStatus(3), only(S::REPLACED));
  EXPECT_EQ(orders.get(3)->createdAt, at(2));
  EXPECT_EQ(orders.getStatus(4), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(4)->localOrder.price.toDouble(), 98.0);
}

// The entry the replacement gets is the one the drop has just freed.
TEST(OwnOrders, ReplacedUnderANewIdWhenTheRecordIsFull)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  for (OrderId id = 1; id <= kept; ++id)
  {
    orders.note(fill(S::FILLED, id, 3.0));
  }
  orders.note(event(S::ACCEPTED, 5000, 4));

  orders.note(replaced(makeOrder(5000), makeOrder(5001, 99.0), 5));

  EXPECT_EQ(orders.getStatus(1), std::nullopt);
  EXPECT_EQ(orders.getStatus(2), only(S::FILLED));
  EXPECT_EQ(orders.getStatus(5000), only(S::REPLACED));
  EXPECT_EQ(orders.get(5000)->localOrder.id, 5000u);
  EXPECT_EQ(orders.getStatus(5001), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(5001)->filled.toDouble(), 0.0);
  EXPECT_EQ(orders.get(5001)->createdAt, at(5));
}

// 2 has ended before its REPLACED comes, and is the one dropped for it.
TEST(OwnOrders, ReplacementDroppedByItsOwnReplacedLeavesNothingBehind)
{
  for (const OrderEvent& refusal : refusalsOfAnother(makeOrder(3)))
  {
    SCOPED_TRACE("refusal " + std::to_string(static_cast<int>(refusal.status)));
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 1));
    orders.note(event(S::CANCELED, 2));
    for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept - 1; ++id)
    {
      orders.note(event(S::CANCELED, id));
    }
    ASSERT_EQ(orders.getStatus(2), only(S::CANCELED));

    orders.note(moved(1, 2));

    EXPECT_EQ(orders.getStatus(1), only(S::REPLACED));
    EXPECT_EQ(orders.getStatus(2), std::nullopt);
    EXPECT_EQ(orders.getStatus(100), only(S::CANCELED));

    // 3 takes the entry of 2. The venue has not spoken of 3 yet.
    orders.note(refusal);
    EXPECT_EQ(orders.getStatus(3), only(refusal.status));
  }
}

TEST(OwnOrders, ReplacementDroppedByItsOwnReplacedStartsAnew)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1));
  orders.note(event(S::CANCELED, 2, 1));
  for (OrderId id = 100; id < 100 + OwnOrders::kFinishedKept - 1; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  orders.note(moved(1, 2));
  ASSERT_EQ(orders.getStatus(2), std::nullopt);

  orders.note(event(S::ACCEPTED, 2, 5));

  EXPECT_EQ(orders.getStatus(2), only(S::ACCEPTED));
  ASSERT_TRUE(orders.get(2).has_value());
  EXPECT_EQ(orders.get(2)->createdAt, at(5));
}

TEST(OwnOrders, TheOldestFinishedOrderIsDroppedOneByOne)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  ASSERT_EQ(kept, 1024u);
  // They end in the opposite order to the one they were sent in.
  for (OrderId id = 1; id <= kept; ++id)
  {
    orders.note(event(S::ACCEPTED, id));
  }
  for (OrderId id = kept; id >= 1; --id)
  {
    orders.note(event(S::CANCELED, id));
  }
  for (OrderId id = 1; id <= kept; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), only(S::CANCELED)) << id;
  }

  // Twice round the ring.
  std::vector<OrderId> ended;
  for (OrderId id = kept; id >= 1; --id)
  {
    ended.push_back(id);
  }
  for (OrderId n = 0; n < 2 * kept + 3; ++n)
  {
    const OrderId id = 10'000 + n;
    const OrderId oldest = ended[n];
    ASSERT_EQ(orders.getStatus(oldest), only(S::CANCELED)) << n;
    orders.note(event(S::ACCEPTED, id));
    ASSERT_EQ(orders.getStatus(oldest), only(S::CANCELED)) << n;
    orders.note(event(S::CANCELED, id));
    ended.push_back(id);
    ASSERT_EQ(orders.getStatus(oldest), std::nullopt) << n;
    ASSERT_EQ(orders.getStatus(ended[n + 1]), only(S::CANCELED)) << n;
    ASSERT_EQ(orders.getStatus(id), only(S::CANCELED)) << n;
  }
  for (size_t n = ended.size() - kept; n < ended.size(); ++n)
  {
    ASSERT_EQ(orders.getStatus(ended[n]), only(S::CANCELED)) << n;
  }
}

TEST(OwnOrders, LateEventsOfAFinishedOrderDoNotDropOthers)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  for (OrderId id = 1; id <= kept; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  for (int n = 0; n < 10; ++n)
  {
    orders.note(event(S::REJECTED, 5));
    orders.note(event(S::CANCELED, 5));
  }
  for (OrderId id = 1; id <= kept; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), only(S::CANCELED)) << id;
  }
}

TEST(OwnOrders, OrderBackFromTheRateLimitIsKeptAndEndsOnce)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  orders.note(event(S::REJECTED_RATE_LIMIT, 1));
  orders.note(event(S::ACCEPTED, 1));
  for (OrderId id = 100; id < 100 + kept; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));
  EXPECT_EQ(orders.getStatus(100), only(S::CANCELED));

  orders.note(fill(S::FILLED, 1, 3.0));
  EXPECT_EQ(orders.getStatus(100), std::nullopt);
  EXPECT_EQ(orders.getStatus(101), only(S::CANCELED));

  for (OrderId id = 5000; id < 5000 + kept - 1; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  EXPECT_EQ(orders.getStatus(100 + kept - 1), std::nullopt);
  EXPECT_EQ(orders.getStatus(1), only(S::FILLED));
  orders.note(event(S::CANCELED, 9000));
  EXPECT_EQ(orders.getStatus(1), std::nullopt);
  EXPECT_EQ(orders.getStatus(5000), only(S::CANCELED));
}

TEST(OwnOrders, OrderBackFromTheRateLimitLeavesTheOthersInTheirTurn)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  for (OrderId id = 1; id <= kept + 300; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  orders.note(event(S::REJECTED_RATE_LIMIT, 5000));
  for (OrderId id = 6000; id < 6100; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  orders.note(event(S::ACCEPTED, 5000));
  for (OrderId id = 10'000; id < 10'000 + kept; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }

  for (OrderId id = 1; id < 10'000; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), id == 5000 ? only(S::ACCEPTED) : std::nullopt) << id;
  }
  for (OrderId id = 10'000; id < 10'000 + kept; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), only(S::CANCELED)) << id;
  }
}

// `watched` is the last to end before the limit refuses anything. The orders
// that come back leave the record in between others that end for good.
TEST(OwnOrders, OrdersBackFromTheRateLimitTakeNoPlaceOfTheFinished)
{
  const size_t kept = OwnOrders::kFinishedKept;
  for (size_t endedBefore : {size_t{100}, size_t{900}, kept, kept + 300, 2 * kept + 700})
  {
    for (size_t limited : {1, 300})
    {
      SCOPED_TRACE(std::to_string(endedBefore) + " ended before, " + std::to_string(limited) +
                   " back from the limit");
      OwnOrders orders;
      std::vector<OrderId> ended;
      const auto end = [&]
      {
        ended.push_back(1 + ended.size());
        orders.note(event(S::CANCELED, ended.back()));
      };
      while (ended.size() < endedBefore)
      {
        end();
      }
      const OrderId watched = ended.back();

      constexpr OrderId kLimited = 100'000;
      for (size_t i = 0; i < limited; ++i)
      {
        orders.note(event(S::REJECTED_RATE_LIMIT, kLimited + i));
        if (i % 3 == 0)
        {
          end();
        }
      }
      for (size_t i = 0; i < limited; ++i)
      {
        orders.note(event(S::ACCEPTED, kLimited + i));
        if (i % 5 == 0)
        {
          end();
        }
      }
      while (ended.size() < endedBefore + kept - 1)
      {
        end();
      }

      ASSERT_EQ(orders.getStatus(watched), only(S::CANCELED));
      end();
      ASSERT_EQ(orders.getStatus(watched), std::nullopt);

      for (size_t n = 0; n < kept + 10; ++n)
      {
        const size_t oldest = ended.size() - kept;
        ASSERT_EQ(orders.getStatus(ended[oldest]), only(S::CANCELED)) << n;
        ASSERT_EQ(orders.getStatus(ended[oldest - 1]), std::nullopt) << n;
        end();
      }
      for (size_t i = 0; i < ended.size(); ++i)
      {
        ASSERT_EQ(orders.getStatus(ended[i]).has_value(), i >= ended.size() - kept) << i;
      }
      for (size_t i = 0; i < limited; ++i)
      {
        ASSERT_EQ(orders.getStatus(kLimited + i), only(S::ACCEPTED)) << i;
      }
    }
  }
}

TEST(OwnOrders, ReplacementBackFromTheRateLimitLeavesItsPlaceToTheOldOrder)
{
  for (bool limitedFirst : {true, false})
  {
    SCOPED_TRACE(limitedFirst ? "limited first" : "limited last");
    OwnOrders orders;
    orders.note(event(S::ACCEPTED, 5000));
    if (limitedFirst)
    {
      orders.note(event(S::REJECTED_RATE_LIMIT, 5001, 1));
    }
    for (OrderId id = 1; id < OwnOrders::kFinishedKept; ++id)
    {
      orders.note(event(S::CANCELED, id));
    }
    if (!limitedFirst)
    {
      orders.note(event(S::REJECTED_RATE_LIMIT, 5001, 1));
    }

    orders.note(replaced(makeOrder(5000), makeOrder(5001), 9));

    EXPECT_EQ(orders.getStatus(1), only(S::CANCELED));
    EXPECT_EQ(orders.getStatus(5000), only(S::REPLACED));
    ASSERT_EQ(orders.getStatus(5001), only(S::ACCEPTED));
    EXPECT_EQ(orders.get(5001)->createdAt, at(1));

    orders.note(event(S::CANCELED, 6000));
    EXPECT_EQ(orders.getStatus(1), std::nullopt);
    EXPECT_EQ(orders.getStatus(2), only(S::CANCELED));
  }
}

TEST(OwnOrders, OrderBackInWorkIsKeptAndTakesItsTurnOnce)
{
  const size_t kept = OwnOrders::kFinishedKept;
  const std::vector<std::vector<OrderEvent>> routes{
      {moved(1, 1), event(S::REJECTED_RATE_LIMIT, 1), event(S::ACCEPTED, 1)},
      {moved(1, 2), moved(2, 1)},
      {moved(1, 2), moved(2, 3), moved(3, 1)},
      {moved(1, 2), moved(2, 1), moved(1, 2), moved(2, 1)}};
  for (size_t route = 0; route < routes.size(); ++route)
  {
    for (size_t endedBefore : {size_t{0}, size_t{500}, kept + 300})
    {
      for (size_t between : {size_t{0}, size_t{300}, kept - 1})
      {
        SCOPED_TRACE("route " + std::to_string(route) + ", " + std::to_string(endedBefore) +
                     " ended before, " + std::to_string(between) + " between");
        OwnOrders orders;
        constexpr OrderId kFirst = 1000;
        OrderId next = kFirst;
        const auto endOthers = [&](size_t n)
        {
          for (; n > 0; --n)
          {
            orders.note(event(S::CANCELED, next++));
          }
        };
        const auto othersKept = [&]
        {
          size_t n = 0;
          for (OrderId id = kFirst; id < next; ++id)
          {
            n += orders.getStatus(id).has_value();
          }
          return n;
        };

        endOthers(endedBefore);
        for (const OrderEvent& ev : routes[route])
        {
          orders.note(ev);
          endOthers(&ev == &routes[route].back() ? 0 : between);
        }
        endOthers(kept + 5);
        ASSERT_EQ(orders.getStatus(1), only(S::ACCEPTED));
        EXPECT_EQ(othersKept(), kept);

        orders.note(fill(S::FILLED, 1, 3.0));
        EXPECT_EQ(othersKept(), kept - 1);
        endOthers(kept - 1);
        EXPECT_EQ(orders.getStatus(1), only(S::FILLED));
        EXPECT_EQ(othersKept(), kept - 1);
        endOthers(1);
        EXPECT_EQ(orders.getStatus(1), std::nullopt);
        EXPECT_EQ(othersKept(), kept);
      }
    }
  }

  // The record is full and 1 is the next to be dropped.
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1, 0));
  orders.note(moved(1, 2, 1));
  for (OrderId id = 1000; id < 1000 + kept - 1; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  orders.note(moved(2, 1, 5));
  EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));
  EXPECT_EQ(orders.get(1)->createdAt, at(0));
  EXPECT_EQ(orders.getStatus(2), only(S::REPLACED));
  EXPECT_EQ(orders.getStatus(1000), only(S::CANCELED));
}

// Checked against a plain list of what has ended, the oldest first.
TEST(OwnOrders, OrderThatWandersAmongItsIdsLeavesTheRecordInTurn)
{
  constexpr OrderId kIds = 6;
  constexpr OrderId kFirstOther = 1000;
  const size_t kept = OwnOrders::kFinishedKept;
  OwnOrders orders;
  std::mt19937 rng(7);
  std::deque<OrderId> ended;
  const auto hasEnded = [&](OrderId id)
  { return std::find(ended.begin(), ended.end(), id) != ended.end(); };
  const auto end = [&](OrderId id)
  {
    ended.push_back(id);
    if (ended.size() > kept)
    {
      ended.pop_front();
    }
  };

  OrderId current = 1;
  OrderId nextOther = kFirstOther;
  bool refused = false;
  orders.note(moved(1, 1));
  for (int step = 0; step < 10'000; ++step)
  {
    SCOPED_TRACE("step " + std::to_string(step));
    const auto dice = rng() % 200;
    if (dice < 80)
    {
      // Now and then so many that every id is forgotten.
      for (size_t n = dice == 0 ? kept : 1; n > 0; --n)
      {
        end(nextOther);
        orders.note(event(S::CANCELED, nextOther++));
      }
    }
    else if (dice < 100)
    {
      if (!hasEnded(current))
      {
        end(current);
      }
      refused = true;
      orders.note(event(S::REJECTED_RATE_LIMIT, current));
    }
    else
    {
      const OrderId next = 1 + rng() % kIds;
      std::erase(ended, current);
      if (next != current)
      {
        std::erase(ended, next);
        end(current);
      }
      refused = false;
      orders.note(moved(current, next));
      current = next;
    }

    for (OrderId id = 1; id <= kIds; ++id)
    {
      std::optional<S> expected;
      if (id == current && !refused)
      {
        expected = S::ACCEPTED;
      }
      else if (hasEnded(id))
      {
        expected = id == current ? S::REJECTED_RATE_LIMIT : S::REPLACED;
      }
      ASSERT_EQ(orders.getStatus(id), expected) << id;
    }
    if (step % 100 == 0)
    {
      size_t others = 0;
      for (OrderId id = kFirstOther; id < nextOther; ++id)
      {
        others += orders.getStatus(id).has_value();
      }
      const auto isOther = [](OrderId id)
      { return id >= kFirstOther; };
      ASSERT_EQ(others, static_cast<size_t>(std::count_if(ended.begin(), ended.end(), isOther)));
      ASSERT_TRUE(std::all_of(ended.begin(), ended.end(),
                              [&](OrderId id)
                              { return orders.getStatus(id).has_value(); }));
    }
  }
}

TEST(OwnOrders, WorkingOrderIsNeverDropped)
{
  OwnOrders orders;
  const std::vector<S> working{S::NEW, S::SUBMITTED, S::ACCEPTED,
                               S::PARTIALLY_FILLED, S::PENDING_CANCEL, S::PENDING_TRIGGER,
                               S::TRIGGERED, S::PENDING_ONCHAIN, S::REPLACED_GAS};
  for (size_t i = 0; i < working.size(); ++i)
  {
    orders.note(event(S::NEW, 1 + i));
    orders.note(event(working[i], 1 + i));
  }

  for (OrderId id = 100; id < 100 + 3 * OwnOrders::kFinishedKept; ++id)
  {
    orders.note(event(S::ACCEPTED, id));
    orders.note(event(S::CANCELED, id));
  }

  for (size_t i = 0; i < working.size(); ++i)
  {
    EXPECT_EQ(orders.getStatus(1 + i), only(working[i]));
  }
}

TEST(OwnOrders, EntryUsedAgainShowsNothingOfTheOrderBefore)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  Order old = makeOrder(1, 123.0, 7.0);
  old.side = Side::SELL;
  old.type = OrderType::STOP_MARKET;
  old.filledQuantity = Quantity::fromDouble(7.0);
  OrderEvent end = event(S::FILLED, old, 1);
  end.fillQty = Quantity::fromDouble(7.0);
  orders.note(end);
  for (OrderId id = 2; id <= kept + 1; ++id)
  {
    orders.note(event(S::CANCELED, id, 2));
  }
  ASSERT_EQ(orders.getStatus(1), std::nullopt);

  orders.note(event(S::ACCEPTED, 5000, 9));

  OwnOrders fresh;
  fresh.note(event(S::ACCEPTED, 5000, 9));
  EXPECT_EQ(text(orders.get(5000)), text(fresh.get(5000)));
  EXPECT_EQ(orders.get(5000)->createdAt, at(9));
  EXPECT_EQ(orders.get(5000)->filled.toDouble(), 0.0);
}

TEST(OwnOrders, TimesAreThoseOfTheEvents)
{
  OwnOrders orders;
  orders.note(event(S::SUBMITTED, 1, 10));
  EXPECT_EQ(orders.get(1)->createdAt, at(10));
  EXPECT_EQ(orders.get(1)->lastUpdate, at(10));

  orders.note(event(S::ACCEPTED, 1, 20));
  // The trades of a venue can come later than its news of the order.
  orders.note(fill(S::PARTIALLY_FILLED, 1, 1.0, 15));
  EXPECT_EQ(orders.get(1)->createdAt, at(10));
  EXPECT_EQ(orders.get(1)->lastUpdate, at(15));
  orders.note(fill(S::FILLED, 1, 2.0, 30));
  EXPECT_EQ(orders.get(1)->createdAt, at(10));
  EXPECT_EQ(orders.get(1)->lastUpdate, at(30));
}

TEST(OwnOrders, EventWithoutATimeTakesTheClock)
{
  OwnOrders orders;
  OrderEvent ev = event(S::ACCEPTED, 1);
  ev.exchangeTsNs = UnixNanos{};

  const TimePoint before = now();
  orders.note(ev);
  const TimePoint after = now();

  const auto state = orders.get(1);
  ASSERT_TRUE(state.has_value());
  EXPECT_GE(state->createdAt, before);
  EXPECT_LE(state->createdAt, after);
  EXPECT_EQ(state->lastUpdate, state->createdAt);

  orders.note(event(S::PENDING_CANCEL, 1, 30));
  ASSERT_EQ(orders.get(1)->lastUpdate, at(30));
  orders.note(ev);
  EXPECT_GE(orders.get(1)->lastUpdate, after);
  EXPECT_LE(orders.get(1)->lastUpdate, now());

  orders.note(event(S::CANCELED, 1, 40));
  EXPECT_EQ(orders.get(1)->lastUpdate, at(40));
  EXPECT_EQ(orders.get(1)->createdAt, state->createdAt);
}

TEST(OwnOrders, ClearStartsTheRecordOver)
{
  OwnOrders orders;
  const OrderId kept = OwnOrders::kFinishedKept;
  for (OrderId id = 1; id <= kept + 300; ++id)
  {
    orders.note(event(S::CANCELED, id));
  }
  orders.note(event(S::ACCEPTED, 5000));
  orders.note(event(S::PENDING_CANCEL, 5001));

  orders.clear();
  orders.note(moved(5000, 5001));
  EXPECT_EQ(orders.getStatus(5001), only(S::ACCEPTED));
  orders.clear();

  EXPECT_EQ(orders.getStatus(kept), std::nullopt);
  EXPECT_EQ(orders.getStatus(5000), std::nullopt);
  EXPECT_FALSE(orders.get(5000).has_value());

  // The same ids again, up to the bound and one past it.
  for (OrderId id = 1; id <= kept; ++id)
  {
    orders.note(event(S::FILLED, id));
  }
  for (OrderId id = 1; id <= kept; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), only(S::FILLED)) << id;
  }
  orders.note(event(S::FILLED, kept + 1));
  EXPECT_EQ(orders.getStatus(1), std::nullopt);
  for (OrderId id = 2; id <= kept + 1; ++id)
  {
    ASSERT_EQ(orders.getStatus(id), only(S::FILLED)) << id;
  }
}

// The order the last event was about is no exception.
TEST(OwnOrders, ClearForgetsTheOrderOfTheLastEvent)
{
  OwnOrders orders;
  orders.note(event(S::ACCEPTED, 1, 1));
  orders.note(fill(S::PARTIALLY_FILLED, 1, 2.0));

  orders.clear();
  orders.note(event(S::ACCEPTED, 1, 5));

  EXPECT_EQ(orders.getStatus(1), only(S::ACCEPTED));
  ASSERT_TRUE(orders.get(1).has_value());
  EXPECT_EQ(orders.get(1)->filled.toDouble(), 0.0);
  EXPECT_EQ(orders.get(1)->createdAt, at(5));
}
