/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Pegged orders under a price band that moves.
 *
 * A pegged order never crosses the other side and never leaves the band. When
 * the band is narrowed past an order resting on the other side, no price does
 * both. Outside an auction such a peg is canceled and a new one is refused:
 * nothing is matched when a peg is repriced, so a peg put at the edge of the
 * band would leave the book crossed, and the snapshot of a crossed book does
 * not load. An auction allows a crossed book, and there the peg waits at the
 * edge. What stands in the way may itself be a peg that the same command moves:
 * then there is a price for both, unless the band has one price only: there the
 * pegs of one side stay.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/sequenced_shard.h"
#include "lrvx/book/ladder_book.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::tmpPath;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId BASE = 0;
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t ACCOUNTS = 8;
constexpr double LOWEST = 50;
constexpr double HIGHEST = 150;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
int64_t baseRaw(double v) { return static_cast<int64_t>(amountOf(qty(v))); }
int64_t quoteRaw(double v) { return static_cast<int64_t>(amountOf(Volume::fromDouble(v))); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(LOWEST);
  c.maxPrice = px(HIGHEST);
  return c;
}

SymbolConfig lastLookCfg()
{
  SymbolConfig c = cfg();
  c.lastLookWindowNs = DurationNs{1000};
  return c;
}

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    return LadderBook(LadderBook::Config{.basePriceRaw = px(LOWEST).raw(),
                                         .tickRaw = px(0.01).raw(),
                                         .numLevels = 10001,
                                         .maxOrders = 4096});
  }
  else
  {
    return Book{};
  }
}

Side other(Side s) { return s == Side::BUY ? Side::SELL : Side::BUY; }

// The tests are written for a pegged sell over a resting buy. A pegged buy
// under a resting sell is the same picture mirrored around 100.
struct Peg
{
  Side side;
  PegRef ref;

  Price at(double p) const
  {
    return side == Side::SELL ? px(p) : Price::fromRaw(2 * px(100).raw() - px(p).raw());
  }
  // The band whose edge on the side of the peg is at `edge`.
  SetBands band(double edge, double far = LOWEST) const
  {
    return side == Side::SELL ? SetBands{SYM, {}, at(far), at(edge)}
                              : SetBands{SYM, {}, at(edge), at(far)};
  }
  // The same edge and nothing on the other side.
  SetBands oneBound(double edge) const
  {
    return side == Side::SELL ? SetBands{SYM, {}, Price{}, at(edge)}
                              : SetBands{SYM, {}, at(edge), Price{}};
  }
  // Whether `x` is not past `edge` on the side of the peg.
  bool within(Price x, double edge) const
  {
    return side == Side::SELL ? x <= at(edge) : at(edge) <= x;
  }
  AssetId pays() const { return side == Side::SELL ? BASE : QUOTE; }
};

template <class Fn>
void forEachPeg(Fn&& fn)
{
  for (const Side side : {Side::SELL, Side::BUY})
  {
    for (const auto& [ref, name] : {std::pair{PegRef::Bid, "bid"}, std::pair{PegRef::Ask, "ask"},
                                    std::pair{PegRef::Mid, "mid"}})
    {
      SCOPED_TRACE(std::string(side == Side::SELL ? "sell" : "buy") + " pegged to the " + name);
      fn(Peg{side, ref});
    }
  }
}

// A peg that follows the best price of its own side.
template <class Fn>
void forEachSide(Fn&& fn)
{
  for (const Peg& p : {Peg{Side::SELL, PegRef::Ask}, Peg{Side::BUY, PegRef::Bid}})
  {
    SCOPED_TRACE(p.side == Side::SELL ? "pegged sell" : "pegged buy");
    fn(p);
  }
}

// A peg the edge of the band presses on and a peg of the other side with the same
// reference, either of them first by id.
template <class Fn>
void forEachPair(Fn&& fn)
{
  for (const Peg& p : {Peg{Side::SELL, PegRef::Ask}, Peg{Side::BUY, PegRef::Bid}})
  {
    for (const OrderId own : {OrderId{2}, OrderId{3}})
    {
      SCOPED_TRACE(::testing::Message() << "the pegged " << (p.side == Side::SELL ? "sell" : "buy")
                                        << " at the edge is order " << own);
      fn(p, own, 5 - own);
    }
  }
}

// What a peg of side `s` follows to stand at the best price of the buys when it
// is a sell, and of the sells when it is a buy.
PegRef oppositeOf(Side s) { return s == Side::SELL ? PegRef::Bid : PegRef::Ask; }

// Every order has an account and a client order id of its own.
NewOrder limit(OrderId id, Side s, Price p, double q)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = p;
  o.quantity = qty(q);
  o.accountId = id;
  o.clientOrderId = 1000 + id;
  return o;
}

// `away` moves the peg off its reference, away from the other side.
NewOrder pegged(OrderId id, const Peg& p, double q, double away = 0)
{
  NewOrder o = limit(id, p.side, Price{}, q);
  o.peg = p.ref;
  o.pegOffsetRaw = p.side == Side::SELL ? px(away).raw() : -px(away).raw();
  return o;
}

using Resting = std::tuple<OrderId, Side, int64_t, int64_t>;

template <class Book>
std::vector<Resting> ordersOf(const Book& book)
{
  std::vector<Resting> out;
  book.forEachOrder([&](const RestingOrder& o)
                    { out.emplace_back(o.id, o.side, o.price.raw(), (o.leaves + o.hidden).raw()); });
  return out;
}

// The orders at one price, the first in the queue first.
template <class Book>
std::vector<OrderId> queueAt(const Book& book, Price p)
{
  std::vector<OrderId> out;
  book.forEachOrder(
      [&](const RestingOrder& o)
      {
        if (o.price == p)
        {
          out.push_back(o.id);
        }
      });
  return out;
}

template <class Book>
bool crossed(const Book& book)
{
  const auto bid = book.bestBid();
  const auto ask = book.bestAsk();
  return bid && ask && !(*bid < *ask);
}

template <class Book>
struct Venue
{
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  MatchingEngine<Book> engine;
  int64_t now{0};

  explicit Venue(bool funded = true, const SymbolConfig& config = cfg())
      : engine(config, [this](const OutboundEvent& e)
               { events.push_back(e); }, makeBook<Book>())
  {
    engine.setLedger(&ledger, VENUE_ACCT);
    for (uint64_t a = 1; funded && a <= ACCOUNTS; ++a)
    {
      send(Deposit{a, BASE, {}, baseRaw(1000), SYM});
      send(Deposit{a, QUOTE, {}, quoteRaw(100000), SYM});
    }
  }
  Venue(const Venue&) = delete;

  void send(const InboundCommand& c)
  {
    events.clear();
    engine.submit(c, ++now);
  }
  void admin(AdminAction a) { send(AdminCmd{SYM, a, {}}); }

  // What the last command said about one order.
  template <class Event>
  std::vector<Event> said(OrderId id) const
  {
    std::vector<Event> out;
    for (const auto& e : events)
    {
      if (const auto* x = std::get_if<Event>(&e); x != nullptr && x->id == id)
      {
        out.push_back(*x);
      }
    }
    return out;
  }
  // The place of the first such report about the order in the last command.
  template <class Event>
  size_t placeOf(OrderId id) const
  {
    const auto at = std::find_if(events.begin(), events.end(),
                                 [id](const OutboundEvent& e)
                                 {
                                   const auto* x = std::get_if<Event>(&e);
                                   return x != nullptr && x->id == id;
                                 });
    return static_cast<size_t>(at - events.begin());
  }
  bool silentAbout(OrderId id) const
  {
    return said<OrderAccepted>(id).empty() && said<OrderRejected>(id).empty() &&
           said<OrderExecuted>(id).empty() && said<OrderCanceled>(id).empty() &&
           said<OrderModified>(id).empty() && said<CancelRejected>(id).empty();
  }
  std::vector<Trade> trades() const
  {
    std::vector<Trade> out;
    for (const auto& e : events)
    {
      if (const auto* t = std::get_if<Trade>(&e))
      {
        out.push_back(*t);
      }
    }
    return out;
  }

  std::optional<Price> restsAt(OrderId id) const
  {
    const RestingOrder* o = engine.book().find(id);
    return o == nullptr ? std::nullopt : std::optional<Price>{o->price};
  }
  int64_t available(uint64_t account, AssetId asset) const
  {
    return static_cast<int64_t>(ledger.available(account, asset));
  }
  int64_t reserved(uint64_t account, AssetId asset) const
  {
    return static_cast<int64_t>(ledger.reserved(account, asset));
  }

