/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A sweep that reaches a position limit part of the way: no account is taken
 * past its limit, however its orders share a level, and a print of an account
 * against its own order, which moves no position, is not cut into pieces by it.
 * Every case runs on both matching books and under both policies.
 */
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <random>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t OWN = 1;
constexpr uint64_t ACCOUNTS = 6;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

NewOrder limit(OrderId id, Side s, double p, Quantity q, uint64_t acct)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = q;
  o.accountId = acct;
  return o;
}
NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct)
{
  return limit(id, s, p, qty(q), acct);
}
NewOrder reduceOnly(NewOrder o)
{
  o.reduceOnly = true;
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

// A perp with money behind every account: positions exist, and so do limits.
template <class Book>
struct Venue
{
  std::vector<OutboundEvent> ev;
  Ledger ledger;
  MatchingEngine<Book> eng;

  static SymbolConfig config()
  {
    SymbolConfig c;
    c.id = SYM;
    c.tickSize = px(0.01);
    c.minPrice = px(50.0);
    c.maxPrice = px(150.0);
    c.quoteAsset = QUOTE;
    c.linearPerp = true;
    c.initialMarginBps = 1000;
    c.lastLookWindowNs = DurationNs{1'000'000'000};
    return c;
  }

  explicit Venue(MatchPolicy policy)
      : eng(config(), [this](const OutboundEvent& e)
            { ev.push_back(e); }, makeBook<Book>(), policy)
  {
    for (uint64_t a = 1; a <= ACCOUNTS; ++a)
    {
      ledger.deposit(a, QUOTE, amountOf(Volume::fromDouble(1e6)));
    }
    eng.setLedger(&ledger, 999);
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

  // `account` holds `q` more (sold short when negative), traded away from the
  // prices the cases use.
  void position(uint64_t account, double q)
  {
    const Side side = q > 0 ? Side::BUY : Side::SELL;
    const uint64_t other = account == ACCOUNTS ? 1 : ACCOUNTS;
    eng.submit(limit(next_++, q > 0 ? Side::SELL : Side::BUY, 60, std::abs(q), other));
    eng.submit(limit(next_++, side, 60, std::abs(q), account));
    ev.clear();
  }

  Quantity held(uint64_t account) const { return Quantity::fromRaw(eng.positionQty(account)); }

  template <class T>
  std::vector<T> all() const
  {
    std::vector<T> out;
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<T>(&e))
      {
        out.push_back(*x);
      }
    }
    return out;
  }

  Quantity taken(OrderId maker) const
  {
    Quantity q{};
    for (const Trade& t : all<Trade>())
    {
      q += t.makerId == maker ? t.quantity : Quantity{};
    }
    return q;
  }

  std::vector<OrderCanceled> cancels(OrderId id) const
  {
    std::vector<OrderCanceled> out;
    for (const OrderCanceled& c : all<OrderCanceled>())
    {
      if (c.id == id)
      {
        out.push_back(c);
      }
    }
    return out;
  }

 private:
  OrderId next_ = 100000;
};

constexpr MatchPolicy kPolicies[] = {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata};

const char* name(MatchPolicy p) { return p == MatchPolicy::ProRata ? "pro-rata" : "price-time"; }

}  // namespace

template <class Book>
class PositionLimitSweep : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(PositionLimitSweep, Books);

// The room left to the limit is a sliver; the trade is still one trade.
TYPED_TEST(PositionLimitSweep, APrintAgainstItsOwnOrderIsNotCutByTheRoomLeft)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.cap(OWN, 5);
    v.position(OWN, 4.9999);
    v.eng.submit(limit(1, Side::SELL, 100, 4, OWN));
    v.eng.submit(limit(2, Side::BUY, 100, 4, OWN));

    const auto trades = v.template all<Trade>();
    ASSERT_EQ(trades.size(), 1U);
    EXPECT_EQ(trades[0].quantity, qty(4));
    EXPECT_EQ(v.held(OWN), qty(4.9999));
    EXPECT_TRUE(v.eng.book().empty());
  }
}

