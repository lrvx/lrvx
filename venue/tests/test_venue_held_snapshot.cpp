/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A snapshot taken while last-look holds are open. An order that the holds have
 * the whole of is not on the book, but it is still an order: it has an owner, a
 * deadline, an OCO group and a self-trade mode, it counts towards the account's
 * limit and a mass cancel reaches it. A venue loaded from the snapshot has to
 * know all that, so each test drives the first venue and the loaded one with
 * the same commands and compares events, state hash and balances after each.
 */
#include "support/venue_desk.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t MAKER = 1;  // quotes with last look
constexpr uint64_t OWNER = 2;  // owns the order each test is about
constexpr uint64_t OTHER = 3;  // trades with them, and has no right to their orders

constexpr OrderId SUBJECT = 10;
constexpr OrderId SIBLING = 20;
constexpr OrderId QUOTE_A = 30;
constexpr OrderId QUOTE_B = 31;

constexpr uint64_t GROUP = 7;
constexpr int64_t DUE = 500;  // the subject's deadline, well before the holds' own

// How the holds came to have the subject.
enum class Way
{
  Maker,           // an aggressor took all of it
  AmendedTaker,    // it rested, and an amend made it cross
  NewTaker,        // it crossed as it came in, and has never rested
  RestTradedAway,  // a part was held, the part that rested was traded
  TwoMakers,       // an amend made it cross two makers
  BothSides,       // one part as an aggressor, the rest as a maker
  PartlyMaker,     // an aggressor took a part of it, the rest is on the book
  PartlyTaker,     // it crossed a smaller maker, the rest is on the book
};

struct Scene
{
  const char* name;
  Way way;
  bool whole;     // off the book
  bool open;      // the venue counts it as an open order of its owner
  bool canGroup;  // no fill on the way, so an OCO group is still there
  size_t holds;
};

constexpr Scene kScenes[] = {
    {"held as a maker", Way::Maker, true, true, true, 1},
    {"held as an aggressor after an amend", Way::AmendedTaker, true, true, true, 1},
    {"held as a new aggressor", Way::NewTaker, true, false, true, 1},
    {"held as an aggressor, the rest was traded", Way::RestTradedAway, true, true, false, 1},
    {"held against two makers", Way::TwoMakers, true, true, true, 2},
    {"held on both sides", Way::BothSides, true, true, true, 2},
    {"held as a maker, partly on the book", Way::PartlyMaker, false, true, true, 1},
    {"held as an aggressor, partly on the book", Way::PartlyTaker, false, true, true, 1},
};

struct Terms
{
  int64_t due{0};
  uint64_t group{0};
  STPMode stp{STPMode::None};
};

NewOrder with(NewOrder o, const Terms& t)
{
  if (t.due != 0)
  {
    o.tif = TimeInForce::GTD;
    o.expiryNs = SeqNanos::fromRaw(t.due);
  }
  o.ocoGroup = t.group;
  o.stp = t.stp;
  o.clientOrderId = 70 + o.id;
  return o;
}

// Opens the holds on the subject and checks that they are what the scene says.
// A sibling of the subject's group rests at 101 on the other side.
template <class Book>
void openHolds(Twins<Book>& v, const Scene& scene, const Terms& terms)
{
  if (terms.group != 0)
  {
    NewOrder sibling = limitOrder(SIBLING, OWNER, Side::SELL, 101, 1);
    sibling.ocoGroup = terms.group;
    v.send(sibling);
  }
  switch (scene.way)
  {
    case Way::Maker:
      v.send(with(lastLookOrder(SUBJECT, OWNER, Side::BUY, 100, 2), terms));
      v.send(iocOrder(40, OTHER, Side::SELL, 100, 2));
      break;
    case Way::AmendedTaker:
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 2));
      v.send(with(limitOrder(SUBJECT, OWNER, Side::BUY, 99, 2), terms));
      v.send(amendOf(SUBJECT, OWNER, 100, 2));
      break;
    case Way::NewTaker:
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 2));
      v.send(with(limitOrder(SUBJECT, OWNER, Side::BUY, 100, 2), terms));
      break;
    case Way::RestTradedAway:
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 1));
      v.send(with(limitOrder(SUBJECT, OWNER, Side::BUY, 100, 3), terms));
      v.send(iocOrder(40, OTHER, Side::SELL, 100, 2));
      break;
    case Way::TwoMakers:
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 1));
      v.send(lastLookOrder(QUOTE_B, MAKER, Side::SELL, 100, 1));
      v.send(with(limitOrder(SUBJECT, OWNER, Side::BUY, 99, 2), terms));
      v.send(amendOf(SUBJECT, OWNER, 100, 2));
      break;
    case Way::BothSides:
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 1));
      v.send(with(lastLookOrder(SUBJECT, OWNER, Side::BUY, 100, 2), terms));
      v.send(iocOrder(40, OTHER, Side::SELL, 100, 1));
      break;
    case Way::PartlyMaker:
      v.send(with(lastLookOrder(SUBJECT, OWNER, Side::BUY, 100, 3), terms));
      v.send(iocOrder(40, OTHER, Side::SELL, 100, 1));
      break;
    case Way::PartlyTaker:
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 1));
      v.send(with(limitOrder(SUBJECT, OWNER, Side::BUY, 100, 3), terms));
      break;
  }
  ASSERT_EQ(v.live.holdsOf(SUBJECT).size(), scene.holds);
  ASSERT_EQ(v.live.heldWhole(SUBJECT), scene.whole);
  ASSERT_EQ(terms.group != 0, v.live.rests(SIBLING));
  ASSERT_LT(v.live.now, DUE - 100);
}

