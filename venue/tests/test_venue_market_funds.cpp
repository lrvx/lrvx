/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a market order sets aside. The match does not read the price such an
 * order carries and does not stop at the price band, so neither of them says
 * what the order can pay: the orders it is about to meet do.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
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
constexpr uint64_t BUYER = 50;
constexpr OrderId TAKER = 500;
constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Amount money(double v) { return amountOf(Volume::fromDouble(v)); }

SymbolConfig spot()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = BASE;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.lastLookWindowNs = DurationNs{1'000'000};
  return c;
}

SymbolConfig banded(double low, double high)
{
  SymbolConfig c = spot();
  c.minPrice = px(low);
  c.maxPrice = px(high);
  return c;
}

SymbolConfig perp(double low = 90, double high = 110)
{
  SymbolConfig c = banded(low, high);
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
  o.clientOrderId = 1000 + id;
  return o;
}

// An order to sell from an account of its own.
NewOrder ask(OrderId id, double p, double q) { return limit(id, SELL, p, q, id); }

NewOrder market(Side s, double q, double named = 0)
{
  NewOrder o = limit(TAKER, s, named, q, BUYER);
  o.type = OrderType::MARKET;
  return o;
}

SetBands bands(double low, double high) { return SetBands{SYM, {}, px(low), px(high)}; }

template <class Book>
Book makeBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    return LadderBook(LadderBook::Config{
        .basePriceRaw = 0, .tickRaw = px(1).raw(), .numLevels = 1001, .maxOrders = 256});
  }
  else
  {
    return Book{};
  }
}

template <class Book>
struct Venue
{
  SymbolConfig config;
  Ledger ledger;
  std::vector<OutboundEvent> events;  // of the last command
  MatchingEngine<Book> engine;
  Amount paidIn[2]{};
  uint64_t held{0};
  uint64_t holder{0};  // whose decision it waits for
  int64_t now{0};

  explicit Venue(const SymbolConfig& c = spot(), MatchPolicy policy = MatchPolicy::PriceTimeFifo)
      : config(c),
        engine(c, [this](const OutboundEvent& e)
               { hear(e); }, makeBook<Book>(), policy)
  {
    engine.setLedger(&ledger, VENUE_ACCT);
  }
  Venue(const Venue&) = delete;

  void hear(const OutboundEvent& e)
  {
    events.push_back(e);
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      held = h->heldId;
      holder = h->makerAccount;
    }
  }

  void send(const InboundCommand& c)
  {
    events.clear();
    engine.submit(c, ++now);
  }
  template <class... Commands>
  void all(const Commands&... c)
  {
    (send(c), ...);
  }
  void pay(uint64_t account, double quote)
  {
    paidIn[QUOTE] += money(quote);
    send(Deposit{account, QUOTE, {}, static_cast<int64_t>(money(quote)), SYM});
  }
  void give(uint64_t account, double base)
  {
    paidIn[BASE] += amountOf(qty(base));
    send(Deposit{account, BASE, {}, static_cast<int64_t>(amountOf(qty(base))), SYM});
  }
  // The sellers with enough to sell, and the buyer with what the test gives it.
  void sellers(const std::vector<NewOrder>& asks)
  {
    for (const NewOrder& a : asks)
    {
      give(a.accountId, 100);
      send(a);
    }
  }

  double bought() const
  {
    Quantity q{};
    for (const auto& e : events)
    {
      if (const auto* t = std::get_if<Trade>(&e))
      {
        q += t->quantity;
      }
    }
    return q.toDouble();
  }
  std::optional<RejectReason> refused(OrderId id = TAKER) const
  {
    for (const auto& e : events)
    {
      if (const auto* r = std::get_if<OrderRejected>(&e); r != nullptr && r->id == id)
      {
        return r->reason;
      }
    }
    return std::nullopt;
  }
  std::optional<CancelReason> canceled(OrderId id = TAKER) const
  {
    for (const auto& e : events)
    {
      if (const auto* c = std::get_if<OrderCanceled>(&e); c != nullptr && c->id == id)
      {
        return c->reason;
      }
    }
    return std::nullopt;
  }

  double free(uint64_t account = BUYER, AssetId asset = QUOTE) const
  {
    return static_cast<double>(ledger.available(account, asset)) / static_cast<double>(money(1));
  }
  double reserved(uint64_t account = BUYER, AssetId asset = QUOTE) const
  {
    return static_cast<double>(ledger.reserved(account, asset)) / static_cast<double>(money(1));
  }

  // No account owes anything and the venue holds what was paid in.
  void expectSound() const
  {
    Amount total[2]{};
    ledger.forEachBalanceSplit(
        [&](uint64_t account, AssetId asset, Amount open, Amount kept)
        {
          total[asset] += open + kept;
          EXPECT_TRUE(open >= 0) << "account " << account << " asset " << asset;
          EXPECT_TRUE(kept >= 0) << "account " << account << " asset " << asset;
        });
    EXPECT_TRUE(total[BASE] == paidIn[BASE]);
    EXPECT_TRUE(total[QUOTE] == paidIn[QUOTE]);
    EXPECT_EQ(engine.unsettledTrades(), 0u);
  }
};

template <class Book>
class VenueMarketFunds : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueMarketFunds, Books);

// ---- no price band ---------------------------------------------------------

TYPED_TEST(VenueMarketFunds, APurchaseItCannotPayForIsRefusedWhateverPriceItNames)
{
  for (const double named : {0.0, 1.0, 104.0, 1000.0})
  {
    SCOPED_TRACE(named);
    Venue<TypeParam> v;
    v.pay(BUYER, 5);
    v.sellers({ask(1, 104, 7)});
    v.send(market(BUY, 5, named));
    EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
    EXPECT_EQ(v.bought(), 0);
    EXPECT_EQ(v.free(), 5);
    EXPECT_EQ(v.reserved(), 0);
    v.expectSound();
  }
}