  // The last command canceled the peg for want of a price, and did nothing else to it.
  void expectCanceled(OrderId id, double open, double filled = 0) const
  {
    const auto gone = said<OrderCanceled>(id);
    ASSERT_EQ(gone.size(), 1u) << "order " << id << " has no price in the band and was not canceled";
    EXPECT_EQ(gone[0].reason, CancelReason::BookRefused);
    EXPECT_EQ(gone[0].account, id);
    EXPECT_EQ(gone[0].clientOrderId, 1000 + id);
    EXPECT_EQ(gone[0].leavesQty, qty(open));
    EXPECT_EQ(gone[0].cumQty, qty(filled));
    EXPECT_TRUE(said<OrderModified>(id).empty());
    EXPECT_FALSE(engine.book().contains(id));
    EXPECT_EQ(reserved(id, BASE), 0);
    EXPECT_EQ(reserved(id, QUOTE), 0);
  }

  // The same for a peg that never traded: the account has all of its funds again.
  void expectCanceledUnfilled(OrderId id, double open) const
  {
    SCOPED_TRACE(::testing::Message() << "canceled order " << id);
    expectCanceled(id, open);
    EXPECT_EQ(available(id, BASE), baseRaw(1000));
    EXPECT_EQ(available(id, QUOTE), quoteRaw(100000));
  }

  // The last command moved the peg, and reported the last price only.
  void expectMovedOnce(OrderId id, Price to) const
  {
    SCOPED_TRACE(::testing::Message() << "moved order " << id);
    const auto moved = said<OrderModified>(id);
    ASSERT_EQ(moved.size(), 1u);
    EXPECT_EQ(moved[0].price, to);
    EXPECT_TRUE(said<OrderCanceled>(id).empty());
    EXPECT_EQ(restsAt(id), to);
  }

  // A fill against the peg waits for the answer of its owner. Returns its id.
  uint64_t hold(OrderId taker, OrderId maker, Side s, Price p, double q)
  {
    NewOrder o = limit(taker, s, p, q);
    o.tif = TimeInForce::IOC;
    send(o);
    for (const auto& e : events)
    {
      if (const auto* h = std::get_if<FillHeld>(&e); h != nullptr && h->makerId == maker)
      {
        return h->heldId;
      }
    }
    return 0;
  }

  // Whatever the last command reported moved rests where its last report says.
  void expectMovesCameTrue() const
  {
    std::map<OrderId, Price> last;
    for (const auto& e : events)
    {
      if (const auto* m = std::get_if<OrderModified>(&e))
      {
        last[m->id] = m->price;
      }
    }
    for (const auto& [id, price] : last)
    {
      EXPECT_EQ(restsAt(id), price) << "the last report of order " << id;
    }
  }

  // A plain order at 115, a peg at its price and, two behind them, a peg of the
  // other side, in a band that ends at 120.
  void quoteBothSides(const Peg& p, OrderId own, OrderId across, double q, double visible = 0)
  {
    send(p.band(120, 80));
    send(limit(1, p.side, p.at(115), 10));
    for (NewOrder o : {pegged(own, p, q), pegged(across, {other(p.side), p.ref}, q, 2)})
    {
      o.visibleQuantity = qty(visible);
      send(o);
    }
    EXPECT_EQ(restsAt(own), p.at(115));
    EXPECT_EQ(restsAt(across), p.at(113));
  }

  void expectSnapshotLoads() const
  {
    const std::string path = tmpPath("venue_peg_band", ".snap");
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      engine.writeSnapshot(out);
      out.flush();
    }
    const auto records = Journal::loadTimed(path);
    std::remove(path.c_str());
    ASSERT_FALSE(records.empty());
    Venue fresh(false);
    for (const auto& [ts, c] : records)
    {
      ASSERT_TRUE(fresh.engine.applySnapshotRecord(c, ts)) << "record type " << c.index();
    }
    EXPECT_EQ(fresh.engine.stateHash(), engine.stateHash());
    EXPECT_EQ(ordersOf(fresh.engine.book()), ordersOf(engine.book()));
  }
};

template <class Book>
class VenuePegBand : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenuePegBand, Books);

}  // namespace

// ---- no price left ---------------------------------------------------------

TYPED_TEST(VenuePegBand, PegWithNoPriceIsCanceledAndItsFundsReturn)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(limit(3, p.side, p.at(110), 10));
    const int64_t before = v.available(2, p.pays());
    v.send(pegged(2, p, 4));
    ASSERT_EQ(v.template said<OrderAccepted>(2).size(), 1u);
    ASSERT_LT(v.available(2, p.pays()), before);

    v.send(p.band(101));
    v.expectCanceled(2, 4);
    EXPECT_TRUE(v.trades().empty());
    EXPECT_EQ(v.available(2, p.pays()), before);
    EXPECT_EQ(v.restsAt(1), p.at(108));
    EXPECT_EQ(v.restsAt(3), p.at(110)); });
}

TYPED_TEST(VenuePegBand, CancelReportsTheHiddenRemainderAndTheFills)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    NewOrder iceberg = pegged(2, p, 10);
    iceberg.visibleQuantity = qty(3);
    v.send(iceberg);
    ASSERT_EQ(v.restsAt(2), p.at(108.01));
    v.send(limit(3, other(p.side), p.at(108.01), 4));
    ASSERT_EQ(v.template said<OrderExecuted>(3).size(), 2u);

    v.send(p.band(101));
    v.expectCanceled(2, 6, 4);
    EXPECT_EQ(v.available(2, p.pays()),
              p.side == Side::SELL ? baseRaw(1000 - 4) : quoteRaw(100000 - 4 * 91.99)); });
}

// The id is free again, so whatever outlived the order would act on the next
// one that takes it.
TYPED_TEST(VenuePegBand, CanceledPegLeavesNothingBehind)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    NewOrder peg = pegged(2, p, 4);
    peg.tif = TimeInForce::GTD;
    peg.expiryNs = SeqNanos::fromRaw(1000);
    v.send(peg);
    v.send(p.band(101));

    v.send(p.band(100));
    EXPECT_TRUE(v.silentAbout(2)) << "after a second narrowing";
    v.send(p.band(150));
    EXPECT_TRUE(v.silentAbout(2)) << "after the band was widened";

    NewOrder next = limit(2, other(p.side), p.at(90), 1);
    next.clientOrderId = 5000;
    v.send(next);
    EXPECT_EQ(v.template said<OrderAccepted>(2).size(), 1u) << "the id is still taken";
    v.send(p.band(120));
    EXPECT_TRUE(v.silentAbout(2)) << "the next order was repriced as a peg";
    v.now = 2000;
    v.send(TimeTick{SYM});
    EXPECT_TRUE(v.silentAbout(2)) << "the next order expired at the time of the peg";
    EXPECT_EQ(v.restsAt(2), p.at(90)); });
}

TYPED_TEST(VenuePegBand, SnapshotTakenAfterTheNarrowingLoads)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(pegged(2, p, 4));
    ASSERT_NO_FATAL_FAILURE(v.expectSnapshotLoads()) << "before the narrowing";

    v.send(p.band(101));
    EXPECT_FALSE(crossed(v.engine.book()));
    v.expectSnapshotLoads(); });
}

// A halt is not an auction: nothing uncrosses the book when it ends.
TYPED_TEST(VenuePegBand, HaltedVenueCancelsThePegToo)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(pegged(2, p, 4));
    v.admin(AdminAction::Halt);
    ASSERT_EQ(v.engine.tradingStatus(), TradingStatus::Halted);
    ASSERT_TRUE(v.engine.book().contains(2));

    v.send(p.band(101));
    v.expectCanceled(2, 4);
    EXPECT_FALSE(crossed(v.engine.book())); });
}

// The pause ends by itself, with no auction to uncross the book.
TYPED_TEST(VenuePegBand, VolatilityPauseCancelsThePegToo)
{
  forEachPeg([](const Peg& p)
             {
    SymbolConfig config = cfg();
    config.luldBps = 500;
    config.luldHaltNs = DurationNs{1000};
    Venue<TypeParam> v(true, config);
    v.send(limit(3, p.side, p.at(100), 1));
    v.send(limit(4, other(p.side), p.at(100), 1));
    ASSERT_EQ(v.trades().size(), 1u);
    v.send(limit(1, other(p.side), p.at(104), 10));
    v.send(pegged(2, p, 4));
    v.send(limit(5, p.side, p.at(90), 1));
    ASSERT_EQ(v.engine.tradingStatus(), TradingStatus::LuldPause);
    ASSERT_EQ(v.restsAt(1), p.at(104));
    ASSERT_TRUE(v.engine.book().contains(2));

    v.send(p.band(101));
    ASSERT_EQ(v.engine.tradingStatus(), TradingStatus::LuldPause);
    v.expectCanceled(2, 4);
    EXPECT_FALSE(crossed(v.engine.book())); });
}

