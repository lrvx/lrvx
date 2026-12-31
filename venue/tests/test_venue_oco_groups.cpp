/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// One cancels the other: which legs a fill takes out, and when.
// test_venue_oco_commit_boundary.cpp is about how a leg leaves its group.

#include "lrvx-venue/journal.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr uint64_t MAKER = 1;
constexpr uint64_t TAKER = 2;
constexpr uint64_t OWNER = 7;
constexpr uint64_t STRANGER = 8;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

SymbolConfig config()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  return c;
}

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    return LadderBook{LadderBook::Config{
        .basePriceRaw = 0, .tickRaw = px(0.01).raw(), .numLevels = 20'000, .maxOrders = 64}};
  }
  else
  {
    return Book{};
  }
}

NewOrder limit(OrderId id, Side side, double price, double quantity, uint64_t account,
               uint64_t group = 0)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account;
  o.ocoGroup = group;
  return o;
}

NewOrder stopAt(OrderId id, Side side, double trigger, uint64_t account, uint64_t group)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(trigger);
  o.quantity = qty(1);
  o.accountId = account;
  o.ocoGroup = group;
  return o;
}

template <class Book>
class OcoGroups : public ::testing::Test
{
 protected:
  void send(const NewOrder& o) { eng.submit(InboundCommand{o}, ++now); }

  // How much of an order has traded.
  double traded(OrderId id) const
  {
    Quantity sum{};
    for (const auto& e : tape)
    {
      if (const auto* t = std::get_if<Trade>(&e); t != nullptr && (t->makerId == id || t->takerId == id))
      {
        sum += t->quantity;
      }
    }
    return sum.toDouble();
  }

  bool fired(OrderId id) const
  {
    return std::any_of(tape.begin(), tape.end(), [&](const auto& e)
                       {
                         const auto* t = std::get_if<OrderTriggered>(&e);
                         return t != nullptr && t->id == id; });
  }

  bool lost(OrderId id) const
  {
    return std::count_if(tape.begin(), tape.end(), [&](const auto& e)
                         {
                           const auto* c = std::get_if<OrderCanceled>(&e);
                           return c != nullptr && c->id == id &&
                                  c->reason == CancelReason::OcoTriggered; }) == 1;
  }

  std::vector<OutboundEvent> tape;
  MatchingEngine<Book> eng{config(), [this](const OutboundEvent& e)
                           { tape.push_back(e); },
                           makeBook<Book>()};
  int64_t now{0};
};

using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(OcoGroups, Books);

// One order takes the price from 100 through both triggers. Whichever stop
// fires first fills, and the other is out.
TYPED_TEST(OcoGroups, APriceThatRunsThroughTwoStopsFiresOne)
{
  this->send(limit(1, Side::SELL, 100, 1, MAKER));
  this->send(limit(2, Side::SELL, 102, 10, MAKER));
  this->send(stopAt(10, Side::BUY, 101, OWNER, 5));
  this->send(stopAt(11, Side::BUY, 102, OWNER, 5));

  this->send(limit(3, Side::BUY, 102, 2, TAKER));

  EXPECT_EQ(this->traded(10), 1.0);
  EXPECT_FALSE(this->fired(11));
  EXPECT_TRUE(this->lost(11));
  EXPECT_EQ(this->traded(11), 0.0);
  EXPECT_TRUE(this->eng.snapshotAccount(OWNER).pendingStops.empty());
}

// The order that fills the resting leg also takes the price through the stop.
TYPED_TEST(OcoGroups, TheSweepThatFillsALimitDoesNotFireItsStop)
{
  this->send(limit(1, Side::SELL, 100, 1, MAKER));
  this->send(limit(2, Side::SELL, 103, 10, MAKER));
  this->send(limit(10, Side::SELL, 102, 1, OWNER, 5));
  this->send(stopAt(11, Side::BUY, 101, OWNER, 5));

  this->send(limit(3, Side::BUY, 103, 3, TAKER));

  EXPECT_EQ(this->traded(10), 1.0);
  EXPECT_FALSE(this->fired(11));
  EXPECT_TRUE(this->lost(11));
}