TYPED_TEST(VenueMarketFunds, APurchaseItCanPayForTradesWhateverPriceItNames)
{
  for (const double named : {0.0, 1.0, 104.0, 1000.0})
  {
    SCOPED_TRACE(named);
    Venue<TypeParam> v;
    v.pay(BUYER, 520);
    v.sellers({ask(1, 104, 7)});
    v.send(market(BUY, 5, named));
    EXPECT_EQ(v.bought(), 5);
    EXPECT_EQ(v.free(), 0);
    EXPECT_EQ(v.reserved(), 0);
    EXPECT_EQ(v.free(BUYER, BASE), 5);
    EXPECT_EQ(v.free(1), 520);
    v.expectSound();
  }
}

// The whole order is counted at the last price it gets to, and what the better
// prices saved comes back.
TYPED_TEST(VenueMarketFunds, SeveralLevelsCountAtTheWorstOfThem)
{
  const std::vector<NewOrder> asks{ask(1, 100, 3), ask(2, 104, 2), ask(3, 1000, 5)};
  Venue<TypeParam> poor;
  poor.pay(BUYER, 415.99);
  poor.sellers(asks);
  poor.send(market(BUY, 4));
  EXPECT_EQ(poor.refused(), RejectReason::InsufficientFunds);
  poor.expectSound();

  Venue<TypeParam> v;
  v.pay(BUYER, 416);
  v.sellers(asks);
  v.send(market(BUY, 4));
  EXPECT_EQ(v.bought(), 4);
  EXPECT_EQ(v.free(), 12);
  EXPECT_EQ(v.reserved(), 0);
  v.expectSound();
}

TYPED_TEST(VenueMarketFunds, ALevelItStopsShortOfDoesNotCount)
{
  Venue<TypeParam> v;
  v.pay(BUYER, 300);
  v.sellers({ask(1, 100, 3), ask(2, 1000, 5)});
  v.send(market(BUY, 3));
  EXPECT_EQ(v.bought(), 3);
  EXPECT_EQ(v.free(), 0);
  v.expectSound();
}

TYPED_TEST(VenueMarketFunds, TheHiddenPartOfAnIcebergCounts)
{
  for (const double paid : {499.0, 500.0})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v;
    v.pay(BUYER, paid);
    NewOrder berg = ask(1, 100, 5);
    berg.visibleQuantity = qty(1);
    v.sellers({berg, ask(2, 200, 5)});
    v.send(market(BUY, 5));
    EXPECT_EQ(v.bought(), paid == 500 ? 5 : 0);
    EXPECT_EQ(v.free(), paid == 500 ? 0 : paid);
    EXPECT_EQ(v.reserved(), 0);
    v.expectSound();
  }
}

TYPED_TEST(VenueMarketFunds, WhatTheBookCannotFillIsCanceledAndCostsNothing)
{
  Venue<TypeParam> v;
  v.pay(BUYER, 1000);
  v.send(market(BUY, 5));
  EXPECT_EQ(v.refused(), std::nullopt);
  EXPECT_EQ(v.canceled(), CancelReason::MarketResidual);
  EXPECT_EQ(v.free(), 1000);

  v.sellers({ask(1, 100, 2)});
  NewOrder again = market(BUY, 5);
  again.id = TAKER + 1;
  again.clientOrderId = 2000;
  v.send(again);
  EXPECT_EQ(v.bought(), 2);
  EXPECT_EQ(v.canceled(TAKER + 1), CancelReason::MarketResidual);
  EXPECT_EQ(v.free(), 800);
  EXPECT_EQ(v.reserved(), 0);
  v.expectSound();
}

TYPED_TEST(VenueMarketFunds, ProRataCountsTheSame)
{
  for (const double paid : {515.0, 520.0})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v(spot(), MatchPolicy::ProRata);
    v.pay(BUYER, paid);
    v.sellers({ask(1, 100, 1), ask(2, 104, 3), ask(3, 104, 5), ask(4, 200, 5)});
    v.send(market(BUY, 5));
    EXPECT_EQ(v.bought(), paid == 520 ? 5 : 0);
    EXPECT_EQ(v.free(), paid == 520 ? 4 : paid);
    EXPECT_EQ(v.reserved(), 0);
    v.expectSound();
  }
}

// A sale delivers its own quantity, so no price matters to it.
TYPED_TEST(VenueMarketFunds, ASaleSetsAsideWhatItSells)
{
  Venue<TypeParam> v;
  v.give(BUYER, 5);
  v.pay(1, 1000);
  v.all(limit(1, BUY, 100, 7, 1), market(SELL, 5));
  EXPECT_EQ(v.bought(), 5);
  EXPECT_EQ(v.free(), 500);
  EXPECT_EQ(v.free(BUYER, BASE), 0);
  EXPECT_EQ(v.reserved(1), 200);
  v.expectSound();
}

// ---- a price band ----------------------------------------------------------

// Inside the band the order is still counted at its top.
TYPED_TEST(VenueMarketFunds, InsideTheBandThePurchaseCountsAtItsTop)
{
  for (const double paid : {549.99, 550.0})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v(banded(90, 110));
    v.pay(BUYER, paid);
    v.sellers({ask(1, 104, 7)});
    v.send(market(BUY, 5, 1));
    EXPECT_EQ(v.bought(), paid == 550 ? 5 : 0);
    EXPECT_EQ(v.free(), paid == 550 ? 30 : paid);
    EXPECT_EQ(v.reserved(), 0);
    v.expectSound();
  }
}

// Orders that rested before the band moved stay in the book above its top.
TYPED_TEST(VenueMarketFunds, ASaleAboveANarrowerBandCountsAtItsOwnPrice)
{
  for (const bool lastLook : {false, true})
  {
    for (const double paid : {515.0, 519.99, 520.0, 100000.0})
    {
      SCOPED_TRACE(std::to_string(paid) + (lastLook ? " last look" : ""));
      Venue<TypeParam> v(banded(90, 110));
      v.pay(BUYER, paid);
      NewOrder a = ask(1, 104, 7);
      a.lastLook = lastLook;
      v.sellers({a});
      v.all(bands(97, 103), market(BUY, 5));
      if (paid < 520)
      {
        EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
        EXPECT_EQ(v.free(), paid);
        EXPECT_EQ(v.reserved(), 0);
        v.expectSound();
        continue;
      }
      if (lastLook)
      {
        EXPECT_EQ(v.reserved(), 520);
        EXPECT_EQ(v.free(), paid - 520);
        v.expectSound();
        v.send(LastLookDecision{v.held, SYM, true, {}, 1});
      }
      EXPECT_EQ(v.bought(), 5);
      EXPECT_EQ(v.free(), paid - 520);
      EXPECT_EQ(v.reserved(), 0);
      v.expectSound();
    }
  }
}

