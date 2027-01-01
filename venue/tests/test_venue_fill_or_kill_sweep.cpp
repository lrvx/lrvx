/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The promise of a fill-or-kill, against an immediate-or-cancel twin on the same
 * book: it does event for event what the twin does when the twin fills whole,
 * and otherwise is refused and changes nothing. Position limits, icebergs,
 * orders of its own, last look and one-cancels-other groups all decide what
 * "fills whole" means. Every case runs on both matching books.
 */
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t OWN = 1;
constexpr uint64_t ACCOUNTS = 4;
constexpr OrderId TAKER = 99;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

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
NewOrder iceberg(NewOrder o, double shown)
{
  o.visibleQuantity = qty(shown);
  return o;
}
NewOrder fillOrKill(NewOrder o)
{
  o.tif = TimeInForce::FOK;
  return o;
}

template <class Book>
Book makeBook();
template <>
MatchingBook makeBook<MatchingBook>()
{
  return MatchingBook{};
}
template <>
LadderBook makeBook<LadderBook>()
{
  return LadderBook{LadderBook::Config{0, px(0.01).raw(), 16000, 1 << 12}};
}

struct Shape
{
  MatchPolicy policy{MatchPolicy::PriceTimeFifo};
  bool perp{true};  // positions exist, and with them the limits
  bool lastLook{false};
};

template <class Book>
struct Venue
{
  std::vector<OutboundEvent> ev;
  Ledger ledger;
  MatchingEngine<Book> eng;

  static SymbolConfig config(const Shape& shape)
  {
    SymbolConfig c;
    c.id = SYM;
    c.tickSize = px(0.01);
    c.minPrice = px(50.0);
    c.maxPrice = px(150.0);
    c.quoteAsset = QUOTE;
    if (shape.perp)
    {
      c.linearPerp = true;
      c.initialMarginBps = 1000;
    }
    if (shape.lastLook)
    {
      c.lastLookWindowNs = DurationNs{1'000'000'000};
    }
    return c;
  }

  explicit Venue(const Shape& shape)
      : eng(config(shape), [this](const OutboundEvent& e)
            { ev.push_back(e); }, makeBook<Book>(), shape.policy)
  {
    if (shape.perp)
    {
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        ledger.deposit(a, QUOTE, amountOf(Volume::fromDouble(1e6)));
      }
      eng.setLedger(&ledger, 999);
    }
  }

  void cap(uint64_t account, double q)
  {
    SetAccountRiskLimits c;
    c.symbol = SYM;
    c.account = account;
    c.fields = AccountRiskMaxPosition;
    c.maxPositionQty = qty(q);
    eng.submit(InboundCommand{c}, 0);
  }

  Quantity taken(OrderId maker) const
  {
    Quantity q{};
    for (const auto& e : ev)
    {
      if (const auto* t = std::get_if<Trade>(&e); t != nullptr && t->makerId == maker)
      {
        q += t->quantity;
      }
    }
    return q;
  }

  template <class T>
  bool any(OrderId id) const
  {
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<T>(&e); x != nullptr && x->id == id)
      {
        return true;
      }
    }
    return false;
  }

  bool filledWhole(OrderId id) const
  {
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<OrderExecuted>(&e);
          x != nullptr && x->id == id && x->complete)
      {
        return true;
      }
    }
    return false;
  }

  template <class T>
  bool anyOf(const std::vector<OrderId>& ids) const
  {
    return std::any_of(ids.begin(), ids.end(), [this](OrderId id)
                       { return any<T>(id); });
  }

  uint64_t said() const
  {
    uint64_t h = 0;
    for (const auto& e : ev)
    {
      h = hashEvent(h, e);
    }
    return h;
  }

  // Everything that rests, in queue order, every position, and the count of
  // orders a pro-rata split left out.
  std::vector<std::vector<int64_t>> state() const
  {
    std::vector<std::vector<int64_t>> out;
    eng.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          out.push_back({static_cast<int64_t>(o.id), o.price.raw(), o.leaves.raw(),
                         o.hidden.raw(), o.cumQty.raw()});
        });
    for (uint64_t a = 1; a <= ACCOUNTS; ++a)
    {
      out.push_back({eng.positionQty(a)});
    }
    out.push_back({static_cast<int64_t>(eng.skippedRiskProRata())});
    return out;
  }
};

