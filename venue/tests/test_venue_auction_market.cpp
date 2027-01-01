/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Market orders sent into an auction. They bring volume and no price: the
 * uncross clears at a price a limit order names, or at the last trade when the
 * limit orders leave the choice open, and what it does not fill of a market
 * order is canceled before continuous trading starts. Until then the order
 * waits at the edge of the price band.
 */
#include "lrvx-venue/fix_codec.h"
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
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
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
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t ACCOUNTS = 12;
constexpr double SAME_PRICE = 0;
constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Amount money(double v) { return amountOf(Volume::fromDouble(v)); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(60);
  c.maxPrice = px(140);
  c.lastLookWindowNs = DurationNs{1'000'000'000'000};
  return c;
}

SymbolConfig noBand()
{
  SymbolConfig c = cfg();
  c.minPrice = Price{};
  c.maxPrice = Price{};
  return c;
}

SymbolConfig perp()
{
  SymbolConfig c = cfg();
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  return c;
}

// Every order has an account of its own unless the test names one.
NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct = 0)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct == 0 ? id : acct;
  o.clientOrderId = 1000 + id;
  return o;
}

NewOrder market(OrderId id, Side s, double q, uint64_t acct = 0)
{
  NewOrder o = limit(id, s, 0, q, acct);
  o.type = OrderType::MARKET;
  return o;
}

NewOrder iceberg(NewOrder o, double shown)
{
  o.visibleQuantity = qty(shown);
  return o;
}

NewOrder pegged(OrderId id, Side s, PegRef ref, double offset, double q)
{
  NewOrder o = limit(id, s, 0, q);
  o.peg = ref;
  o.pegOffsetRaw = px(offset).raw();
  return o;
}

ModifyOrder amend(OrderId id, double p, double q)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = SYM;
  m.newPrice = px(p);
  m.newQty = qty(q);
  return m;
}

SetBands bands(double low, double high) { return SetBands{SYM, {}, px(low), px(high)}; }

std::string num(double v)
{
  std::ostringstream s;
  s << v;
  return s.str();
}

// ---- what the venue said, one line each ------------------------------------

using Log = std::vector<std::string>;

std::string waits(OrderId id, Side s, double q, double price)
{
  return num(id) + (s == BUY ? " buys " : " sells ") + num(q) + " at " + num(price);
}
// The trade and the two execution reports that follow it.
std::string trade(double price, double q, OrderId buyer, OrderId seller, double buyerLeft = 0,
                  double sellerLeft = 0)
{
  return num(q) + " at " + num(price) + ", " + num(buyer) + " from " + num(seller) + ", open " +
         num(buyerLeft) + " and " + num(sellerLeft);
}
std::string gone(OrderId id, double open, double filled = 0, CancelReason why = CancelReason::MarketResidual)
{
  return num(id) + " canceled (" + toString(why) + "), open " + num(open) + ", filled " + num(filled);
}
std::string amended(OrderId id, double price, double open, bool keepsPlace)
{
  return num(id) + " amended to " + num(open) + " at " + num(price) +
         (keepsPlace ? ", in place" : ", at the tail");
}
std::string rejected(OrderId id, RejectReason why) { return num(id) + " rejected (" + toString(why) + ")"; }
std::string notAmended(OrderId id, RejectReason why)
{
  return num(id) + " not amended (" + toString(why) + ")";
}

struct Grid
{
  double base{50};
  double tick{0.01};
  int32_t levels{10000};  // up to 149.99
};

template <class Book>
Book makeBook(const Grid& g)
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    return LadderBook(LadderBook::Config{.basePriceRaw = px(g.base).raw(),
                                         .tickRaw = px(g.tick).raw(),
                                         .numLevels = g.levels,
                                         .maxOrders = 64});
  }
  else
  {
    return Book{};
  }
}

enum class Funds
{
  Ledger,
  None
};

template <class Book>
struct Venue
{
  SymbolConfig config;
  Funds funds;
  Grid grid;
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  MatchingEngine<Book> engine;
  std::vector<std::pair<int64_t, InboundCommand>> sent;
  int64_t now{0};

  explicit Venue(const SymbolConfig& c = cfg(), Funds f = Funds::Ledger, const Grid& g = {},
                 bool empty = false)
      : config(c),
        funds(f),
        grid(g),
        engine(c, [this](const OutboundEvent& e)
               { events.push_back(e); }, makeBook<Book>(g))
  {
    if (funds == Funds::None)
    {
      return;
    }
    engine.setLedger(&ledger, VENUE_ACCT);
    if (empty)
    {
      return;
    }
    for (uint64_t a = 1; a <= ACCOUNTS; ++a)
    {
      send(Deposit{a, BASE, {}, static_cast<int64_t>(amountOf(qty(1000))), SYM});
      send(Deposit{a, QUOTE, {}, static_cast<int64_t>(money(100000)), SYM});
    }
  }
  Venue(const Venue&) = delete;

  Log send(const InboundCommand& c)
  {
    if (const auto* o = std::get_if<NewOrder>(&c))
    {
      owners_[o->id] = {o->accountId, o->clientOrderId};
    }
    ++now;
    events.clear();
    sent.emplace_back(now, c);
    engine.submit(c, now);
    return log();
  }
  template <class... Commands>
  void all(const Commands&... c)
  {
    (send(c), ...);
  }
  void admin(AdminAction a) { send(AdminCmd{SYM, a, {}}); }
  void preOpen()
  {
    admin(AdminAction::BeginPreOpen);
    EXPECT_EQ(engine.tradingStatus(), TradingStatus::AuctionPreOpen);
  }

  // Ends the auction. All of it happens between the two changes of status.
  Log uncross()
  {
    Log out = send(AdminCmd{SYM, AdminAction::OpenContinuous, {}});
    std::vector<TradingStatus> status;
    for (const auto& e : events)
    {
      const auto* c = std::get_if<OrderCanceled>(&e);
      if (const auto* changed = std::get_if<TradingStatusChanged>(&e))
      {
        status.push_back(changed->status);
      }
      else if (std::holds_alternative<Trade>(e) ||
               (c != nullptr && c->reason == CancelReason::MarketResidual))
      {
        EXPECT_EQ(status, (std::vector{TradingStatus::AuctionUncross}));
      }
    }
    EXPECT_EQ(status, (std::vector{TradingStatus::AuctionUncross, TradingStatus::Trading}));
    EXPECT_EQ(engine.unsettledTrades(), 0u);
    return out;
  }

  // A trade in continuous trading, of accounts 11 and 12.
  void lastTradeAt(double price)
  {
    all(limit(91, SELL, price, 1, 11));
    EXPECT_EQ(send(limit(92, BUY, price, 1, 12)).size(), 1u);
    EXPECT_EQ(depth(), Log{});
  }

  // The levels of the book, bids first, hidden size included.
  Log depth() const
  {
    Log out;
    std::vector<std::pair<Price, Quantity>> levels;
    for (const Side s : {BUY, SELL})
    {
      engine.book().levels(s, levels);
      for (const auto& [p, q] : levels)
      {
        out.push_back((s == BUY ? "bid " : "ask ") + num(q.toDouble()) + " at " + num(p.toDouble()));
      }
      levels.clear();
    }
    return out;
  }

  Amount reserved(uint64_t account, AssetId asset) const { return ledger.reserved(account, asset); }

  // Every deposit is still there, and nothing is reserved.
  void expectSettled() const
  {
    expectConserved();
    ledger.forEachBalanceSplit([](uint64_t account, AssetId asset, Amount, Amount held)
                               { EXPECT_TRUE(held == 0) << "account " << account << " asset " << asset; });
  }
  void expectConserved() const
  {
    Amount total[2]{};
    ledger.forEachBalance([&](uint64_t, AssetId asset, Amount both)
                          { total[asset] += both; });
    EXPECT_TRUE(total[BASE] == amountOf(qty(1000.0 * ACCOUNTS)));
    EXPECT_TRUE(total[QUOTE] == money(100000.0 * ACCOUNTS));
  }

  // The last command as lines. The reports of a trade are checked against it on
  // the way, and every report against the account and the name of its order.
  Log log()
  {
    Log out;
    for (size_t i = 0; i < events.size(); ++i)
    {
      const OutboundEvent& e = events[i];
      if (const auto* a = std::get_if<OrderAccepted>(&e))
      {
        expectOwner(*a);
        filled_[a->id] = a->cumQty;
        out.push_back(waits(a->id, a->side, a->leavesQty.toDouble(), a->price.toDouble()));
      }
      else if (const auto* t = std::get_if<Trade>(&e))
      {
        const bool sellerMakes = t->takerSide == BUY;
        const OrderId buyer = sellerMakes ? t->takerId : t->makerId;
        const OrderId seller = sellerMakes ? t->makerId : t->takerId;
        std::map<OrderId, double> open;
        while (open.size() < 2 && ++i < events.size())
        {
          if (const auto* x = std::get_if<OrderExecuted>(&events[i]))
          {
            expectOwner(*x);
            filled_[x->id] += x->lastQty;
            EXPECT_EQ(x->cumQty, filled_[x->id]);
            EXPECT_EQ(x->lastQty, t->quantity);
            EXPECT_EQ(x->lastPx, t->price);
            EXPECT_EQ(x->complete, x->leavesQty.isZero());
            open[x->id] = x->leavesQty.toDouble();
          }
        }
        out.push_back(
            trade(t->price.toDouble(), t->quantity.toDouble(), buyer, seller, open[buyer], open[seller]));
      }
      else if (const auto* x = std::get_if<OrderCanceled>(&e))
      {
        expectOwner(*x);
        EXPECT_EQ(x->cumQty, filled_[x->id]);
        out.push_back(gone(x->id, x->leavesQty.toDouble(), x->cumQty.toDouble(), x->reason));
      }
      else if (const auto* m = std::get_if<OrderModified>(&e))
      {
        expectOwner(*m);
        out.push_back(amended(m->id, m->price.toDouble(), m->leavesQty.toDouble(), m->priorityKept));
      }
      else if (const auto* r = std::get_if<OrderRejected>(&e))
      {
        expectOwner(*r);
        out.push_back(rejected(r->id, r->reason));
      }
      else if (const auto* n = std::get_if<CancelRejected>(&e))
      {
        out.push_back(notAmended(n->id, n->reason));
      }
    }
    return out;
  }

  // The same venue after a restart: from a snapshot, from a snapshot of its
  // clone, or from the journal of everything it was sent.
  std::unique_ptr<Venue> restored() const
  {
    return fromFile([this](Journal& out)
                    { engine.writeSnapshot(out); },
                    [](Venue& v, const InboundCommand& c, int64_t ts)
                    { ASSERT_TRUE(v.engine.applySnapshotRecord(c, ts)) << "record " << c.index(); });
  }
  std::unique_ptr<Venue> restoredFromClone() const
  {
    const auto clone = engine.cloneForSnapshot(makeBook<Book>(grid));
    EXPECT_EQ(clone.engine->stateHash(), engine.stateHash());
    return fromFile([&](Journal& out)
                    { clone.engine->writeSnapshot(out); },
                    [](Venue& v, const InboundCommand& c, int64_t ts)
                    { ASSERT_TRUE(v.engine.applySnapshotRecord(c, ts)) << "record " << c.index(); });
  }
  std::unique_ptr<Venue> replayed() const
  {
    return fromFile(
        [this](Journal& out)
        {
          for (const auto& [ts, c] : sent)
          {
            out.append(c, ts);
          }
        },
        [](Venue& v, const InboundCommand& c, int64_t ts)
        { v.engine.submit(c, ts); });
  }

