/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the reports of a changed order say. OrderModified carries two sizes:
 * leavesQty is all the order has left, the reserve of an iceberg and what last
 * look holds included, and displayLeaves is the part the book shows.
 * OrderRejected says with wasReplace whether it is about an order that an amend
 * had taken off the book.
 *
 * Every OrderModified of a Venue is compared with the book, and with what the
 * amend has had held, at the moment it is sent. Every OrderRejected is compared
 * with the command that caused it.
 */
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr int64_t WINDOW_NS = 1000;
constexpr double SAME_PRICE = 0;

constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Side other(Side s) { return s == BUY ? SELL : BUY; }

// A price `by` worse for whoever trades against `side`.
double away(Side side, double by) { return side == SELL ? 100 + by : 100 - by; }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(50);
  c.maxPrice = px(149);
  c.lastLookWindowNs = DurationNs{WINDOW_NS};
  return c;
}

SymbolConfig perpCfg()
{
  SymbolConfig c = cfg();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  return c;
}

// The account of an order is its id unless the test names one.
NewOrder limit(OrderId id, Side side, double price, double quantity, uint64_t account = 0)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(quantity);
  o.accountId = account != 0 ? account : id;
  return o;
}

NewOrder iceberg(NewOrder o, double shows)
{
  o.visibleQuantity = qty(shows);
  return o;
}

NewOrder with(NewOrder o, STPMode mode)
{
  o.stp = mode;
  return o;
}

NewOrder lastLook(NewOrder o)
{
  o.lastLook = true;
  return o;
}

NewOrder postOnly(NewOrder o)
{
  o.postOnly = true;
  return o;
}

NewOrder immediate(NewOrder o)
{
  o.tif = TimeInForce::IOC;
  return o;
}

// `quantity` is all that is to be left of the order.
ModifyOrder amend(OrderId id, double price, double quantity, uint64_t account = 0)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = SYM;
  m.newPrice = px(price);
  m.newQty = qty(quantity);
  m.accountId = account != 0 ? account : id;
  return m;
}

InboundCommand admin(AdminAction a) { return AdminCmd{SYM, a, {}}; }

// The reports of one order, one line each.
using Reports = std::vector<std::string>;

std::string changed(OrderId id, double price, double left, double shows, double traded = 0)
{
  char s[128];
  std::snprintf(s, sizeof s, "%llu at %g has %g left, shows %g, traded %g", static_cast<unsigned long long>(id), price,
                left, shows, traded);
  return s;
}

std::string refused(OrderId id, RejectReason why, bool wasReplace)
{
  return std::to_string(id) + " rejected, " + toString(why) + (wasReplace ? ", taken off the book" : "");
}

std::string notAmended(OrderId id, RejectReason why)
{
  return std::to_string(id) + " stays as it is, " + toString(why);
}

