/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What an amend is held to. One that reprices the order or adds to it asks for
 * what a new order asks for and gets the same answer; one that only takes size
 * away is let through whatever happened to the instrument since; and a refused
 * one leaves the order, its place, its collateral and its holds as they were.
 *
 * The clock of a Venue stands still unless a test moves it, so stateHash()
 * taken before and after a refused amend must be the same number: it folds the
 * book in queue order, the holds, the reservations and the balances.
 */
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr AssetId QUOTE = 1;

constexpr uint64_t OWNER = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t TAKER = 9;
constexpr uint64_t VENUE_ACCT = 999;

constexpr OrderId ORDER = 1;   // the one that is amended
constexpr OrderId BEHIND = 2;  // arrived later at the same price
constexpr uint64_t NAME = 4242;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Volume vol(double v) { return Volume::fromDouble(v); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(60);
  c.maxPrice = px(140);
  c.lastLookWindowNs = DurationNs{1000000};
  return c;
}

// A band of 10% around the last trade and a pause of 1000 ns.
SymbolConfig luldCfg()
{
  SymbolConfig c = cfg();
  c.luldBps = 1000;
  c.luldHaltNs = DurationNs{1000};
  return c;
}

SymbolConfig perpCfg()
{
  SymbolConfig c = cfg();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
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

NewOrder stopMarket(OrderId id, Side s, double trigger, double q, uint64_t acct)
{
  NewOrder o = limit(id, s, 0, q, acct);
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(trigger);
  return o;
}

// Price 0 names none. Field by field: the quantity's meaning is left at its
// default on purpose.
ModifyOrder amend(double price, double quantity, OrderId id = ORDER, uint64_t acct = OWNER)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = SYM;
  m.newPrice = px(price);
  m.newQty = qty(quantity);
  m.accountId = acct;
  return m;
}

InboundCommand symbolLimits(Quantity maxQty, Volume maxNotional)
{
  SetRiskLimits r;
  r.symbol = SYM;
  r.fields = RiskFatFinger;
  r.maxOrderQty = maxQty;
  r.maxOrderNotional = maxNotional;
  return r;
}

InboundCommand accountLimits(Quantity maxQty, Volume maxNotional)
{
  SetAccountRiskLimits r;
  r.symbol = SYM;
  r.fields = AccountRiskFatFinger;
  r.account = OWNER;
  r.maxOrderQty = maxQty;
  r.maxOrderNotional = maxNotional;
  return r;
}

InboundCommand collar(double lo, double hi) { return SetBands{SYM, {}, px(lo), px(hi)}; }

// Every field of the events an amend and what follows it can cause, so that a
// comparison of two lists compares everything the clients were told.
std::string text(const OutboundEvent& e)
{
  std::ostringstream s;
  const auto who = [&s](OrderId id, uint64_t account, uint64_t clientOrderId)
  { s << " id=" << id << " account=" << account << " name=" << clientOrderId; };
  const auto what = [&s](const char* k, auto v)
  { s << ' ' << k << '=' << v.toDouble(); };
  if (const auto* x = std::get_if<CancelRejected>(&e))
  {
    s << "CancelRejected";
    who(x->id, x->account, 0);
    s << " symbol=" << x->symbol << " reason=" << toString(x->reason) << " replace=" << x->wasReplace;
  }
  else if (const auto* x = std::get_if<OrderRejected>(&e))
  {
    s << "OrderRejected";
    who(x->id, x->account, x->clientOrderId);
    s << " reason=" << toString(x->reason);
    what("cum", x->cumQty);
  }
  else if (const auto* x = std::get_if<OrderModified>(&e))
  {
    s << "OrderModified";
    who(x->id, x->account, x->clientOrderId);
    what("price", x->price);
    what("leaves", x->leavesQty);
    what("cum", x->cumQty);
    s << " kept=" << x->priorityKept;
  }
  else if (const auto* x = std::get_if<OrderCanceled>(&e))
  {
    s << "OrderCanceled";
    who(x->id, x->account, x->clientOrderId);
    s << " reason=" << toString(x->reason);
    what("leaves", x->leavesQty);
    what("cum", x->cumQty);
  }
  else if (const auto* x = std::get_if<OrderAccepted>(&e))
  {
    s << "OrderAccepted";
    who(x->id, x->account, x->clientOrderId);
    what("price", x->price);
    what("leaves", x->leavesQty);
    what("cum", x->cumQty);
    s << " onBook=" << x->restingOnBook;
  }
  else if (const auto* x = std::get_if<Trade>(&e))
  {
    s << "Trade maker=" << x->makerId << " taker=" << x->takerId;
    what("price", x->price);
    what("qty", x->quantity);
  }
  else if (const auto* x = std::get_if<OrderExecuted>(&e))
  {
    s << "OrderExecuted";
    who(x->id, x->account, x->clientOrderId);
    what("last", x->lastQty);
    what("price", x->lastPx);
    what("leaves", x->leavesQty);
    what("cum", x->cumQty);
  }
  else if (const auto* x = std::get_if<FillHeld>(&e))
  {
    s << "FillHeld hold=" << x->heldId << " maker=" << x->makerId << " taker=" << x->takerId;
    what("price", x->price);
    what("qty", x->qty);
  }
  else if (const auto* x = std::get_if<FillRejected>(&e))
  {
    s << "FillRejected hold=" << x->heldId << " maker=" << x->makerId << " taker=" << x->takerId;
    what("price", x->price);
    what("qty", x->qty);
  }
  else if (const auto* x = std::get_if<TradingStatusChanged>(&e))
  {
    s << "TradingStatusChanged status=" << static_cast<int>(x->status)
      << " reason=" << static_cast<int>(x->reason) << " until=" << x->untilNs;
  }
  else
  {
    s << "event " << e.index();
  }
  return s.str();
}

using Events = std::vector<std::string>;

Events text(const std::vector<OutboundEvent>& events)
{
  Events out;
  for (const auto& e : events)
  {
    out.push_back(text(e));
  }
  return out;
}

template <class... E>
Events expected(const E&... e)
{
  return Events{text(OutboundEvent{e})...};
}

Events refusal(RejectReason r) { return expected(CancelRejected{ORDER, SYM, r, OWNER, true}); }

Events modified(double price, double leaves, bool priorityKept, double cum = 0)
{
  return expected(OrderModified{ORDER, SYM, px(price), qty(leaves), priorityKept, OWNER, NAME, qty(cum)});
}

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    // 50.00 to 149.99.
    return LadderBook(LadderBook::Config{
        .basePriceRaw = px(50).raw(), .tickRaw = px(0.01).raw(), .numLevels = 10000, .maxOrders = 64});
  }
  else
  {
    return Book{};
  }
}

template <class Book>
struct Venue
{
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  MatchingEngine<Book> engine;
  int64_t now{1};

  explicit Venue(const SymbolConfig& c = cfg())
      : engine(c, [this](const OutboundEvent& e)
               { events.push_back(e); }, makeBook<Book>())
  {
    for (const uint64_t account : {OWNER, OTHER, TAKER})
    {
      ledger.deposit(account, BASE, amountOf(qty(1000)));
      ledger.deposit(account, QUOTE, amountOf(vol(100000)));
    }
    engine.setLedger(&ledger, VENUE_ACCT);
  }
  Venue(const Venue&) = delete;

  Events send(const InboundCommand& c)
  {
    events.clear();
    engine.submit(c, now);
    return text(events);
  }
  Events admin(AdminAction a) { return send(AdminCmd{SYM, a, {}}); }

  // The order under test and one behind it at the same price.
  void rest(Side side = Side::SELL, double price = 100, double quantity = 10, double visible = 0,
            bool lastLook = false)
  {
    NewOrder o = limit(ORDER, side, price, quantity, OWNER);
    o.clientOrderId = NAME;
    o.visibleQuantity = qty(visible);
    o.lastLook = lastLook;
    send(o);
    send(limit(BEHIND, side, price, 10, OTHER));
  }

  // What a new order of the same account, side, price and size is told.
  RejectReason askNew(Side side, double price, double quantity)
  {
    send(limit(500, side, price, quantity, OWNER));
    for (const auto& e : events)
    {
      if (const auto* r = std::get_if<OrderRejected>(&e))
      {
        return r->reason;
      }
    }
    return RejectReason::None;
  }

  Events decide(bool accept)
  {
    uint64_t heldId = 0;
    engine.forEachHold([&](const auto& h)
                       { heldId = h.id; });
    LastLookDecision d;
    d.heldId = heldId;
    d.symbol = SYM;
    d.accept = accept;
    d.accountId = OWNER;
    return send(d);
  }

  const RestingOrder* find(OrderId id = ORDER) const { return engine.book().find(id); }
  std::vector<OrderId> queue() const
  {
    std::vector<OrderId> ids;
    engine.book().forEachOrder([&](const RestingOrder& o)
                               { ids.push_back(o.id); });
    return ids;
  }
  double open(OrderId id = ORDER) const
  {
    const RestingOrder* o = find(id);
    return o == nullptr ? 0 : (o->leaves + o->hidden).toDouble();
  }
  double price(OrderId id = ORDER) const
  {
    const RestingOrder* o = find(id);
    return o == nullptr ? 0 : o->price.toDouble();
  }
  int trades() const
  {
    int n = 0;
    for (const auto& e : events)
    {
      n += std::holds_alternative<Trade>(e) ? 1 : 0;
    }
    return n;
  }
  bool reserved(uint64_t account, AssetId asset, double amount) const
  {
    return ledger.reserved(account, asset) == amountOf(vol(amount));
  }
};