 private:
  struct Owner
  {
    uint64_t account{};
    uint64_t name{};
  };
  std::map<OrderId, Owner> owners_;
  std::map<OrderId, Quantity> filled_;

  template <class Event>
  void expectOwner(const Event& e)
  {
    const Owner& o = owners_[e.id];
    EXPECT_EQ(e.account, o.account) << "order " << e.id;
    EXPECT_EQ(e.clientOrderId, o.name) << "order " << e.id;
  }

  template <class Write, class Apply>
  std::unique_ptr<Venue> fromFile(Write&& write, Apply&& apply) const
  {
    const std::string path = test::tmpPath("auction_market", ".journal");
    {
      Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      write(out);
      out.flush();
    }
    auto v = std::make_unique<Venue>(config, funds, grid, true);
    for (const auto& [ts, c] : Journal::loadTimed(path))
    {
      apply(*v, c, ts);
    }
    std::remove(path.c_str());
    v->events.clear();
    v->owners_ = owners_;
    v->filled_ = filled_;
    v->now = now;
    return v;
  }
};

template <class Book>
class VenueAuctionMarket : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueAuctionMarket, Books);

// ---- volume without a price ------------------------------------------------

TYPED_TEST(VenueAuctionMarket, ASaleClearsAtTheBidItMeets)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(limit(1, BUY, 100, 5), market(2, SELL, 5));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 5, 1, 2)}));
  EXPECT_EQ(v.depth(), Log{});
  v.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, APurchaseClearsAtTheAskItMeets)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(limit(1, SELL, 100, 5), limit(2, BUY, 100, 5), market(3, BUY, 5));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 5, 3, 1)}));
  EXPECT_EQ(v.depth(), (Log{"bid 5 at 100"}));
  EXPECT_TRUE(v.reserved(2, QUOTE) == money(500));
  EXPECT_TRUE(v.reserved(3, QUOTE) == 0);
  v.expectConserved();
}

TYPED_TEST(VenueAuctionMarket, AReopeningAuctionTakesThemToo)
{
  Venue<TypeParam> v;
  v.admin(AdminAction::Halt);
  v.admin(AdminAction::ResumeAuction);
  EXPECT_EQ(v.send(market(1, SELL, 5)), (Log{waits(1, SELL, 5, 60)}));
  v.all(limit(2, BUY, 100, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 3, 2, 1, 0, 2), gone(1, 2, 3)}));
  v.expectSettled();
}

// Purchase and sale of the same size meet in the middle of nowhere: the only
// prices are those of the limit orders around them.
TYPED_TEST(VenueAuctionMarket, TheVolumeCountsAtEveryPrice)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(limit(1, SELL, 100, 4), limit(2, SELL, 102, 6), limit(3, SELL, 104, 5), limit(4, BUY, 101, 3),
        market(5, BUY, 10));
  // 4 trade at 100 and 101, 10 at 102 and 104, and 102 leaves nobody over.
  EXPECT_EQ(v.uncross(), (Log{trade(102, 4, 5, 1, 6), trade(102, 6, 5, 2)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 101", "ask 5 at 104"}));

  Venue<TypeParam> mirror;
  mirror.preOpen();
  mirror.all(limit(1, BUY, 104, 4), limit(2, BUY, 102, 6), limit(3, BUY, 100, 5), limit(4, SELL, 103, 3),
             market(5, SELL, 10));
  EXPECT_EQ(mirror.uncross(), (Log{trade(102, 4, 1, 5, 0, 6), trade(102, 6, 2, 5)}));
  EXPECT_EQ(mirror.depth(), (Log{"bid 5 at 100", "ask 3 at 103"}));
}

TYPED_TEST(VenueAuctionMarket, TheyGoAheadOfEveryPriceInTheOrderTheyCame)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(limit(1, BUY, 101, 4), limit(2, BUY, 102, 4), market(4, BUY, 4), market(3, BUY, 4),
        limit(5, SELL, 100, 10));
  EXPECT_EQ(v.uncross(),
            (Log{trade(102, 4, 4, 5, 0, 6), trade(102, 4, 3, 5, 0, 2), trade(102, 2, 2, 5, 2, 0)}));
  EXPECT_EQ(v.depth(), (Log{"bid 2 at 102", "bid 4 at 101"}));
}

// A limit order at the edge shares the level with the market orders and is the
// only one of them that names it.
TYPED_TEST(VenueAuctionMarket, ALimitOrderAtTheEdgeOfTheBandNamesItsPrice)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(limit(1, BUY, 140, 2), market(2, BUY, 3), market(3, SELL, 4));
  EXPECT_EQ(v.uncross(), (Log{trade(140, 2, 1, 3, 0, 2), trade(140, 2, 2, 3, 1), gone(2, 1, 2)}));

  Venue<TypeParam> mirror;
  mirror.preOpen();
  mirror.all(market(2, SELL, 3), limit(1, SELL, 60, 2), market(3, BUY, 4));
  EXPECT_EQ(mirror.uncross(), (Log{trade(60, 3, 3, 2, 1), trade(60, 1, 3, 1, 0, 1)}));
  EXPECT_EQ(mirror.depth(), (Log{"ask 1 at 60"}));
}

// ---- the choice of the price -----------------------------------------------

struct PriceCase
{
  const char* what;
  std::vector<NewOrder> orders;
  double price;  // 0 = nothing trades
  double volume;
};

template <class Book>
void expectClears(Venue<Book>& v, const PriceCase& c)
{
  SCOPED_TRACE(c.what);
  v.preOpen();
  for (const NewOrder& o : c.orders)
  {
    v.send(o);
  }
  v.uncross();
  double volume = 0;
  for (const auto& e : v.events)
  {
    if (const auto* t = std::get_if<Trade>(&e))
    {
      EXPECT_EQ(t->price.toDouble(), c.price);
      volume += t->quantity.toDouble();
    }
  }
  EXPECT_EQ(volume, c.volume);
  v.expectConserved();
}

TYPED_TEST(VenueAuctionMarket, ThePriceIsTheOneOfTheLargestVolumeThenTheSmallestImbalance)
{
  for (const PriceCase& c : {
           PriceCase{"volume", {limit(1, SELL, 100, 4), limit(2, SELL, 102, 6), market(3, BUY, 10)}, 102, 10},
           PriceCase{
               "volume, sales", {limit(1, BUY, 102, 4), limit(2, BUY, 100, 6), market(3, SELL, 10)}, 100, 10},
           // 99 would leave one over, 101 leaves four, but 101 trades more.
           PriceCase{"volume before imbalance",
                     {limit(1, SELL, 99, 2), limit(2, SELL, 101, 5), market(3, BUY, 3)},
                     101,
                     3},
           PriceCase{"imbalance", {limit(1, BUY, 101, 5), limit(2, BUY, 99, 5), market(3, SELL, 5)}, 101, 5},
           PriceCase{"imbalance, purchases",
                     {limit(1, SELL, 99, 5), limit(2, SELL, 101, 5), market(3, BUY, 5)},
                     99,
                     5},
           PriceCase{"the lowest of equals",
                     {limit(1, BUY, 102, 5), limit(2, SELL, 98, 5), market(3, BUY, 2), market(4, SELL, 2)},
                     98,
                     7},
           PriceCase{"no volume", {limit(1, BUY, 102, 5), market(2, BUY, 5)}, 0, 0},
       })
  {
    Venue<TypeParam> v;
    expectClears(v, c);
  }
}

TYPED_TEST(VenueAuctionMarket, TheLastTradeIsAPriceBetweenTheBestQuotes)
{
  const NewOrder buys = market(1, BUY, 5);
  const NewOrder sells = market(2, SELL, 5);
  for (const PriceCase& c : {
           PriceCase{"nobody names a price", {buys, sells}, 100, 5},
           PriceCase{"more is bought", {buys, market(2, SELL, 3)}, 100, 3},
           PriceCase{"more is sold", {market(1, BUY, 3), sells}, 100, 3},
           PriceCase{
               "between the quotes", {buys, sells, limit(3, BUY, 99, 5), limit(4, SELL, 101, 5)}, 100, 5},
           PriceCase{"above the only bid", {buys, sells, limit(3, BUY, 99, 5)}, 100, 5},
           PriceCase{"below the only ask", {buys, sells, limit(4, SELL, 101, 5)}, 100, 5},
           PriceCase{"less volume", {buys, limit(4, SELL, 101, 5)}, 101, 5},
           PriceCase{"less volume, sales", {sells, limit(3, BUY, 99, 5)}, 99, 5},
           // At 100 each of these four would leave nobody over.
           PriceCase{"under the best bid",
                     {sells, limit(3, BUY, 101, 5), limit(4, BUY, 99, 5), limit(5, SELL, 100.5, 5)},
                     99,
                     5},
           PriceCase{"over the best ask",
                     {buys, limit(3, SELL, 99, 5), limit(4, SELL, 101, 5), limit(5, BUY, 99.5, 5)},
                     99,
                     5},
           PriceCase{"at the best bid", {sells, limit(3, BUY, 100, 5)}, 100, 5},
           PriceCase{"at the best ask", {buys, limit(3, SELL, 100, 5)}, 100, 5},
           PriceCase{"no market order", {limit(3, BUY, 99, 5), limit(4, SELL, 101, 5)}, 0, 0},
       })
  {
    Venue<TypeParam> v;
    v.lastTradeAt(100);
    expectClears(v, c);
  }
}

TYPED_TEST(VenueAuctionMarket, ALastTradeOutsideTheBandIsNoPrice)
{
  for (const auto& [low, high] : {std::pair{101, 140}, std::pair{60, 99}})
  {
    SCOPED_TRACE(low);
    Venue<TypeParam> v;
    v.lastTradeAt(100);
    v.preOpen();
    v.all(bands(low, high), market(1, BUY, 5), market(2, SELL, 5));
    EXPECT_EQ(v.uncross(), (Log{gone(1, 5), gone(2, 5)}));
    v.expectSettled();
  }
  for (const auto& [low, high] : {std::pair{100, 140}, std::pair{60, 100}})
  {
    SCOPED_TRACE(low);
    Venue<TypeParam> v;
    v.lastTradeAt(100);
    v.preOpen();
    v.all(bands(low, high), market(1, BUY, 5), market(2, SELL, 5));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 5, 1, 2)}));
    v.expectSettled();
  }
  // Both orders still wait where the wider band had put them.
  for (const auto& [low, high] : {std::pair{101, 140}, std::pair{60, 99}})
  {
    SCOPED_TRACE(low);
    Venue<TypeParam> v;
    v.lastTradeAt(100);
    v.preOpen();
    v.all(market(1, BUY, 5), market(2, SELL, 5), bands(low, high));
    EXPECT_EQ(v.uncross(), (Log{gone(1, 5), gone(2, 5)}));
    v.expectSettled();
  }
}

