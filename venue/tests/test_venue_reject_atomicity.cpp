/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// four places where the venue acts before it decides, and one
// where a report loses the name the submitter chose.
//
//  - matcher.h:320 / :644 / :651 / :667 -- every OrderCanceled the MATCHER
//    itself emits (the fill-time risk block, the three STP modes) hardcodes
//    clientOrderId to 0, although the resting order carries it. Every
//    engine-side cancel path passes the real value, so an owner reconciling
//    against the name it chose cannot join an STP or risk cancel to anything.
//
//  - engine/orders.inl:235 -- onModify rejects the order's open last-look
//    holds BEFORE it validates newQty, the tick and the band. A modify that
//    is then refused has already destroyed the holds; the order survives,
//    its holds do not.
//
//  - engine/quote_mmp.inl:112 -- applyQuote cancels both resting legs before
//    onNew applies the instrument-state gates, so a quote sent into a halted
//    or closed instrument pulls the maker's existing quotes and then
//    refuses both replacements. The replace is not atomic against a state
//    change.
//
//  - engine/dispatch.inl:251 -- SetRiskLimits, SetAdmissionProfile and
//    SetAccountRiskLimits are applied with no `symbol == cfg_.id` guard,
//    which SetBands, SetTriggerRef, SetStpGroup and SetFundingSchedule all
//    carry. A broadcast or misrouted record silently retunes another
//    instrument's risk.
//
// Every foreign-symbol command in the venue is IGNORED, silently: that is
// what the four guarded branches do, so the three unguarded ones must do it
// too. The control tests pin the own-symbol behaviour that must survive.

#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr SymbolId OTHER_SYM = 77;  // never this engine's instrument
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Volume vol(double v) { return Volume::fromDouble(v); }
Amount quoteAmt(double v) { return amountOf(Volume::fromDouble(v)); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(1.0);
  c.maxPrice = px(1000.0);
  return c;
}

SymbolConfig lastLookCfg()
{
  SymbolConfig c = cfg();
  c.lastLookWindowNs = DurationNs{1000000};
  return c;
}

SymbolConfig perpCfg()
{
  SymbolConfig c = cfg();
  c.quoteAsset = QUOTE;
  c.linearPerp = true;
  c.initialMarginBps = 1000;  // 10%
  return c;
}

// Perp AND last look: the combination that installs both the fill-limit hook
// and the resting-hold hook (dispatch.inl), so a maker blocked at fill time
// can also be one the matcher has to resolve holds for first.
SymbolConfig perpLastLookCfg()
{
  SymbolConfig c = perpCfg();
  c.lastLookWindowNs = DurationNs{1000000};
  return c;
}

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct;
  return o;
}

struct Cap
{
  std::vector<OutboundEvent> ev;

  EventSink sink()
  {
    return [this](const OutboundEvent& e)
    { ev.push_back(e); };
  }

  void clear() { ev.clear(); }

  const OrderCanceled* cancel(OrderId id, CancelReason r) const
  {
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<OrderCanceled>(&e); x != nullptr && x->id == id && x->reason == r)
      {
        return x;
      }
    }
    return nullptr;
  }

  bool anyCancel(OrderId id) const
  {
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<OrderCanceled>(&e); x != nullptr && x->id == id)
      {
        return true;
      }
    }
    return false;
  }

  bool cancelRejected(OrderId id, RejectReason r) const
  {
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<CancelRejected>(&e); x != nullptr && x->id == id && x->reason == r)
      {
        return true;
      }
    }
    return false;
  }

  bool rejected(OrderId id, RejectReason r) const
  {
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<OrderRejected>(&e); x != nullptr && x->id == id && x->reason == r)
      {
        return true;
      }
    }
    return false;
  }

  template <class T>
  int count() const
  {
    int n = 0;
    for (const auto& e : ev)
    {
      if (std::get_if<T>(&e) != nullptr)
      {
        ++n;
      }
    }
    return n;
  }
};

// Displayed quantity of one resting order, and its price: the book state a
// rejected command must not have moved.
struct Resting
{
  bool present{false};
  Price price{};
  Quantity leaves{};
};

Resting restingOf(const MatchingBook& b, OrderId id)
{
  const RestingOrder* ro = b.find(id);
  if (ro == nullptr)
  {
    return Resting{};
  }
  return Resting{true, ro->price, ro->leaves};
}

// ---- finding 14: the matcher's own cancels carry the clientOrderId ---------

// STP cancel-oldest. The resting leg is pulled by the matcher (matcher.h:644),
// not by any engine cancel path, so its report is the only one the owner
// gets for that order -- and it is the one that drops the name.
TEST(RejectAtomicity, AnStpCancelCarriesTheRestingClientOrderId)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  NewOrder resting = limit(1, Side::SELL, 100, 5, 7);
  resting.clientOrderId = 4242;
  eng.submit(InboundCommand{resting}, 1);
  ASSERT_TRUE(eng.book().contains(1));

  NewOrder aggressor = limit(2, Side::BUY, 100, 5, 7);  // same account
  aggressor.clientOrderId = 4243;
  aggressor.stp = STPMode::CancelOldest;
  eng.submit(InboundCommand{aggressor}, 2);

  const OrderCanceled* c = cap.cancel(1, CancelReason::SelfTradePrevention);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->account, 7u);
  EXPECT_EQ(c->clientOrderId, 4242u);
}

// STP cancel-both pulls the resting leg the same way and cancels the taker
// through the engine's own residual path, so the two reports must agree on
// whose name is whose.
TEST(RejectAtomicity, AnStpCancelBothCarriesBothClientOrderIds)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  NewOrder resting = limit(1, Side::SELL, 100, 5, 7);
  resting.clientOrderId = 5150;
  eng.submit(InboundCommand{resting}, 1);

  NewOrder aggressor = limit(2, Side::BUY, 100, 5, 7);
  aggressor.clientOrderId = 5151;
  aggressor.stp = STPMode::CancelBoth;
  eng.submit(InboundCommand{aggressor}, 2);

  const OrderCanceled* maker = cap.cancel(1, CancelReason::SelfTradePrevention);
  ASSERT_NE(maker, nullptr);
  EXPECT_EQ(maker->clientOrderId, 5150u);

  const OrderCanceled* taker = cap.cancel(2, CancelReason::SelfTradePrevention);
  ASSERT_NE(taker, nullptr);
  EXPECT_EQ(taker->clientOrderId, 5151u);  // engine-side path: correct today
}

// STP decrement, where the resting leg is no larger than the aggressor:
// matcher.h:667 pulls it whole, with the same hardcoded 0.
TEST(RejectAtomicity, AnStpDecrementCancelCarriesTheRestingClientOrderId)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  NewOrder resting = limit(1, Side::SELL, 100, 2, 7);
  resting.clientOrderId = 6060;
  eng.submit(InboundCommand{resting}, 1);

  NewOrder aggressor = limit(2, Side::BUY, 100, 5, 7);
  aggressor.clientOrderId = 6061;
  aggressor.stp = STPMode::Decrement;
  eng.submit(InboundCommand{aggressor}, 2);

  const OrderCanceled* c = cap.cancel(1, CancelReason::SelfTradePrevention);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->clientOrderId, 6060u);
}