TYPED_TEST(VenueMarketFunds, AMakerThatRefusesAHeldFillGivesTheMoneyBack)
{
  Venue<TypeParam> v;
  v.pay(BUYER, 520);
  NewOrder a = ask(1, 104, 7);
  a.lastLook = true;
  v.sellers({a});
  v.send(market(BUY, 5));
  EXPECT_EQ(v.reserved(), 520);
  v.send(LastLookDecision{v.held, SYM, false, {}, 1});
  EXPECT_EQ(v.bought(), 0);
  EXPECT_EQ(v.free(), 520);
  EXPECT_EQ(v.reserved(), 0);
  v.expectSound();
}

// The reserve travels with the state, so a restart settles the held fill as the
// venue that never stopped does.
TYPED_TEST(VenueMarketFunds, ARestartKeepsWhatAHeldFillSetAside)
{
  Venue<TypeParam> v;
  v.pay(BUYER, 600);
  NewOrder a = ask(1, 104, 7);
  a.lastLook = true;
  v.sellers({a});
  v.send(market(BUY, 5));

  const std::string path = test::tmpPath("market_funds", ".journal");
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    v.engine.writeSnapshot(out);
    out.flush();
  }
  Venue<TypeParam> w;
  for (const auto& [ts, c] : Journal::loadTimed(path))
  {
    ASSERT_TRUE(w.engine.applySnapshotRecord(c, ts)) << "record " << c.index();
  }
  std::remove(path.c_str());
  w.now = v.now;
  w.paidIn[BASE] = v.paidIn[BASE];
  w.paidIn[QUOTE] = v.paidIn[QUOTE];
  EXPECT_EQ(w.engine.stateHash(), v.engine.stateHash());
  EXPECT_EQ(w.reserved(), 520);

  for (Venue<TypeParam>* one : {&v, &w})
  {
    one->send(LastLookDecision{v.held, SYM, true, {}, 1});
    EXPECT_EQ(one->bought(), 5);
    EXPECT_EQ(one->free(), 80);
    EXPECT_EQ(one->reserved(), 0);
    one->expectSound();
  }
  EXPECT_EQ(w.engine.stateHash(), v.engine.stateHash());
}

// ---- stops -----------------------------------------------------------------

TYPED_TEST(VenueMarketFunds, AStopIsCountedWhenItTriggers)
{
  for (const double paid : {5.0, 520.0})
  {
    for (const double named : {0.0, 1.0})
    {
      SCOPED_TRACE(std::to_string(paid) + " names " + std::to_string(named));
      Venue<TypeParam> v;
      v.pay(BUYER, paid);
      v.pay(2, 1000);
      v.sellers({ask(1, 104, 7)});
      NewOrder stop = market(BUY, 5, named);
      stop.type = OrderType::STOP_MARKET;
      stop.triggerPrice = px(103);
      v.send(stop);
      EXPECT_EQ(v.refused(), std::nullopt);
      EXPECT_EQ(v.reserved(), 0);
      v.send(limit(2, BUY, 104, 1, 2));
      EXPECT_EQ(v.bought(), paid == 520 ? 6 : 1);
      EXPECT_EQ(v.refused() == RejectReason::InsufficientFunds, paid < 520);
      EXPECT_EQ(v.free(), paid == 520 ? 0 : paid);
      EXPECT_EQ(v.reserved(), 0);
      v.expectSound();
    }
  }
}

// ---- orders of the buyer itself --------------------------------------------

struct OwnCase
{
  STPMode stp;
  double needs;  // the least the buyer has to have
  double pays;
  double buys;
};

// 2 of its own at 100, then 3 at 104 and 5 at 120 of others.
TYPED_TEST(VenueMarketFunds, ItsOwnOrdersCountByWhatTheMatchDoesWithThem)
{
  for (const OwnCase& c : {
           OwnCase{STPMode::CancelOldest, 480, 432, 4},  // 3 at 104 and 1 at 120
           OwnCase{STPMode::Decrement, 416, 208, 2},     // 2 are taken off, 2 at 104
           OwnCase{STPMode::CancelNewest, 0, 0, 0},
           OwnCase{STPMode::CancelBoth, 0, 0, 0},
       })
  {
    for (const bool group : {false, true})
    {
      for (const double shortBy : {0.0, 0.01})
      {
        if (c.needs == 0 && shortBy > 0)
        {
          continue;
        }
        SCOPED_TRACE(std::to_string(static_cast<int>(c.stp)) + (group ? " group " : " ") +
                     std::to_string(shortBy));
        Venue<TypeParam> v;
        const uint64_t sibling = group ? 51 : BUYER;
        if (group)
        {
          v.engine.setStpGroup(BUYER, 7);
          v.engine.setStpGroup(sibling, 7);
        }
        v.pay(BUYER, c.needs - shortBy);
        v.sellers({limit(1, SELL, 100, 2, sibling), ask(2, 104, 3), ask(3, 120, 5)});
        NewOrder o = market(BUY, 4);
        o.stp = c.stp;
        v.send(o);
        if (shortBy > 0)
        {
          EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
          EXPECT_EQ(v.free(), c.needs - shortBy);
        }
        else
        {
          EXPECT_EQ(v.refused(), std::nullopt);
          EXPECT_EQ(v.bought(), c.buys);
          EXPECT_EQ(v.free(), c.needs - c.pays);
        }
        EXPECT_EQ(v.reserved(), 0);
        v.expectSound();
      }
    }
  }
}

TYPED_TEST(VenueMarketFunds, WithoutProtectionItBuysFromItself)
{
  Venue<TypeParam> v;
  v.pay(BUYER, 416);
  v.sellers({limit(1, SELL, 100, 2, BUYER), ask(2, 104, 3)});
  v.send(market(BUY, 4));
  EXPECT_EQ(v.bought(), 4);
  EXPECT_EQ(v.free(), 416 - 208);
  EXPECT_EQ(v.reserved(), 0);
  v.expectSound();
}

