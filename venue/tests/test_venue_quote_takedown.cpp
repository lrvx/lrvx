/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A maker can always take its quotes down, whatever the instrument is doing,
// and can put them up only where an order could be placed. A quote for another
// instrument gets an answer.

#include "lrvx-venue/event_hash.h"
#include "support/engine_desk.h"
#include "support/ladder_quotes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t MAKER = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t TAKER = 9;

constexpr OrderId BID = 10;
constexpr OrderId ASK = 11;
constexpr OrderId BIDS = 100;
constexpr OrderId ASKS = 200;

constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;

using Ids = std::vector<OrderId>;

template <class Book>
class VenueQuoteTakedown : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueQuoteTakedown, DeskBooks);

Quote quote(double bidQty, double askQty)
{
  return quoteOf(BID, ASK, 99, bidQty, 101, askQty, MAKER, 0);
}

QuoteLadder ladder(const std::vector<Rung>& rungs)
{
  return ladderOf(BIDS, ASKS, rungs, MAKER, 0);
}

const std::vector<Rung> kThreeLevels{{99, 1, 101, 2}, {98, 3, 102, 4}, {97, 5, 103, 6}};

SetAdmissionProfile forbid(uint32_t what)
{
  SetAdmissionProfile p;
  p.symbol = kDeskSymbol;
  p.account = MAKER;
  p.profile.deny = what;
  return p;
}

// ---- taking down ------------------------------------------------------------

TYPED_TEST(VenueQuoteTakedown, AQuoteWithoutQuantityTakesTheStandingOneDownInAnyState)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    SCOPED_TRACE(state);
    Desk<TypeParam> d(nervousDeskConfig());
    d.trade(100);
    d.send(quote(5, 6));
    enter(d);
    EXPECT_EQ(d.send(quote(0, 0)), (Lines{canceled(BID, MAKER, 5), canceled(ASK, MAKER, 6)}));
    EXPECT_FALSE(d.isAlive(BID));
    EXPECT_FALSE(d.isAlive(ASK));
  }
}

// The prices of a quote that places nothing mean nothing.
TYPED_TEST(VenueQuoteTakedown, ThePricesOfAQuoteWithoutQuantityAreNotLookedAt)
{
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.admin(AdminAction::Halt);
  EXPECT_EQ(d.send(quoteOf(BID, ASK, 0, 0, 1000.005, 0, MAKER, 0)),
            (Lines{canceled(BID, MAKER, 5), canceled(ASK, MAKER, 6)}));
}

TYPED_TEST(VenueQuoteTakedown, ItReportsWhatWasLeftAndWhatWasFilled)
{
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.send(limitOrder(1, SELL, 99, 5, TAKER, 0));
  d.send(limitOrder(2, BUY, 101, 2, TAKER, 0));
  d.admin(AdminAction::Halt);
  EXPECT_EQ(d.send(quote(0, 0)), Lines{canceled(ASK, MAKER, 4, 2)});
}

TYPED_TEST(VenueQuoteTakedown, ItFreesTheMoneyBehindTheQuote)
{
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.admin(AdminAction::CloseSession);
  ASSERT_GT(d.reserved(), 0);
  d.send(quote(0, 0));
  EXPECT_EQ(d.reserved(), 0);
}

TYPED_TEST(VenueQuoteTakedown, ItTakesNothingElseOfTheMaker)
{
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.send(quoteOf(20, 21, 98, 5, 102, 5, MAKER, 0));
  d.send(limitOrder(1, SELL, 103, 5, MAKER, 0));
  d.admin(AdminAction::Halt);
  d.send(quote(0, 0));
  EXPECT_EQ(d.alive(), (Ids{1, 20, 21}));
}

// Delisting has emptied the book already.
TYPED_TEST(VenueQuoteTakedown, WhereNothingStandsNothingIsSaid)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    SCOPED_TRACE(state);
    Desk<TypeParam> d(nervousDeskConfig());
    d.trade(100);
    d.send(limitOrder(1, SELL, 101, 5, OTHER, 0));
    enter(d);
    d.send(quote(0, 0));
    EXPECT_TRUE(d.events().empty());
    d.send(ladder({}));
    EXPECT_TRUE(d.events().empty());
    EXPECT_TRUE(d.isAlive(1));
  }
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.admin(AdminAction::Delist);
  ASSERT_EQ(d.alive(), Ids{});
  d.send(quote(0, 0));
  EXPECT_TRUE(d.events().empty());
  d.send(ladder({}));
  EXPECT_TRUE(d.events().empty());
}