// The fill-time perp risk block (matcher.h:320): a reduce-only order that
// rested through a position change is pulled mid-sweep, by the matcher.
TEST(RejectAtomicity, AFillTimeRiskCancelCarriesTheRestingClientOrderId)
{
  {
    // Firm maker: the matcher pulls it straight out of the sweep.
    Ledger led;
    led.deposit(1, QUOTE, quoteAmt(100000));
    led.deposit(2, QUOTE, quoteAmt(100000));
    led.deposit(3, QUOTE, quoteAmt(100000));

    Cap cap;
    MatchingEngine<MatchingBook> eng(perpCfg(), cap.sink());
    eng.setLedger(&led, VENUE_ACCT);

    eng.submit(InboundCommand{limit(1, Side::BUY, 100, 10, 1)}, 1);
    eng.submit(InboundCommand{limit(2, Side::SELL, 100, 10, 2)}, 2);
    ASSERT_EQ(eng.positionQty(1), qty(10).raw());  // acct 1 long 10

    NewOrder exit = limit(3, Side::SELL, 110, 10, 1);  // reduce-only exit, resting
    exit.reduceOnly = true;
    exit.clientOrderId = 31337;
    eng.submit(InboundCommand{exit}, 3);

    // The position shrinks to +4 behind the resting reduce-only order.
    eng.submit(InboundCommand{limit(4, Side::SELL, 100, 6, 1)}, 4);
    eng.submit(InboundCommand{limit(5, Side::BUY, 100, 6, 3)}, 5);
    ASSERT_EQ(eng.positionQty(1), qty(4).raw());

    cap.clear();
    eng.submit(InboundCommand{limit(6, Side::BUY, 110, 10, 2)}, 6);  // lift the whole exit

    const OrderCanceled* c = cap.cancel(3, CancelReason::ReduceOnlyNotReducing);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->account, 1u);
    EXPECT_EQ(c->clientOrderId, 31337u);
  }
  {
    // The same block on a maker the matcher cannot pull straight away: it has
    // an open last-look hold, so the resting-hold hook runs first and
    // RESHAPES the book underneath the sweep -- the held slice goes back onto
    // the level at the tail, as a rebuilt record. The blocked order's
    // identity, the name its owner chose included, has to be read off the
    // book BEFORE that hook. The path exists only when last look and the perp
    // fill-limit re-check are both on, so the config carries both.
    Ledger led;
    led.deposit(1, QUOTE, quoteAmt(100000));
    led.deposit(2, QUOTE, quoteAmt(100000));
    led.deposit(3, QUOTE, quoteAmt(100000));

    Cap cap;
    MatchingEngine<MatchingBook> eng(perpLastLookCfg(), cap.sink());
    eng.setLedger(&led, VENUE_ACCT);

    eng.submit(InboundCommand{limit(1, Side::BUY, 100, 10, 1)}, 1);
    eng.submit(InboundCommand{limit(2, Side::SELL, 100, 10, 2)}, 2);
    ASSERT_EQ(eng.positionQty(1), qty(10).raw());

    NewOrder exit = limit(3, Side::SELL, 110, 10, 1);  // reduce-only AND non-firm
    exit.reduceOnly = true;
    exit.lastLook = true;
    exit.clientOrderId = 31337;
    eng.submit(InboundCommand{exit}, 3);
    ASSERT_TRUE(eng.book().contains(3));

    // A partial lift is HELD, not traded: 3 of the 10 leave the book and the
    // hold stays open on order 3.
    eng.submit(InboundCommand{limit(4, Side::BUY, 110, 3, 2)}, 4);
    ASSERT_EQ(eng.openHolds(), 1u);
    ASSERT_EQ(restingOf(eng.book(), 3).leaves, qty(7));

    // The position goes flat behind the resting reduce-only order, so it can
    // no longer reduce anything.
    eng.submit(InboundCommand{limit(5, Side::SELL, 100, 10, 1)}, 5);
    eng.submit(InboundCommand{limit(6, Side::BUY, 100, 10, 3)}, 6);
    ASSERT_EQ(eng.positionQty(1), 0);
    ASSERT_EQ(eng.openHolds(), 1u);  // still open when the sweep below starts

    cap.clear();
    eng.submit(InboundCommand{limit(7, Side::BUY, 110, 7, 2)}, 7);

    // The hook fired: the hold resolved and its slice went back on the book,
    // which is what reshapes the level mid-sweep. Note the shape of the
    // guard: when the hook reshapes anything it answers true and the sweep
    // re-peeks, so the cancel below is only ever built from a record the hook
    // left alone. The capture before the call is what keeps that true if the
    // guard ever stops re-peeking.
    EXPECT_EQ(cap.count<FillRejected>(), 1);
    EXPECT_EQ(eng.openHolds(), 0u);

    const OrderCanceled* c = cap.cancel(3, CancelReason::ReduceOnlyNotReducing);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->account, 1u);
    EXPECT_EQ(c->clientOrderId, 31337u);
    EXPECT_FALSE(eng.book().contains(3));
  }
}

// Control: an engine-side cancel already carries the name, and must keep it.
TEST(RejectAtomicity, ControlAUserCancelCarriesTheClientOrderId)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  NewOrder o = limit(1, Side::SELL, 100, 5, 7);
  o.clientOrderId = 909;
  eng.submit(InboundCommand{o}, 1);
  eng.submit(InboundCommand{CancelOrder{1, SYM, {}, 7}}, 2);

  const OrderCanceled* c = cap.cancel(1, CancelReason::UserRequested);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->clientOrderId, 909u);
}

// ---- finding 21: a refused modify must leave the order and its holds alone -

// One resting last-look maker with an open hold, and a modify that cannot be
// accepted. The hold and the book position are the state under test: today
// rejectHoldsFor() runs first, so the hold is rejected, the held slice is
// restored to the book, and only then is the amend refused.
struct HeldMaker
{
  Ledger led;
  Cap cap;
  MatchingEngine<MatchingBook> eng;
  uint64_t heldId{0};

  HeldMaker() : eng(lastLookCfg(), cap.sink())
  {
    NewOrder maker = limit(1, Side::SELL, 100, 5, 1);
    maker.lastLook = true;
    maker.clientOrderId = 11;
    eng.submit(InboundCommand{maker}, 1);
    eng.submit(InboundCommand{limit(2, Side::BUY, 100, 3, 2)}, 2);  // 3 held out of the book
    for (const auto& e : cap.ev)
    {
      if (const auto* h = std::get_if<FillHeld>(&e))
      {
        heldId = h->heldId;
      }
    }
    cap.clear();
  }
};