// The band moved while the orders came, so that order 4 sells at 95 or better
// and order 1 at any price of the day. Volume and imbalance are the same at the
// only bid and at the last trade.
TYPED_TEST(VenueAuctionMarket, TheLastTradeGivesWayToAnEqualQuote)
{
  Venue<TypeParam> v;
  v.lastTradeAt(100);
  v.preOpen();
  v.all(market(1, SELL, 2), limit(2, BUY, 90, 3), market(3, BUY, 2), bands(95, 140), market(4, SELL, 3),
        bands(60, 140));
  EXPECT_EQ(v.uncross(), (Log{trade(90, 2, 3, 1), gone(4, 3)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 90"}));
}

TYPED_TEST(VenueAuctionMarket, TheLastTradeWinsWithMoreVolume)
{
  Venue<TypeParam> v;
  v.lastTradeAt(100);
  v.preOpen();
  v.all(market(1, SELL, 2), limit(2, BUY, 90, 3), market(3, BUY, 4), bands(95, 140), market(4, SELL, 9),
        bands(60, 140));
  // 90 leaves five over, the last trade seven.
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 3, 1, 2), trade(100, 2, 3, 4, 0, 7), gone(4, 7, 2)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 90"}));
}

TYPED_TEST(VenueAuctionMarket, WithNoPriceAndNoLastTradeNothingTrades)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), market(2, SELL, 5));
  EXPECT_EQ(v.uncross(), (Log{gone(1, 5), gone(2, 5)}));
  EXPECT_EQ(v.depth(), Log{});
  EXPECT_EQ(v.engine.tradesGenerated(), 0u);
  v.expectSettled();
}

// ---- what is left -----------------------------------------------------------

TYPED_TEST(VenueAuctionMarket, WhatIsLeftIsCanceledByAscendingId)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(9, BUY, 5), market(3, BUY, 5), market(6, BUY, 1), limit(4, SELL, 100, 2),
        limit(5, BUY, 99, 1));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 9, 4, 3), gone(3, 5), gone(6, 1), gone(9, 3, 2)}));
  EXPECT_EQ(v.depth(), (Log{"bid 1 at 99"}));
  EXPECT_EQ(v.engine.restingOrderCount(), 1u);
  EXPECT_EQ(v.send(CancelOrder{5, SYM, {}, 5}), (Log{gone(5, 1, 0, CancelReason::UserRequested)}));
  v.expectSettled();
  // Continuous trading does not meet any of it.
  EXPECT_EQ(v.send(limit(7, SELL, 99, 5)), (Log{waits(7, SELL, 5, 99)}));
}

TYPED_TEST(VenueAuctionMarket, AnIcebergIsCountedAndCanceledWithItsReserve)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(iceberg(market(1, SELL, 10), 2), limit(2, BUY, 100, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 2, 1, 1, 8), trade(100, 1, 2, 1, 0, 7), gone(1, 7, 3)}));
  v.expectSettled();

  // 6 of the 8 are in reserve, and without them 99 would leave nobody over.
  Venue<TypeParam> priced;
  priced.preOpen();
  priced.all(iceberg(market(1, SELL, 8), 2), limit(2, BUY, 101, 2), limit(3, BUY, 99, 6));
  EXPECT_EQ(priced.uncross(), (Log{trade(99, 2, 2, 1, 0, 6), trade(99, 2, 3, 1, 4, 4),
                                   trade(99, 2, 3, 1, 2, 2), trade(99, 2, 3, 1)}));
  priced.expectSettled();
}

// The reserve of a market iceberg is not a quote either: the level it leaves
// behind is empty.
TYPED_TEST(VenueAuctionMarket, AnIcebergNamesNoPrice)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(iceberg(market(1, SELL, 5), 2), iceberg(market(2, BUY, 5), 2));
  EXPECT_EQ(v.uncross(), (Log{gone(1, 5), gone(2, 5)}));
  v.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, LimitOrdersThatAreLeftStay)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(limit(1, BUY, 100, 5), limit(2, BUY, 98, 1), limit(3, SELL, 103, 1), market(4, SELL, 2));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 1, 4, 3)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 100", "bid 1 at 98", "ask 1 at 103"}));
  EXPECT_TRUE(v.reserved(1, QUOTE) == money(300));
  EXPECT_EQ(v.send(limit(5, SELL, 100, 1)), (Log{trade(100, 1, 1, 5, 2)}));
  v.expectConserved();
}

// An uncross that is run by hand ends the wait as well, and the auction goes on.
TYPED_TEST(VenueAuctionMarket, AnUncrossWithoutAChangeOfSessionCancelsThemToo)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(2, BUY, 5), market(1, SELL, 1), limit(3, SELL, 100, 2), limit(4, BUY, 90, 1));
  v.events.clear();
  v.engine.runAuction();
  EXPECT_EQ(v.log(), (Log{trade(100, 1, 2, 1, 4), trade(100, 2, 2, 3, 2), gone(2, 2, 3)}));
  EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::AuctionPreOpen);
  EXPECT_EQ(v.depth(), (Log{"bid 1 at 90"}));
  v.all(market(5, SELL, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(90, 1, 4, 5, 0, 2), gone(5, 2, 1)}));
  v.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, TwoAuctionsInARow)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), limit(2, SELL, 100, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 3, 1, 2, 2), gone(1, 2, 3)}));
  v.preOpen();
  EXPECT_EQ(v.uncross(), Log{});
  v.preOpen();
  v.all(market(3, SELL, 2), market(4, BUY, 4));
  // The first auction left its price behind.
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 4, 3, 2), gone(4, 2, 2)}));
  v.expectSettled();
}

// ---- where it waits ----------------------------------------------------------

TYPED_TEST(VenueAuctionMarket, ItWaitsAtTheEdgeOfTheBandAndIsFundedThere)
{
  Venue<TypeParam> v;
  v.preOpen();
  EXPECT_EQ(v.send(market(1, BUY, 5)), (Log{waits(1, BUY, 5, 140)}));
  EXPECT_EQ(v.send(market(2, SELL, 5)), (Log{waits(2, SELL, 5, 60)}));
  EXPECT_EQ(v.depth(), (Log{"bid 5 at 140", "ask 5 at 60"}));
  EXPECT_TRUE(v.reserved(1, QUOTE) == money(700));
  EXPECT_TRUE(v.reserved(2, BASE) == amountOf(qty(5)));
  // The price of a market order is ignored where there is a band.
  NewOrder priced = market(3, BUY, 1);
  priced.price = px(100);
  EXPECT_EQ(v.send(priced), (Log{waits(3, BUY, 1, 140)}));
  EXPECT_TRUE(v.reserved(3, QUOTE) == money(140));
  // 100 000 pay for 714 at 140.
  EXPECT_EQ(v.send(market(4, BUY, 715)), (Log{rejected(4, RejectReason::InsufficientFunds)}));
  EXPECT_EQ(v.send(market(4, BUY, 714)), Log{rejected(4, RejectReason::DuplicateClientOrderId)});
}

TYPED_TEST(VenueAuctionMarket, AWiderBandDoesNotMoveIt)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), market(2, SELL, 5), bands(52, 148), limit(3, SELL, 145, 5), limit(4, BUY, 55, 5));
  EXPECT_EQ(v.send(market(5, BUY, 1)), (Log{waits(5, BUY, 1, 148)}));
  EXPECT_EQ(v.send(market(6, SELL, 2)), (Log{waits(6, SELL, 2, 52)}));
  // Of the two sales only the late one goes down to 55, and of the two
  // purchases only the late one would go up to 145.
  EXPECT_EQ(v.uncross(), (Log{trade(55, 1, 5, 6, 0, 1), trade(55, 1, 1, 6, 4), gone(1, 4, 1), gone(2, 5)}));
  EXPECT_EQ(v.depth(), (Log{"bid 5 at 55", "ask 5 at 145"}));
}

TYPED_TEST(VenueAuctionMarket, TheEdgeItWaitsAtIsTheWorstItGets)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), bands(52, 148), limit(2, SELL, 145, 5));
  EXPECT_EQ(v.uncross(), (Log{gone(1, 5)}));
  v.preOpen();
  v.all(CancelOrder{2, SYM, {}, 2}, bands(60, 140), market(3, SELL, 5), bands(52, 148), limit(4, BUY, 55, 5));
  EXPECT_EQ(v.uncross(), (Log{gone(3, 5)}));
  EXPECT_EQ(v.depth(), (Log{"bid 5 at 55"}));
}

struct EdgeCase
{
  const char* what;
  double low, high;
  double tick;
  double lowest, highest;
};

TEST(VenueAuctionMarketLadder, TheEdgeIsTheFarthestLevelTheBandAllows)
{
  for (const EdgeCase& e : {
           EdgeCase{"on the grid", 60, 140, 0.01, 60, 140},
           EdgeCase{"the whole ladder", 50, 149.99, 0.01, 50, 149.99},
           EdgeCase{"off the grid", 60.2, 139.8, 0.5, 60.5, 139.5},
           EdgeCase{"wider than the ladder", 10, 500, 0.01, 50, 149.99},
           EdgeCase{"one above the ladder", 49.99, 150, 0.01, 50, 149.99},
           EdgeCase{"no lower end", 0, 140, 0.01, 50, 140},
           EdgeCase{"no upper end", 60, 0, 0.01, 60, 149.99},
           EdgeCase{"no band", 0, 0, 0.01, 50, 149.99},
       })
  {
    SCOPED_TRACE(e.what);
    SymbolConfig c = cfg();
    c.minPrice = px(e.low);
    c.maxPrice = px(e.high);
    Venue<LadderBook> v(c, Funds::None, Grid{50, e.tick, static_cast<int32_t>(100 / e.tick + 0.5)});
    v.preOpen();
    EXPECT_EQ(v.send(market(1, BUY, 5)), (Log{waits(1, BUY, 5, e.highest)}));
    EXPECT_EQ(v.send(market(2, SELL, 3)), (Log{waits(2, SELL, 3, e.lowest)}));
    v.all(limit(3, SELL, 100, 1));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 3, 1, 2, 2), trade(100, 1, 1, 3, 1), gone(1, 1, 4)}));
    EXPECT_EQ(v.depth(), Log{});
  }
}

// A band with no level of the ladder in it leaves the order nowhere to wait.
// The levels go from 50 to 149. The last two bands end between two levels.
TEST(VenueAuctionMarketLadder, ABandBesideTheLadderRefusesIt)
{
  for (const auto& [low, high, side] : {std::tuple{10.0, 40.0, BUY}, std::tuple{160.0, 200.0, SELL},
                                        std::tuple{10.0, 49.5, BUY}, std::tuple{149.5, 200.0, SELL}})
  {
    SCOPED_TRACE(low);
    SymbolConfig c = cfg();
    c.minPrice = px(low);
    c.maxPrice = px(high);
    Venue<LadderBook> v(c, Funds::Ledger, Grid{50, 1, 100});
    v.preOpen();
    EXPECT_EQ(v.send(market(1, side, 5)), (Log{rejected(1, RejectReason::InvalidPrice)}));
    EXPECT_EQ(v.uncross(), Log{});
    v.expectSettled();
  }
}

// The price it waits at is the price it is funded at.
TEST(VenueAuctionMarketLadder, APurchaseIsFundedAtTheLevelItWaitsAt)
{
  SymbolConfig c = cfg();
  c.maxPrice = px(500);
  Venue<LadderBook> v(c);
  v.preOpen();
  EXPECT_EQ(v.send(market(1, BUY, 5)), (Log{waits(1, BUY, 5, 149.99)}));
  EXPECT_EQ(static_cast<double>(v.reserved(1, QUOTE)) / 1e8, 149.99 * 5);
  // 100 000 pay for 600 at 149.99.
  EXPECT_EQ(v.send(market(2, BUY, 600)), (Log{waits(2, BUY, 600, 149.99)}));
}

