/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What an account is told about its orders while last-look holds are open. A
 * hold takes its quantity off the book, and an order that has nothing else left
 * there still can trade: the maker whose whole displayed size was taken, and
 * the taker that was held whole on its way in. A client that reconnects has to
 * find both in its snapshot, once each, with what is outstanding and what has
 * really traded.
 */
#include "support/session_venue.h"
#include "support/venue_desk.h"

#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/symbol_router.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t MAKER = 1;  // quotes with last look
constexpr uint64_t OWNER = 2;
constexpr uint64_t OTHER = 3;
constexpr uint64_t IDLE = 4;  // has never sent an order

constexpr OrderId QUOTE = 30;  // the maker of most tests, sells at 100
constexpr OrderId QUOTE_B = 31;
constexpr OrderId TAKER = 20;  // buys

// An order as the snapshot has it.
struct Line
{
  OrderId id{};
  Side side{};
  Price price{};
  Quantity leaves{};
  Quantity traded{};

  bool operator==(const Line&) const = default;
};
using Lines = std::vector<Line>;

void PrintTo(const Line& l, std::ostream* s)
{
  *s << l.id << (l.side == Side::BUY ? " buy " : " sell ") << l.leaves.toDouble() << " at "
     << l.price.toDouble() << ", traded " << l.traded.toDouble();
}

Line buy(OrderId id, double price, double leaves, double traded = 0)
{
  return {id, Side::BUY, px(price), qty(leaves), qty(traded)};
}

Line sell(OrderId id, double price, double leaves, double traded = 0)
{
  return {id, Side::SELL, px(price), qty(leaves), qty(traded)};
}

template <class Book>
Lines linesOf(const MatchingEngine<Book>& engine, uint64_t account)
{
  Lines out;
  for (const auto& o : engine.snapshotAccount(account).openOrders)
  {
    out.push_back({o.id, o.side, o.price, o.leaves, o.cumQty});
  }
  return out;
}

template <class Book>
Lines linesOf(const Desk<Book>& v, uint64_t account)
{
  return linesOf(v.engine, account);
}

NewOrder marketOrder(OrderId id, uint64_t account, Side side, double quantity)
{
  NewOrder o = limitOrder(id, account, side, 0, quantity);
  o.type = OrderType::MARKET;
  return o;
}

NewOrder icebergOrder(OrderId id, uint64_t account, Side side, double price, double quantity,
                      double peak)
{
  NewOrder o = lastLookOrder(id, account, side, price, quantity);
  o.visibleQuantity = qty(peak);
  return o;
}

NewOrder stopOrder(OrderId id, uint64_t account, Side side, double trigger, double quantity)
{
  NewOrder o = limitOrder(id, account, side, 0, quantity);
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(trigger);
  return o;
}

// Answers the oldest hold of the order.
template <class Venue, class Book>
Events answerFirst(Venue& v, const Desk<Book>& desk, OrderId id, bool accept)
{
  const auto holds = desk.holdsOf(id);
  EXPECT_FALSE(holds.empty()) << "order " << id << " has no hold to answer";
  return holds.empty() ? Events{}
                       : v.send(answerOf(holds.front().id, accept, holds.front().makerAccount));
}

template <class Book>
Events answerFirst(Desk<Book>& v, OrderId id, bool accept)
{
  return answerFirst(v, v, id, accept);
}

template <class Book>
class SnapshotHeld : public ::testing::Test
{
};

using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(SnapshotHeld, Books);

// ---- the maker -----------------------------------------------------------------

TYPED_TEST(SnapshotHeld, AMakerIsListedWhenOneHoldHasAllOfIt)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
  v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 2));
  ASSERT_TRUE(v.heldWhole(QUOTE));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 2)}));
}

TYPED_TEST(SnapshotHeld, AMakerIsListedOnceWithTheSumOfItsHolds)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::BUY, 100, 6));
  v.send(iocOrder(TAKER, OWNER, Side::SELL, 100, 1));
  v.send(iocOrder(TAKER + 1, OTHER, Side::SELL, 99.5, 2));
  v.send(iocOrder(TAKER + 2, OWNER, Side::SELL, 99, 3));
  ASSERT_TRUE(v.heldWhole(QUOTE));
  ASSERT_EQ(v.holdsOf(QUOTE).size(), 3u);
  EXPECT_EQ(linesOf(v, MAKER), (Lines{buy(QUOTE, 100, 6)}));
  EXPECT_EQ(linesOf(v, OWNER), (Lines{sell(TAKER, 100, 1), sell(TAKER + 2, 99, 3)}));
  EXPECT_EQ(linesOf(v, OTHER), (Lines{sell(TAKER + 1, 99.5, 2)}));
}

TYPED_TEST(SnapshotHeld, AnIcebergHeldPeakByPeakIsListedOnce)
{
  Desk<TypeParam> v;
  v.send(icebergOrder(QUOTE, MAKER, Side::SELL, 100, 5, 1));
  v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 5));
  ASSERT_TRUE(v.heldWhole(QUOTE));
  ASSERT_TRUE(v.heldWhole(TAKER));
  ASSERT_EQ(v.holdsOf(QUOTE).size(), 5u);
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 5)}));
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 5)}));
}