TEST(RejectAtomicity, AModifyWithAnInvalidQuantityLeavesTheHoldsIntact)
{
  HeldMaker m;
  ASSERT_EQ(m.eng.openHolds(), 1u);
  ASSERT_TRUE(m.eng.hasHold(m.heldId));
  const Resting before = restingOf(m.eng.book(), 1);
  ASSERT_TRUE(before.present);
  ASSERT_EQ(before.leaves, qty(2));  // 5 minus the 3 held

  m.eng.submit(InboundCommand{ModifyOrder{1, SYM, {}, px(100), Quantity{}, 1}}, 3);

  EXPECT_TRUE(m.cap.cancelRejected(1, RejectReason::InvalidQuantity));
  EXPECT_EQ(m.eng.openHolds(), 1u);
  EXPECT_TRUE(m.eng.hasHold(m.heldId));
  EXPECT_EQ(m.cap.count<FillRejected>(), 0);

  const Resting after = restingOf(m.eng.book(), 1);
  EXPECT_TRUE(after.present);
  EXPECT_EQ(after.price, px(100));
  EXPECT_EQ(after.leaves, qty(2));
}

TEST(RejectAtomicity, AModifyOffTickLeavesTheHoldsIntact)
{
  HeldMaker m;
  ASSERT_EQ(m.eng.openHolds(), 1u);

  // 100.005 with a 0.01 tick: TickSizeViolation, checked after the holds go.
  m.eng.submit(InboundCommand{ModifyOrder{1, SYM, {}, px(100.005), qty(5), 1}}, 3);

  EXPECT_TRUE(m.cap.cancelRejected(1, RejectReason::TickSizeViolation));
  EXPECT_EQ(m.eng.openHolds(), 1u);
  EXPECT_TRUE(m.eng.hasHold(m.heldId));
  EXPECT_EQ(m.cap.count<FillRejected>(), 0);

  const Resting after = restingOf(m.eng.book(), 1);
  EXPECT_TRUE(after.present);
  EXPECT_EQ(after.price, px(100));
  EXPECT_EQ(after.leaves, qty(2));
}

TEST(RejectAtomicity, AModifyOutsideTheBandLeavesTheHoldsIntact)
{
  HeldMaker m;
  ASSERT_EQ(m.eng.openHolds(), 1u);

  // maxPrice is 1000: above the band, refused after the holds are gone.
  m.eng.submit(InboundCommand{ModifyOrder{1, SYM, {}, px(1500), qty(5), 1}}, 3);

  EXPECT_TRUE(m.cap.cancelRejected(1, RejectReason::InvalidPrice));
  EXPECT_EQ(m.eng.openHolds(), 1u);
  EXPECT_TRUE(m.eng.hasHold(m.heldId));
  EXPECT_EQ(m.cap.count<FillRejected>(), 0);

  const Resting after = restingOf(m.eng.book(), 1);
  EXPECT_TRUE(after.present);
  EXPECT_EQ(after.price, px(100));
  EXPECT_EQ(after.leaves, qty(2));
}

// The motivating case for deciding the amend before touching anything: a
// maker whose ENTIRE displayed size is held out of the book. It is absent
// from book_ until the holds resolve -- rejectHoldsFor is what puts it back
// -- yet it is live and the tracking index knows it. An amend on it must
// therefore be answered by the amend's own validation, not by "unknown
// order", and the hold must survive the refusal like any other.
TEST(RejectAtomicity, AModifyOnAFullyHeldOutMakerIsValidatedNotDeclaredUnknown)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(lastLookCfg(), cap.sink());

  NewOrder maker = limit(1, Side::SELL, 100, 5, 1);
  maker.lastLook = true;
  maker.clientOrderId = 11;
  eng.submit(InboundCommand{maker}, 1);
  eng.submit(InboundCommand{limit(2, Side::BUY, 100, 5, 2)}, 2);  // holds the WHOLE size

  uint64_t heldId = 0;
  for (const auto& e : cap.ev)
  {
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      heldId = h->heldId;
    }
  }
  ASSERT_NE(heldId, 0u);
  ASSERT_EQ(eng.openHolds(), 1u);
  // Held out: absent from the book, but live, and the owner's snapshot lists
  // it. That is exactly why existence cannot come from book_.
  ASSERT_EQ(eng.book().find(1), nullptr);
  const auto open = eng.snapshotAccount(1).openOrders;
  ASSERT_EQ(open.size(), 1u);
  ASSERT_EQ(open[0].id, 1u);
  ASSERT_EQ(open[0].leaves, qty(5));

  cap.clear();
  eng.submit(InboundCommand{ModifyOrder{1, SYM, {}, px(100), Quantity{}, 1}}, 3);

  EXPECT_TRUE(cap.cancelRejected(1, RejectReason::InvalidQuantity));
  EXPECT_FALSE(cap.cancelRejected(1, RejectReason::UnknownOrder));
  EXPECT_EQ(eng.openHolds(), 1u);
  EXPECT_TRUE(eng.hasHold(heldId));
  EXPECT_EQ(cap.count<FillRejected>(), 0);
  EXPECT_EQ(eng.book().find(1), nullptr);  // still held out, not restored
}

// A ModifyOrder naming an id the engine has never seen. The answer is the
// amend's LAST word, not its first: existence has to be settled before the
// amend's own fields are read, or an unknown id comes back with a verdict on
// a quantity or a price that belongs to no order. And nothing else may move
// -- no report but the refusal, no resting order touched, no hold resolved.
TEST(RejectAtomicity, AModifyForAnUnknownOrderIsRefusedAndTouchesNothing)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(lastLookCfg(), cap.sink());

  NewOrder maker = limit(1, Side::SELL, 100, 5, 1);
  maker.lastLook = true;
  maker.clientOrderId = 11;
  eng.submit(InboundCommand{maker}, 1);
  eng.submit(InboundCommand{limit(2, Side::BUY, 100, 3, 2)}, 2);  // 3 held out
  eng.submit(InboundCommand{limit(3, Side::BUY, 95, 4, 1)}, 3);   // a second resting order

  uint64_t heldId = 0;
  for (const auto& e : cap.ev)
  {
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      heldId = h->heldId;
    }
  }
  ASSERT_NE(heldId, 0u);
  ASSERT_EQ(eng.openHolds(), 1u);
  ASSERT_EQ(restingOf(eng.book(), 1).leaves, qty(2));
  ASSERT_EQ(restingOf(eng.book(), 3).leaves, qty(4));

  // An id the venue never issued, amended three ways: a quantity that is not
  // a quantity, a price off the tick, and a perfectly ordinary amend. All
  // three answer the same thing, because the order does not exist.
  cap.clear();
  eng.submit(InboundCommand{ModifyOrder{999, SYM, {}, Price{}, Quantity{}, 1}}, 4);
  EXPECT_EQ(cap.ev.size(), 1u);
  EXPECT_TRUE(cap.cancelRejected(999, RejectReason::UnknownOrder));
  EXPECT_FALSE(cap.cancelRejected(999, RejectReason::InvalidQuantity));

  cap.clear();
  eng.submit(InboundCommand{ModifyOrder{999, SYM, {}, px(100.005), qty(1), 1}}, 5);
  EXPECT_EQ(cap.ev.size(), 1u);
  EXPECT_TRUE(cap.cancelRejected(999, RejectReason::UnknownOrder));
  EXPECT_FALSE(cap.cancelRejected(999, RejectReason::TickSizeViolation));

  cap.clear();
  eng.submit(InboundCommand{ModifyOrder{999, SYM, {}, px(99), qty(1), 1}}, 6);
  EXPECT_EQ(cap.ev.size(), 1u);
  EXPECT_TRUE(cap.cancelRejected(999, RejectReason::UnknownOrder));

  // Nothing the engine was holding moved.
  EXPECT_EQ(eng.openHolds(), 1u);
  EXPECT_TRUE(eng.hasHold(heldId));
  EXPECT_EQ(restingOf(eng.book(), 1).leaves, qty(2));
  EXPECT_EQ(restingOf(eng.book(), 1).price, px(100));
  EXPECT_EQ(restingOf(eng.book(), 3).leaves, qty(4));
  EXPECT_EQ(restingOf(eng.book(), 3).price, px(95));
  EXPECT_FALSE(eng.book().contains(999));
}

