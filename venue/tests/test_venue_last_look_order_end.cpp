/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An order held against more than once, and a book that does not take back what a
 * refused hold returns. The venue cancels the order and tells its owner. The other
 * holds stay open: one that is accepted is a trade, and what a refused one returns
 * is canceled too, so an order reported gone never appears on the book again.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t OWNER = 1;
constexpr uint64_t OTHER = 2;
constexpr uint64_t STRANGER = 3;
constexpr OrderId ORDER = 10;
constexpr int32_t ROOM = 3;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

NewOrder limit(OrderId id, Side side, double price, double quantity, uint64_t account)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account;
  return o;
}

// A book that takes nothing while it is told not to.
template <class Base>
struct Refusing : Base
{
  using Base::Base;
  std::shared_ptr<bool> refuses = std::make_shared<bool>(false);

  [[nodiscard]] BookAddResult addResting(Side side, const RestingOrder& o)
  {
    return *refuses ? BookAddResult::PoolExhausted : Base::addResting(side, o);
  }
};

template <class Book>
Book makeBook(int32_t room)
{
  if constexpr (std::is_base_of_v<LadderBook, Book>)
  {
    return Book{LadderBook::Config{0, px(0.01).raw(), 16000, room}};
  }
  else
  {
    return Book{};
  }
}

template <class Book>
struct Venue
{
  std::vector<OutboundEvent> ev;
  Ledger ledger;
  MatchingEngine<Book> eng;

  // `room` is how many orders the ladder book has place for.
  explicit Venue(int32_t room = ROOM)
      : eng(config(), [this](const OutboundEvent& e)
            { ev.push_back(e); }, makeBook<Book>(room))
  {
    for (uint64_t a = OWNER; a <= STRANGER; ++a)
    {
      ledger.deposit(a, QUOTE, amountOf(Volume::fromDouble(1e6)));
    }
    eng.setLedger(&ledger, 999);
  }

  static SymbolConfig config()
  {
    SymbolConfig c;
    c.id = SYM;
    c.tickSize = px(0.01);
    c.quoteAsset = QUOTE;
    c.linearPerp = true;
    c.initialMarginBps = 1000;
    c.lastLookWindowNs = DurationNs{1'000'000'000};
    return c;
  }

  void answer(uint64_t heldId, bool accept, uint64_t maker = OWNER)
  {
    eng.submit(InboundCommand{LastLookDecision{heldId, SYM, accept, {}, maker}}, 1);
  }

  void cancel(OrderId id, uint64_t account)
  {
    CancelOrder c;
    c.id = id;
    c.symbol = SYM;
    c.accountId = account;
    eng.submit(InboundCommand{c}, 1);
  }

  void amend(Price price, Quantity quantity)
  {
    ModifyOrder m;
    m.id = ORDER;
    m.symbol = SYM;
    m.newPrice = price;
    m.newQty = quantity;
    m.accountId = OWNER;
    eng.submit(InboundCommand{m}, 1);
  }

  template <class T>
  std::vector<T> all(OrderId id) const
  {
    std::vector<T> out;
    for (const OutboundEvent& e : ev)
    {
      if (const T* x = std::get_if<T>(&e); x != nullptr && x->id == id)
      {
        out.push_back(*x);
      }
    }
    return out;
  }

  std::vector<uint64_t> holds() const
  {
    std::vector<uint64_t> out;
    for (const OutboundEvent& e : ev)
    {
      if (const FillHeld* x = std::get_if<FillHeld>(&e))
      {
        out.push_back(x->heldId);
      }
    }
    return out;
  }

  void refuse(bool on) { *eng.book().refuses = on; }

  Amount margin(uint64_t account) const { return ledger.reserved(account, QUOTE); }
};

NewOrder firm(NewOrder o)
{
  o.lastLook = true;
  return o;
}

NewOrder ioc(NewOrder o)
{
  o.tif = TimeInForce::IOC;
  return o;
}

// A tenth of the notional: every order here is at 100.
Amount marginOf(double quantity) { return amountOf(Volume::fromDouble(quantity * 10)); }

// ORDER sells 10 at 100, and three takers hold all of it: 2, 3 and 5.
template <class Book>
std::vector<uint64_t> heldWhole(Venue<Book>& v)
{
  v.eng.submit(firm(limit(ORDER, Side::SELL, 100, 10, OWNER)));
  v.eng.submit(ioc(limit(1, Side::BUY, 100, 2, OTHER)));
  v.eng.submit(ioc(limit(2, Side::BUY, 100, 3, OTHER)));
  v.eng.submit(ioc(limit(3, Side::BUY, 100, 5, OTHER)));
  EXPECT_FALSE(v.eng.book().contains(ORDER));
  return v.holds();
}

// One OrderCanceled for ORDER, and nothing that says it is working.
template <class Book>
void expectCanceled(const Venue<Book>& v, double leaves, double filled,
                    CancelReason reason = CancelReason::BookRefused)
{
  const auto gone = v.template all<OrderCanceled>(ORDER);
  ASSERT_EQ(gone.size(), 1U);
  EXPECT_EQ(gone[0].reason, reason);
  EXPECT_EQ(gone[0].account, OWNER);
  EXPECT_EQ(gone[0].leavesQty, qty(leaves));
  EXPECT_EQ(gone[0].cumQty, qty(filled));
  EXPECT_TRUE(v.template all<OrderAccepted>(ORDER).empty());
  EXPECT_TRUE(v.template all<OrderModified>(ORDER).empty());
  EXPECT_FALSE(v.eng.book().contains(ORDER));
}

}  // namespace

