/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The engine leaves out work where it can tell that nothing depends on it: no
 * hold is open, no stop waits, no ledger is bound, the order is smaller than it
 * was, the terms of a quote were checked before its first leg went in. These
 * are the cases next to those, where the work is needed after all.
 */
#include "support/engine_desk.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr auto BUY = Side::BUY;
constexpr auto SELL = Side::SELL;

Side other(Side side) { return side == BUY ? SELL : BUY; }
const char* nameOf(Side side) { return side == BUY ? "buy" : "sell"; }

NewOrder order(OrderId id, Side side, double price, double quantity, uint64_t account)
{
  return limitOrder(id, side, price, quantity, account, 0);
}
NewOrder immediate(OrderId id, Side side, double price, double quantity, uint64_t account)
{
  NewOrder o = order(id, side, price, quantity, account);
  o.tif = TimeInForce::IOC;
  return o;
}
NewOrder lastLook(OrderId id, Side side, double price, double quantity, uint64_t account)
{
  return lastLookOrder(id, side, price, quantity, account, 0);
}
NewOrder pegged(OrderId id, Side side, PegRef ref, double offset, double quantity, uint64_t account)
{
  NewOrder o = order(id, side, 0, quantity, account);
  o.peg = ref;
  o.pegOffsetRaw = px(offset).raw();
  return o;
}
NewOrder stop(OrderId id, Side side, double trigger, double quantity, uint64_t account)
{
  return stopOrder(id, OrderType::STOP_MARKET, side, trigger, 0, quantity, account, 0);
}
Quote reduceOnly(Quote q)
{
  q.reduceOnly = true;
  return q;
}

std::string done(std::string line) { return std::move(line) + ", done"; }

// What an immediate order that is not filled at once ends with.
std::string dropped(OrderId id, uint64_t account, double leaves)
{
  return canceled(id, account, leaves, 0, CancelReason::ImmediateOrCancelResidual);
}

// A venue whose clients may answer a report with a command before the engine is
// through with the one that caused it.
template <class Book>
class Venue
{
 public:
  explicit Venue(const SymbolConfig& config = deskConfig(), bool withLedger = true)
      : engine(config, [this](const OutboundEvent& e)
               { onEvent(e); }, deskBook<Book>(64))
  {
    if (!withLedger)
    {
      return;
    }
    for (const uint64_t account : kDeskAccounts)
    {
      ledger.deposit(account, kDeskBase, amountOf(qty(1000)));
      ledger.deposit(account, kDeskQuote, amountOf(Volume::fromDouble(100000)));
    }
    engine.setLedger(&ledger, kDeskVenueAccount);
  }
  Venue(const Venue&) = delete;

  // Everything that is said about orders until the command is through.
  Lines send(const InboundCommand& c)
  {
    said_.clear();
    engine.submit(c, now);
    return said_;
  }
  Lines admin(AdminAction a) { return send(AdminCmd{kDeskSymbol, a, {}}); }

  // The first report that reads `line` is answered with `c` at once.
  void onReport(std::string line, InboundCommand c)
  {
    onReportDo(std::move(line), [this, c = std::move(c)]
               { engine.submit(c, now); });
  }
  void onReportDo(std::string line, std::function<void()> what)
  {
    answers_.emplace_back(std::move(line), std::move(what));
  }
  size_t unanswered() const { return answers_.size(); }

  // The maker's answer to the hold on these two orders.
  LastLookDecision answer(OrderId maker, OrderId taker, bool accept) const
  {
    LastLookDecision d;
    d.symbol = kDeskSymbol;
    d.accept = accept;
    engine.forEachHold(
        [&](const engine::Held& h)
        {
          if (h.maker == maker && h.taker == taker)
          {
            d.heldId = h.id;
            d.accountId = h.makerAccount;
          }
        });
    EXPECT_NE(d.heldId, 0u) << "no hold on " << maker << " and " << taker;
    return d;
  }

  // The last trade is at `price`; nothing may rest between the two.
  void trade(double price)
  {
    send(order(nextId_, BUY, price, 1, 8));
    send(order(nextId_ + 1, SELL, price, 1, 9));
    nextId_ += 2;
  }
  // `account` buys (sells, when negative) from account 9.
  void position(uint64_t account, double quantity)
  {
    const Side side = quantity > 0 ? BUY : SELL;
    send(order(nextId_, other(side), 100, std::abs(quantity), 9));
    send(order(nextId_ + 1, side, 100, std::abs(quantity), account));
    nextId_ += 2;
    EXPECT_EQ(positionOf(account), quantity);
  }
  double positionOf(uint64_t account) const
  {
    return Quantity::fromRaw(engine.positionQty(account)).toDouble();
  }

  const RestingOrder* find(OrderId id) const { return engine.book().find(id); }
  double open(OrderId id) const
  {
    const RestingOrder* o = find(id);
    return o == nullptr ? 0 : (o->leaves + o->hidden).toDouble();
  }
  double priceOf(OrderId id) const
  {
    const RestingOrder* o = find(id);
    return o == nullptr ? 0 : o->price.toDouble();
  }
  // In the order they would be filled.
  std::vector<OrderId> queue(Side side) const
  {
    std::vector<OrderId> ids;
    engine.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          if (o.side == side)
          {
            ids.push_back(o.id);
          }
        });
    return ids;
  }
  Amount reserved(uint64_t account) const
  {
    return ledger.reserved(account, kDeskBase) + ledger.reserved(account, kDeskQuote);
  }

  Ledger ledger;
  MatchingEngine<Book> engine;
  int64_t now{1};

 private:
  void onEvent(const OutboundEvent& e)
  {
    std::string line = lineOf(e);
    if (const auto* x = std::get_if<OrderExecuted>(&e); x != nullptr && x->complete)
    {
      line = done(std::move(line));
    }
    if (line.empty())
    {
      return;
    }
    said_.push_back(line);
    const auto it = std::find_if(answers_.begin(), answers_.end(),
                                 [&](const auto& a)
                                 { return a.first == line; });
    if (it != answers_.end())
    {
      const std::function<void()> what = std::move(it->second);
      answers_.erase(it);
      what();
    }
  }

  Lines said_;
  std::vector<std::pair<std::string, std::function<void()>>> answers_;
  OrderId nextId_{900'000};
};

template <class Book>
class VenueShortcuts : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueShortcuts, DeskBooks);

// ---- amends -------------------------------------------------------------

// Order 1 of 10 has traded 3 and has `held` of the other 7 waiting for its
// maker.
constexpr double kHeldOfSeven[] = {0, 3, 7};

template <class Book>
void restPartlyHeld(Venue<Book>& v, double held)
{
  v.send(lastLook(1, SELL, 100, 10, 7));
  v.send(immediate(2, BUY, 100, 3, 8));
  v.send(v.answer(1, 2, true));
  if (held > 0)
  {
    v.send(immediate(3, BUY, 100, held, 8));
  }
  ASSERT_EQ(v.engine.openHolds(), held > 0 ? 1u : 0u);
  ASSERT_EQ(v.open(1), 7 - held);
}

TYPED_TEST(VenueShortcuts, AnAmendCountsWhatIsHeldAndEndsTheHoldWhenItIsTaken)
{
  struct Case
  {
    double price;  // 0 keeps it
    double whole;
  };
  for (const double held : kHeldOfSeven)
  {
    for (const Case& c : {Case{0, 8}, Case{0, 10}, Case{0, 12}, Case{101, 10}, Case{101, 4}})
    {
      SCOPED_TRACE(text(held) + " held, amended to " + text(c.whole) + " at " + text(c.price));
      Venue<TypeParam> v;
      restPartlyHeld(v, held);
      const Lines said = v.send(amendOf(1, c.price, c.whole, 7));
      const double left = c.whole - 3;
      const double price = c.price == 0 ? 100 : c.price;
      ASSERT_FALSE(said.empty());
      EXPECT_EQ(said.back(), changed(1, 7, left, price, 3));
      EXPECT_EQ(std::count(said.begin(), said.end(), calledOff(1, 3, held)), held > 0 ? 1 : 0);
      EXPECT_EQ(v.engine.openHolds(), 0u);
      EXPECT_EQ(v.open(1), left);
      EXPECT_EQ(v.priceOf(1), price);
      EXPECT_TRUE(v.reserved(7) == amountOf(qty(left)));
      EXPECT_TRUE(v.reserved(8) == 0);

      // Nothing of the hold is left to trade a second time.
      EXPECT_EQ(v.send(immediate(4, BUY, 101, 20, 8)),
                (Lines{lrvx::venue::test::held(1, 4, left), dropped(4, 8, 20 - left)}));
      EXPECT_EQ(v.send(v.answer(1, 4, true)), (Lines{done(executed(1, 7, left, 0, c.whole)),
                                                     done(executed(4, 8, left, 0, left))}));
    }
  }
}