TYPED_TEST(PositionLimitSweep, AFillOrKillAgainstItsOwnOrderFillsWithASliverOfRoom)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.cap(OWN, 5);
    v.position(OWN, 4.9999);
    v.eng.submit(limit(1, Side::SELL, 100, 4, OWN));
    v.eng.submit(fillOrKill(limit(2, Side::BUY, 100, 4, OWN)));

    ASSERT_EQ(v.template all<Trade>().size(), 1U);
    EXPECT_EQ(v.taken(1), qty(4));
  }
}

// An account that may not buy at all buys nothing, from itself either.
TYPED_TEST(PositionLimitSweep, AnAccountAtItsLimitDoesNotTradeWithItself)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.position(OWN, 5);
    v.eng.submit(limit(1, Side::SELL, 100, 4, OWN));
    v.eng.submit(limit(2, Side::BUY, 99, 4, OWN));
    v.cap(OWN, 5);
    v.ev.clear();
    v.eng.submit(limit(3, Side::SELL, 99, 1, OWN));

    EXPECT_TRUE(v.template all<Trade>().empty());
    const auto gone = v.cancels(2);
    ASSERT_EQ(gone.size(), 1U);
    EXPECT_EQ(gone[0].reason, CancelReason::PositionLimitExceeded);
  }
}

// Each order alone would fit. Together they would take the account past what
// it may hold.
TYPED_TEST(PositionLimitSweep, OrdersOfOneAccountShareItsLimit)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.cap(2, 10);
    v.eng.submit(limit(1, Side::SELL, 100, 10, 2));
    v.eng.submit(limit(2, Side::SELL, 100, 10, 2));
    v.eng.submit(limit(3, Side::SELL, 100, 10, 3));
    v.eng.submit(limit(9, Side::BUY, 100, 30, OWN));

    EXPECT_EQ(v.held(2), qty(-10));
    EXPECT_EQ(v.held(3), qty(-10));
    EXPECT_EQ(v.held(OWN), qty(20));
  }
}

TYPED_TEST(PositionLimitSweep, ReduceOnlyOrdersOfOneAccountCloseItsPositionOnce)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.position(2, 20);
    v.eng.submit(reduceOnly(limit(1, Side::SELL, 100, 10, 2)));
    v.eng.submit(reduceOnly(limit(2, Side::SELL, 100, 10, 2)));
    v.position(2, -10);
    ASSERT_EQ(v.held(2), qty(10));
    v.eng.submit(limit(9, Side::BUY, 100, 20, OWN));

    EXPECT_EQ(v.held(2), qty(0));
    EXPECT_EQ(v.held(OWN), qty(10));
  }
}

// An ordinary order ahead of a reduce-only one moves the same position, though
// no limit cuts the ordinary one.
TYPED_TEST(PositionLimitSweep, AReduceOnlyOrderSeesWhatTheOrdinaryOneBeforeItSells)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.position(2, 10);
    v.eng.submit(limit(1, Side::SELL, 100, 7, 2));
    v.eng.submit(reduceOnly(limit(2, Side::SELL, 100, 10, 2)));
    v.eng.submit(limit(9, Side::BUY, 100, 17, OWN));

    EXPECT_EQ(v.taken(1), qty(7));
    EXPECT_EQ(v.taken(2), qty(3));
    EXPECT_EQ(v.held(2), qty(0));
  }
}

// The plan of a fill-or-kill bounds the makers of one account together too, the
// ones that come after the order is covered included: pro-rata trades with them.
TYPED_TEST(PositionLimitSweep, AFillOrKillKeepsEveryAccountOfTheLevelWithinItsLimit)
{
  for (const MatchPolicy policy : kPolicies)
  {
    SCOPED_TRACE(name(policy));
    Venue<TypeParam> v(policy);
    v.cap(2, 10);
    v.eng.submit(limit(1, Side::SELL, 100, 30, 3));
    v.eng.submit(limit(2, Side::SELL, 100, 10, 2));
    v.eng.submit(limit(3, Side::SELL, 100, 10, 2));
    v.eng.submit(limit(4, Side::SELL, 100, 10, 2));
    v.eng.submit(fillOrKill(limit(9, Side::BUY, 100, 30, OWN)));

    EXPECT_EQ(v.held(OWN), qty(30));
    EXPECT_GE(v.held(2), qty(-10));
  }
}