// ---- derivatives -----------------------------------------------------------

struct Cross
{
  Side side;
  double rests;
  double low;
  double high;
  double margin;  // 10% of 5 at the price that counts
};

// The position keeps the margin its order set aside, so a print above the band
// has to be margined at its own price. That holds for a sale too: it owes more
// the higher it sold.
TYPED_TEST(VenueMarketFunds, APerpPrintAboveTheBandIsMarginedAtItsPrice)
{
  for (const Cross& c : {
           Cross{BUY, 104, 90, 110, 55},
           Cross{BUY, 104, 97, 103, 52},
           Cross{SELL, 104, 90, 110, 55},
           Cross{SELL, 104, 97, 103, 52},
           Cross{SELL, 96, 97, 103, 51.5},
       })
  {
    for (const double shortBy : {0.0, 0.01})
    {
      SCOPED_TRACE((c.side == BUY ? "buy at " : "sell at ") + std::to_string(c.rests) + " under " +
                   std::to_string(c.high) + (shortBy > 0 ? " short" : ""));
      Venue<TypeParam> v(perp());
      v.pay(BUYER, c.margin - shortBy);
      v.pay(1, 1000);
      v.send(limit(1, c.side == BUY ? SELL : BUY, c.rests, 7, 1));
      v.all(bands(c.low, c.high), market(c.side, 5));
      if (shortBy > 0)
      {
        EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
        EXPECT_EQ(v.engine.positionQty(BUYER), 0);
        EXPECT_EQ(v.reserved(), 0);
      }
      else
      {
        EXPECT_EQ(v.bought(), 5);
        EXPECT_EQ(v.reserved(), c.margin);
        EXPECT_EQ(v.free(), 0);
      }
    }
  }
}

TYPED_TEST(VenueMarketFunds, APerpWithNoBandStillRefusesMarketOrders)
{
  for (const Side side : {BUY, SELL})
  {
    for (const double named : {0.0, 104.0})
    {
      Venue<TypeParam> v(perp(0, 0));
      v.pay(BUYER, 100000);
      v.pay(1, 1000);
      v.all(limit(1, side == BUY ? SELL : BUY, 104, 7, 1), market(side, 5, named));
      EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
      EXPECT_EQ(v.engine.positionQty(BUYER), 0);
    }
  }
}

// A reduce-only maker trades no more than its position, so the order goes on to
// the next one.
TYPED_TEST(VenueMarketFunds, AReduceOnlyMakerCountsForWhatItCanTrade)
{
  for (const double shortBy : {0.0, 0.01})
  {
    SCOPED_TRACE(shortBy);
    Venue<TypeParam> v(perp());
    v.pay(1, 1000);
    v.pay(2, 1000);
    v.pay(3, 1000);
    v.pay(BUYER, 54 - shortBy);
    // Account 1 is long 2 and offers 5 of them, reduce-only.
    v.all(limit(1, BUY, 100, 2, 1), limit(2, SELL, 100, 2, 2));
    NewOrder closing = limit(3, SELL, 104, 5, 1);
    closing.reduceOnly = true;
    v.all(closing, limit(4, SELL, 108, 7, 3), bands(97, 103), market(BUY, 5));
    if (shortBy > 0)
    {
      EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
      EXPECT_EQ(v.engine.positionQty(BUYER), 0);
    }
    else
    {
      EXPECT_EQ(v.bought(), 5);
      EXPECT_EQ(v.engine.positionQty(BUYER), qty(5).raw());
      EXPECT_EQ(v.reserved(), 54);
    }
  }
}

// An iceberg shows one at a time, and the rest of the level trades in between.
// Account 1 is long 10 and offers 15 at 104. When the iceberg is the reduce-only
// one, the plain 5 leave it 5 of the position, and the order goes on to 108. When
// it is the plain one, the reduce-only 5 come before most of it.
TYPED_TEST(VenueMarketFunds, AnIcebergSharesThePositionWithItsLevel)
{
  for (const bool icebergReduces : {true, false})
  {
    for (const bool icebergFirst : {true, false})
    {
      for (const double shortBy : {0.0, 0.01})
      {
        SCOPED_TRACE(std::string(icebergReduces ? "reduce-only" : "plain") + " iceberg " +
                     (icebergFirst ? "first" : "second") + " short by " + std::to_string(shortBy));
        Venue<TypeParam> v(perp());
        for (const uint64_t a : {1, 2, 3})
        {
          v.pay(a, 1000);
        }
        v.pay(BUYER, (icebergReduces ? 162 : 156) - shortBy);
        v.all(limit(1, BUY, 100, 10, 1), limit(2, SELL, 100, 10, 2));
        NewOrder iceberg = limit(3, SELL, 104, 10, 1);
        iceberg.visibleQuantity = qty(1);
        iceberg.reduceOnly = icebergReduces;
        NewOrder whole = limit(4, SELL, 104, 5, 1);
        whole.reduceOnly = !icebergReduces;
        v.all(icebergFirst ? iceberg : whole, icebergFirst ? whole : iceberg);
        v.all(limit(5, SELL, 108, 7, 3), bands(97, 103), market(BUY, 15));
        if (shortBy > 0)
        {
          EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
          EXPECT_EQ(v.bought(), 0);
          continue;
        }
        EXPECT_EQ(v.bought(), 15);
        EXPECT_EQ(v.engine.positionQty(1), icebergReduces ? 0 : -qty(5).raw());
        EXPECT_EQ(v.reserved(), icebergReduces ? 162 : 156);
      }
    }
  }
}

// Nothing else at 104 is of account 1, so its reduce-only iceberg sells all 10.
TYPED_TEST(VenueMarketFunds, AnIcebergThatReducesCountsInFull)
{
  Venue<TypeParam> v(perp());
  for (const uint64_t a : {1, 2, 3})
  {
    v.pay(a, 1000);
  }
  v.pay(BUYER, 104);
  v.all(limit(1, BUY, 100, 10, 1), limit(2, SELL, 100, 10, 2));
  NewOrder iceberg = limit(3, SELL, 104, 10, 1);
  iceberg.visibleQuantity = qty(1);
  iceberg.reduceOnly = true;
  v.all(iceberg, limit(5, SELL, 108, 7, 3), bands(97, 103), market(BUY, 10));
  EXPECT_EQ(v.bought(), 10);
  EXPECT_EQ(v.reserved(), 104);
}