const std::vector<OrderId> IN_PLACE{ORDER, BEHIND};
const std::vector<OrderId> AT_THE_TAIL{BEHIND, ORDER};

template <class Book>
class VenueAmend : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueAmend, Books);

// ---- the state of the instrument ------------------------------------------

template <class Book>
struct State
{
  const char* name;
  std::function<void(Venue<Book>&)> enter;
  TradingStatus status;
  RejectReason answer;  // to a new order
};

template <class Book>
std::vector<State<Book>> states()
{
  using V = Venue<Book>;
  using enum AdminAction;
  const auto run = [](std::vector<AdminAction> actions)
  {
    return [actions](V& v)
    {
      for (const AdminAction a : actions)
      {
        v.admin(a);
      }
    };
  };
  // Delisting pulls the book, so an order can only be found there when it was
  // put back by recovery.
  const auto delistedWithOrder = [](V& v)
  {
    v.admin(Delist);
    for (const auto& [id, account, name] :
         {std::tuple{ORDER, OWNER, NAME}, std::tuple{BEHIND, OTHER, uint64_t{0}}})
    {
      RestoreOrder r;
      r.id = id;
      r.accountId = account;
      r.clientOrderId = name;
      r.price = px(100);
      r.leaves = qty(10);
      r.side = Side::SELL;
      ASSERT_TRUE(v.engine.applySnapshotRecord(r, v.now));
    }
  };
  return {
      {"trading", [](V&) {}, TradingStatus::Trading, RejectReason::None},
      {"halted by the setter", [](V& v)
       { v.engine.setHalted(true); }, TradingStatus::Halted,
       RejectReason::Halted},
      {"halted by a command", run({Halt}), TradingStatus::Halted, RejectReason::Halted},
      {"halted and resumed", run({Halt, Resume}), TradingStatus::Trading, RejectReason::None},
      {"volatility pause", [](V& v)
       { v.send(limit(90, Side::BUY, 120, 1, TAKER)); },
       TradingStatus::LuldPause, RejectReason::Halted},
      {"pre-open", run({BeginPreOpen}), TradingStatus::AuctionPreOpen, RejectReason::None},
      {"halted in the pre-open", run({BeginPreOpen, Halt}), TradingStatus::AuctionPreOpen,
       RejectReason::Halted},
      {"halt that ends in an auction", run({Halt, ResumeAuction}), TradingStatus::AuctionPreOpen,
       RejectReason::None},
      {"opened after an auction", run({BeginPreOpen, OpenContinuous}), TradingStatus::Trading,
       RejectReason::None},
      {"closed", run({CloseSession}), TradingStatus::Closed, RejectReason::MarketClosed},
      {"closed while halted", run({Halt, CloseSession}), TradingStatus::Closed, RejectReason::MarketClosed},
      {"closed in the pre-open", run({BeginPreOpen, CloseSession}), TradingStatus::Closed,
       RejectReason::MarketClosed},
      {"closed and opened again", run({CloseSession, OpenSession}), TradingStatus::Trading,
       RejectReason::None},
      {"delisted", delistedWithOrder, TradingStatus::Delisted, RejectReason::InstrumentDelisted},
      {"delisted and listed again",
       [delistedWithOrder](V& v)
       {
         delistedWithOrder(v);
         v.admin(Relist);
       },
       TradingStatus::Trading, RejectReason::None},
  };
}

// Every state against (new order, amend to a new price, amend that adds, amend
// that takes away), each on a venue of its own.
TYPED_TEST(VenueAmend, InEveryStateARepriceOrARaiseIsToldWhatANewOrderIsAndACutPasses)
{
  using V = Venue<TypeParam>;
  struct Ask
  {
    double price, quantity;
  };
  for (const State<TypeParam>& state : states<TypeParam>())
  {
    SCOPED_TRACE(state.name);
    const auto open = [&](V& v)
    {
      v.send(limit(80, Side::SELL, 100, 1, OTHER));
      v.send(limit(81, Side::BUY, 100, 1,
                   TAKER));  // the last price the band is around
      v.rest();
      state.enter(v);
      ASSERT_EQ(v.engine.tradingStatus(), state.status);
      ASSERT_EQ(v.queue(), IN_PLACE);
    };

    V asked{luldCfg()};
    open(asked);
    EXPECT_EQ(asked.askNew(Side::SELL, 101, 10), state.answer);

    for (const Ask& a : {Ask{101, 10}, Ask{99, 10}, Ask{101, 5}, Ask{101, 12}, Ask{0, 11}, Ask{100, 11}})
    {
      SCOPED_TRACE(::testing::Message() << "amend to " << a.quantity << " at " << a.price);
      V v{luldCfg()};
      open(v);
      const uint64_t before = v.engine.stateHash();
      const double price = a.price == 0 ? 100 : a.price;
      if (state.answer != RejectReason::None)
      {
        EXPECT_EQ(v.send(amend(a.price, a.quantity)), refusal(state.answer));
        EXPECT_EQ(v.engine.stateHash(), before);
        EXPECT_EQ(v.queue(), IN_PLACE);
        continue;
      }
      EXPECT_EQ(v.send(amend(a.price, a.quantity)), modified(price, a.quantity, false));
      EXPECT_EQ(v.open(), a.quantity);
      EXPECT_EQ(v.price(), price);
      EXPECT_EQ(v.queue(), price < 100 ? IN_PLACE : AT_THE_TAIL);
    }

    for (const Ask& a : {Ask{0, 9}, Ask{100, 9}, Ask{0, 10}, Ask{100, 10}})
    {
      SCOPED_TRACE(::testing::Message() << "cut to " << a.quantity << " at " << a.price);
      V v{luldCfg()};
      open(v);
      EXPECT_EQ(v.send(amend(a.price, a.quantity)), modified(100, a.quantity, true));
      EXPECT_EQ(v.open(), a.quantity);
      EXPECT_EQ(v.queue(), IN_PLACE);
      EXPECT_EQ(v.engine.tradingStatus(), state.status);
    }
  }
}

TYPED_TEST(VenueAmend, AHaltThatPullsTheBookLeavesNothingToAmend)
{
  for (const AdminAction a : {AdminAction::HaltAndCancelAll, AdminAction::Delist})
  {
    Venue<TypeParam> v;
    v.rest();
    v.admin(a);
    for (const ModifyOrder& m : {amend(101, 10), amend(0, 11), amend(0, 9)})
    {
      EXPECT_EQ(v.send(m), refusal(RejectReason::UnknownOrder));
      EXPECT_TRUE(v.queue().empty());
    }
  }
}

// ---- every other rule -----------------------------------------------------

struct Rule
{
  const char* name;
  std::vector<InboundCommand> set;  // after the order rested
  double price;
  double quantity;
  RejectReason answer;
};

SymbolConfig ruledCfg()
{
  SymbolConfig c = cfg();
  c.lotSize = qty(0.5);
  c.minQty = qty(3);
  return c;
}

// The order rests for 10 at 100.
std::vector<Rule> rules()
{
  const Quantity noQty{};
  const Volume noVol{};
  return {
      {"off the tick", {}, 101.005, 10, RejectReason::TickSizeViolation},
      {"below the collar", {}, 59.99, 10, RejectReason::InvalidPrice},
      {"above the collar", {}, 140.01, 10, RejectReason::InvalidPrice},
      {"negative price", {}, -1, 10, RejectReason::InvalidPrice},
      {"raise at a price the collar left", {collar(100.01, 140)}, 0, 11, RejectReason::InvalidPrice},
      {"raise under a lowered ceiling", {collar(60, 99.99)}, 100, 11, RejectReason::InvalidPrice},
      {"raise over the symbol's quantity",
       {symbolLimits(qty(10), noVol)},
       0,
       11,
       RejectReason::OrderTooLarge},
      {"reprice over the symbol's quantity",
       {symbolLimits(qty(9), noVol)},
       101,
       10,
       RejectReason::OrderTooLarge},
      {"raise over the symbol's notional",
       {symbolLimits(noQty, vol(1000))},
       0,
       11,
       RejectReason::OrderTooLarge},
      {"reprice over the symbol's notional",
       {symbolLimits(noQty, vol(1000))},
       101,
       10,
       RejectReason::OrderTooLarge},
      {"raise over the account's quantity",
       {accountLimits(qty(10), noVol)},
       0,
       11,
       RejectReason::OrderTooLarge},
      {"reprice over the account's quantity",
       {accountLimits(qty(9), noVol)},
       101,
       10,
       RejectReason::OrderTooLarge},
      {"raise over the account's notional",
       {accountLimits(noQty, vol(1000))},
       0,
       11,
       RejectReason::OrderTooLarge},
      {"reprice over the account's notional",
       {accountLimits(noQty, vol(1000))},
       101,
       10,
       RejectReason::OrderTooLarge},
      {"raise off the lot", {}, 0, 10.25, RejectReason::LotSizeViolation},
      {"reprice off the lot", {}, 101, 9.75, RejectReason::LotSizeViolation},
      {"cut off the lot", {}, 0, 9.75, RejectReason::LotSizeViolation},
      {"cut below the minimum", {}, 0, 2.5, RejectReason::InvalidQuantity},
      {"cut below the minimum at a new price", {}, 101, 2.5, RejectReason::InvalidQuantity},
  };
}

enum class Shape
{
  Plain,
  Iceberg,
  Held,       // 4 of the 10 are held for the owner's last look
  HeldWhole,  // all 10 are, and the order is out of the book until it answers
};