// The limit runs out inside the level. The other accounts give what is left of
// it, the aggressor's own order the same half of its size, and the remainder of
// the aggressor is canceled.
TYPED_TEST(PositionLimitSweep, ALevelWithItsOwnOrderIsSharedUpToTheLimit)
{
  Venue<TypeParam> v(MatchPolicy::ProRata);
  v.cap(OWN, 3);
  v.eng.submit(limit(1, Side::SELL, 100, 4, 2));
  v.eng.submit(limit(2, Side::SELL, 100, 2, 3));
  v.eng.submit(limit(3, Side::SELL, 100, 4, 4));
  v.position(4, -1);  // the level is not all the account has
  NewOrder own = limit(4, Side::SELL, 100, 3, OWN);
  v.eng.submit(own);
  v.eng.submit(limit(9, Side::BUY, 100, 13, OWN));

  EXPECT_EQ(v.taken(1) + v.taken(2) + v.taken(3), qty(3));
  EXPECT_EQ(v.taken(1), qty(1.2));
  EXPECT_EQ(v.taken(2), qty(0.6));
  EXPECT_EQ(v.taken(3), qty(1.2));
  EXPECT_EQ(v.taken(4), qty(0.9));
  EXPECT_EQ(v.held(OWN), qty(3));
  const auto gone = v.cancels(9);
  ASSERT_EQ(gone.size(), 1U);
  EXPECT_EQ(gone[0].reason, CancelReason::PositionLimitExceeded);
  EXPECT_EQ(gone[0].leavesQty, qty(13 - 3.9));
}

// An auction prints the account against itself like a sweep does.
TYPED_TEST(PositionLimitSweep, AnAuctionDoesNotCutItEither)
{
  Venue<TypeParam> v(MatchPolicy::PriceTimeFifo);
  v.cap(OWN, 5);
  v.position(OWN, 4.9999);
  v.eng.beginPreOpen();
  v.eng.submit(limit(1, Side::SELL, 100, 4, OWN));
  v.eng.submit(limit(2, Side::BUY, 100, 4, OWN));
  v.eng.openContinuous();

  const auto trades = v.template all<Trade>();
  ASSERT_EQ(trades.size(), 1U);
  EXPECT_EQ(trades[0].quantity, qty(4));
}

// A hold moves no position, so the limit would cut every hold to the same
// sliver. The maker is asked twice: for what fits now and for the rest.
TYPED_TEST(PositionLimitSweep, AMakerIsNotAskedForTheRoomLeftOverAndOver)
{
  Venue<TypeParam> v(MatchPolicy::PriceTimeFifo);
  v.cap(OWN, 5);
  v.position(OWN, 4.9999);
  NewOrder maker = limit(1, Side::SELL, 100, 4, 2);
  maker.lastLook = true;
  v.eng.submit(maker);
  v.eng.submit(limit(2, Side::BUY, 100, 4, OWN));

  const auto holds = v.template all<FillHeld>();
  ASSERT_EQ(holds.size(), 2U);
  EXPECT_EQ(holds[0].qty, qty(0.0001));
  EXPECT_EQ(holds[1].qty, qty(3.9999));

  // The one that fits trades. By then the other does not, and is refused.
  for (const FillHeld& h : holds)
  {
    v.eng.submit(InboundCommand{LastLookDecision{h.heldId, SYM, /*accept=*/true, {}, 2}}, 1);
  }
  EXPECT_EQ(v.held(OWN), qty(5));
  EXPECT_EQ(v.held(2), qty(-0.0001));
  EXPECT_EQ(v.template all<FillRejected>().size(), 1U);
}