template <class Book>
Events answerAll(Twins<Book>& v, bool accept)
{
  Events all;
  for (const engine::Held& h : v.live.holdsOf(SUBJECT))
  {
    const Events e = v.send(answerOf(h.id, accept, h.makerAccount));
    all.insert(all.end(), e.begin(), e.end());
  }
  return all;
}

template <class Book>
class HeldSnapshot : public ::testing::Test
{
};

using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(HeldSnapshot, Books);

// Runs the body for every scene the filter lets through, the holds open and the
// second venue loaded.
template <class Book>
void eachScene(const Terms& terms, const std::function<bool(const Scene&)>& wanted,
               const std::function<void(Twins<Book>&, const Scene&)>& body)
{
  for (const Scene& scene : kScenes)
  {
    if (!wanted(scene))
    {
      continue;
    }
    SCOPED_TRACE(scene.name);
    Twins<Book> v;
    Terms t = terms;
    t.group = scene.canGroup ? t.group : 0;
    openHolds(v, scene, t);
    if (::testing::Test::HasFatalFailure())
    {
      return;
    }
    const ::testing::AssertionResult same = v.split();
    EXPECT_TRUE(same);
    if (same)
    {
      body(v, scene);
    }
  }
}

bool anyScene(const Scene&) { return true; }
bool openOrders(const Scene& s) { return s.open; }
bool grouped(const Scene& s) { return s.canGroup; }

// ---- owner -------------------------------------------------------------------

TYPED_TEST(HeldSnapshot, AStrangerCannotCancelOrAmendAHeldOrder)
{
  eachScene<TypeParam>(
      Terms{DUE, GROUP, STPMode::CancelNewest}, openOrders,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        for (const InboundCommand& command :
             {cancelOf(SUBJECT, OTHER), amendOf(SUBJECT, OTHER, 98, 1)})
        {
          const auto refusals = of<CancelRejected>(v.send(command), SUBJECT);
          ASSERT_EQ(refusals.size(), 1u) << describe(command);
          EXPECT_EQ(refusals[0].reason, RejectReason::NotOrderOwner) << describe(command);
        }
        EXPECT_EQ(v.live.holdsOf(SUBJECT).size(), scene.holds);
      });
}

TYPED_TEST(HeldSnapshot, TheOwnerCancelsAHeldOrder)
{
  eachScene<TypeParam>(
      Terms{DUE, GROUP, STPMode::CancelNewest}, anyScene,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        const Events e = v.send(cancelOf(SUBJECT, OWNER));
        EXPECT_EQ(all<FillRejected>(e).size(), scene.holds);
        EXPECT_TRUE(canceledFor(e, SUBJECT, CancelReason::UserRequested)) << describe(e);
        EXPECT_FALSE(v.live.rests(SUBJECT));
        EXPECT_TRUE(v.live.holdsOf(SUBJECT).empty());
      });
}

TYPED_TEST(HeldSnapshot, TheOwnerAmendsAHeldOrder)
{
  eachScene<TypeParam>(
      Terms{DUE, GROUP, STPMode::CancelNewest}, openOrders,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        const Events e = v.send(amendOf(SUBJECT, OWNER, 98, 1));
        EXPECT_EQ(all<FillRejected>(e).size(), scene.holds);
        ASSERT_TRUE(v.live.rests(SUBJECT)) << describe(e);
        EXPECT_EQ(v.live.find(SUBJECT)->price, px(98));
        // The terms the amend did not name are still there.
        const Events due = v.sendAt(DUE, clockTick());
        EXPECT_TRUE(canceledFor(due, SUBJECT, CancelReason::Expired)) << describe(due);
      });
}

// ---- deadline ------------------------------------------------------------------