std::string canceled(OrderId id, double left)
{
  char s[96];
  std::snprintf(s, sizeof s, "%llu canceled with %g left", static_cast<unsigned long long>(id), left);
  return s;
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
class Venue
{
 public:
  explicit Venue(const SymbolConfig& c = cfg())
      : engine_(c, [this](const OutboundEvent& e)
                { on(e); }, makeBook<Book>())
  {
  }
  Venue(const Venue&) = delete;

  // Orders have to be paid for from the first call on.
  void fund(uint64_t account, double base, double quote)
  {
    ledger_.deposit(account, BASE, amountOf(qty(base)));
    ledger_.deposit(account, QUOTE, amountOf(Volume::fromDouble(quote)));
    engine_.setLedger(&ledger_, VENUE_ACCT);
  }

  // What the command says of changes, refusals and cancels. Trades are left out.
  Reports send(const InboundCommand& c)
  {
    reports_.clear();
    const auto* m = std::get_if<ModifyOrder>(&c);
    amended_ = m != nullptr ? m->id : 0;
    heldOfAmended_ = Quantity{};
    engine_.submit(c, now_);
    return reports_;
  }
  Reports send(OrderId about, const InboundCommand& c)
  {
    Reports out = send(c);
    const std::string id = std::to_string(about) + " ";
    std::erase_if(out, [&](const std::string& r)
                  { return !r.starts_with(id); });
    return out;
  }
  template <class... C>
  void all(const C&... c)
  {
    (send(InboundCommand{c}), ...);
  }
  // The answer of the maker to the hold taken last.
  Reports answer(OrderId about, bool accept)
  {
    const auto [id, maker] = holds_.back();
    return send(about, LastLookDecision{id, SYM, accept, {}, maker});
  }
  Reports wait(OrderId about, int64_t ns)
  {
    now_ += ns;
    TimeTick t;
    t.symbol = SYM;
    return send(about, t);
  }

  // Nothing at all when the order is not in the book.
  std::pair<double, double> leftAndShown(OrderId id) const
  {
    const RestingOrder* o = engine_.book().find(id);
    return o == nullptr ? std::pair{0.0, 0.0}
                        : std::pair{(o->leaves + o->hidden).toDouble(), o->leaves.toDouble()};
  }

 private:
  void on(const OutboundEvent& e)
  {
    if (const auto* m = std::get_if<OrderModified>(&e))
    {
      reports_.push_back(changed(m->id, m->price.toDouble(), m->leavesQty.toDouble(), m->displayLeaves.toDouble(),
                                 m->cumQty.toDouble()));
      auto [left, shown] = leftAndShown(m->id);
      left += m->id == amended_ ? heldOfAmended_.toDouble() : 0;
      EXPECT_EQ((std::pair{m->leavesQty.toDouble(), m->displayLeaves.toDouble()}), (std::pair{left, shown}))
          << reports_.back();
    }
    else if (const auto* r = std::get_if<OrderRejected>(&e))
    {
      reports_.push_back(refused(r->id, r->reason, r->wasReplace));
      EXPECT_EQ(r->wasReplace, amended_ != 0 && r->id == amended_) << reports_.back();
    }
    else if (const auto* c = std::get_if<CancelRejected>(&e))
    {
      reports_.push_back(notAmended(c->id, c->reason));
    }
    else if (const auto* c = std::get_if<OrderCanceled>(&e))
    {
      reports_.push_back(canceled(c->id, c->leavesQty.toDouble()));
    }
    else if (const auto* h = std::get_if<FillHeld>(&e))
    {
      holds_.emplace_back(h->heldId, h->makerAccount);
      heldOfAmended_ += h->takerId == amended_ ? h->qty : Quantity{};
    }
  }

  Ledger ledger_;
  int64_t now_{1};
  OrderId amended_{0};  // by the command being applied
  Quantity heldOfAmended_{};
  Reports reports_;
  std::vector<std::pair<uint64_t, uint64_t>> holds_;  // id, maker account
  MatchingEngine<Book> engine_;
};

template <class Book>
class VenueAmendReports : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueAmendReports, Books);

using Values = std::pair<double, double>;

// ---- both sizes of a changed order -----------------------------------------

TYPED_TEST(VenueAmendReports, AnIcebergThatGoesBackInReportsItsTotalAndItsPeak)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Venue<TypeParam> v;
    v.all(iceberg(limit(1, side, 100, 10), 2));
    EXPECT_EQ(v.send(amend(1, away(side, 1), 10)), (Reports{changed(1, away(side, 1), 10, 2)}));
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 15)), (Reports{changed(1, away(side, 1), 15, 2)}));
    EXPECT_EQ(v.send(amend(1, away(side, 2), 2)), (Reports{changed(1, away(side, 2), 2, 2)}));
    EXPECT_EQ(v.send(amend(1, away(side, 1), 1)), (Reports{changed(1, away(side, 1), 1, 1)}));
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 5)), (Reports{changed(1, away(side, 1), 5, 2)}));
  }
}

TYPED_TEST(VenueAmendReports, ACutInPlaceReportsWhatIsStillShown)
{
  Venue<TypeParam> v;
  v.all(iceberg(limit(1, SELL, 100, 20), 4));
  for (const auto& [left, shows] : {Values{12, 4}, {5, 4}, {4, 4}, {3, 3}, {1, 1}})
  {
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, left)), (Reports{changed(1, 100, left, shows)}));
  }
  // A peak that has traded in part shows the rest of it.
  v.all(iceberg(limit(2, BUY, 99, 20), 4), limit(3, SELL, 99, 3));
  EXPECT_EQ(v.send(amend(2, SAME_PRICE, 10)), (Reports{changed(2, 99, 10, 1, 3)}));
  EXPECT_EQ(v.send(amend(2, SAME_PRICE, 0.5)), (Reports{changed(2, 99, 0.5, 0.5, 3)}));
}

TYPED_TEST(VenueAmendReports, AnOrdinaryOrderReportsTheSameSizeTwice)
{
  Venue<TypeParam> v;
  v.all(limit(1, SELL, 100, 10));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 6)), (Reports{changed(1, 100, 6, 6)}));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 20)), (Reports{changed(1, 100, 20, 20)}));
  EXPECT_EQ(v.send(amend(1, 101, 8)), (Reports{changed(1, 101, 8, 8)}));
}

