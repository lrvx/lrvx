/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a sale of a perpetual sets aside. The price of a sell order is the lowest
 * it takes. It trades at that of the bid it meets, or at the price an auction
 * clears at, and the higher that is, the more margin the position needs.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t SELLER = 50;
constexpr OrderId SALE = 500;
constexpr Side BUY = Side::BUY;
constexpr Side SELL = Side::SELL;
// Far more than any command here has reason to print. An auction that does not
// end fails its test at this many instead of hanging it.
constexpr size_t MOST_TRADES = 1000;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Amount money(double v) { return amountOf(Volume::fromDouble(v)); }

// One tenth of what a position traded at.
SymbolConfig perp()
{
  SymbolConfig c;
  c.id = SYM;
  c.baseAsset = 0;
  c.quoteAsset = QUOTE;
  c.tickSize = px(0.01);
  c.minPrice = px(1);
  c.maxPrice = px(1000);
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  c.lastLookWindowNs = DurationNs{1'000'000};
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

// Orders of accounts of their own, which have the money for them.
NewOrder bid(OrderId id, double p, double q) { return limit(id, BUY, p, q, id); }
NewOrder ask(OrderId id, double p, double q) { return limit(id, SELL, p, q, id); }
NewOrder asked(OrderId id, double p, double q)
{
  NewOrder o = bid(id, p, q);
  o.lastLook = true;
  return o;
}

NewOrder sale(double p, double q) { return limit(SALE, SELL, p, q, SELLER); }

NewOrder market(double q)
{
  NewOrder o = sale(0, q);
  o.type = OrderType::MARKET;
  return o;
}

ModifyOrder amend(double p, double q)
{
  ModifyOrder m;
  m.id = SALE;
  m.symbol = SYM;
  m.newPrice = px(p);
  m.newQty = qty(q);
  m.accountId = SELLER;
  return m;
}

CancelOrder cancel() { return CancelOrder{SALE, SYM, {}, SELLER}; }

SetBands bands(double low, double high) { return SetBands{SYM, {}, px(low), px(high)}; }

const AdminCmd COLLECT{SYM, AdminAction::BeginPreOpen, {}};
const AdminCmd UNCROSS{SYM, AdminAction::OpenContinuous, {}};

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
  std::vector<FillHeld> held;
  int64_t now{0};
  size_t printed{0};  // trades of the last command
  Amount lowest{0};   // the least free money the seller ever had, if below zero

  explicit Venue(const SymbolConfig& c = perp())
      : config(c),
        engine(c, [this](const OutboundEvent& e)
               { hear(e); }, makeBook<Book>(), c.matchPolicy)
  {
    engine.setLedger(&ledger, VENUE_ACCT);
  }
  Venue(const Venue&) = delete;

  void hear(const OutboundEvent& e)
  {
    events.push_back(e);
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      held.push_back(*h);
    }
    lowest = std::min(lowest, ledger.available(SELLER, QUOTE));
    if (std::holds_alternative<Trade>(e) && ++printed > MOST_TRADES)
    {
      throw std::runtime_error("one command printed more than " + std::to_string(MOST_TRADES) + " trades");
    }
  }

  void begin()
  {
    events.clear();
    printed = 0;
  }
  void send(const InboundCommand& c)
  {
    begin();
    engine.submit(c, ++now);
  }
  template <class... Commands>
  void all(const Commands&... c)
  {
    (send(c), ...);
  }
  void pay(uint64_t account, double quote)
  {
    send(Deposit{account, QUOTE, {}, static_cast<int64_t>(money(quote)), SYM});
  }
  void others(const std::vector<NewOrder>& orders)
  {
    for (const NewOrder& o : orders)
    {
      pay(o.accountId, 10'000);
      send(o);
    }
  }
  void decide(size_t hold, bool accept)
  {
    send(LastLookDecision{held.at(hold).heldId, SYM, accept, {}, held.at(hold).makerAccount});
  }

  double sold() const { return -engine.positionQty(SELLER) / 1e8; }
  double free(uint64_t account = SELLER) const
  {
    return static_cast<double>(ledger.available(account, QUOTE)) / static_cast<double>(money(1));
  }
  double reserved(uint64_t account = SELLER) const
  {
    return static_cast<double>(ledger.reserved(account, QUOTE)) / static_cast<double>(money(1));
  }
  double resting() const
  {
    const RestingOrder* o = engine.book().find(SALE);
    return o == nullptr ? 0 : (o->leaves + o->hidden).toDouble();
  }
  std::optional<RejectReason> refused() const
  {
    for (const auto& e : events)
    {
      if (const auto* r = std::get_if<OrderRejected>(&e); r != nullptr && r->id == SALE)
      {
        return r->reason;
      }
    }
    return std::nullopt;
  }
  // "reason, leaves, filled" of the sale's end.
  std::string canceled() const
  {
    std::ostringstream all;
    for (const auto& e : events)
    {
      if (const auto* c = std::get_if<OrderCanceled>(&e); c != nullptr && c->id == SALE)
      {
        EXPECT_EQ(c->account, SELLER);
        EXPECT_EQ(c->clientOrderId, 1000 + SALE);
        all << toString(c->reason) << ", " << c->leavesQty.toDouble() << ", " << c->cumQty.toDouble() << ";";
      }
    }
    return all.str();
  }
  size_t trades() const
  {
    return static_cast<size_t>(std::count_if(events.begin(), events.end(), [](const auto& e)
                                             { return std::holds_alternative<Trade>(e); }));
  }
};

template <class Book>
class VenuePerpSaleMargin : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenuePerpSaleMargin, Books);

// ---- meeting a bid ---------------------------------------------------------

// The ways a sell order with a price comes to a book it crosses.
enum class Way
{
  Limit,
  Ioc,
  Fok,
  Gtd,
  Iceberg,
  Stop,
  Quote,
  Amend,
};
constexpr std::array WAYS{Way::Limit, Way::Ioc, Way::Fok, Way::Gtd, Way::Iceberg, Way::Stop, Way::Quote, Way::Amend};
constexpr std::array RESTING_WAYS{Way::Limit, Way::Gtd, Way::Iceberg, Way::Stop, Way::Quote, Way::Amend};