// What the order can reach on the other side.
struct Depth
{
  bool firm{true};           // no last-look order it could trade with
  std::vector<OrderId> own;  // its own, by the scope of self-trade prevention
};

const char* name(MatchPolicy p) { return p == MatchPolicy::ProRata ? "pro-rata" : "price-time"; }

constexpr MatchPolicy kPolicies[] = {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata};

}  // namespace

template <class Book>
class FillOrKillSweep : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(FillOrKillSweep, Books);

// The account sells 9 of the 10 it may, two at a time from the iceberg and five
// from the order that stands between the peaks. Neither order is pulled.
TYPED_TEST(FillOrKillSweep, AnIcebergDoesNotUseUpTheLimitAheadOfTheQueue)
{
  Venue<TypeParam> v({});
  v.cap(2, 10);
  v.eng.submit(iceberg(limit(1, Side::SELL, 100, 10, 2), 2));
  v.eng.submit(limit(2, Side::SELL, 100, 5, 2));
  v.ev.clear();
  v.eng.submit(fillOrKill(limit(TAKER, Side::BUY, 100, 9, OWN)));

  EXPECT_TRUE(v.filledWhole(TAKER));
  EXPECT_EQ(v.taken(1), qty(4));
  EXPECT_EQ(v.taken(2), qty(5));
  EXPECT_FALSE(v.template any<OrderCanceled>(1));
  EXPECT_FALSE(v.template any<OrderCanceled>(2));
}

// The account is long 10 and offers 15: ten that may only reduce, a lot at a
// time, and a plain five between the peaks. After five of each the position is
// closed, and what is left of the iceberg may not trade.
TYPED_TEST(FillOrKillSweep, AReduceOnlyIcebergDoesNotSellMoreThanThePosition)
{
  for (const bool enoughBehind : {false, true})
  {
    SCOPED_TRACE(enoughBehind ? "the next price has the rest" : "there is no more");
    Venue<TypeParam> v({});
    v.eng.submit(limit(1, Side::BUY, 100, 10, 2));
    v.eng.submit(limit(2, Side::SELL, 100, 10, 3));
    NewOrder closing = iceberg(limit(3, Side::SELL, 104, 10, 2), 1);
    closing.reduceOnly = true;
    v.eng.submit(closing);
    v.eng.submit(limit(4, Side::SELL, 104, 5, 2));
    if (enoughBehind)
    {
      v.eng.submit(limit(5, Side::SELL, 108, 7, 3));
    }
    ASSERT_EQ(v.eng.positionQty(2), qty(10).raw());
    const auto before = v.state();
    v.ev.clear();
    v.eng.submit(fillOrKill(limit(TAKER, Side::BUY, 109, 15, OWN)));

    if (!enoughBehind)
    {
      EXPECT_TRUE(v.template any<OrderRejected>(TAKER));
      EXPECT_EQ(v.ev.size(), 1U);
      EXPECT_EQ(v.state(), before);
      continue;
    }
    EXPECT_TRUE(v.filledWhole(TAKER));
    EXPECT_EQ(v.taken(3), qty(5));
    EXPECT_EQ(v.taken(4), qty(5));
    EXPECT_EQ(v.taken(5), qty(5));
    EXPECT_EQ(v.eng.positionQty(2), 0);
  }
}

// Its own iceberg moves no position, but only the peak of it comes before the
// order of the other account, which takes the aggressor to its limit.
TYPED_TEST(FillOrKillSweep, TheReserveOfItsOwnIcebergDoesNotHideItsLimit)
{
  Venue<TypeParam> v({});
  v.cap(OWN, 3);
  v.eng.submit(iceberg(limit(1, Side::SELL, 100, 10, OWN), 2));
  v.eng.submit(limit(2, Side::SELL, 100, 5, 2));
  const auto before = v.state();
  v.ev.clear();
  v.eng.submit(fillOrKill(limit(TAKER, Side::BUY, 100, 8, OWN)));

  EXPECT_TRUE(v.template any<OrderRejected>(TAKER));
  EXPECT_EQ(v.ev.size(), 1U);
  EXPECT_EQ(v.state(), before);
}