TYPED_TEST(SnapshotHeld, WhatAMakerTradedBeforeTheHoldIsItsCumulativeQuantity)
{
  Desk<TypeParam> v;
  v.send(limitOrder(40, OTHER, Side::BUY, 100, 1));
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 6));  // trades 1 on its way in
  v.send(iocOrder(TAKER, OWNER, Side::BUY, 100, 2));
  answerFirst(v, QUOTE, true);
  v.send(iocOrder(TAKER + 1, OWNER, Side::BUY, 100, 3));
  ASSERT_TRUE(v.heldWhole(QUOTE));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 3, 3)}));
}

// ---- the taker -----------------------------------------------------------------

struct Kind
{
  const char* name;
  OrderType type;
  TimeInForce tif;
  bool rests;  // what is not filled goes on the book
};

constexpr Kind kKinds[] = {
    {"good till canceled", OrderType::LIMIT, TimeInForce::GTC, true},
    {"good till date", OrderType::LIMIT, TimeInForce::GTD, true},
    {"immediate or cancel", OrderType::LIMIT, TimeInForce::IOC, false},
    {"market", OrderType::MARKET, TimeInForce::GTC, false},
};

// A taker of this kind from OWNER, priced through the quotes at 100.
NewOrder takerOf(const Kind& kind, Side side, double quantity)
{
  const double limit = side == Side::BUY ? 100.5 : 99.5;
  NewOrder o = kind.type == OrderType::MARKET ? marketOrder(TAKER, OWNER, side, quantity)
                                              : limitOrder(TAKER, OWNER, side, limit, quantity);
  o.tif = kind.tif;
  if (kind.tif == TimeInForce::GTD)
  {
    o.expiryNs = SeqNanos::fromRaw(kHoldWindow * 10);
  }
  return o;
}

template <class Book>
void eachKind(const std::function<void(Desk<Book>&, const Kind&, Side)>& body)
{
  for (const Kind& kind : kKinds)
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(std::string(kind.name) + (side == Side::BUY ? ", buys" : ", sells"));
      Desk<Book> v;
      body(v, kind, side);
    }
  }
}

TYPED_TEST(SnapshotHeld, ANewTakerIsListedWhateverItsTimeInForce)
{
  eachKind<TypeParam>(
      [](Desk<TypeParam>& v, const Kind& kind, Side side)
      {
        const NewOrder taker = takerOf(kind, side, 2);
        v.send(lastLookOrder(QUOTE, MAKER, opposite(side), 100, 2));
        v.send(taker);
        ASSERT_TRUE(v.heldWhole(TAKER));
        EXPECT_EQ(linesOf(v, OWNER), (Lines{{TAKER, side, taker.price, qty(2), qty(0)}}));
        EXPECT_EQ(linesOf(v, MAKER), (Lines{{QUOTE, opposite(side), px(100), qty(2), qty(0)}}));
      });
}

TYPED_TEST(SnapshotHeld, ATakerStaysListedWhenItsRemainderWasCanceled)
{
  eachKind<TypeParam>(
      [](Desk<TypeParam>& v, const Kind& kind, Side side)
      {
        const NewOrder taker = takerOf(kind, side, 5);
        v.send(lastLookOrder(QUOTE, MAKER, opposite(side), 100, 2));
        const Events e = v.send(taker);
        ASSERT_EQ(of<OrderCanceled>(e, TAKER).size(), kind.rests ? 0u : 1u);
        ASSERT_EQ(v.rests(TAKER), kind.rests);
        const Quantity left = qty(kind.rests ? 5 : 2);
        EXPECT_EQ(linesOf(v, OWNER), (Lines{{TAKER, side, taker.price, left, qty(0)}}));
      });
}

TYPED_TEST(SnapshotHeld, ATakerStoppedBySelfTradePreventionStaysListed)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 1));
  v.send(limitOrder(40, OWNER, Side::SELL, 100.1, 1));
  NewOrder taker = limitOrder(TAKER, OWNER, Side::BUY, 100.5, 3);
  taker.stp = STPMode::CancelNewest;
  const Events e = v.send(taker);
  ASSERT_TRUE(canceledFor(e, TAKER, CancelReason::SelfTradePrevention)) << describe(e);
  ASSERT_TRUE(v.heldWhole(TAKER));
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 1), sell(40, 100.1, 1)}));
  answerFirst(v, TAKER, false);
  EXPECT_EQ(linesOf(v, OWNER), (Lines{sell(40, 100.1, 1)}));
}

TYPED_TEST(SnapshotHeld, ATakerHeldAgainstTwoMakersIsListedOnceAtItsOwnLimit)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 1));
  v.send(lastLookOrder(QUOTE_B, OTHER, Side::SELL, 100.1, 2));
  v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 3));
  ASSERT_TRUE(v.heldWhole(TAKER));
  ASSERT_EQ(v.holdsOf(TAKER).size(), 2u);
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 3)}));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 1)}));
  EXPECT_EQ(linesOf(v, OTHER), (Lines{sell(QUOTE_B, 100.1, 2)}));
}

TYPED_TEST(SnapshotHeld, WhatATakerTradedOnItsWayInIsItsCumulativeQuantity)
{
  eachKind<TypeParam>(
      [](Desk<TypeParam>& v, const Kind& kind, Side side)
      {
        const NewOrder taker = takerOf(kind, side, 5);
        const double better = side == Side::BUY ? 99.9 : 100.1;
        v.send(limitOrder(40, OTHER, opposite(side), better, 3));
        v.send(lastLookOrder(QUOTE, MAKER, opposite(side), 100, 2));
        v.send(taker);
        ASSERT_TRUE(v.heldWhole(TAKER));
        EXPECT_EQ(linesOf(v, OWNER), (Lines{{TAKER, side, taker.price, qty(2), qty(3)}}));
      });
}

