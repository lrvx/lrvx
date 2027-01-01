/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An aggressor whose remainder the venue canceled while part of it was held by a
 * last-look maker. Its owner has been told the order is gone. If the maker takes
 * the hold, the trade stands; if it refuses, the quantity is canceled too, and
 * the order never appears on the book again.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t MAKER = 1;
constexpr uint64_t OTHER = 2;
constexpr uint64_t OWNER = 3;
constexpr OrderId TAKER = 10;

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

template <class Book>
Book makeBook(int32_t orders);
template <>
MatchingBook makeBook<MatchingBook>(int32_t)
{
  return MatchingBook{};
}
template <>
LadderBook makeBook<LadderBook>(int32_t orders)
{
  return LadderBook{LadderBook::Config{0, px(0.01).raw(), 16000, orders}};
}

template <class Book>
struct Venue
{
  std::vector<OutboundEvent> ev;
  Ledger ledger;
  MatchingEngine<Book> eng;

  explicit Venue(int32_t orders = 64)
      : eng(config(), [this](const OutboundEvent& e)
            { ev.push_back(e); }, makeBook<Book>(orders))
  {
    for (uint64_t a = MAKER; a <= OWNER; ++a)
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

  void answer(uint64_t heldId, bool accept, uint64_t maker = MAKER)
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

  std::vector<FillHeld> holds() const
  {
    std::vector<FillHeld> out;
    for (const OutboundEvent& e : ev)
    {
      if (const FillHeld* x = std::get_if<FillHeld>(&e))
      {
        out.push_back(*x);
      }
    }
    return out;
  }
};

template <class Book>
void send(Venue<Book>& v, NewOrder o, STPMode mode = STPMode::None)
{
  o.stp = mode;
  v.eng.submit(o);
}

// Every way the venue ends an aggressor in the middle of its sweep. Each leaves
// order TAKER with one hold open and one OrderCanceled for the rest of it.
struct Ending
{
  const char* what;
  CancelReason reason;
  double held;
  double canceled;
  double filled;
};

constexpr Ending kEndings[] = {
    {"its own order, cancel newest", CancelReason::SelfTradePrevention, 5, 7, 0},
    {"its own order, cancel both", CancelReason::SelfTradePrevention, 5, 7, 0},
    {"its position limit", CancelReason::PositionLimitExceeded, 2, 5, 5},
    {"its own order, as a triggered stop", CancelReason::SelfTradePrevention, 5, 7, 0},
    {"its own order, after an amend", CancelReason::SelfTradePrevention, 5, 7, 0},
};

template <class Book>
void end(Venue<Book>& v, size_t which)
{
  const NewOrder taker = limit(TAKER, Side::BUY, 100.01, 12, OWNER);
  NewOrder stop = taker;
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = px(99);
  NewOrder passive = taker;
  passive.price = px(90);
  if (which == 2)
  {
    SetAccountRiskLimits c;
    c.symbol = SYM;
    c.account = OWNER;
    c.fields = AccountRiskMaxPosition;
    c.maxPositionQty = qty(5);
    v.eng.submit(InboundCommand{c}, 1);
    send(v, limit(3, Side::SELL, 99.99, 3, OTHER));
  }
  if (which == 3)
  {
    send(v, stop, STPMode::CancelNewest);
  }
  if (which == 4)
  {
    send(v, passive, STPMode::CancelNewest);
  }
  NewOrder firm = limit(1, Side::SELL, 100, which == 2 ? 2 : 5, MAKER);
  firm.lastLook = true;
  send(v, firm);
  send(v, limit(2, Side::SELL, 100.01, 4, which == 2 ? OTHER : OWNER));
  v.ev.clear();

  if (which == 3)
  {
    send(v, limit(3, Side::SELL, 99, 1, OTHER));
    send(v, limit(4, Side::BUY, 99, 1, MAKER));  // the print that fires it
    return;
  }
  if (which == 4)
  {
    ModifyOrder m;
    m.id = TAKER;
    m.symbol = SYM;
    m.accountId = OWNER;
    m.newPrice = taker.price;
    m.newQty = taker.quantity;
    v.eng.submit(InboundCommand{m}, 1);
    return;
  }
  send(v, taker, which == 1 ? STPMode::CancelBoth : which == 0 ? STPMode::CancelNewest
                                                               : STPMode::None);
}

}  // namespace

