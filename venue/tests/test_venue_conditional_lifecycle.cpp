/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The life of a conditional order from the moment it is sent to the moment its
// id is free again: which cancels take it, which limits it is held to and when,
// what happens to it at the open-order cap, and what is left of it afterwards.
//
// Every event is compared as a line of text with all its fields, so a report
// with the wrong owner, name or quantity fails as surely as a missing one.

#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE = 999;

// The account under test, another one with orders of its own, and two that make
// the market.
constexpr uint64_t OWNER = 1;
constexpr uint64_t OTHER = 2;
constexpr uint64_t MARKET = 3;
constexpr uint64_t TAKER = 4;

constexpr int64_t DEADLINE = 1'000'000;
constexpr int64_t HOLD_WINDOW = 10'000;
constexpr uint64_t GROUP = 5;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Amount quote(double v) { return amountOf(Volume::fromDouble(v)); }

using Lines = std::vector<std::string>;

class Show
{
 public:
  static std::string line(const OutboundEvent& e)
  {
    Show show;
    show.s_ << std::setprecision(15);
    std::visit(show, e);
    return show.s_.str();
  }

  void operator()(const OrderAccepted& e)
  {
    order("accepted ", e);
    s_ << ' ' << side(e.side) << ' ' << num(e.leavesQty) << " @ " << num(e.price)
       << (e.restingOnBook ? " resting" : " waiting") << ", filled " << num(e.cumQty);
  }
  void operator()(const OrderRejected& e)
  {
    order("rejected ", e);
    s_ << ' ' << toString(e.reason) << ", filled " << num(e.cumQty);
  }
  void operator()(const Trade& e)
  {
    symbol(e.symbol);
    s_ << "trade " << e.tradeId << ": " << num(e.quantity) << " @ " << num(e.price) << ", maker "
       << e.makerId << '/' << e.makerAccount << ", taker " << e.takerId << '/' << e.takerAccount
       << ' ' << side(e.takerSide);
  }
  void operator()(const OrderExecuted& e)
  {
    order("executed ", e);
    s_ << ' ' << num(e.lastQty) << " @ " << num(e.lastPx) << (e.aggressor ? " taker" : " maker")
       << ", leaves " << num(e.leavesQty) << ", shown " << num(e.displayLeaves) << ", filled "
       << num(e.cumQty) << (e.complete ? ", done" : "");
  }
  void operator()(const OrderCanceled& e)
  {
    order("canceled ", e);
    s_ << ' ' << toString(e.reason) << ", leaves " << num(e.leavesQty) << ", filled "
       << num(e.cumQty);
  }
  void operator()(const OrderModified& e)
  {
    order("modified ", e);
    s_ << ' ' << num(e.leavesQty) << " @ " << num(e.price) << (e.priorityKept ? " in place" : " at the tail")
       << ", filled " << num(e.cumQty);
  }
  void operator()(const OrderTriggered& e)
  {
    symbol(e.symbol);
    s_ << "triggered " << e.id << '/' << e.account << " at " << num(e.refPrice);
  }
  void operator()(const FillHeld& e)
  {
    symbol(e.symbol);
    s_ << "held " << e.heldId << ": " << num(e.qty) << " @ " << num(e.price) << ", maker "
       << e.makerId << '/' << e.makerAccount << " shows " << num(e.makerDisplayAfter) << ", taker "
       << e.takerId << '/' << e.takerAccount << '/' << e.clientOrderId << ' ' << side(e.takerSide)
       << ", filled " << num(e.cumQty);
  }
  void operator()(const FillRejected& e)
  {
    symbol(e.symbol);
    s_ << "hold refused " << e.heldId << ": " << num(e.qty) << " @ " << num(e.price) << ", maker "
       << e.makerId << '/' << e.makerAccount << ", taker " << e.takerId << '/' << e.takerAccount
       << '/' << e.clientOrderId << ", filled " << num(e.cumQty);
  }
  void operator()(const MmpTriggered& e)
  {
    symbol(e.symbol);
    s_ << "protection of " << e.accountId;
  }
  void operator()(const Liquidation& e)
  {
    symbol(e.symbol);
    s_ << "liquidation of " << e.account << ": " << num(e.qty) << " @ " << num(e.price)
       << (e.bankrupt ? " bankrupt" : "") << (e.adl ? " adl" : "");
  }
  void operator()(const TradingStatusChanged& e)
  {
    symbol(e.symbol);
    s_ << "status " << static_cast<int>(e.status) << " because " << static_cast<int>(e.reason);
  }
  void operator()(const DerivativesUpdated& e)
  {
    symbol(e.symbol);
    s_ << "mark " << num(e.mark) << ", open " << num(e.openInterest);
  }
  void operator()(const CancelRejected& e)
  {
    symbol(e.symbol);
    s_ << (e.wasReplace ? "amend" : "cancel") << " refused " << e.id << '/' << e.account << ' '
       << toString(e.reason);
  }
  template <class T>
  void operator()(const T&)
  {
    s_ << "an event this file does not expect";
  }

 private:
  template <class E>
  void order(const char* what, const E& e)
  {
    symbol(e.symbol);
    s_ << what << e.id << '/' << e.account << '/' << e.clientOrderId;
  }
  void symbol(SymbolId s)
  {
    if (s != SYM)
    {
      s_ << "ON SYMBOL " << s << ": ";
    }
  }
  static const char* side(Side s) { return s == Side::BUY ? "buy" : "sell"; }
  template <class Fixed>
  static double num(Fixed v)
  {
    return static_cast<double>(v.raw()) / 1e8;
  }

  std::ostringstream s_;
};

template <class Book>
Book emptyBook()
{
  return Book{};
}
template <>
LadderBook emptyBook<LadderBook>()
{
  return LadderBook{LadderBook::Config{0, px(0.01).raw(), 100001, 1024}};
}

SymbolConfig spot()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(1.0);
  c.maxPrice = px(1000.0);
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  return c;
}

SymbolConfig perp()
{
  SymbolConfig c = spot();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  c.maintenanceMarginBps = 500;
  return c;
}

SymbolConfig withLastLook(SymbolConfig c)
{
  c.lastLookWindowNs = DurationNs{HOLD_WINDOW};
  return c;
}

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct,
               TimeInForce tif = TimeInForce::GTC)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.tif = tif;
  o.accountId = acct;
  o.clientOrderId = 1000 + id;
  return o;
}

constexpr OrderType EVERY_STOP[] = {OrderType::STOP_MARKET, OrderType::STOP_LIMIT,
                                    OrderType::TAKE_PROFIT_MARKET, OrderType::TAKE_PROFIT_LIMIT,
                                    OrderType::TRAILING_STOP};

const char* nameOf(OrderType t)
{
  switch (t)
  {
    case OrderType::STOP_MARKET:
      return "stop market";
    case OrderType::STOP_LIMIT:
      return "stop limit";
    case OrderType::TAKE_PROFIT_MARKET:
      return "take-profit market";
    case OrderType::TAKE_PROFIT_LIMIT:
      return "take-profit limit";
    default:
      return "trailing stop";
  }
}

bool hasLimitPrice(OrderType t)
{
  return t == OrderType::STOP_LIMIT || t == OrderType::TAKE_PROFIT_LIMIT;
}

// `trigger` is the offset of a trailing stop.
NewOrder stop(OrderType type, OrderId id, Side s, double q, double trigger, uint64_t acct,
              double limitPrice = 0)
{
  NewOrder o = limit(id, s, limitPrice, q, acct);
  o.type = type;
  (type == OrderType::TRAILING_STOP ? o.trailingOffset : o.triggerPrice) = px(trigger);
  return o;
}

NewOrder dated(NewOrder o)
{
  o.tif = TimeInForce::GTD;
  o.expiryNs = SeqNanos::fromRaw(DEADLINE);
  return o;
}

NewOrder grouped(NewOrder o)
{
  o.ocoGroup = GROUP;
  return o;
}

NewOrder lastLook(NewOrder o)
{
  o.lastLook = true;
  return o;
}

// The id a second time. The client's own name for the order has to be new.
NewOrder reused(NewOrder o)
{
  o.clientOrderId = 2000 + o.id;
  return o;
}

LastLookDecision decide(uint64_t held, bool accept)
{
  return LastLookDecision{held, SYM, accept, {}, MARKET};
}

CancelOrder cancel(OrderId id) { return CancelOrder{id, SYM, {}, OWNER}; }

enum class Scope
{
  Symbol,
  Account,
};
constexpr Scope BOTH_SCOPES[] = {Scope::Symbol, Scope::Account};

const char* nameOf(Scope s) { return s == Scope::Symbol ? "of the symbol" : "of the account"; }

// An engine with its ledger, and what it answers.
template <class Book>
struct Desk
{
  Ledger led;
  Lines ev;
  MatchingEngine<Book> eng;
  int64_t now{1000};
  OrderId nextPrint{500};

  explicit Desk(const SymbolConfig& c, bool funded = true)
      : eng(c, [this](const OutboundEvent& e)
            { ev.push_back(Show::line(e)); }, emptyBook<Book>())
  {
    if (funded)
    {
      for (uint64_t acct : {OWNER, OTHER, MARKET, TAKER})
      {
        led.deposit(acct, QUOTE, quote(10000));
        led.deposit(acct, BASE, amountOf(qty(1000)));
      }
    }
    eng.setLedger(&led, VENUE);
  }

  // What the venue answered to this command alone.
  template <class Cmd>
  Lines send(const Cmd& cmd)
  {
    ev.clear();
    eng.submit(InboundCommand{cmd}, ++now);
    return ev;
  }

  Lines waitUntil(int64_t ts)
  {
    now = ts - 1;
    return send(TimeTick{SYM});
  }

  // Two strangers trade one lot at this price. Returns what that set off.
  Lines print(double price)
  {
    const OrderId id = nextPrint;
    nextPrint += 2;
    const Lines rests = send(limit(id, Side::SELL, price, 1, MARKET));
    EXPECT_TRUE(rests.size() == 1 && rests[0].starts_with("accepted")) << rests[0];
    Lines all = send(limit(id + 1, Side::BUY, price, 1, TAKER));
    if (all.size() < 3)
    {
      ADD_FAILURE() << "no trade at " << price;
      return all;
    }
    EXPECT_NE(all[0].find("maker " + std::to_string(id) + "/3"), std::string::npos) << all[0];
    return Lines(all.begin() + 3, all.end());
  }

  void setSizeLimit(Scope scope, Quantity maxQty, Volume maxNotional)
  {
    if (scope == Scope::Symbol)
    {
      SetRiskLimits r;
      r.symbol = SYM;
      r.fields = RiskLimitField::RiskFatFinger;
      r.maxOrderQty = maxQty;
      r.maxOrderNotional = maxNotional;
      send(r);
      return;
    }
    SetAccountRiskLimits r;
    r.symbol = SYM;
    r.fields = AccountRiskLimitField::AccountRiskFatFinger;
    r.account = OWNER;
    r.maxOrderQty = maxQty;
    r.maxOrderNotional = maxNotional;
    send(r);
  }

  void setCap(Scope scope, uint32_t cap)
  {
    if (scope == Scope::Symbol)
    {
      SetRiskLimits r;
      r.symbol = SYM;
      r.fields = RiskLimitField::RiskMaxOpenOrders;
      r.maxOpenOrders = cap;
      send(r);
      return;
    }
    SetAccountRiskLimits r;
    r.symbol = SYM;
    r.fields = AccountRiskLimitField::AccountRiskMaxOpenOrders;
    r.account = OWNER;
    r.maxOpenOrders = cap;
    send(r);
  }