template <class Book>
void restAs(Venue<Book>& v, Shape shape)
{
  const bool held = shape == Shape::Held || shape == Shape::HeldWhole;
  v.rest(Side::SELL, 100, 10, shape == Shape::Iceberg ? 3 : 0, held);
  if (held)
  {
    v.send(limit(3, Side::BUY, 100, shape == Shape::Held ? 4 : 10, TAKER));
    ASSERT_EQ(v.engine.openHolds(), 1u);
    ASSERT_EQ(v.open(), shape == Shape::Held ? 6 : 0);
  }
}

TYPED_TEST(VenueAmend, ARefusedAmendGetsTheReasonOfANewOrderAndChangesNothing)
{
  for (const Rule& rule : rules())
  {
    for (const Shape shape : {Shape::Plain, Shape::Iceberg, Shape::Held, Shape::HeldWhole})
    {
      SCOPED_TRACE(::testing::Message() << rule.name << ", shape " << static_cast<int>(shape));
      // Two venues in the same state: one is asked, the other is left alone.
      Venue<TypeParam> v{ruledCfg()}, untouched{ruledCfg()};
      for (auto* x : {&v, &untouched})
      {
        restAs(*x, shape);
        for (const InboundCommand& c : rule.set)
        {
          x->send(c);
        }
      }
      const uint64_t before = v.engine.stateHash();
      ASSERT_EQ(before, untouched.engine.stateHash());

      EXPECT_EQ(v.send(amend(rule.price, rule.quantity)), refusal(rule.answer));
      EXPECT_EQ(v.engine.stateHash(), before);
      EXPECT_EQ(v.queue(), untouched.queue());
      EXPECT_EQ(v.askNew(Side::SELL, rule.price == 0 ? 100 : rule.price, rule.quantity), rule.answer);

      // And it goes on living as if nobody had asked.
      if (shape == Shape::Held || shape == Shape::HeldWhole)
      {
        ASSERT_EQ(v.engine.openHolds(), 1u);
        const Events accepted = v.decide(true);
        EXPECT_EQ(v.trades(), 1);
        EXPECT_EQ(accepted, untouched.decide(true));
      }
      const NewOrder sweep = limit(4, Side::BUY, 100, 15, TAKER);
      EXPECT_EQ(v.send(sweep), untouched.send(sweep));
    }
  }
}

TYPED_TEST(VenueAmend, ARefusedAmendDoesNotLetALaterOrderOvertake)
{
  Venue<TypeParam> v;
  v.rest();
  EXPECT_EQ(v.send(amend(101.005, 10)), refusal(RejectReason::TickSizeViolation));
  EXPECT_TRUE(v.reserved(OWNER, BASE, 10));

  v.send(limit(3, Side::BUY, 100, 10, TAKER));
  EXPECT_EQ(v.trades(), 1);
  EXPECT_EQ(v.queue(), std::vector<OrderId>{BEHIND});
}

TYPED_TEST(VenueAmend, ThePricesAtTheEdgesOfTheCollarAreAccepted)
{
  for (const double edge : {60.0, 140.0})
  {
    Venue<TypeParam> v;
    v.rest();
    EXPECT_EQ(v.send(amend(edge, 10)), modified(edge, 10, false));
  }
  Venue<TypeParam> v;
  v.rest();
  v.send(collar(100, 100));
  EXPECT_EQ(v.send(amend(0, 11)), modified(100, 11, false));
}

// The order took 4 that the other side is still looking at, and rests with 6:
// it is open for 10.
TYPED_TEST(VenueAmend, ARefusedAmendLeavesTheHoldTheOrderIsTheTakerOf)
{
  Venue<TypeParam> v;
  NewOrder maker = limit(3, Side::BUY, 100, 4, TAKER);
  maker.lastLook = true;
  v.send(maker);
  v.rest();
  v.send(symbolLimits(qty(9), Volume{}));
  ASSERT_EQ(v.engine.openHolds(), 1u);
  ASSERT_EQ(v.open(), 6);

  const uint64_t before = v.engine.stateHash();
  EXPECT_EQ(v.send(amend(101.005, 9)), refusal(RejectReason::TickSizeViolation));
  EXPECT_EQ(v.send(amend(101, 10)), refusal(RejectReason::OrderTooLarge));
  EXPECT_EQ(v.send(amend(0, 11)), refusal(RejectReason::OrderTooLarge));
  EXPECT_EQ(v.engine.stateHash(), before);

  // Not above the 10 that are open, so the limit has nothing to say.
  v.send(amend(0, 10));
  EXPECT_EQ(text(v.events.back()), modified(100, 10, true)[0]);
  EXPECT_EQ(v.engine.openHolds(), 0u);
}

TEST(VenueAmendLadder, APriceTheBookHasNoLevelForIsRefusedAndTheOrderStays)
{
  SymbolConfig c = cfg();
  c.minPrice = Price{};
  c.maxPrice = Price{};
  for (const Shape shape : {Shape::Plain, Shape::Iceberg, Shape::Held, Shape::HeldWhole})
  {
    for (const double price : {49.99, 150.0})
    {
      Venue<LadderBook> v{c};
      restAs(v, shape);
      const uint64_t before = v.engine.stateHash();
      EXPECT_EQ(v.send(amend(price, 10)), refusal(RejectReason::InvalidPrice));
      EXPECT_EQ(v.engine.stateHash(), before);
      EXPECT_EQ(v.askNew(Side::SELL, price, 10), RejectReason::InvalidPrice);
    }
  }
  Venue<LadderBook> v{c};
  v.rest();
  EXPECT_EQ(v.send(amend(149.99, 10)), modified(149.99, 10, false));
  EXPECT_EQ(v.queue(), AT_THE_TAIL);
}

// A new order that breaks two rules is told about one of them; the amend is
// told about the same one.
TYPED_TEST(VenueAmend, WhenTwoRulesAreBrokenTheReasonIsStillTheOneANewOrderGets)
{
  const InboundCommand tight = symbolLimits(qty(20), Volume{});
  for (const auto& [price, quantity] : {std::pair{101.005, 30.0}, std::pair{101.005, 10.25},
                                        std::pair{140.01, 30.0}, std::pair{101.0, 30.25}})
  {
    SCOPED_TRACE(::testing::Message() << quantity << " at " << price);
    Venue<TypeParam> v{ruledCfg()};
    v.rest();
    v.send(tight);
    const RejectReason asNew = v.askNew(Side::SELL, price, quantity);
    ASSERT_NE(asNew, RejectReason::None);
    EXPECT_EQ(v.send(amend(price, quantity)), refusal(asNew));
  }
}

TYPED_TEST(VenueAmend, AnUnknownOrderAStrangerAndNoQuantityAreRefusedAndTouchNothing)
{
  for (const Shape shape : {Shape::Plain, Shape::Iceberg, Shape::Held, Shape::HeldWhole})
  {
    Venue<TypeParam> v;
    restAs(v, shape);
    const uint64_t before = v.engine.stateHash();
    EXPECT_EQ(v.send(amend(0, 9, 77)),
              expected(CancelRejected{77, SYM, RejectReason::UnknownOrder, OWNER, true}));
    EXPECT_EQ(v.send(amend(0, 9, ORDER, OTHER)),
              expected(CancelRejected{ORDER, SYM, RejectReason::NotOrderOwner, OTHER, true}));
    EXPECT_EQ(v.send(amend(0, 0)), refusal(RejectReason::InvalidQuantity));
    EXPECT_EQ(v.send(amend(101, 0)), refusal(RejectReason::InvalidQuantity));
    EXPECT_EQ(v.send(amend(0, -5)), refusal(RejectReason::InvalidQuantity));
    EXPECT_EQ(v.engine.stateHash(), before);
  }
}

// The amended order takes the slot it already had.
TYPED_TEST(VenueAmend, AnAccountAtItsOrderCountMayStillAmend)
{
  SymbolConfig c = cfg();
  c.maxOpenOrders = 1;
  Venue<TypeParam> v{c};
  v.rest();
  EXPECT_EQ(v.askNew(Side::SELL, 101, 11), RejectReason::TooManyOpenOrders);
  EXPECT_EQ(v.send(amend(101, 11)), modified(101, 11, false));
  EXPECT_EQ(v.askNew(Side::SELL, 101, 11), RejectReason::TooManyOpenOrders);
}

// The maker's owner is at its cap with this one order, and the order never left
// the count while last look had it, be it the whole of it or a part.
TYPED_TEST(VenueAmend, ARefusedHoldGoesBackToAnOrderOfAnAccountAtItsOrderCount)
{
  SymbolConfig c = cfg();
  c.maxOpenOrders = 1;
  for (const double held : {10.0, 4.0})
  {
    SCOPED_TRACE(held);
    Venue<TypeParam> v{c};
    v.rest(Side::SELL, 100, 10, 0, true);
    v.send(limit(3, Side::BUY, 100, held, TAKER));
    ASSERT_EQ(v.engine.openHolds(), 1u);
    ASSERT_EQ(v.open(), 10 - held);

    EXPECT_EQ(v.decide(false).front(), modified(100, 10, false).front());
    EXPECT_EQ(v.open(), 10);
    EXPECT_EQ(v.askNew(Side::SELL, 101, 1), RejectReason::TooManyOpenOrders);
  }
}

// ---- the upper limits -----------------------------------------------------