// A perpetual is margined at that price on either side.
TEST(VenueAuctionMarketLadder, APerpIsMarginedAtTheHighestLevel)
{
  SymbolConfig c = perp();
  c.maxPrice = px(500);
  for (const Side side : {BUY, SELL})
  {
    Venue<LadderBook> v(c);
    v.preOpen();
    v.all(market(1, side, 5));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(74.995));
  }
}

// Outside an auction nothing waits, and the band is the bound as before.
TEST(VenueAuctionMarketLadder, InContinuousTradingAPurchaseIsFundedAtTheTopOfTheBand)
{
  SymbolConfig c = cfg();
  c.maxPrice = px(500);
  Venue<LadderBook> v(c);
  v.all(limit(2, SELL, 100, 300));
  EXPECT_EQ(v.send(market(1, BUY, 201)), (Log{rejected(1, RejectReason::InsufficientFunds)}));
  EXPECT_EQ(v.send(market(3, BUY, 200)), (Log{trade(100, 200, 3, 2, 0, 100)}));
}

TEST(VenueAuctionMarketLadder, WithNoBandAPurchaseIsFundedAtTheLevelItWaitsAt)
{
  Venue<LadderBook> v(noBand());
  v.preOpen();
  NewOrder o = market(1, BUY, 600);
  o.price = px(500);
  EXPECT_EQ(v.send(o), (Log{waits(1, BUY, 600, 149.99)}));
  EXPECT_TRUE(v.reserved(1, QUOTE) == money(89994));
  v.all(limit(2, SELL, 149.99, 600));
  EXPECT_EQ(v.uncross(), (Log{trade(149.99, 600, 1, 2)}));
  v.expectSettled();
}

// ---- no band -------------------------------------------------------------------

TYPED_TEST(VenueAuctionMarket, WithNoBandASaleTakesAnyPrice)
{
  const double lowest = std::is_same_v<TypeParam, LadderBook> ? 50 : 0;
  Venue<TypeParam> v(noBand());
  v.preOpen();
  EXPECT_EQ(v.send(market(1, SELL, 5)), (Log{waits(1, SELL, 5, lowest)}));
  EXPECT_TRUE(v.reserved(1, BASE) == amountOf(qty(5)));
  v.all(limit(2, BUY, 50.01, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(50.01, 3, 2, 1, 0, 2), gone(1, 2, 3)}));
  v.expectSettled();

  // Whatever price it carries.
  Venue<TypeParam> w(noBand());
  w.preOpen();
  NewOrder priced = market(1, SELL, 5);
  priced.price = px(110);
  EXPECT_EQ(w.send(priced), (Log{waits(1, SELL, 5, lowest)}));
}

TYPED_TEST(VenueAuctionMarket, WithNoBandAPurchaseWaitsAtThePriceItCarries)
{
  for (const double ask : {104.0, 105.0, 105.01})
  {
    SCOPED_TRACE(ask);
    Venue<TypeParam> v(noBand());
    v.preOpen();
    NewOrder o = market(1, BUY, 5);
    o.price = px(105);
    EXPECT_EQ(v.send(o), (Log{waits(1, BUY, 5, 105)}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(525));
    v.all(limit(2, SELL, ask, 3));
    EXPECT_EQ(v.uncross(), ask > 105 ? (Log{gone(1, 5)}) : (Log{trade(ask, 3, 1, 2, 2), gone(1, 2, 3)}));
    v.send(MassCancel{2, SYM});
    v.expectSettled();
  }
}

// The price it carries bounds it and is not a price it names.
TYPED_TEST(VenueAuctionMarket, ThePriceAPurchaseCarriesIsNoCandidate)
{
  Venue<TypeParam> v(noBand());
  v.preOpen();
  NewOrder o = market(1, BUY, 5);
  o.price = px(105);
  v.all(o, market(2, SELL, 5));
  EXPECT_EQ(v.uncross(), (Log{gone(1, 5), gone(2, 5)}));
  v.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, WithNoBandAPurchaseWithNoPriceCannotBeFunded)
{
  Venue<TypeParam> v(noBand());
  v.preOpen();
  EXPECT_EQ(v.send(market(1, BUY, 5)), (Log{rejected(1, RejectReason::InsufficientFunds)}));
  EXPECT_EQ(v.depth(), Log{});
  v.all(limit(2, SELL, 100, 5));
  EXPECT_EQ(v.uncross(), Log{});
  v.send(MassCancel{2, SYM});
  v.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, WithNoBandAndNoLedgerAPurchasePaysAnyPriceAndGoesFirst)
{
  const double rests = std::is_same_v<TypeParam, LadderBook> ? 149.99 : 0;
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  EXPECT_EQ(v.send(market(4, BUY, 3)), (Log{waits(4, BUY, 3, rests)}));
  v.all(limit(2, BUY, 120, 3), market(1, BUY, 3), market(5, BUY, 1), limit(3, SELL, 130, 5));
  EXPECT_EQ(v.uncross(), (Log{trade(130, 3, 4, 3, 0, 2), trade(130, 2, 1, 3, 1), gone(1, 1, 2), gone(5, 1)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 120"}));

  // They take the place of the best bid at a price it would pay as well.
  Venue<TypeParam> w(noBand(), Funds::None);
  w.preOpen();
  w.all(limit(2, BUY, 120, 3), market(1, BUY, 3), limit(3, SELL, 110, 4));
  EXPECT_EQ(w.uncross(), (Log{trade(110, 3, 1, 3, 0, 1), trade(110, 1, 2, 3, 2)}));
}

// The second order carries a price nothing trades at. That is its own affair.
TYPED_TEST(VenueAuctionMarket, APurchaseAtAnyPriceIsNotHeldUpByOneBelowZero)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  NewOrder belowZero = market(2, BUY, 5);
  belowZero.price = px(-5);
  v.all(market(1, BUY, 5), belowZero, limit(3, SELL, 100, 5));
  const Log said = v.uncross();
  ASSERT_FALSE(said.empty());
  EXPECT_EQ(said.front(), trade(100, 5, 1, 3));
}

// On either book, with a ledger or without one.
TYPED_TEST(VenueAuctionMarket, WithNoBandAPriceBelowZeroIsNoPrice)
{
  const double rests = std::is_same_v<TypeParam, LadderBook> ? 149.99 : 0;
  for (const double carried : {0.0, -5.0})
  {
    SCOPED_TRACE(carried);
    NewOrder o = market(1, BUY, 5);
    o.price = px(carried);
    Venue<TypeParam> v(noBand(), Funds::None);
    v.preOpen();
    EXPECT_EQ(v.send(o), (Log{waits(1, BUY, 5, rests)}));
    v.all(limit(2, SELL, 100, 3));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 3, 1, 2, 2), gone(1, 2, 3)}));

    Venue<TypeParam> funded(noBand());
    funded.preOpen();
    EXPECT_EQ(funded.send(o), (Log{rejected(1, RejectReason::InsufficientFunds)}));
    funded.expectSettled();
  }
}

// A peg can end up at zero or below it, next to a purchase at any price: here it
// follows the best sale at a distance of about its whole price. Only the
// purchase buys.
TYPED_TEST(VenueAuctionMarket, APegAtZeroOrBelowIsNoPurchaseAtAnyPrice)
{
  for (const double offset : {-100.0, -101.0})
  {
    SCOPED_TRACE(offset);
    Venue<TypeParam> v(noBand(), Funds::None);
    v.preOpen();
    v.all(limit(5, SELL, 140, 1), pegged(2, BUY, PegRef::Bid, offset, 3), market(4, BUY, 2));
    const Log said = v.send(limit(3, SELL, 100, 4));
    if (!std::is_same_v<TypeParam, LadderBook>)  // which has no such level
    {
      EXPECT_EQ(said, (Log{waits(3, SELL, 4, 100), amended(2, 100 + offset, 3, false)}));
    }
    EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 4, 3, 0, 2)}));
  }
}

// At 100 there are 5 to sell, at 110 there are 10, and it takes all of them.
TYPED_TEST(VenueAuctionMarket, TheReserveOfAnIcebergAtAnyPriceCountsForThePrice)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  v.all(iceberg(market(1, BUY, 10), 5), limit(2, SELL, 100, 5), limit(3, SELL, 110, 5));
  EXPECT_EQ(v.uncross(), (Log{trade(110, 5, 1, 2, 5), trade(110, 5, 1, 3)}));
  EXPECT_EQ(v.depth(), Log{});
}

// It shows a new peak and goes behind the others, as on any level of the book.
TYPED_TEST(VenueAuctionMarket, AnIcebergAtAnyPriceGivesUpItsTurnWithItsPeak)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  v.all(iceberg(market(1, BUY, 6), 2), market(2, BUY, 2), limit(3, SELL, 100, 1), limit(4, SELL, 100, 4));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 1, 1, 3, 5), trade(100, 1, 1, 4, 4, 3), trade(100, 2, 2, 4, 0, 1),
                              trade(100, 1, 1, 4, 3), gone(1, 3, 3)}));
  EXPECT_EQ(v.depth(), Log{});
}

// Behind the other purchases at any price, not behind the limit orders.
TYPED_TEST(VenueAuctionMarket, AnIcebergAtAnyPriceStaysAheadOfTheLimitOrders)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  v.all(iceberg(market(1, BUY, 6), 2), limit(2, BUY, 120, 3), limit(3, SELL, 100, 4));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 1, 3, 4, 2), trade(100, 2, 1, 3, 2), gone(1, 2, 4)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 120"}));
}

// What self-trade prevention cuts comes off the reserve, and the order keeps its
// place, as its report says.
TYPED_TEST(VenueAuctionMarket, AnIcebergAtAnyPriceKeepsItsTurnInSelfTradePrevention)
{
  const double rests = std::is_same_v<TypeParam, LadderBook> ? 149.99 : 0;
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  NewOrder own = iceberg(market(1, BUY, 6, 3), 2);
  own.stp = STPMode::Decrement;
  v.all(own, market(2, BUY, 2), limit(3, SELL, 100, 3), limit(4, SELL, 100, 1));
  EXPECT_EQ(v.uncross(), (Log{amended(1, rests, 4, true), amended(3, 100, 1, true), amended(1, rests, 3, true),
                              gone(3, 1, 0, CancelReason::SelfTradePrevention), trade(100, 1, 1, 4, 2),
                              gone(1, 2, 1), gone(2, 2)}));
  EXPECT_EQ(v.depth(), Log{});
}

TYPED_TEST(VenueAuctionMarket, SelfTradePreventionHandsTheTurnToTheNextAtAnyPrice)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  NewOrder own = market(1, BUY, 5, 3);
  own.stp = STPMode::CancelNewest;
  v.all(own, market(2, BUY, 4), limit(4, BUY, 101, 6), limit(3, SELL, 100, 7));
  EXPECT_EQ(v.uncross(), (Log{gone(1, 5, 0, CancelReason::SelfTradePrevention), trade(100, 4, 2, 3, 0, 3),
                              trade(100, 3, 4, 3, 3)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 101"}));
}

TYPED_TEST(VenueAuctionMarket, APurchaseAtAnyPriceClearsAtTheLastTradeWhenNobodyNamesOne)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.lastTradeAt(100);
  v.preOpen();
  v.all(market(1, BUY, 5), market(2, BUY, 5), market(3, SELL, 6));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 5, 1, 3, 0, 1), trade(100, 1, 2, 3, 4), gone(2, 4, 1)}));
  EXPECT_EQ(v.depth(), Log{});
}