TYPED_TEST(HeldSnapshot, ADeadlineReachedDuringTheHoldCancelsTheOrder)
{
  eachScene<TypeParam>(
      Terms{DUE, 0, STPMode::None}, openOrders,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        EXPECT_TRUE(about(v.sendAt(DUE - 1, clockTick()), SUBJECT).empty());
        const Events e = v.sendAt(DUE, clockTick());
        EXPECT_EQ(all<FillRejected>(e).size(), scene.holds);
        EXPECT_TRUE(canceledFor(e, SUBJECT, CancelReason::Expired)) << describe(e);
        EXPECT_TRUE(v.live.holdsOf(SUBJECT).empty());
      });
}

TYPED_TEST(HeldSnapshot, ARefusedOrderStillExpiresOnTime)
{
  eachScene<TypeParam>(
      Terms{DUE, 0, STPMode::None}, anyScene,
      [](Twins<TypeParam>& v, const Scene&)
      {
        answerAll(v, false);
        ASSERT_TRUE(v.live.rests(SUBJECT));
        EXPECT_TRUE(about(v.sendAt(DUE - 1, clockTick()), SUBJECT).empty());
        const Events e = v.sendAt(DUE, clockTick());
        EXPECT_TRUE(canceledFor(e, SUBJECT, CancelReason::Expired)) << describe(e);
      });
}

TYPED_TEST(HeldSnapshot, ANewAggressorRefusedAfterItsDeadlineExpires)
{
  eachScene<TypeParam>(
      Terms{DUE, 0, STPMode::None}, [](const Scene& s)
      { return s.way == Way::NewTaker; },
      [](Twins<TypeParam>& v, const Scene&)
      {
        v.sendAt(DUE + 1, clockTick());
        answerAll(v, false);
        v.send(clockTick());
        EXPECT_FALSE(v.live.rests(SUBJECT));
        EXPECT_FALSE(v.loaded->rests(SUBJECT));
        EXPECT_TRUE(v.live.holdsOf(SUBJECT).empty());
      });
}

// ---- OCO group -----------------------------------------------------------------

TYPED_TEST(HeldSnapshot, AnAcceptedFillCancelsTheSiblings)
{
  eachScene<TypeParam>(
      Terms{0, GROUP, STPMode::None}, grouped,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        // One that was there before the load, and one that joins after it.
        constexpr OrderId LATE = 21;
        NewOrder late = limitOrder(LATE, OWNER, Side::BUY, 95, 1);
        late.ocoGroup = GROUP;
        v.send(late);
        ASSERT_TRUE(v.live.rests(LATE));
        const Events e = answerAll(v, true);
        EXPECT_EQ(all<Trade>(e).size(), scene.holds);
        EXPECT_TRUE(canceledFor(e, SIBLING, CancelReason::OcoTriggered)) << describe(e);
        EXPECT_TRUE(canceledFor(e, LATE, CancelReason::OcoTriggered)) << describe(e);
      });
}

TYPED_TEST(HeldSnapshot, AFilledSiblingCancelsTheHeldOrderOnce)
{
  eachScene<TypeParam>(
      Terms{0, GROUP, STPMode::None}, grouped,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        const std::vector<engine::Held> before = v.live.holdsOf(SUBJECT);
        const Events e = v.send(iocOrder(41, OTHER, Side::BUY, 101, 1));
        ASSERT_EQ(all<Trade>(e).size(), 1u) << describe(e);
        EXPECT_EQ(all<Trade>(e)[0].makerId, SIBLING);
        EXPECT_EQ(all<FillRejected>(e).size(), scene.holds);
        EXPECT_TRUE(canceledFor(e, SUBJECT, CancelReason::OcoTriggered)) << describe(e);
        EXPECT_TRUE(v.live.holdsOf(SUBJECT).empty());
        for (const engine::Held& h : before)
        {
          EXPECT_TRUE(about(v.send(answerOf(h.id, true, h.makerAccount)), SUBJECT).empty());
        }
      });
}

TYPED_TEST(HeldSnapshot, ARefusedOrderIsStillInItsGroup)
{
  eachScene<TypeParam>(
      Terms{0, GROUP, STPMode::None}, grouped,
      [](Twins<TypeParam>& v, const Scene&)
      {
        answerAll(v, false);
        v.send(massCancelOf(MAKER));
        ASSERT_TRUE(v.live.rests(SUBJECT));
        const Events e = v.send(iocOrder(41, OTHER, Side::BUY, 101, 1));
        EXPECT_TRUE(canceledFor(e, SUBJECT, CancelReason::OcoTriggered)) << describe(e);
      });
}