template <class Book>
void arrive(Venue<Book>& v, Way way, double p, double q)
{
  NewOrder o = sale(p, q);
  switch (way)
  {
    case Way::Limit:
      break;
    case Way::Ioc:
      o.tif = TimeInForce::IOC;
      break;
    case Way::Fok:
      o.tif = TimeInForce::FOK;
      break;
    case Way::Gtd:
      o.tif = TimeInForce::GTD;
      o.expiryNs = SeqNanos{1'000'000'000};
      break;
    case Way::Iceberg:
      o.visibleQuantity = qty(1);
      break;
    case Way::Stop:
      o.type = OrderType::STOP_LIMIT;
      o.triggerPrice = px(300);
      v.send(o);
      v.others({bid(31, 300, 1), ask(32, 300, 1)});  // the print that sets it off
      return;
    case Way::Quote:
    {
      Quote both;
      both.symbol = SYM;
      both.bidId = SALE + 1;
      both.askId = SALE;
      both.askPrice = px(p);
      both.askQty = qty(q);
      both.accountId = SELLER;
      both.clientOrderId = 1000 + SALE;
      v.send(both);
      return;
    }
    case Way::Amend:
      v.all(sale(400, 1), amend(p, q));
      return;
  }
  v.send(o);
}

TYPED_TEST(VenuePerpSaleMargin, TheMarginIsThatOfTheBidItMeets)
{
  for (const MatchPolicy policy : {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata})
  {
    for (const Way way : WAYS)
    {
      for (const double paid : {50.0, 49.99})
      {
        SCOPED_TRACE("way " + std::to_string(static_cast<int>(way)) + " paid " + std::to_string(paid));
        SymbolConfig c = perp();
        c.matchPolicy = policy;
        Venue<TypeParam> v(c);
        v.pay(SELLER, paid);
        v.others({bid(1, 100, 5)});
        arrive(v, way, 1, 5);
        EXPECT_EQ(v.sold(), paid == 50 ? 5 : 0);
        EXPECT_EQ(v.reserved(), paid == 50 ? 50 : 0);
        EXPECT_EQ(v.free(), paid == 50 ? 0 : paid);
        EXPECT_EQ(v.refused(), paid == 50 ? std::nullopt : std::optional{RejectReason::InsufficientFunds});
        EXPECT_EQ(v.resting(), 0);
      }
    }
  }
}

// The whole order is counted at the best bid, and the part of it that comes to
// rest at its own price: from there it cannot trade at a better one.
TYPED_TEST(VenuePerpSaleMargin, TheRestOfTheOrderCountsAtItsOwnPrice)
{
  for (const Way way : RESTING_WAYS)
  {
    for (const double paid : {80.0, 79.99})
    {
      SCOPED_TRACE("way " + std::to_string(static_cast<int>(way)) + " paid " + std::to_string(paid));
      Venue<TypeParam> v;
      v.pay(SELLER, paid);
      v.others({bid(1, 100, 2), bid(2, 90, 3)});
      arrive(v, way, 50, 8);
      if (paid < 80)
      {
        EXPECT_EQ(v.refused(), RejectReason::InsufficientFunds);
        EXPECT_EQ(v.sold(), 0);
        EXPECT_EQ(v.free(), paid);
        continue;
      }
      EXPECT_EQ(v.sold(), 5);
      EXPECT_EQ(v.resting(), 3);
      EXPECT_EQ(v.reserved(), 50 + 15);
      EXPECT_EQ(v.free(), 15);

      v.others({bid(3, 50, 1)});
      EXPECT_EQ(v.sold(), 6);
      EXPECT_EQ(v.reserved(), 50 + 15);
      v.send(cancel());
      EXPECT_EQ(v.reserved(), 50 + 5);
      EXPECT_EQ(v.free(), 25);
    }
  }
}

TYPED_TEST(VenuePerpSaleMargin, ASaleThatMeetsNothingCountsAtItsOwnPrice)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 55);
  v.others({bid(1, 109, 5)});
  v.send(sale(110, 5));
  EXPECT_EQ(v.refused(), std::nullopt);
  EXPECT_EQ(v.reserved(), 55);
  EXPECT_EQ(v.free(), 0);
}

// It never trades on its way in, so it is told what is wrong with it.
TYPED_TEST(VenuePerpSaleMargin, APostOnlySaleIsStillToldItWouldCross)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 10);
  v.others({bid(1, 100, 100)});
  NewOrder o = sale(1, 100);
  o.postOnly = true;
  v.send(o);
  EXPECT_EQ(v.refused(), RejectReason::PostOnlyWouldCross);
  EXPECT_EQ(v.free(), 10);
}

// Its own bid at 110 gives way, and the next one is of somebody else.
TYPED_TEST(VenuePerpSaleMargin, ASaleCountsAtTheBidAfterItsOwn)
{
  for (const double paid : {61.0, 60.99})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v;
    v.pay(SELLER, paid);
    v.send(limit(9, BUY, 110, 1, SELLER));
    v.others({bid(1, 100, 5)});
    NewOrder o = sale(1, 5);
    o.stp = STPMode::CancelOldest;
    v.send(o);
    EXPECT_EQ(v.sold(), paid == 61 ? 5 : 0);
    EXPECT_EQ(v.reserved(), paid == 61 ? 50 : 11);
  }
}

TYPED_TEST(VenuePerpSaleMargin, AReduceOnlySaleNeedsNone)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  v.others({ask(1, 100, 5)});
  v.send(limit(9, BUY, 100, 5, SELLER));
  ASSERT_EQ(v.free(), 0);
  v.others({bid(2, 100, 3)});
  NewOrder o = sale(1, 5);
  o.reduceOnly = true;
  v.send(o);
  EXPECT_EQ(v.sold(), -2);
  EXPECT_EQ(v.resting(), 2);
  EXPECT_EQ(v.reserved(), 20);
  EXPECT_EQ(v.free(), 30);
}