// Each limit one raw unit above, at and one raw unit below what is asked for.
TYPED_TEST(VenueAmend, EachUpperLimitAdmitsItsOwnValueAndNothingMore)
{
  using Set = InboundCommand (*)(Quantity, Volume);
  for (const Set set : {&symbolLimits, &accountLimits})
  {
    for (const bool notional : {false, true})
    {
      for (const auto& [price, quantity] :
           {std::pair{0.0, 20.0}, std::pair{110.0, 10.0}, std::pair{110.0, 20.0}})
      {
        for (const int64_t slack : {1, 0, -1})
        {
          SCOPED_TRACE(::testing::Message() << (set == &symbolLimits ? "symbol" : "account")
                                            << (notional ? " notional" : " quantity") << ", " << quantity
                                            << " at " << price << ", slack " << slack);
          const double at = price == 0 ? 100 : price;
          const Quantity maxQty = notional ? Quantity{} : Quantity::fromRaw(qty(quantity).raw() + slack);
          const Volume maxNotional = notional ? Volume::fromRaw(vol(at * quantity).raw() + slack) : Volume{};
          Venue<TypeParam> v;
          v.rest();
          v.send(set(maxQty, maxNotional));
          EXPECT_EQ(v.send(amend(price, quantity)),
                    slack < 0 ? refusal(RejectReason::OrderTooLarge) : modified(at, quantity, false));
          EXPECT_EQ(v.open(), slack < 0 ? 10 : quantity);
          EXPECT_TRUE(v.reserved(OWNER, BASE, slack < 0 ? 10 : quantity));
        }
      }
    }
  }
}

TYPED_TEST(VenueAmend, ALimitOfOneAccountDoesNotBindAnother)
{
  Venue<TypeParam> v;
  v.rest();
  v.send(accountLimits(qty(10), Volume{}));
  EXPECT_EQ(v.send(amend(0, 20, BEHIND, OTHER)),
            expected(OrderModified{BEHIND, SYM, px(100), qty(20), false, OTHER, 0, Quantity{}}));
}

// What was filled does not count against the limit: 60 of 100 are gone, and the
// order may be brought back to 100 open.
TYPED_TEST(VenueAmend, TheUpperLimitsMeasureWhatStaysOpen)
{
  for (const InboundCommand& limits :
       {symbolLimits(qty(100), Volume{}), symbolLimits(Quantity{}, vol(10000)),
        accountLimits(qty(100), Volume{}), accountLimits(Quantity{}, vol(10000))})
  {
    Venue<TypeParam> v;
    v.send(limits);
    v.rest(Side::SELL, 100, 100);
    v.send(limit(3, Side::BUY, 100, 60, TAKER));
    ASSERT_EQ(v.open(), 40);

    EXPECT_EQ(v.send(amend(0, 100.5)), refusal(RejectReason::OrderTooLarge));
    EXPECT_EQ(v.open(), 40);
    EXPECT_EQ(v.send(amend(0, 100)), modified(100, 100, false, 60));
    EXPECT_EQ(v.open(), 100);
    EXPECT_TRUE(v.reserved(OWNER, BASE, 100));
  }
}

// An iceberg is measured whole, not by the part it shows.
TYPED_TEST(VenueAmend, TheUpperLimitsCountTheHiddenQuantity)
{
  Venue<TypeParam> v;
  v.rest(Side::SELL, 100, 50, 10);
  v.send(symbolLimits(qty(60), Volume{}));
  EXPECT_EQ(v.send(amend(0, 61)), refusal(RejectReason::OrderTooLarge));
  EXPECT_EQ(v.send(amend(0, 60)), modified(100, 60, false));
  EXPECT_EQ(v.find()->leaves, qty(10));
  EXPECT_EQ(v.find()->hidden, qty(50));
  EXPECT_EQ(v.find()->peak, qty(10));
}

// The owner is long 10 and rests a reduce-only sell of 5.
template <class Book>
void restReduceOnly(Venue<Book>& v, bool lastLook = false)
{
  v.send(limit(80, Side::BUY, 100, 10, OWNER));
  v.send(limit(81, Side::SELL, 100, 10, TAKER));
  ASSERT_EQ(v.engine.positionQty(OWNER), qty(10).raw());
  NewOrder o = limit(ORDER, Side::SELL, 105, 5, OWNER);
  o.reduceOnly = true;
  o.clientOrderId = NAME;
  o.lastLook = lastLook;
  v.send(o);
}

TYPED_TEST(VenueAmend, AReduceOnlyRaiseIsMeasuredAfterItIsCutToThePosition)
{
  for (const auto set : {&symbolLimits, &accountLimits})
  {
    Venue<TypeParam> fits{perpCfg()};
    restReduceOnly(fits);
    fits.send(set(qty(10), vol(1050)));
    EXPECT_EQ(fits.send(amend(0, 500)), modified(105, 10, false));
    EXPECT_EQ(fits.open(), 10);

    Venue<TypeParam> tooLarge{perpCfg()};
    restReduceOnly(tooLarge);
    tooLarge.send(set(qty(9), Volume{}));
    const uint64_t before = tooLarge.engine.stateHash();
    EXPECT_EQ(tooLarge.send(amend(0, 500)), refusal(RejectReason::OrderTooLarge));
    EXPECT_EQ(tooLarge.engine.stateHash(), before);
  }
}

TYPED_TEST(VenueAmend, AReduceOnlyOrderHeldWholeStaysReduceOnly)
{
  Venue<TypeParam> v{perpCfg()};
  restReduceOnly(v, true);
  NewOrder taker = limit(3, Side::BUY, 105, 5, TAKER);
  taker.tif = TimeInForce::IOC;
  v.send(taker);
  ASSERT_EQ(v.engine.openHolds(), 1u);
  ASSERT_EQ(v.open(), 0);

  EXPECT_EQ(v.send(amend(0, 500)).back(), modified(105, 10, false).back());
  EXPECT_EQ(v.open(), 10);
  ASSERT_NE(v.find(), nullptr);
  EXPECT_TRUE(v.find()->reduceOnly);
}

// The owner's order is the taker of the hold, and the maker's is an ordinary one.
TYPED_TEST(VenueAmend, AReduceOnlyOrderHeldOnItsWayInStaysReduceOnly)
{
  Venue<TypeParam> v{perpCfg()};
  v.send(limit(80, Side::BUY, 100, 10, OWNER));
  v.send(limit(81, Side::SELL, 100, 10, TAKER));
  ASSERT_EQ(v.engine.positionQty(OWNER), qty(10).raw());
  NewOrder bid = limit(3, Side::BUY, 100, 5, OTHER);
  bid.lastLook = true;
  v.send(bid);
  NewOrder ask = limit(ORDER, Side::SELL, 100, 5, OWNER);
  ask.clientOrderId = NAME;
  ask.reduceOnly = true;
  v.send(ask);
  ASSERT_EQ(v.engine.openHolds(), 1u);
  ASSERT_EQ(v.find(), nullptr);

  EXPECT_EQ(v.send(amend(105, 500)).back(), modified(105, 10, false).back());
  EXPECT_EQ(v.open(), 10);
  ASSERT_NE(v.find(), nullptr);
  EXPECT_TRUE(v.find()->reduceOnly);
}

// ---- post-only ------------------------------------------------------------

TYPED_TEST(VenueAmend, APostOnlyOrderStaysPostOnlyAmendAfterAmendAndItsRejectSaysWhatItFilled)
{
  Venue<TypeParam> v;
  v.send(limit(3, Side::BUY, 99, 5, OTHER));
  NewOrder ask = limit(ORDER, Side::SELL, 101, 10, OWNER);
  ask.clientOrderId = NAME;
  ask.postOnly = true;
  v.send(ask);
  v.send(limit(4, Side::BUY, 101, 4, TAKER));
  ASSERT_EQ(v.open(), 6);

  EXPECT_EQ(v.send(amend(102, 6)), modified(102, 6, false, 4));
  EXPECT_EQ(v.send(amend(99, 6)),
            expected(OrderRejected{ORDER, SYM, RejectReason::PostOnlyWouldCross, OWNER, NAME, qty(4)}));
  EXPECT_EQ(v.find(), nullptr);
  EXPECT_EQ(v.open(3), 5);
}

// ---- taking size away -----------------------------------------------------

TYPED_TEST(VenueAmend, ACutPassesWhateverWasTightenedSinceAndKeepsItsPlace)
{
  for (const InboundCommand& change :
       {collar(110, 140), collar(60, 90), symbolLimits(qty(1), Volume{}), symbolLimits(Quantity{}, vol(1)),
        accountLimits(qty(1), Volume{}), accountLimits(Quantity{}, vol(1))})
  {
    Venue<TypeParam> v;
    v.rest();
    v.send(change);
    ASSERT_NE(v.askNew(Side::SELL, 100, 6), RejectReason::None);

    EXPECT_EQ(v.send(amend(0, 6)), modified(100, 6, true));
    EXPECT_EQ(v.send(amend(100, 5)), modified(100, 5, true));
    EXPECT_EQ(v.open(), 5);
    EXPECT_EQ(v.queue(), IN_PLACE);
    EXPECT_TRUE(v.reserved(OWNER, BASE, 5));
  }
}