TYPED_TEST(HeldSnapshot, AnImmediateOrderHeldWholeIsStillInItsGroup)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept ? "accepted" : "a sibling is filled");
    Twins<TypeParam> v;
    NewOrder sibling = limitOrder(SIBLING, OWNER, Side::SELL, 101, 1);
    sibling.ocoGroup = GROUP;
    v.send(sibling);
    v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, 2));
    NewOrder subject = iocOrder(SUBJECT, OWNER, Side::BUY, 100, 2);
    subject.ocoGroup = GROUP;
    v.send(subject);
    ASSERT_TRUE(v.live.heldWhole(SUBJECT));
    ASSERT_TRUE(v.split());
    const Events e = accept ? answerAll(v, true)
                            : v.send(iocOrder(41, OTHER, Side::BUY, 101, 1));
    EXPECT_EQ(canceledFor(e, SIBLING, CancelReason::OcoTriggered), accept) << describe(e);
    EXPECT_EQ(all<FillRejected>(e).size(), accept ? 0u : 1u);
    EXPECT_TRUE(v.live.holdsOf(SUBJECT).empty());
  }
}

// ---- self-trade prevention -------------------------------------------------------

// An amend makes the order cross another order of its owner.
TYPED_TEST(HeldSnapshot, SelfTradePreventionWorksAfterTheOrderIsBack)
{
  constexpr OrderId OWN = 22;
  for (const STPMode mode : kStpModes)
  {
    SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)));
    eachScene<TypeParam>(
        Terms{0, 0, mode}, anyScene,
        [mode](Twins<TypeParam>& v, const Scene&)
        {
          answerAll(v, false);
          v.send(massCancelOf(MAKER));
          v.send(limitOrder(OWN, OWNER, Side::SELL, 102, 1));
          ASSERT_TRUE(v.live.rests(SUBJECT));
          ASSERT_TRUE(v.live.rests(OWN));
          const Events e = v.send(amendOf(SUBJECT, OWNER, 102, 1));
          EXPECT_TRUE(all<Trade>(e).empty()) << describe(e);
          const bool subjectGoes = mode != STPMode::CancelOldest;
          const bool ownGoes = mode != STPMode::CancelNewest;
          EXPECT_EQ(v.live.rests(SUBJECT), !subjectGoes) << describe(e);
          EXPECT_EQ(v.live.rests(OWN), !ownGoes) << describe(e);
        });
  }
}

TYPED_TEST(HeldSnapshot, SelfTradePreventionWorksInAnAuctionAfterTheOrderIsBack)
{
  constexpr OrderId OWN = 22;
  for (const STPMode mode : kStpModes)
  {
    SCOPED_TRACE("mode " + std::to_string(static_cast<int>(mode)));
    eachScene<TypeParam>(
        Terms{0, 0, mode}, anyScene,
        [](Twins<TypeParam>& v, const Scene&)
        {
          answerAll(v, false);
          v.send(massCancelOf(MAKER));
          v.send(adminOf(AdminAction::BeginPreOpen));
          v.send(limitOrder(OWN, OWNER, Side::SELL, 99, 1));
          ASSERT_TRUE(v.live.rests(SUBJECT));
          ASSERT_TRUE(v.live.rests(OWN));
          const Events e = v.send(adminOf(AdminAction::OpenContinuous));
          EXPECT_TRUE(all<Trade>(e).empty()) << describe(e);
          EXPECT_FALSE(v.live.rests(SUBJECT) && v.live.rests(OWN)) << describe(e);
        });
  }
}

// ---- limits and mass cancels -------------------------------------------------------

TYPED_TEST(HeldSnapshot, AHeldOrderCountsTowardsTheOpenOrderLimit)
{
  eachScene<TypeParam>(
      Terms{0, GROUP, STPMode::None}, openOrders,
      [](Twins<TypeParam>& v, const Scene& scene)
      {
        SetAccountRiskLimits limits;
        limits.symbol = kSymbol;
        limits.account = OWNER;
        limits.fields = AccountRiskMaxOpenOrders;
        limits.maxOpenOrders = scene.canGroup ? 2 : 1;  // the sibling is one
        v.send(limits);
        const auto refused = of<OrderRejected>(
            v.send(limitOrder(23, OWNER, Side::BUY, 95, 1)), 23);
        ASSERT_EQ(refused.size(), 1u);
        EXPECT_EQ(refused[0].reason, RejectReason::TooManyOpenOrders);
        v.send(cancelOf(SUBJECT, OWNER));
        v.send(limitOrder(24, OWNER, Side::BUY, 95, 1));
        EXPECT_TRUE(v.live.rests(24)) << "the place is free again";
        v.send(limitOrder(25, OWNER, Side::BUY, 95, 1));
        EXPECT_FALSE(v.live.rests(25));
      });
}