// The same question for an id that DID exist and was cancelled: the tracking
// index forgot it, so it is as unknown as one never issued, and an amend on
// it gets the same word back rather than a verdict on its fields.
TEST(RejectAtomicity, AModifyForACancelledOrderIsRefusedAsUnknown)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  NewOrder o = limit(7, Side::SELL, 105, 2, 1);
  o.clientOrderId = 77;
  eng.submit(InboundCommand{o}, 1);
  ASSERT_TRUE(eng.book().contains(7));
  eng.submit(InboundCommand{CancelOrder{7, SYM, {}, 1}}, 2);
  ASSERT_FALSE(eng.book().contains(7));

  cap.clear();
  eng.submit(InboundCommand{ModifyOrder{7, SYM, {}, Price{}, Quantity{}, 1}}, 3);
  EXPECT_EQ(cap.ev.size(), 1u);
  EXPECT_TRUE(cap.cancelRejected(7, RejectReason::UnknownOrder));
  EXPECT_FALSE(cap.cancelRejected(7, RejectReason::InvalidQuantity));

  cap.clear();
  eng.submit(InboundCommand{ModifyOrder{7, SYM, {}, px(105.005), qty(1), 1}}, 4);
  EXPECT_EQ(cap.ev.size(), 1u);
  EXPECT_TRUE(cap.cancelRejected(7, RejectReason::UnknownOrder));
  EXPECT_FALSE(cap.cancelRejected(7, RejectReason::TickSizeViolation));

  EXPECT_FALSE(eng.book().contains(7));
  EXPECT_TRUE(eng.snapshotAccount(1).openOrders.empty());
}

// A bare NewOrder -- no quote involved -- must be refused on the instrument's
// own state with the reason that state carries. applyQuote reads the same
// gate, and the quote tests above would stay green if validate() stopped
// reading it, so the order path is pinned on its own.
TEST(RejectAtomicity, ABareNewOrderIsRefusedOnTheInstrumentState)
{
  {
    Cap cap;
    MatchingEngine<MatchingBook> eng(cfg(), cap.sink());
    eng.setHalted(true);
    eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 1)}, 1);
    EXPECT_TRUE(cap.rejected(1, RejectReason::Halted));
    EXPECT_FALSE(eng.book().contains(1));
    EXPECT_TRUE(eng.snapshotAccount(1).openOrders.empty());
  }
  {
    Cap cap;
    MatchingEngine<MatchingBook> eng(cfg(), cap.sink());
    eng.closeSession();
    eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 1)}, 1);
    EXPECT_TRUE(cap.rejected(1, RejectReason::MarketClosed));
    EXPECT_FALSE(eng.book().contains(1));
    EXPECT_TRUE(eng.snapshotAccount(1).openOrders.empty());
  }
  {
    Cap cap;
    MatchingEngine<MatchingBook> eng(cfg(), cap.sink());
    eng.delist();
    eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 1)}, 1);
    EXPECT_TRUE(cap.rejected(1, RejectReason::InstrumentDelisted));
    EXPECT_FALSE(eng.book().contains(1));
    EXPECT_TRUE(eng.snapshotAccount(1).openOrders.empty());
  }
}

// Control: an ACCEPTED modify still resolves the order's holds first -- the
// order is reshaped and a hold left behind would settle against a
// reservation that no longer covers it.
TEST(RejectAtomicity, ControlAnAcceptedModifyStillRejectsTheHolds)
{
  HeldMaker m;
  ASSERT_EQ(m.eng.openHolds(), 1u);

  m.eng.submit(InboundCommand{ModifyOrder{1, SYM, {}, px(101), qty(5), 1}}, 3);

  EXPECT_EQ(m.cap.count<FillRejected>(), 1);
  EXPECT_EQ(m.eng.openHolds(), 0u);
  EXPECT_FALSE(m.eng.hasHold(m.heldId));

  const Resting after = restingOf(m.eng.book(), 1);
  EXPECT_TRUE(after.present);
  EXPECT_EQ(after.price, px(101));
  EXPECT_EQ(after.leaves, qty(5));
}

// Control: an amend refused BEFORE rejectHoldsFor (a stranger's) already
// leaves the holds alone, and must keep doing so.
TEST(RejectAtomicity, ControlAStrangersModifyLeavesTheHoldsIntact)
{
  HeldMaker m;
  ASSERT_EQ(m.eng.openHolds(), 1u);

  m.eng.submit(InboundCommand{ModifyOrder{1, SYM, {}, px(101), qty(5), 42}}, 3);

  EXPECT_TRUE(m.cap.cancelRejected(1, RejectReason::NotOrderOwner));
  EXPECT_EQ(m.eng.openHolds(), 1u);
  EXPECT_EQ(m.cap.count<FillRejected>(), 0);
}

// ---- finding 26: a quote refused on instrument state pulls nothing ---------

// The two legs of a resting quote, and a replacement sent into a halted
// instrument. The replacement cannot be accepted, so the quote the maker has
// on the book must still be there: applyQuote cancels before onNew gates.
struct QuotingMaker
{
  Cap cap;
  MatchingEngine<MatchingBook> eng;

  explicit QuotingMaker(const SymbolConfig& c = cfg(),
                        MatchPolicy policy = MatchPolicy::PriceTimeFifo)
      : eng(c, cap.sink(), {}, policy)
  {
    Quote q;
    q.bidId = 10;
    q.askId = 11;
    q.symbol = SYM;
    q.bidPrice = px(99);
    q.bidQty = qty(1);
    q.askPrice = px(101);
    q.askQty = qty(1);
    q.accountId = 1;
    q.clientOrderId = 500;
    eng.submit(InboundCommand{q}, 1);
    cap.clear();
  }

  Quote replacement(uint64_t clOrdId) const
  {
    Quote q;
    q.bidId = 10;
    q.askId = 11;
    q.symbol = SYM;
    q.bidPrice = px(98);
    q.bidQty = qty(1);
    q.askPrice = px(102);
    q.askQty = qty(1);
    q.accountId = 1;
    q.clientOrderId = clOrdId;
    return q;
  }
};