// The tick is part of what an engine is built with, so an order off it is one
// that recovery put back into an instrument listed anew.
TYPED_TEST(VenueAmend, AnOrderOffTheNewTickMayBeCutButNotRaised)
{
  SymbolConfig c = cfg();
  c.tickSize = px(0.5);
  Venue<TypeParam> v{c};
  for (const OrderId id : IN_PLACE)
  {
    RestoreOrder r;
    r.id = id;
    r.accountId = OWNER;
    r.clientOrderId = NAME;
    r.price = px(100.25);
    r.leaves = qty(10);
    r.side = Side::SELL;
    ASSERT_TRUE(v.engine.applySnapshotRecord(r, v.now));
  }
  EXPECT_EQ(v.send(amend(0, 6)), modified(100.25, 6, true));
  EXPECT_EQ(v.send(amend(100.25, 5)), modified(100.25, 5, true));
  EXPECT_EQ(v.queue(), IN_PLACE);
  const uint64_t before = v.engine.stateHash();
  EXPECT_EQ(v.send(amend(0, 6)), refusal(RejectReason::TickSizeViolation));
  EXPECT_EQ(v.send(amend(100.25, 6)), refusal(RejectReason::TickSizeViolation));
  EXPECT_EQ(v.engine.stateHash(), before);
  EXPECT_EQ(v.send(amend(100.5, 5)), modified(100.5, 5, false));
}

TYPED_TEST(VenueAmend, ACutGivesBackTheCollateralOfWhatItTookAway)
{
  Venue<TypeParam> v;
  v.rest(Side::BUY, 99, 10);
  ASSERT_TRUE(v.reserved(OWNER, QUOTE, 990));
  EXPECT_EQ(v.send(amend(0, 4)), modified(99, 4, true));
  EXPECT_TRUE(v.reserved(OWNER, QUOTE, 396));
}

// Bids and asks that crossed while nothing matched: the book of every case
// below holds a bid of 10 at 105 over the asks at 100.
template <class Book>
void restCrossed(Venue<Book>& v, double visible, std::vector<AdminAction> then)
{
  v.admin(AdminAction::BeginPreOpen);
  v.rest(Side::SELL, 100, 50, visible);
  v.send(limit(3, Side::BUY, 105, 10, TAKER));
  for (const AdminAction a : then)
  {
    v.admin(a);
  }
}

TYPED_TEST(VenueAmend, ACutPrintsNothingInACrossedBookThatIsNotTrading)
{
  for (const double visible : {0.0, 10.0})
  {
    for (const std::vector<AdminAction>& then :
         {std::vector<AdminAction>{}, {AdminAction::Halt}, {AdminAction::CloseSession}})
    {
      Venue<TypeParam> v;
      restCrossed(v, visible, then);
      const TradingStatus status = v.engine.tradingStatus();
      v.send(amend(0, 30));
      ASSERT_EQ(v.events.size(), 1u);
      EXPECT_TRUE(std::holds_alternative<OrderModified>(v.events[0]));
      EXPECT_EQ(v.open(), 30);
      EXPECT_EQ(v.find()->hidden, qty(visible == 0 ? 0 : 20));
      EXPECT_EQ(v.open(3), 10);
      EXPECT_TRUE(v.reserved(OWNER, BASE, 30));
      EXPECT_EQ(v.engine.tradingStatus(), status);
    }
  }
}

// The bid took 4 of an ask at 100 that its owner is still looking at. The cut
// gives that ask back to the book, under the price of the bid.
TYPED_TEST(VenueAmend, ACutInAHaltDoesNotTradeWithTheMakerItLetsGo)
{
  Venue<TypeParam> v;
  NewOrder ask = limit(3, Side::SELL, 100, 4, TAKER);
  ask.lastLook = true;
  v.send(ask);
  v.rest(Side::BUY, 105, 10, 3);
  ASSERT_EQ(v.engine.openHolds(), 1u);
  ASSERT_EQ(v.open(), 6);
  ASSERT_GT(v.find()->hidden, qty(0));
  v.admin(AdminAction::Halt);

  v.send(amend(0, 5));
  EXPECT_EQ(v.trades(), 0);
  EXPECT_EQ(v.engine.openHolds(), 0u);
  EXPECT_EQ(v.open(), 5);
  EXPECT_EQ(v.open(3), 4);
  EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::Halted);
}

TYPED_TEST(VenueAmend, ACutIcebergKeepsWhatItShowsUntilTheHiddenPartIsGone)
{
  Venue<TypeParam> v;
  v.rest(Side::SELL, 100, 100, 10);
  v.send(collar(110, 140));
  v.send(symbolLimits(qty(1), Volume{}));
  for (const auto& [total, shown] : {std::pair{60.0, 10.0}, std::pair{11.0, 10.0}, std::pair{7.0, 7.0}})
  {
    v.send(amend(0, total));
    ASSERT_EQ(v.events.size(), 1u);
    ASSERT_TRUE(std::holds_alternative<OrderModified>(v.events[0])) << text(v.events[0]);
    EXPECT_EQ(std::get<OrderModified>(v.events[0]).leavesQty, qty(total));
    EXPECT_EQ(v.find()->leaves, qty(shown));
    EXPECT_EQ(v.open(), total);
    EXPECT_TRUE(v.reserved(OWNER, BASE, total));
  }
}

TYPED_TEST(VenueAmend, ACutIcebergKeepsItsPlaceInTheQueue)
{
  Venue<TypeParam> v;
  v.rest(Side::SELL, 100, 100, 10);
  EXPECT_EQ(v.send(amend(0, 60)), modified(100, 60, true));
  EXPECT_EQ(v.queue(), IN_PLACE);
}

TYPED_TEST(VenueAmend, TheLevelOfACutIcebergLosesWhatTheIcebergLost)
{
  Venue<TypeParam> v;
  v.rest(Side::SELL, 100, 100, 10);
  for (const double total : {60.0, 11.0, 7.0})
  {
    v.send(amend(0, total));
    Quantity orders{};
    v.engine.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          if (o.side == Side::SELL && o.price == px(100))
          {
            orders += o.leaves + o.hidden;
          }
        });
    std::vector<std::pair<Price, Quantity>> levels;
    v.engine.book().levels(Side::SELL, levels);
    ASSERT_FALSE(levels.empty());
    EXPECT_EQ(levels[0].first, px(100));
    EXPECT_EQ(levels[0].second, orders) << "cut to " << total;
  }
}

// Three ways down from 20 to what the peak of 5 covers. An order that was
// entered showing all of it, or more than it has, is no iceberg.
TYPED_TEST(VenueAmend, AnOrderEnteredAsAnIcebergAndNoOtherHidesTheRestWhenItIsMadeLargerAgain)
{
  enum class Down
  {
    Repriced,
    TradedOnEntry,
    TradedByAnAmend
  };
  for (const double visible : {5.0, 20.0, 25.0})
  {
    for (const double left : {5.0, 3.0})
    {
      for (const Down down : {Down::Repriced, Down::TradedOnEntry, Down::TradedByAnAmend})
      {
        SCOPED_TRACE(::testing::Message() << "shows " << visible << ", down to " << left << ", way "
                                          << static_cast<int>(down));
        Venue<TypeParam> v;
        if (down != Down::Repriced)
        {
          v.send(limit(3, Side::BUY, 100, 20 - left, TAKER));
        }
        v.rest(Side::SELL, down == Down::TradedOnEntry ? 100 : 105, 20, visible);
        if (down == Down::Repriced)
        {
          v.send(amend(104, 5));
          v.send(amend(103, left));
        }
        else if (down == Down::TradedByAnAmend)
        {
          v.send(amend(100, 20));
        }
        ASSERT_NE(v.find(), nullptr);
        ASSERT_EQ(v.find()->leaves, qty(left));
        ASSERT_EQ(v.find()->hidden, qty(0));

        for (const double total : {20.0, 30.0})
        {
          v.send(amend(0, total));
          const double shown = visible < 20 ? visible : total;
          ASSERT_NE(v.find(), nullptr);
          EXPECT_EQ(v.find()->leaves, qty(shown));
          EXPECT_EQ(v.find()->hidden, qty(total - shown));
        }
      }
    }
  }
}

TYPED_TEST(VenueAmend, ACutPassesUnderAPositionCapLoweredBelowTheOrder)
{
  for (const double visible : {0.0, 3.0})
  {
    SCOPED_TRACE(visible == 0 ? "plain" : "iceberg");
    Venue<TypeParam> v{perpCfg()};
    v.rest(Side::SELL, 100, 10, visible);
    const Amount margin = v.ledger.reserved(OWNER, QUOTE);
    ASSERT_TRUE(margin > 0 && margin % 10 == 0);
    SetRiskLimits lower;
    lower.symbol = SYM;
    lower.fields = RiskMaxPosition;
    lower.maxPositionQty = qty(5);
    v.send(lower);

    EXPECT_EQ(v.send(amend(0, 8)), modified(100, 8, true));
    EXPECT_EQ(v.open(), 8);
    EXPECT_EQ(v.queue(), IN_PLACE);
    EXPECT_TRUE(v.ledger.reserved(OWNER, QUOTE) == margin / 10 * 8);
  }
}