TYPED_TEST(HeldSnapshot, AMassCancelReachesAHeldOrder)
{
  struct Sweep
  {
    const char* name;
    InboundCommand command;
    CancelReason reason;
  };
  const Sweep sweeps[] = {
      {"mass cancel of the owner", massCancelOf(OWNER), CancelReason::UserRequested},
      {"halt and cancel all", adminOf(AdminAction::HaltAndCancelAll), CancelReason::VenueHalt},
  };
  for (const Sweep& sweep : sweeps)
  {
    SCOPED_TRACE(sweep.name);
    eachScene<TypeParam>(
        Terms{DUE, GROUP, STPMode::CancelNewest}, anyScene,
        [&sweep](Twins<TypeParam>& v, const Scene& scene)
        {
          const Events e = v.send(sweep.command);
          EXPECT_EQ(all<FillRejected>(e).size(), scene.holds);
          EXPECT_TRUE(canceledFor(e, SUBJECT, sweep.reason)) << describe(e);
          EXPECT_FALSE(v.live.rests(SUBJECT));
          EXPECT_TRUE(v.live.holdsOf(SUBJECT).empty());
          EXPECT_TRUE(about(v.sendAt(DUE, clockTick()), SUBJECT).empty());
        });
  }
}

// ---- the answers -----------------------------------------------------------------------

TYPED_TEST(HeldSnapshot, TheHoldEndsTheSameWayInBothVenues)
{
  enum class End
  {
    Accept,
    Refuse,
    Silence,
  };
  for (const End end : {End::Accept, End::Refuse, End::Silence})
  {
    SCOPED_TRACE(end == End::Accept ? "accept" : end == End::Refuse ? "refuse"
                                                                    : "silence");
    eachScene<TypeParam>(
        Terms{5000, GROUP, STPMode::CancelNewest}, anyScene,
        [end](Twins<TypeParam>& v, const Scene& scene)
        {
          const Events e = end == End::Silence ? v.sendAt(v.live.now + kHoldWindow, clockTick())
                                               : answerAll(v, end == End::Accept);
          EXPECT_EQ(all<Trade>(e).size(), end == End::Accept ? scene.holds : 0u);
          EXPECT_EQ(all<FillRejected>(e).size(), end == End::Accept ? 0u : scene.holds);
          EXPECT_EQ(v.live.rests(SUBJECT), end != End::Accept || !scene.whole);
          // Whatever is left is still the owner's, and leaves no money behind.
          v.send(cancelOf(SUBJECT, OTHER));
          v.send(amendOf(SUBJECT, OWNER, 99, 1));
          for (const uint64_t account : {MAKER, OWNER, OTHER})
          {
            v.send(massCancelOf(account));
          }
          for (Desk<TypeParam>* desk : {&v.live, v.loaded.get()})
          {
            EXPECT_EQ(desk->engine.restingOrderCount(), 0u);
            EXPECT_EQ(desk->reservedInAll(kQuote), 0);
            EXPECT_EQ(desk->reservedInAll(kBase), 0);
          }
        });
  }
}

// ---- the record itself -------------------------------------------------------------------

template <class Book>
std::vector<RestoreHeld> holdRecordsOf(const MatchingEngine<Book>& engine)
{
  std::vector<RestoreHeld> held;
  for (const auto& [ts, record] : snapshotOf(engine).records)
  {
    if (const RestoreHeld* h = std::get_if<RestoreHeld>(&record))
    {
      held.push_back(*h);
    }
  }
  return held;
}

// What is on the book has a record of its own; the hold's record speaks only for
// the orders that are not.
TYPED_TEST(HeldSnapshot, AHoldRecordNamesTheTermsOfAnOrderOffTheBook)
{
  for (const Way way : {Way::Maker, Way::AmendedTaker, Way::PartlyMaker, Way::PartlyTaker})
  {
    const Scene& scene = *std::find_if(std::begin(kScenes), std::end(kScenes),
                                       [way](const Scene& s)
                                       { return s.way == way; });
    SCOPED_TRACE(scene.name);
    Twins<TypeParam> v;
    openHolds(v, scene, Terms{DUE, GROUP, STPMode::CancelNewest});
    ASSERT_FALSE(this->HasFatalFailure());
    const std::vector<RestoreHeld> held = holdRecordsOf(v.live.engine);
    ASSERT_EQ(held.size(), 1u);
    const bool maker = held[0].maker == SUBJECT;
    EXPECT_EQ(maker, way == Way::Maker || way == Way::PartlyMaker);
    EXPECT_TRUE(maker ? held[0].makerTracked : held[0].takerTracked);
    EXPECT_EQ((maker ? held[0].makerDueNs : held[0].takerDueNs).raw(), scene.whole ? DUE : 0);
    EXPECT_EQ(maker ? held[0].makerOcoGroup : held[0].takerOcoGroup, scene.whole ? GROUP : 0);
  }
}