  std::vector<OrderId> resting(uint64_t acct = OWNER) const
  {
    std::vector<OrderId> ids;
    for (const auto& o : eng.snapshotAccount(acct).openOrders)
    {
      ids.push_back(o.id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
  }

  std::vector<OrderId> waiting(uint64_t acct = OWNER) const
  {
    std::vector<OrderId> ids;
    for (const auto& o : eng.snapshotAccount(acct).pendingStops)
    {
      ids.push_back(o.id);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
  }

  double available(AssetId asset = QUOTE, uint64_t acct = OWNER) const
  {
    return static_cast<double>(led.available(acct, asset)) / 1e8;
  }
  double reserved(AssetId asset = QUOTE, uint64_t acct = OWNER) const
  {
    return static_cast<double>(led.reserved(acct, asset)) / 1e8;
  }
};

using Ids = std::vector<OrderId>;

// The answer to a stop that was taken and waits.
std::string takenLine(const NewOrder& o)
{
  return Show::line(OrderAccepted{o.id, SYM, o.side, o.triggerPrice, o.quantity, false, Quantity{},
                                  o.accountId, o.clientOrderId, Quantity{}});
}

Lines linesAbout(const Lines& all, OrderId id)
{
  const std::string tag = ' ' + std::to_string(id) + '/';
  Lines out;
  for (const std::string& l : all)
  {
    if (l.find(tag) != std::string::npos)
    {
      out.push_back(l);
    }
  }
  return out;
}

// ---- the three cancels that take everything an account has ----------------

// The owner is long, works two orders, one of them partly filled, and has a stop
// of every type; another account has an order and two stops at the same prices.
// The ids are mixed, so that an order of events that follows anything but the
// rule shows.
void openBusyDesk(Desk<MatchingBook>& d)
{
  d.send(limit(1, Side::SELL, 100, 10, MARKET));
  d.send(limit(2, Side::BUY, 100, 10, OWNER));
  d.send(limit(50, Side::SELL, 101, 4, OWNER));
  d.send(limit(3, Side::BUY, 101, 1, MARKET));
  d.send(limit(40, Side::BUY, 80, 1, OWNER));
  d.send(limit(41, Side::SELL, 130, 1, OTHER));

  d.send(stop(OrderType::TAKE_PROFIT_MARKET, 60, Side::SELL, 3, 120, OWNER));
  d.send(stop(OrderType::STOP_MARKET, 21, Side::SELL, 1, 85, OWNER));
  d.send(stop(OrderType::STOP_LIMIT, 5, Side::SELL, 2, 86, OWNER, 84));
  d.send(stop(OrderType::TRAILING_STOP, 33, Side::SELL, 5, 16, OWNER));
  d.send(stop(OrderType::TAKE_PROFIT_LIMIT, 7, Side::SELL, 4, 121, OWNER, 119));
  d.send(stop(OrderType::STOP_MARKET, 22, Side::SELL, 1, 85, OTHER));
  d.send(stop(OrderType::TAKE_PROFIT_MARKET, 61, Side::SELL, 1, 120, OTHER));

  ASSERT_EQ(d.resting(), (Ids{40, 50}));
  ASSERT_EQ(d.waiting(), (Ids{5, 7, 21, 33, 60}));
  ASSERT_EQ(d.waiting(OTHER), (Ids{22, 61}));
}

Lines stopCancels(const std::string& reason)
{
  return {"canceled 5/1/1005 " + reason + ", leaves 2, filled 0",
          "canceled 7/1/1007 " + reason + ", leaves 4, filled 0",
          "canceled 21/1/1021 " + reason + ", leaves 1, filled 0",
          "canceled 33/1/1033 " + reason + ", leaves 5, filled 0",
          "canceled 60/1/1060 " + reason + ", leaves 3, filled 0"};
}

// Every price a stop of the owner waited for trades, and only the other
// account's stops fire.
void expectOnlyTheOtherAccountFires(Desk<MatchingBook>& d)
{
  EXPECT_EQ(d.resting(), Ids{});
  EXPECT_EQ(d.waiting(), Ids{});
  EXPECT_EQ(d.resting(OTHER), Ids{41});
  EXPECT_EQ(d.waiting(OTHER), (Ids{22, 61}));
  const int64_t position = d.eng.positionQty(OWNER);
  EXPECT_EQ(d.print(122), (Lines{"triggered 61/2 at 122",
                                 "canceled 61/2/1061 MarketResidual, leaves 1, filled 0"}));
  EXPECT_EQ(d.print(81), (Lines{"triggered 22/2 at 81",
                                "canceled 22/2/1022 MarketResidual, leaves 1, filled 0"}));
  EXPECT_EQ(d.eng.positionQty(OWNER), position);
}

TEST(VenueConditionalLifecycle, MassCancelTakesTheOrdersAndThenTheStopsOfTheAccount)
{
  Desk<MatchingBook> d(perp());
  openBusyDesk(d);
  EXPECT_EQ(d.reserved(), 90 + 30.3 + 8);

  Lines expected{"canceled 40/1/1040 UserRequested, leaves 1, filled 0",
                 "canceled 50/1/1050 UserRequested, leaves 3, filled 1"};
  const Lines stops = stopCancels("UserRequested");
  expected.insert(expected.end(), stops.begin(), stops.end());
  EXPECT_EQ(d.send(MassCancel{OWNER, SYM}), expected);

  EXPECT_EQ(d.eng.positionQty(OWNER), qty(9).raw());
  EXPECT_EQ(d.reserved(), 90);  // the position's margin alone
  EXPECT_EQ(d.available(), 10001 - 90);
  EXPECT_EQ(d.send(MassCancel{OWNER, SYM}), Lines{});
  expectOnlyTheOtherAccountFires(d);
}

TEST(VenueConditionalLifecycle, MassCancelOnEverySymbolTakesTheStopsAndOnAnotherOneDoesNot)
{
  Desk<MatchingBook> d(spot());
  d.print(100);
  d.send(stop(OrderType::STOP_MARKET, 7, Side::SELL, 2, 90, OWNER));
  EXPECT_EQ(d.send(MassCancel{OWNER, SYM + 1}), Lines{});
  EXPECT_EQ(d.waiting(), Ids{7});
  EXPECT_EQ(d.send(MassCancel{OWNER, 0}),
            Lines{"canceled 7/1/1007 UserRequested, leaves 2, filled 0"});
  EXPECT_EQ(d.waiting(), Ids{});
}

TEST(VenueConditionalLifecycle, ProtectionTakesTheOrdersAndThenTheStopsOfTheAccount)
{
  Desk<MatchingBook> d(perp());
  openBusyDesk(d);
  d.eng.setMmp(OWNER, qty(2), DurationNs{1'000'000'000});

  Lines expected{"trade 3: 2 @ 101, maker 50/1, taker 70/3 buy",
                 "executed 50/1/1050 2 @ 101 maker, leaves 1, shown 1, filled 3",
                 "executed 70/3/1070 2 @ 101 taker, leaves 0, shown 0, filled 2, done",
                 "canceled 40/1/1040 UserRequested, leaves 1, filled 0",
                 "canceled 50/1/1050 UserRequested, leaves 1, filled 3"};
  const Lines stops = stopCancels("UserRequested");
  expected.insert(expected.end(), stops.begin(), stops.end());
  expected.push_back("protection of 1");
  EXPECT_EQ(d.send(limit(70, Side::BUY, 101, 2, MARKET)), expected);

  EXPECT_EQ(d.eng.positionQty(OWNER), qty(7).raw());
  EXPECT_EQ(d.reserved(), 70);
  expectOnlyTheOtherAccountFires(d);
}

TEST(VenueConditionalLifecycle, LiquidationTakesTheOrdersAndThenTheStopsOfTheAccount)
{
  Desk<MatchingBook> d(perp());
  openBusyDesk(d);

  Lines expected{"canceled 40/1/1040 Liquidation, leaves 1, filled 0",
                 "canceled 50/1/1050 Liquidation, leaves 3, filled 1"};
  const Lines stops = stopCancels("Liquidation");
  expected.insert(expected.end(), stops.begin(), stops.end());
  expected.push_back("liquidation of 1: 9 @ 91");
  expected.push_back("mark 91, open 0");
  EXPECT_EQ(d.send(SetMark{SYM, {}, px(91)}), expected);

  EXPECT_EQ(d.eng.positionQty(OWNER), 0);
  EXPECT_EQ(d.reserved(), 0);
  EXPECT_EQ(d.available(), 10001 - 81);
  expectOnlyTheOtherAccountFires(d);
  EXPECT_EQ(d.eng.positionQty(OWNER), 0);
}

// The stop that trips the protection has traded and rests: it goes with the
// resting orders, the ones that still wait after them.
TEST(VenueConditionalLifecycle, ProtectionTrippedByAFiringStopTakesWhatIsLeftOfIt)
{
  Desk<MatchingBook> d(perp());
  d.print(100);
  d.eng.setMmp(OWNER, qty(2), DurationNs{1'000'000'000});
  d.send(limit(8, Side::BUY, 94, 2, MARKET));
  d.send(limit(40, Side::SELL, 130, 1, OWNER));
  d.send(stop(OrderType::STOP_LIMIT, 45, Side::SELL, 3, 95, OWNER, 93));
  d.send(stop(OrderType::STOP_MARKET, 30, Side::SELL, 4, 60, OWNER));
  d.send(stop(OrderType::TRAILING_STOP, 20, Side::SELL, 6, 50, OWNER));
  d.send(stop(OrderType::STOP_MARKET, 31, Side::SELL, 1, 60, OTHER));

  EXPECT_EQ(d.print(95),
            (Lines{"triggered 45/1 at 95", "trade 3: 2 @ 94, maker 8/3, taker 45/1 sell",
                   "executed 8/3/1008 2 @ 94 maker, leaves 0, shown 0, filled 2, done",
                   "executed 45/1/1045 2 @ 94 taker, leaves 1, shown 1, filled 2",
                   "accepted 45/1/1045 sell 1 @ 93 resting, filled 2",
                   "canceled 40/1/1040 UserRequested, leaves 1, filled 0",
                   "canceled 45/1/1045 UserRequested, leaves 1, filled 2",
                   "canceled 20/1/1020 UserRequested, leaves 6, filled 0",
                   "canceled 30/1/1030 UserRequested, leaves 4, filled 0", "protection of 1"}));
  EXPECT_EQ(d.waiting(OTHER), Ids{31});
  EXPECT_EQ(d.print(50), (Lines{"triggered 31/2 at 50",
                                "canceled 31/2/1031 MarketResidual, leaves 1, filled 0"}));
  EXPECT_EQ(d.eng.positionQty(OWNER), qty(-2).raw());
  EXPECT_EQ(d.reserved(), 2 * 9.4);
}

// The protection acts once the command is through: a stop that the tripping trade
// itself sets off has traded by then.
TEST(VenueConditionalLifecycle, AStopSetOffByTheTradeThatTripsTheProtectionTradesFirst)
{
  Desk<MatchingBook> d(perp());
  d.print(100);
  d.eng.setMmp(OWNER, qty(1), DurationNs{1'000'000'000});
  d.send(limit(8, Side::BUY, 94, 2, MARKET));
  d.send(limit(40, Side::BUY, 95, 1, OWNER));
  d.send(stop(OrderType::STOP_LIMIT, 45, Side::SELL, 2, 95, OWNER, 93));
  d.send(stop(OrderType::STOP_LIMIT, 30, Side::SELL, 4, 60, OWNER, 59));

  EXPECT_EQ(d.send(limit(9, Side::SELL, 95, 1, TAKER)),
            (Lines{"trade 2: 1 @ 95, maker 40/1, taker 9/4 sell",
                   "executed 40/1/1040 1 @ 95 maker, leaves 0, shown 0, filled 1, done",
                   "executed 9/4/1009 1 @ 95 taker, leaves 0, shown 0, filled 1, done",
                   "triggered 45/1 at 95", "trade 3: 2 @ 94, maker 8/3, taker 45/1 sell",
                   "executed 8/3/1008 2 @ 94 maker, leaves 0, shown 0, filled 2, done",
                   "executed 45/1/1045 2 @ 94 taker, leaves 0, shown 0, filled 2, done",
                   "canceled 30/1/1030 UserRequested, leaves 4, filled 0", "protection of 1"}));
  EXPECT_EQ(d.waiting(), Ids{});
  EXPECT_EQ(d.eng.positionQty(OWNER), qty(-1).raw());
}

// The mark that fires a stop also liquidates what the stop did not sell.
TEST(VenueConditionalLifecycle, LiquidationTakesWhatIsLeftOfAStopTheSameMarkFired)
{
  SymbolConfig c = perp();
  c.triggerRef = TriggerRef::Mark;
  Desk<MatchingBook> d(c);
  d.send(limit(1, Side::SELL, 100, 10, MARKET));
  d.send(limit(2, Side::BUY, 100, 10, OWNER));
  d.send(limit(3, Side::BUY, 93, 4, MARKET));
  d.send(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 10, 95, OWNER, 93));
  d.send(stop(OrderType::STOP_MARKET, 6, Side::SELL, 5, 80, OWNER));

  EXPECT_EQ(d.send(SetMark{SYM, {}, px(91)}),
            (Lines{"triggered 7/1 at 91", "trade 2: 4 @ 93, maker 3/3, taker 7/1 sell",
                   "executed 3/3/1003 4 @ 93 maker, leaves 0, shown 0, filled 4, done",
                   "executed 7/1/1007 4 @ 93 taker, leaves 6, shown 6, filled 4",
                   "accepted 7/1/1007 sell 6 @ 93 resting, filled 4",
                   "canceled 7/1/1007 Liquidation, leaves 6, filled 4",
                   "canceled 6/1/1006 Liquidation, leaves 5, filled 0",
                   "liquidation of 1: 6 @ 91", "mark 91, open 0"}));
  EXPECT_EQ(d.reserved(), 0);
  EXPECT_EQ(linesAbout(d.send(SetMark{SYM, {}, px(79)}), 6), Lines{});
  EXPECT_EQ(d.eng.positionQty(OWNER), 0);
}

// ---- size limits ----------------------------------------------------------

TEST(VenueConditionalLifecycle, EveryStopIsHeldToTheOrderQuantityLimit)
{
  const int64_t max = qty(10).raw();
  for (Scope scope : BOTH_SCOPES)
  {
    for (OrderType type : EVERY_STOP)
    {
      SCOPED_TRACE(std::string(nameOf(type)) + ", limit " + nameOf(scope));
      Desk<MatchingBook> d(spot());
      d.setSizeLimit(scope, Quantity::fromRaw(max), Volume{});
      NewOrder under = stop(type, 7, Side::SELL, 0, 90, OWNER, 80);
      under.quantity = Quantity::fromRaw(max - 1);
      NewOrder equal = stop(type, 8, Side::SELL, 10, 90, OWNER, 80);
      NewOrder over = stop(type, 9, Side::SELL, 0, 90, OWNER, 80);
      over.quantity = Quantity::fromRaw(max + 1);

      EXPECT_EQ(d.send(under), Lines{takenLine(under)});
      EXPECT_EQ(d.send(equal), Lines{takenLine(equal)});
      EXPECT_EQ(d.send(over), Lines{"rejected 9/1/1009 OrderTooLarge, filled 0"});
      EXPECT_EQ(d.waiting(), (Ids{7, 8}));
    }
  }
}

// The trigger is half the limit price: measured at the trigger, the refused
// order would fit.
TEST(VenueConditionalLifecycle, AStopWithALimitPriceIsHeldToTheNotionalLimitAtThatPrice)
{
  const int64_t max = qty(10).raw();
  for (Scope scope : BOTH_SCOPES)
  {
    for (OrderType type : {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT})
    {
      SCOPED_TRACE(std::string(nameOf(type)) + ", limit " + nameOf(scope));
      Desk<MatchingBook> d(spot());
      d.setSizeLimit(scope, Quantity{}, Volume::fromDouble(1000));
      NewOrder under = stop(type, 7, Side::BUY, 0, 50, OWNER, 100);
      under.quantity = Quantity::fromRaw(max - 1);
      NewOrder equal = stop(type, 8, Side::BUY, 10, 50, OWNER, 100);
      NewOrder over = stop(type, 9, Side::BUY, 0, 50, OWNER, 100);
      over.quantity = Quantity::fromRaw(max + 1);

      EXPECT_EQ(d.send(under), Lines{takenLine(under)});
      EXPECT_EQ(d.send(equal), Lines{takenLine(equal)});
      EXPECT_EQ(d.send(over), Lines{"rejected 9/1/1009 OrderTooLarge, filled 0"});
      EXPECT_EQ(d.waiting(), (Ids{7, 8}));
    }
  }
}

// It becomes a market order, which has no price to measure by. A price that came
// with it means nothing.
TEST(VenueConditionalLifecycle, AStopThatFiresAMarketOrderHasNoNotional)
{
  for (Scope scope : BOTH_SCOPES)
  {
    for (OrderType type :
         {OrderType::STOP_MARKET, OrderType::TAKE_PROFIT_MARKET, OrderType::TRAILING_STOP})
    {
      SCOPED_TRACE(std::string(nameOf(type)) + ", limit " + nameOf(scope));
      Desk<MatchingBook> d(spot());
      d.setSizeLimit(scope, Quantity{}, Volume::fromDouble(1000));
      const NewOrder bare = stop(type, 7, Side::SELL, 500, 90, OWNER);
      const NewOrder priced = stop(type, 8, Side::SELL, 500, 90, OWNER, 80);
      EXPECT_EQ(d.send(bare), Lines{takenLine(bare)});
      EXPECT_EQ(d.send(priced), Lines{takenLine(priced)});
      EXPECT_EQ(d.waiting(), (Ids{7, 8}));
    }
  }
}

TEST(VenueConditionalLifecycle, TheTighterSizeLimitBindsAStopAndOnlyItsOwnAccount)
{
  for (Scope tight : BOTH_SCOPES)
  {
    SCOPED_TRACE(std::string("tighter limit ") + nameOf(tight));
    const Scope loose = tight == Scope::Symbol ? Scope::Account : Scope::Symbol;
    Desk<MatchingBook> d(spot());
    d.setSizeLimit(loose, qty(10), Volume::fromDouble(1000));
    d.setSizeLimit(tight, qty(5), Volume::fromDouble(400));
    EXPECT_EQ(d.send(stop(OrderType::STOP_MARKET, 7, Side::SELL, 6, 90, OWNER)),
              Lines{"rejected 7/1/1007 OrderTooLarge, filled 0"});
    EXPECT_EQ(d.send(stop(OrderType::STOP_LIMIT, 8, Side::SELL, 5, 90, OWNER, 81)),
              Lines{"rejected 8/1/1008 OrderTooLarge, filled 0"});
    const NewOrder fits = stop(OrderType::STOP_LIMIT, 9, Side::SELL, 5, 90, OWNER, 80);
    EXPECT_EQ(d.send(fits), Lines{takenLine(fits)});

    const NewOrder others = stop(OrderType::STOP_MARKET, 10, Side::SELL, 6, 90, OTHER);
    EXPECT_EQ(d.send(others),
              Lines{tight == Scope::Account ? takenLine(others)
                                            : "rejected 10/2/1010 OrderTooLarge, filled 0"});
  }
}

TEST(VenueConditionalLifecycle, ALimitTightenedAfterAStopWasSentDoesNotStopItFiring)
{
  for (OrderType type : EVERY_STOP)
  {
    SCOPED_TRACE(nameOf(type));
    const bool up = type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TAKE_PROFIT_LIMIT;
    Desk<MatchingBook> d(spot());
    d.print(100);
    d.send(limit(8, Side::BUY, 94, 5, MARKET));
    const double trigger = type == OrderType::TRAILING_STOP ? 5 : (up ? 105 : 95);
    const NewOrder o = stop(type, 7, Side::SELL, 5, trigger, OWNER, hasLimitPrice(type) ? 90 : 0);
    ASSERT_EQ(d.send(o), Lines{takenLine(o)});
    d.setSizeLimit(Scope::Symbol, qty(1), Volume::fromDouble(200));
    d.setSizeLimit(Scope::Account, qty(1), Volume::fromDouble(200));

    const std::string at = up ? "105" : "95";
    EXPECT_EQ(d.print(up ? 105 : 95),
              (Lines{"triggered 7/1 at " + at, "trade 3: 5 @ 94, maker 8/3, taker 7/1 sell",
                     "executed 8/3/1008 5 @ 94 maker, leaves 0, shown 0, filled 5, done",
                     "executed 7/1/1007 5 @ 94 taker, leaves 0, shown 0, filled 5, done"}));
  }
}

// ---- the open-order cap ---------------------------------------------------

template <class Book>
class VenueConditionalAtTheCap : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueConditionalAtTheCap, Books);

template <class Book>
class VenueConditionalOnBothBooks : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueConditionalOnBothBooks, Books);

// The owner is at a cap of one with a bid at 50, and a buy stop for three waits
// at 102 with a limit of 105.
template <class Book>
void waitAtTheCap(Desk<Book>& d, Scope scope)
{
  d.print(100);
  d.setCap(scope, 1);
  ASSERT_EQ(d.send(limit(40, Side::BUY, 50, 1, OWNER)),
            Lines{"accepted 40/1/1040 buy 1 @ 50 resting, filled 0"});
  const NewOrder o = stop(OrderType::STOP_LIMIT, 7, Side::BUY, 3, 102, OWNER, 105);
  ASSERT_EQ(d.send(o), Lines{takenLine(o)});
}

TYPED_TEST(VenueConditionalAtTheCap, AStopThatTradedNothingIsRejected)
{
  for (Scope scope : BOTH_SCOPES)
  {
    for (bool isPerp : {false, true})
    {
      SCOPED_TRACE(std::string(isPerp ? "perp" : "spot") + ", cap " + nameOf(scope));
      Desk<TypeParam> d(isPerp ? perp() : spot());
      waitAtTheCap(d, scope);
      const double forTheBid = isPerp ? 5 : 50;
      EXPECT_EQ(d.reserved(), forTheBid);

      EXPECT_EQ(d.print(102), (Lines{"triggered 7/1 at 102",
                                     "rejected 7/1/1007 TooManyOpenOrders, filled 0"}));
      EXPECT_EQ(d.reserved(), forTheBid);
      EXPECT_EQ(d.available(), 10000 - forTheBid);
      EXPECT_EQ(d.resting(), Ids{40});
      EXPECT_EQ(d.waiting(), Ids{});
      EXPECT_EQ(d.eng.book().bestBid(), px(50));
    }
  }
}

TYPED_TEST(VenueConditionalAtTheCap, AStopThatTradedAPartIsCanceledForTheRest)
{
  for (Scope scope : BOTH_SCOPES)
  {
    for (bool isPerp : {false, true})
    {
      SCOPED_TRACE(std::string(isPerp ? "perp" : "spot") + ", cap " + nameOf(scope));
      Desk<TypeParam> d(isPerp ? perp() : spot());
      waitAtTheCap(d, scope);
      d.send(limit(9, Side::SELL, 103, 1, OTHER));

      EXPECT_EQ(d.print(102),
                (Lines{"triggered 7/1 at 102", "trade 3: 1 @ 103, maker 9/2, taker 7/1 buy",
                       "executed 9/2/1009 1 @ 103 maker, leaves 0, shown 0, filled 1, done",
                       "executed 7/1/1007 1 @ 103 taker, leaves 2, shown 2, filled 1",
                       "canceled 7/1/1007 BookRefused, leaves 2, filled 1"}));
      // Spot pays for the lot; a perp posts its margin at the limit price.
      EXPECT_EQ(d.reserved(), isPerp ? 5 + 10.5 : 50);
      EXPECT_EQ(d.available(), 10000 - (isPerp ? 5 + 10.5 : 50 + 103));
      EXPECT_EQ(isPerp ? d.eng.positionQty(OWNER) : qty(d.available(BASE) - 1000).raw(),
                qty(1).raw());
      EXPECT_EQ(d.resting(), Ids{40});
      EXPECT_EQ(d.waiting(), Ids{});
      EXPECT_EQ(d.eng.book().bestBid(), px(50));
    }
  }
}

TYPED_TEST(VenueConditionalAtTheCap, AStopThatTradesInFullDoesNotMeetTheCap)
{
  for (Scope scope : BOTH_SCOPES)
  {
    for (bool isPerp : {false, true})
    {
      SCOPED_TRACE(std::string(isPerp ? "perp" : "spot") + ", cap " + nameOf(scope));
      Desk<TypeParam> d(isPerp ? perp() : spot());
      waitAtTheCap(d, scope);
      d.send(limit(9, Side::SELL, 103, 5, OTHER));

      EXPECT_EQ(d.print(102),
                (Lines{"triggered 7/1 at 102", "trade 3: 3 @ 103, maker 9/2, taker 7/1 buy",
                       "executed 9/2/1009 3 @ 103 maker, leaves 2, shown 2, filled 3",
                       "executed 7/1/1007 3 @ 103 taker, leaves 0, shown 0, filled 3, done"}));
      EXPECT_EQ(d.reserved(), isPerp ? 5 + 31.5 : 50);
      EXPECT_EQ(d.available(), 10000 - (isPerp ? 5 + 31.5 : 50 + 309));
      EXPECT_EQ(d.resting(), Ids{40});
    }
  }
}

// The seller's collateral is the base asset.
TYPED_TEST(VenueConditionalAtTheCap, ATakeProfitThatSellsIsHeldBackTheSameWay)
{
  for (double bid : {0.0, 1.0})
  {
    SCOPED_TRACE(bid);
    Desk<TypeParam> d(spot());
    d.print(100);
    d.setCap(Scope::Account, 1);
    d.send(limit(40, Side::SELL, 200, 1, OWNER));
    d.send(stop(OrderType::TAKE_PROFIT_LIMIT, 7, Side::SELL, 3, 102, OWNER, 99));
    if (bid > 0)
    {
      d.send(limit(9, Side::BUY, 99, bid, OTHER));
    }
    const Lines expected =
        bid > 0 ? Lines{"triggered 7/1 at 102", "trade 3: 1 @ 99, maker 9/2, taker 7/1 sell",
                        "executed 9/2/1009 1 @ 99 maker, leaves 0, shown 0, filled 1, done",
                        "executed 7/1/1007 1 @ 99 taker, leaves 2, shown 2, filled 1",
                        "canceled 7/1/1007 BookRefused, leaves 2, filled 1"}
                : Lines{"triggered 7/1 at 102", "rejected 7/1/1007 TooManyOpenOrders, filled 0"};
    EXPECT_EQ(d.print(102), expected);
    EXPECT_EQ(d.reserved(BASE), 1);
    EXPECT_EQ(d.available(BASE), 1000 - 1 - bid);
    EXPECT_EQ(d.available(), 10000 + 99 * bid);
    EXPECT_EQ(d.resting(), Ids{40});
    EXPECT_EQ(d.eng.book().bestAsk(), px(200));
  }
}

// What a market order does not fill is canceled anyway, at the cap or not.
TYPED_TEST(VenueConditionalAtTheCap, AStopThatFiresAMarketOrderEndsAsItAlwaysDoes)
{
  Desk<TypeParam> d(spot());
  d.print(100);
  d.setCap(Scope::Symbol, 1);
  d.send(limit(40, Side::BUY, 50, 1, OWNER));
  d.send(stop(OrderType::STOP_MARKET, 7, Side::BUY, 3, 102, OWNER));
  d.send(limit(9, Side::SELL, 103, 1, OTHER));
  EXPECT_EQ(d.print(102),
            (Lines{"triggered 7/1 at 102", "trade 3: 1 @ 103, maker 9/2, taker 7/1 buy",
                   "executed 9/2/1009 1 @ 103 maker, leaves 0, shown 0, filled 1, done",
                   "executed 7/1/1007 1 @ 103 taker, leaves 2, shown 2, filled 1",
                   "canceled 7/1/1007 MarketResidual, leaves 2, filled 1"}));
  EXPECT_EQ(d.reserved(), 50);
}

// One place is left and two stops fire together: the deeper in the money takes
// it.
TYPED_TEST(VenueConditionalAtTheCap, TheLastPlaceGoesToTheFirstStopToFire)
{
  Desk<TypeParam> d(spot());
  d.print(100);
  d.setCap(Scope::Symbol, 2);
  d.send(limit(40, Side::BUY, 50, 1, OWNER));
  d.send(stop(OrderType::STOP_LIMIT, 7, Side::BUY, 3, 102, OWNER, 101));
  d.send(stop(OrderType::STOP_LIMIT, 8, Side::BUY, 2, 101, OWNER, 100));
  EXPECT_EQ(d.print(102), (Lines{"triggered 8/1 at 102",
                                 "accepted 8/1/1008 buy 2 @ 100 resting, filled 0",
                                 "triggered 7/1 at 102",
                                 "rejected 7/1/1007 TooManyOpenOrders, filled 0"}));
  EXPECT_EQ(d.resting(), (Ids{8, 40}));
  EXPECT_EQ(d.reserved(), 50 + 200);
}

TYPED_TEST(VenueConditionalAtTheCap, TheTighterCapBindsAndZeroIsNone)
{
  struct Case
  {
    uint32_t symbol;
    uint32_t account;
    bool rests;
  };
  for (const Case& c : {Case{1, 0, false}, Case{0, 1, false}, Case{1, 5, false}, Case{5, 1, false},
                        Case{2, 5, true}, Case{5, 2, true}, Case{0, 0, true}})
  {
    SCOPED_TRACE("symbol " + std::to_string(c.symbol) + ", account " + std::to_string(c.account));
    Desk<TypeParam> d(spot());
    d.print(100);
    d.send(limit(40, Side::BUY, 50, 1, OWNER));
    d.send(stop(OrderType::STOP_LIMIT, 7, Side::BUY, 3, 102, OWNER, 101));
    d.setCap(Scope::Symbol, c.symbol);
    d.setCap(Scope::Account, c.account);
    EXPECT_EQ(d.print(102),
              (Lines{"triggered 7/1 at 102",
                     c.rests ? "accepted 7/1/1007 buy 3 @ 101 resting, filled 0"
                             : "rejected 7/1/1007 TooManyOpenOrders, filled 0"}));
  }
}

TYPED_TEST(VenueConditionalAtTheCap, ACapLoweredBelowTheCountHoldsAStopBack)
{
  for (Scope scope : BOTH_SCOPES)
  {
    SCOPED_TRACE(nameOf(scope));
    Desk<TypeParam> d(spot());
    d.print(100);
    d.send(limit(40, Side::BUY, 50, 1, OWNER));
    d.send(limit(41, Side::BUY, 51, 1, OWNER));
    d.send(limit(42, Side::BUY, 52, 1, OWNER));
    d.send(stop(OrderType::STOP_LIMIT, 7, Side::BUY, 3, 102, OWNER, 101));
    d.setCap(scope, 1);
    EXPECT_EQ(d.print(102),
              (Lines{"triggered 7/1 at 102", "rejected 7/1/1007 TooManyOpenOrders, filled 0"}));
    EXPECT_EQ(d.resting(), (Ids{40, 41, 42}));
  }
}

// Sent at the cap, fired under it.
TYPED_TEST(VenueConditionalAtTheCap, TheCapIsReadWhenTheStopFires)
{
  Desk<TypeParam> d(spot());
  waitAtTheCap(d, Scope::Symbol);
  d.send(cancel(40));
  EXPECT_EQ(d.print(102), (Lines{"triggered 7/1 at 102",
                                 "accepted 7/1/1007 buy 3 @ 105 resting, filled 0"}));
  EXPECT_EQ(d.reserved(), 315);
  EXPECT_EQ(d.send(limit(41, Side::BUY, 50, 1, OWNER)),
            Lines{"rejected 41/1/1041 TooManyOpenOrders, filled 0"});
}

TYPED_TEST(VenueConditionalAtTheCap, AWaitingStopDoesNotCountAndIsNotRefused)
{
  for (Scope scope : BOTH_SCOPES)
  {
    SCOPED_TRACE(nameOf(scope));
    Desk<TypeParam> d(spot());
    d.print(100);
    d.setCap(scope, 1);
    d.send(limit(60, Side::BUY, 49, 1, OTHER));
    OrderId id = 10;
    for (OrderType type : EVERY_STOP)
    {
      const NewOrder o = stop(type, id++, Side::BUY, 1, 40, OWNER, 30);
      const NewOrder waits = type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT
                                 ? stop(type, o.id, Side::SELL, 1, 40, OWNER, 30)
                                 : o;
      EXPECT_EQ(d.send(waits), Lines{takenLine(waits)});
    }
    EXPECT_EQ(d.send(limit(40, Side::BUY, 50, 1, OWNER)),
              Lines{"accepted 40/1/1040 buy 1 @ 50 resting, filled 0"});
    EXPECT_EQ(d.send(limit(41, Side::BUY, 50, 1, OWNER)),
              Lines{"rejected 41/1/1041 TooManyOpenOrders, filled 0"});
    for (OrderType type : EVERY_STOP)
    {
      const bool sells = type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT;
      const NewOrder o = stop(type, id++, sells ? Side::SELL : Side::BUY, 1, 40, OWNER, 30);
      EXPECT_EQ(d.send(o), Lines{takenLine(o)});
    }
    EXPECT_EQ(d.waiting().size(), 10u);
    EXPECT_EQ(d.reserved(), 50);
  }
}

// ---- what a stop leaves behind --------------------------------------------

// The stop's id is taken by an order without a deadline or a group. Then an
// order of the stop's old group trades and the stop's old deadline passes: the
// new order has nothing to do with either.
void expectTheIdIsFree(Desk<MatchingBook>& d)
{
  EXPECT_EQ(d.send(reused(limit(7, Side::BUY, 50, 1, OWNER))),
            Lines{"accepted 7/1/2007 buy 1 @ 50 resting, filled 0"});
  d.send(grouped(limit(30, Side::SELL, 105, 1, OWNER)));
  const Lines fill = d.send(limit(31, Side::BUY, 105, 1, MARKET));
  EXPECT_EQ(linesAbout(fill, 30).size(), 2u);  // the trade and the execution
  EXPECT_EQ(linesAbout(fill, 7), Lines{});
  EXPECT_EQ(linesAbout(d.waitUntil(std::max(d.now, DEADLINE) + 1), 7), Lines{});
  const RestingOrder* o = d.eng.book().find(7);
  ASSERT_NE(o, nullptr);
  EXPECT_EQ(o->leaves, qty(1));
}

struct WayOut
{
  const char* name;
  const char* reason;
  Lines (*take)(Desk<MatchingBook>&);
};

const WayOut WAYS_OUT_WHILE_WAITING[] = {
    {"cancel by id", "UserRequested", [](Desk<MatchingBook>& d)
     { return d.send(cancel(7)); }},
    {"mass cancel", "UserRequested", [](Desk<MatchingBook>& d)
     { return d.send(MassCancel{OWNER, SYM}); }},
    {"protection", "UserRequested", [](Desk<MatchingBook>& d)
     {
       d.eng.setMmp(OWNER, qty(1), DurationNs{1'000'000'000});
       const Lines out = d.send(limit(21, Side::BUY, 110, 1, MARKET));
       d.eng.setMmp(OWNER, qty(1000), DurationNs{1'000'000'000});
       return out;
     }},
    {"liquidation", "Liquidation", [](Desk<MatchingBook>& d)
     { return d.send(SetMark{SYM, {}, px(91)}); }},
    {"halt and cancel", "VenueHalt", [](Desk<MatchingBook>& d)
     {
       const Lines out = d.send(AdminCmd{SYM, AdminAction::HaltAndCancelAll});
       d.send(AdminCmd{SYM, AdminAction::Resume});
       return out;
     }},
    {"delisting", "VenueHalt", [](Desk<MatchingBook>& d)
     {
       const Lines out = d.send(AdminCmd{SYM, AdminAction::Delist});
       d.send(AdminCmd{SYM, AdminAction::Relist});
       d.send(AdminCmd{SYM, AdminAction::Resume});
       return out;
     }},
    {"expiry", "Expired", [](Desk<MatchingBook>& d)
     {
       EXPECT_EQ(d.waitUntil(DEADLINE - 1), Lines{});
       return d.waitUntil(DEADLINE);
     }},
    {"its sibling filled", "OcoTriggered", [](Desk<MatchingBook>& d)
     {
       d.send(cancel(20));
       return d.send(limit(21, Side::BUY, 120, 1, MARKET));
     }},
};

TEST(VenueConditionalLifecycle, AStopTakenWhileItWaitsIsReportedInFullAndFreesItsId)
{
  for (const WayOut& way : WAYS_OUT_WHILE_WAITING)
  {
    for (OrderType type : EVERY_STOP)
    {
      SCOPED_TRACE(std::string(nameOf(type)) + ", " + way.name);
      Desk<MatchingBook> d(perp());
      d.send(limit(1, Side::SELL, 100, 10, MARKET));
      d.send(limit(2, Side::BUY, 100, 10, OWNER));
      d.send(limit(20, Side::SELL, 110, 2, OWNER));
      d.send(grouped(limit(8, Side::SELL, 120, 1, OWNER)));
      const bool up = type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TAKE_PROFIT_LIMIT;
      const double trigger = type == OrderType::TRAILING_STOP ? 40 : (up ? 140 : 60);
      const NewOrder o = dated(grouped(stop(type, 7, Side::SELL, 3, trigger, OWNER, 55)));
      ASSERT_EQ(d.send(o), Lines{takenLine(o)});

      EXPECT_EQ(linesAbout(way.take(d), 7),
                Lines{std::string("canceled 7/1/1007 ") + way.reason + ", leaves 3, filled 0"});
      EXPECT_EQ(d.waiting(), Ids{});
      expectTheIdIsFree(d);
    }
  }
}

TEST(VenueConditionalLifecycle, AStopRefusedForItsSizeFreesItsId)
{
  Desk<MatchingBook> d(spot());
  d.print(100);
  d.setSizeLimit(Scope::Symbol, qty(2), Volume{});
  d.send(grouped(limit(8, Side::SELL, 120, 1, OWNER)));
  EXPECT_EQ(d.send(dated(grouped(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 95, OWNER, 93)))),
            Lines{"rejected 7/1/1007 OrderTooLarge, filled 0"});
  expectTheIdIsFree(d);
}

struct FiredOut
{
  const char* name;
  NewOrder order;
  double bid;  // what another account bids for at 94
  void (*arrange)(Desk<MatchingBook>&);
  Lines end;    // after the trigger
  bool traded;  // so its sibling went
};

NewOrder with(NewOrder o, TimeInForce tif)
{
  o.tif = tif;
  return o;
}

TEST(VenueConditionalLifecycle, AStopThatFiresAndDoesNotRestFreesItsId)
{
  const NewOrder limitStop = stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 95, OWNER, 93);
  const NewOrder marketStop = stop(OrderType::STOP_MARKET, 7, Side::SELL, 3, 95, OWNER);
  const NewOrder trailing = stop(OrderType::TRAILING_STOP, 7, Side::SELL, 3, 5, OWNER);
  NewOrder postOnly = limitStop;
  postOnly.postOnly = true;
  NewOrder reduceOnly = limitStop;
  reduceOnly.reduceOnly = true;
  NewOrder noSelfTrade = limitStop;
  noSelfTrade.stp = STPMode::CancelNewest;

  const auto nothing = [](Desk<MatchingBook>&) {};
  const auto atTheCap = [](Desk<MatchingBook>& d)
  { d.setCap(Scope::Account, 1); };

  const Lines tradedInFull{"trade 3: 3 @ 94, maker 9/2, taker 7/1 sell",
                           "executed 9/2/1009 3 @ 94 maker, leaves 0, shown 0, filled 3, done",
                           "executed 7/1/1007 3 @ 94 taker, leaves 0, shown 0, filled 3, done"};
  const Lines tradedAPart{"trade 3: 1 @ 94, maker 9/2, taker 7/1 sell",
                          "executed 9/2/1009 1 @ 94 maker, leaves 0, shown 0, filled 1, done",
                          "executed 7/1/1007 1 @ 94 taker, leaves 2, shown 2, filled 1"};
  const auto then = [](Lines l, const char* last)
  {
    l.push_back(last);
    return l;
  };

  const FiredOut ways[] = {
      {"limit, traded in full", dated(limitStop), 3, nothing, tradedInFull, true},
      {"market, traded in full", dated(marketStop), 3, nothing, tradedInFull, true},
      {"trailing, traded in full", dated(trailing), 3, nothing, tradedInFull, true},
      {"market, traded a part", dated(marketStop), 1, nothing,
       then(tradedAPart, "canceled 7/1/1007 MarketResidual, leaves 2, filled 1"), true},
      {"market, found nobody", dated(marketStop), 0, nothing, {"canceled 7/1/1007 MarketResidual, leaves 3, filled 0"}, false},
      {"immediate or cancel, found nobody", with(limitStop, TimeInForce::IOC), 0, nothing, {"canceled 7/1/1007 ImmediateOrCancelResidual, leaves 3, filled 0"}, false},
      {"fill or kill, too little", with(limitStop, TimeInForce::FOK), 1, nothing, {"rejected 7/1/1007 FillOrKillUnfulfillable, filled 0"}, false},
      {"post only, would cross", dated(postOnly), 1, nothing, {"rejected 7/1/1007 PostOnlyWouldCross, filled 0"}, false},
      {"at the cap, found nobody", dated(limitStop), 0, atTheCap, {"rejected 7/1/1007 TooManyOpenOrders, filled 0"}, false},
      {"at the cap, traded a part", dated(limitStop), 1, atTheCap,
       then(tradedAPart, "canceled 7/1/1007 BookRefused, leaves 2, filled 1"), true},
      {"cannot pay", dated(limitStop), 3, [](Desk<MatchingBook>& d)
       { d.led.debit(OWNER, QUOTE, d.led.available(OWNER, QUOTE)); },
       {"rejected 7/1/1007 InsufficientFunds, filled 0"},
       false},
      {"reduce only, nothing to reduce", dated(reduceOnly), 3, nothing, {"rejected 7/1/1007 InvalidQuantity, filled 0"}, false},
      {"would trade with itself", dated(noSelfTrade), 0, [](Desk<MatchingBook>& d)
       { d.send(limit(10, Side::BUY, 94, 3, OWNER)); },
       {"canceled 7/1/1007 SelfTradePrevention, leaves 3, filled 0"},
       false},
  };
  for (const FiredOut& way : ways)
  {
    SCOPED_TRACE(way.name);
    Desk<MatchingBook> d(perp());
    d.send(limit(1, Side::SELL, 100, 1, MARKET));
    d.send(limit(2, Side::BUY, 100, 1, TAKER));
    d.send(grouped(limit(8, Side::SELL, 120, 1, OWNER)));
    if (way.bid > 0)
    {
      d.send(limit(9, Side::BUY, 94, way.bid, OTHER));
    }
    ASSERT_EQ(d.send(grouped(way.order)), Lines{takenLine(way.order)});
    way.arrange(d);

    Lines expected{"triggered 7/1 at 95"};
    expected.insert(expected.end(), way.end.begin(), way.end.end());
    if (way.traded)
    {
      expected.push_back("canceled 8/1/1008 OcoTriggered, leaves 1, filled 0");
    }
    EXPECT_EQ(d.print(95), expected);
    EXPECT_EQ(d.eng.book().find(7), nullptr);
    EXPECT_EQ(d.eng.book().find(8) == nullptr, way.traded);

    d.setCap(Scope::Account, 0);
    d.led.deposit(OWNER, QUOTE, quote(10000));
    expectTheIdIsFree(d);
  }
}

// The last price is through the trigger already, so the command that brings the
// stop is the one that ends it.
TEST(VenueConditionalLifecycle, AStopThatFiresOnArrivalAndDoesNotRestFreesItsId)
{
  Desk<MatchingBook> d(spot());
  d.print(100);
  d.send(grouped(limit(8, Side::SELL, 120, 1, OWNER)));
  const NewOrder o = dated(grouped(stop(OrderType::STOP_MARKET, 7, Side::SELL, 3, 101, OWNER)));
  EXPECT_EQ(d.send(o), (Lines{takenLine(o), "triggered 7/1 at 100",
                              "canceled 7/1/1007 MarketResidual, leaves 3, filled 0"}));
  expectTheIdIsFree(d);
}

// ---- what a stop that rests keeps -----------------------------------------

// A sell stop for three with a deadline fires with nobody to trade with, and
// rests. Its sibling bids at 80.
void openFiredAndResting(Desk<MatchingBook>& d, OrderType type)
{
  const bool up = type == OrderType::TAKE_PROFIT_LIMIT;
  d.print(100);
  d.send(grouped(limit(8, Side::BUY, 80, 1, OWNER)));
  d.send(dated(grouped(stop(type, 7, Side::SELL, 3, up ? 104 : 95, OWNER, 93))));
  ASSERT_EQ(d.print(up ? 104 : 95),
            (Lines{up ? "triggered 7/1 at 104" : "triggered 7/1 at 95",
                   "accepted 7/1/1007 sell 3 @ 93 resting, filled 0"}));
}

constexpr OrderType LIMIT_STOPS[] = {OrderType::STOP_LIMIT, OrderType::TAKE_PROFIT_LIMIT};

TEST(VenueConditionalLifecycle, AFiredStopThatRestsExpiresAtItsDeadline)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<MatchingBook> d(spot());
    openFiredAndResting(d, type);
    EXPECT_EQ(d.waitUntil(DEADLINE - 1), Lines{});
    EXPECT_EQ(d.waitUntil(DEADLINE), Lines{"canceled 7/1/1007 Expired, leaves 3, filled 0"});
    EXPECT_EQ(d.reserved(BASE), 0);
    expectTheIdIsFree(d);
  }
}

TEST(VenueConditionalLifecycle, AFiredStopThatRestsLosesToItsSibling)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<MatchingBook> d(spot());
    openFiredAndResting(d, type);
    EXPECT_EQ(d.send(limit(9, Side::SELL, 80, 1, MARKET)),
              (Lines{"trade 3: 1 @ 80, maker 8/1, taker 9/3 sell",
                     "executed 8/1/1008 1 @ 80 maker, leaves 0, shown 0, filled 1, done",
                     "executed 9/3/1009 1 @ 80 taker, leaves 0, shown 0, filled 1, done",
                     "canceled 7/1/1007 OcoTriggered, leaves 3, filled 0"}));
    expectTheIdIsFree(d);
  }
}

TEST(VenueConditionalLifecycle, AFiredStopThatRestsAndFillsTakesItsSiblingOut)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<MatchingBook> d(spot());
    openFiredAndResting(d, type);
    EXPECT_EQ(d.send(limit(9, Side::BUY, 93, 1, MARKET)),
              (Lines{"trade 3: 1 @ 93, maker 7/1, taker 9/3 buy",
                     "executed 7/1/1007 1 @ 93 maker, leaves 2, shown 2, filled 1",
                     "executed 9/3/1009 1 @ 93 taker, leaves 0, shown 0, filled 1, done",
                     "canceled 8/1/1008 OcoTriggered, leaves 1, filled 0"}));
    EXPECT_EQ(d.waitUntil(DEADLINE), Lines{"canceled 7/1/1007 Expired, leaves 2, filled 1"});
    expectTheIdIsFree(d);
  }
}

TEST(VenueConditionalLifecycle, AFiredStopThatTradedAPartRestsUntilItsDeadline)
{
  Desk<MatchingBook> d(spot());
  d.print(100);
  d.send(grouped(limit(8, Side::BUY, 80, 1, OWNER)));
  d.send(limit(9, Side::BUY, 94, 1, MARKET));
  d.send(dated(grouped(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 95, OWNER, 93))));
  EXPECT_EQ(d.print(95), (Lines{"triggered 7/1 at 95", "trade 3: 1 @ 94, maker 9/3, taker 7/1 sell",
                                "executed 9/3/1009 1 @ 94 maker, leaves 0, shown 0, filled 1, done",
                                "executed 7/1/1007 1 @ 94 taker, leaves 2, shown 2, filled 1",
                                "accepted 7/1/1007 sell 2 @ 93 resting, filled 1",
                                "canceled 8/1/1008 OcoTriggered, leaves 1, filled 0"}));
  EXPECT_EQ(d.waitUntil(DEADLINE), Lines{"canceled 7/1/1007 Expired, leaves 2, filled 1"});
  expectTheIdIsFree(d);
}

// A sell stop for three that fires with nobody to trade with, and rests at 93.
NewOrder soldLater(OrderType type)
{
  return stop(type, 7, Side::SELL, 3, type == OrderType::TAKE_PROFIT_LIMIT ? 104 : 95, OWNER, 93);
}

// What the venue answers once `o` rests: as the stop it is, or sent at the same
// moment as the limit order it turns into.
enum class Sent
{
  AsAStop,
  Directly,
};

template <class Book>
void putToRest(Desk<Book>& d, NewOrder o, Sent how)
{
  const double at = o.type == OrderType::TAKE_PROFIT_LIMIT ? 104 : 95;
  d.print(100);
  Lines all;
  if (how == Sent::AsAStop)
  {
    d.send(o);
    all = linesAbout(d.print(at), o.id);
    ASSERT_EQ(all.size(), 2u);
    all.erase(all.begin());  // the trigger
  }
  else
  {
    d.print(at);
    o.type = OrderType::LIMIT;
    o.triggerPrice = Price{};
    all = d.send(o);
  }
  ASSERT_EQ(all, Lines{"accepted 7/1/1007 sell 3 @ 93 resting, filled 0"});
}

ModifyOrder amendedTo(double price, double size = 3)
{
  ModifyOrder m;
  m.id = 7;
  m.symbol = SYM;
  m.newPrice = px(price);
  m.newQty = qty(size);
  m.accountId = OWNER;
  return m;
}

TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopThatRestsKeepsItsLastLook)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<TypeParam> d(withLastLook(spot()));
    putToRest(d, lastLook(soldLater(type)), Sent::AsAStop);
    EXPECT_EQ(d.send(limit(9, Side::BUY, 93, 1, MARKET)),
              Lines{"held 1: 1 @ 93, maker 7/1 shows 2, taker 9/3/1009 buy, filled 0"});
    // And after a refusal it asks again.
    d.send(LastLookDecision{1, SYM, false, {}, OWNER});
    d.send(cancel(9));
    EXPECT_EQ(linesAbout(d.send(limit(11, Side::BUY, 93, 2, TAKER)), 7),
              Lines{"held 2: 2 @ 93, maker 7/1 shows 1, taker 11/4/1011 buy, filled 0"});
  }
}

TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopAsksNobodyWhereLastLookIsOff)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<TypeParam> d(spot());
    putToRest(d, lastLook(soldLater(type)), Sent::AsAStop);
    EXPECT_EQ(linesAbout(d.send(limit(9, Side::BUY, 93, 1, MARKET)), 7),
              (Lines{"trade 3: 1 @ 93, maker 7/1, taker 9/3 buy",
                     "executed 7/1/1007 1 @ 93 maker, leaves 2, shown 2, filled 1"}));
  }
}

TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopThatRestsNeverTakesIfItWasPostOnly)
{
  for (OrderType type : LIMIT_STOPS)
  {
    for (bool flag : {false, true})
    {
      SCOPED_TRACE(std::string(nameOf(type)) + (flag ? ", the flag" : ", the time in force"));
      Desk<TypeParam> d(spot());
      NewOrder o = soldLater(type);
      (flag ? (void)(o.postOnly = true) : (void)(o.tif = TimeInForce::POST_ONLY));
      putToRest(d, o, Sent::AsAStop);
      d.send(limit(9, Side::BUY, 90, 1, MARKET));
      for (const std::string& l : d.send(amendedTo(90)))
      {
        EXPECT_EQ(l.find("trade"), std::string::npos) << l;
      }
    }
  }
}

TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopThatRestsShowsOnlyItsPeak)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<TypeParam> d(spot());
    NewOrder o = soldLater(type);
    o.visibleQuantity = qty(1);
    putToRest(d, o, Sent::AsAStop);
    EXPECT_EQ(linesAbout(d.send(limit(9, Side::BUY, 93, 0.5, MARKET)), 7),
              (Lines{"trade 3: 0.5 @ 93, maker 7/1, taker 9/3 buy",
                     "executed 7/1/1007 0.5 @ 93 maker, leaves 2.5, shown 0.5, filled 0.5"}));
  }
}

// A peak that covers the whole order is no peak: the order hides nothing, and
// nothing of what an amend adds to it.
TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopThatShowedAllOfItselfShowsWhatAnAmendAdds)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<TypeParam> d(spot());
    NewOrder o = soldLater(type);
    o.visibleQuantity = qty(3);
    putToRest(d, o, Sent::AsAStop);
    d.send(amendedTo(93, 10));
    EXPECT_EQ(linesAbout(d.send(limit(9, Side::BUY, 93, 1, MARKET)), 7),
              (Lines{"trade 3: 1 @ 93, maker 7/1, taker 9/3 buy",
                     "executed 7/1/1007 1 @ 93 maker, leaves 9, shown 9, filled 1"}));
  }
}