// The price field of a market order is ignored, whatever the client put there.
TYPED_TEST(SnapshotHeld, AMarketOrderHasNoPriceEvenWhenTheClientSentOne)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
  NewOrder taker = marketOrder(TAKER, OWNER, Side::BUY, 2);
  taker.price = px(97);
  v.send(taker);
  ASSERT_TRUE(v.heldWhole(TAKER));
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 0, 2)}));
}

TYPED_TEST(SnapshotHeld, AStopThatWasTriggeredIntoAHoldIsAnOpenOrder)
{
  Desk<TypeParam> v;
  v.send(stopOrder(TAKER, OWNER, Side::BUY, 101, 2));
  v.send(limitOrder(40, OTHER, Side::SELL, 101, 1));
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 101.5, 2));
  v.send(iocOrder(41, OTHER, Side::BUY, 101, 1));
  ASSERT_TRUE(v.heldWhole(TAKER));
  EXPECT_TRUE(v.engine.snapshotAccount(OWNER).pendingStops.empty());
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 0, 2)}));
}

TYPED_TEST(SnapshotHeld, AnAmendedTakerIsListedOnceAtItsNewLimit)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
  v.send(limitOrder(TAKER, OWNER, Side::BUY, 99, 1));
  v.send(amendOf(TAKER, OWNER, 100.5, 2));
  ASSERT_TRUE(v.heldWhole(TAKER));
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 2)}));
}

// ---- both sides ------------------------------------------------------------------

TYPED_TEST(SnapshotHeld, AnOrderHeldAsATakerAndAsAMakerIsListedOnce)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 99.9, 1));
  v.send(lastLookOrder(10, OWNER, Side::BUY, 100, 3));
  v.send(iocOrder(TAKER, OTHER, Side::SELL, 100, 2));
  ASSERT_TRUE(v.heldWhole(10));
  ASSERT_EQ(v.holdsOf(10).size(), 2u);
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(10, 100, 3)}));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 99.9, 1)}));
  EXPECT_EQ(linesOf(v, OTHER), (Lines{sell(TAKER, 100, 2)}));

  answerFirst(v, 10, true);
  ASSERT_TRUE(v.heldWhole(10));
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(10, 100, 2, 1)}));
}

TYPED_TEST(SnapshotHeld, AnAccountOnBothSidesOfAHoldIsToldOfBothOrders)
{
  for (const auto& [maker, taker] : {std::pair<OrderId, OrderId>{10, 11}, {11, 10}})
  {
    SCOPED_TRACE("the maker is order " + std::to_string(maker));
    Desk<TypeParam> v;
    v.send(lastLookOrder(maker, MAKER, Side::SELL, 100, 2));
    v.send(limitOrder(taker, MAKER, Side::BUY, 100.5, 2));
    ASSERT_TRUE(v.heldWhole(maker));
    ASSERT_TRUE(v.heldWhole(taker));
    Lines expected{sell(maker, 100, 2), buy(taker, 100.5, 2)};
    std::sort(expected.begin(), expected.end(), [](const Line& a, const Line& b)
              { return a.id < b.id; });
    EXPECT_EQ(linesOf(v, MAKER), expected);
    EXPECT_EQ(linesOf(v, OWNER), Lines{});
  }
}

// ---- an order that rests ------------------------------------------------------------

TYPED_TEST(SnapshotHeld, AnOrderPartlyOnTheBookCountsWhatIsHeld)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 5));
  v.send(iocOrder(TAKER, OWNER, Side::BUY, 100, 1));
  answerFirst(v, QUOTE, true);
  v.send(iocOrder(TAKER + 1, OWNER, Side::BUY, 100, 1));
  v.send(iocOrder(TAKER + 2, OWNER, Side::BUY, 100, 1));
  ASSERT_EQ(v.find(QUOTE)->leaves, qty(2));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 4, 1)}));

  v.send(lastLookOrder(QUOTE_B, MAKER, Side::BUY, 99, 1));
  v.send(limitOrder(40, OTHER, Side::SELL, 98.5, 3));
  ASSERT_EQ(v.find(40)->leaves, qty(2));
  EXPECT_EQ(linesOf(v, OTHER), (Lines{sell(40, 98.5, 3)}));
}

TYPED_TEST(SnapshotHeld, AnIcebergOnTheBookCountsWhatIsShownHiddenAndHeld)
{
  Desk<TypeParam> v;
  v.send(icebergOrder(QUOTE, MAKER, Side::SELL, 100, 6, 1));
  v.send(iocOrder(TAKER, OWNER, Side::BUY, 100, 2));
  ASSERT_EQ(v.find(QUOTE)->leaves, qty(1));
  ASSERT_EQ(v.find(QUOTE)->hidden, qty(3));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 6)}));
  answerFirst(v, QUOTE, true);
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 5, 1)}));
}

// ---- how a hold ends ------------------------------------------------------------------

TYPED_TEST(SnapshotHeld, AnAcceptedHoldTakesBothOrdersOffTheListAndMovesTheBalances)
{
  Desk<TypeParam> v;
  const Amount before = v.ledger.total(OWNER, kBase);
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
  v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 2));
  EXPECT_EQ(linesOf(v, MAKER).size(), 1u);
  EXPECT_EQ(linesOf(v, OWNER).size(), 1u);
  EXPECT_EQ(v.ledger.total(OWNER, kBase), before);
  answerFirst(v, TAKER, true);
  EXPECT_EQ(linesOf(v, MAKER), Lines{});
  EXPECT_EQ(linesOf(v, OWNER), Lines{});
  EXPECT_EQ(v.ledger.total(OWNER, kBase), before + money(2));
}