TEST(RejectAtomicity, AQuoteIntoAHaltedInstrumentLeavesBothLegsResting)
{
  QuotingMaker m;
  ASSERT_TRUE(m.eng.book().contains(10));
  ASSERT_TRUE(m.eng.book().contains(11));

  m.eng.setHalted(true);
  m.cap.clear();
  m.eng.submit(InboundCommand{m.replacement(501)}, 2);

  EXPECT_FALSE(m.cap.anyCancel(10));
  EXPECT_FALSE(m.cap.anyCancel(11));
  EXPECT_TRUE(m.eng.book().contains(10));
  EXPECT_TRUE(m.eng.book().contains(11));

  const Resting bid = restingOf(m.eng.book(), 10);
  const Resting ask = restingOf(m.eng.book(), 11);
  ASSERT_TRUE(bid.present);
  ASSERT_TRUE(ask.present);
  EXPECT_EQ(bid.price, px(99));  // the OLD quote, untouched
  EXPECT_EQ(ask.price, px(101));
  EXPECT_EQ(m.eng.snapshotAccount(1).openOrders.size(), 2u);
  EXPECT_TRUE(m.cap.rejected(10, RejectReason::Halted));

  // The refusal is a refusal, not a non-event: the quote was received, so it
  // SPENT its clientOrderId. The dedup index is registered before the state
  // is read, which is the order a plain order gets too -- a resend of a name
  // the venue has already seen is refused whatever happened to the first
  // submission. Replaying the same name once the instrument trades again is
  // therefore a duplicate, and the quote on the book is left alone.
  m.eng.setHalted(false);
  m.cap.clear();
  m.eng.submit(InboundCommand{m.replacement(501)}, 3);

  EXPECT_TRUE(m.cap.rejected(10, RejectReason::DuplicateClientOrderId));
  EXPECT_FALSE(m.cap.anyCancel(10));
  EXPECT_FALSE(m.cap.anyCancel(11));
  const Resting bidAfter = restingOf(m.eng.book(), 10);
  const Resting askAfter = restingOf(m.eng.book(), 11);
  ASSERT_TRUE(bidAfter.present);
  ASSERT_TRUE(askAfter.present);
  EXPECT_EQ(bidAfter.price, px(99));  // still the ORIGINAL quote
  EXPECT_EQ(askAfter.price, px(101));

  // A name the venue has NOT seen still works, so the account is not stuck.
  m.cap.clear();
  m.eng.submit(InboundCommand{m.replacement(599)}, 4);
  EXPECT_EQ(restingOf(m.eng.book(), 10).price, px(98));
  EXPECT_EQ(restingOf(m.eng.book(), 11).price, px(102));
}

TEST(RejectAtomicity, AQuoteIntoAClosedInstrumentLeavesBothLegsResting)
{
  QuotingMaker m;
  ASSERT_TRUE(m.eng.book().contains(10));

  m.eng.closeSession();  // outside the session: onNew refuses both legs
  m.cap.clear();
  m.eng.submit(InboundCommand{m.replacement(502)}, 2);

  EXPECT_FALSE(m.cap.anyCancel(10));
  EXPECT_FALSE(m.cap.anyCancel(11));
  EXPECT_TRUE(m.eng.book().contains(10));
  EXPECT_TRUE(m.eng.book().contains(11));
  EXPECT_EQ(m.eng.snapshotAccount(1).openOrders.size(), 2u);
}

// Control: on a trading instrument the quote still replaces both legs.
TEST(RejectAtomicity, ControlAQuoteOnATradingInstrumentStillReplacesBothLegs)
{
  QuotingMaker m;
  m.eng.submit(InboundCommand{m.replacement(503)}, 2);

  EXPECT_TRUE(m.cap.anyCancel(10));
  EXPECT_TRUE(m.cap.anyCancel(11));

  const Resting bid = restingOf(m.eng.book(), 10);
  const Resting ask = restingOf(m.eng.book(), 11);
  ASSERT_TRUE(bid.present);
  ASSERT_TRUE(ask.present);
  EXPECT_EQ(bid.price, px(98));
  EXPECT_EQ(ask.price, px(102));
}

// ---- a quote with a fault of its own pulls nothing --------------------------

// The quote the maker had is on the book as it was, and the new one was
// answered once, for the whole of it.
void expectRefusedWhole(QuotingMaker& m, const Quote& q, RejectReason why, const char* fault)
{
  SCOPED_TRACE(fault);
  m.cap.clear();
  m.eng.submit(InboundCommand{q}, 10);
  EXPECT_EQ(m.cap.count<OrderRejected>(), 1);
  EXPECT_TRUE(m.cap.rejected(q.bidId, why));
  EXPECT_EQ(m.cap.count<OrderCanceled>(), 0);
  EXPECT_EQ(m.cap.count<OrderAccepted>(), 0);
  const Resting bid = restingOf(m.eng.book(), 10);
  const Resting ask = restingOf(m.eng.book(), 11);
  EXPECT_TRUE(bid.present && bid.price == px(99) && bid.leaves == qty(1));
  EXPECT_TRUE(ask.present && ask.price == px(101) && ask.leaves == qty(1));
}

TEST(RejectAtomicity, AQuoteTheInstrumentDoesNotTakeLeavesTheOldOneResting)
{
  SymbolConfig c = cfg();
  c.lotSize = qty(0.5);
  c.minQty = qty(0.5);
  c.maxOrderQty = qty(100);
  c.maxOrderNotional = vol(5000);
  QuotingMaker m(c);

  uint64_t name = 600;
  const auto expect = [&](const char* fault, RejectReason why, auto spoil)
  {
    Quote q = m.replacement(++name);
    spoil(q);
    expectRefusedWhole(m, q, why, fault);
  };
  using R = RejectReason;
  // Each fault on the bid, which is submitted first, and on the ask, which is
  // submitted with the new bid already up.
  expect("bid off tick", R::TickSizeViolation, [](Quote& q)
         { q.bidPrice = px(98.005); });
  expect("ask off tick", R::TickSizeViolation, [](Quote& q)
         { q.askPrice = px(102.005); });
  expect("bid below the band", R::InvalidPrice, [](Quote& q)
         { q.bidPrice = px(0.5); });
  expect("ask above the band", R::InvalidPrice, [](Quote& q)
         { q.askPrice = px(1001); });
  expect("ask with no price", R::InvalidPrice, [](Quote& q)
         { q.askPrice = Price{}; });
  expect("bid off lot", R::LotSizeViolation, [](Quote& q)
         { q.bidQty = qty(1.2); });
  expect("ask off lot", R::LotSizeViolation, [](Quote& q)
         { q.askQty = qty(1.2); });
  expect("ask below the minimum", R::InvalidQuantity, [](Quote& q)
         { q.askQty = qty(0.1); });
  expect("ask too large", R::OrderTooLarge, [](Quote& q)
         { q.askQty = qty(101); });
  expect("ask worth too much", R::OrderTooLarge, [](Quote& q)
         { q.askQty = qty(50); });
  expect("one id for both sides", R::DuplicateOrderId, [](Quote& q)
         { q.askId = q.bidId; });
  // One side is a quote too, and it is held to the same.
  expect("ask alone, off tick", R::TickSizeViolation, [](Quote& q)
         { q.bidQty = Quantity{}; q.askPrice = px(102.005); });

  // The maker is not stuck: the next good quote replaces both.
  m.eng.submit(InboundCommand{m.replacement(++name)}, 11);
  EXPECT_EQ(restingOf(m.eng.book(), 10).price, px(98));
  EXPECT_EQ(restingOf(m.eng.book(), 11).price, px(102));
}