// Account 1 is long 10 and has two icebergs of 10 at 104, a plain and a
// reduce-only one. They take turns: 5 of each close the long, and then only the
// plain one goes on, so 4 of 19 are bought at 108.
TYPED_TEST(VenueMarketFunds, TwoIcebergsShareThePosition)
{
  for (const bool plainFirst : {true, false})
  {
    for (const double shortBy : {0.0, 0.01})
    {
      SCOPED_TRACE(std::string(plainFirst ? "plain first" : "reduce-only first") + (shortBy > 0 ? ", short" : ""));
      Venue<TypeParam> v(perp());
      for (const uint64_t a : {1, 2, 3})
      {
        v.pay(a, 1000);
      }
      v.pay(BUYER, 19 * 10.8 - shortBy);
      v.all(limit(1, BUY, 100, 10, 1), limit(2, SELL, 100, 10, 2));
      NewOrder plain = limit(3, SELL, 104, 10, 1);
      plain.visibleQuantity = qty(1);
      NewOrder reduces = limit(4, SELL, 104, 10, 1);
      reduces.visibleQuantity = qty(1);
      reduces.reduceOnly = true;
      v.all(plainFirst ? plain : reduces, plainFirst ? reduces : plain, limit(5, SELL, 108, 7, 3),
            bands(97, 103), market(BUY, 19));
      EXPECT_EQ(v.refused(), shortBy > 0 ? std::optional(RejectReason::InsufficientFunds) : std::nullopt);
      EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : 19);
      EXPECT_EQ(v.engine.positionQty(3), shortBy > 0 ? 0 : -qty(4).raw());
    }
  }
}

// Account 1 is long 10 and offers 15 at 104: two reduce-only icebergs of 5 and a
// plain 5. The first iceberg asks about each fill, and has two of 1 held when the
// others have closed the long. It is pulled then, the held 2 come back, and 5 of 15
// are bought at 108.
TYPED_TEST(VenueMarketFunds, WhatAPulledIcebergHeldIsBoughtFurtherOn)
{
  for (const double shortBy : {0.0, 0.01})
  {
    SCOPED_TRACE(shortBy);
    Venue<TypeParam> v(perp());
    for (const uint64_t a : {1, 2, 3})
    {
      v.pay(a, 1000);
    }
    v.pay(BUYER, 162 - shortBy);
    v.all(limit(1, BUY, 100, 10, 1), limit(2, SELL, 100, 10, 2));
    NewOrder asks = limit(3, SELL, 104, 5, 1);
    asks.visibleQuantity = qty(1);
    asks.reduceOnly = true;
    asks.lastLook = true;
    NewOrder firm = limit(4, SELL, 104, 5, 1);
    firm.visibleQuantity = qty(3);
    firm.reduceOnly = true;
    v.all(asks, firm, limit(6, SELL, 104, 5, 1), limit(5, SELL, 108, 7, 3), bands(97, 103), market(BUY, 15));
    EXPECT_EQ(v.refused(), shortBy > 0 ? std::optional(RejectReason::InsufficientFunds) : std::nullopt);
    EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : 15);
    EXPECT_EQ(v.engine.positionQty(3), shortBy > 0 ? 0 : -qty(5).raw());
  }
}

// The account's position shrank after its reduce-only orders came to rest, so
// they no longer trade in full, or at all.
TYPED_TEST(VenueMarketFunds, AMakerWhosePositionShrankCountsForWhatIsLeftOfIt)
{
  // Account 1 is long 5 and offers 3 at 104 and 2 at 105; it then sells some.
  // What the first order closes the second cannot.
  struct Case
  {
    double sold;
    double wants;
    double needs;
  };
  for (const auto& [sold, wants, needs] :
       {Case{0, 5, 52.5}, Case{2, 5, 54}, Case{3, 5, 54}, Case{5, 5, 54}, Case{3, 3, 32.4}})
  {
    for (const double shortBy : {0.0, 0.01})
    {
      SCOPED_TRACE(std::to_string(sold) + " sold, " + std::to_string(wants) + " wanted" +
                   (shortBy > 0 ? ", short" : ""));
      Venue<TypeParam> v(perp());
      for (const uint64_t account : {1, 2, 3})
      {
        v.pay(account, 1000);
      }
      v.pay(BUYER, needs - shortBy);
      v.all(limit(1, BUY, 100, 5, 1), limit(2, SELL, 100, 5, 2));
      NewOrder first = limit(3, SELL, 104, 3, 1);
      first.reduceOnly = true;
      NewOrder second = limit(4, SELL, 105, 2, 1);
      second.reduceOnly = true;
      v.all(first, second);
      if (sold > 0)
      {
        v.all(limit(5, BUY, 100, sold, 2), limit(6, SELL, 100, sold, 1));
        ASSERT_EQ(v.bought(), sold);
      }
      v.all(limit(7, SELL, 108, 7, 3), bands(97, 103), market(BUY, wants));
      EXPECT_EQ(v.refused().has_value(), shortBy > 0);
      EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : wants);
      EXPECT_EQ(v.reserved(), shortBy > 0 ? 0 : needs);
    }
  }
}

// The account's own cap ends the purchase, and nothing past it is paid for. A
// held fill moves no position, so it uses up none of the cap.
TYPED_TEST(VenueMarketFunds, APurchaseCountsUpToThePositionItsAccountMayHold)
{
  for (const bool lastLook : {false, true})
  {
    for (const double shortBy : {0.0, 0.01})
    {
      SCOPED_TRACE(std::string{lastLook ? "held" : "traded"} + (shortBy > 0 ? " short" : ""));
      Venue<TypeParam> v(perp());
      v.pay(1, 1000);
      v.pay(2, 1000);
      const double needs = lastLook ? 54 : 52;
      v.pay(BUYER, needs - shortBy);
      SetAccountRiskLimits cap;
      cap.account = BUYER;
      cap.fields = AccountRiskMaxPosition;
      cap.symbol = SYM;
      cap.maxPositionQty = qty(3);
      NewOrder first = limit(1, SELL, 104, 3, 1);
      first.lastLook = lastLook;
      v.all(cap, first, limit(2, SELL, 108, 7, 2), bands(97, 103), market(BUY, 5));
      EXPECT_EQ(v.refused().has_value(), shortBy > 0);
      EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : lastLook ? 2
                                                       : 3);
    }
  }
}