TYPED_TEST(VenueShortcuts, AnAmendDownToWhatHasTradedEndsTheOrderAndItsHold)
{
  for (const double held : kHeldOfSeven)
  {
    SCOPED_TRACE(text(held) + " held");
    Venue<TypeParam> v;
    restPartlyHeld(v, held);
    const Lines said = v.send(amendOf(1, 0, 3, 7));
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), canceled(1, 7, 7, 3));
    EXPECT_EQ(std::count(said.begin(), said.end(), calledOff(1, 3, held)), held > 0 ? 1 : 0);
    EXPECT_EQ(v.engine.openHolds(), 0u);
    EXPECT_EQ(v.find(1), nullptr);
    EXPECT_TRUE(v.reserved(7) == 0);
  }
}

TYPED_TEST(VenueShortcuts, ARefusedAmendLeavesTheHoldToItsMaker)
{
  struct Case
  {
    ModifyOrder amend;
    RejectReason why;
  };
  ModifyOrder nothing = amendOf(1, 0, 0, 7);
  nothing.qtyMeans = AmendQty::Remaining;
  for (const double held : kHeldOfSeven)
  {
    for (const Case& c : {Case{nothing, RejectReason::InvalidQuantity},
                          Case{amendOf(1, 200, 10, 7), RejectReason::InvalidPrice},
                          Case{amendOf(1, 100.005, 10, 7), RejectReason::TickSizeViolation},
                          Case{amendOf(1, 0, 9, 8), RejectReason::NotOrderOwner},
                          Case{amendOf(1, 101, 12, 9), RejectReason::NotOrderOwner}})
    {
      SCOPED_TRACE(text(held) + " held, " + toString(c.why));
      Venue<TypeParam> v;
      restPartlyHeld(v, held);
      const uint64_t before = v.engine.stateHash();
      EXPECT_EQ(v.send(c.amend), (Lines{notCanceled(1, c.amend.accountId, c.why)}));
      EXPECT_EQ(v.engine.stateHash(), before);
      if (held > 0)
      {
        EXPECT_EQ(v.send(v.answer(1, 3, true)),
                  (Lines{held < 7 ? executed(1, 7, held, 7 - held, 3 + held)
                                  : done(executed(1, 7, held, 0, 10)),
                         done(executed(3, 8, held, 0, held))}));
      }
    }
  }
}

// Order 5 and order 6, which its owner calls 5 since it has amended it.
TYPED_TEST(VenueShortcuts, AnAmendByNameDoesNotReachTheOrderOfThatNumber)
{
  for (const bool held : {false, true})
  {
    for (const bool numberFirst : {false, true})
    {
      SCOPED_TRACE(std::string(held ? "both held whole" : "both in the book") +
                   (numberFirst ? ", by number first" : ", by name first"));
      Venue<TypeParam> v;
      v.send(lastLook(6, SELL, 101, 11, 7));
      ASSERT_EQ(v.send(amendOf(6, 0, 10, 7, 5)), (Lines{changed(6, 7, 10, 101)}));
      ASSERT_EQ(v.send(lastLook(5, SELL, 100, 10, 7)), (Lines{accepted(5, 7, 10, 100)}));
      if (held)
      {
        v.send(immediate(7, BUY, 101, 20, 8));
        ASSERT_EQ(v.engine.openHolds(), 2u);
        ASSERT_TRUE(v.queue(SELL).empty());
      }
      const auto byNumber = [&]
      { EXPECT_EQ(v.send(amendOf(5, 0, 8, 7)).back(), changed(5, 7, 8, 100)); };
      const auto byName = [&]
      {
        ModifyOrder m = amendOf(5, 0, 9, 7);
        m.idIs = OrderRef::ClientName;
        EXPECT_EQ(v.send(m).back(), changed(6, 7, 9, 101));
      };
      if (numberFirst)
      {
        byNumber();
        EXPECT_EQ(v.open(6), held ? 0 : 10);
        EXPECT_EQ(v.engine.openHolds(), held ? 1u : 0u);
        byName();
      }
      else
      {
        byName();
        EXPECT_EQ(v.open(5), held ? 0 : 10);
        EXPECT_EQ(v.engine.openHolds(), held ? 1u : 0u);
        byNumber();
      }
      EXPECT_EQ(v.open(5), 8);
      EXPECT_EQ(v.open(6), 9);
      EXPECT_EQ(v.engine.openHolds(), 0u);
    }
  }
}

// Only what an amend adds has to be paid for.
TYPED_TEST(VenueShortcuts, APerpOrderPaysForWhatAnAmendAddsAndNotForACut)
{
  Venue<TypeParam> v(perpDeskConfig());
  // 9000 of margin at 10%, out of 100000.
  v.send(order(1, BUY, 100, 900, 7));
  ASSERT_TRUE(v.reserved(7) == amountOf(Volume::fromDouble(9000)));
  Withdraw all;
  all.accountId = 7;
  all.asset = kDeskQuote;
  all.amountRaw = static_cast<int64_t>(amountOf(Volume::fromDouble(91000)));
  all.symbol = kDeskSymbol;
  v.send(all);
  ASSERT_TRUE(v.ledger.available(7, kDeskQuote) == 0);

  EXPECT_EQ(v.send(amendOf(1, 0, 800, 7)), (Lines{changed(1, 7, 800, 100)}));
  EXPECT_TRUE(v.reserved(7) == amountOf(Volume::fromDouble(8000)));
  EXPECT_EQ(v.send(amendOf(1, 0, 900, 7)), (Lines{changed(1, 7, 900, 100)}));
  EXPECT_EQ(v.send(amendOf(1, 0, 901, 7)), (Lines{refused(1, 7, RejectReason::InsufficientFunds)}));
  EXPECT_EQ(v.find(1), nullptr);
  EXPECT_TRUE(v.reserved(7) == 0);
}

TYPED_TEST(VenueShortcuts, AReduceOnlyOrderIsCutToThePositionWhenItGrowsOrMoves)
{
  struct Case
  {
    double price, to, left;
  };
  for (const Case& c : {Case{0, 9, 5}, Case{106, 4, 4}, Case{106, 9, 5}, Case{0, 2, 2}})
  {
    SCOPED_TRACE("to " + text(c.to) + " at " + text(c.price));
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, 5);
    NewOrder o = order(1, SELL, 105, 3, 7);
    o.reduceOnly = true;
    EXPECT_EQ(v.send(o), (Lines{accepted(1, 7, 3, 105)}));
    EXPECT_EQ(v.send(amendOf(1, c.price, c.to, 7)),
              (Lines{changed(1, 7, c.left, c.price == 0 ? 105 : c.price)}));
    EXPECT_EQ(v.open(1), c.left);
  }
}

// The refusal of a hold is a report, and the client may trade on it: the order
// is cut to the position there is when it goes back in.
TYPED_TEST(VenueShortcuts, AReduceOnlyOrderIsCutToThePositionItsHoldLeaves)
{
  for (const double traded : {3, -3})
  {
    SCOPED_TRACE(traded);
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, 5);
    NewOrder o = lastLook(1, SELL, 105, 4, 7);
    o.reduceOnly = true;
    v.send(o);
    v.send(immediate(2, BUY, 105, 2, 8));
    const Side side = traded > 0 ? BUY : SELL;
    v.send(order(3, other(side), 100, 3, 9));
    v.onReport(calledOff(1, 2, 2), immediate(4, side, 100, 3, 7));
    const Lines said = v.send(amendOf(1, 0, 20, 7));
    ASSERT_EQ(v.unanswered(), 0u);
    ASSERT_EQ(v.positionOf(7), 5 + traded);
    EXPECT_EQ(said.back(), changed(1, 7, 5 + traded, 105));
    EXPECT_EQ(v.open(1), 5 + traded);
  }
}