// The position cuts the order to one, below its peak of two. It was sent as an
// iceberg, so what an amend adds stays hidden.
TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopCutToItsPositionBelowItsPeakKeepsThePeak)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<TypeParam> d(perp());
    d.send(limit(70, Side::SELL, 99, 1, TAKER));
    d.send(limit(71, Side::BUY, 99, 1, OWNER));
    d.print(100);
    NewOrder o = soldLater(type);
    o.reduceOnly = true;
    o.visibleQuantity = qty(2);
    d.send(o);
    const Lines fired = linesAbout(d.print(type == OrderType::TAKE_PROFIT_LIMIT ? 104 : 95), 7);
    ASSERT_EQ(fired.size(), 2u);
    ASSERT_EQ(fired[1], "accepted 7/1/1007 sell 1 @ 93 resting, filled 0");
    d.send(limit(72, Side::SELL, 92, 9, TAKER));
    d.send(limit(73, Side::BUY, 92, 9, OWNER));
    d.send(amendedTo(91, 8));
    const Lines traded = linesAbout(d.send(limit(9, Side::BUY, 91, 1, MARKET)), 7);
    ASSERT_EQ(traded.size(), 2u);
    EXPECT_EQ(traded[1], "executed 7/1/1007 1 @ 91 maker, leaves 7, shown 1, filled 1");
  }
}