// 8 sold against a long of 5: the part that closes it gives back its own margin
// and that of the position, and the part that opens a short is margined at 100.
TYPED_TEST(VenuePerpSaleMargin, ASaleThroughALongKeepsTheMarginOfTheShort)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 130);
  v.others({ask(1, 100, 5)});
  v.send(limit(9, BUY, 100, 5, SELLER));
  v.others({bid(2, 100, 8)});
  v.send(sale(1, 8));
  EXPECT_EQ(v.sold(), 3);
  EXPECT_EQ(v.reserved(), 30);
  EXPECT_EQ(v.free(), 100);
}

// ---- last look -------------------------------------------------------------

enum class End
{
  Accepted,
  Refused,
  TimedOut,
  Canceled,
};

// 3 of the 5 are held at 100, and 2 rest at 60. As long as the maker decides,
// the money for the held part is not taken for free.
TYPED_TEST(VenuePerpSaleMargin, AHeldPartKeepsItsMarginUntilTheMakerDecides)
{
  for (const Way way : RESTING_WAYS)
  {
    for (const End end : {End::Accepted, End::Refused, End::TimedOut, End::Canceled})
    {
      SCOPED_TRACE("way " + std::to_string(static_cast<int>(way)) + " end " + std::to_string(static_cast<int>(end)));
      Venue<TypeParam> v;
      v.pay(SELLER, 50);
      v.others({asked(1, 100, 3)});
      arrive(v, way, 60, 5);
      ASSERT_EQ(v.held.size(), 1u);
      EXPECT_EQ(v.resting(), 2);
      EXPECT_EQ(v.reserved(), 50);
      switch (end)
      {
        case End::Accepted:
          v.decide(0, true);
          EXPECT_EQ(v.sold(), 3);
          EXPECT_EQ(v.resting(), 2);
          EXPECT_EQ(v.reserved(), 30 + 12);
          EXPECT_EQ(v.free(), 8);
          break;
        case End::Refused:
        case End::TimedOut:
          if (end == End::Refused)
          {
            v.decide(0, false);
          }
          else
          {
            v.now += 2'000'000;
            v.send(TimeTick{SYM});
          }
          EXPECT_EQ(v.sold(), 0);
          EXPECT_EQ(v.resting(), 5);
          EXPECT_EQ(v.reserved(), 30);
          EXPECT_EQ(v.free(), 20);
          break;
        case End::Canceled:
          v.send(cancel());
          EXPECT_EQ(v.sold(), 0);
          EXPECT_EQ(v.resting(), 0);
          EXPECT_EQ(v.free(), 50);
          break;
      }
    }
  }
}

TYPED_TEST(VenuePerpSaleMargin, TheLastOfSeveralHoldsFreesTheRest)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  v.others({asked(1, 100, 2), asked(2, 90, 1)});
  v.send(sale(60, 5));
  ASSERT_EQ(v.held.size(), 2u);
  v.decide(0, true);
  EXPECT_EQ(v.sold(), 2);
  EXPECT_EQ(v.reserved(), 50);
  v.decide(1, true);
  EXPECT_EQ(v.sold(), 3);
  EXPECT_EQ(v.reserved(), 30 + 12);
  EXPECT_EQ(v.free(), 8);
}

// The part that rests trades first and leaves the held one what it needs.
TYPED_TEST(VenuePerpSaleMargin, TheRestTradesWithoutTheMoneyOfTheHeldPart)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  v.others({asked(1, 100, 3)});
  v.send(sale(60, 5));
  v.others({bid(2, 60, 2)});
  EXPECT_EQ(v.sold(), 2);
  EXPECT_EQ(v.reserved(), 50);
  v.decide(0, true);
  EXPECT_EQ(v.sold(), 5);
  EXPECT_EQ(v.reserved(), 50);
}

TYPED_TEST(VenuePerpSaleMargin, AnOrderThatIsGoneKeepsTheMarginOfItsHeldPart)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  v.others({asked(1, 100, 3)});
  arrive(v, Way::Ioc, 60, 5);
  EXPECT_EQ(v.resting(), 0);
  EXPECT_EQ(v.reserved(), 30);
  v.decide(0, true);
  EXPECT_EQ(v.sold(), 3);
  EXPECT_EQ(v.reserved(), 30);
}

template <class Book>
void restart(const Venue<Book>& from, Venue<Book>& to)
{
  const std::string path = test::tmpPath("perp_sale_margin", ".journal");
  {
    Journal out(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
    from.engine.writeSnapshot(out);
    out.flush();
  }
  for (const auto& [ts, c] : Journal::loadTimed(path))
  {
    ASSERT_TRUE(to.engine.applySnapshotRecord(c, ts)) << "record " << c.index();
  }
  std::remove(path.c_str());
  to.now = from.now;
  to.held = from.held;
  EXPECT_EQ(to.engine.stateHash(), from.engine.stateHash());
}

TYPED_TEST(VenuePerpSaleMargin, ARestartFreesTheSameWhenTheHoldEnds)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  v.others({asked(1, 100, 3)});
  v.send(sale(60, 5));
  Venue<TypeParam> w;
  restart(v, w);
  for (Venue<TypeParam>* one : {&v, &w})
  {
    EXPECT_EQ(one->reserved(), 50);
    one->decide(0, true);
    EXPECT_EQ(one->reserved(), 30 + 12);
  }
  EXPECT_EQ(w.engine.stateHash(), v.engine.stateHash());
}

// ---- auctions --------------------------------------------------------------

struct Funds
{
  double paid;
  double lot;
  double sells;  // of the 3 it wants to
};