// An amend may give an order a new client id, on the book or off it.
TYPED_TEST(HeldSnapshot, AHoldRecordSaysWhichOrderWasRenamed)
{
  for (const Way way : {Way::Maker, Way::AmendedTaker, Way::PartlyMaker, Way::PartlyTaker})
  {
    for (const bool renamed : {false, true})
    {
      const bool maker = way == Way::Maker || way == Way::PartlyMaker;
      const bool whole = way == Way::Maker || way == Way::AmendedTaker;
      SCOPED_TRACE(std::string(maker ? "a maker" : "an aggressor") +
                   (whole ? " held whole" : " partly on the book") +
                   (renamed ? ", renamed" : ", not renamed"));
      Twins<TypeParam> v;
      const double quantity = whole ? 2 : 3;
      const double held = whole ? 2 : 1;
      InboundCommand amend = amendOf(SUBJECT, OWNER, 100, quantity);
      std::get<ModifyOrder>(amend).newClientOrderId = renamed ? 500 : 0;
      if (maker)
      {
        v.send(with(lastLookOrder(SUBJECT, OWNER, Side::BUY, 99, quantity), {}));
        v.send(amend);
        v.send(iocOrder(40, OTHER, Side::SELL, 100, held));
      }
      else
      {
        v.send(with(limitOrder(SUBJECT, OWNER, Side::BUY, 99, quantity), {}));
        v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, held));
        v.send(amend);
      }
      ASSERT_EQ(v.live.holdsOf(SUBJECT).size(), 1u);
      ASSERT_EQ(v.live.heldWhole(SUBJECT), whole);

      const std::vector<RestoreHeld> records = holdRecordsOf(v.live.engine);
      ASSERT_EQ(records.size(), 1u);
      EXPECT_EQ(static_cast<bool>(maker ? records[0].makerRenamed : records[0].takerRenamed),
                renamed);
      EXPECT_FALSE(maker ? records[0].takerRenamed : records[0].makerRenamed)
          << "the other order of the hold";
      EXPECT_TRUE(v.split());
    }
  }
}

TYPED_TEST(HeldSnapshot, AHoldRecordSaysWhichConnectionAnOrderBelongsTo)
{
  constexpr uint32_t CONNECTION = 5;
  for (const Way way : {Way::Maker, Way::AmendedTaker, Way::PartlyMaker, Way::PartlyTaker})
  {
    const bool maker = way == Way::Maker || way == Way::PartlyMaker;
    const bool whole = way == Way::Maker || way == Way::AmendedTaker;
    SCOPED_TRACE(std::string(maker ? "a maker" : "an aggressor") +
                 (whole ? " held whole" : " partly on the book"));
    Twins<TypeParam> v;
    const double quantity = whole ? 2 : 3;
    const double held = whole ? 2 : 1;
    NewOrder subject = maker ? lastLookOrder(SUBJECT, OWNER, Side::BUY, 100, quantity)
                             : limitOrder(SUBJECT, OWNER, Side::BUY, 99, quantity);
    subject.session = CONNECTION;
    v.send(subject);
    if (maker)
    {
      v.send(iocOrder(40, OTHER, Side::SELL, 100, held));
    }
    else
    {
      v.send(lastLookOrder(QUOTE_A, MAKER, Side::SELL, 100, held));
      v.send(amendOf(SUBJECT, OWNER, 100, quantity));
    }
    ASSERT_EQ(v.live.holdsOf(SUBJECT).size(), 1u);
    ASSERT_EQ(v.live.heldWhole(SUBJECT), whole);

    const std::vector<RestoreHeld> records = holdRecordsOf(v.live.engine);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(maker ? records[0].makerSession : records[0].takerSession, CONNECTION);
    EXPECT_EQ(maker ? records[0].takerSession : records[0].makerSession, 0u)
        << "the other order of the hold";
    EXPECT_TRUE(v.split());
  }
}