// ---- amends ------------------------------------------------------------------

TYPED_TEST(VenueAuctionMarket, ADecreaseKeepsItsPlaceAndItStaysAMarketOrder)
{
  for (const double price : {SAME_PRICE, 140.0})
  {
    SCOPED_TRACE(price);
    Venue<TypeParam> v;
    v.preOpen();
    v.all(market(1, BUY, 5), market(2, BUY, 5));
    EXPECT_EQ(v.send(amend(1, price, 3)), (Log{amended(1, 140, 3, true)}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(420));
    v.all(limit(3, SELL, 100, 2));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 1, 3, 1), gone(1, 1, 2), gone(2, 5)}));
    v.expectSettled();
  }
}

TYPED_TEST(VenueAuctionMarket, AnIncreaseLosesItsPlaceAndItStaysAMarketOrder)
{
  for (const double price : {SAME_PRICE, 140.0})
  {
    SCOPED_TRACE(price);
    Venue<TypeParam> v;
    v.preOpen();
    v.all(market(1, BUY, 5), market(2, BUY, 1));
    EXPECT_EQ(v.send(amend(1, price, 6)), (Log{amended(1, 140, 6, false)}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(840));
    v.all(limit(3, SELL, 100, 2));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 1, 2, 3, 0, 1), trade(100, 1, 1, 3, 5), gone(1, 5, 1)}));
    v.expectSettled();
  }
}

TYPED_TEST(VenueAuctionMarket, AnIncreaseGoesToTheEdgeOfTheBandOfTheDay)
{
  for (const auto& [low, high] : {std::pair{52.0, 148.0}, std::pair{95.0, 105.0}})
  {
    SCOPED_TRACE(low);
    Venue<TypeParam> v;
    v.preOpen();
    v.all(market(1, BUY, 5), market(2, SELL, 5), bands(low, high));
    // Less of it asks for nothing new, so the order stays where it was.
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 4)), (Log{amended(1, 140, 4, true)}));
    EXPECT_EQ(v.send(amend(2, SAME_PRICE, 4)), (Log{amended(2, 60, 4, true)}));
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 6)), (Log{amended(1, high, 6, false)}));
    EXPECT_EQ(v.send(amend(2, SAME_PRICE, 6)), (Log{amended(2, low, 6, false)}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(6 * high));
    EXPECT_TRUE(v.reserved(2, BASE) == amountOf(qty(6)));
    v.all(limit(3, SELL, high, 1));
    EXPECT_EQ(v.uncross(), (Log{trade(high, 6, 1, 2)}));
    EXPECT_EQ(v.depth(), (Log{"ask 1 at " + num(high)}));
  }
}

// The ladder goes from 50 to 149.99. A purchase waits at the upper end of the
// band and a sale at the lower one.
struct MovedBand
{
  Side side;
  double low, high;
  double waitedAt, edge;
};
constexpr MovedBand BESIDE_THE_LADDER[] = {{BUY, 10, 40, 140, 40}, {SELL, 160, 200, 60, 160}};

TYPED_TEST(VenueAuctionMarket, AnIncreaseWithNoLevelToWaitAtChangesNothing)
{
  for (const MovedBand& b : BESIDE_THE_LADDER)
  {
    for (const double price : {SAME_PRICE, b.waitedAt})
    {
      for (const double shown : {0.0, 2.0})
      {
        SCOPED_TRACE((b.side == BUY ? "buy at " : "sell at ") + num(price) + ", peak " + num(shown));
        const bool buys = b.side == BUY;
        const AssetId asset = buys ? QUOTE : BASE;
        const auto heldFor = [&](double size, double at)
        { return buys ? money(size * at) : amountOf(qty(size)); };
        Venue<TypeParam> v;
        v.preOpen();
        v.all(iceberg(market(1, b.side, 5), shown), market(2, b.side, 5), limit(3, buys ? SELL : BUY, 100, 2),
              bands(b.low, b.high));
        if constexpr (!std::is_same_v<TypeParam, LadderBook>)
        {
          EXPECT_EQ(v.send(amend(1, price, 6)), (Log{amended(1, b.edge, 6, false)}));
          EXPECT_TRUE(v.reserved(1, asset) == heldFor(6, b.edge));
          continue;
        }
        const Log before = v.depth();
        const Amount free = v.ledger.available(1, asset);
        EXPECT_EQ(v.send(amend(1, price, 6)), (Log{notAmended(1, RejectReason::InvalidPrice)}));
        EXPECT_EQ(v.depth(), before);
        EXPECT_TRUE(v.reserved(1, asset) == heldFor(5, b.waitedAt));
        EXPECT_TRUE(v.ledger.available(1, asset) == free);
        // Still ahead of order 2, and still a market order.
        EXPECT_EQ(v.uncross(), (Log{buys ? trade(100, 2, 1, 3, 3) : trade(100, 2, 3, 1, 0, 3), gone(1, 3, 2),
                                    gone(2, 5)}));
        v.expectSettled();
      }
    }
  }
}

TYPED_TEST(VenueAuctionMarket, ADecreaseNeedsNoLevelToWaitAt)
{
  for (const MovedBand& b : BESIDE_THE_LADDER)
  {
    for (const double size : {5.0, 4.0})
    {
      SCOPED_TRACE((b.side == BUY ? "buy " : "sell ") + num(size));
      const bool buys = b.side == BUY;
      Venue<TypeParam> v;
      v.preOpen();
      v.all(market(1, b.side, 5), market(2, b.side, 5), limit(3, buys ? SELL : BUY, 100, 3), bands(b.low, b.high));
      EXPECT_EQ(v.send(amend(1, SAME_PRICE, size)), (Log{amended(1, b.waitedAt, size, true)}));
      EXPECT_TRUE(v.reserved(1, buys ? QUOTE : BASE) == (buys ? money(140 * size) : amountOf(qty(size))));
      EXPECT_EQ(v.uncross(), (Log{buys ? trade(100, 3, 1, 3, size - 3) : trade(100, 3, 3, 1, 0, size - 3),
                                  gone(1, size - 3, 3), gone(2, 5)}));
      v.expectSettled();
    }
  }
}

// The band reaches past the end of the ladder, or its end is between two levels.
TYPED_TEST(VenueAuctionMarket, AnIncreaseGoesToTheFarthestLevelOfAMovedBand)
{
  constexpr bool LADDER = std::is_same_v<TypeParam, LadderBook>;
  for (const auto& [b, tick, level] :
       {std::tuple{MovedBand{BUY, 100, 500, 140, 500}, 0.01, 149.99},
        std::tuple{MovedBand{SELL, 10, 100, 60, 10}, 0.01, 50.0},
        std::tuple{MovedBand{BUY, 40, 50.5, 140, 50.5}, 1.0, 50.0},
        std::tuple{MovedBand{SELL, 148.5, 200, 60, 148.5}, 1.0, 149.0}})
  {
    SCOPED_TRACE(num(b.low) + " to " + num(b.high));
    Venue<TypeParam> v(cfg(), Funds::Ledger, Grid{50, tick, static_cast<int32_t>(100 / tick + 0.5)});
    v.preOpen();
    v.all(market(1, b.side, 5), bands(b.low, b.high));
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 6)), (Log{amended(1, LADDER ? level : b.edge, 6, false)}));
  }
}

TYPED_TEST(VenueAuctionMarket, AnIcebergIsAmendedAsAWholeAndKeepsItsPeak)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(iceberg(market(1, SELL, 10), 2));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 7)), (Log{amended(1, 60, 7, true)}));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 9)), (Log{amended(1, 60, 9, false)}));
  v.all(limit(2, BUY, 100, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 2, 1, 1, 7), trade(100, 1, 2, 1, 0, 6), gone(1, 6, 3)}));
  v.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, AnAmendToAnotherPriceMakesItALimitOrder)
{
  for (const double size : {4.0, 5.0, 6.0})
  {
    SCOPED_TRACE(size);
    Venue<TypeParam> v;
    v.preOpen();
    v.all(market(1, BUY, 5));
    EXPECT_EQ(v.send(amend(1, 100, size)), (Log{amended(1, 100, size, false)}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(100 * size));
    v.all(market(2, SELL, 3));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 3, 1, 2, size - 3)}));
    EXPECT_EQ(v.depth(), (Log{"bid " + num(size - 3) + " at 100"}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(100 * (size - 3)));
    v.expectConserved();
  }
}

// It does not turn back when it is priced where the market orders wait.
TYPED_TEST(VenueAuctionMarket, ALimitOrderIsNoMarketOrderAtTheEdge)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), amend(1, 100, 5), amend(1, 140, 5), amend(1, SAME_PRICE, 6), market(2, SELL, 4));
  EXPECT_EQ(v.uncross(), (Log{trade(140, 4, 1, 2, 2)}));
  EXPECT_EQ(v.depth(), (Log{"bid 2 at 140"}));
}

TYPED_TEST(VenueAuctionMarket, AnAmendLeavesALimitOrderAtItsPrice)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), limit(2, BUY, 100, 5));
  EXPECT_EQ(v.send(amend(2, SAME_PRICE, 6)), (Log{amended(2, 100, 6, false)}));
  EXPECT_EQ(v.send(amend(2, 100, 7)), (Log{amended(2, 100, 7, false)}));
  v.all(bands(110, 140));
  EXPECT_EQ(v.send(amend(2, SAME_PRICE, 8)), (Log{notAmended(2, RejectReason::InvalidPrice)}));
  EXPECT_EQ(v.depth(), (Log{"bid 5 at 140", "bid 7 at 100"}));
}

TYPED_TEST(VenueAuctionMarket, AnAmendToAPriceIsHeldToWhatANewLimitOrderIs)
{
  SymbolConfig c = cfg();
  c.maxOrderNotional = Volume::fromDouble(600);
  c.lotSize = qty(1);
  for (const auto& [price, size, why] : {std::tuple{100.005, 5.0, RejectReason::TickSizeViolation},
                                         std::tuple{140.01, 1.0, RejectReason::InvalidPrice},
                                         std::tuple{59.99, 5.0, RejectReason::InvalidPrice},
                                         std::tuple{100.0, 7.0, RejectReason::OrderTooLarge},
                                         std::tuple{100.0, 4.5, RejectReason::LotSizeViolation}})
  {
    SCOPED_TRACE(price);
    Venue<TypeParam> v(c);
    v.preOpen();
    v.all(market(1, BUY, 5));
    EXPECT_EQ(v.send(limit(2, BUY, price, size)), (Log{rejected(2, why)}));
    EXPECT_EQ(v.send(amend(1, price, size)), (Log{notAmended(1, why)}));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(700));
    // Refused, it is the market order it was.
    v.all(limit(3, SELL, 101, 1));
    EXPECT_EQ(v.uncross(), (Log{trade(101, 1, 1, 3, 4), gone(1, 4, 1)}));
    v.expectSettled();
  }
}

// The limits on a price say nothing about an order that has none.
TYPED_TEST(VenueAuctionMarket, AnIncreaseIsHeldToWhatANewMarketOrderIs)
{
  SymbolConfig c = cfg();
  c.maxOrderNotional = Volume::fromDouble(600);
  c.maxOrderQty = qty(8);
  Venue<TypeParam> v(c);
  v.preOpen();
  v.all(market(1, BUY, 5), bands(60, 120));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 9)), (Log{notAmended(1, RejectReason::OrderTooLarge)}));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 8)), (Log{amended(1, 120, 8, false)}));
  EXPECT_EQ(v.uncross(), (Log{gone(1, 8)}));
  v.expectSettled();
}