// The first order in the queue is at its limit and has a hold of its own. It
// takes that back, goes behind the queue, and is pulled when it is met again:
// the aggressor goes on to the next price.
TYPED_TEST(FillOrKillSweep, AnOrderAtItsLimitThatTookItsHoldBackDoesNotStopIt)
{
  Venue<TypeParam> v({MatchPolicy::PriceTimeFifo, true, true});
  v.eng.submit(limit(1, Side::SELL, 60, 3, 2));
  v.eng.submit(limit(2, Side::BUY, 60, 3, 4));
  NewOrder bid = limit(3, Side::BUY, 100, 2, 4);
  bid.lastLook = true;
  v.eng.submit(bid);
  v.eng.submit(limit(4, Side::SELL, 100, 5, 2));
  v.eng.submit(limit(5, Side::SELL, 100, 4, 3));
  v.eng.submit(limit(6, Side::SELL, 101, 5, 3));
  v.cap(2, 3);
  ASSERT_EQ(v.eng.openHolds(), 1U);
  v.ev.clear();
  v.eng.submit(fillOrKill(limit(TAKER, Side::BUY, 101, 9, OWN)));

  EXPECT_TRUE(v.filledWhole(TAKER));
  EXPECT_EQ(v.taken(4), qty(0));
  EXPECT_EQ(v.taken(5), qty(4));
  EXPECT_EQ(v.taken(6), qty(5));
  EXPECT_TRUE(v.template any<OrderCanceled>(4));
  EXPECT_EQ(v.eng.openHolds(), 0U);
}

// The limit of the aggressor is just enough, and decides nothing about who
// trades: the level is shared in proportion to size.
TYPED_TEST(FillOrKillSweep, ProRataSharesTheLevelWithinTheLimitOfTheAggressor)
{
  Venue<TypeParam> v({MatchPolicy::ProRata, true, false});
  v.cap(OWN, 10);
  v.eng.submit(limit(1, Side::SELL, 100, 10, 2));
  v.eng.submit(limit(2, Side::SELL, 100, 10, 3));
  v.eng.submit(fillOrKill(limit(TAKER, Side::BUY, 100, 10, OWN)));

  EXPECT_TRUE(v.filledWhole(TAKER));
  EXPECT_EQ(v.taken(1), qty(5));
  EXPECT_EQ(v.taken(2), qty(5));
}

// Every pass over the level shows the next peak of the iceberg, which has room
// for all of the order when the account that is at its limit has none.
TYPED_TEST(FillOrKillSweep, ProRataGoesOverTheLevelUntilTheOrderIsFilled)
{
  Venue<TypeParam> v({MatchPolicy::ProRata, true, false});
  v.cap(2, 3);
  v.eng.submit(limit(1, Side::SELL, 100, 10, 2));
  v.eng.submit(iceberg(limit(2, Side::SELL, 100, 20, 3), 5));
  v.eng.submit(fillOrKill(limit(TAKER, Side::BUY, 100, 23, OWN)));

  EXPECT_TRUE(v.filledWhole(TAKER));
  EXPECT_EQ(v.taken(1), qty(3));
  EXPECT_EQ(v.taken(2), qty(20));
}

// The account has 5 on offer. A limit of 8 does not cut that, one of 4 does, and
// each order answers for itself.
TYPED_TEST(FillOrKillSweep, OnlyALimitThatCutsAnOrderIsCountedAsAConstraint)
{
  Venue<TypeParam> v({MatchPolicy::ProRata, true, false});
  v.eng.submit(limit(1, Side::SELL, 100, 5, 2));
  v.eng.submit(limit(2, Side::SELL, 100, 10, 3));
  uint64_t orders = 0;
  for (const auto& [most, constrained] : {std::pair{8, 0U}, std::pair{4, 1U}, std::pair{100, 1U}})
  {
    SCOPED_TRACE(most);
    v.cap(2, most);
    const OrderId id = TAKER + orders;
    v.eng.submit(fillOrKill(limit(id, Side::BUY, 100, orders == 0 ? 10 : 1, OWN)));
    EXPECT_TRUE(v.filledWhole(id));
    EXPECT_EQ(v.eng.fillOrKillPrechecks(), ++orders);
    EXPECT_EQ(v.eng.fillOrKillRiskConstrained(), constrained);
  }
}