TYPED_TEST(VenueAmendReports, AnAuctionReportsThePeakToo)
{
  Venue<TypeParam> v;
  v.all(iceberg(limit(1, BUY, 100, 10), 2), admin(AdminAction::BeginPreOpen));
  EXPECT_EQ(v.send(amend(1, 101, 10)), (Reports{changed(1, 101, 10, 2)}));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 12)), (Reports{changed(1, 101, 12, 2)}));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 9)), (Reports{changed(1, 101, 9, 2)}));
}

TYPED_TEST(VenueAmendReports, AnAmendThatTradesReportsWhatRests)
{
  for (const Side side : {BUY, SELL})
  {
    for (const auto& [maker, shows] : {Values{3, 2}, {8, 2}, {9, 1}, {10, 0}, {12, 0}})
    {
      SCOPED_TRACE((side == BUY ? "buy into " : "sell into ") + std::to_string(maker));
      Venue<TypeParam> v;
      v.all(iceberg(limit(1, side, away(side, 1), 10), 2), limit(2, other(side), 100, maker));
      const double traded = std::min(maker, 10.0);
      EXPECT_EQ(v.send(1, amend(1, 100, 10)), (Reports{changed(1, 100, 10 - traded, shows, traded)}));
    }
  }
  Venue<TypeParam> v;
  v.all(limit(1, SELL, 101, 5), limit(2, BUY, 100, 3));
  EXPECT_EQ(v.send(1, amend(1, 100, 20)), (Reports{changed(1, 100, 17, 17, 3)}));
}

TYPED_TEST(VenueAmendReports, ARepricedPegReportsItsReserve)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Venue<TypeParam> v;
    NewOrder peg = iceberg(limit(1, side, 0, 10), 2);
    peg.peg = side == BUY ? PegRef::Bid : PegRef::Ask;
    v.all(limit(2, side, away(side, 1), 5), peg);
    EXPECT_EQ(v.send(limit(3, side, away(side, 0.5), 5)), (Reports{changed(1, away(side, 0.5), 10, 2)}));
    v.all(amend(1, SAME_PRICE, 1));
    EXPECT_EQ(v.send(limit(4, side, 100, 5)), (Reports{changed(1, 100, 1, 1)}));
  }
}

TYPED_TEST(VenueAmendReports, SelfTradePreventionReportsWhatItLeaves)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Venue<TypeParam> v;
    v.all(iceberg(limit(1, side, 100, 10), 2));
    for (const auto& [own, left, shows] : {std::tuple{3.0, 7.0, 2.0}, {5.0, 2.0, 2.0}, {1.0, 1.0, 1.0}})
    {
      EXPECT_EQ(v.send(1, with(limit(2, other(side), 100, own, 1), STPMode::Decrement)),
                (Reports{changed(1, 100, left, shows)}));
    }
  }
  Venue<TypeParam> v;
  v.all(limit(1, SELL, 100, 10));
  EXPECT_EQ(v.send(1, with(limit(2, BUY, 100, 4, 1), STPMode::Decrement)), (Reports{changed(1, 100, 6, 6)}));
}

// The uncross meets the peak first and then what comes up behind it, so the
// order is trimmed by a peak at a time.
TYPED_TEST(VenueAmendReports, AnUncrossReportsWhatItTrims)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Venue<TypeParam> v;
    v.all(admin(AdminAction::BeginPreOpen), with(iceberg(limit(1, side, 100, 6), 2), STPMode::Decrement),
          with(limit(2, other(side), 100, 5, 1), STPMode::Decrement));
    EXPECT_EQ(v.send(1, admin(AdminAction::OpenContinuous)),
              (Reports{changed(1, 100, 4, 2), changed(1, 100, 2, 2), changed(1, 100, 1, 1)}));
  }
}

TYPED_TEST(VenueAmendReports, ARefusedHoldReportsTheReserveOfItsMaker)
{
  for (const bool timeout : {false, true})
  {
    SCOPED_TRACE(timeout);
    Venue<TypeParam> v;
    v.all(lastLook(iceberg(limit(1, SELL, 100, 10), 4)), immediate(limit(2, BUY, 100, 3)));
    EXPECT_EQ(timeout ? v.wait(1, WINDOW_NS + 1) : v.answer(1, false), (Reports{changed(1, 100, 10, 4)}));
  }
}