// The whole order is off the book: an ask at 100 whose owner is still looking,
// or a bid that was raised to 105 and met it.
TYPED_TEST(VenueAmend, AnOrderHeldWholeIsAmendedOnItsOwnSideAndAtItsOwnPrice)
{
  for (const bool taker : {false, true})
  {
    const double own = taker ? 105 : 100;
    const double away = taker ? 95 : 110;
    for (const auto& [price, size] : {std::pair{0.0, 8.0}, std::pair{away, 10.0}})
    {
      SCOPED_TRACE(::testing::Message() << (taker ? "taker" : "maker") << " to " << size << " at " << price);
      Venue<TypeParam> v;
      NewOrder ask = limit(taker ? 3 : ORDER, Side::SELL, 100, 10, taker ? TAKER : OWNER);
      NewOrder bid = limit(taker ? ORDER : 3, Side::BUY, 95, 10, taker ? OWNER : TAKER);
      ask.lastLook = true;
      (taker ? bid : ask).clientOrderId = NAME;
      v.send(ask);
      v.send(bid);
      ModifyOrder meets = amend(105, 10);
      meets.id = bid.id;
      meets.accountId = bid.accountId;
      v.send(meets);
      ASSERT_EQ(v.engine.openHolds(), 1u);
      ASSERT_EQ(v.open(), 0);

      const double at = price == 0 ? own : price;
      EXPECT_EQ(v.send(amend(price, size)).back(), modified(at, size, price == 0).back());
      EXPECT_EQ(v.trades(), 0);
      EXPECT_EQ(v.open(), size);
      EXPECT_EQ(v.open(3), 10);
      EXPECT_TRUE(v.reserved(OWNER, taker ? QUOTE : BASE, taker ? at * size : size));
      ASSERT_NE(v.find(), nullptr);
      EXPECT_EQ(v.find()->side, taker ? Side::BUY : Side::SELL);
    }
  }
}

// An order that met a last look on its way in and is held whole.
template <class Book>
void holdOnTheWayIn(Venue<Book>& v, TimeInForce tif = TimeInForce::GTC)
{
  NewOrder bid = limit(3, Side::BUY, 100, 10, TAKER);
  bid.lastLook = true;
  v.send(bid);
  NewOrder ask = limit(ORDER, Side::SELL, 99, 10, OWNER);
  ask.clientOrderId = NAME;
  ask.tif = tif;
  v.send(ask);
  ASSERT_EQ(v.engine.openHolds(), 1u);
  ASSERT_EQ(v.find(), nullptr);
}

TYPED_TEST(VenueAmend, AStrangerNeitherCancelsNorAmendsAnOrderHeldOnItsWayIn)
{
  Venue<TypeParam> v;
  holdOnTheWayIn(v);
  const uint64_t before = v.engine.stateHash();
  EXPECT_EQ(v.send(CancelOrder{ORDER, SYM, {}, OTHER}),
            expected(CancelRejected{ORDER, SYM, RejectReason::NotOrderOwner, OTHER, false}));
  EXPECT_EQ(v.send(amend(98, 5, ORDER, OTHER)),
            expected(CancelRejected{ORDER, SYM, RejectReason::NotOrderOwner, OTHER, true}));
  EXPECT_EQ(v.engine.stateHash(), before);

  EXPECT_EQ(v.send(CancelOrder{ORDER, SYM, {}, OWNER}).back(),
            text(OutboundEvent{OrderCanceled{ORDER, SYM, CancelReason::UserRequested, OWNER, NAME, qty(10), {}}}));
  EXPECT_EQ(v.engine.openHolds(), 0u);
  EXPECT_EQ(v.open(3), 10);
}

TYPED_TEST(VenueAmend, TheOwnerAmendsAnOrderHeldOnItsWayIn)
{
  Venue<TypeParam> v;
  holdOnTheWayIn(v);
  EXPECT_EQ(v.send(amend(101, 8)).back(), modified(101, 8, false).back());
  EXPECT_EQ(v.engine.openHolds(), 0u);
  EXPECT_EQ(v.trades(), 0);
  EXPECT_EQ(v.open(), 8);
  EXPECT_EQ(v.open(3), 10);
  EXPECT_TRUE(v.reserved(OWNER, BASE, 8));
}

// To another account the orders of account 0 are a stranger's like any other;
// account 0 itself reaches every order.
TYPED_TEST(VenueAmend, AStrangerNeitherCancelsNorAmendsAnOrderOfAccountZeroHeldOnItsWayIn)
{
  for (const bool cancels : {true, false})
  {
    SCOPED_TRACE(cancels ? "then account 0 cancels" : "then account 0 amends");
    Venue<TypeParam> v;
    v.ledger.deposit(0, BASE, amountOf(qty(10)));
    NewOrder bid = limit(3, Side::BUY, 100, 10, TAKER);
    bid.lastLook = true;
    v.send(bid);
    NewOrder ask = limit(ORDER, Side::SELL, 99, 10, 0);
    ask.clientOrderId = NAME;
    v.send(ask);
    ASSERT_EQ(v.engine.openHolds(), 1u);
    ASSERT_EQ(v.find(), nullptr);

    const uint64_t before = v.engine.stateHash();
    for (const auto& [id, reason] : {std::pair{ORDER, RejectReason::NotOrderOwner},
                                     std::pair{OrderId{77}, RejectReason::UnknownOrder}})
    {
      EXPECT_EQ(v.send(CancelOrder{id, SYM, {}, OTHER}),
                expected(CancelRejected{id, SYM, reason, OTHER, false}));
      EXPECT_EQ(v.send(amend(101, 8, id, OTHER)),
                expected(CancelRejected{id, SYM, reason, OTHER, true}));
    }
    EXPECT_EQ(v.engine.stateHash(), before);
    EXPECT_EQ(v.engine.openHolds(), 1u);

    const OutboundEvent done =
        cancels ? OutboundEvent{OrderCanceled{ORDER, SYM, CancelReason::UserRequested, 0, NAME, qty(10), {}}}
                : OutboundEvent{OrderModified{ORDER, SYM, px(101), qty(8), false, 0, NAME, {}}};
    EXPECT_EQ((cancels ? v.send(CancelOrder{ORDER, SYM, {}, 0}) : v.send(amend(101, 8, ORDER, 0))).back(),
              text(done));
    EXPECT_EQ(v.engine.openHolds(), 0u);
    EXPECT_EQ(v.open(), cancels ? 0 : 8);
    EXPECT_EQ(v.open(3), 10);
  }
}

// It would not rest again, so there is nothing to amend, and the maker's answer
// is still worth a trade.
TYPED_TEST(VenueAmend, AnImmediateOrderIsNotAmendedAndKeepsItsHold)
{
  Venue<TypeParam> v;
  holdOnTheWayIn(v, TimeInForce::IOC);
  const uint64_t before = v.engine.stateHash();
  EXPECT_EQ(v.send(amend(101, 8)), refusal(RejectReason::UnknownOrder));
  EXPECT_EQ(v.engine.stateHash(), before);
  EXPECT_EQ(v.engine.openHolds(), 1u);
}

// The slice the owner was still looking at goes back into the order first, and
// that costs the place. The cut keeps the place the order has by then.
TYPED_TEST(VenueAmend, ACutOfAnOrderWithAnOpenHoldReportsTheReturnedSliceAndThenTheCut)
{
  Venue<TypeParam> v;
  restAs(v, Shape::Held);
  uint64_t hold = 0;
  v.engine.forEachHold([&](const auto& h)
                       { hold = h.id; });

  EXPECT_EQ(v.send(amend(0, 8)),
            expected(OrderModified{ORDER, SYM, px(100), qty(10), false, OWNER, NAME, Quantity{}},
                     OrderAccepted{3, SYM, Side::BUY, px(100), qty(4), true, qty(4), TAKER, 0, Quantity{}},
                     FillRejected{hold, SYM, 3, ORDER, px(100), qty(4), TAKER, OWNER, 0, Quantity{}},
                     OrderModified{ORDER, SYM, px(100), qty(8), true, OWNER, NAME, Quantity{}}));
  EXPECT_EQ(v.engine.openHolds(), 0u);
  EXPECT_EQ(v.open(), 8);

  std::vector<OrderId> asks;
  v.engine.book().forEachOrder(
      [&](const RestingOrder& o)
      {
        if (o.side == Side::SELL)
        {
          asks.push_back(o.id);
        }
      });
  EXPECT_EQ(asks, AT_THE_TAIL);
}

// ---- the lot and the minimum ----------------------------------------------

TYPED_TEST(VenueAmend, TheLotIsAskedOfEveryAmend)
{
  SymbolConfig c = cfg();
  c.lotSize = qty(5);
  Venue<TypeParam> v{c};
  v.rest(Side::SELL, 100, 20);
  const uint64_t before = v.engine.stateHash();
  for (const ModifyOrder& m : {amend(0, 12), amend(0, 22), amend(100, 19.99), amend(101, 12)})
  {
    EXPECT_EQ(v.send(m), refusal(RejectReason::LotSizeViolation));
  }
  EXPECT_EQ(v.engine.stateHash(), before);
  EXPECT_EQ(v.send(amend(0, 15)), modified(100, 15, true));
  EXPECT_EQ(v.send(amend(0, 25)), modified(100, 25, false));
}

// The ask may only reduce a position, and that is 3 by the time it trades: the
// bid fills off the lot and 17 of it stay open. The size a replace names is that
// of a whole order, and on the lot like the size of any other.
TYPED_TEST(VenueAmend, TheLotOfAReplaceIsAskedOfTheWholeOrder)
{
  SymbolConfig c = perpCfg();
  c.lotSize = qty(5);
  Venue<TypeParam> v{c};
  const auto adjust = [&](double by)
  {
    AdjustPosition a;
    a.accountId = OTHER;
    a.symbol = SYM;
    a.qtyDeltaRaw = qty(by).raw();
    a.entryRaw = px(100).raw();
    v.send(a);
  };
  adjust(5);
  NewOrder ask = limit(3, Side::SELL, 100, 5, OTHER);
  ask.reduceOnly = true;
  v.send(ask);
  adjust(-2);
  NewOrder bid = limit(ORDER, Side::BUY, 100, 20, OWNER);
  bid.clientOrderId = NAME;
  v.send(bid);
  ASSERT_EQ(v.open(), 17);

  ModifyOrder whole = amend(0, 8);
  whole.qtyMeans = AmendQty::WholeOrder;
  EXPECT_EQ(v.send(whole), refusal(RejectReason::LotSizeViolation));
  whole.newQty = qty(10);
  EXPECT_EQ(v.send(whole), modified(100, 7, true, 3));
}