TYPED_TEST(VenuePegBand, ClosedSessionCancelsThePegToo)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(pegged(2, p, 4));
    v.admin(AdminAction::CloseSession);
    ASSERT_EQ(v.engine.tradingStatus(), TradingStatus::Closed);
    ASSERT_TRUE(v.engine.book().contains(2));

    v.send(p.band(101));
    v.expectCanceled(2, 4);
    EXPECT_FALSE(crossed(v.engine.book())); });
}

TYPED_TEST(VenuePegBand, NewPegWithNoPriceIsRefused)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(p.band(101));
    const int64_t before = v.available(2, p.pays());

    v.send(pegged(2, p, 4));
    const auto refused = v.template said<OrderRejected>(2);
    EXPECT_TRUE(v.trades().empty()) << "the peg traded on its way in";
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0].reason, RejectReason::InvalidPrice);
    EXPECT_EQ(refused[0].account, 2u);
    EXPECT_EQ(refused[0].clientOrderId, 1002u);
    EXPECT_TRUE(v.template said<OrderAccepted>(2).empty());
    EXPECT_FALSE(v.engine.book().contains(2));
    EXPECT_EQ(v.available(2, p.pays()), before);
    EXPECT_EQ(v.reserved(2, p.pays()), 0);

    v.send(p.band(150));
    EXPECT_TRUE(v.silentAbout(2)) << "a refused peg came back with the band"; });
}

// The price field of a pegged order is not the price it is placed at.
TYPED_TEST(VenuePegBand, NewPegWithNoPriceIsRefusedWhateverPriceItCarries)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(p.band(101));
    const int64_t before = v.available(2, p.pays());

    NewOrder peg = pegged(2, p, 4);
    peg.price = p.at(100);
    v.send(peg);
    const auto refused = v.template said<OrderRejected>(2);
    EXPECT_TRUE(v.trades().empty()) << "the peg traded on its way in";
    EXPECT_FALSE(v.engine.book().contains(2));
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0].reason, RejectReason::InvalidPrice);
    EXPECT_TRUE(v.template said<OrderAccepted>(2).empty());
    EXPECT_EQ(v.available(2, p.pays()), before);
    EXPECT_EQ(v.reserved(2, p.pays()), 0); });
}

TYPED_TEST(VenuePegBand, EveryPegWithNoPriceIsCanceledAndTheOtherSideStays)
{
  for (const Side side : {Side::SELL, Side::BUY})
  {
    SCOPED_TRACE(side == Side::SELL ? "pegged sells" : "pegged buys");
    const Peg toBid{side, PegRef::Bid};
    const Peg across{other(side), side == Side::SELL ? PegRef::Bid : PegRef::Ask};
    Venue<TypeParam> v;
    v.send(limit(1, across.side, toBid.at(108), 10));
    v.send(pegged(2, toBid, 1));
    v.send(pegged(3, Peg{side, PegRef::Ask}, 2));
    v.send(pegged(4, across, 5));
    v.send(pegged(5, Peg{side, PegRef::Mid}, 3));
    ASSERT_EQ(v.restsAt(4), toBid.at(108));

    v.send(toBid.band(101));
    v.expectCanceled(2, 1);
    v.expectCanceled(3, 2);
    v.expectCanceled(5, 3);
    EXPECT_TRUE(v.template said<OrderCanceled>(4).empty());
    EXPECT_EQ(v.restsAt(4), toBid.at(101));
    EXPECT_FALSE(crossed(v.engine.book()));
    v.expectSnapshotLoads();
  }
}

// ---- pegs of both sides ----------------------------------------------------

TYPED_TEST(VenuePegBand, PegsOfBothSidesGetAPriceInOneCommand)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);

    v.send(p.band(110, 80));
    EXPECT_EQ(v.template said<OrderModified>(own).size(), 1u);
    EXPECT_TRUE(own > across || v.template said<OrderModified>(across).size() == 1);
    EXPECT_FALSE(v.template said<OrderModified>(across).empty());
    v.expectMovesCameTrue();
    EXPECT_TRUE(v.template said<OrderCanceled>(own).empty());
    EXPECT_TRUE(v.template said<OrderCanceled>(across).empty());
    EXPECT_TRUE(v.silentAbout(1));
    EXPECT_TRUE(v.trades().empty());
    for (const char* when : {"after the narrowing", "after a tick"})
    {
      SCOPED_TRACE(when);
      EXPECT_EQ(v.restsAt(1), p.at(115));
      EXPECT_EQ(v.restsAt(own), p.at(110));
      EXPECT_EQ(v.restsAt(across), p.at(108));
      EXPECT_FALSE(crossed(v.engine.book()));
      v.expectSnapshotLoads();
      v.send(TimeTick{SYM});
      EXPECT_TRUE(v.silentAbout(own));
      EXPECT_TRUE(v.silentAbout(across));
    } });
}

// Whoever follows the reports never sees the two sides cross on the way.
TYPED_TEST(VenuePegBand, ReportsOfMovedPegsNeverCross)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    std::map<OrderId, Price> at{{own, p.at(115)}, {across, p.at(113)}};
    v.send(p.band(110, 80));
    for (const auto& e : v.events)
    {
      if (const auto* m = std::get_if<OrderModified>(&e))
      {
        at[m->id] = m->price;
        const Price bid = at[p.side == Side::BUY ? own : across];
        const Price ask = at[p.side == Side::BUY ? across : own];
        EXPECT_LT(bid, ask) << "after order " << m->id << " was reported at "
                            << m->price.toDouble();
      }
    } });
}

TYPED_TEST(VenuePegBand, SeveralPegsOfBothSidesAllKeepAPrice)
{
  for (const Peg& p : {Peg{Side::SELL, PegRef::Ask}, Peg{Side::BUY, PegRef::Bid}})
  {
    const Peg across{other(p.side), p.ref};
    std::array<OrderId, 4> ids{2, 3, 4, 5};
    do
    {
      SCOPED_TRACE(::testing::Message() << (p.side == Side::SELL ? "sells " : "buys ") << ids[0]
                                        << " and " << ids[1] << ", across " << ids[2] << " and "
                                        << ids[3]);
      Venue<TypeParam> v;
      v.send(limit(1, p.side, p.at(115), 10));
      v.send(pegged(ids[0], p, 1));
      v.send(pegged(ids[1], p, 1, 1));
      v.send(pegged(ids[2], across, 1, 1));
      v.send(pegged(ids[3], across, 1, 2));

      v.send(p.band(110));
      for (const OrderId id : ids)
      {
        ASSERT_TRUE(v.restsAt(id).has_value()) << "order " << id;
        EXPECT_TRUE(p.within(*v.restsAt(id), 110)) << "order " << id;
      }
      v.expectMovesCameTrue();
      EXPECT_TRUE(v.trades().empty());
      EXPECT_FALSE(crossed(v.engine.book()));
    } while (std::next_permutation(ids.begin(), ids.end()));
  }
}

TYPED_TEST(VenuePegBand, OrderThatExpiresWithTheNarrowingBoundsNoPeg)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    const Side behind = other(p.side);
    Venue<TypeParam> v;
    v.send(limit(1, behind, p.at(95), 10));
    NewOrder expiring = limit(4, behind, p.at(108), 10);
    expiring.tif = TimeInForce::GTD;
    expiring.expiryNs = SeqNanos::fromRaw(1000);
    v.send(expiring);
    v.send(limit(5, p.side, p.at(112), 10));
    v.send(pegged(own, p, 4, -1));
    v.send(pegged(across, {behind, behind == Side::BUY ? PegRef::Bid : PegRef::Ask}, 4));
    ASSERT_EQ(v.restsAt(own), p.at(111));
    ASSERT_EQ(v.restsAt(across), p.at(108));

    v.now = 2000;
    v.send(p.band(104));
    EXPECT_EQ(v.restsAt(own), p.at(104));
    EXPECT_EQ(v.restsAt(across), p.at(95));
    EXPECT_EQ(v.restsAt(1), p.at(95));
    EXPECT_EQ(v.restsAt(5), p.at(112));
    const auto gone = v.template said<OrderCanceled>(4);
    ASSERT_EQ(gone.size(), 1u);
    EXPECT_EQ(gone[0].reason, CancelReason::Expired);
    v.expectMovesCameTrue();
    EXPECT_TRUE(v.trades().empty());
    EXPECT_FALSE(crossed(v.engine.book()));
    v.expectSnapshotLoads(); });
}