// 3 offered at 90 clear at 100. What the money does not reach is canceled, and
// how the buyers slice their orders makes no difference to it.
TYPED_TEST(VenuePerpSaleMargin, AnAuctionTopsTheMarginUpToItsPrice)
{
  const std::vector<std::vector<double>> buyers{{6}, {1, 1, 1, 1, 1, 1}, {3, 3}, {2, 1, 3}};
  for (const Funds& f : {Funds{30, 0, 3}, Funds{40, 0, 3}, Funds{28, 0, 2.8}, Funds{27, 0, 2.7}, Funds{29.99, 0, 2.999},
                         Funds{28, 1, 2}, Funds{27, 1, 2}, Funds{30, 1, 3}, Funds{28, 3, 0}})
  {
    for (const std::vector<double>& slices : buyers)
    {
      for (const bool early : {false, true})
      {
        for (const bool iceberg : {false, true})
        {
          if (f.lot == 3 && (slices.front() < 3 || iceberg))
          {
            continue;  // no such orders there
          }
          SCOPED_TRACE("paid " + std::to_string(f.paid) + " lot " + std::to_string(f.lot) + " buyers " +
                       std::to_string(slices.size()) + (early ? " early" : "") + (iceberg ? " iceberg" : ""));
          SymbolConfig c = perp();
          c.lotSize = qty(f.lot);
          Venue<TypeParam> v(c);
          v.pay(SELLER, f.paid);
          NewOrder o = sale(90, 3);
          o.visibleQuantity = iceberg ? qty(1) : Quantity{};
          if (early)
          {
            v.all(o, COLLECT);
          }
          else
          {
            v.all(COLLECT, o);
          }
          EXPECT_EQ(v.reserved(), 27);
          v.others({ask(1, 100, 3)});
          for (size_t i = 0; i < slices.size(); ++i)
          {
            v.others({bid(10 + i, 100, slices[i])});
          }
          v.send(UNCROSS);
          EXPECT_NEAR(v.sold(), f.sells, 1e-9);
          EXPECT_EQ(v.engine.positionQty(1), -qty(3).raw());
          EXPECT_NEAR(v.reserved(), 10 * f.sells, 1e-6);
          EXPECT_NEAR(v.free(), f.paid - 10 * f.sells, 1e-6);
          EXPECT_EQ(v.resting(), 0);
          std::ostringstream end;
          if (f.sells < 3)
          {
            end << "InsufficientFunds, " << 3 - f.sells << ", " << f.sells << ";";
          }
          EXPECT_EQ(v.canceled(), end.str());
        }
      }
    }
  }
}

// Which bids it meets is not known before the uncross.
TYPED_TEST(VenuePerpSaleMargin, ACollectedSaleCountsAtItsOwnPriceAtFirst)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 27);
  v.send(COLLECT);
  v.others({bid(1, 100, 3)});
  v.send(sale(90, 3));
  EXPECT_EQ(v.refused(), std::nullopt);
  EXPECT_EQ(v.reserved(), 27);
}

// The account came to owe more than it has. What its order set aside is still
// there for the order.
TYPED_TEST(VenuePerpSaleMargin, AnAccountInDebtSellsWhatItsOrderBacks)
{
  struct Case
  {
    double at;
    double wanted;
    double sells;
    const char* end;
  };
  for (const Case& c : {Case{90, 2, 2, ""}, Case{90, 3, 3, ""}, Case{100, 6, 2.7, "InsufficientFunds, 0.3, 2.7;"}})
  {
    SCOPED_TRACE(std::to_string(c.wanted) + " wanted at " + std::to_string(c.at));
    Venue<TypeParam> v;
    v.pay(SELLER, 27);
    v.all(COLLECT, sale(90, 3));
    v.ledger.credit(SELLER, QUOTE, -money(50));
    v.others({ask(1, 100, 3), bid(2, c.at, c.wanted)});
    v.send(UNCROSS);
    EXPECT_NEAR(v.sold(), c.sells, 1e-9);
    EXPECT_EQ(v.canceled(), c.end);
    EXPECT_EQ(v.free(), -50);
  }
}

// Band 90 to 100, and a bid of 120 from before it was narrowed.
template <class Book>
void collectAboveTheBand(Venue<Book>& v, double wanted)
{
  v.others({bid(1, 120, wanted)});
  v.all(bands(90, 100), COLLECT, market(5));
}

TYPED_TEST(VenuePerpSaleMargin, AnAuctionTopsUpAMarketSaleToo)
{
  for (const auto& [paid, sells] : {std::pair{60.0, 5.0}, std::pair{54.0, 4.5}, std::pair{50.0, 4.1666666}})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v;
    v.pay(SELLER, paid);
    collectAboveTheBand(v, 5);
    EXPECT_EQ(v.reserved(), 50);
    v.send(UNCROSS);
    EXPECT_NEAR(v.sold(), sells, 1e-6);
    EXPECT_NEAR(v.reserved(), 12 * sells, 1e-5);
    EXPECT_EQ(v.canceled().substr(0, 17), sells == 5 ? "" : "InsufficientFunds");
  }
}

// It waits at 90 and sets aside what 100 asks for, also after an amend.
TYPED_TEST(VenuePerpSaleMargin, AnAmendedMarketSaleSetsAsideTheMostItCanNeed)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  v.all(bands(90, 100), COLLECT, market(3), amend(90, 5));
  EXPECT_EQ(v.reserved(), 50);
  EXPECT_EQ(v.free(), 0);
  v.others({bid(1, 100, 6)});
  v.send(UNCROSS);
  EXPECT_EQ(v.sold(), 5);
  EXPECT_EQ(v.canceled(), "");
}

// Its own reservation covers what the bid takes. Nothing else would have been
// left of the rest anyway, so that is not what ended it.
TYPED_TEST(VenuePerpSaleMargin, TheRestOfAMarketSaleFindsNoBuyerRatherThanNoMoney)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 50);
  collectAboveTheBand(v, 4);
  v.send(UNCROSS);
  EXPECT_EQ(v.sold(), 4);
  EXPECT_EQ(v.reserved(), 48);
  EXPECT_EQ(v.free(), 2);
  EXPECT_EQ(v.canceled(), "MarketResidual, 1, 4;");
}