// The order has filled `filled` of its 100. The taker first takes the 20
// offered a tick lower, so that its own size is above any minimum the test
// sets.
template <class Book>
void restFilled(Venue<Book>& v, double filled)
{
  v.rest(Side::SELL, 100, 100);
  if (filled > 0)
  {
    v.send(limit(80, Side::SELL, 99, 20, OTHER));
    v.send(limit(81, Side::BUY, 100, 20 + filled, TAKER));
  }
  ASSERT_EQ(v.open(), 100 - filled);
  ASSERT_EQ(v.find()->cumQty, qty(filled));
}

TYPED_TEST(VenueAmend, TheMinimumIsMeasuredOnTheWholeOrder)
{
  SymbolConfig c = cfg();
  c.minQty = qty(20);
  struct Case
  {
    double filled, price, to;
    RejectReason answer;
  };
  for (const Case& t : {
           Case{0, 0, 20, RejectReason::None},
           Case{0, 0, 19, RejectReason::InvalidQuantity},
           Case{0, 101, 20, RejectReason::None},
           Case{0, 101, 19, RejectReason::InvalidQuantity},
           Case{12, 0, 8, RejectReason::None},
           Case{12, 0, 7, RejectReason::InvalidQuantity},
           Case{12, 101, 8, RejectReason::None},
           Case{12, 101, 7, RejectReason::InvalidQuantity},
           Case{95, 0, 1, RejectReason::None},
       })
  {
    SCOPED_TRACE(::testing::Message() << "filled " << t.filled << ", cut to " << t.to << " at " << t.price);
    Venue<TypeParam> v{c};
    restFilled(v, t.filled);
    const uint64_t before = v.engine.stateHash();
    if (t.answer != RejectReason::None)
    {
      EXPECT_EQ(v.send(amend(t.price, t.to)), refusal(t.answer));
      EXPECT_EQ(v.engine.stateHash(), before);
      continue;
    }
    const bool samePrice = t.price == 0;
    EXPECT_EQ(v.send(amend(t.price, t.to)), modified(samePrice ? 100 : t.price, t.to, samePrice, t.filled));
    EXPECT_EQ(v.open(), t.to);
  }
}

// Recovered with a whole size of 10 where the minimum is 20 by now: it may stay
// what it is or grow, but not become smaller still.
TYPED_TEST(VenueAmend, TheMinimumIsAskedOnlyOfAnAmendThatMakesTheOrderSmaller)
{
  SymbolConfig c = cfg();
  c.minQty = qty(20);
  const auto recovered = [&](Venue<TypeParam>& v)
  {
    RestoreOrder r;
    r.id = ORDER;
    r.accountId = OWNER;
    r.clientOrderId = NAME;
    r.price = px(100);
    r.leaves = qty(6);
    r.cumQty = qty(4);
    r.side = Side::SELL;
    ASSERT_TRUE(v.engine.applySnapshotRecord(r, v.now));
  };
  for (const auto& [price, to, kept] : {std::tuple{0.0, 6.0, true}, std::tuple{101.0, 6.0, false},
                                        std::tuple{0.0, 7.0, false}, std::tuple{101.0, 7.0, false}})
  {
    Venue<TypeParam> v{c};
    recovered(v);
    EXPECT_EQ(v.send(amend(price, to)), modified(price == 0 ? 100 : price, to, kept, 4));
  }
  for (const double price : {0.0, 101.0})
  {
    Venue<TypeParam> v{c};
    recovered(v);
    EXPECT_EQ(v.send(amend(price, 5)), refusal(RejectReason::InvalidQuantity));
    EXPECT_EQ(v.open(), 6);
  }
}

// A held slice has not been executed: it does not count as filled.
TYPED_TEST(VenueAmend, TheMinimumDoesNotCountWhatIsOnlyHeld)
{
  SymbolConfig c = cfg();
  c.minQty = qty(20);
  Venue<TypeParam> v{c};
  v.rest(Side::SELL, 100, 100, 0, true);
  v.send(limit(3, Side::BUY, 100, 90, TAKER));
  ASSERT_EQ(v.engine.openHolds(), 1u);
  EXPECT_EQ(v.send(amend(0, 15)), refusal(RejectReason::InvalidQuantity));
  EXPECT_EQ(v.engine.openHolds(), 1u);

  v.decide(true);
  EXPECT_EQ(v.send(amend(0, 5)), modified(100, 5, true, 90));
}

// ---- the volatility band --------------------------------------------------

template <class Book>
void lastTradeAt100(Venue<Book>& v)
{
  v.send(limit(80, Side::SELL, 100, 1, OTHER));
  v.send(limit(81, Side::BUY, 100, 1, TAKER));
}

TradingStatusChanged paused(int64_t until)
{
  return {SYM, TradingStatus::LuldPause, TradingStatusReason::LuldBreach, until};
}

TYPED_TEST(VenueAmend, APriceOutsideTheBandIsRefusedAndStartsThePauseLikeANewOrder)
{
  struct Case
  {
    Side side;
    double from, to;
    Shape shape;
  };
  for (const Case& t :
       {Case{Side::SELL, 100, 89.99, Shape::Plain}, Case{Side::SELL, 100, 89.99, Shape::Iceberg},
        Case{Side::SELL, 100, 89.99, Shape::Held}, Case{Side::BUY, 99, 110.01, Shape::Plain}})
  {
    SCOPED_TRACE(::testing::Message() << "to " << t.to << ", shape " << static_cast<int>(t.shape));
    Venue<TypeParam> v{luldCfg()}, asked{luldCfg()};
    for (auto* x : {&v, &asked})
    {
      lastTradeAt100(*x);
      if (t.side == Side::SELL)
      {
        restAs(*x, t.shape);
      }
      else
      {
        x->rest(t.side, t.from);
      }
    }
    EXPECT_EQ(asked.askNew(t.side, t.to, 10), RejectReason::LuldBreach);
    ASSERT_EQ(asked.events.size(), 2u);
    ASSERT_EQ(text(asked.events[1]), text(paused(v.now + 1000)));

    EXPECT_EQ(
        v.send(amend(t.to, 10)),
        expected(CancelRejected{ORDER, SYM, RejectReason::LuldBreach, OWNER, true}, paused(v.now + 1000)));
    // The same pause, the same book, the same reservations.
    EXPECT_EQ(v.engine.stateHash(), asked.engine.stateHash());
    EXPECT_EQ(v.price(), t.from);
    if (t.shape == Shape::Held)
    {
      ASSERT_EQ(v.engine.openHolds(), 1u);
      EXPECT_EQ(v.decide(true), asked.decide(true));
      EXPECT_EQ(v.trades(), 1);
    }
  }
}

TYPED_TEST(VenueAmend, ThePauseHoldsTheAmendAndEndsInTime)
{
  Venue<TypeParam> v{luldCfg()};
  lastTradeAt100(v);
  v.rest();
  v.send(amend(89.99, 10));
  const int64_t until = v.now + 1000;

  v.now = until - 1;
  EXPECT_EQ(v.send(amend(95, 10)), refusal(RejectReason::Halted));
  EXPECT_EQ(v.send(amend(0, 11)), refusal(RejectReason::Halted));
  EXPECT_EQ(v.send(amend(0, 9)), modified(100, 9, true));

  v.now = until;
  const Events resumed = v.send(amend(95, 10));
  ASSERT_EQ(resumed.size(), 2u);
  const auto* status = std::get_if<TradingStatusChanged>(&v.events[0]);
  ASSERT_NE(status, nullptr);
  EXPECT_EQ(status->status, TradingStatus::Trading);
  EXPECT_EQ(Events{resumed[1]}, modified(95, 10, false));
  EXPECT_EQ(v.price(), 95);
}

// The band's own edge is inside it, and a side is only held to the edge it
// could trade through.
TYPED_TEST(VenueAmend, ThePricesInsideTheBandAreAccepted)
{
  for (const auto& [side, from, to] :
       {std::tuple{Side::SELL, 100.0, 90.0}, std::tuple{Side::SELL, 100.0, 120.0},
        std::tuple{Side::BUY, 99.0, 110.0}, std::tuple{Side::BUY, 99.0, 80.0}})
  {
    Venue<TypeParam> v{luldCfg()};
    lastTradeAt100(v);
    v.rest(side, from);
    EXPECT_EQ(v.send(amend(to, 10)), modified(to, 10, false));
    EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::Trading);
  }
}

// The ask at 95 was inside the band until an operator made it narrower.
TYPED_TEST(VenueAmend, AnOrderTheBandLeftMayBeCutAndARaiseOfItStartsThePause)
{
  Venue<TypeParam> v{luldCfg()};
  lastTradeAt100(v);
  v.rest(Side::SELL, 95);
  SetRiskLimits narrower;
  narrower.symbol = SYM;
  narrower.fields = RiskLuld;
  narrower.luldBps = 100;
  narrower.luldHaltNs = DurationNs{1000};
  v.send(narrower);

  EXPECT_EQ(v.send(amend(0, 9)), modified(95, 9, true));
  EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::Trading);
  EXPECT_EQ(v.send(amend(0, 10)), expected(CancelRejected{ORDER, SYM, RejectReason::LuldBreach, OWNER, true},
                                           paused(v.now + 1000)));
  EXPECT_EQ(v.open(), 9);
  EXPECT_EQ(v.queue(), IN_PLACE);
}