// ---- the external credit check ------------------------------------------

TYPED_TEST(VenueShortcuts, TheCreditCheckIsAskedWithAndWithoutALedger)
{
  for (const bool withLedger : {false, true})
  {
    SCOPED_TRACE(withLedger ? "with a ledger" : "with no ledger");
    Venue<TypeParam> v(deskConfig(), withLedger);
    Lines asked;
    bool allow = true;
    v.engine.setCreditCheck(
        [&](const CreditRequest& r)
        {
          EXPECT_EQ(r.symbol, kDeskSymbol);
          asked.push_back(std::to_string(r.order) + " of " + std::to_string(r.account) + ' ' +
                          nameOf(r.side) + ' ' + text(r.quantity.toDouble()) + " at " +
                          text(r.price.toDouble()));
          return CreditDecision{allow, RejectReason::CreditRefused};
        });
    const auto take = [&]
    { return std::exchange(asked, {}); };

    // A new order.
    allow = false;
    EXPECT_EQ(v.send(order(1, BUY, 99, 5, 7)), (Lines{refused(1, 7, RejectReason::CreditRefused)}));
    EXPECT_EQ(take(), (Lines{"1 of 7 buy 5 at 99"}));
    EXPECT_TRUE(v.queue(BUY).empty());
    allow = true;
    EXPECT_EQ(v.send(order(1, BUY, 99, 5, 7)), (Lines{accepted(1, 7, 5, 99)}));
    EXPECT_EQ(take(), (Lines{"1 of 7 buy 5 at 99"}));

    // A peg follows it, and is asked about at every price it goes to.
    EXPECT_EQ(v.send(pegged(2, BUY, PegRef::Bid, -1, 3, 8)), (Lines{accepted(2, 8, 3, 98)}));
    EXPECT_EQ(take(), (Lines{"2 of 8 buy 3 at 98"}));

    // An amend that raises the price or the quantity.
    EXPECT_EQ(v.send(amendOf(1, 99.5, 5, 7)),
              (Lines{changed(1, 7, 5, 99.5), changed(2, 8, 3, 98.5)}));
    EXPECT_EQ(take(), (Lines{"1 of 7 buy 5 at 99.5", "2 of 8 buy 3 at 98.5"}));
    EXPECT_EQ(v.send(amendOf(1, 0, 6, 7)), (Lines{changed(1, 7, 6, 99.5)}));
    EXPECT_EQ(take(), (Lines{"1 of 7 buy 6 at 99.5"}));
    EXPECT_EQ(v.send(amendOf(1, 0, 4, 7)), (Lines{changed(1, 7, 4, 99.5)}));
    EXPECT_EQ(take(), Lines{}) << "a cut needs no credit";

    // The refusal of a reprice ends the peg and nothing else.
    v.engine.setCreditCheck([](const CreditRequest& r)
                            { return CreditDecision{r.order != 2, RejectReason::CreditRefused}; });
    EXPECT_EQ(v.send(amendOf(1, 99, 4, 7)), (Lines{changed(1, 7, 4, 99), canceled(2, 8, 3)}));
    EXPECT_EQ(v.queue(BUY), (std::vector<OrderId>{1}));

    // The refusal of an amend ends the order.
    v.engine.setCreditCheck([](const CreditRequest&)
                            { return CreditDecision{false, RejectReason::CreditRefused}; });
    EXPECT_EQ(v.send(amendOf(1, 98, 4, 7)),
              (Lines{refused(1, 7, RejectReason::InsufficientFunds)}));
    EXPECT_TRUE(v.queue(BUY).empty());
    EXPECT_TRUE(v.reserved(7) == 0);
    EXPECT_TRUE(v.reserved(8) == 0);
  }
}

// ---- two-sided quotes ---------------------------------------------------

// The bid of the quote trades at 101, which fires a stop; the stop trades at
// 107, more than 5% away from the last trade.
TYPED_TEST(VenueShortcuts, AnAskDoesNotGoInAfterItsBidPausedTheInstrument)
{
  for (const bool ladder : {false, true})
  {
    SCOPED_TRACE(ladder ? "ladder" : "quote");
    Venue<TypeParam> v(nervousDeskConfig());
    v.trade(100);
    v.send(order(1, SELL, 101, 1, 8));
    v.send(order(2, SELL, 107, 1, 8));
    v.send(stop(3, BUY, 101, 1, 9));
    const Lines said = ladder ? v.send(ladderOf(20, 30, {{101, 1, 103, 1}, {98, 1, 104, 1}}, 7, 0))
                              : v.send(quoteOf(20, 30, 101, 1, 103, 1, 7, 0));
    EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::LuldPause);
    EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(20, 7, 1, 0, 1))), 1);
    EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(3, 9, 1, 0, 1))), 1);
    EXPECT_EQ(std::count(said.begin(), said.end(), refused(30, 7, RejectReason::Halted)), 1);
    if (ladder)
    {
      EXPECT_EQ(said.back(), refused(21, 7, RejectReason::Halted)) << "the second level as a whole";
    }
    EXPECT_TRUE(v.queue(SELL).empty());
    EXPECT_TRUE(v.queue(BUY).empty());
    EXPECT_TRUE(v.reserved(7) == 0);
  }
}

// The operator reacts to the trade of the bid.
TYPED_TEST(VenueShortcuts, AnAskIsToldWhatItsBidMadeOfTheInstrument)
{
  struct Case
  {
    AdminAction action;
    RejectReason why;
  };
  for (const Case& c : {Case{AdminAction::CloseSession, RejectReason::MarketClosed},
                        Case{AdminAction::Halt, RejectReason::Halted},
                        Case{AdminAction::HaltAndCancelAll, RejectReason::Halted}})
  {
    SCOPED_TRACE(static_cast<int>(c.action));
    Venue<TypeParam> v;
    v.send(order(1, SELL, 101, 1, 8));
    v.onReport(done(executed(20, 7, 1, 0, 1)), AdminCmd{kDeskSymbol, c.action, {}});
    const Lines said = v.send(quoteOf(20, 30, 101, 1, 103, 1, 7, 0));
    ASSERT_EQ(v.unanswered(), 0u);
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), refused(30, 7, c.why));
    EXPECT_EQ(v.find(30), nullptr);
    EXPECT_TRUE(v.reserved(7) == 0);
  }
}

// The band goes with the last trade, and the bid is that trade.
TYPED_TEST(VenueShortcuts, AnAskIsHeldToTheBandItsBidLeft)
{
  for (const double ask : {99.0, 98.0})
  {
    SCOPED_TRACE(ask);
    Venue<TypeParam> v(nervousDeskConfig());
    v.trade(100);
    v.send(order(1, SELL, 104, 1, 8));
    const Lines said = v.send(quoteOf(20, 30, 104, 1, ask, 1, 7, 0));
    ASSERT_FALSE(said.empty());
    // 5% below 104 is 98.80.
    EXPECT_EQ(said.back(),
              ask == 99 ? accepted(30, 7, 1, 99) : refused(30, 7, RejectReason::LuldBreach));
    EXPECT_EQ(v.engine.tradingStatus(),
              ask == 99 ? TradingStatus::Trading : TradingStatus::LuldPause);
  }
}