// The first pass clears at 120 and takes 2 of the bids there: the other 3 are of
// the seller's own firm. The second one clears at 100, inside the band, and the
// money that is left buys less than its volume.
TYPED_TEST(VenuePerpSaleMargin, AMarketSaleIsFundedInEveryPass)
{
  Venue<TypeParam> v;
  v.engine.setStpGroup(SELLER, 7);
  v.engine.setStpGroup(3, 7);
  v.pay(SELLER, 50);
  NewOrder own = bid(3, 120, 3);
  own.stp = STPMode::CancelNewest;
  v.others({own, bid(1, 120, 2)});
  v.all(bands(90, 100), COLLECT, market(5));
  v.others({bid(2, 100, 3)});
  v.send(UNCROSS);
  EXPECT_EQ(v.sold(), 2 + 2.6);
  EXPECT_EQ(v.reserved(), 24 + 26);
  EXPECT_EQ(v.canceled(), "InsufficientFunds, 0.4, 4.6;");
}

// The same with a limit sale. It cannot stay for the next pass: 25 is left, and
// 3 at 90 ask for 27.
TYPED_TEST(VenuePerpSaleMargin, ASaleWithoutBackingDoesNotStayInTheBook)
{
  for (const double paid : {45.0, 47.0})
  {
    for (const bool iceberg : {false, true})
    {
      SCOPED_TRACE(std::to_string(paid) + (iceberg ? " iceberg" : ""));
      Venue<TypeParam> v;
      v.engine.setStpGroup(SELLER, 7);
      v.engine.setStpGroup(3, 7);
      v.pay(SELLER, paid);
      NewOrder o = sale(90, 5);
      o.visibleQuantity = iceberg ? qty(1) : Quantity{};
      NewOrder own = bid(3, 100, 4);
      own.stp = STPMode::CancelNewest;
      v.all(COLLECT, o);
      v.others({own, bid(1, 100, 2), ask(4, 100, 1)});
      v.send(UNCROSS);
      EXPECT_EQ(v.sold(), 2);
      EXPECT_EQ(v.canceled(), paid == 45 ? "InsufficientFunds, 3, 2;" : "");
      EXPECT_EQ(v.resting(), paid == 45 ? 0 : 3);
      EXPECT_EQ(v.reserved(), paid == 45 ? 20 : 47);
      EXPECT_EQ(v.free(), paid == 45 ? 25 : 0);
    }
  }
}

// The same with 3 more that a bid at 90 holds. They go with the rest, and the
// maker has nothing left to accept.
TYPED_TEST(VenuePerpSaleMargin, ASaleWithoutBackingTakesItsHeldPartAlong)
{
  Venue<TypeParam> v;
  v.engine.setStpGroup(SELLER, 7);
  v.engine.setStpGroup(3, 7);
  v.pay(SELLER, 72);
  NewOrder o = sale(90, 8);
  o.lastLook = true;
  v.send(o);
  v.others({bid(1, 90, 3)});
  ASSERT_EQ(v.held.size(), 1u);
  NewOrder own = bid(3, 100, 4);
  own.stp = STPMode::CancelNewest;
  v.send(COLLECT);
  v.others({own, bid(2, 100, 2), ask(4, 100, 1)});
  v.send(UNCROSS);
  EXPECT_EQ(v.canceled(), "InsufficientFunds, 6, 2;");
  v.decide(0, true);
  EXPECT_EQ(v.sold(), 2);
  EXPECT_EQ(v.reserved(), 20);
  EXPECT_EQ(v.free(), 52);
}

// Nothing of it stays behind: the next order under its id does not expire when it
// would have.
TYPED_TEST(VenuePerpSaleMargin, ASaleTheAuctionPulledIsForgotten)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 27);
  NewOrder o = sale(90, 3);
  o.tif = TimeInForce::GTD;
  o.expiryNs = SeqNanos{1'000'000};
  v.all(COLLECT, o);
  v.others({ask(1, 100, 3), bid(2, 100, 6)});
  v.send(UNCROSS);
  ASSERT_EQ(v.canceled(), "InsufficientFunds, 0.3, 2.7;");
  v.pay(SELLER, 100);
  NewOrder next = sale(101, 3);
  next.clientOrderId = 1;
  v.send(next);
  ASSERT_EQ(v.resting(), 3);
  v.now = 2'000'000;
  v.send(TimeTick{SYM});
  EXPECT_EQ(v.resting(), 3);
}

// The part that closes a long needs no money and gives some back, which then pays
// for the part that opens the short.
TYPED_TEST(VenuePerpSaleMargin, AnAuctionSpendsWhatAClosedLongGivesBack)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 75);
  v.others({ask(1, 100, 3)});
  v.all(limit(9, BUY, 100, 3, SELLER), COLLECT, sale(90, 5));
  ASSERT_EQ(v.free(), 0);
  v.others({ask(4, 100, 1), bid(2, 100, 6)});
  v.send(UNCROSS);
  EXPECT_EQ(v.sold(), 2);
  EXPECT_EQ(v.canceled(), "");
  EXPECT_EQ(v.reserved(), 20);
  EXPECT_EQ(v.free(), 55);
}

TYPED_TEST(VenuePerpSaleMargin, AnAuctionAsksNothingOfAReduceOnlySale)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 30);
  v.others({ask(1, 100, 3)});
  NewOrder o = sale(90, 3);
  o.reduceOnly = true;
  v.all(limit(9, BUY, 100, 3, SELLER), COLLECT, o);
  v.others({ask(4, 100, 1), bid(2, 100, 4)});
  v.send(UNCROSS);
  EXPECT_EQ(v.sold(), 0);
  EXPECT_EQ(v.canceled(), "");
  EXPECT_EQ(v.free(), 30);
}

// Without self-trade prevention an account can buy from itself, and has the same
// position after that as before.
TYPED_TEST(VenuePerpSaleMargin, AnAuctionAsksNothingForASaleToItself)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 95);
  v.all(COLLECT, sale(90, 5), limit(9, BUY, 100, 5, SELLER));
  ASSERT_EQ(v.free(), 0);
  v.others({ask(4, 100, 1), bid(2, 100, 1)});
  v.send(UNCROSS);
  EXPECT_EQ(v.sold(), 0);
  EXPECT_EQ(v.trades(), 2u);
  EXPECT_EQ(v.canceled(), "");
  EXPECT_EQ(v.free(), 95);
}