TYPED_TEST(SnapshotHeld, AnAcceptedHoldLeavesTheOtherHoldsOfTheOrder)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 4));
  v.send(lastLookOrder(QUOTE_B, MAKER, Side::SELL, 100.1, 2));
  v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 5));
  ASSERT_TRUE(v.heldWhole(TAKER));
  answerFirst(v, TAKER, true);
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 1, 4)}));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE_B, 100.1, 2)}));

  v.send(iocOrder(TAKER + 1, OTHER, Side::BUY, 100.1, 1));
  ASSERT_TRUE(v.heldWhole(QUOTE_B));
  answerFirst(v, TAKER, true);
  EXPECT_EQ(linesOf(v, OWNER), Lines{});
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE_B, 100.1, 1, 1)}));
}

TYPED_TEST(SnapshotHeld, ARefusedHoldPutsBackWhatMayRest)
{
  eachKind<TypeParam>(
      [](Desk<TypeParam>& v, const Kind& kind, Side side)
      {
        const NewOrder taker = takerOf(kind, side, 2);
        const Line line{TAKER, side, taker.price, qty(2), qty(0)};
        const Lines quote{{QUOTE, opposite(side), px(100), qty(2), qty(0)}};
        v.send(lastLookOrder(QUOTE, MAKER, opposite(side), 100, 2));
        v.send(taker);
        EXPECT_EQ(linesOf(v, OWNER), Lines{line});
        answerFirst(v, TAKER, false);
        ASSERT_EQ(v.rests(TAKER), kind.rests);
        EXPECT_EQ(linesOf(v, OWNER), kind.rests ? Lines{line} : Lines{});
        EXPECT_EQ(linesOf(v, MAKER), quote);
      });
}

TYPED_TEST(SnapshotHeld, ARefusedHoldLeavesTheOtherHoldsOfAnOrderThatMayNotRest)
{
  Desk<TypeParam> v;
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 1));
  v.send(lastLookOrder(QUOTE_B, MAKER, Side::SELL, 100.1, 2));
  v.send(iocOrder(TAKER, OWNER, Side::BUY, 100.5, 3));
  answerFirst(v, TAKER, false);
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 2)}));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 1), sell(QUOTE_B, 100.1, 2)}));
  answerFirst(v, TAKER, false);
  EXPECT_EQ(linesOf(v, OWNER), Lines{});
}

TYPED_TEST(SnapshotHeld, AHoldNobodyAnsweredEndsAsTheVenueIsConfigured)
{
  for (const bool accept : {false, true})
  {
    SCOPED_TRACE(accept ? "accepted on timeout" : "refused on timeout");
    SymbolConfig c = deskConfig();
    c.lastLookAcceptOnTimeout = accept;
    Desk<TypeParam> v(c);
    v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
    v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 2));
    v.sendAt(v.now + kHoldWindow - 1, clockTick());
    EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 2)}));
    EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 2)}));
    v.send(clockTick());
    ASSERT_EQ(v.engine.openHolds(), 0u);
    EXPECT_EQ(linesOf(v, MAKER), accept ? Lines{} : (Lines{sell(QUOTE, 100, 2)}));
    EXPECT_EQ(linesOf(v, OWNER), accept ? Lines{} : (Lines{buy(TAKER, 100.5, 2)}));
  }
}

TYPED_TEST(SnapshotHeld, AnOrderCanceledWhileHeldIsGoneAndTheOtherSideStays)
{
  const std::pair<const char*, std::function<InboundCommand(OrderId, uint64_t)>> ways[] = {
      {"by a cancel", [](OrderId id, uint64_t account)
       { return cancelOf(id, account); }},
      {"by a mass cancel", [](OrderId, uint64_t account)
       { return massCancelOf(account); }},
  };
  for (const auto& [name, command] : ways)
  {
    SCOPED_TRACE(name);
    Desk<TypeParam> v;
    v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
    v.send(limitOrder(TAKER, OWNER, Side::BUY, 100.5, 2));
    EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 100, 2)}));
    v.send(command(QUOTE, MAKER));
    ASSERT_EQ(v.engine.openHolds(), 0u);
    EXPECT_EQ(linesOf(v, MAKER), Lines{});
    EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 100.5, 2)}));
  }
}

// ---- a perpetual -------------------------------------------------------------------------

TYPED_TEST(SnapshotHeld, APositionMovesOnlyWhenTheHoldIsAccepted)
{
  SymbolConfig c = deskConfig();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  Desk<TypeParam> v(c);
  v.send(limitOrder(40, OTHER, Side::SELL, 100, 1));
  v.send(limitOrder(41, OWNER, Side::BUY, 100, 1));
  v.send(lastLookOrder(QUOTE, MAKER, Side::SELL, 102, 3));
  v.send(iocOrder(TAKER, OWNER, Side::BUY, 103, 3));
  ASSERT_TRUE(v.heldWhole(TAKER));

  const MatchingEngine<TypeParam>& engine = v.engine;
  EXPECT_EQ(linesOf(v, OWNER), (Lines{buy(TAKER, 103, 3)}));
  EXPECT_EQ(linesOf(v, MAKER), (Lines{sell(QUOTE, 102, 3)}));
  EXPECT_EQ(engine.snapshotAccount(OWNER).positionQty, qty(1).raw());
  EXPECT_EQ(engine.snapshotAccount(OWNER).positionEntry, px(100));
  EXPECT_EQ(engine.snapshotAccount(MAKER).positionQty, 0);

  answerFirst(v, TAKER, true);
  EXPECT_EQ(linesOf(v, OWNER), Lines{});
  EXPECT_EQ(linesOf(v, MAKER), Lines{});
  EXPECT_EQ(engine.snapshotAccount(OWNER).positionQty, qty(4).raw());
  EXPECT_EQ(engine.snapshotAccount(OWNER).positionEntry, px(101.5));
  EXPECT_EQ(engine.snapshotAccount(MAKER).positionQty, -qty(3).raw());
  EXPECT_EQ(engine.snapshotAccount(MAKER).positionEntry, px(102));
}