TYPED_TEST(VenueQuoteTakedown, AFillThatWaitsForTheMakerIsCalledOffFirst)
{
  for (const AdminAction stop : {AdminAction::Halt, AdminAction::CloseSession})
  {
    SCOPED_TRACE(stop == AdminAction::Halt ? "halted" : "closed");
    Desk<TypeParam> d;
    Quote q = quote(5, 6);
    q.lastLook = true;
    d.send(q);
    d.send(limitOrder(1, BUY, 101, 6, TAKER, 0));
    d.admin(stop);
    ASSERT_EQ(d.holds(), 1u);
    EXPECT_EQ(d.send(quote(0, 0)),
              (Lines{changed(ASK, MAKER, 6, 101), accepted(1, TAKER, 6, 101),
                     calledOff(ASK, 1, 6), canceled(BID, MAKER, 5), canceled(ASK, MAKER, 6)}));
    EXPECT_EQ(d.holds(), 0u);
    EXPECT_EQ(d.alive(), Ids{1});
  }
}

TYPED_TEST(VenueQuoteTakedown, TheSameIdsCanBeQuotedAgainOnceTheInstrumentTrades)
{
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.admin(AdminAction::Halt);
  d.send(quote(0, 0));
  d.admin(AdminAction::Resume);
  EXPECT_EQ(d.send(quote(7, 8)), (Lines{accepted(BID, MAKER, 7, 99), accepted(ASK, MAKER, 8, 101)}));
}

TYPED_TEST(VenueQuoteTakedown, AReplayTakesTheQuoteDownToo)
{
  Desk<TypeParam> d;
  d.send(quote(5, 6));
  d.send(ladder(kThreeLevels));
  d.admin(AdminAction::Halt);
  d.send(quote(0, 0));
  d.send(ladder({}));
  const auto again = d.replayed();
  EXPECT_EQ(again->alive(), Ids{});
  EXPECT_EQ(again->engine.stateHash(), d.engine.stateHash());
}

TYPED_TEST(VenueQuoteTakedown, AnotherAccountsQuoteStaysInAnyState)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    SCOPED_TRACE(state);
    Desk<TypeParam> d(nervousDeskConfig());
    d.trade(100);
    d.send(quote(5, 6));
    enter(d);
    EXPECT_EQ(d.send(quoteOf(BID, ASK, 0, 0, 0, 0, OTHER, 0)),
              Lines{refused(BID, OTHER, RejectReason::NotOrderOwner)});
    EXPECT_TRUE(d.isAlive(BID));
    EXPECT_TRUE(d.isAlive(ASK));
  }
}

// ---- putting up -------------------------------------------------------------

TYPED_TEST(VenueQuoteTakedown, AQuoteWithAnyQuantityIsRefusedWholeWhereNoOrderIsTaken)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    if (refusal == RejectReason::None)
    {
      continue;
    }
    for (const Quote& q : {quote(7, 8), quote(7, 0), quote(0, 8)})
    {
      SCOPED_TRACE(state + ", " + text(q.bidQty.toDouble()) + " to buy and " +
                   text(q.askQty.toDouble()) + " to sell");
      Desk<TypeParam> d(nervousDeskConfig());
      d.trade(100);
      d.send(quote(5, 6));
      enter(d);
      const uint64_t before = d.engine.stateHash();
      EXPECT_EQ(d.send(q), Lines{refused(BID, MAKER, refusal)});
      EXPECT_TRUE(d.isAlive(BID));
      EXPECT_TRUE(d.isAlive(ASK));
      EXPECT_EQ(d.engine.stateHash(), before);
    }
  }
}

TYPED_TEST(VenueQuoteTakedown, AQuoteWithAnyQuantityIsRefusedOnADelistedInstrument)
{
  Desk<TypeParam> d;
  d.admin(AdminAction::Delist);
  for (const Quote& q : {quote(7, 8), quote(7, 0), quote(0, 8)})
  {
    EXPECT_EQ(d.send(q), Lines{refused(BID, MAKER, RejectReason::InstrumentDelisted)});
  }
  EXPECT_EQ(d.alive(), Ids{});
}

// The position limit alone would turn these legs down and leave the maker
// without its standing quote. That no order is taken comes first.
TYPED_TEST(VenueQuoteTakedown, AQuotePastThePositionLimitIsRefusedForTheStateOfTheInstrument)
{
  SymbolConfig config = perpDeskConfig();
  config.maxPositionQty = qty(10);
  const std::vector<std::pair<AdminAction, RejectReason>> states{
      {AdminAction::Halt, RejectReason::Halted},
      {AdminAction::CloseSession, RejectReason::MarketClosed}};
  for (const auto& [stop, refusal] : states)
  {
    for (const Quote& q : {quote(20, 30), quote(20, 0), quote(0, 30)})
    {
      SCOPED_TRACE(std::string(toString(refusal)) + ", " + text(q.bidQty.toDouble()) +
                   " to buy and " + text(q.askQty.toDouble()) + " to sell");
      Desk<TypeParam> d(config);
      d.send(quote(5, 6));
      d.admin(stop);
      const uint64_t before = d.engine.stateHash();
      EXPECT_EQ(d.send(q), Lines{refused(BID, MAKER, refusal)});
      EXPECT_TRUE(d.isAlive(BID));
      EXPECT_TRUE(d.isAlive(ASK));
      EXPECT_EQ(d.engine.stateHash(), before);
    }
  }
}