// The held 3 keep their margin of 27 while the free 2 trade at 100.
TYPED_TEST(VenuePerpSaleMargin, AnAuctionLeavesTheHeldPartItsMargin)
{
  for (const double paid : {47.0, 45.0})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v;
    v.pay(SELLER, paid);
    NewOrder o = sale(90, 5);
    o.lastLook = true;
    v.send(o);
    v.others({bid(1, 90, 3)});
    ASSERT_EQ(v.held.size(), 1u);
    v.send(COLLECT);
    v.others({ask(4, 100, 1), bid(2, 100, 2), bid(3, 100, 1)});
    v.send(UNCROSS);
    if (paid == 47)
    {
      EXPECT_EQ(v.sold(), 2);
      EXPECT_EQ(v.reserved(), 20 + 27);
      EXPECT_EQ(v.canceled(), "");
      v.decide(0, true);
      EXPECT_EQ(v.sold(), 5);
      EXPECT_EQ(v.reserved(), 47);
      continue;
    }
    // Short by 2 it takes the held part back first, and 3 are sold in all.
    EXPECT_EQ(v.sold(), 3);
    EXPECT_EQ(v.reserved(), 30);
    EXPECT_EQ(v.free(), 15);
    EXPECT_EQ(v.canceled(), "InsufficientFunds, 2, 3;");
  }
}

// ---- an auction the seller's money does not last for -----------------------

// The margin of one raw unit rounds to zero in all of these, so money that has
// run out still covers one more, and then one more.

// What the last command did to the sale: these fills, and the rest of `wanted`
// canceled for want of money right behind the last of them.
template <class Book>
void expectMoneyEnded(const Venue<Book>& v, const std::vector<double>& fills, double wanted, double paid,
                      double marginOfOne = 0.5)
{
  constexpr double ROUNDING = 1e-6;
  std::vector<double> sold;
  int64_t total = 0;
  size_t last = 0;
  size_t cancels = 0;
  for (size_t i = 0; i < v.events.size(); ++i)
  {
    if (const auto* x = std::get_if<OrderExecuted>(&v.events[i]); x != nullptr && x->id == SALE)
    {
      sold.push_back(x->lastQty.toDouble());
      total += x->lastQty.raw();
      last = i;
    }
    if (const auto* c = std::get_if<OrderCanceled>(&v.events[i]); c != nullptr && c->id == SALE)
    {
      ++cancels;
      EXPECT_EQ(i, last + 1);
      EXPECT_EQ(c->reason, CancelReason::InsufficientFunds);
      EXPECT_EQ(c->cumQty.raw(), total);
      EXPECT_EQ(c->leavesQty.raw(), qty(wanted).raw() - total);
    }
  }
  ASSERT_EQ(sold.size(), fills.size());
  for (size_t i = 0; i < fills.size(); ++i)
  {
    EXPECT_NEAR(sold[i], fills[i], ROUNDING);
  }
  EXPECT_EQ(cancels, 1u);
  EXPECT_EQ(v.resting(), 0);
  EXPECT_EQ(v.engine.positionQty(SELLER), -total);
  // Nothing is set aside but the margin of the position.
  const double margin = marginOfOne * static_cast<double>(total) / 1e8;
  EXPECT_NEAR(v.reserved(), margin, ROUNDING);
  EXPECT_NEAR(v.free(), paid - margin, ROUNDING);
  EXPECT_GE(static_cast<int64_t>(v.lowest), 0);
}

// 3 offered at 4 clear at 5. Another seller at 5 is what makes that the price.
template <class Book>
void collectCheap(Venue<Book>& v, double paid, double visible = 0)
{
  v.pay(SELLER, paid);
  NewOrder o = sale(4, 3);
  o.visibleQuantity = qty(visible);
  v.all(COLLECT, o);
  v.others({ask(1, 5, 3), bid(2, 5, 6)});
}

TYPED_TEST(VenuePerpSaleMargin, AnAuctionSellsOnceWhatTheMoneyCovers)
{
  for (const bool iceberg : {false, true})
  {
    SCOPED_TRACE(iceberg ? "iceberg" : "plain");
    Venue<TypeParam> v;
    collectCheap(v, 1.4, iceberg ? 1 : 0);
    EXPECT_NEAR(v.reserved(), 1.2, 1e-9);
    v.send(UNCROSS);
    // An iceberg shows 1 at a time, and each of them is a pair of its own.
    expectMoneyEnded(v, iceberg ? std::vector<double>{1, 1, 0.8} : std::vector<double>{2.8}, 3, 1.4);
    EXPECT_EQ(v.trades(), iceberg ? 4u : 2u);
    EXPECT_EQ(v.engine.positionQty(1), -qty(3).raw());
  }
}

TYPED_TEST(VenuePerpSaleMargin, AnAuctionSellsOnceWithALotTooSmallForAMargin)
{
  SymbolConfig c = perp();
  c.initialMarginBps = 100;
  c.lotSize = Quantity::fromRaw(10);
  Venue<TypeParam> v(c);
  collectCheap(v, 0.14);
  v.send(UNCROSS);
  expectMoneyEnded(v, {2.8}, 3, 0.14, 0.05);
  EXPECT_EQ(v.trades(), 2u);
  EXPECT_EQ(v.engine.positionQty(SELLER) % 10, 0);
}

// The margin of a lot is 0.05 here, so the 0.02 left over covers no other.
TYPED_TEST(VenuePerpSaleMargin, AnAuctionSellsWholeLotsOfWhatTheMoneyCovers)
{
  SymbolConfig c = perp();
  c.lotSize = qty(0.1);
  Venue<TypeParam> v(c);
  collectCheap(v, 1.42);
  v.send(UNCROSS);
  expectMoneyEnded(v, {2.8}, 3, 1.42);
  EXPECT_EQ(v.trades(), 2u);
  EXPECT_EQ(v.engine.positionQty(SELLER), -qty(2.8).raw());
}