// ---- a busy venue ----------------------------------------------------------------------

// Three accounts with orders of every kind, the ids out of the order in which
// they were sent.
constexpr OrderId STOP = 45;

template <class Venue>
void openEveryKind(Venue& v)
{
  // The remainder of a market order is canceled at once.
  v.send(lastLookOrder(50, MAKER, Side::SELL, 100, 3));
  v.send(marketOrder(60, OTHER, Side::BUY, 5));
  // Both sides are held whole.
  v.send(lastLookOrder(48, MAKER, Side::SELL, 100, 2));
  v.send(limitOrder(12, OWNER, Side::BUY, 100.5, 2));
  // One maker, two takers.
  v.send(lastLookOrder(30, MAKER, Side::SELL, 100, 5));
  v.send(iocOrder(11, OWNER, Side::BUY, 100.2, 1));
  v.send(iocOrder(25, OTHER, Side::BUY, 100.2, 4));
  // Order 14 is a taker, then a maker.
  v.send(lastLookOrder(32, MAKER, Side::SELL, 99.9, 1));
  v.send(lastLookOrder(14, OWNER, Side::BUY, 100, 2));
  v.send(iocOrder(15, OTHER, Side::SELL, 100, 1));
  // One account on both sides.
  v.send(lastLookOrder(33, MAKER, Side::SELL, 100, 1));
  v.send(limitOrder(16, MAKER, Side::BUY, 100, 1));
  // Order 13 trades before it is held.
  v.send(limitOrder(34, OTHER, Side::SELL, 99.9, 1));
  v.send(lastLookOrder(35, MAKER, Side::SELL, 100, 2));
  v.send(limitOrder(13, OWNER, Side::BUY, 100, 3));
  // A part of order 36 stays on the book.
  v.send(lastLookOrder(36, MAKER, Side::SELL, 101, 5));
  v.send(iocOrder(17, OTHER, Side::BUY, 101, 2));
  // No hold at all.
  v.send(limitOrder(71, OTHER, Side::SELL, 105, 1));
  v.send(limitOrder(70, OWNER, Side::BUY, 96, 1));
  v.send(limitOrder(9, OWNER, Side::BUY, 95, 1));
  v.send(stopOrder(STOP, OWNER, Side::BUY, 104, 1));
}

const std::map<uint64_t, Lines>& everyKind()
{
  static const std::map<uint64_t, Lines> lines{
      {MAKER,
       {buy(16, 100, 1), sell(30, 100, 5), sell(32, 99.9, 1), sell(33, 100, 1), sell(35, 100, 2),
        sell(36, 101, 5), sell(48, 100, 2), sell(50, 100, 3)}},
      {OWNER,
       {buy(9, 95, 1), buy(11, 100.2, 1), buy(12, 100.5, 2), buy(13, 100, 2, 1), buy(14, 100, 2),
        buy(70, 96, 1)}},
      {OTHER,
       {sell(15, 100, 1), buy(17, 101, 2), buy(25, 100.2, 4), buy(60, 0, 3), sell(71, 105, 1)}},
      {IDLE, {}},
  };
  return lines;
}

TYPED_TEST(SnapshotHeld, EveryAccountGetsItsOwnOrdersInAscendingOrder)
{
  Desk<TypeParam> v;
  openEveryKind(v);
  for (const auto& [account, lines] : everyKind())
  {
    EXPECT_EQ(linesOf(v, account), lines) << "account " << account;
  }
}

TYPED_TEST(SnapshotHeld, ManyHeldOrdersComeInAscendingOrder)
{
  constexpr OrderId kOrders = 200;
  Desk<TypeParam> v;
  Lines makers;
  Lines takers;
  for (OrderId i = 0; i < kOrders; ++i)
  {
    const OrderId n = (i * 83) % kOrders;  // every number once
    v.send(lastLookOrder(1000 + n, MAKER, Side::SELL, 100, 1));
    v.send(limitOrder(2000 + n, OWNER, Side::BUY, 100, 1));
    makers.push_back(sell(1000 + i, 100, 1));
    takers.push_back(buy(2000 + i, 100, 1));
  }
  ASSERT_EQ(v.engine.openHolds(), kOrders);
  EXPECT_EQ(linesOf(v, MAKER), makers);
  EXPECT_EQ(linesOf(v, OWNER), takers);
}