// The gateway enters an order under the name its client gives it.
NewOrder fromFix(NewOrder o)
{
  o.clientOrderId = o.id;
  return o;
}

std::string fixReplace(OrderId id, double whole, const std::string& price)
{
  std::string body;
  const auto add = [&](int tag, const std::string& value)
  { body += std::to_string(tag) + "=" + value + FixCodec::SOH; };
  add(35, "G");
  add(41, std::to_string(id));
  add(55, "1");
  add(1, std::to_string(id));
  add(54, "1");
  add(40, price.empty() ? "1" : "2");
  add(38, num(whole));
  if (!price.empty())
  {
    add(44, price);
  }
  return FixCodec::frame(body);
}

TYPED_TEST(VenueAuctionMarket, AFixReplaceWithoutAPriceLeavesItAMarketOrder)
{
  for (const double size : {4.0, 6.0})
  {
    SCOPED_TRACE(size);
    Venue<TypeParam> v;
    v.preOpen();
    v.all(fromFix(market(1, BUY, 5)));
    const auto c = FixCodec::decode(SymbolScales{}, fixReplace(1, size, ""));
    ASSERT_TRUE(c.has_value());
    EXPECT_EQ(v.send(*c), (Log{amended(1, 140, size, size < 5)}));
    v.all(limit(2, SELL, 100, 1));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 1, 1, 2, size - 1), gone(1, size - 1, 1)}));
    v.expectSettled();
  }
}

TYPED_TEST(VenueAuctionMarket, AFixReplaceWithAPriceMakesItALimitOrder)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(fromFix(market(1, BUY, 5)));
  const auto c = FixCodec::decode(SymbolScales{}, fixReplace(1, 5, "100"));
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(v.send(*c), (Log{amended(1, 100, 5, false)}));
  v.all(market(2, SELL, 1));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 1, 1, 2, 4)}));
  EXPECT_EQ(v.depth(), (Log{"bid 4 at 100"}));
}

TYPED_TEST(VenueAuctionMarket, APurchaseAtAnyPriceIsAmendedLikeTheOthers)
{
  const double rests = std::is_same_v<TypeParam, LadderBook> ? 149.99 : 0;
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  v.all(market(1, BUY, 5), market(2, BUY, 5), market(3, BUY, 5));
  EXPECT_EQ(v.send(amend(1, SAME_PRICE, 4)), (Log{amended(1, rests, 4, true)}));
  EXPECT_EQ(v.send(amend(2, SAME_PRICE, 6)), (Log{amended(2, rests, 6, false)}));
  v.all(limit(4, SELL, 130, 10));
  EXPECT_EQ(v.uncross(), (Log{trade(130, 4, 1, 4, 0, 6), trade(130, 5, 3, 4, 0, 1), trade(130, 1, 2, 4, 5),
                              gone(2, 5, 1)}));

  Venue<TypeParam> w(noBand(), Funds::None);
  w.preOpen();
  w.all(market(1, BUY, 5));
  EXPECT_EQ(w.send(amend(1, 100, 5)), (Log{amended(1, 100, 5, false)}));
  w.all(market(2, SELL, 1));
  EXPECT_EQ(w.uncross(), (Log{trade(100, 1, 1, 2, 4)}));
  EXPECT_EQ(w.depth(), (Log{"bid 4 at 100"}));
}

// ---- who looks at the best price -----------------------------------------------

TYPED_TEST(VenueAuctionMarket, APegFollowsTheBestLimitOrder)
{
  struct Case
  {
    NewOrder peg;
    double price;     // with the market 99 to 101
    double followed;  // with 99.5 to 101 for a purchase, 99 to 100.5 for a sale
  };
  for (const Case& c : {Case{pegged(5, BUY, PegRef::Bid, -1, 1), 98, 98.5},
                        Case{pegged(5, SELL, PegRef::Ask, 1, 1), 102, 101.5},
                        Case{pegged(5, BUY, PegRef::Mid, -0.5, 1), 99.5, 99.75},
                        Case{pegged(5, SELL, PegRef::Mid, 0.5, 1), 100.5, 100.25}})
  {
    for (const bool before : {false, true})
    {
      SCOPED_TRACE(num(c.price) + (before ? ", they wait already" : ", they come later"));
      const Side side = c.peg.side;
      Venue<TypeParam> v;
      v.preOpen();
      v.all(limit(1, BUY, 99, 1), limit(2, SELL, 101, 1));
      if (before)
      {
        v.all(market(3, BUY, 5), market(4, SELL, 5));
      }
      EXPECT_EQ(v.send(c.peg), (Log{waits(5, side, 1, c.price)}));
      if (!before)
      {
        EXPECT_EQ(v.send(market(3, BUY, 5)), (Log{waits(3, BUY, 5, 140)}));
        EXPECT_EQ(v.send(market(4, SELL, 5)), (Log{waits(4, SELL, 5, 60)}));
      }
      const double quote = side == BUY ? 99.5 : 100.5;
      EXPECT_EQ(v.send(limit(6, side, quote, 1)),
                (Log{waits(6, side, 1, quote), amended(5, c.followed, 1, false)}));
    }
  }
}

// A side with nothing but market orders is a side with no price.
TYPED_TEST(VenueAuctionMarket, APegWithNoLimitOrderToFollowSeesAnEmptySide)
{
  for (const auto& [ref, side] : {std::pair{PegRef::Bid, BUY}, std::pair{PegRef::Ask, SELL},
                                  std::pair{PegRef::Mid, BUY}, std::pair{PegRef::Mid, SELL}})
  {
    for (const std::optional<Side> quoted : {std::optional<Side>{}, std::optional{BUY}, std::optional{SELL}})
    {
      SCOPED_TRACE(std::to_string(static_cast<int>(ref)) + (side == BUY ? " buy" : " sell"));
      Log said[2];
      for (const bool waiting : {false, true})
      {
        Venue<TypeParam> v;
        v.lastTradeAt(97);
        v.preOpen();
        if (quoted)
        {
          v.all(limit(1, *quoted, 101, 1));
        }
        if (waiting)
        {
          v.all(market(3, BUY, 5), market(4, SELL, 5));
        }
        said[waiting] = v.send(pegged(5, side, ref, 0, 1));
      }
      EXPECT_EQ(said[0], said[1]);
    }
  }
}

// The peg has lost the quote it followed, and nobody else names a price.
TYPED_TEST(VenueAuctionMarket, APegWithNothingToFollowIsNoPrice)
{
  Venue<TypeParam> v(noBand(), Funds::None);
  v.preOpen();
  v.all(limit(1, BUY, 99, 5), pegged(2, BUY, PegRef::Bid, 0, 3), market(3, SELL, 10));
  v.send(CancelOrder{.id = 1, .symbol = SYM, .accountId = 1});
  EXPECT_EQ(v.uncross(), (Log{gone(3, 10)}));
}

// The limit order leaves the hold where the market is: at 100, between the
// quotes, whoever waits at the edges of the band.
TYPED_TEST(VenueAuctionMarket, TheLastLookReferenceIsTheMiddleOfTheLimitOrders)
{
  for (const Side side : {BUY, SELL})
  {
    SymbolConfig c = cfg();
    c.lastLookToleranceRaw = px(1).raw();
    Venue<TypeParam> v(c);
    NewOrder maker = limit(1, SELL, 101, 5);
    maker.lastLook = true;
    NewOrder taker = limit(3, BUY, 101, 2);
    taker.tif = TimeInForce::IOC;
    v.all(maker, limit(2, BUY, 99, 5), taker);
    ASSERT_EQ(v.engine.openHolds(), 1u);
    v.preOpen();
    v.all(market(4, side, 5));
    EXPECT_EQ(v.send(LastLookDecision{1, SYM, true, {}, 1}), (Log{trade(101, 2, 3, 1, 0, 3)}));
    EXPECT_EQ(v.engine.toleranceRejectedHolds(), 0u);
  }
}

// ---- the wait is state ---------------------------------------------------------

// An auction with one of everything in it.
template <class Book>
void collect(Venue<Book>& v)
{
  v.lastTradeAt(100);
  v.preOpen();
  NewOrder dated = market(8, SELL, 1);
  dated.tif = TimeInForce::GTD;
  dated.expiryNs = SeqNanos::fromRaw(1'000'000);
  v.all(market(3, BUY, 4), iceberg(market(2, SELL, 9), 2), limit(1, BUY, 140, 1), limit(4, SELL, 60, 1),
        market(5, BUY, 2), amend(5, 99, 3), market(6, SELL, 2), amend(6, SAME_PRICE, 3), market(7, BUY, 5),
        CancelOrder{7, SYM, {}, 7}, dated, limit(9, SELL, 101, 2));
}

using Split = std::map<std::pair<uint64_t, AssetId>, std::pair<double, double>>;

Split split(const Ledger& l)
{
  Split out;
  l.forEachBalanceSplit([&](uint64_t account, AssetId asset, Amount free, Amount held)
                        { out[{account, asset}] = {static_cast<double>(free), static_cast<double>(held)}; });
  return out;
}

TYPED_TEST(VenueAuctionMarket, ARestartInTheAuctionChangesNothing)
{
  for (const bool banded : {true, false})
  {
    Venue<TypeParam> v(banded ? cfg() : noBand(), banded ? Funds::Ledger : Funds::None);
    collect(v);
    const auto restored = v.restored();
    const auto cloned = v.restoredFromClone();
    const auto replayed = v.replayed();
    const uint64_t before = v.engine.stateHash();
    const Log said = v.uncross();
    // The uncross left something of a market order, or there is nothing to see.
    EXPECT_GE(std::count_if(said.begin(), said.end(), [](const std::string& l)
                            { return l.find("MarketResidual") != std::string::npos; }),
              1);
    for (const auto& [what, w] : {std::pair{"snapshot", restored.get()}, std::pair{"clone", cloned.get()},
                                  std::pair{"journal", replayed.get()}})
    {
      SCOPED_TRACE(std::string(what) + (banded ? "" : ", no band"));
      EXPECT_EQ(w->engine.stateHash(), before);
      EXPECT_EQ(w->uncross(), said);
      EXPECT_EQ(w->engine.stateHash(), v.engine.stateHash());
      EXPECT_EQ(w->depth(), v.depth());
      EXPECT_EQ(split(w->ledger), split(v.ledger));
    }
  }
}

TYPED_TEST(VenueAuctionMarket, AfterARestartAnAmendStillKnowsAMarketOrder)
{
  Venue<TypeParam> v;
  v.preOpen();
  v.all(market(1, BUY, 5), limit(2, BUY, 140, 5));
  const auto w = v.restored();
  w->all(amend(1, SAME_PRICE, 6), amend(2, SAME_PRICE, 6), market(3, SELL, 7));
  // The limit order went to the tail behind the market order.
  EXPECT_EQ(w->uncross(), (Log{trade(140, 6, 1, 3, 0, 1), trade(140, 1, 2, 3, 5)}));
  EXPECT_EQ(w->depth(), (Log{"bid 5 at 140"}));
}