TYPED_TEST(HeldSnapshot, ASnapshotWithAChangedHoldRecordIsRefused)
{
  struct Change
  {
    const char* name;
    void (*apply)(RestoreHeld&);
    bool (*possible)(const RestoreHeld&);
  };
  constexpr auto always = [](const RestoreHeld&)
  { return true; };
  const Change changes[] = {
      {"the taker is tracked or not", [](RestoreHeld& r)
       { r.takerTracked = !r.takerTracked; },
       always},
      {"another deadline of the maker", [](RestoreHeld& r)
       { r.makerDueNs = SeqNanos::fromRaw(r.makerDueNs.raw() + 1); },
       always},
      {"another deadline of the taker", [](RestoreHeld& r)
       { r.takerDueNs = SeqNanos::fromRaw(r.takerDueNs.raw() + 1); },
       always},
      {"another group of the maker", [](RestoreHeld& r)
       { r.makerOcoGroup += 1; },
       always},
      {"another group of the taker", [](RestoreHeld& r)
       { r.takerOcoGroup += 1; },
       always},
      {"no deadline of the maker", [](RestoreHeld& r)
       { r.makerDueNs = SeqNanos{}; },
       [](const RestoreHeld& r)
       { return r.makerDueNs.raw() != 0; }},
      {"no deadline of the taker", [](RestoreHeld& r)
       { r.takerDueNs = SeqNanos{}; },
       [](const RestoreHeld& r)
       { return r.takerDueNs.raw() != 0; }},
      {"no group of the maker", [](RestoreHeld& r)
       { r.makerOcoGroup = 0; },
       [](const RestoreHeld& r)
       { return r.makerOcoGroup != 0; }},
      {"no group of the taker", [](RestoreHeld& r)
       { r.takerOcoGroup = 0; },
       [](const RestoreHeld& r)
       { return r.takerOcoGroup != 0; }},
  };
  std::map<std::string, int> tried;
  // Without terms the changed field is the only one of the record that is set.
  for (const Terms& terms : {Terms{DUE, GROUP, STPMode::CancelNewest}, Terms{}})
  {
    for (const Scene& scene : kScenes)
    {
      SCOPED_TRACE(std::string(scene.name) + (terms.due != 0 ? "" : ", no terms"));
      Twins<TypeParam> v;
      openHolds(v, scene, Terms{terms.due, scene.canGroup ? terms.group : 0, terms.stp});
      ASSERT_FALSE(this->HasFatalFailure());
      const Records records = snapshotOf(v.live.engine).records;
      ASSERT_FALSE(load<TypeParam>(records).refused) << "the snapshot as it was written";
      for (size_t i = 0; i < records.size(); ++i)
      {
        const RestoreHeld* held = std::get_if<RestoreHeld>(&records[i].second);
        if (held == nullptr)
        {
          continue;
        }
        for (const Change& change : changes)
        {
          if (!change.possible(*held))
          {
            continue;
          }
          Records changed = records;
          change.apply(std::get<RestoreHeld>(changed[i].second));
          ++tried[change.name];
          EXPECT_TRUE(load<TypeParam>(changed).refused)
              << change.name << ", hold " << held->heldId;
        }
      }
    }
  }
  for (const Change& change : changes)
  {
    EXPECT_GT(tried[change.name], 0) << change.name << " was never there to change";
  }
}

TYPED_TEST(HeldSnapshot, EveryWriterGivesTheSameBytes)
{
  for (const Scene& scene : kScenes)
  {
    SCOPED_TRACE(scene.name);
    Twins<TypeParam> v;
    openHolds(v, scene, Terms{DUE, scene.canGroup ? GROUP : 0, STPMode::CancelNewest});
    ASSERT_FALSE(this->HasFatalFailure());
    const std::string bytes = snapshotOf(v.live.engine).bytes;
    ASSERT_FALSE(bytes.empty());
    const auto clone = v.live.engine.cloneForSnapshot(emptyBook<TypeParam>());
    EXPECT_TRUE(snapshotOf(*clone.engine).bytes == bytes) << "a clone of the venue";
    ASSERT_TRUE(v.split());
    EXPECT_TRUE(snapshotOf(v.loaded->engine).bytes == bytes) << "the venue that was loaded";
  }
}

// ---- random commands ------------------------------------------------------------------------

// What the holds had at the moment of the snapshot, and what became of it, over
// all the seeds: without these the comparison could pass on empty venues.
struct Coverage
{
  std::map<std::string, int> seen;

  template <class Book>
  std::set<OrderId> noteSnapshot(const Desk<Book>& desk, const RandomRun& run)
  {
    std::set<OrderId> whole;
    desk.engine.forEachHold(
        [&](const engine::Held& h)
        {
          for (const OrderId id : {h.maker, h.taker})
          {
            if (desk.rests(id))
            {
              ++seen["partly on the book"];
              continue;
            }
            if (!whole.insert(id).second)
            {
              ++seen["held whole by several holds"];
              continue;
            }
            const NewOrder& o = run.orders.at(id);
            const std::string kind = id == h.maker              ? "maker"
                                     : run.amended.contains(id) ? "amended aggressor"
                                                                : "new aggressor";
            ++seen[kind];
            seen[kind + " with a deadline"] += o.tif == TimeInForce::GTD ? 1 : 0;
            seen[kind + " in a group"] += o.ocoGroup != 0 ? 1 : 0;
            seen[kind + " with a self-trade mode"] += o.stp != STPMode::None ? 1 : 0;
            seen["pegged"] += o.peg != PegRef::None ? 1 : 0;
          }
        });
    return whole;
  }