// Admission keeps last-look orders off a pro-rata book. A book that has one all
// the same does not fill an all-or-none order in part.
TYPED_TEST(FillOrKillSweep, ALastLookOrderOnAProRataBookIsNotFirm)
{
  TypeParam book = makeBook<TypeParam>();
  for (const OrderId id : {1, 2})
  {
    RestingOrder o;
    o.id = id;
    o.accountId = 2;
    o.price = px(100);
    o.leaves = qty(5);
    o.lastLook = id == 1;
    ASSERT_EQ(book.addResting(Side::SELL, o), BookAddResult::Accepted);
  }
  Matcher<TypeParam> matcher(MatchPolicy::ProRata);
  int events = 0;
  const MatchOutcome out = matcher.cross(
      fillOrKill(limit(TAKER, Side::BUY, 100, 10, OWN)), book, []
      { return uint64_t{1}; },
      [&events](const OutboundEvent&)
      { ++events; });

  EXPECT_EQ(out.reject, RejectReason::FillOrKillUnfulfillable);
  EXPECT_EQ(events, 0);
}

TYPED_TEST(FillOrKillSweep, ItFillsExactlyWhenAnImmediateOrderFillsWhole)
{
  std::mt19937 rng(20270102);
  const auto pick = [&rng](int lo, int hi)
  { return lo + static_cast<int>(rng() % static_cast<unsigned>(hi - lo + 1)); };
  const auto oneIn = [&pick](int n)
  { return pick(1, n) == 1; };

  const char* env = std::getenv("LRVX_FUZZ_OPS");
  const int rounds = env != nullptr ? std::atoi(env) : 6000;
  int filled = 0;
  int refused = 0;
  int notFirm = 0;
  int limited = 0;
  int holding = 0;
  for (int round = 0; round < rounds; ++round)
  {
    Shape shape;
    shape.policy = kPolicies[pick(0, 1)];
    shape.perp = !oneIn(4);
    shape.lastLook = shape.policy == MatchPolicy::PriceTimeFifo && oneIn(2);
    const Side side = oneIn(2) ? Side::BUY : Side::SELL;
    const Side makers = side == Side::BUY ? Side::SELL : Side::BUY;
    // Prices count away from the touch of the side that is swept.
    const auto at = [&](int away)
    { return 100.0 + (side == Side::BUY ? away : -away); };

    std::vector<InboundCommand> setup;
    std::array<uint64_t, ACCOUNTS + 1> firm{};
    for (uint64_t a = 1; a <= ACCOUNTS; ++a)
    {
      firm[a] = a;
      if (oneIn(6))
      {
        firm[a] = 50;
        setup.push_back(SetStpGroup{SYM, {}, a, 50});
      }
    }
    OrderId id = 0;
    // Positions, traded where nothing of the case rests. Some of the trades are
    // all-or-none themselves: what is worked out for one is not kept for the next.
    for (int i = shape.perp ? pick(0, 3) : 0; i > 0; --i)
    {
      const double size = pick(1, 8);
      const auto a = static_cast<uint64_t>(pick(1, ACCOUNTS));
      const auto b = static_cast<uint64_t>(pick(1, ACCOUNTS));
      setup.push_back(limit(++id, Side::SELL, 60, size, a));
      const NewOrder buy = limit(++id, Side::BUY, 60, size, b);
      setup.push_back(oneIn(2) ? fillOrKill(buy) : buy);
    }
    // Orders the makers trade with on their way in: with last look they leave
    // a maker of the case with a hold.
    for (int i = shape.lastLook ? pick(0, 2) : 0; i > 0; --i)
    {
      const int size = pick(1, 4);
      const auto account = static_cast<uint64_t>(pick(1, ACCOUNTS));
      NewOrder o = limit(++id, side, at(0), size, account);
      o.lastLook = true;
      setup.push_back(o);
    }
    for (int i = pick(1, 8); i > 0; --i)
    {
      const int size = pick(1, 9);
      const int level = pick(0, 2);
      const auto account = static_cast<uint64_t>(pick(1, ACCOUNTS));
      NewOrder o = limit(++id, makers, at(level), size, account);
      if (size > 1 && oneIn(3))
      {
        o = iceberg(o, pick(1, size - 1));
      }
      o.reduceOnly = shape.perp && oneIn(4);
      o.lastLook = shape.lastLook && oneIn(5);
      o.ocoGroup = oneIn(4) ? static_cast<uint64_t>(pick(1, 2)) : 0;
      setup.push_back(o);
    }
    // The limits come last: they bind the orders that rest already.
    if (shape.perp)
    {
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        if (oneIn(2))
        {
          SetAccountRiskLimits c;
          c.symbol = SYM;
          c.account = a;
          c.fields = AccountRiskMaxPosition;
          c.maxPositionQty = qty(pick(1, 14));
          setup.push_back(c);
        }
      }
    }
    const int reach = pick(0, 2);
    const int wanted = pick(1, 16);
    NewOrder taker = limit(TAKER, side, at(reach), wanted, OWN);
    taker.type = oneIn(5) ? OrderType::MARKET : OrderType::LIMIT;
    taker.stp = oneIn(2) ? STPMode::None : static_cast<STPMode>(pick(1, 4));
    taker.reduceOnly = shape.perp && oneIn(6);

    const auto play = [&](TimeInForce tif)
    {
      auto v = std::make_unique<Venue<TypeParam>>(shape);
      for (const InboundCommand& c : setup)
      {
        v->eng.submit(c, 0);
      }
      const bool holds = v->eng.openHolds() > 0;
      auto before = v->state();
      v->ev.clear();
      NewOrder o = taker;
      o.tif = tif;
      Depth depth;
      v->eng.book().forEachOrder(
          [&](const RestingOrder& m)
          {
            const bool reached = o.type == OrderType::MARKET ||
                                 (side == Side::BUY ? m.price <= o.price : m.price >= o.price);
            if (m.side != makers || !reached)
            {
              return;
            }
            const bool prevents = o.stp != STPMode::None;
            const bool own = prevents ? firm[m.accountId] == firm[OWN] : m.accountId == OWN;
            if (own)
            {
              depth.own.push_back(m.id);
            }
            depth.firm = depth.firm && (!m.lastLook || (own && prevents));
          });
      v->eng.submit(InboundCommand{o}, 0);
      return std::tuple{std::move(v), std::move(before), std::move(depth), holds};
    };
    const auto [ioc, iocBefore, depth, holds] = play(TimeInForce::IOC);
    const auto [fok, before, fokDepth, fokHolds] = play(TimeInForce::FOK);

    std::ostringstream what;
    what << "round " << round << ' ' << name(shape.policy) << (shape.perp ? " perp" : " spot")
         << (shape.lastLook ? " last look" : "") << " stp " << static_cast<int>(taker.stp);
    SCOPED_TRACE(what.str());
    // An order of its own got a hold back and went behind the queue: trimmed, or
    // at its limit and no longer, once the aggressor has moved the position. On
    // paper such an order is gone when it is first met.
    const bool cameBack = ioc->template anyOf<OrderModified>(depth.own);
    if (cameBack && taker.stp == STPMode::None)
    {
      EXPECT_TRUE(fok->filledWhole(TAKER) || (fok->ev.size() == 1 && fok->state() == before));
      continue;
    }
    // Every mode but cancel-oldest ends or trims an order that meets its own.
    const bool stopped =
        taker.stp != STPMode::None && taker.stp != STPMode::CancelOldest &&
        (cameBack || ioc->template anyOf<OrderCanceled>(depth.own));
    if (ioc->template any<OrderRejected>(TAKER) ||
        (ioc->filledWhole(TAKER) && !stopped && depth.firm))
    {
      ++filled;
      EXPECT_EQ(fok->said(), ioc->said());
      EXPECT_EQ(fok->state(), ioc->state());
      limited += fok->eng.fillOrKillRiskConstrained() > 0 ? 1 : 0;
      holding += holds ? 1 : 0;
    }
    else
    {
      ++(depth.firm ? refused : notFirm);
      ASSERT_EQ(fok->ev.size(), 1U);
      const auto* rejected = std::get_if<OrderRejected>(&fok->ev[0]);
      ASSERT_NE(rejected, nullptr);
      EXPECT_EQ(rejected->reason, RejectReason::FillOrKillUnfulfillable);
      EXPECT_EQ(fok->state(), before);
    }
    if (::testing::Test::HasFailure())
    {
      return;
    }
  }
  EXPECT_GT(filled, rounds / 10);
  EXPECT_GT(refused, rounds / 10);
  EXPECT_GT(notFirm, rounds / 100);
  EXPECT_GT(limited, rounds / 100);
  EXPECT_GT(holding, rounds / 100);
}