template <class Book>
class LastLookOrderEnd : public ::testing::Test
{
};
using Books = ::testing::Types<Refusing<MatchingBook>, Refusing<LadderBook>>;
TYPED_TEST_SUITE(LastLookOrderEnd, Books);

TYPED_TEST(LastLookOrderEnd, AMakerHeldWholeIsCanceledHoldByHold)
{
  Venue<TypeParam> v;
  const std::vector<uint64_t> holds = heldWhole(v);
  ASSERT_EQ(holds.size(), 3U);

  v.ev.clear();
  v.refuse(true);
  v.answer(holds[0], false);
  expectCanceled(v, 2, 0);
  EXPECT_EQ(v.margin(OWNER), marginOf(8));

  v.ev.clear();
  v.refuse(false);
  v.answer(holds[1], false);
  expectCanceled(v, 3, 0);
  EXPECT_EQ(v.margin(OWNER), marginOf(5));

  // The last one trades: what was held for a taker is still its to have.
  v.ev.clear();
  v.answer(holds[2], true);
  const auto done = v.template all<OrderExecuted>(ORDER);
  ASSERT_EQ(done.size(), 1U);
  EXPECT_EQ(done[0].lastQty, qty(5));
  EXPECT_EQ(done[0].cumQty, qty(5));
  EXPECT_TRUE(done[0].complete);
  EXPECT_TRUE(v.template all<OrderCanceled>(ORDER).empty());
}

// The rest of the order goes with the part that came back, the hidden size too.
TYPED_TEST(LastLookOrderEnd, AMakerThatStillRestsIsCanceledWhole)
{
  Venue<TypeParam> v;
  NewOrder iceberg = firm(limit(ORDER, Side::SELL, 100, 10, OWNER));
  iceberg.visibleQuantity = qty(3);
  v.eng.submit(iceberg);
  v.eng.submit(ioc(limit(1, Side::BUY, 100, 2, OTHER)));
  v.eng.submit(ioc(limit(2, Side::BUY, 100, 1, OTHER)));
  const std::vector<uint64_t> holds = v.holds();
  ASSERT_EQ(holds.size(), 2U);
  ASSERT_TRUE(v.eng.book().contains(ORDER));

  v.ev.clear();
  v.refuse(true);
  v.answer(holds[0], false);
  expectCanceled(v, 9, 0);
  EXPECT_EQ(v.margin(OWNER), marginOf(1));

  v.ev.clear();
  v.refuse(false);
  v.answer(holds[1], false);
  expectCanceled(v, 1, 0);
  EXPECT_EQ(v.margin(OWNER), Amount{});
}