// A quote does not replace a stop, so an id a stop holds is not free for it.
TEST(RejectAtomicity, AQuoteUnderTheIdOfAStopLeavesTheOldOneResting)
{
  QuotingMaker m;
  NewOrder stop = limit(12, Side::BUY, 0, 1, 1);
  stop.type = OrderType::STOP_MARKET;
  stop.triggerPrice = px(150);
  m.eng.submit(InboundCommand{stop}, 2);

  Quote q = m.replacement(501);
  q.askId = 12;
  expectRefusedWhole(m, q, RejectReason::DuplicateOrderId, "the ask names a stop");
  EXPECT_EQ(m.eng.snapshotAccount(1).pendingStops.size(), 1u);
}

// An account whose right to rest orders was withdrawn keeps what it has.
TEST(RejectAtomicity, AQuoteTheAccountMayNotSendLeavesTheOldOneResting)
{
  QuotingMaker m;
  AdmissionProfile p;
  p.deny = AdmissionDeny::DenyResting;
  m.eng.setAdmissionProfile(1, p);
  const uint64_t before = m.eng.admissionRejects();
  expectRefusedWhole(m, m.replacement(501), RejectReason::RestingNotPermitted, "may not rest");
  EXPECT_EQ(m.eng.admissionRejects(), before + 1);
}

// Refused before anything is pulled is refused before the holds are resolved.
TEST(RejectAtomicity, ARefusedQuoteLeavesTheHoldsOfTheOldOneOpen)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(lastLookCfg(), cap.sink());
  Quote q;
  q.bidId = 10;
  q.askId = 11;
  q.symbol = SYM;
  q.bidPrice = px(99);
  q.askPrice = px(101);
  q.bidQty = q.askQty = qty(5);
  q.accountId = 1;
  q.lastLook = true;
  eng.submit(InboundCommand{q}, 1);
  eng.submit(InboundCommand{limit(20, Side::BUY, 101, 2, 2)}, 2);
  ASSERT_EQ(eng.openHolds(), 1u);
  cap.clear();

  q.bidPrice = px(98.005);
  eng.submit(InboundCommand{q}, 3);
  EXPECT_TRUE(cap.rejected(10, RejectReason::TickSizeViolation));
  EXPECT_EQ(cap.ev.size(), 1u);
  EXPECT_EQ(eng.openHolds(), 1u);
  EXPECT_EQ(restingOf(eng.book(), 11).leaves, qty(3));
}

// Outside the volatility band a quote stops the instrument, as a single order
// does. The quote that stood before is there when it opens again.
TEST(RejectAtomicity, AQuoteOutsideTheVolatilityBandPausesAndLeavesTheOldOneResting)
{
  SymbolConfig c = cfg();
  c.luldBps = 500;  // +/- 5%
  c.luldHaltNs = DurationNs{1000};
  for (const bool onTheBid : {true, false})
  {
    QuotingMaker m(c);
    m.eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 2)}, 2);
    m.eng.submit(InboundCommand{limit(2, Side::BUY, 100, 1, 3)}, 3);  // last price 100
    Quote q = m.replacement(501);
    (onTheBid ? q.bidPrice : q.askPrice) = onTheBid ? px(106) : px(94);
    (onTheBid ? q.askPrice : q.bidPrice) = onTheBid ? px(107) : px(93);
    expectRefusedWhole(m, q, RejectReason::LuldBreach, onTheBid ? "bid" : "ask");
    EXPECT_EQ(m.eng.tradingStatus(), TradingStatus::LuldPause);
  }
}

// The band is one-sided on each leg, as on a single order: a price too far to
// trade rests. In an auction it is not asked at all.
TEST(RejectAtomicity, AQuoteTheVolatilityBandDoesNotConcernIsTaken)
{
  SymbolConfig c = cfg();
  c.luldBps = 500;  // +/- 5%
  c.luldHaltNs = DurationNs{1000};
  QuotingMaker m(c);
  m.eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 2)}, 2);
  m.eng.submit(InboundCommand{limit(2, Side::BUY, 100, 1, 3)}, 3);  // last price 100
  Quote q = m.replacement(501);
  q.bidPrice = px(90);
  q.askPrice = px(110);
  m.eng.submit(InboundCommand{q}, 4);
  EXPECT_EQ(restingOf(m.eng.book(), 10).price, px(90));
  EXPECT_EQ(restingOf(m.eng.book(), 11).price, px(110));

  m.eng.beginPreOpen();
  q.clientOrderId = 502;
  q.bidPrice = px(110);
  q.askPrice = px(111);
  m.eng.submit(InboundCommand{q}, 5);
  EXPECT_EQ(restingOf(m.eng.book(), 10).price, px(110));
  EXPECT_EQ(restingOf(m.eng.book(), 11).price, px(111));
}

// The instrument's state is asked for the quote as a whole, not only for the
// sides the position allows: here it allows neither.
TEST(RejectAtomicity, AReduceOnlyQuoteIntoAHaltedInstrumentLeavesTheOldOneResting)
{
  QuotingMaker m(perpCfg());
  m.eng.setHalted(true);
  Quote q = m.replacement(501);
  q.reduceOnly = true;
  expectRefusedWhole(m, q, RejectReason::Halted, "reduce-only, no position");
}

// The size of a reduce-only side is the position's when it is larger than what is
// left to close, down to nothing. The rest of the side is the quote's own.
TEST(RejectAtomicity, AReduceOnlySideThePositionCutsIsRefusedWholeForItsOtherFaults)
{
  SymbolConfig c = perpCfg();
  c.luldBps = 500;  // +/- 5%
  c.luldHaltNs = DurationNs{1000};
  c.lastLookWindowNs = DurationNs{1000};
  using R = RejectReason;
  struct Case
  {
    const char* fault;
    R why;
    void (*spoil)(Quote&);
  };
  const Case cases[] = {
      {"bid off tick", R::TickSizeViolation, [](Quote& q)
       { q.bidPrice = px(98.005); }},
      {"ask off tick", R::TickSizeViolation, [](Quote& q)
       { q.askPrice = px(102.005); }},
      {"ask above the band", R::InvalidPrice, [](Quote& q)
       { q.askPrice = px(1001); }},
      {"the ask names a stop", R::DuplicateOrderId, [](Quote& q)
       { q.askId = 12; }},
      {"ask outside the volatility band", R::LuldBreach, [](Quote& q)
       { q.bidPrice = px(93); q.askPrice = px(94); }},
      {"last look on a pro-rata book", R::LastLookUnsupported, [](Quote& q)
       { q.lastLook = true; }},
  };
  for (const double position : {0.0, 3.0})
  {
    for (const Case& k : cases)
    {
      SCOPED_TRACE("position " + std::to_string(position));
      QuotingMaker m(c, MatchPolicy::ProRata);
      m.eng.submit(InboundCommand{limit(1, Side::SELL, 100, 3, 2)}, 2);
      m.eng.submit(InboundCommand{limit(2, Side::BUY, 100, 3, position > 0 ? 1 : 3)}, 3);
      ASSERT_EQ(m.eng.positionQty(1), qty(position).raw());
      NewOrder stop = limit(12, Side::BUY, 0, 1, 1);
      stop.type = OrderType::STOP_MARKET;
      stop.triggerPrice = px(150);
      m.eng.submit(InboundCommand{stop}, 4);

      Quote q = m.replacement(501);
      q.reduceOnly = true;
      q.bidQty = q.askQty = qty(5);
      k.spoil(q);
      expectRefusedWhole(m, q, k.why, k.fault);
    }
  }
}