// The terms of the instrument change while the quote goes in: after the trade
// of its bid, or after the report of the order it takes down. By a command, or
// by the setter of the engine itself.
TYPED_TEST(VenueShortcuts, AnAskIsHeldToTheTermsOfTheMomentItGoesIn)
{
  SetBands bands;
  bands.symbol = kDeskSymbol;
  bands.minPrice = px(60);
  bands.maxPrice = px(102);
  SetRiskLimits limits;
  limits.symbol = kDeskSymbol;
  limits.fields = RiskFatFinger;
  limits.maxOrderQty = qty(2);
  SetRiskLimits peaks;
  peaks.symbol = kDeskSymbol;
  peaks.fields = RiskIcebergPeaks;
  peaks.maxIcebergPeaks = 4;
  SetAccountRiskLimits own;
  own.symbol = kDeskSymbol;
  own.account = 7;
  own.fields = AccountRiskFatFinger;
  own.maxOrderQty = qty(2);
  struct Case
  {
    const char* name;
    std::function<void(Venue<TypeParam>&)> change;
    RejectReason why;
  };
  const auto command = [](const InboundCommand& c)
  {
    return [c](Venue<TypeParam>& v)
    { v.engine.submit(c, v.now); };
  };
  const std::vector<Case> cases{
      {"a narrower band", command(bands), RejectReason::InvalidPrice},
      {"a smaller limit", command(limits), RejectReason::OrderTooLarge},
      {"fewer peaks", command(peaks), RejectReason::InvalidQuantity},
      {"a smaller limit of the account", command(own), RejectReason::OrderTooLarge},
      {"a narrower band, set", [](auto& v)
       { v.engine.setPriceBand(px(60), px(102)); }, RejectReason::InvalidPrice},
      {"a smaller limit, set", [](auto& v)
       { v.engine.setFatFinger(qty(2), {}); }, RejectReason::OrderTooLarge},
      {"fewer peaks, set", [](auto& v)
       { v.engine.setMaxIcebergPeaks(4); }, RejectReason::InvalidQuantity},
      {"a smaller limit of the account, set", [&own](auto& v)
       { v.engine.setAccountRiskLimits(own); }, RejectReason::OrderTooLarge}};
  for (const Case& c : cases)
  {
    for (const bool onTrade : {true, false})
    {
      SCOPED_TRACE(std::string(c.name) + (onTrade ? ", after the trade" : ", after the cancel"));
      Venue<TypeParam> v;
      v.send(quoteOf(20, 30, 90, 1, 103, 5, 7, 0));
      if (onTrade)
      {
        v.send(order(1, SELL, 101, 1, 8));
      }
      v.onReportDo(onTrade ? done(executed(20, 7, 1, 0, 1)) : canceled(20, 7, 1),
                   [&]
                   { c.change(v); });
      Quote q = quoteOf(20, 30, 101, 1, 103, 5, 7, 0);
      q.visibleQuantity = qty(1);
      const Lines said = v.send(q);
      ASSERT_EQ(v.unanswered(), 0u);
      ASSERT_FALSE(said.empty());
      EXPECT_EQ(said.back(), refused(30, 7, c.why));
      EXPECT_EQ(v.find(30), nullptr);
    }
  }
}

TYPED_TEST(VenueShortcuts, AReduceOnlyAskIsMeasuredAfterTheTradeOfItsBid)
{
  // Short 2: the bid closes the position, and there is nothing to sell.
  {
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, -2);
    v.send(order(1, SELL, 101, 2, 8));
    const Lines said = v.send(reduceOnly(quoteOf(20, 30, 101, 2, 103, 5, 7, 0)));
    EXPECT_EQ(v.positionOf(7), 0);
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), refused(30, 7, RejectReason::InvalidQuantity));
    EXPECT_EQ(v.find(30), nullptr);
  }
  // The trade of the bid also fires a stop of the same account, which leaves it
  // long 3: the ask of 5 is cut to that.
  {
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, -2);
    v.send(order(1, SELL, 101, 2, 8));
    v.send(order(2, SELL, 102, 3, 8));
    v.send(stop(3, BUY, 101, 3, 7));
    const Lines said = v.send(reduceOnly(quoteOf(20, 30, 101, 2, 103, 5, 7, 0)));
    EXPECT_EQ(v.positionOf(7), 3);
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), accepted(30, 7, 3, 103));
    EXPECT_EQ(v.open(30), 3);
  }
  // Long 5. The bid is refused, and on that the client sells 2 on its own.
  {
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, 5);
    v.onReport(refused(20, 7, RejectReason::InvalidQuantity), immediate(4, SELL, 99, 2, 7));
    v.send(order(5, BUY, 99, 2, 8));
    const Lines said = v.send(reduceOnly(quoteOf(20, 30, 98, 2, 103, 5, 7, 0)));
    ASSERT_EQ(v.unanswered(), 0u);
    EXPECT_EQ(v.positionOf(7), 3);
    EXPECT_EQ(said.back(), accepted(30, 7, 3, 103));
  }
}

// The client sells 4 of its 5 while the quote goes in, and what is left of the
// ask is less than an order may be.
TYPED_TEST(VenueShortcuts, AReduceOnlyAskCutBelowTheMinimumByThenIsRefused)
{
  for (const double minimum : {1.0, 2.0})
  {
    SCOPED_TRACE(minimum);
    SymbolConfig config = perpDeskConfig();
    config.minQty = qty(minimum);
    Venue<TypeParam> v(config);
    v.position(7, 5);
    v.send(order(5, BUY, 99, 4, 8));
    v.onReport(refused(20, 7, RejectReason::InvalidQuantity), immediate(4, SELL, 99, 4, 7));
    const Lines said = v.send(reduceOnly(quoteOf(20, 30, 98, 2, 103, 5, 7, 0)));
    ASSERT_EQ(v.unanswered(), 0u);
    ASSERT_EQ(v.positionOf(7), 1);
    EXPECT_EQ(said.back(), minimum == 1 ? accepted(30, 7, 1, 103)
                                        : refused(30, 7, RejectReason::InvalidQuantity));
  }
}

TYPED_TEST(VenueShortcuts, EveryLevelOfAReduceOnlyLadderIsMeasuredAfterTheTradesBeforeIt)
{
  const auto ladder = [](const std::vector<Rung>& rungs)
  {
    QuoteLadder l = ladderOf(20, 30, rungs, 7, 0);
    l.reduceOnly = true;
    return l;
  };
  {
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, 5);
    v.send(order(1, BUY, 99, 3, 8));
    const Lines said = v.send(ladder({{0, 0, 99, 3}, {0, 0, 103, 5}, {0, 0, 104, 1}}));
    EXPECT_EQ(v.positionOf(7), 2);
    EXPECT_EQ(v.open(31), 2);
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), refused(32, 7, RejectReason::InvalidQuantity)) << "31 covers the rest";
  }
  {
    Venue<TypeParam> v(perpDeskConfig());
    v.position(7, 3);
    v.send(order(1, BUY, 99, 3, 8));
    const Lines said = v.send(ladder({{0, 0, 99, 3}, {0, 0, 103, 5}}));
    EXPECT_EQ(v.positionOf(7), 0);
    ASSERT_FALSE(said.empty());
    EXPECT_EQ(said.back(), refused(31, 7, RejectReason::InvalidQuantity));
    EXPECT_TRUE(v.queue(SELL).empty());
  }
}

// ---- last look ----------------------------------------------------------

constexpr int64_t kWindow = 1000;
constexpr uint32_t kSession = 4;
constexpr uint64_t kGroup = 3;

SymbolConfig shortWindow()
{
  SymbolConfig c = deskConfig();
  c.lastLookWindowNs = DurationNs{kWindow};
  return c;
}

// All of a hold but its number.
std::string termsOf(const engine::Held& h)
{
  std::ostringstream s;
  s << h.maker << " of " << h.makerAccount << " for " << h.taker << " of " << h.takerAccount << ' '
    << nameOf(h.takerSide) << ' ' << h.qty.toDouble() << " at " << h.price.toDouble() << " until "
    << h.deadline.raw() << " reference " << h.refAtHoldRaw << " taker " << int(h.takerTif) << ' '
    << int(h.takerType) << ' ' << h.takerPrice.toDouble() << " due " << h.takerExpiryNs.raw()
    << " reduce-only " << h.makerReduceOnly << h.takerReduceOnly << " post-only " << h.makerPostOnly
    << " last look " << h.takerLastLook << " peaks " << h.makerPeak.toDouble() << ' '
    << h.takerPeak.toDouble() << " names " << h.makerClientOrderId << ' ' << h.takerClientOrderId
    << " filled " << h.makerCumQtyAtHold.toDouble() << ' ' << h.takerCumQtyAtHold.toDouble();
  return s.str();
}

