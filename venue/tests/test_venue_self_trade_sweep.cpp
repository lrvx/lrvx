/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A sweep that meets an order of its own firm: what a fill-or-kill may count
 * on, and who is told when a self-trade decrement trims a resting order.
 * Every case runs on both matching books.
 */
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <random>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr uint64_t OWN = 7;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(50.0);
  c.maxPrice = px(150.0);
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

template <class Book>
struct Venue
{
  std::vector<OutboundEvent> ev;
  MatchingEngine<Book> eng;

  explicit Venue(MatchPolicy policy = MatchPolicy::PriceTimeFifo)
      : eng(cfg(), [this](const OutboundEvent& e)
            { ev.push_back(e); }, makeBook<Book>(), policy)
  {
  }

  Quantity traded(OrderId id) const
  {
    Quantity q{};
    for (const auto& e : ev)
    {
      if (const auto* t = std::get_if<Trade>(&e); t && (t->makerId == id || t->takerId == id))
      {
        q += t->quantity;
      }
    }
    return q;
  }

  template <class T>
  std::vector<T> about(OrderId id) const
  {
    std::vector<T> out;
    for (const auto& e : ev)
    {
      if (const auto* x = std::get_if<T>(&e); x && x->id == id)
      {
        out.push_back(*x);
      }
    }
    return out;
  }

  // Everything that rests, in queue order.
  std::vector<std::vector<int64_t>> resting() const
  {
    std::vector<std::vector<int64_t>> out;
    eng.book().forEachOrder(
        [&](const RestingOrder& o)
        {
          out.push_back({static_cast<int64_t>(o.id), o.price.raw(), o.leaves.raw(),
                         o.hidden.raw(), o.cumQty.raw()});
        });
    return out;
  }
};

constexpr STPMode kModes[] = {STPMode::CancelOldest, STPMode::CancelNewest, STPMode::CancelBoth,
                              STPMode::Decrement};
constexpr MatchPolicy kPolicies[] = {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata};

}  // namespace

template <class Book>
class SelfTradeSweep : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(SelfTradeSweep, Books);

// The mode decides whether depth behind the firm's own order can be reached:
// CancelOldest pulls that order and goes on, every other mode ends the sweep
// there.
TYPED_TEST(SelfTradeSweep, AFillOrKillDoesNotCountDepthBehindItsOwnOrder)
{
  for (const STPMode mode : kModes)
  {
    Venue<TypeParam> v;
    v.eng.submit(limit(1, Side::SELL, 100, 5, 1));
    v.eng.submit(limit(2, Side::SELL, 100, 5, OWN));
    v.eng.submit(limit(3, Side::SELL, 101, 5, 1));
    const auto before = v.resting();

    NewOrder fok = limit(9, Side::BUY, 101, 10, OWN);
    fok.tif = TimeInForce::FOK;
    fok.stp = mode;
    v.eng.submit(fok);

    if (mode == STPMode::CancelOldest)
    {
      EXPECT_EQ(v.traded(9), qty(10));
      continue;
    }
    EXPECT_EQ(v.traded(9), qty(0)) << "mode " << static_cast<int>(mode);
    EXPECT_EQ(v.resting(), before) << "mode " << static_cast<int>(mode);
    const auto rejected = v.template about<OrderRejected>(9);
    ASSERT_EQ(rejected.size(), 1U);
    EXPECT_EQ(rejected[0].reason, RejectReason::FillOrKillUnfulfillable);
  }
}

// Depth in front of its own order is real, and enough of it fills the order.
TYPED_TEST(SelfTradeSweep, AFillOrKillThatStopsShortOfItsOwnOrderFills)
{
  for (const STPMode mode : kModes)
  {
    Venue<TypeParam> v;
    v.eng.submit(limit(1, Side::SELL, 100, 5, 1));
    v.eng.submit(limit(2, Side::SELL, 100, 5, OWN));
    NewOrder fok = limit(9, Side::BUY, 101, 5, OWN);
    fok.tif = TimeInForce::FOK;
    fok.stp = mode;
    v.eng.submit(fok);
    EXPECT_EQ(v.traded(9), qty(5)) << "mode " << static_cast<int>(mode);
    EXPECT_NE(v.eng.book().find(2), nullptr) << "mode " << static_cast<int>(mode);
  }
}