TYPED_TEST(LastLookOrderEnd, ATakerThatStillRestsIsCanceledWhole)
{
  Venue<TypeParam> v;
  v.eng.submit(firm(limit(1, Side::SELL, 100, 4, OTHER)));
  v.eng.submit(firm(limit(2, Side::SELL, 100, 3, OTHER)));
  v.eng.submit(limit(ORDER, Side::BUY, 100, 10, OWNER));
  const std::vector<uint64_t> holds = v.holds();
  ASSERT_EQ(holds.size(), 2U);
  ASSERT_TRUE(v.eng.book().contains(ORDER));

  v.ev.clear();
  v.refuse(true);
  v.answer(holds[0], false, OTHER);
  expectCanceled(v, 7, 0);
  EXPECT_EQ(v.margin(OWNER), marginOf(3));

  v.ev.clear();
  v.refuse(false);
  v.answer(holds[1], false, OTHER);
  expectCanceled(v, 3, 0, CancelReason::ImmediateOrCancelResidual);
  EXPECT_EQ(v.margin(OWNER), Amount{});
}

// One order held on both sides: 4 of it as the aggressor, and the 6 that rested
// after that as a maker. Whichever part the book refuses, the other part does not
// bring the order back.
TYPED_TEST(LastLookOrderEnd, NeitherSideBringsBackWhatTheOtherEnded)
{
  for (const bool made : {false, true})
  {
    SCOPED_TRACE(made ? "the part it made comes back first" : "the part it took does");
    Venue<TypeParam> v;
    v.eng.submit(firm(limit(1, Side::BUY, 100, 4, OTHER)));
    v.eng.submit(firm(limit(ORDER, Side::SELL, 100, 10, OWNER)));
    v.eng.submit(ioc(limit(2, Side::BUY, 100, 6, OTHER)));
    const std::vector<uint64_t> holds = v.holds();
    ASSERT_EQ(holds.size(), 2U);
    ASSERT_FALSE(v.eng.book().contains(ORDER));

    v.ev.clear();
    v.refuse(true);
    v.answer(holds[made ? 1 : 0], false, made ? OWNER : OTHER);
    expectCanceled(v, made ? 6 : 4, 0);
    EXPECT_EQ(v.margin(OWNER), marginOf(made ? 4 : 6));

    v.ev.clear();
    v.refuse(false);
    v.answer(holds[made ? 0 : 1], false, made ? OTHER : OWNER);
    expectCanceled(v, made ? 4 : 6, 0,
                   made ? CancelReason::ImmediateOrCancelResidual : CancelReason::BookRefused);
    EXPECT_EQ(v.margin(OWNER), Amount{});
  }
}

// What is still held of an order that ended is its owner's: it can still trade.
TYPED_TEST(LastLookOrderEnd, NobodyElseCanCallOffWhatIsStillHeld)
{
  Venue<TypeParam> v;
  const std::vector<uint64_t> holds = heldWhole(v);
  ASSERT_EQ(holds.size(), 3U);
  v.refuse(true);
  v.answer(holds[0], false);
  v.refuse(false);
  const auto open = v.eng.snapshotAccount(OWNER).openOrders;
  ASSERT_EQ(open.size(), 1U);
  EXPECT_EQ(open[0].leaves, qty(8));

  const auto refused = [&]
  {
    const CancelRejected* r = v.ev.empty() ? nullptr : std::get_if<CancelRejected>(&v.ev.back());
    return r == nullptr ? RejectReason::None : r->reason;
  };
  v.cancel(ORDER, STRANGER);
  EXPECT_EQ(refused(), RejectReason::NotOrderOwner);
  EXPECT_EQ(v.eng.openHolds(), 2U);

  v.amend(px(100), qty(9));
  EXPECT_EQ(refused(), RejectReason::UnknownOrder);
  EXPECT_EQ(v.eng.openHolds(), 2U);
}