// A limit order at the edge looks the same on the book and does not uncross the
// same, so the two states must not pass for one.
TYPED_TEST(VenueAuctionMarket, TheStateTellsItFromALimitOrder)
{
  for (const Side side : {BUY, SELL})
  {
    Venue<TypeParam> a, b;
    a.preOpen();
    b.preOpen();
    a.all(market(1, side, 5));
    b.all(limit(1, side, side == BUY ? 140 : 60, 5));
    EXPECT_EQ(a.depth(), b.depth());
    EXPECT_NE(a.engine.stateHash(), b.engine.stateHash());
    // Once it is a limit order there is nothing to tell.
    a.all(amend(1, 100, 5));
    b.all(amend(1, 100, 5));
    EXPECT_EQ(a.engine.stateHash(), b.engine.stateHash());
  }
}

TYPED_TEST(VenueAuctionMarket, TheStateTellsWhichOrderItIs)
{
  Venue<TypeParam> a, b;
  a.preOpen();
  b.preOpen();
  a.all(market(1, BUY, 5), limit(2, BUY, 140, 5));
  b.all(limit(1, BUY, 140, 5), market(2, BUY, 5));
  EXPECT_EQ(a.depth(), b.depth());
  EXPECT_NE(a.engine.stateHash(), b.engine.stateHash());
}

// ---- the end of the wait -------------------------------------------------------

// Whatever takes order 1 away, a limit order that gets its number afterwards is
// a limit order.
template <class Book>
void expectOrdinary(Venue<Book>& v)
{
  EXPECT_EQ(v.depth(), Log{});
  if (v.funds == Funds::Ledger)
  {
    v.expectSettled();
  }
  if (v.engine.tradingStatus() != TradingStatus::AuctionPreOpen)
  {
    v.preOpen();
  }
  NewOrder o = limit(1, BUY, 140, 5);
  o.clientOrderId = 2001;
  EXPECT_EQ(v.send(o), (Log{waits(1, BUY, 5, 140)}));
  v.all(market(10, SELL, 2));
  EXPECT_EQ(v.uncross(), (Log{trade(140, 2, 1, 10, 3)}));
  EXPECT_EQ(v.depth(), (Log{"bid 3 at 140"}));
  EXPECT_EQ(v.send(CancelOrder{1, SYM, {}, 1}), (Log{gone(1, 3, 2, CancelReason::UserRequested)}));
}

TYPED_TEST(VenueAuctionMarket, AnOrderThatLeftIsForgotten)
{
  using V = Venue<TypeParam>;
  const std::vector<std::pair<const char*, std::function<void(V&)>>> ways{
      {"canceled by its owner", [](V& v)
       { EXPECT_EQ(v.send(CancelOrder{1, SYM, {}, 1}), (Log{gone(1, 5, 0, CancelReason::UserRequested)})); }},
      {"mass cancel", [](V& v)
       { EXPECT_EQ(v.send(MassCancel{1, SYM}), (Log{gone(1, 5, 0, CancelReason::UserRequested)})); }},
      {"halt and cancel all",
       [](V& v)
       {
         EXPECT_EQ(v.send(AdminCmd{SYM, AdminAction::HaltAndCancelAll, {}}),
                   (Log{gone(1, 5, 0, CancelReason::VenueHalt)}));
         v.admin(AdminAction::ResumeAuction);
       }},
      {"delisted",
       [](V& v)
       {
         EXPECT_EQ(v.send(AdminCmd{SYM, AdminAction::Delist, {}}),
                   (Log{gone(1, 5, 0, CancelReason::VenueHalt)}));
         v.admin(AdminAction::Relist);
       }},
      {"expired",
       [](V& v)
       {
         v.now += 1'000'000;
         EXPECT_EQ(v.send(TimeTick{SYM}), (Log{gone(1, 5, 0, CancelReason::Expired)}));
       }},
      {"amended to more than its owner can pay",
       [](V& v)
       {
         EXPECT_EQ(v.send(amend(1, SAME_PRICE, 1000)), (Log{rejected(1, RejectReason::InsufficientFunds)}));
       }},
      {"filled",
       [](V& v)
       {
         v.all(limit(2, SELL, 100, 5));
         EXPECT_EQ(v.uncross(), (Log{trade(100, 5, 1, 2)}));
       }},
      {"left over", [](V& v)
       { EXPECT_EQ(v.uncross(), (Log{gone(1, 5)})); }},
      {"self-trade prevention",
       [](V& v)
       {
         NewOrder own = limit(2, SELL, 100, 5, 1);
         own.stp = STPMode::CancelBoth;
         v.all(own);
         EXPECT_EQ(v.uncross(), (Log{gone(1, 5, 0, CancelReason::SelfTradePrevention),
                                     gone(2, 5, 0, CancelReason::SelfTradePrevention)}));
       }},
  };
  for (const auto& [what, leave] : ways)
  {
    SCOPED_TRACE(what);
    V v;
    v.preOpen();
    NewOrder o = market(1, BUY, 5);
    o.tif = TimeInForce::GTD;
    o.expiryNs = SeqNanos::fromRaw(900'000);
    v.all(o);
    leave(v);
    expectOrdinary(v);
  }
}

// The sibling's maker is held by last look when the auction begins, and its
// owner takes the fill while the market order waits.
TYPED_TEST(VenueAuctionMarket, AnOrderItsSiblingCancelsIsForgotten)
{
  Venue<TypeParam> v;
  NewOrder maker = limit(2, BUY, 100, 2, 1);
  maker.lastLook = true;
  maker.ocoGroup = 1;
  NewOrder taker = limit(3, SELL, 100, 2);
  taker.tif = TimeInForce::IOC;
  v.all(maker, taker);
  ASSERT_EQ(v.engine.openHolds(), 1u);
  v.preOpen();
  NewOrder o = market(1, BUY, 5);
  o.ocoGroup = 1;
  v.all(o);
  EXPECT_EQ(v.send(LastLookDecision{1, SYM, true, {}, 1}),
            (Log{trade(100, 2, 2, 3), gone(1, 5, 0, CancelReason::OcoTriggered)}));
  expectOrdinary(v);
}

// What is left of a market order has left as one before its pair is settled.
TYPED_TEST(VenueAuctionMarket, ALegOfAPairIsCanceledOnce)
{
  NewOrder a = market(1, BUY, 5, 1);
  NewOrder b = limit(2, BUY, 140, 2, 1);
  a.ocoGroup = 1;
  b.ocoGroup = 1;

  Venue<TypeParam> v;
  v.preOpen();
  v.all(b, a, limit(3, SELL, 140, 2));
  EXPECT_EQ(v.uncross(), (Log{trade(140, 2, 2, 3), gone(1, 5)}));
  v.expectSettled();

  Venue<TypeParam> w;
  w.preOpen();
  w.all(a, b, limit(3, SELL, 140, 2));
  EXPECT_EQ(w.uncross(),
            (Log{trade(140, 2, 1, 3, 3), gone(1, 3, 2), gone(2, 2, 0, CancelReason::OcoTriggered)}));
  w.expectSettled();
}

TYPED_TEST(VenueAuctionMarket, AHaltOrAClosedSessionInTheAuctionChangesNothing)
{
  for (const auto& [stop, go, why] :
       {std::tuple{AdminAction::Halt, AdminAction::Resume, RejectReason::Halted},
        std::tuple{AdminAction::CloseSession, AdminAction::OpenSession, RejectReason::MarketClosed}})
  {
    SCOPED_TRACE(static_cast<int>(stop));
    Venue<TypeParam> v;
    v.preOpen();
    v.all(market(1, BUY, 5), limit(2, SELL, 100, 3), market(3, BUY, 1));
    v.admin(stop);
    EXPECT_EQ(v.send(market(4, SELL, 5)), (Log{rejected(4, why)}));
    // Less of it is allowed at any time.
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 4)), (Log{amended(1, 140, 4, true)}));
    EXPECT_EQ(v.send(amend(1, SAME_PRICE, 5)), (Log{notAmended(1, why)}));
    v.admin(go);
    EXPECT_EQ(v.engine.tradingStatus(), TradingStatus::AuctionPreOpen);
    EXPECT_EQ(v.depth(), (Log{"bid 5 at 140", "ask 3 at 100"}));
    EXPECT_EQ(v.send(market(5, SELL, 1)), (Log{waits(5, SELL, 1, 60)}));
    EXPECT_EQ(v.uncross(), (Log{trade(100, 1, 1, 5, 3), trade(100, 3, 1, 2), gone(3, 1)}));
    v.expectSettled();
  }
}

// ---- self-trade prevention -----------------------------------------------------

// A market order meets 5 of its own at 100 and 5 of somebody else's at 101. The
// mode is asked for by either of the two orders of the account.
TYPED_TEST(VenueAuctionMarket, SelfTradePreventionTakesItOut)
{
  constexpr CancelReason STP = CancelReason::SelfTradePrevention;
  const Log marketGoes{gone(1, 8, 0, STP)};
  const Log limitGoes{gone(2, 5, 0, STP), trade(101, 5, 1, 3, 3), gone(1, 3, 5)};
  const Log trimmed{amended(1, 140, 3, true), gone(2, 5, 0, STP), trade(101, 3, 1, 3, 0, 2)};
  struct Case
  {
    STPMode mode;
    bool onMarket;
    Log said;
    Log left;
  };
  for (const Case& c : {
           Case{STPMode::None, true, {trade(101, 5, 1, 2, 3), trade(101, 3, 1, 3, 0, 2)}, {"ask 2 at 101"}},
           Case{STPMode::CancelNewest, true, marketGoes, {"ask 5 at 100", "ask 5 at 101"}},
           Case{STPMode::CancelNewest, false, limitGoes, {}},
           Case{STPMode::CancelOldest, true, limitGoes, {}},
           Case{STPMode::CancelOldest, false, marketGoes, {"ask 5 at 100", "ask 5 at 101"}},
           Case{STPMode::CancelBoth, true, {gone(1, 8, 0, STP), gone(2, 5, 0, STP)}, {"ask 5 at 101"}},
           Case{STPMode::CancelBoth, false, {gone(1, 8, 0, STP), gone(2, 5, 0, STP)}, {"ask 5 at 101"}},
           Case{STPMode::Decrement, true, trimmed, {"ask 2 at 101"}},
           Case{STPMode::Decrement, false, trimmed, {"ask 2 at 101"}},
       })
  {
    for (const bool group : {false, true})
    {
      SCOPED_TRACE(std::to_string(static_cast<int>(c.mode)) +
                   (c.onMarket ? " on the market order" : " on the limit order") +
                   (group ? ", one group" : ""));
      Venue<TypeParam> v;
      if (group)
      {
        v.all(SetStpGroup{SYM, {}, 1, 77}, SetStpGroup{SYM, {}, 2, 77});
      }
      NewOrder m = market(1, BUY, 8, 1);
      NewOrder own = limit(2, SELL, 100, 5, group ? 2 : 1);
      (c.onMarket ? m : own).stp = c.mode;
      v.preOpen();
      v.all(m, own, limit(3, SELL, 101, 5));
      EXPECT_EQ(v.uncross(), c.said);
      EXPECT_EQ(v.depth(), c.left);
      v.all(MassCancel{1, SYM}, MassCancel{2, SYM}, MassCancel{3, SYM});
      v.expectSettled();
    }
  }
}

TYPED_TEST(VenueAuctionMarket, TwoMarketOrdersOfOneAccountTrimEachOther)
{
  Venue<TypeParam> v;
  v.lastTradeAt(100);
  v.preOpen();
  NewOrder buys = market(1, BUY, 5, 1);
  buys.stp = STPMode::Decrement;
  v.all(buys, market(2, SELL, 3, 1), market(3, SELL, 1));
  EXPECT_EQ(v.uncross(), (Log{amended(1, 140, 2, true), gone(2, 3, 0, CancelReason::SelfTradePrevention),
                              trade(100, 1, 1, 3, 1), gone(1, 1, 1)}));
  v.expectSettled();
}