TYPED_TEST(VenuePegBand, PlainOrderAtTheEdgeCancelsPegsWhereverItsOwnSidePegsStand)
{
  for (const double quote : {110.0, 113.0})
  {
    for (const OrderId across : {OrderId{2}, OrderId{3}, OrderId{4}})
    {
      forEachPeg([&](const Peg& p)
                 {
        SCOPED_TRACE(::testing::Message() << "a plain order at " << quote
                                          << ", the peg of its side is order " << across);
        const Side behind = other(p.side);
        const OrderId one = across == 2 ? 3 : 2;
        const OrderId two = across == 4 ? 3 : 4;
        Venue<TypeParam> v;
        v.send(limit(1, behind, p.at(quote), 10));
        v.send(pegged(one, p, 1));
        v.send(pegged(two, p, 2));
        v.send(pegged(across, {behind, behind == Side::BUY ? PegRef::Bid : PegRef::Ask}, 3));
        ASSERT_EQ(v.restsAt(across), p.at(quote));

        v.send(p.band(110));
        v.expectCanceled(one, 1);
        v.expectCanceled(two, 2);
        EXPECT_EQ(v.restsAt(across), p.at(110));
        v.expectMovesCameTrue();
        EXPECT_FALSE(crossed(v.engine.book()));
        v.expectSnapshotLoads(); });
    }
  }
}

TYPED_TEST(VenuePegBand, MovedPegsReserveTheirNewPriceAndKeepTheirHiddenPart)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 10, 3);
    v.send(p.band(110, 80));
    for (const OrderId id : {own, across})
    {
      const RestingOrder* o = v.engine.book().find(id);
      ASSERT_NE(o, nullptr);
      EXPECT_EQ(o->leaves, qty(3));
      EXPECT_EQ(o->hidden, qty(7));
      const double price = p.at(id == own ? 110 : 108).toDouble();
      EXPECT_EQ(v.reserved(id, BASE), o->side == Side::SELL ? baseRaw(10) : 0);
      EXPECT_EQ(v.reserved(id, QUOTE), o->side == Side::BUY ? quoteRaw(10 * price) : 0);
    }
    for (const OrderId id : {own, across})
    {
      v.send(CancelOrder{id, SYM, {}, id});
      EXPECT_EQ(v.available(id, BASE), baseRaw(1000));
      EXPECT_EQ(v.available(id, QUOTE), quoteRaw(100000));
    } });
}

// The account owns what the order needs at the price it moves to, and no more.
TYPED_TEST(VenuePegBand, MovedPegNeedsNoFundsOnTopOfItsReserve)
{
  forEachSide([](const Peg& p)
              {
    const int64_t funds = p.side == Side::SELL ? baseRaw(4) : quoteRaw(4 * 91);
    Venue<TypeParam> v(false);
    for (const uint64_t account : {1, 2, 3})
    {
      v.send(Deposit{account, p.pays(), {}, funds, SYM});
    }
    v.send(limit(1, p.side, p.at(110), 1));
    v.send(pegged(2, p, 4));
    ASSERT_EQ(v.restsAt(2), p.at(110));

    v.send(limit(3, p.side, p.at(109), 1));
    EXPECT_TRUE(v.template said<OrderCanceled>(2).empty());
    EXPECT_EQ(v.restsAt(2), p.at(109));
    EXPECT_EQ(v.reserved(2, p.pays()), funds);
    EXPECT_EQ(v.available(2, p.pays()), 0); });
}

TYPED_TEST(VenuePegBand, ReportOfAMovedPegCarriesItsFills)
{
  forEachSide([](const Peg& p)
              {
    Venue<TypeParam> v;
    v.send(limit(1, p.side, p.at(110), 1));
    v.send(pegged(2, p, 10));
    v.send(limit(3, other(p.side), p.at(110), 5));
    ASSERT_EQ(v.trades().size(), 2u);

    v.send(limit(4, p.side, p.at(109), 1));
    const auto moved = v.template said<OrderModified>(2);
    ASSERT_EQ(moved.size(), 1u);
    EXPECT_EQ(moved[0].price, p.at(109));
    EXPECT_EQ(moved[0].cumQty, qty(4));
    EXPECT_EQ(moved[0].leavesQty, qty(6)); });
}

// Orders 5 and 4 wait at the far edge, in this order, while 2 and 3 move.
TYPED_TEST(VenuePegBand, PegsWhoseTargetStaysKeepTheirPlaceInTheQueue)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    v.send(pegged(5, {other(p.side), p.ref}, 1, 40));
    v.send(pegged(4, {other(p.side), p.ref}, 1, 40));
    for (const double edge : {118, 110, 112})
    {
      v.send(p.band(edge, 80));
      EXPECT_EQ(v.silentAbout(own), edge == 118);
      EXPECT_TRUE(v.silentAbout(4) && v.silentAbout(5)) << "a band that ends at " << edge;
    }
    ASSERT_EQ(v.restsAt(4), p.at(80));
    ASSERT_EQ(v.restsAt(5), p.at(80));

    v.send(limit(6, p.side, p.at(80), 5));
    EXPECT_EQ(v.template said<OrderExecuted>(5).size(), 1u);
    EXPECT_TRUE(v.template said<OrderExecuted>(4).empty()) << "the later order traded first"; });
}

TYPED_TEST(VenuePegBand, RiskOwnerIsAskedAboutTheWholePegAtItsNewPrice)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 10, 3);
    std::map<OrderId, CreditRequest> asked;  // the last one about each order
    v.engine.setCreditCheck([&asked](const CreditRequest& r)
                            {
      asked[r.order] = r;
      return CreditDecision{}; });

    v.send(p.band(110, 80));
    ASSERT_EQ(asked.size(), 2u);
    EXPECT_EQ(asked[own].price, p.at(110));
    EXPECT_EQ(asked[across].price, p.at(108));
    for (const auto& [id, r] : asked)
    {
      EXPECT_EQ(r.account, id);
      EXPECT_EQ(r.side, id == own ? p.side : other(p.side));
      EXPECT_EQ(r.type, OrderType::LIMIT);
      EXPECT_EQ(r.quantity, qty(10)) << "order " << id;
    } });
}

TYPED_TEST(VenuePegBand, RepriceTheRiskOwnerRefusesEndsThePeg)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    for (const OrderId refused : {own, across})
    {
      SCOPED_TRACE(refused == own ? "refused at the edge" : "refused behind it");
      Venue<TypeParam> v;
      v.quoteBothSides(p, own, across, 10, 3);
      v.engine.setCreditCheck([refused](const CreditRequest& r)
                              { return CreditDecision{r.order != refused}; });

      v.send(p.band(110, 80));
      const auto gone = v.template said<OrderCanceled>(refused);
      ASSERT_EQ(gone.size(), 1u);
      EXPECT_EQ(gone[0].reason, CancelReason::UserRequested);
      EXPECT_EQ(gone[0].leavesQty, qty(10));
      EXPECT_EQ(v.available(refused, BASE), baseRaw(1000));
      EXPECT_EQ(v.available(refused, QUOTE), quoteRaw(100000));

      const auto left = v.restsAt(refused == own ? across : own);
      ASSERT_TRUE(left.has_value());
      EXPECT_TRUE(p.within(*left, 110));
      v.expectMovesCameTrue();
      EXPECT_FALSE(crossed(v.engine.book()));
    } });
}

TYPED_TEST(VenuePegBand, PegIsReportedOnceThoughAnotherOneWasDropped)
{
  forEachSide([](const Peg& p)
              {
    Venue<TypeParam> v;
    v.send(p.band(120, 80));
    v.send(limit(1, p.side, p.at(115), 10));
    v.send(pegged(2, p, 1));
    v.send(pegged(4, p, 1));
    v.send(pegged(5, {other(p.side), p.ref}, 1, 2));
    v.engine.setCreditCheck([](const CreditRequest& r) { return CreditDecision{r.order != 2}; });

    v.send(p.band(110, 80));
    ASSERT_EQ(v.template said<OrderCanceled>(2).size(), 1u);
    const auto moved = v.template said<OrderModified>(4);
    ASSERT_EQ(moved.size(), 1u);
    EXPECT_EQ(moved[0].price, p.at(110));
    EXPECT_EQ(v.restsAt(5), p.at(108)); });
}