template <class Book>
class LastLookTakerEnd : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(LastLookTakerEnd, Books);

TYPED_TEST(LastLookTakerEnd, ARefusedHoldIsCanceledWithTheRestOfTheOrder)
{
  for (size_t i = 0; i < std::size(kEndings); ++i)
  {
    const Ending& c = kEndings[i];
    SCOPED_TRACE(c.what);
    Venue<TypeParam> v;
    end(v, i);
    const std::vector<FillHeld> holds = v.holds();
    ASSERT_EQ(holds.size(), 1U);
    EXPECT_EQ(holds[0].qty, qty(c.held));
    auto gone = v.template all<OrderCanceled>(TAKER);
    ASSERT_EQ(gone.size(), 1U);
    EXPECT_EQ(gone[0].reason, c.reason);
    EXPECT_EQ(gone[0].leavesQty, qty(c.canceled));
    EXPECT_EQ(gone[0].cumQty, qty(c.filled));

    v.ev.clear();
    v.answer(holds[0].heldId, false);
    EXPECT_TRUE(v.template all<OrderAccepted>(TAKER).empty());
    EXPECT_FALSE(v.eng.book().contains(TAKER));
    gone = v.template all<OrderCanceled>(TAKER);
    ASSERT_EQ(gone.size(), 1U);
    EXPECT_EQ(gone[0].leavesQty, qty(c.held));
    EXPECT_EQ(gone[0].cumQty, qty(c.filled));
    EXPECT_EQ(v.eng.openHolds(), 0U);
    // The maker has its quantity back, and the owner of the order its money:
    // what is still reserved is the margin of its position, at the last price.
    EXPECT_TRUE(v.eng.book().contains(1));
    v.cancel(2, OWNER);
    EXPECT_EQ(v.ledger.reserved(OWNER, QUOTE), amountOf(Volume::fromDouble(c.filled * 10.001)));
  }
}

TYPED_TEST(LastLookTakerEnd, AnAcceptedHoldStillTrades)
{
  for (size_t i = 0; i < std::size(kEndings); ++i)
  {
    const Ending& c = kEndings[i];
    SCOPED_TRACE(c.what);
    Venue<TypeParam> v;
    end(v, i);
    const std::vector<FillHeld> holds = v.holds();
    ASSERT_EQ(holds.size(), 1U);
    v.ev.clear();
    v.answer(holds[0].heldId, true);
    if (c.reason == CancelReason::PositionLimitExceeded)
    {
      // The trades that followed the hold took the room it had: the venue
      // refuses it in the maker's place.
      EXPECT_EQ(v.eng.riskRejectedHolds(), 1U);
      EXPECT_EQ(v.template all<OrderCanceled>(TAKER).size(), 1U);
      EXPECT_FALSE(v.eng.book().contains(TAKER));
      continue;
    }
    const auto done = v.template all<OrderExecuted>(TAKER);
    ASSERT_EQ(done.size(), 1U);
    EXPECT_TRUE(done[0].complete);
    EXPECT_EQ(done[0].lastQty, qty(c.held));
    EXPECT_EQ(done[0].cumQty, qty(c.filled + c.held));
    EXPECT_TRUE(v.template all<OrderCanceled>(TAKER).empty());
  }
}