// ---- what depends on the moment refuses one side ----------------------------

// A post-only side that would cross is not posted; the other is, and neither
// old price is left standing in a market that has moved.
TEST(RejectAtomicity, APostOnlySideThatWouldCrossLeavesTheOtherQuoted)
{
  QuotingMaker m;
  m.eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 2)}, 2);
  Quote q = m.replacement(501);
  q.postOnly = true;
  q.bidPrice = px(100.5);
  m.cap.clear();
  m.eng.submit(InboundCommand{q}, 3);
  EXPECT_TRUE(m.cap.rejected(10, RejectReason::PostOnlyWouldCross));
  EXPECT_FALSE(m.eng.book().contains(10));
  EXPECT_EQ(restingOf(m.eng.book(), 11).price, px(102));
}

// At its position limit a maker goes on moving the side that reduces it, and
// a reduce-only quote moves the one side it can have.
TEST(RejectAtomicity, ASideThePositionDoesNotCoverLeavesTheOtherQuoted)
{
  for (const bool reduceOnly : {false, true})
  {
    SCOPED_TRACE(reduceOnly ? "reduce-only" : "position limit");
    Ledger led;
    led.deposit(1, QUOTE, quoteAmt(100000));
    led.deposit(2, QUOTE, quoteAmt(100000));
    SymbolConfig c = perpCfg();
    c.maxPositionQty = qty(10);
    Cap cap;
    MatchingEngine<MatchingBook> eng(c, cap.sink());
    eng.setLedger(&led, VENUE_ACCT);
    eng.submit(InboundCommand{limit(1, Side::BUY, 100, 10, 1)}, 1);
    eng.submit(InboundCommand{limit(2, Side::SELL, 100, 10, 2)}, 2);
    ASSERT_EQ(eng.positionQty(1), qty(10).raw());

    Quote q;
    q.bidId = 10;
    q.askId = 11;
    q.symbol = SYM;
    q.bidPrice = px(99);
    q.askPrice = px(101);
    q.bidQty = q.askQty = qty(2);
    q.accountId = 1;
    q.reduceOnly = reduceOnly;
    eng.submit(InboundCommand{q}, 3);
    ASSERT_EQ(restingOf(eng.book(), 11).price, px(101));

    q.askPrice = px(100.5);
    cap.clear();
    eng.submit(InboundCommand{q}, 4);
    EXPECT_TRUE(cap.rejected(10, reduceOnly ? RejectReason::InvalidQuantity
                                            : RejectReason::PositionLimitExceeded));
    EXPECT_EQ(restingOf(eng.book(), 11).price, px(100.5));
  }
}

// A reduce-only side the position cuts below the minimum is the position's
// doing, not a fault of the quote: it is refused under its own id, and the old
// price goes.
TEST(RejectAtomicity, AReduceOnlySideCutBelowTheMinimumIsRefusedOnItsOwn)
{
  SymbolConfig c = perpCfg();
  c.minQty = qty(4);
  Cap cap;
  MatchingEngine<MatchingBook> eng(c, cap.sink());
  eng.submit(InboundCommand{limit(1, Side::BUY, 100, 5, 1)}, 1);
  eng.submit(InboundCommand{limit(2, Side::SELL, 100, 5, 2)}, 2);
  Quote q;
  q.askId = 11;
  q.bidId = 10;
  q.symbol = SYM;
  q.askPrice = px(101);
  q.askQty = qty(4);
  q.accountId = 1;
  q.reduceOnly = true;
  eng.submit(InboundCommand{q}, 3);
  ASSERT_EQ(restingOf(eng.book(), 11).price, px(101));
  eng.submit(InboundCommand{limit(3, Side::BUY, 100, 4, 2)}, 4);
  eng.submit(InboundCommand{limit(4, Side::SELL, 100, 4, 1)}, 5);
  ASSERT_EQ(eng.positionQty(1), qty(1).raw());

  q.askPrice = px(100.5);
  cap.clear();
  eng.submit(InboundCommand{q}, 6);
  EXPECT_TRUE(cap.rejected(11, RejectReason::InvalidQuantity));
  EXPECT_FALSE(eng.book().contains(11));
}

// To close whatever there is, a side may name more than the venue takes.
TEST(RejectAtomicity, AReduceOnlySideLargerThanAnOrderMayBeClosesThePosition)
{
  SymbolConfig c = perpCfg();
  c.lotSize = qty(1);
  c.maxOrderQty = qty(100);
  for (const double asked : {4.5, 1000.0})
  {
    SCOPED_TRACE(asked);
    QuotingMaker m(c);
    m.eng.submit(InboundCommand{limit(1, Side::SELL, 100, 3, 2)}, 2);
    m.eng.submit(InboundCommand{limit(2, Side::BUY, 100, 3, 1)}, 3);
    Quote q = m.replacement(501);
    q.reduceOnly = true;
    q.bidQty = Quantity{};
    q.askQty = qty(asked);
    m.eng.submit(InboundCommand{q}, 4);
    EXPECT_EQ(restingOf(m.eng.book(), 11).price, px(102));
    EXPECT_EQ(restingOf(m.eng.book(), 11).leaves, qty(3));
  }
}

// ---- a ladder is refused rung by rung ---------------------------------------