TYPED_TEST(VenuePegBand, DroppedPegLetsTheOthersSettleInTheSameCommand)
{
  forEachSide([](const Peg& p)
              {
    Venue<TypeParam> v;
    v.send(p.band(120, 80));
    v.send(limit(1, p.side, p.at(115), 10));
    v.send(pegged(2, {other(p.side), p.ref}, 1, 2));
    v.send(pegged(3, p, 1));
    v.send(pegged(4, p, 1, -8));
    v.engine.setCreditCheck([](const CreditRequest& r) { return CreditDecision{r.order != 3}; });

    v.send(p.band(108, 80));
    ASSERT_EQ(v.template said<OrderCanceled>(3).size(), 1u);
    EXPECT_EQ(v.restsAt(2), p.at(105));
    v.send(TimeTick{SYM});
    EXPECT_TRUE(v.silentAbout(2));
    EXPECT_TRUE(v.silentAbout(4)); });
}

// ---- an order that stays in the way ----------------------------------------

// Orders 4 and 5 are plain, the peg between them in the queue has nowhere to go.
TYPED_TEST(VenuePegBand, PegBetweenPlainOrdersKeepsItsPlaceWhenTheOtherSideIsCanceled)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    for (const PegRef ref : {PegRef::Bid, PegRef::Ask, PegRef::Mid})
    {
      for (const bool oneBound : {false, true})
      {
        SCOPED_TRACE(::testing::Message() << "reference " << static_cast<int>(ref)
                                          << (oneBound ? ", a band with one bound" : ""));
        Venue<TypeParam> v;
        v.send(limit(4, other(p.side), p.at(101), 1));
        v.send(pegged(own, {p.side, ref}, 2, 6));
        v.send(pegged(across, {other(p.side), oppositeOf(p.side)}, 1));
        v.send(limit(5, other(p.side), p.at(101), 1));
        ASSERT_EQ(v.restsAt(own), p.at(107));
        ASSERT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{4, across, 5}));

        v.send(oneBound ? p.oneBound(101) : p.band(101));
        v.expectCanceledUnfilled(own, 2);
        for (const OrderId id : {OrderId{4}, across, OrderId{5}})
        {
          EXPECT_TRUE(v.silentAbout(id)) << "order " << id;
        }

        v.send(limit(6, p.side, p.at(101), 2));
        const auto trades = v.trades();
        ASSERT_EQ(trades.size(), 2u);
        EXPECT_EQ(trades[0].makerId, 4u);
        EXPECT_EQ(trades[1].makerId, across);
        EXPECT_EQ(v.restsAt(5), p.at(101));
      }
    } });
}

TYPED_TEST(VenuePegBand, PegThatHasToMoveIsReportedOnceAfterTheCancel)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.send(limit(4, other(p.side), p.at(108), 1));
    v.send(limit(5, other(p.side), p.at(101), 1));
    v.send(pegged(own, {p.side, oppositeOf(p.side)}, 2, 6));
    v.send(pegged(across, {other(p.side), oppositeOf(p.side)}, 3));
    ASSERT_EQ(v.restsAt(own), p.at(114));
    ASSERT_EQ(v.restsAt(across), p.at(108));

    v.send(p.band(101));
    v.expectCanceledUnfilled(own, 2);
    v.expectMovedOnce(across, p.at(101));
    EXPECT_EQ(v.restsAt(4), p.at(108));
    EXPECT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{5, across}));
    EXPECT_EQ(v.reserved(across, other(p.side) == Side::SELL ? BASE : QUOTE),
              other(p.side) == Side::SELL ? baseRaw(3) : quoteRaw(3 * 101));

    EXPECT_LT(v.template placeOf<OrderCanceled>(own), v.template placeOf<OrderModified>(across))
        << "a peg was priced with the canceled one still there";
    v.send(TimeTick{SYM});
    EXPECT_TRUE(v.silentAbout(across)); });
}

// The price of this peg is counted from the one that is canceled, and then from
// the plain order behind it.
TYPED_TEST(VenuePegBand, PegThatFollowedTheCanceledOneIsPricedWithoutIt)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.send(limit(4, other(p.side), p.at(101), 1));
    v.send(limit(5, p.side, p.at(112), 1));
    v.send(pegged(own, {p.side, oppositeOf(p.side)}, 2, 6));
    v.send(pegged(across, {other(p.side), p.ref}, 1, 14));
    ASSERT_EQ(v.restsAt(own), p.at(107));
    ASSERT_EQ(v.restsAt(across), p.at(93));

    v.send(p.band(101));
    v.expectCanceledUnfilled(own, 2);
    v.expectMovedOnce(across, p.at(98)); });
}

TYPED_TEST(VenuePegBand, EveryPegWithNoPriceIsCanceledOnceWhateverTheIds)
{
  forEachSide([](const Peg& p)
              {
    std::array<OrderId, 4> ids{1, 2, 3, 5};
    do
    {
      SCOPED_TRACE(::testing::Message() << "no price for " << ids[0] << ", " << ids[1] << " and "
                                        << ids[2] << ", across " << ids[3]);
      Venue<TypeParam> v;
      v.send(limit(4, other(p.side), p.at(101), 1));
      v.send(pegged(ids[3], {other(p.side), oppositeOf(p.side)}, 1));
      v.send(limit(6, other(p.side), p.at(101), 1));
      for (size_t i = 0; i < 3; ++i)
      {
        v.send(pegged(ids[i], {p.side, oppositeOf(p.side)}, 1.0 + i, 4.0 + i));
        ASSERT_EQ(v.restsAt(ids[i]), p.at(105.0 + i));
      }
      ASSERT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{4, ids[3], 6}));

      v.send(p.band(101));
      for (size_t i = 0; i < 3; ++i)
      {
        v.expectCanceledUnfilled(ids[i], 1.0 + i);
      }
      EXPECT_TRUE(v.silentAbout(ids[3]));
      EXPECT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{4, ids[3], 6}));
    } while (std::next_permutation(ids.begin(), ids.end())); });
}

// The same picture with and without the hold: a peg that can move gives way, and
// one that cannot is as good as a plain order.
TYPED_TEST(VenuePegBand, PegWithAnOpenHoldStaysInTheWay)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    for (const auto& [held, far] : {std::pair{false, LOWEST}, std::pair{true, LOWEST},
                                    std::pair{true, 101.0}})
    {
      SCOPED_TRACE(::testing::Message() << (held ? "held" : "free") << ", a band from " << far);
      Venue<TypeParam> v(true, lastLookCfg());
      v.send(limit(4, p.side, p.at(114), 1));
      v.send(pegged(own, p, 2));
      NewOrder maker = pegged(across, {other(p.side), p.ref}, 3, 6);
      maker.lastLook = true;
      v.send(maker);
      v.send(pegged(5, {other(p.side), p.ref}, 1, 13));
      if (held)
      {
        ASSERT_NE(v.hold(6, across, p.side, p.at(108), 1), 0u);
      }
      ASSERT_EQ(v.restsAt(own), p.at(114));
      ASSERT_EQ(v.restsAt(across), p.at(108));
      ASSERT_EQ(v.restsAt(5), p.at(101));

      v.send(p.band(101, far));
      if (held)
      {
        v.expectCanceledUnfilled(own, 2);
        EXPECT_TRUE(v.silentAbout(across));
        EXPECT_EQ(v.restsAt(across), p.at(108));
        EXPECT_TRUE(v.silentAbout(5));
      }
      else
      {
        EXPECT_TRUE(v.template said<OrderCanceled>(own).empty());
        EXPECT_EQ(v.restsAt(own), p.at(101));
        EXPECT_EQ(v.restsAt(across), p.at(95));
      }
      EXPECT_FALSE(crossed(v.engine.book()));
    } });
}