// Prices in units of 1e-10 and quantities in units of 1e-4: 0.04 and 0.05 for
// 30'000, at a tenth of a percent.
TYPED_TEST(VenuePerpSaleMargin, AnAuctionSellsOnceInTheUnitsOfItsInstrument)
{
  SymbolConfig c = perp();
  c.priceScale = 10'000'000'000;
  c.qtyScale = 10'000;
  c.initialMarginBps = 10;
  Venue<TypeParam> v(c);
  collectCheap(v, 1.4);
  EXPECT_NEAR(v.reserved(), 1.2, 1e-9);
  v.send(UNCROSS);
  expectMoneyEnded(v, {2.8}, 3, 1.4);
  EXPECT_EQ(v.trades(), 2u);
}

TYPED_TEST(VenuePerpSaleMargin, TheNextSellerTradesWithWhatIsLeftOfTheBuyer)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 1.4);
  v.all(COLLECT, sale(4, 3));
  v.others({ask(1, 5, 4), bid(2, 5, 6)});
  v.send(UNCROSS);
  expectMoneyEnded(v, {2.8}, 3, 1.4);
  EXPECT_EQ(v.trades(), 2u);
  EXPECT_EQ(v.engine.positionQty(2), qty(6).raw());
  EXPECT_EQ(v.engine.positionQty(1), -qty(6).raw() - v.engine.positionQty(SELLER));
}

// It waits at 3, has set aside what 4 asks for, and meets a bid of 5 from before
// the band was narrowed.
TYPED_TEST(VenuePerpSaleMargin, AMarketSaleSellsOnceWhatTheMoneyCovers)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 2.2);
  v.others({bid(1, 5, 5)});
  v.all(bands(3, 4), COLLECT, market(5));
  EXPECT_NEAR(v.reserved(), 2, 1e-9);
  v.send(UNCROSS);
  expectMoneyEnded(v, {4.4}, 5, 2.2);
  EXPECT_EQ(v.trades(), 1u);
}

// All of the first buyer's 1, and a part of what the second one wants.
TYPED_TEST(VenuePerpSaleMargin, TheMoneyEndsAtTheSecondBuyer)
{
  for (const auto& [paid, second] : {std::pair{1.4, 1.8}, std::pair{1.2, 1.4}})
  {
    SCOPED_TRACE(paid);
    Venue<TypeParam> v;
    v.pay(SELLER, paid);
    v.all(COLLECT, sale(4, 3));
    v.others({ask(1, 5, 3), bid(2, 5, 1), bid(3, 5, 5)});
    v.send(UNCROSS);
    expectMoneyEnded(v, {1, second}, 3, paid);
    EXPECT_EQ(v.trades(), 3u);  // and the other seller's
    EXPECT_EQ(v.engine.positionQty(2), qty(1).raw());
  }
}

// A bid at 4 holds 3 of the 5. The free 2 sell until the money ends, then the
// held 3 come back with the 1.2 set aside for them, and that sells 2.4 more.
TYPED_TEST(VenuePerpSaleMargin, AHeldPartComesBackAndSellsOnceMore)
{
  Venue<TypeParam> v;
  v.pay(SELLER, 2.1);
  NewOrder o = sale(4, 5);
  o.lastLook = true;
  v.send(o);
  v.others({bid(1, 4, 3)});
  ASSERT_EQ(v.held.size(), 1u);
  v.send(COLLECT);
  v.others({ask(4, 5, 1), bid(2, 5, 6)});
  v.send(UNCROSS);
  expectMoneyEnded(v, {1.8, 2.4}, 5, 2.1);
  EXPECT_EQ(v.trades(), 3u);
  const int64_t position = v.engine.positionQty(SELLER);
  v.decide(0, true);
  EXPECT_EQ(v.engine.positionQty(SELLER), position);
  EXPECT_EQ(v.engine.positionQty(1), 0);
}