// Random levels, limits and aggressors. Whatever trades, no account ends past
// its limit, no reduce-only order opens a position, a fill-or-kill is all or
// nothing, and the number of prints does not depend on how fine the room is.
TYPED_TEST(PositionLimitSweep, NoAccountIsTakenPastItsLimit)
{
  for (const MatchPolicy policy : kPolicies)
  {
    int reachedLimit = 0;
    int filledWhole = 0;
    for (uint64_t seed = 1; seed <= 400; ++seed)
    {
      SCOPED_TRACE(::testing::Message() << name(policy) << " seed " << seed);
      std::mt19937_64 rng(seed);
      const auto pick = [&](int64_t lo, int64_t hi)
      { return static_cast<int64_t>(rng() % static_cast<uint64_t>(hi - lo + 1)) + lo; };
      Venue<TypeParam> v(policy);
      std::map<uint64_t, int64_t> cap;
      std::map<OrderId, bool> closes;
      for (uint64_t a = 1; a <= 4; ++a)
      {
        if (const int64_t start = pick(-6, 6); start != 0)
        {
          v.position(a, static_cast<double>(start));
        }
      }
      for (uint64_t a = 1; a <= 4; ++a)
      {
        if (pick(0, 2) > 0)
        {
          const int64_t now = std::abs(v.held(a).raw());
          cap[a] = now + (pick(0, 1) ? pick(1, 50) : qty(static_cast<double>(pick(1, 8))).raw());
          v.cap(a, Quantity::fromRaw(cap[a]).toDouble());
          cap[a] = qty(Quantity::fromRaw(cap[a]).toDouble()).raw();
        }
      }
      const Side side = pick(0, 1) ? Side::BUY : Side::SELL;
      const Side resting = side == Side::BUY ? Side::SELL : Side::BUY;
      const double step = side == Side::BUY ? 0.01 : -0.01;
      const int64_t makers = pick(1, 12);
      for (int64_t i = 1; i <= makers; ++i)
      {
        NewOrder o = limit(static_cast<OrderId>(i), resting, 100 + step * static_cast<double>(pick(0, 1)),
                           static_cast<double>(pick(1, 9)), static_cast<uint64_t>(pick(1, 4)));
        o.reduceOnly = pick(0, 3) == 0;
        closes[o.id] = o.reduceOnly;
        v.eng.submit(o);
      }
      std::map<uint64_t, int64_t> pos;
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        pos[a] = v.held(a).raw();
      }
      v.ev.clear();
      NewOrder taker = limit(99, side, 100 + step, static_cast<double>(pick(1, 40)),
                             static_cast<uint64_t>(pick(1, 4)));
      taker.reduceOnly = pick(0, 5) == 0;
      taker.tif = pick(0, 2) == 0 ? TimeInForce::FOK : TimeInForce::IOC;
      closes[99] = taker.reduceOnly;
      v.eng.submit(taker);

      const auto trades = v.template all<Trade>();
      EXPECT_LE(trades.size(), static_cast<size_t>(4 * makers));
      Quantity traded{};
      for (const Trade& t : trades)
      {
        ASSERT_FALSE(t.quantity.isZero());
        traded += t.quantity;
        const int64_t signedQty = side == Side::BUY ? t.quantity.raw() : -t.quantity.raw();
        if (t.makerAccount == t.takerAccount)
        {
          continue;
        }
        for (const auto& [id, account, delta] :
             {std::tuple{t.takerId, t.takerAccount, signedQty}, std::tuple{t.makerId, t.makerAccount, -signedQty}})
        {
          const int64_t before = pos[account];
          pos[account] += delta;
          if (closes[id])
          {
            EXPECT_LE(std::abs(pos[account]), std::abs(before)) << "order " << id;
            EXPECT_GE(static_cast<double>(pos[account]) * static_cast<double>(before), 0.0)
                << "order " << id;
          }
          if (cap.contains(account))
          {
            EXPECT_LE(std::abs(pos[account]), cap[account]) << "account " << account;
            reachedLimit += std::abs(pos[account]) == cap[account];
          }
        }
      }
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        EXPECT_EQ(v.held(a).raw(), pos[a]) << "account " << a;
      }
      const auto shrunk = v.template all<OrderExecuted>();
      if (taker.tif == TimeInForce::FOK && !traded.isZero())
      {
        // A reduce-only order is trimmed to the position before it sweeps.
        const auto last = std::find_if(shrunk.rbegin(), shrunk.rend(), [](const OrderExecuted& x)
                                       { return x.id == 99; });
        ASSERT_NE(last, shrunk.rend());
        EXPECT_TRUE(last->complete);
        ++filledWhole;
      }
      if (::testing::Test::HasFailure())
      {
        return;
      }
    }
    // The case is about sweeps that a limit stops and fill-or-kills that fill.
    EXPECT_GT(reachedLimit, 40) << name(policy);
    EXPECT_GT(filledWhole, 20) << name(policy);
  }
}