// The amended order trades 5 away from the last price, inside the band of 90 to
// 110. The stop it sets off trades 15 away.
TYPED_TEST(VenueAmend, AnAmendWhoseTradesEndOutsideTheBandStartsThePauseLikeANewOrder)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "up" : "down");
    const Side other = side == Side::BUY ? Side::SELL : Side::BUY;
    const auto away = [side](double by)
    { return side == Side::BUY ? 100 + by : 100 - by; };
    const auto open = [&](Venue<TypeParam>& v, bool withStop)
    {
      lastTradeAt100(v);
      v.send(limit(10, other, away(5), 5, OTHER));
      v.send(limit(11, other, away(15), 5, OTHER));
      if (withStop)
      {
        v.send(stopMarket(12, side, away(4), 3, TAKER));
      }
    };

    Venue<TypeParam> asNew{luldCfg()};
    open(asNew, true);
    asNew.send(limit(ORDER, side, away(5), 5, OWNER));
    ASSERT_EQ(asNew.engine.tradingStatus(), TradingStatus::LuldPause);

    Venue<TypeParam> v{luldCfg()};
    open(v, true);
    v.send(limit(ORDER, side, away(-5), 5, OWNER));
    v.send(amend(away(5), 5));
    EXPECT_EQ(v.trades(), 2);
    EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::LuldPause);
    EXPECT_EQ(text(v.events.back()), text(paused(v.now + 1000)));
    EXPECT_EQ(v.engine.stateHash(), asNew.engine.stateHash());

    Venue<TypeParam> inside{luldCfg()};
    open(inside, false);
    inside.send(limit(ORDER, side, away(-5), 5, OWNER));
    inside.send(amend(away(5), 5));
    EXPECT_EQ(inside.trades(), 1);
    EXPECT_EQ(inside.engine.tradingStatus(), TradingStatus::Trading);
  }
}

TYPED_TEST(VenueAmend, AnAmendThatTradesAtTheEdgeOfTheBandStartsNoPause)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "up" : "down");
    const double edge = side == Side::BUY ? 110 : 90;
    const double away = side == Side::BUY ? 95 : 105;
    Venue<TypeParam> v{luldCfg()}, asNew{luldCfg()};
    for (auto* x : {&v, &asNew})
    {
      lastTradeAt100(*x);
      x->send(limit(3, side == Side::BUY ? Side::SELL : Side::BUY, edge, 5, OTHER));
    }
    v.send(limit(ORDER, side, away, 5, OWNER));
    v.send(amend(edge, 5));
    asNew.send(limit(ORDER, side, edge, 5, OWNER));
    for (const auto* x : {&v, &asNew})
    {
      EXPECT_EQ(x->trades(), 1);
      EXPECT_EQ(x->engine.tradingStatus(), TradingStatus::Trading);
    }
    EXPECT_EQ(v.engine.stateHash(), asNew.engine.stateHash());
  }
}

// ---- a hold the amend opens -----------------------------------------------

// The book is 99 to 105 when the amended ask is held. With the bid at 99 gone
// the mid has fallen by two, and the venue tolerates one.
TYPED_TEST(VenueAmend, AHoldAnAmendOpensIsMeasuredFromThePriceOfThatMoment)
{
  SymbolConfig c = cfg();
  c.lastLookToleranceRaw = px(1).raw();
  for (const bool moved : {false, true})
  {
    SCOPED_TRACE(moved ? "the mid moved" : "the mid stood still");
    Venue<TypeParam> v{c};
    NewOrder maker = limit(ORDER, Side::BUY, 100, 5, OWNER);
    maker.lastLook = true;
    v.send(maker);
    v.send(limit(3, Side::BUY, 99, 5, OTHER));
    v.send(limit(4, Side::BUY, 95, 5, OTHER));
    v.send(limit(5, Side::SELL, 105, 5, OTHER));
    v.send(limit(6, Side::SELL, 104, 5, TAKER));
    v.send(amend(100, 5, 6, TAKER));
    ASSERT_EQ(v.engine.openHolds(), 1u);
    if (moved)
    {
      v.send(CancelOrder{.id = 3, .symbol = SYM, .accountId = OTHER});
    }

    v.decide(true);
    EXPECT_EQ(v.trades(), moved ? 0 : 1);
    EXPECT_EQ(v.engine.toleranceRejectedHolds(), moved ? 1u : 0u);
    EXPECT_EQ(v.open(6), moved ? 5 : 0);
  }
}

// ---- the auction ----------------------------------------------------------

// The only price at which 15 trade is 99: the bids are 10 at 100 and 5 at 99,
// and the ask reaches 99 only by its amend.
TYPED_TEST(VenueAmend, AnAmendInThePreOpenWaitsForTheUncrossAndTradesThereAtItsNewTerms)
{
  Venue<TypeParam> v;
  v.admin(AdminAction::BeginPreOpen);
  NewOrder ask = limit(ORDER, Side::SELL, 105, 12, OWNER);
  ask.clientOrderId = NAME;
  v.send(ask);
  v.send(limit(3, Side::BUY, 100, 10, TAKER));
  v.send(limit(4, Side::BUY, 99, 5, OTHER));

  EXPECT_EQ(v.send(amend(99, 15)), modified(99, 15, false));
  EXPECT_EQ(v.price(), 99);
  EXPECT_EQ(v.open(), 15);
  EXPECT_EQ(v.open(3), 10);
  EXPECT_TRUE(v.reserved(OWNER, BASE, 15));

  v.admin(AdminAction::OpenContinuous);
  double traded = 0;
  for (const auto& e : v.events)
  {
    if (const auto* t = std::get_if<Trade>(&e))
    {
      EXPECT_EQ(t->price, px(99));
      traded += t->quantity.toDouble();
    }
  }
  EXPECT_EQ(traded, 15);
  EXPECT_TRUE(v.queue().empty());
  EXPECT_TRUE(v.reserved(OWNER, BASE, 0));
  EXPECT_TRUE(v.ledger.total(OWNER, QUOTE) == amountOf(vol(100000 + 15 * 99)));
}

TYPED_TEST(VenueAmend, ABidRaisedOverTheAsksInThePreOpenReservesItsNewPrice)
{
  Venue<TypeParam> v;
  v.admin(AdminAction::BeginPreOpen);
  v.rest(Side::BUY, 95, 10);
  v.send(limit(3, Side::SELL, 100, 10, TAKER));
  EXPECT_EQ(v.send(amend(102, 10)), modified(102, 10, false));
  EXPECT_EQ(v.open(3), 10);
  EXPECT_TRUE(v.reserved(OWNER, QUOTE, 1020));
}

TYPED_TEST(VenueAmend, AnAmendInThePreOpenKeepsWhatTheOrderHasFilled)
{
  Venue<TypeParam> v;
  restFilled(v, 30);
  v.admin(AdminAction::BeginPreOpen);
  EXPECT_EQ(v.send(amend(101, 60)), modified(101, 60, false, 30));
  EXPECT_EQ(v.find()->cumQty, qty(30));
}

// The band is 90 to 110, and the auction has no use for it until it uncrosses.
TYPED_TEST(VenueAmend, APriceOutsideTheBandIsTakenInThePreOpenLikeANewOrder)
{
  Venue<TypeParam> v{luldCfg()};
  lastTradeAt100(v);
  v.rest();
  v.admin(AdminAction::BeginPreOpen);
  EXPECT_EQ(v.askNew(Side::SELL, 89, 10), RejectReason::None);
  EXPECT_EQ(v.send(amend(89, 10)), modified(89, 10, false));
  EXPECT_EQ(v.price(), 89);
  EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::AuctionPreOpen);
}

TYPED_TEST(VenueAmend, AReduceOnlyOrderRaisedInThePreOpenIsCutToThePosition)
{
  Venue<TypeParam> v{perpCfg()};
  restReduceOnly(v);
  v.admin(AdminAction::BeginPreOpen);
  EXPECT_EQ(v.send(amend(0, 500)), modified(105, 10, false));
  EXPECT_EQ(v.open(), 10);
}

// ---- what still ends the order --------------------------------------------

TYPED_TEST(VenueAmend, ThePositionCapAndMissingFundsStillEndTheOrder)
{
  SymbolConfig c = perpCfg();
  c.maxPositionQty = qty(20);
  Venue<TypeParam> perp{c};
  perp.rest();
  EXPECT_EQ(perp.send(amend(0, 21)), expected(OrderRejected{ORDER, SYM, RejectReason::PositionLimitExceeded,
                                                            OWNER, NAME, Quantity{}}));
  EXPECT_EQ(perp.queue(), std::vector<OrderId>{BEHIND});
  EXPECT_TRUE(perp.reserved(OWNER, QUOTE, 0));

  Venue<TypeParam> spot;
  spot.rest();
  EXPECT_EQ(spot.send(amend(0, 1001)),
            expected(OrderRejected{ORDER, SYM, RejectReason::InsufficientFunds, OWNER, NAME, Quantity{}}));
  EXPECT_EQ(spot.queue(), std::vector<OrderId>{BEHIND});
  EXPECT_TRUE(spot.reserved(OWNER, BASE, 0));
}

}  // namespace