// ---- ladders ----------------------------------------------------------------

TYPED_TEST(VenueQuoteTakedown, ALadderWithoutQuantityTakesEveryLevelDownInAnyState)
{
  const Lines everything{canceled(100, MAKER, 1), canceled(200, MAKER, 2),
                         canceled(101, MAKER, 3), canceled(201, MAKER, 4),
                         canceled(102, MAKER, 5), canceled(202, MAKER, 6)};
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    for (const QuoteLadder& l : {ladder({}), ladder({{99, 0, 101, 0}, {98, 0, 102, 0}})})
    {
      SCOPED_TRACE(state + ", " + std::to_string(l.levels) + " levels without quantity");
      Desk<TypeParam> d(nervousDeskConfig());
      d.trade(100);
      d.send(ladder(kThreeLevels));
      enter(d);
      EXPECT_EQ(d.send(l), everything);
      for (const OrderId id : {100, 101, 102, 200, 201, 202})
      {
        EXPECT_FALSE(d.isAlive(id)) << id;
      }
    }
  }
}

TYPED_TEST(VenueQuoteTakedown, EveryLevelOfALadderIsTakenDownOrRefusedByItself)
{
  Desk<TypeParam> d;
  d.send(ladder({{99, 1, 101, 2}, {98, 3, 102, 4}, {97, 5, 103, 6}, {96, 7, 104, 8}}));
  d.admin(AdminAction::Halt);
  EXPECT_EQ(d.send(ladder({{99, 0, 101, 0}, {98, 1, 102, 1}, {97, 0, 103, 1}})),
            (Lines{canceled(100, MAKER, 1), canceled(200, MAKER, 2),
                   refused(101, MAKER, RejectReason::Halted),
                   refused(102, MAKER, RejectReason::Halted),
                   canceled(103, MAKER, 7), canceled(203, MAKER, 8)}));
  EXPECT_EQ(d.alive(), (Ids{101, 102, 201, 202}));
}

std::vector<uint64_t> digests(const std::vector<OutboundEvent>& events)
{
  std::vector<uint64_t> out;
  for (const OutboundEvent& e : events)
  {
    out.push_back(hashEvent(1469598103934665603ULL, e));
  }
  return out;
}

// Every field of every event, in order, and the state that is left.
TYPED_TEST(VenueQuoteTakedown, ALadderIsItsQuotesOneAfterAnotherInAnyState)
{
  const std::vector<std::vector<Rung>> ladders{
      {},
      {{99, 0, 101, 0}, {98, 0, 102, 0}, {97, 0, 103, 0}},
      kThreeLevels,
      {{99.5, 2, 100.5, 2}},
      {{99, 0, 101, 0}, {98, 1, 102, 1}},
      {{99, 1, 101, 0}, {98, 0, 102, 0}, {97, 0, 103, 1}},
      {{99, 1, 101, 1}, {98, 1, 102, 1}, {97, 1, 103, 1}, {96, 0, 104, 1}, {95, 1, 105, 1}, {94, 0, 106, 0}, {93, 1, 107, 1}, {92, 1, 108, 0}}};
  auto states = deskStates<TypeParam>();
  states.push_back({"delisted", RejectReason::InstrumentDelisted, [](Desk<TypeParam>& d)
                    { d.admin(AdminAction::Delist); }});
  states.push_back({"halted, and the maker may not quote", RejectReason::Halted,
                    [](Desk<TypeParam>& d)
                    {
                      d.admin(AdminAction::Halt);
                      d.send(forbid(AdmissionDeny::DenyQuote));
                    }});
  for (const auto& [state, refusal, enter] : states)
  {
    for (size_t i = 0; i < ladders.size(); ++i)
    {
      SCOPED_TRACE(state + ", ladder " + std::to_string(i));
      Desk<TypeParam> one(nervousDeskConfig()), many(nervousDeskConfig());
      for (Desk<TypeParam>* d : {&one, &many})
      {
        d->trade(100);
        QuoteLadder first = ladder(kThreeLevels);
        first.lastLook = true;
        d->send(first);
        d->send(limitOrder(1, BUY, 101, 1, TAKER, 0));
        enter(*d);
      }
      const QuoteLadder next = ladder(ladders[i]);
      one.send(next);
      std::vector<OutboundEvent> events;
      for (const Quote& q : asQuotes(next))
      {
        many.send(q);
        events.insert(events.end(), many.events().begin(), many.events().end());
      }
      EXPECT_EQ(digests(one.events()), digests(events));
      EXPECT_EQ(one.engine.stateHash(), many.engine.stateHash());
      EXPECT_EQ(one.alive(), many.alive());
    }
  }
}