// How a hold ends.
enum class End
{
  Accepted,
  Refused,
  TimedOut,
  MakerCanceled,
  TakerCanceled,
};
constexpr End kEnds[] = {End::Accepted, End::Refused, End::TimedOut, End::MakerCanceled,
                         End::TakerCanceled};

// A hold between two orders that have something of everything, which is then
// over, and so are the orders.
template <class Book>
void holdOfEverything(Venue<Book>& v, OrderId maker, OrderId taker, End end)
{
  NewOrder m = lastLook(maker, SELL, 100, 10, 7);
  m.clientOrderId = 1001;
  m.ocoGroup = kGroup;
  m.session = kSession;
  m.visibleQuantity = qty(2);
  m.stp = STPMode::CancelNewest;
  m.postOnly = true;
  m.tif = TimeInForce::GTD;
  m.expiryNs = SeqNanos::fromRaw(v.now + 50 * kWindow);
  v.send(m);
  v.send(order(60, SELL, 99, 1, 9));
  NewOrder t = lastLook(taker, BUY, 100, 3, 8);
  t.clientOrderId = 1002;
  t.ocoGroup = kGroup;
  t.session = kSession;
  t.visibleQuantity = qty(1);
  t.stp = STPMode::CancelNewest;
  t.tif = TimeInForce::GTD;
  t.expiryNs = SeqNanos::fromRaw(v.now + 50 * kWindow);
  v.send(t);
  ASSERT_GT(v.engine.openHolds(), 0u);
  while (v.engine.openHolds() > 0)
  {
    LastLookDecision d;
    v.engine.forEachHold(
        [&](const engine::Held& h)
        {
          EXPECT_EQ(h.takerCumQtyAtHold, qty(1));
          d = {h.id, kDeskSymbol, end == End::Accepted, {}, h.makerAccount};
        });
    switch (end)
    {
      case End::Accepted:
      case End::Refused:
        v.send(d);
        break;
      case End::TimedOut:
        v.now += 2 * kWindow;
        v.send(TimeTick{kDeskSymbol});
        break;
      case End::MakerCanceled:
        v.send(cancelOf(maker, 7));
        break;
      case End::TakerCanceled:
        v.send(cancelOf(taker, 8));
        v.send(d);
        break;
    }
  }
  v.send(MassCancel{7, kDeskSymbol, {}});
  v.send(MassCancel{8, kDeskSymbol, {}});
  ASSERT_TRUE(v.queue(BUY).empty());
  ASSERT_TRUE(v.queue(SELL).empty());
}

TYPED_TEST(VenueShortcuts, AHoldHasNothingOfTheOneBeforeIt)
{
  for (const End end : kEnds)
  {
    for (const bool sameIds : {false, true})
    {
      for (const bool accept : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << "the first ended by " << static_cast<int>(end)
                                          << (sameIds ? ", the same ids" : ", other ids")
                                          << (accept ? ", accepted" : ", refused"));
        // In one venue there was a hold before, in the other there was none.
        Venue<TypeParam> after(shortWindow());
        Venue<TypeParam> first(shortWindow());
        holdOfEverything(after, sameIds ? 1 : 61, sameIds ? 2 : 62, end);
        if (::testing::Test::HasFatalFailure())
        {
          return;
        }
        after.now = first.now = 20 * kWindow;
        std::vector<Lines> said[2];
        std::vector<std::string> terms[2];
        int i = 0;
        for (Venue<TypeParam>* v : {&after, &first})
        {
          const auto say = [&](const InboundCommand& c)
          { said[i].push_back(v->send(c)); };
          // The last trade is the same in both.
          v->trade(100);
          NewOrder sibling = order(50, BUY, 90, 1, 7);
          sibling.ocoGroup = kGroup;
          say(sibling);
          sibling = order(51, BUY, 89, 1, 8);
          sibling.ocoGroup = kGroup;
          say(sibling);
          say(lastLook(1, SELL, 100, 5, 7));
          say(order(2, BUY, 100, 7, 8));
          v->engine.forEachHold([&](const engine::Held& h)
                                { terms[i].push_back(termsOf(h)); });
          ASSERT_EQ(terms[i].size(), 1u);
          say(v->answer(1, 2, accept));
          say(MassCancel{0, kDeskSymbol, kSession});
          EXPECT_TRUE(said[i].back().empty()) << "no order is of that connection";
          // Without self-trade prevention an order meets its owner's own.
          say(order(3, accept ? SELL : BUY, 99, 1, accept ? 8 : 7));
          say(accept ? amendOf(2, 99, 7, 8) : amendOf(1, 99, 5, 7));
          EXPECT_NE(v->find(50), nullptr) << "no order is of that group";
          EXPECT_NE(v->find(51), nullptr) << "no order is of that group";
          v->now += 100 * kWindow;
          say(TimeTick{kDeskSymbol});
          EXPECT_TRUE(said[i].back().empty()) << "no order has a deadline";
          say(cancelOf(1, 7));
          say(cancelOf(2, 8));
          ++i;
        }
        EXPECT_EQ(terms[0], terms[1]);
        EXPECT_EQ(said[0], said[1]);
      }
    }
  }
}

// Two pairs, each with a hold of its own.
template <class Book>
void openTwoHolds(Venue<Book>& v)
{
  NewOrder m = lastLook(1, SELL, 100, 5, 7);
  m.clientOrderId = 101;
  v.send(m);
  NewOrder t = immediate(2, BUY, 100, 4, 8);
  t.clientOrderId = 102;
  v.send(t);
  v.send(lastLook(3, SELL, 99, 7, 9));
  v.send(order(4, BUY, 99, 9, 8));
  ASSERT_EQ(v.engine.openHolds(), 2u);
}

TYPED_TEST(VenueShortcuts, TwoOpenHoldsAreAnsweredInEitherOrder)
{
  const Lines firstPair[] = {{changed(1, 7, 5, 100), dropped(2, 8, 4), calledOff(1, 2, 4)},
                             {executed(1, 7, 4, 1, 4), done(executed(2, 8, 4, 0, 4))}};
  for (const bool firstFirst : {true, false})
  {
    for (const bool acceptFirst : {true, false})
    {
      for (const bool acceptSecond : {true, false})
      {
        SCOPED_TRACE(::testing::Message() << firstFirst << acceptFirst << acceptSecond);
        Venue<TypeParam> v;
        openTwoHolds(v);
        const LastLookDecision one = v.answer(1, 2, acceptFirst);
        const LastLookDecision two = v.answer(3, 4, acceptSecond);
        const Lines a = v.send(firstFirst ? one : two);
        EXPECT_EQ(v.engine.openHolds(), 1u);
        const Lines b = v.send(firstFirst ? two : one);
        EXPECT_EQ(v.engine.openHolds(), 0u);
        EXPECT_EQ(firstFirst ? a : b, firstPair[acceptFirst]);
        const Lines& second = firstFirst ? b : a;
        const auto said = [&](const std::string& line)
        { return std::count(second.begin(), second.end(), line) == 1; };
        if (acceptSecond)
        {
          EXPECT_TRUE(said(done(executed(3, 9, 7, 0, 7))));
          EXPECT_TRUE(said(executed(4, 8, 7, 2, 7)));
        }
        else
        {
          EXPECT_TRUE(said(calledOff(3, 4, 7)));
          EXPECT_EQ(v.open(3), 7);
        }
        EXPECT_EQ(v.open(1), acceptFirst ? 1 : 5);
        EXPECT_EQ(v.open(4), acceptSecond ? 2 : 9);
        // An answer that comes again finds nothing to answer.
        const uint64_t before = v.engine.stateHash();
        for (const LastLookDecision& again : {one, two})
        {
          for (const std::string& line : v.send(again))
          {
            EXPECT_EQ(line.find("executed"), std::string::npos) << line;
          }
        }
        EXPECT_EQ(v.engine.stateHash(), before);
      }
    }
  }
}