// What a hold that is not accepted gives back is reported first, at the price the
// peg was held at.
TYPED_TEST(VenuePegBand, PegWithNoPriceAndAnOpenHoldIsCanceledWhenTheHoldEnds)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    for (const std::string end : {"accepted", "refused", "timed out"})
    {
      SCOPED_TRACE("the hold is " + end);
      const bool accepted = end == "accepted";
      Venue<TypeParam> v(true, lastLookCfg());
      v.send(limit(4, other(p.side), p.at(101), 1));
      v.send(pegged(across, {other(p.side), oppositeOf(p.side)}, 1));
      NewOrder maker = pegged(own, {p.side, oppositeOf(p.side)}, 3, 6);
      maker.lastLook = true;
      v.send(maker);
      const uint64_t heldId = v.hold(6, own, other(p.side), p.at(107), 1);
      ASSERT_NE(heldId, 0u);
      ASSERT_EQ(v.restsAt(own), p.at(107));

      v.send(p.band(101));
      EXPECT_TRUE(v.silentAbout(own));
      EXPECT_EQ(v.restsAt(own), p.at(107));
      EXPECT_TRUE(v.silentAbout(across));

      if (end == "timed out")
      {
        v.now += 2000;
        v.send(TimeTick{SYM});
      }
      else
      {
        v.send(LastLookDecision{heldId, SYM, accepted, {}, own});
      }
      EXPECT_EQ(v.trades().size(), accepted ? 1u : 0u);
      const auto back = v.template said<OrderModified>(own);
      ASSERT_EQ(back.size(), accepted ? 0u : 1u);
      EXPECT_TRUE(accepted || back[0].price == p.at(107));
      const auto gone = v.template said<OrderCanceled>(own);
      ASSERT_EQ(gone.size(), 1u);
      EXPECT_EQ(gone[0].reason, CancelReason::BookRefused);
      EXPECT_EQ(gone[0].leavesQty, qty(accepted ? 2 : 3));
      EXPECT_EQ(gone[0].cumQty, qty(accepted ? 1 : 0));
      EXPECT_FALSE(v.engine.book().contains(own));
      EXPECT_EQ(v.reserved(own, p.pays()), 0);
      EXPECT_EQ(v.available(own, p.pays()),
                p.side == Side::SELL ? baseRaw(accepted ? 999 : 1000)
                                     : quoteRaw(accepted ? 100000 - 93 : 100000));
      EXPECT_TRUE(v.silentAbout(across));
      EXPECT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{4, across}));
    } });
}

// Order 1 cannot move, and there is a price for the peg at the edge above it.
TYPED_TEST(VenuePegBand, HeldPegAwayFromTheEdgeIsNotInTheWay)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    const Peg behind{other(p.side), p.ref};
    Venue<TypeParam> v(true, lastLookCfg());
    v.send(limit(4, p.side, p.at(114), 1));
    NewOrder maker = pegged(1, behind, 3, 19);
    maker.lastLook = true;
    v.send(maker);
    ASSERT_NE(v.hold(6, 1, p.side, p.at(95), 1), 0u);
    v.send(pegged(own, p, 1));
    v.send(pegged(across, behind, 1, 6));
    ASSERT_EQ(v.restsAt(1), p.at(95));
    ASSERT_EQ(v.restsAt(own), p.at(114));
    ASSERT_EQ(v.restsAt(across), p.at(108));

    v.send(p.band(101));
    EXPECT_TRUE(v.template said<OrderCanceled>(own).empty());
    EXPECT_TRUE(v.template said<OrderCanceled>(across).empty());
    EXPECT_EQ(v.restsAt(own), p.at(101));
    EXPECT_EQ(v.restsAt(across), p.at(95));
    EXPECT_TRUE(v.silentAbout(1));
    EXPECT_EQ(v.restsAt(1), p.at(95)); });
}

// Two pegs without a price, and only one of them has to wait for its hold.
TYPED_TEST(VenuePegBand, HeldPegDoesNotKeepTheOthersOfItsSide)
{
  forEachPair([](const Peg& p, OrderId free, OrderId held)
              {
    const Peg own{p.side, oppositeOf(p.side)};
    Venue<TypeParam> v(true, lastLookCfg());
    v.send(limit(4, other(p.side), p.at(101), 1));
    NewOrder maker = pegged(held, own, 3, 6);
    maker.lastLook = true;
    v.send(maker);
    v.send(pegged(free, own, 2, 9));
    v.send(pegged(5, {other(p.side), oppositeOf(p.side)}, 1));
    v.send(limit(6, other(p.side), p.at(101), 1));
    ASSERT_NE(v.hold(7, held, other(p.side), p.at(107), 1), 0u);
    ASSERT_EQ(v.restsAt(held), p.at(107));
    ASSERT_EQ(v.restsAt(free), p.at(110));
    ASSERT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{4, 5, 6}));

    v.send(p.band(101));
    v.expectCanceledUnfilled(free, 2);
    EXPECT_TRUE(v.silentAbout(held));
    EXPECT_EQ(v.restsAt(held), p.at(107));
    EXPECT_TRUE(v.silentAbout(5));
    EXPECT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{4, 5, 6})); });
}

// The best price of the other side is a peg that gives way, the plain order 5
// behind it does not.
TYPED_TEST(VenuePegBand, PlainOrderBehindAPegIsInTheWayToo)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.send(limit(4, p.side, p.at(114), 1));
    v.send(limit(5, other(p.side), p.at(103), 1));
    v.send(pegged(own, p, 2));
    v.send(pegged(across, {other(p.side), p.ref}, 1, 6));
    ASSERT_EQ(v.restsAt(own), p.at(114));
    ASSERT_EQ(v.restsAt(across), p.at(108));

    v.send(p.band(101));
    v.expectCanceledUnfilled(own, 2);
    v.expectMovedOnce(across, p.at(101));
    EXPECT_EQ(v.restsAt(5), p.at(103)); });
}

// ---- a band of one price ---------------------------------------------------

TYPED_TEST(VenuePegBand, BandOfTwoPricesHasRoomForBothSides)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    v.send(p.band(101, 100.99));
    EXPECT_TRUE(v.template said<OrderCanceled>(own).empty());
    EXPECT_TRUE(v.template said<OrderCanceled>(across).empty());
    EXPECT_EQ(v.restsAt(own), p.at(101));
    EXPECT_EQ(v.restsAt(across), p.at(100.99));
    v.expectMovesCameTrue(); });
}

// One peg at the price, one through it and one on the other side, in any order
// of ids. Order 5 joins the queue at the price behind the first.
TYPED_TEST(VenuePegBand, SideThatIsAtTheOnlyPriceStaysWhateverTheIds)
{
  forEachSide([](const Peg& p)
              {
    std::array<OrderId, 3> ids{1, 2, 3};
    do
    {
      const auto [own, at, through] = ids;
      SCOPED_TRACE(::testing::Message() << "order " << at << " is at the price, " << through
                                        << " is through it, across is " << own);
      const Peg across{other(p.side), p.ref};
      Venue<TypeParam> v;
      v.send(limit(4, p.side, p.at(110), 1));
      v.send(pegged(own, p, 2));
      v.send(pegged(through, across, 1, 6));
      v.send(pegged(at, across, 1, 9));
      v.send(pegged(5, across, 1, 9));
      ASSERT_EQ(v.restsAt(own), p.at(110));
      ASSERT_EQ(v.restsAt(through), p.at(104));
      ASSERT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{at, 5}));

      v.send(p.band(101, 101));
      v.expectCanceledUnfilled(own, 2);
      EXPECT_TRUE(v.silentAbout(at));
      EXPECT_TRUE(v.silentAbout(5));
      v.expectMovedOnce(through, p.at(101));
      EXPECT_EQ(queueAt(v.engine.book(), p.at(101)), (std::vector<OrderId>{at, 5, through}));
      v.send(TimeTick{SYM});
      EXPECT_TRUE(v.silentAbout(at) && v.silentAbout(5) && v.silentAbout(through));
    } while (std::next_permutation(ids.begin(), ids.end())); });
}

// Whoever has to come to the price from both sides, all pegs of one side get it.
TYPED_TEST(VenuePegBand, SideOfTheLowestIdGetsTheOnlyPriceWhenNoneIsThere)
{
  forEachSide([](const Peg& p)
              {
    for (const bool ownFirst : {true, false})
    {
      SCOPED_TRACE(ownFirst ? "the lowest id is at the edge" : "the lowest id is across");
      const Peg across{other(p.side), p.ref};
      Venue<TypeParam> v;
      v.send(limit(6, p.side, p.at(110), 1));
      v.send(limit(7, other(p.side), p.at(90), 1));
      for (const OrderId id : {OrderId{4}, OrderId{3}, OrderId{5}, OrderId{2}})
      {
        const bool edge = (id == 2 || id == 5) == ownFirst;
        v.send(edge ? pegged(id, p, 1) : pegged(id, across, 1, 15));
        ASSERT_EQ(v.restsAt(id), p.at(edge ? 110 : 95));
      }

      v.send(p.band(101, 101));
      v.expectMovedOnce(2, p.at(101));
      v.expectMovedOnce(5, p.at(101));
      v.expectCanceledUnfilled(3, 1);
      v.expectCanceledUnfilled(4, 1);
      EXPECT_TRUE(v.trades().empty());
      EXPECT_TRUE(v.silentAbout(6) && v.silentAbout(7));
      v.expectSnapshotLoads();
    } });
}