// Every order is on the book and in a hold, and is still one line of 3. The list
// is long enough for a sort that moves equal ids past each other.
TYPED_TEST(SnapshotHeld, ManyOrdersPartlyOnTheBookAreListedOnceEach)
{
  constexpr OrderId kOrders = 100;
  Desk<TypeParam> v;
  Lines makers;
  for (OrderId i = 0; i < kOrders; ++i)
  {
    const double price = 100 - 0.01 * static_cast<double>(i);  // the best offer so far
    v.send(lastLookOrder(1000 + i, MAKER, Side::SELL, price, 3));
    v.send(iocOrder(2000 + i, OTHER, Side::BUY, price, 1));
    makers.push_back(sell(1000 + i, price, 3));
  }
  ASSERT_EQ(v.engine.openHolds(), kOrders);
  ASSERT_TRUE(v.rests(1000));
  EXPECT_EQ(linesOf(v, MAKER), makers);
}

TYPED_TEST(SnapshotHeld, AVenueLoadedWithHoldsOpenGivesTheSameAnswer)
{
  Twins<TypeParam> v;
  openEveryKind(v);
  ASSERT_TRUE(v.split());
  for (const auto& [account, lines] : everyKind())
  {
    EXPECT_EQ(linesOf(*v.loaded, account), lines) << "account " << account;
  }

  std::vector<engine::Held> holds;
  v.live.engine.forEachHold([&](const engine::Held& h)
                            { holds.push_back(h); });
  std::sort(holds.begin(), holds.end(), [](const auto& a, const auto& b)
            { return a.id < b.id; });
  ASSERT_EQ(holds.size(), 9u);
  bool accept = false;
  for (const engine::Held& h : holds)
  {
    accept = !accept;
    v.send(answerOf(h.id, accept, h.makerAccount));
    for (const auto& [account, lines] : everyKind())
    {
      EXPECT_EQ(linesOf(*v.loaded, account), linesOf(v.live, account))
          << "account " << account << " after hold " << h.id;
    }
  }
}

TYPED_TEST(SnapshotHeld, AskingChangesNothing)
{
  Twins<TypeParam> v;
  openEveryKind(v);
  ASSERT_TRUE(v.split());
  const MatchingEngine<TypeParam>& engine = v.live.engine;
  const uint64_t hash = engine.stateHash();
  const auto balances = v.live.balances();
  for (int i = 0; i < 3; ++i)
  {
    for (const auto& [account, lines] : everyKind())
    {
      engine.snapshotAccount(account);
    }
  }
  EXPECT_EQ(engine.stateHash(), hash);
  EXPECT_EQ(v.live.balances(), balances);
  EXPECT_EQ(engine.openHolds(), 9u);
  // The venue that was not asked goes on in the same way.
  v.send(limitOrder(80, OTHER, Side::SELL, 95, 3));
  v.sendAt(v.live.now + kHoldWindow, clockTick());
}

TYPED_TEST(SnapshotHeld, StopsArePendingBesideTheHeldOrders)
{
  Desk<TypeParam> v;
  openEveryKind(v);
  const auto s = v.engine.snapshotAccount(OWNER);
  ASSERT_EQ(s.pendingStops.size(), 1u);
  EXPECT_EQ(s.pendingStops[0].id, STOP);
  EXPECT_EQ(s.pendingStops[0].side, Side::BUY);
  EXPECT_EQ(s.pendingStops[0].type, OrderType::STOP_MARKET);
  EXPECT_EQ(s.pendingStops[0].trigger, px(104));
  EXPECT_EQ(s.pendingStops[0].quantity, qty(1));
  EXPECT_EQ(s.positionQty, 0);
  EXPECT_TRUE(v.engine.snapshotAccount(MAKER).pendingStops.empty());

  const auto idle = v.engine.snapshotAccount(IDLE);
  EXPECT_TRUE(idle.openOrders.empty());
  EXPECT_TRUE(idle.pendingStops.empty());
  EXPECT_EQ(idle.positionQty, 0);
  EXPECT_EQ(idle.positionEntry, Price{});
}

// ---- several symbols ---------------------------------------------------------------------

TEST(SnapshotHeldAcrossSymbols, ASymbolWithNothingButAHeldOrderIsNotLeftOut)
{
  SymbolRouter<MatchingBook> router(2);
  for (const SymbolId symbol : {kSymbol, kSymbol + 1})
  {
    SymbolConfig c = deskConfig();
    c.id = symbol;
    router.addSymbol(c, [](const OutboundEvent&) {});
  }
  router.submit(lastLookOrder(QUOTE, MAKER, Side::SELL, 100, 2));
  router.submit(limitOrder(TAKER, OWNER, Side::BUY, 100, 2));
  for (const auto& [account, id] : {std::pair<uint64_t, OrderId>{MAKER, QUOTE}, {OWNER, TAKER}})
  {
    const auto symbols = router.snapshotAccount(account);
    ASSERT_EQ(symbols.size(), 1u) << "account " << account;
    EXPECT_EQ(symbols[0].first, kSymbol);
    ASSERT_EQ(symbols[0].second.openOrders.size(), 1u);
    EXPECT_EQ(symbols[0].second.openOrders[0].id, id);
  }
}

// ---- on the wire ---------------------------------------------------------------------------