// The maker of one hold answers when it reads how the other one ended.
TYPED_TEST(VenueShortcuts, AHoldIsAnsweredFromTheReportOfAnotherAnswer)
{
  for (const bool acceptFirst : {true, false})
  {
    for (const bool acceptSecond : {true, false})
    {
      SCOPED_TRACE(::testing::Message() << acceptFirst << acceptSecond);
      Venue<TypeParam> v;
      openTwoHolds(v);
      v.onReport(acceptFirst ? executed(1, 7, 4, 1, 4) : changed(1, 7, 5, 100),
                 v.answer(3, 4, acceptSecond));
      const Lines said = v.send(v.answer(1, 2, acceptFirst));
      ASSERT_EQ(v.unanswered(), 0u);
      EXPECT_EQ(v.engine.openHolds(), 0u);
      const auto times = [&](const std::string& line)
      { return std::count(said.begin(), said.end(), line); };
      // The first pair is reported to the end, with its own quantities.
      EXPECT_EQ(times(acceptFirst ? done(executed(2, 8, 4, 0, 4)) : calledOff(1, 2, 4)), 1);
      EXPECT_EQ(times(acceptFirst ? calledOff(1, 2, 4) : done(executed(2, 8, 4, 0, 4))), 0);
      EXPECT_EQ(times(dropped(2, 8, 4)), acceptFirst ? 0 : 1);
      EXPECT_EQ(times(acceptSecond ? executed(4, 8, 7, 2, 7) : calledOff(3, 4, 7)), 1);
      EXPECT_EQ(v.open(1), acceptFirst ? 1 : 5);
      EXPECT_EQ(v.open(3), acceptSecond ? 0 : 7);
      EXPECT_EQ(v.open(4), acceptSecond ? 2 : 9);

      // The next two holds are of the orders they are of.
      v.send(MassCancel{9, kDeskSymbol, {}});
      v.send(MassCancel{8, kDeskSymbol, {}});
      v.send(lastLook(5, SELL, 100, 2, 9));
      v.send(immediate(6, BUY, 100, acceptFirst ? 3 : 7, 8));
      ASSERT_EQ(v.engine.openHolds(), 2u);
      EXPECT_EQ(v.send(v.answer(5, 6, true))[0], done(executed(5, 9, 2, 0, 2)));
      EXPECT_EQ(v.send(v.answer(1, 6, true))[0], done(executed(1, 7, acceptFirst ? 1 : 5, 0, 5)));
    }
  }
}

// A hold opens while another one is being ended.
TYPED_TEST(VenueShortcuts, AHoldOpenedFromTheReportOfAnAnswerIsItsOwn)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept ? "accepted" : "refused");
    Venue<TypeParam> v;
    openTwoHolds(v);
    v.send(lastLook(7, BUY, 95, 6, 9));
    v.onReport(accept ? executed(1, 7, 4, 1, 4) : changed(1, 7, 5, 100),
               immediate(8, SELL, 95, 6, 7));
    // Order 4 would be met first.
    v.send(cancelOf(4, 8));
    const Lines said = v.send(v.answer(1, 2, accept));
    ASSERT_EQ(v.unanswered(), 0u);
    EXPECT_EQ(std::count(said.begin(), said.end(), held(7, 8, 6)), 1);
    EXPECT_EQ(std::count(said.begin(), said.end(),
                         accept ? done(executed(2, 8, 4, 0, 4)) : calledOff(1, 2, 4)),
              1);
    EXPECT_EQ(v.send(v.answer(7, 8, true)),
              (Lines{done(executed(7, 9, 6, 0, 6)), done(executed(8, 7, 6, 0, 6))}));
  }
}

TYPED_TEST(VenueShortcuts, AnAnswerRepeatedFromItsOwnReportChangesNothing)
{
  for (const bool accept : {true, false})
  {
    SCOPED_TRACE(accept ? "accepted" : "refused");
    Venue<TypeParam> v;
    openTwoHolds(v);
    const LastLookDecision d = v.answer(1, 2, accept);
    LastLookDecision opposite = d;
    opposite.accept = !accept;
    v.onReport(accept ? executed(1, 7, 4, 1, 4) : changed(1, 7, 5, 100), opposite);
    const Lines said = v.send(d);
    ASSERT_EQ(v.unanswered(), 0u);
    EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(2, 8, 4, 0, 4))), accept ? 1 : 0);
    EXPECT_EQ(std::count(said.begin(), said.end(), calledOff(1, 2, 4)), accept ? 0 : 1);
    EXPECT_EQ(v.open(1), accept ? 1 : 5);
    EXPECT_EQ(v.engine.openHolds(), 1u);
  }
}

// ---- pegged orders ------------------------------------------------------

// The first peg is alone on its side and does not follow itself; the second one
// is on the other side and follows the first.
TYPED_TEST(VenueShortcuts, APegIsPartOfTheMarketOfTheOtherSide)
{
  for (const bool auction : {false, true})
  {
    for (const Side side : {BUY, SELL})
    {
      SCOPED_TRACE(std::string(nameOf(side)) + (auction ? ", in an auction" : ""));
      const double sign = side == BUY ? 1 : -1;
      const PegRef own = side == BUY ? PegRef::Bid : PegRef::Ask;
      const PegRef across = side == BUY ? PegRef::Ask : PegRef::Bid;
      Venue<TypeParam> v;
      if (auction)
      {
        v.admin(AdminAction::BeginPreOpen);
        NewOrder market = order(9, BUY, 0, 1, 9);
        market.type = OrderType::MARKET;
        v.send(market);
        market = order(10, SELL, 0, 1, 9);
        market.type = OrderType::MARKET;
        v.send(market);
      }
      v.send(order(1, other(side), 100 + sign * 2, 1, 9));
      EXPECT_EQ(v.send(pegged(2, side, across, -sign * 2, 1, 7)), (Lines{accepted(2, 7, 1, 100)}));
      // Behind the plain order, so it does not change what the first one
      // follows.
      EXPECT_EQ(v.send(pegged(3, other(side), own, sign * 3, 1, 8)),
                (Lines{accepted(3, 8, 1, 100 + sign * 3)}));
      for (int i = 0; i < 3; ++i)
      {
        EXPECT_EQ(v.send(TimeTick{kDeskSymbol}), Lines{});
      }
      EXPECT_EQ(v.send(amendOf(1, 100 + sign * 1, 1, 9)),
                (Lines{changed(1, 9, 1, 100 + sign), changed(2, 7, 1, 100 - sign),
                       changed(3, 8, 1, 100 + sign * 2)}));
      // Without the first one only its own side is left to the second.
      EXPECT_EQ(v.send(cancelOf(2, 7)),
                (Lines{canceled(2, 7, 1), changed(3, 8, 1, 100 + sign * 4)}));
    }
  }
}

// The bid, the ask and the middle, for a peg that is all there is on its side.
TYPED_TEST(VenueShortcuts, APegAloneOnItsSideStaysWhereTheOtherSidePutsIt)
{
  for (const bool auction : {false, true})
  {
    for (const Side side : {BUY, SELL})
    {
      for (const PegRef ref : {PegRef::Bid, PegRef::Ask, PegRef::Mid})
      {
        SCOPED_TRACE(std::string(nameOf(side)) + " " + std::to_string(static_cast<int>(ref)) +
                     (auction ? ", in an auction" : ""));
        const double sign = side == BUY ? 1 : -1;
        Venue<TypeParam> v;
        if (auction)
        {
          v.admin(AdminAction::BeginPreOpen);
          NewOrder market = order(9, side, 0, 1, 9);
          market.type = OrderType::MARKET;
          v.send(market);
        }
        v.send(order(1, other(side), 100 + sign * 2, 1, 9));
        EXPECT_EQ(v.send(pegged(2, side, ref, -sign, 1, 7)),
                  (Lines{accepted(2, 7, 1, 100 + sign)}));
        for (int i = 0; i < 3; ++i)
        {
          EXPECT_EQ(v.send(TimeTick{kDeskSymbol}), Lines{});
        }
        EXPECT_EQ(v.send(amendOf(1, 100 + sign * 4, 1, 9)),
                  (Lines{changed(1, 9, 1, 100 + sign * 4), changed(2, 7, 1, 100 + sign * 3)}));
      }
    }
  }
}