TEST(RejectAtomicity, ARungWithAFaultLeavesTheOldRungAndTheOthersMove)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());
  QuoteLadder l;
  l.symbol = SYM;
  l.bidIdBase = 100;
  l.askIdBase = 200;
  l.accountId = 1;
  l.levels = 3;
  for (int i = 0; i < 3; ++i)
  {
    l.level[i].bidPrice = px(99.0 - i);
    l.level[i].askPrice = px(101.0 + i);
    l.level[i].bidQty = l.level[i].askQty = qty(1);
  }
  eng.submit(InboundCommand{l}, 1);
  ASSERT_EQ(eng.restingOrderCount(), 6u);

  for (int i = 0; i < 3; ++i)
  {
    l.level[i].bidPrice = px(98.5 - i);
    l.level[i].askPrice = px(101.5 + i);
  }
  l.level[1].askPrice = px(102.505);
  cap.clear();
  eng.submit(InboundCommand{l}, 2);

  EXPECT_EQ(cap.count<OrderRejected>(), 1);
  EXPECT_TRUE(cap.rejected(101, RejectReason::TickSizeViolation));
  EXPECT_EQ(restingOf(eng.book(), 100).price, px(98.5));
  EXPECT_EQ(restingOf(eng.book(), 200).price, px(101.5));
  EXPECT_EQ(restingOf(eng.book(), 101).price, px(98));   // as it was
  EXPECT_EQ(restingOf(eng.book(), 201).price, px(102));  // as it was
  EXPECT_EQ(restingOf(eng.book(), 102).price, px(96.5));
  EXPECT_EQ(restingOf(eng.book(), 202).price, px(103.5));
}

// A quote for an instrument that is not here is answered, as an order is.
TEST(RejectAtomicity, AQuoteForAForeignSymbolIsRefused)
{
  QuotingMaker m;
  Quote q = m.replacement(501);
  q.symbol = OTHER_SYM;
  expectRefusedWhole(m, q, RejectReason::UnknownSymbol, "quote");

  QuoteLadder l;
  l.symbol = OTHER_SYM;
  l.bidIdBase = 100;
  l.askIdBase = 200;
  l.accountId = 1;
  l.levels = 1;
  l.clientOrderId = 777;
  m.cap.clear();
  m.eng.submit(InboundCommand{l}, 11);
  ASSERT_EQ(m.cap.ev.size(), 1u);
  const auto* r = std::get_if<OrderRejected>(&m.cap.ev.front());
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->id, 100u);
  EXPECT_EQ(r->symbol, OTHER_SYM);
  EXPECT_EQ(r->reason, RejectReason::UnknownSymbol);
  EXPECT_EQ(r->account, 1u);
  EXPECT_EQ(r->clientOrderId, 777u);
}

// ---- finding 22: a foreign symbol must not retune this engine's risk ------

SetRiskLimits fatFingerLimits(SymbolId sym, double maxQty)
{
  SetRiskLimits r;
  r.symbol = sym;
  r.fields = RiskLimitField::RiskFatFinger;
  r.maxOrderQty = qty(maxQty);
  r.maxOrderNotional = vol(0);
  return r;
}

TEST(RejectAtomicity, SetRiskLimitsForAForeignSymbolIsIgnored)
{
  Cap cap;
  SymbolConfig c = cfg();
  c.maxOrderQty = qty(10);
  MatchingEngine<MatchingBook> eng(c, cap.sink());

  eng.submit(InboundCommand{fatFingerLimits(OTHER_SYM, 1)}, 1);

  // Ignored the way every other foreign-symbol record is: no reply, no
  // report, nothing on the stream at all. A guard that refused with an event
  // would be a different contract from SetBands and the rest.
  EXPECT_TRUE(cap.ev.empty());
  EXPECT_EQ(eng.config().maxOrderQty, qty(10));
  EXPECT_EQ(eng.riskLimits().maxOrderQty, qty(10));

  // And the gate still behaves as it was configured: 5 is under this
  // instrument's cap, and only the foreign record said otherwise.
  eng.submit(InboundCommand{limit(1, Side::SELL, 100, 5, 1)}, 2);
  EXPECT_FALSE(cap.rejected(1, RejectReason::OrderTooLarge));
  EXPECT_TRUE(eng.book().contains(1));
}

TEST(RejectAtomicity, SetAdmissionProfileForAForeignSymbolIsIgnored)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  SetAdmissionProfile p;
  p.symbol = OTHER_SYM;
  p.account = 1;
  p.profile.deny = AdmissionDeny::DenyNewOrder;
  eng.submit(InboundCommand{p}, 1);

  EXPECT_TRUE(cap.ev.empty());  // silently ignored, not refused with an event
  EXPECT_EQ(eng.admissionProfiles().count(1), 0u);

  eng.submit(InboundCommand{limit(1, Side::SELL, 100, 1, 1)}, 2);
  EXPECT_FALSE(cap.rejected(1, RejectReason::NewOrderNotPermitted));
  EXPECT_TRUE(eng.book().contains(1));
}

TEST(RejectAtomicity, SetAccountRiskLimitsForAForeignSymbolIsIgnored)
{
  Cap cap;
  MatchingEngine<MatchingBook> eng(cfg(), cap.sink());

  SetAccountRiskLimits a;
  a.symbol = OTHER_SYM;
  a.account = 1;
  a.fields = AccountRiskLimitField::AccountRiskFatFinger;
  a.maxOrderQty = qty(1);
  a.maxOrderNotional = vol(0);
  eng.submit(InboundCommand{a}, 1);

  EXPECT_TRUE(cap.ev.empty());  // silently ignored, not refused with an event
  EXPECT_EQ(eng.accountRiskLimits(1), nullptr);

  eng.submit(InboundCommand{limit(1, Side::SELL, 100, 5, 1)}, 2);
  EXPECT_FALSE(cap.rejected(1, RejectReason::OrderTooLarge));
  EXPECT_TRUE(eng.book().contains(1));
}

// Control: the same three records on the engine's OWN symbol still apply.
TEST(RejectAtomicity, ControlTheThreeLimitCommandsStillApplyOnTheOwnSymbol)
{
  Cap cap;
  SymbolConfig c = cfg();
  c.maxOrderQty = qty(10);
  MatchingEngine<MatchingBook> eng(c, cap.sink());

  eng.submit(InboundCommand{fatFingerLimits(SYM, 1)}, 1);
  EXPECT_EQ(eng.config().maxOrderQty, qty(1));
  EXPECT_EQ(eng.riskLimits().maxOrderQty, qty(1));

  SetAccountRiskLimits a;
  a.symbol = SYM;
  a.account = 2;
  a.fields = AccountRiskLimitField::AccountRiskMaxOpenOrders;
  a.maxOpenOrders = 3;
  eng.submit(InboundCommand{a}, 2);
  ASSERT_NE(eng.accountRiskLimits(2), nullptr);
  EXPECT_EQ(eng.accountRiskLimits(2)->maxOpenOrders, 3u);

  SetAdmissionProfile p;
  p.symbol = SYM;
  p.account = 3;
  p.profile.deny = AdmissionDeny::DenyNewOrder;
  eng.submit(InboundCommand{p}, 3);
  EXPECT_EQ(eng.admissionProfiles().count(3), 1u);

  eng.submit(InboundCommand{limit(1, Side::SELL, 100, 5, 1)}, 4);
  EXPECT_TRUE(cap.rejected(1, RejectReason::OrderTooLarge));  // the symbol's new cap binds
  eng.submit(InboundCommand{limit(2, Side::SELL, 100, 1, 3)}, 5);
  EXPECT_TRUE(cap.rejected(2, RejectReason::NewOrderNotPermitted));  // the profile binds
}

}  // namespace