// A plain order at the only price or through it. Order 5 stands two behind it.
TYPED_TEST(VenuePegBand, PlainOrderAtTheOnlyPriceKeepsThePegsOfItsSide)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    for (const double quote : {101.0, 103.0})
    {
      SCOPED_TRACE(::testing::Message() << "a plain order at " << quote);
      const Peg follows{other(p.side), oppositeOf(p.side)};
      Venue<TypeParam> v;
      v.send(limit(4, other(p.side), p.at(quote), 1));
      v.send(pegged(own, {p.side, oppositeOf(p.side)}, 2, 6));
      v.send(pegged(across, follows, 1));
      v.send(pegged(5, follows, 1, 2));
      ASSERT_EQ(v.restsAt(own), p.at(quote + 6));
      ASSERT_EQ(v.restsAt(across), p.at(quote));
      ASSERT_EQ(v.restsAt(5), p.at(quote - 2));

      v.send(p.band(101, 101));
      v.expectCanceledUnfilled(own, 2);
      EXPECT_EQ(v.restsAt(4), p.at(quote));
      EXPECT_TRUE(v.silentAbout(quote == 101 ? across : 5));
      v.expectMovedOnce(quote == 101 ? 5 : across, p.at(101));
      EXPECT_EQ(queueAt(v.engine.book(), p.at(101)),
                quote == 101 ? (std::vector<OrderId>{4, across, 5})
                             : (std::vector<OrderId>{5, across}));
    } });
}

TYPED_TEST(VenuePegBand, OnlyPriceIsLeftBeforeTheOtherSideComesToIt)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    v.send(p.band(101, 101));
    v.expectCanceledUnfilled(own, 4);
    v.expectMovedOnce(across, p.at(101));
    EXPECT_LT(v.template placeOf<OrderCanceled>(own), v.template placeOf<OrderModified>(across)); });
}

// The side that is through the price has it even when its peg is then refused.
TYPED_TEST(VenuePegBand, RefusalOfTheKeptPegDoesNotBringTheOtherSideBack)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    v.engine.setCreditCheck([across](const CreditRequest& r)
                            { return CreditDecision{r.order != across}; });

    v.send(p.band(101, 101));
    v.expectCanceledUnfilled(own, 4);
    const auto gone = v.template said<OrderCanceled>(across);
    ASSERT_EQ(gone.size(), 1u);
    EXPECT_EQ(gone[0].reason, CancelReason::UserRequested);
    EXPECT_TRUE(v.template said<OrderModified>(across).empty());
    EXPECT_FALSE(v.engine.book().contains(across));
    EXPECT_EQ(v.available(across, BASE), baseRaw(1000));
    EXPECT_EQ(v.available(across, QUOTE), quoteRaw(100000)); });
}

TYPED_TEST(VenuePegBand, BandWithoutABoundIsNotABandOfOnePrice)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    v.send(SetBands{SYM, {}, Price{}, Price{}});
    EXPECT_TRUE(v.silentAbout(own) && v.silentAbout(across)) << "no bounds at all";
    EXPECT_EQ(v.restsAt(own), p.at(115));
    EXPECT_EQ(v.restsAt(across), p.at(113));

    v.send(p.oneBound(101));
    EXPECT_TRUE(v.template said<OrderCanceled>(own).empty());
    EXPECT_TRUE(v.template said<OrderCanceled>(across).empty());
    EXPECT_EQ(v.restsAt(own), p.at(101));
    EXPECT_EQ(v.restsAt(across), p.at(99)); });
}

TYPED_TEST(VenuePegBand, AuctionPutsBothSidesAtTheOnlyPrice)
{
  forEachPair([](const Peg& p, OrderId own, OrderId across)
              {
    Venue<TypeParam> v;
    v.quoteBothSides(p, own, across, 4);
    v.admin(AdminAction::BeginPreOpen);
    v.send(p.band(101, 101));
    for (const OrderId id : {own, across})
    {
      EXPECT_TRUE(v.template said<OrderCanceled>(id).empty()) << "order " << id;
      EXPECT_EQ(v.restsAt(id), p.at(101)) << "order " << id;
    }

    v.admin(AdminAction::OpenContinuous);
    const auto trades = v.trades();
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].price, p.at(101));
    EXPECT_EQ(trades[0].quantity, qty(4));
    EXPECT_FALSE(v.engine.book().contains(own) || v.engine.book().contains(across)); });
}

// ---- the boundary ----------------------------------------------------------

TYPED_TEST(VenuePegBand, QuoteAtTheEdgeLeavesNoPrice)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(101), 10));
    v.send(pegged(2, p, 4));
    ASSERT_EQ(v.restsAt(2), p.at(101.01));

    v.send(p.band(101));
    v.expectCanceled(2, 4);
    EXPECT_FALSE(crossed(v.engine.book())) << "the peg rests at the price of the other side";

    v.send(pegged(4, p, 4));
    const auto refused = v.template said<OrderRejected>(4);
    ASSERT_EQ(refused.size(), 1u);
    EXPECT_EQ(refused[0].reason, RejectReason::InvalidPrice);
    EXPECT_TRUE(v.trades().empty()); });
}

TYPED_TEST(VenuePegBand, QuoteOneTickInsideLeavesTheEdge)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(100.99), 10));
    v.send(limit(3, p.side, p.at(105), 10));
    v.send(pegged(2, p, 4));

    v.send(p.band(101));
    EXPECT_TRUE(v.template said<OrderCanceled>(2).empty());
    EXPECT_EQ(v.restsAt(2), p.at(101));
    v.send(pegged(4, p, 4));
    EXPECT_EQ(v.template said<OrderAccepted>(4).size(), 1u);
    EXPECT_EQ(v.restsAt(4), p.at(101));
    EXPECT_FALSE(crossed(v.engine.book()));
    v.expectSnapshotLoads(); });
}

// Below the lowest level of the ladder, and between two of its levels.
TEST(VenuePegBandLadder, EdgeTheBookHasNoLevelForCancelsThePeg)
{
  for (const auto& [edge, far] : {std::pair{45.0, 40.0}, std::pair{100.995, LOWEST}})
  {
    SCOPED_TRACE(::testing::Message() << "a band that ends at " << edge);
    for (const Peg& p : {Peg{Side::SELL, PegRef::Bid}, Peg{Side::BUY, PegRef::Ask}})
    {
      SCOPED_TRACE(p.side == Side::SELL ? "pegged sell" : "pegged buy");
      Venue<LadderBook> v;
      v.send(limit(1, other(p.side), p.at(108), 10));
      const int64_t before = v.available(2, p.pays());
      v.send(pegged(2, p, 4));
      ASSERT_LT(v.available(2, p.pays()), before);

      v.send(p.band(edge, far));
      v.expectCanceled(2, 4);
      EXPECT_EQ(v.available(2, p.pays()), before);
    }
  }
}

// ---- where there is room ---------------------------------------------------

TYPED_TEST(VenuePegBand, EdgePinsAPegWhoseReferenceRanBeyondIt)
{
  for (const bool quoted : {false, true})
  {
    SCOPED_TRACE(quoted ? "the other side is quoted inside the band" : "the other side is empty");
    forEachPeg([quoted](const Peg& p)
               {
      Venue<TypeParam> v;
      if (quoted)
      {
        v.send(limit(1, other(p.side), p.at(99), 10));
      }
      v.send(limit(3, p.side, p.at(108), 10));
      v.send(pegged(2, p, 4, 5));
      ASSERT_TRUE(v.restsAt(2).has_value());
      ASSERT_NE(v.restsAt(2), p.at(101));

      v.send(p.band(101));
      const auto moved = v.template said<OrderModified>(2);
      ASSERT_EQ(moved.size(), 1u);
      EXPECT_EQ(moved[0].price, p.at(101));
      EXPECT_TRUE(v.template said<OrderCanceled>(2).empty());
      EXPECT_EQ(v.restsAt(2), p.at(101));
      v.expectSnapshotLoads(); });
  }
}