// The volume that made 100 the price is gone, and what is left clears at a
// price of its own.
TYPED_TEST(VenueAuctionMarket, WhatIsLeftAfterSelfTradePreventionIsPricedAgain)
{
  Venue<TypeParam> v;
  v.preOpen();
  NewOrder m = market(1, BUY, 8);
  m.stp = STPMode::CancelOldest;
  v.all(m, limit(2, SELL, 100, 8, 1), limit(3, SELL, 105, 2));
  EXPECT_EQ(v.uncross(),
            (Log{gone(2, 8, 0, CancelReason::SelfTradePrevention), trade(105, 2, 1, 3, 6), gone(1, 6, 2)}));
  v.expectSettled();
}

// ---- a linear perp -------------------------------------------------------------

template <class Book>
void expectMarginOnly(const Venue<Book>& v)
{
  Amount held = 0;
  v.ledger.forEachBalanceSplit([&](uint64_t, AssetId, Amount, Amount h)
                               { held += h; });
  EXPECT_TRUE(held == v.engine.totalPositionMargin());
  v.expectConserved();
}

TYPED_TEST(VenueAuctionMarket, APerpIsMarginedAtTheTopOfTheBandUntilTheUncross)
{
  for (const Side side : {BUY, SELL})
  {
    Venue<TypeParam> v(perp());
    v.preOpen();
    v.all(market(1, side, 5));
    EXPECT_TRUE(v.reserved(1, QUOTE) == money(70));
    v.all(limit(2, side == BUY ? SELL : BUY, 100, 3));
    EXPECT_EQ(v.uncross(), side == BUY ? (Log{trade(100, 3, 1, 2, 2), gone(1, 2, 3)})
                                       : (Log{trade(100, 3, 2, 1, 0, 2), gone(1, 2, 3)}));
    EXPECT_EQ(v.engine.positionQty(1), (side == BUY ? qty(3) : qty(-3)).raw());
    expectMarginOnly(v);
  }
}

// Order 5 takes 2 of the 3 the reduce-only order was admitted for.
TYPED_TEST(VenueAuctionMarket, AReduceOnlyOrderStopsAtAFlatPosition)
{
  Venue<TypeParam> v(perp());
  v.all(limit(91, SELL, 100, 3, 2), limit(92, BUY, 100, 3, 1));
  ASSERT_EQ(v.engine.positionQty(1), qty(3).raw());
  v.preOpen();
  NewOrder reduce = market(6, SELL, 5, 1);
  reduce.reduceOnly = true;
  v.all(market(5, SELL, 2, 1));
  EXPECT_EQ(v.send(reduce), (Log{waits(6, SELL, 3, 60)}));
  v.all(limit(7, BUY, 100, 10, 3));
  EXPECT_EQ(v.uncross(), (Log{trade(100, 2, 7, 5, 8), trade(100, 1, 7, 6, 7, 2),
                              gone(6, 2, 1, CancelReason::ReduceOnlyNotReducing)}));
  EXPECT_EQ(v.engine.positionQty(1), 0);
  EXPECT_EQ(v.depth(), (Log{"bid 7 at 100"}));
  v.send(MassCancel{3, SYM});
  expectMarginOnly(v);
}

TYPED_TEST(VenueAuctionMarket, AnOrderStopsAtThePositionLimit)
{
  SymbolConfig c = perp();
  c.maxPositionQty = qty(4);
  Venue<TypeParam> v(c);
  v.preOpen();
  EXPECT_EQ(v.send(market(1, BUY, 5)), (Log{rejected(1, RejectReason::PositionLimitExceeded)}));
  v.all(market(2, BUY, 3, 1), market(3, BUY, 3, 1), market(4, BUY, 1), limit(5, SELL, 100, 4, 5));
  v.all(limit(6, SELL, 100, 4, 6));
  EXPECT_EQ(v.uncross(),
            (Log{trade(100, 3, 2, 5, 0, 1), trade(100, 1, 3, 5, 2),
                 gone(3, 2, 1, CancelReason::PositionLimitExceeded), trade(100, 1, 4, 6, 0, 3)}));
  EXPECT_EQ(v.engine.positionQty(1), qty(4).raw());
  EXPECT_EQ(v.depth(), (Log{"ask 3 at 100"}));
  v.send(MassCancel{6, SYM});
  expectMarginOnly(v);
}

// ---- against a model -------------------------------------------------------------

// One auction in whole prices and sizes, written from the rules alone.
struct ModelAuction
{
  struct Order
  {
    OrderId id;
    Side side;
    bool market;
    int price;  // of a market order: the worst it can get
    int open;
    int filled{0};
  };
  std::vector<Order> orders;  // by arrival
  int low{0};
  int high{0};
  std::optional<int> last;
  bool atLast{false};  // the uncross just done cleared at a price no order names

  int volume(Side s, int p) const
  {
    int sum = 0;
    for (const Order& o : orders)
    {
      const bool takes = s == BUY ? o.price >= p : o.price <= p;
      sum += o.side == s && takes ? o.open : 0;
    }
    return sum;
  }

  std::optional<int> clearingPrice()
  {
    std::set<int> named;
    bool anyMarket = false;
    int bid = std::numeric_limits<int>::min();
    int ask = std::numeric_limits<int>::max();
    for (const Order& o : orders)
    {
      anyMarket |= o.market;
      if (!o.market)
      {
        named.insert(o.price);
        (o.side == BUY ? bid : ask) = o.side == BUY ? std::max(bid, o.price) : std::min(ask, o.price);
      }
    }
    std::optional<int> best;
    int most = 0;
    int least = 0;
    const auto consider = [&](int p)
    {
      const int bought = volume(BUY, p);
      const int sold = volume(SELL, p);
      const int trades = std::min(bought, sold);
      const int over = std::abs(bought - sold);
      const bool better = trades > most || (trades == most && trades > 0 && over < least);
      if (better)
      {
        best = p;
        most = trades;
        least = over;
      }
      return better;
    };
    for (const int p : named)
    {
      consider(p);
    }
    atLast =
        anyMarket && last && low <= *last && *last <= high && bid < *last && *last < ask && consider(*last);
    return best;
  }

  Log uncross()
  {
    Log said;
    if (const std::optional<int> price = clearingPrice())
    {
      const auto queue = [&](Side s)
      {
        std::vector<Order*> q;
        for (Order& o : orders)
        {
          if (o.side == s && (s == BUY ? o.price >= *price : o.price <= *price))
          {
            q.push_back(&o);
          }
        }
        std::stable_sort(q.begin(), q.end(), [&](const Order* a, const Order* b)
                         { return s == BUY ? a->price > b->price : a->price < b->price; });
        return q;
      };
      const std::vector<Order*> buyers = queue(BUY);
      const std::vector<Order*> sellers = queue(SELL);
      for (size_t b = 0, a = 0; b < buyers.size() && a < sellers.size();)
      {
        const int size = std::min(buyers[b]->open, sellers[a]->open);
        for (Order* o : {buyers[b], sellers[a]})
        {
          o->open -= size;
          o->filled += size;
        }
        said.push_back(trade(*price, size, buyers[b]->id, sellers[a]->id, buyers[b]->open, sellers[a]->open));
        b += buyers[b]->open == 0;
        a += sellers[a]->open == 0;
      }
      last = price;
    }
    std::map<OrderId, Order> left;
    for (const Order& o : orders)
    {
      if (o.market && o.open > 0)
      {
        left.emplace(o.id, o);
      }
    }
    for (const auto& [id, o] : left)
    {
      said.push_back(gone(id, o.open, o.filled));
    }
    std::erase_if(orders, [](const Order& o)
                  { return o.market || o.open == 0; });
    return said;
  }

  int reserved(AssetId asset) const
  {
    int sum = 0;
    for (const Order& o : orders)
    {
      sum += (o.side == BUY) != (asset == QUOTE) ? 0 : asset == QUOTE ? o.price * o.open
                                                                      : o.open;
    }
    return sum;
  }
};

TYPED_TEST(VenueAuctionMarket, AgreesWithTheModelOnRandomBooks)
{
  constexpr int ANY = 1'000'000;  // a price beyond every other
  int atLast = 0;
  int silent = 0;
  int canceled = 0;
  int limitsOnly = 0;
  for (uint64_t seed = 1; seed <= 5000; ++seed)
  {
    std::mt19937_64 random(seed);
    const auto roll = [&](int n)
    { return static_cast<int>(random() % static_cast<uint64_t>(n)); };

    const bool banded = roll(4) != 0;
    SymbolConfig c = banded ? cfg() : noBand();
    c.tickSize = px(1);
    Venue<TypeParam> v(c, banded ? Funds::Ledger : Funds::None, Grid{85, 1, 31});
    ModelAuction model;
    OrderId id = 0;
    for (int auction = 0; auction < 4; ++auction)
    {
      SCOPED_TRACE("seed " + std::to_string(seed) + ", auction " + std::to_string(auction));
      if (auction == 0 || roll(2) == 0)  // else what the last one left takes part again
      {
        for (const auto& o : model.orders)
        {
          v.send(CancelOrder{.id = o.id, .symbol = SYM, .accountId = 1 + o.id % ACCOUNTS});
        }
        model.orders.clear();
        const int reach = 3 + roll(4);
        model.low = banded ? 100 - reach : -ANY;
        model.high = banded ? 100 + reach : ANY;
        if (banded)
        {
          v.send(bands(model.low, model.high));
        }
      }
      v.preOpen();
      const int limits = roll(3) == 0 ? roll(3) : roll(7);
      const int markets = roll(4) == 0 ? 0 : 1 + roll(4);
      limitsOnly += markets == 0;
      for (int limitsLeft = limits, marketsLeft = markets; limitsLeft + marketsLeft > 0;)
      {
        const bool isMarket = roll(limitsLeft + marketsLeft) < marketsLeft;
        --(isMarket ? marketsLeft : limitsLeft);
        const Side side = roll(2) == 0 ? BUY : SELL;
        const int size = 1 + roll(6);
        const int price = isMarket ? (side == BUY ? model.high : model.low)
                          : banded ? model.low + roll(model.high - model.low + 1)
                                   : 95 + roll(11);
        ++id;
        v.send(isMarket ? market(id, side, size, 1 + id % ACCOUNTS)
                        : limit(id, side, price, size, 1 + id % ACCOUNTS));
        model.orders.push_back({id, side, isMarket, price, size});
      }
      const Log expected = model.uncross();
      ASSERT_EQ(v.uncross(), expected);
      Amount held[2]{};
      v.ledger.forEachBalanceSplit([&](uint64_t, AssetId asset, Amount, Amount h)
                                   { held[asset] += h; });
      if (banded)
      {
        ASSERT_TRUE(held[BASE] == amountOf(qty(model.reserved(BASE))));
        ASSERT_TRUE(held[QUOTE] == money(model.reserved(QUOTE)));
        v.expectConserved();
      }
      atLast += model.atLast;
      silent += expected.empty();
      canceled += !expected.empty() && expected.back().find("canceled") != std::string::npos;
    }
  }
  EXPECT_GT(atLast, 500);
  EXPECT_GT(silent, 500);
  EXPECT_GT(canceled, 5000);
  EXPECT_GT(limitsOnly, 3000);
}

}  // namespace