// The size shown is compared with the book, see on().
TYPED_TEST(VenueAmendReports, ARefusedHoldReportsAllThatIsLeftOfAnOrder)
{
  const auto left = [](const Reports& r)
  { return r.size() == 1 ? r[0].substr(0, r[0].find(',')) : std::to_string(r.size()) + " reports"; };
  {
    SCOPED_TRACE("a maker whose whole peak was held");
    Venue<TypeParam> v;
    v.all(lastLook(iceberg(limit(1, SELL, 100, 10), 2)), immediate(limit(2, BUY, 100, 2)));
    EXPECT_EQ(left(v.answer(1, false)), "1 at 100 has 10 left");
  }
  {
    SCOPED_TRACE("a maker that was held whole");
    Venue<TypeParam> v;
    v.all(lastLook(limit(1, SELL, 100, 5)), immediate(limit(2, BUY, 100, 5)));
    EXPECT_EQ(v.answer(1, false), (Reports{changed(1, 100, 5, 5)}));
  }
  {
    SCOPED_TRACE("a taker whose remainder rests as an iceberg");
    Venue<TypeParam> v;
    v.all(lastLook(limit(1, SELL, 100, 3)), iceberg(limit(2, BUY, 100, 10), 2));
    EXPECT_EQ(left(v.answer(2, false)), "2 at 100 has 10 left");
  }
  {
    SCOPED_TRACE("a taker whose remainder rests");
    Venue<TypeParam> v;
    v.all(lastLook(limit(1, SELL, 100, 3)), limit(2, BUY, 100, 10));
    EXPECT_EQ(v.answer(2, false), (Reports{changed(2, 100, 10, 10)}));
  }
}

TYPED_TEST(VenueAmendReports, AnAmendedOrderThatIsHeldStillHasWhatIsHeld)
{
  Venue<TypeParam> v;
  v.all(iceberg(limit(1, SELL, 101, 10), 2), lastLook(limit(2, BUY, 100, 3)));
  EXPECT_EQ(v.send(1, amend(1, 100, 10)), (Reports{changed(1, 100, 10, 2)}));
  Venue<TypeParam> whole;
  whole.all(limit(1, SELL, 101, 10), lastLook(limit(2, BUY, 100, 10)));
  EXPECT_EQ(whole.send(1, amend(1, 100, 10)), (Reports{changed(1, 100, 10, 0)}));
}

// ---- an order that its amend takes off the book -----------------------------

TYPED_TEST(VenueAmendReports, NoMoneyForTheAmendedOrder)
{
  for (const bool auction : {false, true})
  {
    SCOPED_TRACE(auction);
    Venue<TypeParam> v;
    v.fund(1, 0, 1000);
    v.fund(2, 10, 0);
    if (auction)
    {
      v.all(admin(AdminAction::BeginPreOpen));
    }
    v.all(limit(1, BUY, 99, 10), iceberg(limit(2, SELL, 101, 10), 2));
    EXPECT_EQ(v.send(amend(1, 100.5, 10)), (Reports{refused(1, RejectReason::InsufficientFunds, true)}));
    EXPECT_EQ(v.send(amend(2, SAME_PRICE, 11)), (Reports{refused(2, RejectReason::InsufficientFunds, true)}));
    EXPECT_EQ(v.send(amend(1, 99, 10)), (Reports{notAmended(1, RejectReason::UnknownOrder)}));
  }
}

TYPED_TEST(VenueAmendReports, AnAmendedOrderPastThePositionLimit)
{
  SymbolConfig c = perpCfg();
  c.maxPositionQty = qty(10);
  Venue<TypeParam> v(c);
  v.all(iceberg(limit(1, BUY, 100, 8), 2), limit(2, SELL, 101, 8));
  EXPECT_EQ(v.send(amend(1, 99, 11)), (Reports{refused(1, RejectReason::PositionLimitExceeded, true)}));
  EXPECT_EQ(v.send(amend(2, SAME_PRICE, 11)), (Reports{refused(2, RejectReason::PositionLimitExceeded, true)}));
}

TYPED_TEST(VenueAmendReports, AnAmendedOrderWithNothingLeftToReduce)
{
  Venue<TypeParam> v(perpCfg());
  v.all(limit(10, SELL, 100, 5), limit(11, BUY, 100, 5, 1));
  NewOrder reduce = limit(1, SELL, 101, 5);
  reduce.reduceOnly = true;
  v.all(reduce, limit(12, BUY, 100, 5), limit(13, SELL, 100, 5, 1));
  EXPECT_EQ(v.send(amend(1, 102, 5)), (Reports{refused(1, RejectReason::InvalidQuantity, true)}));
}