// The account's second order at 104 closes the position its iceberg is there to
// reduce. The iceberg is pulled between two peaks, what it held comes back, and
// the purchase goes on to 108.
TYPED_TEST(VenueMarketFunds, AnIcebergPulledBetweenPeaksGivesTheHeldPartBack)
{
  for (const double shortBy : {0.0, 0.01})
  {
    SCOPED_TRACE(shortBy);
    Venue<TypeParam> v(perp());
    for (const uint64_t account : {1, 2, 3})
    {
      v.pay(account, 1000);
    }
    v.pay(BUYER, 64.8 - shortBy);
    v.all(limit(1, BUY, 100, 9, 1), limit(2, SELL, 100, 9, 2));
    NewOrder iceberg = limit(3, SELL, 104, 6, 1);
    iceberg.visibleQuantity = qty(2);
    iceberg.lastLook = true;
    iceberg.reduceOnly = true;
    NewOrder plain = limit(4, SELL, 104, 3, 1);
    plain.reduceOnly = true;
    v.all(iceberg, plain);
    v.all(limit(5, BUY, 100, 6, 2), limit(6, SELL, 100, 6, 1));
    ASSERT_EQ(v.bought(), 6);
    v.all(limit(7, SELL, 108, 7, 3), bands(97, 103), market(BUY, 6));
    EXPECT_EQ(v.refused().has_value(), shortBy > 0);
    EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : 6);
    EXPECT_EQ(v.reserved(), shortBy > 0 ? 0 : 64.8);
  }
}

// A sale looks past an order of its own to the best bid of another.
TYPED_TEST(VenueMarketFunds, ASaleCountsAtTheBidAfterItsOwn)
{
  for (const double shortBy : {0.0, 0.01})
  {
    SCOPED_TRACE(shortBy);
    Venue<TypeParam> v(perp());
    v.pay(1, 1000);
    v.pay(BUYER, 10.5 + 52 - shortBy);
    v.all(limit(1, BUY, 104, 7, 1), limit(2, BUY, 105, 1, BUYER), bands(97, 103));
    NewOrder o = market(SELL, 5);
    o.stp = STPMode::CancelOldest;
    v.send(o);
    EXPECT_EQ(v.refused().has_value(), shortBy > 0);
    EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : 5);
  }
}

// ---- auctions --------------------------------------------------------------

// The level a market order waits at in an auction is the highest it pays there.
// Below the first tick of a ladder that level is zero, which names no price at
// all, and then nothing bounds the order.
TYPED_TEST(VenueMarketFunds, AnAuctionTakesNoPurchaseItCannotBound)
{
  for (const double named : {0.0, 0.5, 105.0})
  {
    SCOPED_TRACE(named);
    Venue<TypeParam> v;
    v.pay(BUYER, 525);
    v.pay(2, 1000);
    v.send(AdminCmd{SYM, AdminAction::BeginPreOpen, {}});
    v.sellers({ask(1, 104, 5)});
    v.send(market(BUY, 5, named));
    const bool waits = !v.refused();
    if (named == 105)
    {
      EXPECT_TRUE(waits);
      EXPECT_EQ(v.reserved(), 525);
    }
    v.send(limit(2, BUY, 104, 5, 2));
    v.send(AdminCmd{SYM, AdminAction::OpenContinuous, {}});
    v.expectSound();
    if (named == 105)
    {
      EXPECT_EQ(v.free(BUYER, BASE), 5);
      EXPECT_EQ(v.free(), 5);
      EXPECT_EQ(v.reserved(), 0);
    }
  }
}

// ---- an own order with a held fill -----------------------------------------

// A hold on the resting order ends when the purchase of the same account gets to
// it, and the order goes to the tail of its level: the rest of the level trades
// first, and has to be paid for.
TYPED_TEST(VenueMarketFunds, AnOwnOrderWithAHeldFillLetsItsLevelTradeFirst)
{
  for (const OwnCase& c : {
           OwnCase{STPMode::CancelOldest, 480, 432, 4},  // 3 at 104 and 1 at 120
           OwnCase{STPMode::Decrement, 416, 312, 3},     // the last one is taken off
           OwnCase{STPMode::CancelNewest, 416, 312, 3},
           OwnCase{STPMode::CancelBoth, 416, 312, 3},
       })
  {
    for (const double shortBy : {0.0, 0.01})
    {
      SCOPED_TRACE(std::to_string(static_cast<int>(c.stp)) + (shortBy > 0 ? " short" : ""));
      Venue<TypeParam> v;
      v.pay(2, 1000);
      NewOrder own = limit(1, SELL, 104, 3, BUYER);
      own.lastLook = true;
      v.sellers({own, ask(3, 104, 3), ask(4, 120, 5)});
      v.send(limit(5, BUY, 104, 1, 2));
      EXPECT_NE(v.held, 0u);
      v.pay(BUYER, c.needs - shortBy);
      NewOrder o = market(BUY, 4);
      o.stp = c.stp;
      v.send(o);
      EXPECT_EQ(v.refused().has_value(), shortBy > 0);
      EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : c.buys);
      EXPECT_EQ(v.free(), c.needs - (shortBy > 0 ? shortBy : c.pays));
      EXPECT_EQ(v.reserved(), 0);
      v.expectSound();
    }
  }
}