// A stop fires, and its own trade is what takes the price through the next one
// of its group.
TYPED_TEST(OcoGroups, AStopDoesNotFireTheNextOneOfItsGroup)
{
  this->send(limit(1, Side::SELL, 101, 1, MAKER));
  this->send(limit(2, Side::SELL, 105, 10, MAKER));
  this->send(stopAt(10, Side::BUY, 101, OWNER, 5));
  this->send(stopAt(11, Side::BUY, 105, OWNER, 5));

  this->send(limit(3, Side::BUY, 101, 1, TAKER));

  EXPECT_EQ(this->traded(10), 1.0);
  EXPECT_FALSE(this->fired(11));
  EXPECT_TRUE(this->lost(11));
}

// Stops that share a price and no group all fire.
TYPED_TEST(OcoGroups, StopsOfDifferentGroupsAllFire)
{
  this->send(limit(1, Side::SELL, 100, 1, MAKER));
  this->send(limit(2, Side::SELL, 102, 10, MAKER));
  this->send(stopAt(10, Side::BUY, 101, OWNER, 5));
  this->send(stopAt(11, Side::BUY, 102, OWNER, 6));
  this->send(stopAt(12, Side::BUY, 102, OWNER, 0));

  this->send(limit(3, Side::BUY, 102, 2, TAKER));

  EXPECT_EQ(this->traded(10), 1.0);
  EXPECT_EQ(this->traded(11), 1.0);
  EXPECT_EQ(this->traded(12), 1.0);
}

// A group is named by its owner, and two owners can pick the same number.
TYPED_TEST(OcoGroups, AFillLeavesTheSameGroupOfAnotherAccountAlone)
{
  this->send(limit(10, Side::SELL, 102, 1, OWNER, 5));
  this->send(limit(11, Side::SELL, 104, 1, OWNER, 5));
  this->send(limit(20, Side::SELL, 103, 1, STRANGER, 5));
  this->send(stopAt(21, Side::BUY, 110, STRANGER, 5));

  this->send(limit(1, Side::BUY, 102, 1, TAKER));
  EXPECT_TRUE(this->lost(11));
  EXPECT_FALSE(this->lost(20));
  EXPECT_FALSE(this->lost(21));
  EXPECT_TRUE(this->eng.book().contains(20));
  EXPECT_EQ(this->eng.snapshotAccount(STRANGER).pendingStops.size(), 1U);

  // The stranger's own group still works.
  this->send(limit(2, Side::BUY, 103, 1, TAKER));
  EXPECT_TRUE(this->lost(21));
}

// The same after a restart: the snapshot says whose group each leg is in.
TYPED_TEST(OcoGroups, ARestoredGroupStillBelongsToItsAccount)
{
  this->send(limit(10, Side::SELL, 102, 1, OWNER, 5));
  this->send(limit(11, Side::SELL, 104, 1, OWNER, 5));
  this->send(limit(20, Side::SELL, 103, 1, STRANGER, 5));
  this->send(stopAt(21, Side::BUY, 110, STRANGER, 5));
  const std::string path = lrvx::venue::test::tmpPath("oco_groups") + ".snap";
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    this->eng.writeSnapshot(out);
    out.flush();
  }

  std::vector<OutboundEvent> tape;
  MatchingEngine<TypeParam> restored(config(), [&tape](const OutboundEvent& e)
                                     { tape.push_back(e); }, makeBook<TypeParam>());
  for (auto& [ts, cmd] : Journal::loadTimed(path))
  {
    restored.applySnapshotRecord(cmd, ts);
  }
  ASSERT_EQ(restored.stateHash(), this->eng.stateHash());
  const auto canceled = [&tape]
  {
    std::vector<OrderId> ids;
    for (const auto& e : tape)
    {
      if (const auto* c = std::get_if<OrderCanceled>(&e))
      {
        ids.push_back(c->id);
      }
    }
    return ids;
  };
  restored.submit(InboundCommand{limit(1, Side::BUY, 102, 1, TAKER)}, 100);
  EXPECT_EQ(canceled(), std::vector<OrderId>{11});
  restored.submit(InboundCommand{limit(2, Side::BUY, 103, 1, TAKER)}, 101);
  EXPECT_EQ(canceled(), (std::vector<OrderId>{11, 21}));
}

}  // namespace