TYPED_TEST(VenueAmendReports, APostOnlyOrderAmendedIntoTheMarket)
{
  for (const Side side : {BUY, SELL})
  {
    SCOPED_TRACE(side == BUY ? "buy" : "sell");
    Venue<TypeParam> v;
    v.all(postOnly(iceberg(limit(1, side, away(side, 1), 8), 2)), limit(2, other(side), 100, 4));
    EXPECT_EQ(v.send(amend(1, 100, 8)), (Reports{refused(1, RejectReason::PostOnlyWouldCross, true)}));
  }
}

// ---- refusals that take nothing off the book --------------------------------

TYPED_TEST(VenueAmendReports, AnOrderRefusedOnEntry)
{
  SymbolConfig c = perpCfg();
  c.maxPositionQty = qty(10);
  Venue<TypeParam> v(c);
  v.all(limit(1, SELL, 100, 5));
  EXPECT_EQ(v.send(limit(1, SELL, 101, 5)), (Reports{refused(1, RejectReason::DuplicateOrderId, false)}));
  EXPECT_EQ(v.send(postOnly(limit(2, BUY, 100, 5))), (Reports{refused(2, RejectReason::PostOnlyWouldCross, false)}));
  EXPECT_EQ(v.send(limit(2, BUY, 99, 11)), (Reports{refused(2, RejectReason::PositionLimitExceeded, false)}));
  EXPECT_EQ(v.send(limit(2, BUY, 149.5, 5)), (Reports{refused(2, RejectReason::InvalidPrice, false)}));
  EXPECT_EQ(v.leftAndShown(1), (Values{5, 5}));

  Venue<TypeParam> poor;
  poor.fund(1, 0, 100);
  EXPECT_EQ(poor.send(limit(1, BUY, 100, 5)), (Reports{refused(1, RejectReason::InsufficientFunds, false)}));
}

TYPED_TEST(VenueAmendReports, ARefusalThatNamesAnotherOrder)
{
  Venue<TypeParam> v;
  Quote q;
  q.bidId = 1;
  q.askId = 2;
  q.symbol = SYM;
  q.accountId = 7;
  q.bidPrice = px(99);
  q.bidQty = qty(5);
  q.askPrice = px(101);
  q.askQty = qty(5);
  v.all(q);
  q.askPrice = px(149.5);
  EXPECT_EQ(v.send(q), (Reports{refused(1, RejectReason::InvalidPrice, false)}));
  EXPECT_EQ(v.send(LastLookDecision{1, SYM, false, {}, 7}), (Reports{refused(1, RejectReason::UnknownOrder, false)}));
  EXPECT_EQ(v.leftAndShown(1), (Values{5, 5}));
}

// The amended order trades and sets off a stop, and the stop is what is refused.
TYPED_TEST(VenueAmendReports, AStopRefusedInTheCourseOfAnAmend)
{
  Venue<TypeParam> v;
  NewOrder stop = postOnly(limit(3, BUY, 101, 5));
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = px(100);
  v.all(limit(4, BUY, 99, 1), limit(5, SELL, 99, 1), limit(1, BUY, 98, 3), limit(2, SELL, 100, 5), stop);
  EXPECT_EQ(v.send(amend(1, 100, 3)),
            (Reports{changed(1, 100, 0, 0, 3), refused(3, RejectReason::PostOnlyWouldCross, false)}));
}

TYPED_TEST(VenueAmendReports, AnAmendRefusedBeforeTheOrderIsTouched)
{
  Venue<TypeParam> v;
  v.all(iceberg(limit(1, SELL, 100, 10), 2));
  EXPECT_EQ(v.send(amend(1, 149.5, 10)), (Reports{notAmended(1, RejectReason::InvalidPrice)}));
  EXPECT_EQ(v.send(amend(1, 100.005, 10)), (Reports{notAmended(1, RejectReason::TickSizeViolation)}));
  EXPECT_EQ(v.send(amend(1, 101, 10, 2)), (Reports{notAmended(1, RejectReason::NotOrderOwner)}));
  EXPECT_EQ(v.leftAndShown(1), (Values{10, 2}));
}

TYPED_TEST(VenueAmendReports, AnAmendedOrderCanceledForASelfTradeIsNotARejectedOne)
{
  Venue<TypeParam> v;
  v.all(with(iceberg(limit(1, SELL, 101, 10), 2), STPMode::CancelNewest), limit(2, BUY, 100, 3, 1));
  EXPECT_EQ(v.send(1, amend(1, 100, 10)), (Reports{canceled(1, 10)}));
}

}  // namespace