// The held part is taken off the purchase as well: 5 less 3 are bought at 105.
TYPED_TEST(VenueMarketFunds, WhatAnOwnOrderHasHeldIsTakenOffWithIt)
{
  Venue<TypeParam> v;
  v.pay(2, 1000);
  NewOrder own = limit(1, SELL, 104, 3, BUYER);
  own.lastLook = true;
  v.sellers({own, ask(3, 105, 2), ask(4, 120, 5)});
  v.send(limit(5, BUY, 104, 1, 2));
  ASSERT_NE(v.held, 0u);
  v.pay(BUYER, 5 * 105);
  NewOrder o = market(BUY, 5);
  o.stp = STPMode::Decrement;
  v.send(o);
  EXPECT_EQ(v.refused(), std::nullopt);
  EXPECT_EQ(v.bought(), 2);
  EXPECT_EQ(v.free(), 5 * 105 - 2 * 105);
  EXPECT_EQ(v.reserved(), 0);
  v.expectSound();
}

// The own order's fill was held as it came in, not while it rested.
TYPED_TEST(VenueMarketFunds, AnOwnOrderHeldOnItsWayInLetsItsLevelTradeFirstToo)
{
  for (const double shortBy : {0.0, 0.01})
  {
    SCOPED_TRACE(shortBy);
    Venue<TypeParam> v;
    v.pay(2, 1000);
    NewOrder bid = limit(1, BUY, 104, 1, 2);
    bid.lastLook = true;
    v.send(bid);
    v.sellers({limit(3, SELL, 104, 3, BUYER)});
    ASSERT_NE(v.held, 0u);
    v.sellers({ask(4, 104, 5)});
    v.pay(BUYER, 4 * 104 - shortBy);
    NewOrder o = market(BUY, 4);
    o.stp = STPMode::CancelNewest;
    v.send(o);
    EXPECT_EQ(v.refused().has_value(), shortBy > 0);
    EXPECT_EQ(v.bought(), shortBy > 0 ? 0 : 4);
    EXPECT_EQ(v.free(), shortBy > 0 ? 4 * 104 - shortBy : 0);
    EXPECT_EQ(v.reserved(), 0);
    v.expectSound();
  }
}

// ---- anything at all -------------------------------------------------------

struct Dice
{
  std::mt19937 rng;
  int operator()(int from, int to)
  {
    return from + static_cast<int>(rng() % static_cast<uint32_t>(to - from + 1));
  }
};

constexpr uint64_t ACCOUNTS = 6;

// An order of any kind from one of the accounts, or the next move of the band.
template <class Book>
InboundCommand anything(Venue<Book>& v, Dice& pick, OrderId id)
{
  if (pick(1, 20) == 1)
  {
    const int half = pick(1, 10);
    return v.config.linearPerp || pick(1, 3) > 1 ? bands(100 - half, 100 + half) : bands(0, 0);
  }
  const int what = pick(1, 16);
  if (v.held != 0 && what == 1)
  {
    return LastLookDecision{std::exchange(v.held, 0), SYM, pick(1, 3) != 1, {}, v.holder};
  }
  const Side side = pick(0, 1) == 0 ? BUY : SELL;
  const double price = 100 + pick(-10, 10);
  const double size = pick(1, 8);
  NewOrder o = limit(id, side, price, size, static_cast<uint64_t>(pick(1, ACCOUNTS)));
  o.stp = static_cast<STPMode>(pick(0, 4));
  o.reduceOnly = v.config.linearPerp && pick(1, 3) == 1;
  if (what <= 4)
  {
    o.type = OrderType::MARKET;
    o.price = pick(0, 1) == 0 ? Price{} : px(pick(1, 200));
  }
  else if (what <= 6)
  {
    o.type = OrderType::STOP_MARKET;
    o.triggerPrice = o.price;
    o.price = Price{};
  }
  else if (v.engine.config().matchPolicy == MatchPolicy::PriceTimeFifo && pick(1, 3) == 1)
  {
    o.lastLook = true;
  }
  else if (pick(1, 4) == 1)
  {
    o.visibleQuantity = qty(1);
  }
  return o;
}

struct Terms
{
  const char* what;
  SymbolConfig config;
};

std::vector<Terms> allTerms()
{
  SymbolConfig proRata = spot();
  proRata.matchPolicy = MatchPolicy::ProRata;
  SymbolConfig perpProRata = perp();
  perpProRata.matchPolicy = MatchPolicy::ProRata;
  SymbolConfig capped = perp();
  capped.maxPositionQty = qty(6);
  return {{"spot", spot()},
          {"spot pro-rata", proRata},
          {"perp", perp()},
          {"perp with a cap", capped},
          {"perp pro-rata", perpProRata}};
}

template <class Book>
struct Opened : Venue<Book>
{
  Opened(const SymbolConfig& c, Dice& pick) : Venue<Book>(c, c.matchPolicy)
  {
    if (pick(0, 1) == 0)
    {
      this->engine.setStpGroup(1, 7);
      this->engine.setStpGroup(2, 7);
    }
    for (uint64_t a = 1; a <= ACCOUNTS; ++a)
    {
      this->pay(a, pick(0, 2000));
      this->give(a, pick(0, 40));
    }
  }
};

// Random orders over a band that moves and goes away. No account of a spot venue
// ever owes anything, and with the book empty nothing stays set aside.
TYPED_TEST(VenueMarketFunds, NoRunOfOrdersSpendsMoneyTheAccountDoesNotHave)
{
  for (const Terms& terms : allTerms())
  {
    for (uint32_t seed = 1; seed <= 200 && !this->HasFailure(); ++seed)
    {
      SCOPED_TRACE(std::string(terms.what) + " seed " + std::to_string(seed));
      Dice pick{std::mt19937(seed)};
      Opened<TypeParam> v(terms.config, pick);
      for (OrderId id = 1; id <= 150 && !this->HasFailure(); ++id)
      {
        v.send(anything(v, pick, id));
        if (terms.config.linearPerp)
        {
          v.ledger.forEachBalanceSplit([](uint64_t account, AssetId asset, Amount, Amount kept)
                                       { EXPECT_TRUE(kept >= 0) << "account " << account << " asset " << asset; });
        }
        else
        {
          v.expectSound();
        }
      }
      if (!terms.config.linearPerp)
      {
        v.now += 2'000'000;  // the last-look window is over
        v.send(AdminCmd{SYM, AdminAction::HaltAndCancelAll, {}});
        v.ledger.forEachBalanceSplit([](uint64_t account, AssetId asset, Amount, Amount kept)
                                     { EXPECT_TRUE(kept == 0) << "account " << account << " asset " << asset; });
        v.expectSound();
      }
    }
  }
}