class SnapshotHeldOnTheWire : public ::testing::Test
{
 public:
  static SymbolConfig config()
  {
    SymbolConfig c = journalConfig();
    c.lastLookWindowNs = DurationNs{int64_t{3600} * 1'000'000'000};
    return c;
  }

  // Asks for the snapshot of the account and checks that it is these orders,
  // frame by frame, then `stops` pending stops, then the end.
  void expectSnapshot(uint64_t account, const Lines& lines, uint32_t stops = 0)
  {
    SCOPED_TRACE("account " + std::to_string(account));
    SbePeer client;
    ASSERT_TRUE(client.connectTo(venue.openSbe({account})));
    ASSERT_TRUE(client.snapshotRequest());
    for (const Line& l : lines)
    {
      std::vector<uint8_t> expected;
      SbeOrderEntryCodec::encode(OutboundEvent{OrderAccepted{l.id, kJournalSymbol, l.side, l.price,
                                                             l.leaves, true, Quantity{}, account, 0,
                                                             l.traded}},
                                 expected, 0);
      const SbePeer::Frame f = client.read();
      ASSERT_TRUE(f.is(SbePeer::Out::Accepted)) << "order " << l.id << " is missing";
      EXPECT_EQ(f.orderId(), l.id);
      EXPECT_EQ(f.bytes, expected) << "order " << l.id;
    }
    for (uint32_t i = 0; i < stops; ++i)
    {
      EXPECT_EQ(client.read().orderId(), STOP);
    }
    const SbePeer::Frame f = client.read();
    const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(f.bytes.data(), f.bytes.size());
    ASSERT_TRUE(end.has_value());
    EXPECT_EQ(end->account, account);
    EXPECT_EQ(end->openOrders, lines.size() + stops);
    EXPECT_EQ(end->lastSeq, venue.registry.lastSeq(account));
  }

  Perimeter venue{DeliveryConfig{}, config()};
};

TEST_F(SnapshotHeldOnTheWire, HeldOrdersAreSentAndCountedLikeAnyOther)
{
  struct ToVenue
  {
    Perimeter& venue;
    void send(const InboundCommand& command) { venue.submit(command); }
  } sender{venue};
  openEveryKind(sender);
  ASSERT_EQ(venue.engine.openHolds(), 9u);
  for (const auto& [account, lines] : everyKind())
  {
    expectSnapshot(account, lines, account == OWNER ? 1 : 0);
  }
}

// ---- random commands ------------------------------------------------------------------------

// What every order has outstanding and what it has traded, by the commands and
// the published events alone.
class EventModel
{
 public:
  struct Order
  {
    uint64_t account{};
    Line line{};  // `leaves` is what is outstanding apart from the holds
    Quantity held{};
    bool ended{false};  // its owner was told that the rest is gone
    std::set<uint64_t> asMaker{};
    std::set<uint64_t> asTaker{};
  };

  explicit EventModel(const SymbolConfig& config)
      : window_(config.lastLookWindowNs.count()), acceptOnTimeout_(config.lastLookAcceptOnTimeout)
  {
  }

  void follow(const InboundCommand& command, int64_t now, const Events& events)
  {
    if (const auto* o = std::get_if<NewOrder>(&command))
    {
      orders_[o->id] = {o->accountId, {o->id, o->side, o->price, o->quantity, Quantity{}}};
    }
    amended_.reset();
    if (const auto* m = std::get_if<ModifyOrder>(&command);
        m && of<CancelRejected>(events, m->id).empty())
    {
      amended_ = m->id;
      if (!m->newPrice.isZero())
      {
        orders_.at(m->id).line.price = m->newPrice;
      }
    }
    for (size_t i = 0; i < events.size(); ++i)
    {
      if (const auto* e = std::get_if<FillHeld>(&events[i]))
      {
        holds_[e->heldId] = {e->makerId, e->takerId, e->qty, now + window_};
        hold(e->makerId, e->qty).asMaker.insert(e->heldId);
        hold(e->takerId, e->qty).asTaker.insert(e->heldId);
      }
      else if (const auto* r = std::get_if<FillRejected>(&events[i]))
      {
        release(r->heldId, true);
      }
      else if (const auto* t = std::get_if<Trade>(&events[i]))
      {
        trade(*t, command, now);
      }
      else if (const auto* c = std::get_if<OrderCanceled>(&events[i]))
      {
        end(c->id);
      }
      else if (const auto* x = std::get_if<OrderRejected>(&events[i]))
      {
        // The answer to a decision has the number of the hold in its place.
        if (!std::holds_alternative<LastLookDecision>(command))
        {
          end(x->id);
        }
      }
      else if (const auto* a = std::get_if<OrderAccepted>(&events[i]))
      {
        // An order that was wholly held is first reported by the amend that
        // takes it back, at the old price.
        const auto* amend = std::get_if<ModifyOrder>(&command);
        if (!(amend && amend->id == a->id && !amend->newPrice.isZero()))
        {
          orders_.at(a->id).line.price = a->price;
        }
      }
      else if (const auto* m = std::get_if<OrderModified>(&events[i]))
      {
        // An amend first takes back what is held, which is reported at the old
        // price.
        if (amended_ == m->id && inRefusal(events, i))
        {
          continue;
        }
        Order& o = orders_.at(m->id);
        o.line.price = m->price;
        if (amended_ == m->id)
        {
          o.line.leaves = m->leavesQty - o.held;
          amended_.reset();
        }
      }
    }
  }

  Lines linesOf(uint64_t account) const
  {
    Lines out;
    for (const auto& [id, o] : orders_)
    {
      if (o.account == account && !(o.line.leaves + o.held).isZero())
      {
        out.push_back(o.line);
        out.back().leaves += o.held;
      }
    }
    return out;
  }

  const std::map<OrderId, Order>& orders() const { return orders_; }

 private:
  struct Hold
  {
    OrderId maker{};
    OrderId taker{};
    Quantity qty{};
    int64_t due{};
  };