// Whichever way it ended, an accept of what is still held is its fill: the other
// order of its group goes. A refusal is not one.
TYPED_TEST(LastLookOrderEnd, WhatIsStillHeldDecidesItsGroup)
{
  enum class End
  {
    MakerRefused,
    TakerRefused,
    Immediate,
    AmendRefused,
    AmendMeetsItsOwner
  };
  for (const End end : {End::MakerRefused, End::TakerRefused, End::Immediate, End::AmendRefused,
                        End::AmendMeetsItsOwner})
  {
    for (const bool accept : {false, true})
    {
      SCOPED_TRACE(std::to_string(static_cast<int>(end)) + (accept ? " accepted" : " refused"));
      Venue<TypeParam> v(16);
      const uint64_t maker = end == End::MakerRefused ? OWNER : OTHER;
      NewOrder order = limit(ORDER, Side::SELL, 100, 10, OWNER);
      order.ocoGroup = 7;
      NewOrder sibling = limit(ORDER + 1, Side::SELL, 105, 1, OWNER);
      sibling.ocoGroup = 7;
      v.eng.submit(sibling);
      if (end == End::MakerRefused)
      {
        v.eng.submit(firm(order));
      }
      for (const OrderId id : {1, 2})
      {
        const NewOrder other = limit(id, Side::BUY, 100, 4, OTHER);
        v.eng.submit(end == End::MakerRefused ? ioc(other) : firm(other));
      }
      if (end == End::TakerRefused || end == End::Immediate)
      {
        v.eng.submit(end == End::Immediate ? ioc(order) : order);
      }
      if (end == End::AmendRefused || end == End::AmendMeetsItsOwner)
      {
        if (end == End::AmendMeetsItsOwner)
        {
          v.eng.submit(limit(4, Side::BUY, 100, 1, OWNER));
          order.stp = STPMode::CancelNewest;
        }
        order.price = px(102);
        v.eng.submit(order);
        v.refuse(end == End::AmendRefused);
        v.amend(px(100), qty(10));
        v.refuse(false);
        ASSERT_FALSE(v.eng.book().contains(ORDER));
      }
      const std::vector<uint64_t> holds = v.holds();
      ASSERT_EQ(holds.size(), 2U);
      v.refuse(end == End::MakerRefused || end == End::TakerRefused);
      v.answer(holds[0], false, maker);
      v.refuse(false);
      ASSERT_FALSE(v.eng.book().contains(ORDER));
      ASSERT_TRUE(v.eng.book().contains(ORDER + 1));

      v.answer(holds[1], accept, maker);
      EXPECT_EQ(v.eng.book().contains(ORDER + 1), !accept);

      // Nothing is left of the order, so its id is any order's.
      v.eng.submit(limit(ORDER, Side::SELL, 104, 1, STRANGER));
      v.eng.submit(ioc(limit(3, Side::BUY, 105, 1, OTHER)));
      EXPECT_EQ(v.eng.book().contains(ORDER + 1), !accept);
    }
  }
}

// The venue restarts between the cancel and the next answer.
TYPED_TEST(LastLookOrderEnd, ARestoredVenueCancelsTheNextRefusalToo)
{
  const std::string path = lrvx::venue::test::tmpPath("last_look_order_end") + ".snap";
  Venue<TypeParam> live;
  const std::vector<uint64_t> holds = heldWhole(live);
  ASSERT_EQ(holds.size(), 3U);
  live.refuse(true);
  live.answer(holds[0], false);
  live.refuse(false);
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    live.eng.writeSnapshot(out);
    out.flush();
  }
  Venue<TypeParam> restored;
  for (auto& [ts, cmd] : Journal::loadTimed(path))
  {
    restored.eng.applySnapshotRecord(cmd, ts);
  }
  ASSERT_EQ(restored.eng.stateHash(), live.eng.stateHash());

  for (Venue<TypeParam>* v : {&live, &restored})
  {
    v->ev.clear();
    v->answer(holds[1], false);
    expectCanceled(*v, 3, 0);
  }
  EXPECT_EQ(restored.eng.stateHash(), live.eng.stateHash());
}

// The same with a real book, out of room and then not.
TEST(LastLookOrderEndLadder, TheRoomThatIsBackLaterIsNotForTheOrder)
{
  Venue<LadderBook> v;
  const std::vector<uint64_t> holds = heldWhole(v);
  ASSERT_EQ(holds.size(), 3U);
  for (OrderId id = 20; id < 20 + ROOM; ++id)
  {
    v.eng.submit(limit(id, Side::BUY, 90, 1, STRANGER));
  }
  ASSERT_TRUE(v.eng.book().full());
  v.ev.clear();
  v.answer(holds[0], false);
  expectCanceled(v, 2, 0);

  for (OrderId id = 20; id < 20 + ROOM; ++id)
  {
    v.cancel(id, STRANGER);
  }
  v.ev.clear();
  v.answer(holds[1], false);
  expectCanceled(v, 3, 0);
}