TYPED_TEST(VenuePegBand, PegStaysOneTickFromTheOtherSide)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(100), 10));
    v.send(limit(4, other(p.side), p.at(99), 10));
    v.send(limit(3, p.side, p.at(108), 10));
    v.send(p.band(101));
    v.send(pegged(2, p, 4, -9));
    EXPECT_TRUE(v.trades().empty());
    EXPECT_EQ(v.restsAt(2), p.at(100.01));

    v.send(CancelOrder{1, SYM, {}, 1});
    EXPECT_EQ(v.restsAt(2), p.at(99.01));
    EXPECT_FALSE(crossed(v.engine.book())); });
}

// ---- auctions --------------------------------------------------------------

TYPED_TEST(VenuePegBand, AuctionKeepsThePegAtTheEdgeAndTradesIt)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.admin(AdminAction::BeginPreOpen);
    v.send(limit(1, other(p.side), p.at(108), 4));
    v.send(pegged(2, p, 10));

    v.send(p.band(101));
    EXPECT_TRUE(v.template said<OrderCanceled>(2).empty());
    EXPECT_EQ(v.restsAt(2), p.at(101));

    v.admin(AdminAction::OpenContinuous);
    const auto trades = v.trades();
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].quantity, qty(4));
    EXPECT_FALSE(v.engine.book().contains(1));
    EXPECT_EQ(v.restsAt(2), p.at(101));
    EXPECT_FALSE(crossed(v.engine.book()));
    v.expectSnapshotLoads(); });
}

TYPED_TEST(VenuePegBand, NewPegInAnAuctionWaitsAtTheEdge)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.send(limit(1, other(p.side), p.at(108), 10));
    v.send(p.band(101));
    v.admin(AdminAction::BeginPreOpen);

    v.send(pegged(2, p, 4));
    EXPECT_EQ(v.template said<OrderAccepted>(2).size(), 1u);
    EXPECT_TRUE(v.trades().empty());
    EXPECT_EQ(v.restsAt(2), p.at(101));

    v.admin(AdminAction::OpenContinuous);
    const auto trades = v.trades();
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].quantity, qty(4));
    EXPECT_FALSE(v.engine.book().contains(2));
    EXPECT_FALSE(crossed(v.engine.book())); });
}

// The status reads closed, but the auction goes on when the session opens again.
TYPED_TEST(VenuePegBand, AuctionUnderAClosedSessionKeepsThePegAtTheEdge)
{
  forEachPeg([](const Peg& p)
             {
    Venue<TypeParam> v;
    v.admin(AdminAction::BeginPreOpen);
    v.send(limit(1, other(p.side), p.at(108), 4));
    v.send(pegged(2, p, 10));
    v.admin(AdminAction::CloseSession);
    ASSERT_EQ(v.engine.tradingStatus(), TradingStatus::Closed);

    v.send(p.band(101));
    EXPECT_TRUE(v.template said<OrderCanceled>(2).empty());
    EXPECT_EQ(v.restsAt(2), p.at(101));

    v.admin(AdminAction::OpenSession);
    ASSERT_EQ(v.engine.tradingStatus(), TradingStatus::AuctionPreOpen);
    EXPECT_EQ(v.restsAt(2), p.at(101)); });
}

// ---- any sequence, and a restart -------------------------------------------

TYPED_TEST(VenuePegBand, MovingBandsNeverCrossTheBook)
{
  Venue<TypeParam> v;
  uint64_t state = 88172645463325252ULL;
  const auto pick = [&state](uint64_t n)
  {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (state >> 16) % n;
  };
  const int64_t tick = px(0.01).raw();
  int64_t low = px(95).raw();
  int64_t high = px(105).raw();
  OrderId next = 1;
  size_t canceled = 0;
  std::map<OrderId, Side> pegs;
  for (int i = 0; i < 3000; ++i)
  {
    const uint64_t kind = pick(100);
    if (kind < 15)
    {
      low = px(95).raw() + static_cast<int64_t>(pick(700)) * tick;
      high = low + static_cast<int64_t>(100 + pick(500)) * tick;
      v.send(SetBands{SYM, {}, Price::fromRaw(low), Price::fromRaw(high)});
    }
    else if (kind < 35 && next > 1)
    {
      const OrderId id = 1 + pick(next - 1);
      v.send(CancelOrder{id, SYM, {}, 1 + id % ACCOUNTS});
    }
    else
    {
      const Side side = pick(2) == 0 ? Side::BUY : Side::SELL;
      const uint64_t levels = static_cast<uint64_t>((high - low) / tick) + 1;
      NewOrder o = limit(next, side, Price::fromRaw(low + static_cast<int64_t>(pick(levels)) * tick),
                         static_cast<double>(1 + pick(3)));
      o.accountId = 1 + next % ACCOUNTS;
      if (kind < 60)
      {
        const PegRef refs[] = {PegRef::Bid, PegRef::Ask, PegRef::Mid};
        o.peg = refs[pick(3)];
        o.pegOffsetRaw = (static_cast<int64_t>(pick(201)) - 100) * tick;
        pegs[next] = side;
      }
      ++next;
      v.send(o);
    }
    for (const auto& e : v.events)
    {
      const auto* c = std::get_if<OrderCanceled>(&e);
      if (c == nullptr || c->reason != CancelReason::BookRefused)
      {
        continue;
      }
      ++canceled;
      // Only an order that does not move out of the way is a reason.
      const Side side = pegs.at(c->id);
      bool bounded = false;
      v.engine.book().forEachOrder(
          [&](const RestingOrder& o)
          {
            bounded |= o.side != side && !pegs.contains(o.id) &&
                       (side == Side::SELL ? o.price.raw() >= high : o.price.raw() <= low);
          });
      ASSERT_TRUE(bounded) << "command " << i << " canceled order " << c->id
                           << ", and there was a price for it";
    }
    ASSERT_NO_FATAL_FAILURE(v.expectMovesCameTrue()) << "after command " << i;
    ASSERT_FALSE(crossed(v.engine.book())) << "after command " << i;
    if (i % 100 == 99)
    {
      ASSERT_NO_FATAL_FAILURE(v.expectSnapshotLoads()) << "after command " << i;
    }
  }
  EXPECT_GT(canceled, 0u) << "no peg ever ran out of prices: the sequence checks nothing";
}

TYPED_TEST(VenuePegBand, ShardStartsFromItsCheckpointsAfterTheNarrowing)
{
  using Shard = SequencedShard<TypeParam, 1u << 10, 1u << 10>;
  for (const Side side : {Side::SELL, Side::BUY})
  {
    SCOPED_TRACE(side == Side::SELL ? "pegged sell" : "pegged buy");
    const Peg p{side, PegRef::Mid};
    const std::filesystem::path dir = tmpPath("venue_peg_band_shard");
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    const std::string base = (dir / "shard.bin").string();
    auto time = std::make_shared<std::atomic<int64_t>>(1'000'000);
    const auto clock = [time]()
    { return time->fetch_add(1000) + 1000; };

    std::vector<Resting> orders;
    uint64_t hash = 0;
    {
      Ledger ledger;
      Shard shard(cfg(), base, makeBook<TypeParam>(), Journal::Sync::Off, clock);
      shard.engine().setLedger(&ledger, VENUE_ACCT);
      shard.start();
      for (uint64_t a = 1; a <= 3; ++a)
      {
        shard.submit(Deposit{a, BASE, {}, baseRaw(1000), SYM});
        shard.submit(Deposit{a, QUOTE, {}, quoteRaw(100000), SYM});
      }
      shard.submit(limit(1, other(side), p.at(108), 10));
      shard.submit(pegged(2, p, 4));
      shard.submit(p.band(101));
      ASSERT_TRUE(shard.checkpointNow());
      shard.submit(TimeTick{SYM});
      ASSERT_TRUE(shard.checkpointNow());
      shard.flush();
      orders = ordersOf(shard.engine().book());
      hash = shard.engine().stateHash();
      shard.stop();
    }
    ASSERT_EQ(Shard::scanGenerations(base).snapshots.size(), 2u);
    ASSERT_FALSE(std::filesystem::exists(base)) << "the journal before the checkpoints is still there";

    {
      Ledger ledger;
      Shard shard(cfg(), base, makeBook<TypeParam>(), Journal::Sync::Off, clock);
      shard.engine().setLedger(&ledger, VENUE_ACCT);
      EXPECT_NO_THROW(shard.start());
      if (shard.ready())
      {
        EXPECT_EQ(shard.engine().stateHash(), hash);
        EXPECT_EQ(ordersOf(shard.engine().book()), orders);
        EXPECT_FALSE(crossed(shard.engine().book()));
        shard.stop();
      }
    }
    std::filesystem::remove_all(dir);
  }
}