// The auctions of a venue: at the open, after a halt, and one that leaves the
// session as it is.
TYPED_TEST(VenuePerpSaleMargin, EveryAuctionEndsWhenTheMoneyDoes)
{
  enum class Auction
  {
    Opening,
    AfterAHalt,
    Closing,
  };
  for (const Auction a : {Auction::Opening, Auction::AfterAHalt, Auction::Closing})
  {
    SCOPED_TRACE("auction " + std::to_string(static_cast<int>(a)));
    Venue<TypeParam> v;
    v.pay(SELLER, 1.4);
    if (a == Auction::AfterAHalt)
    {
      v.all(AdminCmd{SYM, AdminAction::Halt, {}}, AdminCmd{SYM, AdminAction::ResumeAuction, {}});
    }
    else
    {
      v.send(COLLECT);
    }
    v.send(sale(4, 3));
    v.others({ask(1, 5, 3), bid(2, 5, 6)});
    if (a == Auction::Closing)
    {
      v.begin();
      v.engine.runAuction();
    }
    else
    {
      v.send(UNCROSS);
    }
    expectMoneyEnded(v, {2.8}, 3, 1.4);
    EXPECT_EQ(v.trades(), 2u);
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

constexpr uint64_t ACCOUNTS = 5;

// What every position needs at the prices it traded at.
struct Positions
{
  std::array<int64_t, ACCOUNTS + 1> size{};
  std::array<double, ACCOUNTS + 1> margin{};

  void fill(uint64_t account, int64_t change, Price at)
  {
    int64_t& size = this->size[account];
    double& margin = this->margin[account];
    if ((size > 0) != (change > 0) && size != 0)
    {
      const int64_t closed = std::min(std::abs(size), std::abs(change)) * (change > 0 ? 1 : -1);
      margin *= 1 + static_cast<double>(closed) / static_cast<double>(size);
      size += closed;
      change -= closed;
    }
    size += change;
    margin += std::abs(change) / 1e8 * at.toDouble() / 10;
  }
  void trade(const Trade& t)
  {
    const bool takerBuys = t.takerSide == BUY;
    fill(takerBuys ? t.takerAccount : t.makerAccount, t.quantity.raw(), t.price);
    fill(takerBuys ? t.makerAccount : t.takerAccount, -t.quantity.raw(), t.price);
  }
};

template <class Book>
InboundCommand anything(Venue<Book>& v, Dice& pick, OrderId id)
{
  const int what = pick(1, 40);
  if (what <= 2)
  {
    return what == 1 ? COLLECT : UNCROSS;
  }
  if (what <= 4)
  {
    const int half = pick(1, 10);
    return bands(100 - half, 100 + half);
  }
  if (what <= 7 && !v.held.empty())
  {
    const FillHeld hold = v.held.back();
    v.held.pop_back();
    return LastLookDecision{hold.heldId, SYM, pick(1, 3) != 1, {}, hold.makerAccount};
  }
  const uint64_t account = static_cast<uint64_t>(pick(1, ACCOUNTS));
  if (what <= 12)
  {
    const double price = 100 + pick(-10, 10);
    ModifyOrder m = amend(price, pick(1, 8));
    m.id = static_cast<OrderId>(pick(1, static_cast<int>(id)));
    const RestingOrder* o = v.engine.book().find(m.id);
    m.accountId = o != nullptr ? o->accountId : account;
    return m;
  }
  const Side side = pick(0, 1) == 0 ? BUY : SELL;
  const double price = 100 + pick(-10, 10);
  NewOrder o = limit(id, side, price, pick(1, 8), account);
  o.stp = static_cast<STPMode>(pick(0, 4));
  o.reduceOnly = pick(1, 6) == 1;
  if (what <= 16)
  {
    o.type = OrderType::MARKET;
    o.price = Price{};
  }
  else if (what <= 20)
  {
    o.type = pick(0, 1) == 0 ? OrderType::STOP_MARKET : OrderType::STOP_LIMIT;
    o.triggerPrice = px(100 + pick(-10, 10));
  }
  else if (v.config.matchPolicy == MatchPolicy::PriceTimeFifo && pick(1, 3) == 1)
  {
    o.lastLook = true;
  }
  else if (pick(1, 4) == 1)
  {
    o.visibleQuantity = qty(1);
  }
  else if (pick(1, 4) == 1)
  {
    o.tif = TimeInForce::IOC;
  }
  return o;
}

// Every position has the margin of the prices it traded at, and every order in
// the book that of its own price on top. With the book empty an account without a
// position has nothing set aside.
TYPED_TEST(VenuePerpSaleMargin, NoRunOfOrdersLeavesAPositionShortOfMargin)
{
  for (const MatchPolicy policy : {MatchPolicy::PriceTimeFifo, MatchPolicy::ProRata})
  {
    for (uint32_t seed = 1; seed <= 300 && !this->HasFailure(); ++seed)
    {
      SCOPED_TRACE((policy == MatchPolicy::ProRata ? "pro-rata, seed " : "seed ") + std::to_string(seed));
      Dice pick{std::mt19937(seed)};
      SymbolConfig c = perp();
      c.matchPolicy = policy;
      c.lotSize = pick(0, 1) == 0 ? qty(1) : Quantity{};
      c.maxPositionQty = pick(0, 2) == 0 ? qty(12) : Quantity{};
      Venue<TypeParam> v(c);
      Venue<TypeParam> w(c);  // takes over from a snapshot half way
      Positions positions;
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        v.pay(a, pick(0, 400));
      }
      for (OrderId id = 1; id <= 150 && !this->HasFailure(); ++id)
      {
        const InboundCommand command = anything(v, pick, id);
        v.send(command);
        if (id == 75)
        {
          restart(v, w);
        }
        else if (id > 75)
        {
          w.send(command);
          EXPECT_EQ(w.engine.stateHash(), v.engine.stateHash());
        }
        std::array<double, ACCOUNTS + 1> needs{};
        for (const auto& e : v.events)
        {
          if (const auto* t = std::get_if<Trade>(&e))
          {
            positions.trade(*t);
          }
        }
        v.engine.book().forEachOrder(
            [&](const RestingOrder& o)
            {
              if (!o.reduceOnly)
              {
                needs[o.accountId] += (o.leaves + o.hidden).toDouble() * o.price.toDouble() / 10;
              }
            });
        for (uint64_t a = 1; a <= ACCOUNTS; ++a)
        {
          EXPECT_EQ(v.engine.positionQty(a), positions.size[a]);
          EXPECT_GE(v.reserved(a) + 1e-6, positions.margin[a] + needs[a]) << "account " << a << " step " << id;
        }
      }
      v.now += 2'000'000;  // the last-look window is over
      v.send(AdminCmd{SYM, AdminAction::HaltAndCancelAll, {}});
      for (uint64_t a = 1; a <= ACCOUNTS; ++a)
      {
        if (v.engine.positionQty(a) == 0)
        {
          EXPECT_EQ(v.reserved(a), 0) << "account " << a;
        }
      }
    }
  }
}

// The bound itself: a random book three times, to see the best price the sale
// gets, then with just the money for that price, then with a cent less.
TYPED_TEST(VenuePerpSaleMargin, TheSaleNeedsTheBestPriceItGetsAndNoMore)
{
  size_t met = 0;
  for (uint32_t seed = 1; seed <= 400 && !this->HasFailure(); ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    Dice pick{std::mt19937(seed)};
    std::vector<NewOrder> bids;
    for (OrderId id = 1; id <= 8; ++id)
    {
      const double price = 100 + pick(-10, 10);
      bids.push_back(bid(id, price, pick(1, 4)));
      bids.back().lastLook = pick(1, 6) == 1;
    }
    const double own = 100 + pick(-10, 10);
    const double size = pick(1, 12);
    double best = own;
    const auto run = [&](double paid)
    {
      Venue<TypeParam> v;
      v.pay(SELLER, paid);
      v.others(bids);
      v.send(sale(own, size));
      for (const auto& e : v.events)
      {
        if (const auto* t = std::get_if<Trade>(&e))
        {
          best = std::max(best, t->price.toDouble());
        }
        if (const auto* h = std::get_if<FillHeld>(&e))
        {
          best = std::max(best, h->price.toDouble());
        }
      }
      return v.refused();
    };
    EXPECT_EQ(run(100'000), std::nullopt);
    met += best > own;
    const double needs = size * best / 10;
    EXPECT_EQ(run(needs), std::nullopt);
    EXPECT_EQ(run(needs - 0.01), RejectReason::InsufficientFunds);
  }
  EXPECT_GT(met, 100u);
}

}  // namespace