// The bound itself. The same book three times: once to see the worst price the
// order gets, then with just the money for that price, then with a cent less.
TYPED_TEST(VenueMarketFunds, ThePurchaseNeedsTheWorstPriceItGetsAndNoMore)
{
  size_t traded = 0;
  size_t above = 0;
  for (const Terms& terms : allTerms())
  {
    const SymbolConfig& c = terms.config;
    const bool exact = c.matchPolicy == MatchPolicy::PriceTimeFifo;
    for (uint32_t seed = 1; seed <= 1500 && !this->HasFailure(); ++seed)
    {
      SCOPED_TRACE(std::string(terms.what) + " seed " + std::to_string(seed));
      NewOrder o;
      const auto run = [&](Amount funds)
      {
        Dice pick{std::mt19937(seed)};
        auto v = std::make_unique<Opened<TypeParam>>(c, pick);
        const OrderId orders = static_cast<OrderId>(pick(5, 40));
        for (OrderId id = 1; id <= orders; ++id)
        {
          v->send(anything(*v, pick, id));
        }
        const uint64_t buyer = static_cast<uint64_t>(pick(1, ACCOUNTS));
        const Side side = c.linearPerp && pick(0, 1) == 0 ? SELL : BUY;
        const bool priced = pick(0, 1) == 1;
        const double price = pick(1, 200);
        o = limit(TAKER, side, priced ? price : 0, pick(1, 12), buyer);
        o.type = OrderType::MARKET;
        o.stp = static_cast<STPMode>(pick(0, 4));
        const Amount left = v->ledger.available(buyer, QUOTE);
        v->send(Withdraw{buyer, QUOTE, {}, static_cast<int64_t>(left), SYM});
        // A perp account that lost more than it had owes the rest.
        const Amount debt = left < 0 ? -left : Amount{0};
        v->send(Deposit{buyer, QUOTE, {}, static_cast<int64_t>(funds + debt), SYM});
        v->send(o);
        return v;
      };
      const auto rich = run(money(1000000));
      if (rich->refused())
      {
        EXPECT_NE(rich->refused(), RejectReason::InsufficientFunds);
        continue;
      }
      Price worst{};
      for (const auto& e : rich->events)
      {
        if (const auto* t = std::get_if<Trade>(&e); t != nullptr && t->takerId == TAKER)
        {
          worst = std::max(worst, t->price);
        }
        else if (const auto* h = std::get_if<FillHeld>(&e); h != nullptr && h->takerId == TAKER)
        {
          worst = std::max(worst, h->price);
        }
      }
      const Price top = rich->engine.config().maxPrice;
      traded += !worst.isZero();
      above += worst > top;
      const Price counted = std::max(worst, top);
      Amount needs = money(counted.toDouble() * o.quantity.toDouble());
      if (c.linearPerp)
      {
        needs = needs * c.initialMarginBps / 10000;
      }
      if (exact)
      {
        EXPECT_EQ(run(needs)->refused(), std::nullopt) << o.quantity.toDouble() << " at " << counted.toDouble();
      }
      if (needs > 0)
      {
        EXPECT_EQ(run(needs - money(0.01))->refused(), RejectReason::InsufficientFunds)
            << o.quantity.toDouble() << " at " << counted.toDouble();
      }
    }
  }
  EXPECT_GT(traded, 2000u);
  EXPECT_GT(above, 1000u);
}

// Long accounts that offer their position more than once, plain and reduce-only,
// whole and as icebergs.
TYPED_TEST(VenueMarketFunds, ThePurchaseIsFundedPastOrdersThatShareAPosition)
{
  size_t beyond = 0;
  for (const MatchPolicy policy : {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata})
  {
    for (uint32_t seed = 1; seed <= 2000 && !this->HasFailure(); ++seed)
    {
      SCOPED_TRACE((policy == MatchPolicy::ProRata ? "pro-rata, seed " : "seed ") + std::to_string(seed));
      const auto run = [&](Amount funds)
      {
        Dice pick{std::mt19937(seed)};
        auto v = std::make_unique<Venue<TypeParam>>(perp(), policy);
        OrderId id = 1;
        for (const uint64_t a : {1, 2, 3, 4})
        {
          v->pay(a, 100'000);
        }
        for (const uint64_t a : {1, 2})
        {
          const int position = pick(1, 10);
          v->all(limit(id, BUY, 100, position, a), limit(id + 1, SELL, 100, position, 4));
          id += 2;
        }
        for (int n = pick(2, 6); n > 0; --n)
        {
          const double price = pick(104, 106);
          const double size = pick(1, 8);
          NewOrder o = limit(id++, SELL, price, size, static_cast<uint64_t>(pick(1, 2)));
          o.visibleQuantity = pick(0, 1) == 0 ? qty(pick(1, 3)) : Quantity{};
          o.reduceOnly = pick(0, 1) == 0;
          v->send(o);
        }
        v->all(limit(id, SELL, 108, 40, 3), bands(97, 103));
        const NewOrder o = market(BUY, pick(1, 30));
        v->send(Deposit{BUYER, QUOTE, {}, static_cast<int64_t>(funds), SYM});
        v->send(o);
        return std::pair{std::move(v), o.quantity};
      };
      const auto [rich, bought] = run(money(1'000'000));
      ASSERT_EQ(rich->refused(), std::nullopt);
      Price worst = px(103);
      for (const auto& e : rich->events)
      {
        if (const auto* t = std::get_if<Trade>(&e))
        {
          worst = std::max(worst, t->price);
        }
      }
      beyond += worst == px(108);
      const Amount needs = money(worst.toDouble() * bought.toDouble()) / 10;
      EXPECT_EQ(run(needs - money(0.01)).first->refused(), RejectReason::InsufficientFunds)
          << bought.toDouble() << " at " << worst.toDouble();
    }
  }
  EXPECT_GT(beyond, 500u);
}

}  // namespace