// An iceberg ahead of the firm's own order shows its next peak only from the
// tail of the level, behind that order.
TYPED_TEST(SelfTradeSweep, AFillOrKillDoesNotCountTheReserveOfAnIcebergAheadOfItsOwnOrder)
{
  for (const double want : {2.0, 6.0})
  {
    Venue<TypeParam> v;
    NewOrder ice = limit(1, Side::SELL, 100, 10, 1);
    ice.visibleQuantity = qty(2);
    v.eng.submit(ice);
    v.eng.submit(limit(2, Side::SELL, 100, 5, OWN));
    NewOrder fok = limit(9, Side::BUY, 100, want, OWN);
    fok.tif = TimeInForce::FOK;
    fok.stp = STPMode::CancelNewest;
    v.eng.submit(fok);
    EXPECT_EQ(v.traded(9), want > 2.0 ? qty(0) : qty(2));
    EXPECT_NE(v.eng.book().find(2), nullptr);
  }
}

// The promise itself, against an immediate-or-cancel twin on the same book: a
// fill-or-kill trades its whole size exactly when the twin does, and otherwise
// trades nothing and leaves the book as it was.
TYPED_TEST(SelfTradeSweep, AFillOrKillFillsExactlyWhenAnImmediateOrderWould)
{
  std::mt19937 rng(20270101);
  auto pick = [&rng](int lo, int hi)
  { return lo + static_cast<int>(rng() % static_cast<unsigned>(hi - lo + 1)); };

  int filled = 0;
  int refused = 0;
  for (int round = 0; round < 3000; ++round)
  {
    std::vector<NewOrder> book;
    const int makers = pick(1, 6);
    for (int i = 0; i < makers; ++i)
    {
      const double size = pick(1, 6);
      const double price = 100 + pick(0, 2);
      const uint64_t account = pick(0, 3) == 0 ? OWN : static_cast<uint64_t>(pick(1, 3));
      NewOrder m = limit(static_cast<OrderId>(i + 1), Side::SELL, price, size, account);
      if (size > 2 && pick(0, 2) == 0)
      {
        m.visibleQuantity = qty(pick(1, 2));
      }
      book.push_back(m);
    }
    const double reach = 100 + pick(0, 2);
    const int wanted = pick(1, 14);
    NewOrder taker = limit(99, Side::BUY, reach, wanted, OWN);
    taker.stp = kModes[pick(0, 3)];
    const MatchPolicy policy = kPolicies[pick(0, 1)];

    auto play = [&](TimeInForce tif)
    {
      auto v = std::make_unique<Venue<TypeParam>>(policy);
      for (const NewOrder& m : book)
      {
        v->eng.submit(m);
      }
      return std::pair{std::move(v), tif};
    };
    auto [ioc, iocTif] = play(TimeInForce::IOC);
    auto [fok, fokTif] = play(TimeInForce::FOK);
    const auto before = fok->resting();
    taker.tif = iocTif;
    ioc->eng.submit(taker);
    taker.tif = fokTif;
    fok->eng.submit(taker);

    if (ioc->traded(99) == taker.quantity)
    {
      ++filled;
      EXPECT_EQ(fok->traded(99), taker.quantity) << "round " << round;
      EXPECT_EQ(fok->resting(), ioc->resting()) << "round " << round;
    }
    else
    {
      ++refused;
      EXPECT_EQ(fok->traded(99), qty(0)) << "round " << round;
      EXPECT_EQ(fok->resting(), before) << "round " << round;
    }
    if (::testing::Test::HasFailure())
    {
      return;
    }
  }
  EXPECT_GT(filled, 300);
  EXPECT_GT(refused, 300);
}

// The aggressor is the smaller side: nothing trades, and the resting order is
// smaller than its owner last heard. The report says so, and the place in the
// queue is kept.
TYPED_TEST(SelfTradeSweep, ADecrementedRestingOrderIsReported)
{
  for (const MatchPolicy policy : kPolicies)
  {
    Venue<TypeParam> v(policy);
    NewOrder own = limit(1, Side::SELL, 100, 10, OWN);
    own.clientOrderId = 4001;
    v.eng.submit(own);
    v.eng.submit(limit(2, Side::SELL, 100, 1, 1));
    v.eng.submit(limit(3, Side::BUY, 100, 2, 2));
    const Quantity cum = v.traded(1);
    ASSERT_GT(cum, qty(0));
    const Quantity rests = v.eng.book().find(1)->leaves;
    v.ev.clear();

    NewOrder taker = limit(9, Side::BUY, 100, 3, OWN);
    taker.stp = STPMode::Decrement;
    v.eng.submit(taker);

    EXPECT_EQ(v.traded(1), qty(0));
    const auto modified = v.template about<OrderModified>(1);
    ASSERT_EQ(modified.size(), 1U);
    EXPECT_EQ(modified[0].price, px(100));
    EXPECT_EQ(modified[0].leavesQty, rests - qty(3));
    EXPECT_TRUE(modified[0].priorityKept);
    EXPECT_EQ(modified[0].account, OWN);
    EXPECT_EQ(modified[0].clientOrderId, 4001U);
    EXPECT_EQ(modified[0].cumQty, cum);
    EXPECT_EQ(v.eng.book().find(1)->leaves, rests - qty(3));
  }
}