// An instrument with no band and no trades has no price for a peg but what the
// orders in the book give it.
TYPED_TEST(VenueShortcuts, ANewPegUnderAUsedIdIsToldSo)
{
  for (const bool banded : {true, false})
  {
    for (const Side used : {BUY, SELL})
    {
      for (const bool alone : {true, false})
      {
        for (const Side side : {BUY, SELL})
        {
          for (const PegRef ref : {PegRef::Bid, PegRef::Ask, PegRef::Mid})
          {
            SCOPED_TRACE(std::string(banded ? "banded, a " : "a ") + nameOf(side) + " peg " +
                         std::to_string(static_cast<int>(ref)) + " under the id of a " +
                         nameOf(used) + (alone ? " that is alone" : " among others"));
            SymbolConfig c = deskConfig();
            if (!banded)
            {
              c.minPrice = c.maxPrice = Price{};
            }
            Venue<TypeParam> v(c);
            v.send(order(1, used, used == BUY ? 99 : 101, 1, 7));
            if (!alone)
            {
              v.send(order(2, used, used == BUY ? 98 : 102, 1, 8));
              v.send(order(3, other(used), used == BUY ? 101 : 99, 1, 8));
            }
            const uint64_t before = v.engine.stateHash();
            EXPECT_EQ(v.send(pegged(1, side, ref, 0, 1, 7)),
                      (Lines{refused(1, 7, RejectReason::DuplicateOrderId)}));
            EXPECT_EQ(v.engine.stateHash(), before);
          }
        }
      }
    }
  }
}

// ---- commands sent while the pegs are on their way ----------------------

template <class Book>
void restThreePegs(Venue<Book>& v)
{
  v.send(order(1, BUY, 99, 1, 9));
  v.send(order(2, SELL, 105, 1, 9));
  for (const OrderId id : {11, 12, 13})
  {
    v.send(pegged(id, BUY, PegRef::Bid, 0, 1, 7));
  }
  ASSERT_EQ(v.queue(BUY), (std::vector<OrderId>{1, 11, 12, 13}));
}

TYPED_TEST(VenueShortcuts, AnOrderSentWhilePegsMoveKeepsItsPlaceAndThePegsStillMove)
{
  Venue<TypeParam> v;
  restThreePegs(v);
  v.onReport(changed(11, 7, 1, 100), order(20, BUY, 100, 1, 8));
  const Lines said = v.send(amendOf(1, 100, 1, 9));
  ASSERT_EQ(v.unanswered(), 0u);
  EXPECT_EQ(said, (Lines{changed(1, 9, 1, 100), changed(11, 7, 1, 100), accepted(20, 8, 1, 100),
                         changed(12, 7, 1, 100), changed(13, 7, 1, 100)}));
  EXPECT_EQ(v.queue(BUY), (std::vector<OrderId>{1, 11, 20, 12, 13}));
}

TYPED_TEST(VenueShortcuts, AnOrderSentWhilePegsMoveMayMoveThemFurther)
{
  Venue<TypeParam> v;
  restThreePegs(v);
  v.onReport(changed(11, 7, 1, 100), order(20, BUY, 101, 1, 8));
  const Lines said = v.send(amendOf(1, 100, 1, 9));
  ASSERT_EQ(v.unanswered(), 0u);
  EXPECT_EQ(v.queue(BUY), (std::vector<OrderId>{20, 11, 12, 13, 1}));
  for (const OrderId id : {11, 12, 13})
  {
    EXPECT_EQ(v.priceOf(id), 101);
    EXPECT_EQ(std::count(said.begin(), said.end(), changed(id, 7, 1, 101)), 1);
  }
  // The next move finds all of them too.
  EXPECT_EQ(v.send(amendOf(20, 102, 1, 8)),
            (Lines{changed(20, 8, 1, 102), changed(11, 7, 1, 102), changed(12, 7, 1, 102),
                   changed(13, 7, 1, 102)}));
}

TYPED_TEST(VenueShortcuts, APegMayEndOrComeWhileTheOthersMove)
{
  Venue<TypeParam> v;
  restThreePegs(v);
  v.onReport(changed(11, 7, 1, 100), cancelOf(12, 7));
  v.onReport(changed(13, 7, 1, 100), pegged(14, BUY, PegRef::Bid, 0, 2, 8));
  v.send(amendOf(1, 100, 1, 9));
  ASSERT_EQ(v.unanswered(), 0u);
  EXPECT_EQ(v.queue(BUY), (std::vector<OrderId>{1, 11, 13, 14}));
  for (const OrderId id : {1, 11, 13, 14})
  {
    EXPECT_EQ(v.priceOf(id), 100);
  }
  EXPECT_EQ(v.send(amendOf(1, 101, 1, 9)), (Lines{changed(1, 9, 1, 101), changed(11, 7, 1, 101),
                                                  changed(13, 7, 1, 101), changed(14, 8, 2, 101)}));
}

// ---- stops and pairs ----------------------------------------------------

TYPED_TEST(VenueShortcuts, APairIsDecidedWhetherOrNotAStopWaits)
{
  enum class Waiting
  {
    Nothing,
    AnotherStop,
    TheSibling,
  };
  for (const Waiting waiting : {Waiting::Nothing, Waiting::AnotherStop, Waiting::TheSibling})
  {
    SCOPED_TRACE(static_cast<int>(waiting));
    Venue<TypeParam> v;
    NewOrder winner = order(1, SELL, 100, 2, 7);
    winner.ocoGroup = kGroup;
    v.send(winner);
    NewOrder loser =
        waiting == Waiting::TheSibling ? stop(2, SELL, 90, 2, 7) : order(2, SELL, 105, 2, 7);
    loser.ocoGroup = kGroup;
    v.send(loser);
    if (waiting == Waiting::AnotherStop)
    {
      v.send(order(4, SELL, 110, 1, 8));
      v.send(stop(3, BUY, 100, 1, 9));
    }
    const Lines said = v.send(immediate(5, BUY, 100, 1, 8));
    EXPECT_EQ(
        std::count(said.begin(), said.end(), canceled(2, 7, 2, 0, CancelReason::OcoTriggered)), 1);
    EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(3, 9, 1, 0, 1))),
              waiting == Waiting::AnotherStop ? 1 : 0);
    EXPECT_EQ(v.find(2), nullptr);
    EXPECT_EQ(v.open(1), waiting == Waiting::AnotherStop ? 0 : 1);
    EXPECT_TRUE(v.reserved(9) == 0);
  }
}

// The bid of a quote fills one order of a pair: the other is off the book
// before the ask goes in.
TYPED_TEST(VenueShortcuts, APairIsDecidedBetweenTheSidesOfAQuote)
{
  for (const bool aStopWaits : {false, true})
  {
    SCOPED_TRACE(aStopWaits ? "a stop waits" : "no stop waits");
    Venue<TypeParam> v;
    for (const auto& [id, price] : {std::pair{1, 100}, std::pair{2, 105}})
    {
      NewOrder o = order(id, SELL, price, 2, 7);
      o.ocoGroup = kGroup;
      v.send(o);
    }
    if (aStopWaits)
    {
      v.send(stop(3, BUY, 120, 1, 9));
    }
    EXPECT_EQ(v.send(quoteOf(20, 30, 100, 2, 103, 1, 8, 0)),
              (Lines{done(executed(1, 7, 2, 0, 2)), done(executed(20, 8, 2, 0, 2)),
                     canceled(2, 7, 2, 0, CancelReason::OcoTriggered), accepted(30, 8, 1, 103)}));
  }
}