// The public feed publishes this number.
TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopThatRestsIsAnnouncedAtItsPeak)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    std::vector<Quantity> shown;
    MatchingEngine<TypeParam> eng(
        spot(),
        [&](const OutboundEvent& e)
        {
          const auto* a = std::get_if<OrderAccepted>(&e);
          if (a != nullptr && a->id == 7 && a->restingOnBook)
          {
            shown.push_back(a->displayQty);
          }
        },
        emptyBook<TypeParam>());
    const auto print = [&](double price, OrderId id)
    {
      eng.submit(InboundCommand{limit(id, Side::SELL, price, 1, MARKET)});
      eng.submit(InboundCommand{limit(id + 1, Side::BUY, price, 1, TAKER)});
    };
    print(100, 500);
    NewOrder o = soldLater(type);
    o.visibleQuantity = qty(1);
    eng.submit(InboundCommand{o});
    shown.clear();
    print(type == OrderType::TAKE_PROFIT_LIMIT ? 104 : 95, 502);
    EXPECT_EQ(shown, std::vector<Quantity>{qty(1)});
  }
}

TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopThatRestsNeverTradesWithItsOwner)
{
  for (OrderType type : LIMIT_STOPS)
  {
    SCOPED_TRACE(nameOf(type));
    Desk<TypeParam> d(spot());
    NewOrder o = soldLater(type);
    o.stp = STPMode::CancelNewest;
    putToRest(d, o, Sent::AsAStop);
    d.send(limit(9, Side::BUY, 90, 1, OWNER));
    EXPECT_EQ(d.send(amendedTo(90)),
              Lines{"canceled 7/1/1007 SelfTradePrevention, leaves 3, filled 0"});
  }
}

// Whatever it was sent with, it rests as the order that came in by the front
// door does: everything that happens to it from here on reads the same.
TYPED_TEST(VenueConditionalOnBothBooks, AFiredStopRestsAsTheSameOrderSentDirectly)
{
  for (OrderType type : LIMIT_STOPS)
  {
    for (unsigned with = 0; with < 32; ++with)
    {
      SCOPED_TRACE(std::string(nameOf(type)) + ", sent with " + std::to_string(with));
      std::vector<Lines> seen[2];
      for (Sent how : {Sent::AsAStop, Sent::Directly})
      {
        Desk<TypeParam> d(withLastLook(perp()));
        d.send(limit(70, Side::SELL, 99, 5, TAKER));
        d.send(limit(71, Side::BUY, 99, 5, OWNER));  // what a reduce-only order reduces
        NewOrder o = soldLater(type);
        o.lastLook = (with & 1) != 0;
        o.postOnly = (with & 2) != 0;
        o.reduceOnly = (with & 4) != 0;
        o.visibleQuantity = (with & 8) != 0 ? qty(1) : (with & 16) != 0 ? qty(3)
                                                                        : Quantity{};
        putToRest(d, o, how);
        if (this->HasFatalFailure())
        {
          return;
        }
        std::vector<Lines>& out = seen[how == Sent::Directly];
        out.push_back(d.send(limit(9, Side::BUY, 93, 1.5, MARKET)));
        out.push_back(d.send(LastLookDecision{1, SYM, false, {}, OWNER}));
        out.push_back(d.send(cancel(9)));
        out.push_back(d.send(limit(10, Side::BUY, 90, 1, MARKET)));
        out.push_back(d.send(amendedTo(90)));
        out.push_back(d.send(limit(11, Side::SELL, 92, 4, OWNER)));
        out.push_back(d.send(limit(12, Side::BUY, 94, 9, MARKET)));
      }
      EXPECT_EQ(seen[0], seen[1]);
    }
  }
}