// All the holds of the order end with it, and nobody else's do.
TYPED_TEST(LastLookTakerEnd, EveryHoldOfTheOrderEndsWithItAndNoOther)
{
  Venue<TypeParam> v;
  NewOrder first = limit(1, Side::SELL, 100, 5, MAKER);
  NewOrder second = limit(2, Side::SELL, 100, 4, MAKER);
  first.lastLook = second.lastLook = true;
  send(v, first);
  send(v, second);
  send(v, limit(3, Side::SELL, 100.01, 4, OWNER));
  send(v, limit(11, Side::BUY, 100, 2, OTHER));
  send(v, limit(TAKER, Side::BUY, 100.01, 12, OWNER), STPMode::CancelNewest);
  const std::vector<FillHeld> holds = v.holds();
  ASSERT_EQ(holds.size(), 3U);
  v.ev.clear();
  for (const FillHeld& h : holds)
  {
    v.answer(h.heldId, false);
  }
  EXPECT_FALSE(v.eng.book().contains(TAKER));
  EXPECT_EQ(v.template all<OrderCanceled>(TAKER).size(), 2U);
  EXPECT_TRUE(v.template all<OrderAccepted>(TAKER).empty());
  EXPECT_TRUE(v.eng.book().contains(11));
  EXPECT_EQ(v.template all<OrderAccepted>(11).size(), 1U);
}

// The venue restarts between the cancel and the answer.
TYPED_TEST(LastLookTakerEnd, ARestoredVenueCancelsTheRefusedHoldToo)
{
  for (size_t i = 0; i < std::size(kEndings); ++i)
  {
    SCOPED_TRACE(kEndings[i].what);
    const std::string path = lrvx::venue::test::tmpPath("last_look_taker_end") + ".snap";
    Venue<TypeParam> live;
    end(live, i);
    ASSERT_EQ(live.holds().size(), 1U);
    const uint64_t hold = live.holds()[0].heldId;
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

    restored.answer(hold, false);
    EXPECT_EQ(restored.template all<OrderCanceled>(TAKER).size(), 1U);
    EXPECT_TRUE(restored.template all<OrderAccepted>(TAKER).empty());
    EXPECT_FALSE(restored.eng.book().contains(TAKER));
    live.answer(hold, false);
    EXPECT_EQ(restored.eng.stateHash(), live.eng.stateHash());
  }
}

// Two holds, and a book with no room when the first comes back: that part of the
// order is canceled. There is room again when the second does, and the order is
// already gone.
TEST(LastLookTakerEndLadder, APartTheBookRefusedEndsTheOrder)
{
  Venue<LadderBook> v(3);
  NewOrder first = limit(1, Side::SELL, 100, 3, MAKER);
  NewOrder second = limit(2, Side::SELL, 100, 4, OTHER);
  first.lastLook = second.lastLook = true;
  send(v, first);
  send(v, second);
  send(v, limit(TAKER, Side::BUY, 100, 7, OWNER));
  const std::vector<FillHeld> holds = v.holds();
  ASSERT_EQ(holds.size(), 2U);
  for (OrderId id = 20; id < 23; ++id)
  {
    send(v, limit(id, Side::BUY, 90, 1, OTHER));
  }
  ASSERT_TRUE(v.eng.book().full());

  v.ev.clear();
  v.answer(holds[0].heldId, false, MAKER);
  auto gone = v.all<OrderCanceled>(TAKER);
  ASSERT_EQ(gone.size(), 1U);
  EXPECT_EQ(gone[0].reason, CancelReason::BookRefused);
  EXPECT_EQ(gone[0].leavesQty, qty(3));

  for (OrderId id = 20; id < 23; ++id)
  {
    v.cancel(id, OTHER);
  }
  v.ev.clear();
  v.answer(holds[1].heldId, false, OTHER);
  EXPECT_TRUE(v.eng.book().contains(2));
  EXPECT_FALSE(v.eng.book().contains(TAKER));
  EXPECT_TRUE(v.all<OrderAccepted>(TAKER).empty());
  gone = v.all<OrderCanceled>(TAKER);
  ASSERT_EQ(gone.size(), 1U);
  EXPECT_EQ(gone[0].leavesQty, qty(4));
  EXPECT_EQ(v.ledger.reserved(OWNER, QUOTE), Amount{});
}