// ---- a maker that may not quote ---------------------------------------------

TYPED_TEST(VenueQuoteTakedown, AMakerThatMayNotQuoteDoesNotTakeDownEither)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    SCOPED_TRACE(state);
    Desk<TypeParam> d(nervousDeskConfig());
    d.trade(100);
    d.send(quote(5, 6));
    enter(d);
    d.send(forbid(AdmissionDeny::DenyQuote));
    EXPECT_EQ(d.send(quote(0, 0)),
              Lines{refused(BID, MAKER, RejectReason::QuoteNotPermitted)});
    EXPECT_TRUE(d.isAlive(BID));
    EXPECT_TRUE(d.isAlive(ASK));
  }
}

// ---- another instrument -----------------------------------------------------

void expectUnknownSymbol(const std::vector<OutboundEvent>& events, OrderId id, SymbolId symbol,
                         uint64_t name)
{
  ASSERT_EQ(events.size(), 1u);
  const auto* r = std::get_if<OrderRejected>(&events[0]);
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->id, id);
  EXPECT_EQ(r->symbol, symbol);
  EXPECT_EQ(r->reason, RejectReason::UnknownSymbol);
  EXPECT_EQ(r->account, MAKER);
  EXPECT_EQ(r->clientOrderId, name);
}

TYPED_TEST(VenueQuoteTakedown, AQuoteForAnotherInstrumentIsAnsweredInAnyState)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    for (const SymbolId symbol : {kDeskSymbol + 1, SymbolId{0}})
    {
      for (Quote q : {quote(7, 8), quote(7, 0), quote(0, 0)})
      {
        SCOPED_TRACE(state + ", instrument " + std::to_string(symbol) + ", " +
                     text(q.bidQty.toDouble()) + " to buy");
        Desk<TypeParam> d(nervousDeskConfig());
        d.trade(100);
        d.send(quote(5, 6));
        enter(d);
        const uint64_t before = d.engine.stateHash();
        q.symbol = symbol;
        q.clientOrderId = 500;
        d.send(q);
        expectUnknownSymbol(d.events(), BID, symbol, 500);
        EXPECT_EQ(d.engine.stateHash(), before);
      }
    }
  }
}

TYPED_TEST(VenueQuoteTakedown, ALadderForAnotherInstrumentIsAnsweredOnce)
{
  for (const auto& [state, refusal, enter] : deskStates<TypeParam>())
  {
    for (const SymbolId symbol : {kDeskSymbol + 1, SymbolId{0}})
    {
      for (QuoteLadder l : {ladder(kThreeLevels), ladder({})})
      {
        SCOPED_TRACE(state + ", instrument " + std::to_string(symbol) + ", " +
                     std::to_string(l.levels) + " levels");
        Desk<TypeParam> d(nervousDeskConfig());
        d.trade(100);
        d.send(ladder(kThreeLevels));
        enter(d);
        const uint64_t before = d.engine.stateHash();
        l.symbol = symbol;
        l.clientOrderId = 500;
        d.send(l);
        expectUnknownSymbol(d.events(), BIDS, symbol, 500);
        EXPECT_EQ(d.engine.stateHash(), before);
      }
    }
  }
}

TYPED_TEST(VenueQuoteTakedown, ANameRefusedForAnotherInstrumentCanBeUsedHere)
{
  SymbolConfig unique = deskConfig();
  unique.clOrdIdWindowNs = 1'000'000'000'000;
  {
    SCOPED_TRACE("a quote");
    Desk<TypeParam> d(unique);
    Quote q = quote(5, 6);
    q.clientOrderId = 500;
    q.symbol = kDeskSymbol + 1;
    d.send(q);
    q.symbol = kDeskSymbol;
    EXPECT_EQ(d.send(q), (Lines{accepted(BID, MAKER, 5, 99), accepted(ASK, MAKER, 6, 101)}));
    // Now it is taken.
    EXPECT_EQ(d.send(q), Lines{refused(BID, MAKER, RejectReason::DuplicateClientOrderId)});
  }
  {
    SCOPED_TRACE("a ladder");
    Desk<TypeParam> d(unique);
    QuoteLadder l = ladder({{99, 5, 101, 6}});
    l.clientOrderId = 500;
    l.symbol = kDeskSymbol + 1;
    d.send(l);
    l.symbol = kDeskSymbol;
    EXPECT_EQ(d.send(l), (Lines{accepted(BIDS, MAKER, 5, 99), accepted(ASKS, MAKER, 6, 101)}));
    EXPECT_EQ(d.send(l), Lines{refused(BIDS, MAKER, RejectReason::DuplicateClientOrderId)});
  }
}

}  // namespace