// The bid the peg followed is still there when the order that has its id now is
// taken, within the same command.
TYPED_TEST(VenueConditionalOnBothBooks, AnOrderWithTheIdOfAnExpiredPegStaysAtItsOwnPrice)
{
  Desk<TypeParam> d(spot());
  d.send(limit(9, Side::BUY, 95, 5, MARKET));
  NewOrder peg = dated(limit(7, Side::BUY, 90, 1, OWNER));
  peg.peg = PegRef::Bid;
  ASSERT_EQ(d.send(peg), Lines{"accepted 7/1/1007 buy 1 @ 95 resting, filled 0"});
  d.now = DEADLINE;
  EXPECT_EQ(d.send(reused(limit(7, Side::BUY, 80, 1, OWNER))),
            (Lines{"canceled 7/1/1007 Expired, leaves 1, filled 0",
                   "accepted 7/1/2007 buy 1 @ 80 resting, filled 0"}));
}

// ---- a trailing stop ------------------------------------------------------

// The trade at 102 fires a buy stop that lifts the ask at 110, and nothing
// trades at 110 again.
TYPED_TEST(VenueConditionalOnBothBooks, ATrailingStopFollowsThePriceAnotherStopTradedAt)
{
  Desk<TypeParam> d(spot());
  d.print(100);
  d.send(stop(OrderType::TRAILING_STOP, 7, Side::SELL, 1, 5, OWNER));
  d.send(limit(9, Side::SELL, 110, 2, MARKET));
  d.send(stop(OrderType::STOP_MARKET, 8, Side::BUY, 2, 102, OTHER));
  d.print(102);
  const auto stops = d.eng.snapshotAccount(OWNER).pendingStops;
  ASSERT_EQ(stops.size(), 1u);
  EXPECT_EQ(stops[0].trigger, px(105));
  EXPECT_EQ(d.print(104), (Lines{"triggered 7/1 at 104",
                                 "canceled 7/1/1007 MarketResidual, leaves 1, filled 0"}));
}

// ---- a fired stop held by last look ---------------------------------------

// The market bids `bid` at 94 with last look. A sell stop for three fires into
// it; its sibling bids at 80.
void openHeld(Desk<MatchingBook>& d, const NewOrder& o, double bid = 3)
{
  d.print(100);
  d.send(grouped(limit(8, Side::BUY, 80, 1, OWNER)));
  d.send(lastLook(limit(9, Side::BUY, 94, bid, MARKET)));
  ASSERT_EQ(d.send(grouped(o)), Lines{takenLine(o)});
  const std::string size = bid == 3 ? "3" : "2";
  Lines expected{"triggered 7/1 at 95", "held 1: " + size +
                                            " @ 94, maker 9/3 shows 0, taker 7/1/1007 sell, "
                                            "filled 0"};
  if (bid < 3)
  {
    expected.push_back(o.tif == TimeInForce::IOC
                           ? "canceled 7/1/1007 ImmediateOrCancelResidual, leaves 1, filled 0"
                           : "accepted 7/1/1007 sell 3 @ 93 resting, filled 0");
  }
  ASSERT_EQ(d.print(95), expected);
}

NewOrder datedLimitStop()
{
  return dated(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 95, OWNER, 93));
}

const Lines HOLD_REFUSED{"modified 9/3/1009 3 @ 94 at the tail, filled 0",
                         "accepted 7/1/1007 sell 3 @ 93 resting, filled 0",
                         "hold refused 1: 3 @ 94, maker 9/3, taker 7/1/1007, filled 0"};

const Lines SIBLING_FILLED{"trade 3: 1 @ 80, maker 8/1, taker 11/3 sell",
                           "executed 8/1/1008 1 @ 80 maker, leaves 0, shown 0, filled 1, done",
                           "executed 11/3/1011 1 @ 80 taker, leaves 0, shown 0, filled 1, done"};

Lines operator+(Lines a, const Lines& b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

TEST(VenueConditionalLifecycle, AHeldStopThatIsRefusedExpiresAtItsDeadline)
{
  Desk<MatchingBook> d(withLastLook(spot()));
  openHeld(d, datedLimitStop());
  EXPECT_EQ(d.send(decide(1, false)), HOLD_REFUSED);
  EXPECT_EQ(d.waitUntil(DEADLINE - 1), Lines{});
  EXPECT_EQ(d.waitUntil(DEADLINE), Lines{"canceled 7/1/1007 Expired, leaves 3, filled 0"});
  EXPECT_EQ(d.reserved(BASE), 0);
  expectTheIdIsFree(d);
}

TEST(VenueConditionalLifecycle, AHeldStopThatIsRefusedLosesToItsSibling)
{
  Desk<MatchingBook> d(withLastLook(spot()));
  openHeld(d, datedLimitStop());
  EXPECT_EQ(d.send(decide(1, false)), HOLD_REFUSED);
  d.send(CancelOrder{9, SYM, {}, MARKET});
  EXPECT_EQ(d.send(limit(11, Side::SELL, 80, 1, MARKET)),
            SIBLING_FILLED + Lines{"canceled 7/1/1007 OcoTriggered, leaves 3, filled 0"});
  EXPECT_EQ(d.reserved(BASE), 0);
  expectTheIdIsFree(d);
}

TEST(VenueConditionalLifecycle, AHeldStopThatIsAcceptedTakesItsSiblingOutAndFreesItsId)
{
  for (const NewOrder& o :
       {datedLimitStop(), dated(stop(OrderType::STOP_MARKET, 7, Side::SELL, 3, 95, OWNER))})
  {
    SCOPED_TRACE(nameOf(o.type));
    Desk<MatchingBook> d(withLastLook(spot()));
    openHeld(d, o);
    EXPECT_EQ(d.send(decide(1, true)),
              (Lines{"trade 3: 3 @ 94, maker 9/3, taker 7/1 sell",
                     "executed 9/3/1009 3 @ 94 maker, leaves 0, shown 0, filled 3, done",
                     "executed 7/1/1007 3 @ 94 taker, leaves 0, shown 0, filled 3, done",
                     "canceled 8/1/1008 OcoTriggered, leaves 1, filled 0"}));
    EXPECT_EQ(d.reserved(BASE), 0);
    EXPECT_EQ(d.available(BASE), 997);
    EXPECT_EQ(d.available(), 10000 + 3 * 94);
    expectTheIdIsFree(d);
  }
}

// The part nobody took is canceled at once; the part that is held can still win.
TEST(VenueConditionalLifecycle, AStopCanceledForTheRestStillWinsItsGroupWithTheHeldPart)
{
  Desk<MatchingBook> d(withLastLook(spot()));
  openHeld(d, with(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 95, OWNER, 93), TimeInForce::IOC), 2);
  EXPECT_EQ(d.reserved(BASE), 2);
  EXPECT_EQ(d.send(decide(1, true)),
            (Lines{"trade 3: 2 @ 94, maker 9/3, taker 7/1 sell",
                   "executed 9/3/1009 2 @ 94 maker, leaves 0, shown 0, filled 2, done",
                   "executed 7/1/1007 2 @ 94 taker, leaves 0, shown 0, filled 2, done",
                   "canceled 8/1/1008 OcoTriggered, leaves 1, filled 0"}));
  EXPECT_EQ(d.reserved(BASE), 0);
  expectTheIdIsFree(d);
}

TEST(VenueConditionalLifecycle, AStopLosesToItsSiblingWhileItIsHeld)
{
  Desk<MatchingBook> d(withLastLook(spot()));
  openHeld(d, datedLimitStop());
  EXPECT_EQ(d.send(limit(11, Side::SELL, 80, 1, MARKET)),
            SIBLING_FILLED + HOLD_REFUSED +
                Lines{"canceled 7/1/1007 OcoTriggered, leaves 3, filled 0"});
  EXPECT_EQ(d.eng.openHolds(), 0u);
  EXPECT_EQ(d.reserved(BASE), 0);
  expectTheIdIsFree(d);
}

// The deadline waits for the maker, as it does for any order held whole, and not
// a moment longer.
TEST(VenueConditionalLifecycle, ADeadlineThatPassesWhileAStopIsHeldActsOnceTheHoldIsRefused)
{
  Desk<MatchingBook> d(withLastLook(spot()));
  d.now = DEADLINE - 100;
  openHeld(d, datedLimitStop());
  EXPECT_EQ(d.waitUntil(DEADLINE), Lines{});
  EXPECT_EQ(d.waitUntil(DEADLINE + HOLD_WINDOW),
            HOLD_REFUSED + Lines{"canceled 7/1/1007 Expired, leaves 3, filled 0"});
  EXPECT_EQ(d.reserved(BASE), 0);
  expectTheIdIsFree(d);
}

TEST(VenueConditionalLifecycle, AStopHeldInPartKeepsItsDeadlineAndItsGroup)
{
  for (bool byDeadline : {true, false})
  {
    SCOPED_TRACE(byDeadline ? "deadline" : "sibling");
    Desk<MatchingBook> d(withLastLook(spot()));
    openHeld(d, datedLimitStop(), 2);
    EXPECT_EQ(d.send(decide(1, false)),
              (Lines{"modified 9/3/1009 2 @ 94 at the tail, filled 0",
                     "modified 7/1/1007 3 @ 93 at the tail, filled 0",
                     "hold refused 1: 2 @ 94, maker 9/3, taker 7/1/1007, filled 0"}));
    if (byDeadline)
    {
      EXPECT_EQ(d.waitUntil(DEADLINE), Lines{"canceled 7/1/1007 Expired, leaves 3, filled 0"});
    }
    else
    {
      d.send(CancelOrder{9, SYM, {}, MARKET});
      EXPECT_EQ(d.send(limit(11, Side::SELL, 80, 1, MARKET)),
                SIBLING_FILLED + Lines{"canceled 7/1/1007 OcoTriggered, leaves 3, filled 0"});
    }
    EXPECT_EQ(d.reserved(BASE), 0);
    expectTheIdIsFree(d);
  }
}

TEST(VenueConditionalLifecycle, AHeldStopThatIsCanceledFreesItsId)
{
  for (bool mass : {false, true})
  {
    SCOPED_TRACE(mass ? "mass cancel" : "cancel by id");
    Desk<MatchingBook> d(withLastLook(spot()));
    openHeld(d, datedLimitStop());
    const Lines sibling =
        mass ? Lines{"canceled 8/1/1008 UserRequested, leaves 1, filled 0"} : Lines{};
    EXPECT_EQ(mass ? d.send(MassCancel{OWNER, SYM}) : d.send(cancel(7)),
              HOLD_REFUSED + Lines{"canceled 7/1/1007 UserRequested, leaves 3, filled 0"} + sibling);
    EXPECT_EQ(d.reserved(BASE), 0);
    expectTheIdIsFree(d);
  }
}

// A market order does not come back to the book when the maker refuses it: that
// is its end.
TEST(VenueConditionalLifecycle, AHeldStopThatEndsWithTheRefusalFreesItsId)
{
  struct Case
  {
    NewOrder order;
    const char* reason;
  };
  const Case cases[] = {
      {dated(stop(OrderType::STOP_MARKET, 7, Side::SELL, 3, 95, OWNER)), "MarketResidual"},
      {dated(stop(OrderType::TRAILING_STOP, 7, Side::SELL, 3, 5, OWNER)), "MarketResidual"},
      {with(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 95, OWNER, 93), TimeInForce::IOC),
       "ImmediateOrCancelResidual"},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(nameOf(c.order.type));
    Desk<MatchingBook> d(withLastLook(spot()));
    openHeld(d, c.order);
    EXPECT_EQ(d.send(decide(1, false)),
              (Lines{"modified 9/3/1009 3 @ 94 at the tail, filled 0",
                     std::string("canceled 7/1/1007 ") + c.reason + ", leaves 3, filled 0",
                     "hold refused 1: 3 @ 94, maker 9/3, taker 7/1/1007, filled 0"}));
    EXPECT_EQ(d.reserved(BASE), 0);
    EXPECT_EQ(d.resting(), Ids{8});
    expectTheIdIsFree(d);
  }
}