// An iceberg is trimmed out of its reserve first, so its shown size changes
// only once the reserve is gone. The report carries both sizes: what is left for
// the owner, what is shown for the public book.
TYPED_TEST(SelfTradeSweep, ADecrementedIcebergReportsTheSizeItShows)
{
  for (const auto& [trim, shown] : {std::pair{3.0, 4.0}, std::pair{8.0, 2.0}})
  {
    Venue<TypeParam> v;
    NewOrder ice = limit(1, Side::SELL, 100, 10, OWN);
    ice.visibleQuantity = qty(4);
    v.eng.submit(ice);
    v.ev.clear();
    NewOrder taker = limit(9, Side::BUY, 100, trim, OWN);
    taker.stp = STPMode::Decrement;
    v.eng.submit(taker);
    const auto modified = v.template about<OrderModified>(1);
    ASSERT_EQ(modified.size(), 1U);
    EXPECT_EQ(modified[0].leavesQty, qty(10 - trim));
    EXPECT_EQ(modified[0].displayLeaves, qty(shown));
    const RestingOrder* rests = v.eng.book().find(1);
    EXPECT_EQ(rests->leaves, qty(shown));
    EXPECT_EQ(rests->leaves + rests->hidden, qty(10 - trim));
  }
}

// The public book is built from reports alone, so a trim nobody reported would
// leave it showing depth the venue does not have.
TYPED_TEST(SelfTradeSweep, ThePublicBookFollowsADecrement)
{
  for (const bool auction : {false, true})
  {
    Venue<TypeParam> v;
    if (auction)
    {
      v.eng.beginPreOpen();
    }
    NewOrder own = limit(1, Side::SELL, 100, 10, OWN);
    v.eng.submit(own);
    NewOrder other = limit(2, Side::BUY, 100, 3, OWN);
    other.stp = STPMode::Decrement;
    v.eng.submit(other);
    if (auction)
    {
      v.eng.openContinuous();
    }

    auto md = std::make_unique<MarketDataPublisher<>>([](const MdMessage&) {}, px(0.01), SYM);
    for (const auto& e : v.ev)
    {
      md->onEvent(e, 0);
    }
    EXPECT_EQ(v.eng.book().find(1)->leaves, qty(7));
    EXPECT_EQ(md->book().askAtPrice(px(100)), qty(7)) << (auction ? "auction" : "continuous");
    EXPECT_EQ(md->book().bidAtPrice(px(100)), qty(0)) << (auction ? "auction" : "continuous");
  }
}

// The opening price is the one most of the book can trade at, so it is only as
// good as the depth it is worked out from: 10 of the iceberg are left at 100,
// and the 20 bid at 102 need the 15 at 101 as well.
TYPED_TEST(SelfTradeSweep, AnAuctionOpensOnWhatADecrementLeft)
{
  Venue<TypeParam> v;
  NewOrder ice = limit(1, Side::SELL, 100, 100, OWN);
  ice.visibleQuantity = qty(1);
  v.eng.submit(ice);
  NewOrder trim = limit(2, Side::BUY, 100, 90, OWN);
  trim.stp = STPMode::Decrement;
  v.eng.submit(trim);
  v.eng.beginPreOpen();
  v.eng.submit(limit(3, Side::BUY, 102, 20, 2));
  v.eng.submit(limit(4, Side::SELL, 101, 15, 3));
  v.eng.openContinuous();

  EXPECT_EQ(v.traded(1), qty(10));
  EXPECT_EQ(v.traded(3), qty(20));
  EXPECT_EQ(v.traded(4), qty(10));
  for (const auto& e : v.ev)
  {
    if (const auto* t = std::get_if<Trade>(&e))
    {
      EXPECT_EQ(t->price, px(101)) << "maker " << t->makerId;
    }
  }
}