// What a stop does does not depend on how many of its id there were before.
TYPED_TEST(VenueShortcuts, TheIdOfAStopThatIsGoneIsFreeAndFiresAgain)
{
  Venue<TypeParam> v;
  const auto waits = [&]
  { return v.engine.snapshotAccount(7).pendingStops.size(); };
  const auto trade = [&](double price)
  {
    v.send(order(30, SELL, price, 1, 8));
    return v.send(immediate(31, BUY, price, 1, 9));
  };
  v.trade(100);
  v.send(order(40, SELL, 110, 50, 8));

  v.send(stop(1, BUY, 105, 2, 7));
  ASSERT_EQ(waits(), 1u);
  v.send(cancelOf(1, 7));
  ASSERT_EQ(waits(), 0u);
  EXPECT_EQ(trade(105), (Lines{done(executed(30, 8, 1, 0, 1)), done(executed(31, 9, 1, 0, 1))}));
  EXPECT_TRUE(v.ledger.available(7, kDeskBase) == amountOf(qty(1000))) << "a canceled stop fired";

  for (int i = 1; i <= 2; ++i)
  {
    v.trade(100);
    v.send(stop(1, BUY, 105, 2, 7));
    ASSERT_EQ(waits(), 1u);
    const Lines said = trade(105);
    EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(1, 7, 2, 0, 2))), 1);
    EXPECT_EQ(waits(), 0u);
    EXPECT_TRUE(v.ledger.available(7, kDeskBase) == amountOf(qty(1000 + 2 * i)));
  }
}

// ---- self-trade prevention ----------------------------------------------

constexpr STPMode kModes[] = {STPMode::None, STPMode::CancelNewest, STPMode::CancelOldest,
                              STPMode::CancelBoth, STPMode::Decrement};

// Order 1 is moved onto order 2 of its owner.
template <class Book>
Lines meetsItsOwn(Venue<Book>& v)
{
  v.send(order(2, BUY, 99, 4, 7));
  return v.send(amendOf(1, 99, 10, 7));
}

Lines answerOf(STPMode mode)
{
  const auto stp = CancelReason::SelfTradePrevention;
  switch (mode)
  {
    case STPMode::None:
      return {executed(2, 7, 4, 0, 4) + ", done", executed(1, 7, 4, 6, 4), changed(1, 7, 6, 99, 4)};
    case STPMode::CancelNewest:
      return {canceled(1, 7, 10, 0, stp)};
    case STPMode::CancelOldest:
      return {canceled(2, 7, 4, 0, stp), changed(1, 7, 10, 99)};
    case STPMode::CancelBoth:
      return {canceled(2, 7, 4, 0, stp), canceled(1, 7, 10, 0, stp)};
    case STPMode::Decrement:
      return {canceled(2, 7, 4, 0, stp), changed(1, 7, 6, 99)};
  }
  return {};
}

TYPED_TEST(VenueShortcuts, AnAmendKeepsTheModeOfTheOrder)
{
  for (const STPMode mode : kModes)
  {
    SCOPED_TRACE(static_cast<int>(mode));
    Venue<TypeParam> v;
    NewOrder o = order(1, SELL, 101, 10, 7);
    o.stp = mode;
    v.send(o);
    // Up, larger, smaller: each of them leaves the order in the book.
    v.send(amendOf(1, 102, 10, 7));
    v.send(amendOf(1, 0, 12, 7));
    v.send(amendOf(1, 0, 10, 7));
    ASSERT_EQ(v.open(1), 10);
    EXPECT_EQ(meetsItsOwn(v), answerOf(mode));
  }
}

TYPED_TEST(VenueShortcuts, AnOrderWithoutAModeDoesNotGetThatOfAnEarlierOne)
{
  enum class How
  {
    Canceled,
    Filled,
    Expired,
    Swept,
    HeldOnly,
  };
  for (const STPMode mode : kModes)
  {
    for (const How how : {How::Canceled, How::Filled, How::Expired, How::Swept, How::HeldOnly})
    {
      for (const bool auction : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << static_cast<int>(mode) << ", ended by "
                                          << static_cast<int>(how) << (auction ? ", auction" : ""));
        Venue<TypeParam> v;
        NewOrder o = order(1, SELL, 101, 10, 7);
        o.stp = mode;
        if (how == How::Expired)
        {
          o.tif = TimeInForce::GTD;
          o.expiryNs = SeqNanos::fromRaw(v.now + 10);
        }
        if (how == How::HeldOnly)
        {
          v.send(lastLook(6, BUY, 101, 10, 8));
          o.tif = TimeInForce::IOC;
        }
        v.send(o);
        switch (how)
        {
          case How::Canceled:
            v.send(cancelOf(1, 7));
            break;
          case How::Filled:
            v.send(immediate(5, BUY, 101, 10, 8));
            break;
          case How::Expired:
            v.now += 20;
            v.send(TimeTick{kDeskSymbol});
            break;
          case How::Swept:
            v.send(MassCancel{7, kDeskSymbol, {}});
            break;
          case How::HeldOnly:
            v.send(v.answer(6, 1, false));
            v.send(cancelOf(6, 8));
            break;
        }
        ASSERT_EQ(v.find(1), nullptr);
        EXPECT_EQ(v.send(order(1, SELL, 101, 10, 7)), (Lines{accepted(1, 7, 10, 101)}));
        if (!auction)
        {
          EXPECT_EQ(meetsItsOwn(v), answerOf(STPMode::None));
          continue;
        }
        v.admin(AdminAction::BeginPreOpen);
        v.send(order(2, BUY, 101, 4, 7));
        const Lines said = v.admin(AdminAction::OpenContinuous);
        EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(2, 7, 4, 0, 4))), 1);
        EXPECT_EQ(v.open(1), 6);
      }
    }
  }
}

// ---- what a fill says about the order -----------------------------------

TYPED_TEST(VenueShortcuts, AFillIsTheLastOneOnlyWhenNothingIsHeldElsewhere)
{
  Venue<TypeParam> v;
  v.send(lastLook(1, SELL, 100, 4, 9));
  v.send(order(2, SELL, 100.5, 3, 9));
  // 4 held, 3 traded, 3 in the book.
  const Lines entered = v.send(order(3, BUY, 101, 10, 7));
  EXPECT_EQ(std::count(entered.begin(), entered.end(), done(executed(2, 9, 3, 0, 3))), 1);
  EXPECT_EQ(std::count(entered.begin(), entered.end(), executed(3, 7, 3, 7, 3)), 1);
  ASSERT_EQ(v.open(3), 3);

  // The book has nothing of it any more, its maker has.
  const Lines last = v.send(order(4, SELL, 101, 3, 8));
  EXPECT_EQ(std::count(last.begin(), last.end(), executed(3, 7, 3, 4, 6)), 1);
  EXPECT_EQ(std::count(last.begin(), last.end(), done(executed(4, 8, 3, 0, 3))), 1);
  ASSERT_EQ(v.find(3), nullptr);

  EXPECT_EQ(v.send(v.answer(1, 3, true)),
            (Lines{done(executed(1, 9, 4, 0, 4)), done(executed(3, 7, 4, 0, 10))}));

  // With no hold at all.
  v.send(order(5, BUY, 100, 5, 7));
  const Lines part = v.send(order(6, SELL, 100, 2, 8));
  EXPECT_EQ(std::count(part.begin(), part.end(), executed(5, 7, 2, 3, 2)), 1);
  const Lines rest = v.send(order(7, SELL, 100, 3, 8));
  EXPECT_EQ(std::count(rest.begin(), rest.end(), done(executed(5, 7, 3, 0, 5))), 1);
}

// The hold of one order says nothing about the fills of another.
TYPED_TEST(VenueShortcuts, AHoldOfOneOrderLeavesTheFillsOfAnotherAlone)
{
  Venue<TypeParam> v;
  v.send(lastLook(1, SELL, 100, 4, 9));
  v.send(immediate(2, BUY, 100, 4, 8));
  ASSERT_EQ(v.engine.openHolds(), 1u);
  v.send(order(3, SELL, 101, 2, 9));
  const Lines said = v.send(order(4, BUY, 101, 2, 8));
  EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(3, 9, 2, 0, 2))), 1);
  EXPECT_EQ(std::count(said.begin(), said.end(), done(executed(4, 8, 2, 0, 2))), 1);
}

}  // namespace