// ---- a stop held by last look at the cap ----------------------------------

// A buy stop for three fires at the cap into `held` offered with last look and
// `firm` offered without it.
void openHeldAtTheCap(Desk<MatchingBook>& d, double firm, double held)
{
  waitAtTheCap(d, Scope::Account);
  if (firm > 0)
  {
    d.send(limit(10, Side::SELL, 103, firm, OTHER));
  }
  d.send(lastLook(limit(9, Side::SELL, 103, held, MARKET)));
  d.print(102);
  ASSERT_EQ(d.eng.openHolds(), 1u);
}

// The maker can still accept, so the money for what it holds stays put.
TEST(VenueConditionalLifecycle, AStopHeldBackByTheCapKeepsTheMoneyForItsHeldPart)
{
  for (double firm : {0.0, 1.0})
  {
    SCOPED_TRACE(firm);
    Desk<MatchingBook> d(withLastLook(spot()));
    openHeldAtTheCap(d, firm, 1);
    EXPECT_EQ(d.reserved(), 50 + 105);
    EXPECT_EQ(d.available(), 10000 - 50 - 105 - 103 * firm);
    d.send(decide(1, true));
    EXPECT_EQ(d.reserved(), 50);
    EXPECT_EQ(d.available(), 10000 - 50 - 103 - 103 * firm);
    EXPECT_EQ(d.available(BASE), 1001 + firm);
    EXPECT_EQ(d.resting(), Ids{40});
  }
}

// What the maker refuses is left of the stop like any other residual, and there
// is no place for it.
TEST(VenueConditionalLifecycle, AStopHeldAtTheCapDoesNotRestWhenItIsRefused)
{
  struct Case
  {
    const char* name;
    double firm;
    double held;
  };
  for (const Case& c : {Case{"held in part, traded nothing", 0, 1},
                        Case{"held in part, traded a part", 1, 1}, Case{"held whole", 0, 3}})
  {
    SCOPED_TRACE(c.name);
    Desk<MatchingBook> d(withLastLook(spot()));
    openHeldAtTheCap(d, c.firm, c.held);
    d.send(decide(1, false));
    EXPECT_EQ(d.resting(), Ids{40});
    EXPECT_EQ(d.reserved(), 50);
    EXPECT_EQ(d.available(), 10000 - 50 - 103 * c.firm);
  }
}

// ---- an id refused as a duplicate -----------------------------------------

// A sell stop and its sibling, and an order refused because the stop has its id.
void openRefusedDuplicate(Desk<MatchingBook>& d, uint64_t group)
{
  d.print(100);
  d.send(grouped(limit(8, Side::SELL, 120, 1, OWNER)));
  d.send(grouped(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 80, OWNER, 79)));
  NewOrder twice = reused(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 80, OWNER, 79));
  twice.ocoGroup = group;
  ASSERT_EQ(d.send(twice), Lines{"rejected 7/1/2007 DuplicateOrderId, filled 0"});
}

TEST(VenueConditionalLifecycle, ARefusedDuplicateDoesNotTakeTheStopOutOfItsGroup)
{
  for (uint64_t group : {uint64_t{0}, GROUP, GROUP + 1})
  {
    SCOPED_TRACE(group);
    Desk<MatchingBook> d(spot());
    openRefusedDuplicate(d, group);
    EXPECT_EQ(linesAbout(d.send(limit(9, Side::BUY, 120, 1, MARKET)), 7),
              Lines{"canceled 7/1/1007 OcoTriggered, leaves 3, filled 0"});
    EXPECT_EQ(d.waiting(), Ids{});
  }
}

TEST(VenueConditionalLifecycle, ARefusedDuplicateDoesNotTieTheIdToTheOldGroup)
{
  for (uint64_t group : {uint64_t{0}, GROUP, GROUP + 1})
  {
    SCOPED_TRACE(group);
    Desk<MatchingBook> d(spot());
    openRefusedDuplicate(d, group);
    d.send(cancel(7));
    NewOrder unrelated = limit(7, Side::BUY, 50, 1, OWNER);
    unrelated.clientOrderId = 3007;
    d.send(unrelated);
    EXPECT_EQ(linesAbout(d.send(limit(9, Side::BUY, 120, 1, MARKET)), 7), Lines{});
    EXPECT_EQ(d.resting(), Ids{7});
  }
}

// ---- who reaches a waiting stop -------------------------------------------

TYPED_TEST(VenueConditionalOnBothBooks, AStrangerDoesNotReachAWaitingStopOfAccountZero)
{
  Desk<TypeParam> d(spot());
  d.led.deposit(0, BASE, amountOf(qty(3)));
  d.send(stop(OrderType::STOP_MARKET, 7, Side::SELL, 3, 80, 0));
  ASSERT_EQ(d.waiting(0), Ids{7});

  for (const auto& [id, why] : {std::pair{OrderId{7}, "7/2 NotOrderOwner"},
                                std::pair{OrderId{77}, "77/2 UnknownOrder"}})
  {
    EXPECT_EQ(d.send(CancelOrder{id, SYM, {}, OTHER}), Lines{std::string("cancel refused ") + why});
    ModifyOrder amend;
    amend.id = id;
    amend.symbol = SYM;
    amend.newQty = qty(1);
    amend.accountId = OTHER;
    EXPECT_EQ(d.send(amend), Lines{std::string("amend refused ") + why});
  }
  for (const auto& [bid, ask] : {std::pair{OrderId{7}, OrderId{8}}, std::pair{OrderId{8}, OrderId{7}}})
  {
    Quote q;
    q.bidId = bid;
    q.askId = ask;
    q.symbol = SYM;
    q.bidPrice = px(90);
    q.bidQty = qty(1);
    q.askPrice = px(110);
    q.askQty = qty(1);
    q.accountId = OTHER;
    EXPECT_EQ(d.send(q), Lines{"rejected " + std::to_string(bid) + "/2/0 NotOrderOwner, filled 0"});
  }
  EXPECT_EQ(d.resting(OTHER), Ids{});
  EXPECT_EQ(d.waiting(0), Ids{7});

  EXPECT_EQ(d.send(CancelOrder{7, SYM, {}, 0}),
            Lines{"canceled 7/0/1007 UserRequested, leaves 3, filled 0"});
}

TYPED_TEST(VenueConditionalOnBothBooks, AnIdIsTakenWhileItsOrderRestsWaitsOrIsHeldWhole)
{
  struct Case
  {
    const char* name;
    std::vector<NewOrder> orders;
  };
  const Case cases[] = {
      {"rests", {limit(7, Side::SELL, 100, 3, OWNER)}},
      {"waits as a stop", {stop(OrderType::STOP_MARKET, 7, Side::SELL, 3, 80, OWNER)}},
      {"the maker of a hold",
       {lastLook(limit(7, Side::SELL, 100, 3, OWNER)), limit(9, Side::BUY, 100, 3, MARKET)}},
      {"the taker of a hold",
       {lastLook(limit(9, Side::BUY, 100, 3, MARKET)), limit(7, Side::SELL, 100, 3, OWNER)}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Desk<TypeParam> d(withLastLook(spot()));
    for (const NewOrder& o : c.orders)
    {
      d.send(o);
    }
    ASSERT_EQ(d.eng.openHolds(), c.orders.size() - 1);
    EXPECT_EQ(d.send(limit(7, Side::SELL, 130, 1, OTHER)),
              Lines{"rejected 7/2/1007 DuplicateOrderId, filled 0"});
    EXPECT_EQ(d.send(reused(stop(OrderType::STOP_MARKET, 7, Side::SELL, 1, 70, OTHER))),
              Lines{"rejected 7/2/2007 DuplicateOrderId, filled 0"});
  }
}

// ---- after a restart ------------------------------------------------------

void restore(const Desk<MatchingBook>& from, Desk<MatchingBook>& to)
{
  const std::string path = test::tmpPath("conditional_lifecycle", ".snap");
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    from.eng.writeSnapshot(out);
    out.flush();
  }
  for (const auto& [ts, cmd] : Journal::loadTimed(path))
  {
    ASSERT_TRUE(to.eng.applySnapshotRecord(cmd, ts)) << "record " << cmd.index();
  }
  std::remove(path.c_str());
  to.now = from.now;
  to.nextPrint = from.nextPrint;
  EXPECT_EQ(to.eng.stateHash(), from.eng.stateHash());
}

TEST(VenueConditionalLifecycle, StopsTakenByALiquidationDoNotComeBackWithACheckpoint)
{
  Desk<MatchingBook> live(perp());
  openBusyDesk(live);
  live.send(SetMark{SYM, {}, px(91)});
  Desk<MatchingBook> restored(perp(), /*funded=*/false);
  restore(live, restored);
  for (Desk<MatchingBook>* d : {&live, &restored})
  {
    SCOPED_TRACE(d == &live ? "live" : "restored");
    expectOnlyTheOtherAccountFires(*d);
    EXPECT_EQ(d->eng.positionQty(OWNER), 0);
  }
  EXPECT_EQ(restored.eng.stateHash(), live.eng.stateHash());
}

// 7 took the id of a canceled stop that had a deadline and a sibling. 17 and 27
// are stops that fired and rest: one has a sibling, the other a deadline.
TEST(VenueConditionalLifecycle, ACheckpointCarriesWhatAFiredStopKeepsAndNotWhatACanceledOneHad)
{
  Desk<MatchingBook> live(spot());
  live.print(100);
  live.send(grouped(limit(8, Side::SELL, 120, 1, OWNER)));
  live.send(dated(grouped(stop(OrderType::STOP_LIMIT, 7, Side::SELL, 3, 80, OWNER, 79))));
  live.send(cancel(7));
  live.send(reused(limit(7, Side::BUY, 50, 1, OWNER)));
  NewOrder sibling = limit(18, Side::SELL, 130, 1, OWNER);
  sibling.ocoGroup = GROUP + 1;
  live.send(sibling);
  NewOrder fired = stop(OrderType::STOP_LIMIT, 17, Side::BUY, 3, 102, OWNER, 90);
  fired.ocoGroup = GROUP + 1;
  live.send(fired);
  live.send(dated(stop(OrderType::STOP_LIMIT, 27, Side::BUY, 2, 102, OWNER, 91)));
  live.print(102);
  ASSERT_EQ(live.resting(), (Ids{7, 8, 17, 18, 27}));

  Desk<MatchingBook> restored(spot(), /*funded=*/false);
  restore(live, restored);
  for (Desk<MatchingBook>* d : {&live, &restored})
  {
    SCOPED_TRACE(d == &live ? "live" : "restored");
    EXPECT_EQ(d->send(limit(31, Side::BUY, 120, 1, MARKET)).size(), 3u);
    const Lines second = d->send(limit(32, Side::BUY, 130, 1, MARKET));
    ASSERT_EQ(second.size(), 4u);
    EXPECT_EQ(second.back(), "canceled 17/1/1017 OcoTriggered, leaves 3, filled 0");
    EXPECT_EQ(d->waitUntil(DEADLINE), Lines{"canceled 27/1/1027 Expired, leaves 2, filled 0"});
    EXPECT_EQ(d->resting(), Ids{7});
  }
  EXPECT_EQ(restored.eng.stateHash(), live.eng.stateHash());
}

}  // namespace