  // A refusal reports what became of the maker and of the taker, in this
  // order, and then itself. None of those reports is the answer to an amend.
  static bool inRefusal(const Events& events, size_t i)
  {
    const OrderId id = std::get<OrderModified>(events[i]).id;
    const auto refusal = [&](size_t at)
    { return at < events.size() ? std::get_if<FillRejected>(&events[at]) : nullptr; };
    if (const FillRejected* next = refusal(i + 1))
    {
      return next->makerId == id || next->takerId == id;
    }
    const FillRejected* later = refusal(i + 2);
    return later != nullptr && later->makerId == id && names(events[i + 1], later->takerId);
  }

  Order& hold(OrderId id, Quantity qty)
  {
    Order& o = orders_.at(id);
    o.line.leaves -= qty;
    o.held += qty;
    return o;
  }

  void release(uint64_t heldId, bool refused)
  {
    const Hold h = holds_.at(heldId);
    holds_.erase(heldId);
    for (const OrderId id : {h.maker, h.taker})
    {
      Order& o = orders_.at(id);
      o.held -= h.qty;
      o.asMaker.erase(heldId);
      o.asTaker.erase(heldId);
      if (refused && !o.ended)
      {
        o.line.leaves += h.qty;
      }
    }
  }

  // A trade comes from a hold that was accepted, by its maker or by the clock,
  // or straight from the book.
  void trade(const Trade& t, const InboundCommand& command, int64_t now)
  {
    const auto* decision = std::get_if<LastLookDecision>(&command);
    const auto from = std::find_if(
        holds_.begin(), holds_.end(),
        [&](const auto& entry)
        {
          const auto& [id, h] = entry;
          return h.maker == t.makerId && h.taker == t.takerId &&
                 ((acceptOnTimeout_ && h.due <= now) || (decision && decision->heldId == id));
        });
    const bool wasHeld = from != holds_.end();
    if (wasHeld)
    {
      release(from->first, false);
    }
    for (const OrderId id : {t.makerId, t.takerId})
    {
      Order& o = orders_.at(id);
      o.line.traded += t.quantity;
      if (!wasHeld)
      {
        o.line.leaves -= t.quantity;
      }
    }
  }

  void end(OrderId id)
  {
    Order& o = orders_.at(id);
    o.line.leaves = Quantity{};
    o.ended = true;
  }

  int64_t window_;
  bool acceptOnTimeout_;
  std::map<OrderId, Order> orders_;
  std::map<uint64_t, Hold> holds_;
  std::optional<OrderId> amended_;  // until its new size is reported
};

// The next command of the run, with some market orders among the others and
// without the mode of self-trade prevention that shrinks an order in silence.
template <class Book>
InboundCommand nextCommand(RandomRun& run, const Desk<Book>& v)
{
  InboundCommand command = run.next(v);
  if (NewOrder* o = std::get_if<NewOrder>(&command))
  {
    o->stp = o->stp == STPMode::Decrement ? STPMode::None : o->stp;
    if (o->tif == TimeInForce::IOC && run.chance(50))
    {
      o->type = OrderType::MARKET;
      o->price = Price{};
    }
  }
  return command;
}

TYPED_TEST(SnapshotHeld, TheAnswerIsWhatThePublishedEventsAddUpTo)
{
  constexpr uint64_t kSeeds = 100;
  constexpr uint64_t kAccounts = 5;
  // How many times a snapshot had an order that was wholly in holds.
  int wholeMakers = 0;
  int wholeTakers = 0;
  int wholeBoth = 0;
  int wholeInSeveral = 0;

  for (uint64_t seed = 1; seed <= kSeeds; ++seed)
  {
    const SymbolConfig config = RandomRun::config(seed);
    RandomRun run(seed);
    Desk<TypeParam> v(config);
    EventModel model(config);
    std::string history;
    for (int n = 0; n < RandomRun::kCommands; ++n)
    {
      const InboundCommand command = nextCommand(run, v);
      const Events events = v.sendAt(v.now + run.step(), command);
      history += "  " + std::to_string(v.now) + ": " + describe(command) + "\n" + describe(events);
      model.follow(command, v.now, events);

      const Loaded<TypeParam> loaded = n % 26 == 25
                                           ? load<TypeParam>(snapshotOf(v.engine).records, config)
                                           : Loaded<TypeParam>{};
      for (uint64_t account = 1; account <= kAccounts; ++account)
      {
        const Lines expected = model.linesOf(account);
        ASSERT_EQ(linesOf(v, account), expected)
            << "seed " << seed << ", account " << account << ", command " << n << "\n"
            << history;
        if (loaded.desk)
        {
          ASSERT_FALSE(loaded.refused) << "seed " << seed << ", command " << n;
          ASSERT_EQ(linesOf(*loaded.desk, account), expected)
              << "after a load, seed " << seed << ", account " << account << ", command " << n
              << "\n"
              << history;
        }
      }
      for (const auto& [id, o] : model.orders())
      {
        if (o.line.leaves.isZero() && !o.held.isZero())
        {
          wholeMakers += !o.asMaker.empty();
          wholeTakers += !o.asTaker.empty();
          wholeBoth += !o.asMaker.empty() && !o.asTaker.empty();
          wholeInSeveral += o.asMaker.size() + o.asTaker.size() > 1;
        }
      }
    }
  }
  EXPECT_GT(wholeMakers, 1000);
  EXPECT_GT(wholeTakers, 1000);
  EXPECT_GT(wholeBoth, 20);
  EXPECT_GT(wholeInSeveral, 300);
}

}  // namespace