  void noteOutcome(const Events& events, const std::set<OrderId>& whole)
  {
    for (const OrderCanceled& e : all<OrderCanceled>(events))
    {
      if (whole.contains(e.id))
      {
        seen["then expired"] += e.reason == CancelReason::Expired ? 1 : 0;
        seen["then canceled by its group"] += e.reason == CancelReason::OcoTriggered ? 1 : 0;
        seen["then canceled by its owner"] += e.reason == CancelReason::UserRequested ? 1 : 0;
        seen["then stopped by self-trade prevention"] +=
            e.reason == CancelReason::SelfTradePrevention ? 1 : 0;
      }
    }
    for (const Trade& e : all<Trade>(events))
    {
      seen["then traded"] += whole.contains(e.makerId) || whole.contains(e.takerId) ? 1 : 0;
    }
    for (const FillRejected& e : all<FillRejected>(events))
    {
      seen["then refused"] += whole.contains(e.makerId) || whole.contains(e.takerId) ? 1 : 0;
    }
  }
};

TYPED_TEST(HeldSnapshot, RandomCommandsDoTheSameInBothVenues)
{
  constexpr uint64_t kSeeds = 400;
  Coverage coverage;
  int withHolds = 0;
  for (uint64_t seed = 1; seed <= kSeeds; ++seed)
  {
    RandomRun run(seed);
    Twins<TypeParam> v(RandomRun::config(seed));
    // The first moment from this command on when some order is held whole.
    const int earliest = 15 + run.pick(50);
    std::set<OrderId> whole;
    std::string last;
    for (int i = 0; i < RandomRun::kCommands; ++i)
    {
      const InboundCommand command = run.next(v.live);
      last = describe(command);
      SCOPED_TRACE("seed " + std::to_string(seed) + ", command " + std::to_string(i));
      const Events e = v.sendAt(v.live.now + run.step(), command);
      if (this->HasFailure())
      {
        return;
      }
      for (const OrderModified& m : all<OrderModified>(e))
      {
        const ModifyOrder* amend = std::get_if<ModifyOrder>(&command);
        if (amend != nullptr && amend->id == m.id)
        {
          run.amended.insert(m.id);
        }
      }
      if (v.loaded)
      {
        coverage.noteOutcome(e, whole);
        continue;
      }
      bool anyWhole = false;
      v.live.engine.forEachHold(
          [&](const engine::Held& h)
          { anyWhole = anyWhole || !v.live.rests(h.maker) || !v.live.rests(h.taker); });
      if (i < earliest || (!anyWhole && i < RandomRun::kCommands - 30))
      {
        continue;
      }
      ASSERT_TRUE(v.split());
      whole = coverage.noteSnapshot(v.live, run);
      withHolds += v.live.engine.openHolds() > 0 ? 1 : 0;
      const std::string bytes = snapshotOf(v.live.engine).bytes;
      const auto clone = v.live.engine.cloneForSnapshot(emptyBook<TypeParam>());
      ASSERT_TRUE(snapshotOf(*clone.engine).bytes == bytes) << "a clone of the venue";
      ASSERT_TRUE(snapshotOf(v.loaded->engine).bytes == bytes) << "the venue that was loaded";
    }
    SCOPED_TRACE("seed " + std::to_string(seed) + ", at the end");
    ASSERT_NE(v.loaded, nullptr);
    ASSERT_TRUE(snapshotOf(v.loaded->engine).bytes == snapshotOf(v.live.engine).bytes);
    v.send(adminOf(AdminAction::HaltAndCancelAll));
    ASSERT_FALSE(this->HasFailure());
    ASSERT_EQ(v.live.engine.openHolds(), 0u);
  }
  EXPECT_GT(withHolds, static_cast<int>(kSeeds * 9 / 10));
  for (const char* what :
       {"partly on the book", "held whole by several holds", "pegged", "maker",
        "maker with a deadline", "maker in a group", "maker with a self-trade mode",
        "amended aggressor", "amended aggressor with a deadline", "amended aggressor in a group",
        "amended aggressor with a self-trade mode", "new aggressor",
        "new aggressor with a deadline", "new aggressor in a group",
        "new aggressor with a self-trade mode", "then expired", "then canceled by its group",
        "then canceled by its owner", "then stopped by self-trade prevention", "then traded",
        "then refused"})
  {
    EXPECT_GE(coverage.seen[what], 5) << what;
  }
}

}  // namespace
