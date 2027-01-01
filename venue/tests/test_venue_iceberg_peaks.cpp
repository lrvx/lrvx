/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Every peak of an iceberg trades on its own. What limits their number, where
// the limit is asked (new orders, amends, quotes, stops) and where it is not
// (orders that were there before it was lowered).

#include "lrvx-venue/control_api.h"
#include "lrvx-venue/rest_json.h"
#include "support/engine_desk.h"
#include "support/journal_files.h"
#include "support/session_venue.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

using Config = lrvx::venue::SymbolConfig;

constexpr uint64_t WHALE = 7;
constexpr uint64_t OTHER = 8;
constexpr uint64_t THIRD = 9;
constexpr int64_t MOST = (std::numeric_limits<int64_t>::max)();
constexpr RejectReason FINE = RejectReason::None;
constexpr RejectReason BAD_SIZE = RejectReason::InvalidQuantity;

// No command here has reason to print as many. One that goes on fails its test
// at this number instead of hanging it.
constexpr size_t MOST_TRADES = 1000;

Quantity raw(int64_t v) { return Quantity::fromRaw(v); }
Side opposite(Side s) { return s == Side::BUY ? Side::SELL : Side::BUY; }

// The price as far above 100 as the given one is below, for the other side.
double priceFor(Side side, double buyPrice) { return side == Side::BUY ? buyPrice : 200 - buyPrice; }

NewOrder iceberg(OrderId id, Side side, double price, double total, double peak,
                 uint64_t account = WHALE)
{
  NewOrder o = limitOrder(id, side, price, total, account, 0);
  o.visibleQuantity = qty(peak);
  return o;
}

NewOrder plain(OrderId id, Side side, double price, double total, uint64_t account)
{
  return limitOrder(id, side, price, total, account, 0);
}

Config with(Config c, uint32_t peaks, double minQty = 0, double lot = 0)
{
  c.maxIcebergPeaks = peaks;
  c.minQty = qty(minQty);
  c.lotSize = qty(lot);
  return c;
}

SetRiskLimits peaksLimit(uint32_t n)
{
  SetRiskLimits r;
  r.symbol = kDeskSymbol;
  r.fields = RiskLimitField::RiskIcebergPeaks;
  r.maxIcebergPeaks = n;
  return r;
}

// What the one order of a command was refused for.
RejectReason refusalIn(const std::vector<OutboundEvent>& events)
{
  for (const OutboundEvent& e : events)
  {
    if (const auto* r = std::get_if<OrderRejected>(&e))
    {
      return r->reason;
    }
    if (const auto* r = std::get_if<CancelRejected>(&e))
    {
      return r->reason;
    }
  }
  return FINE;
}

// An engine alone, whose sizes and scale may be anything.
template <class Book>
struct Pit
{
  std::vector<OutboundEvent> events;  // of the last command
  size_t trades{0};
  MatchingEngine<Book> engine;

  explicit Pit(const Config& c)
      : engine(
            c,
            [this](const OutboundEvent& e)
            {
              events.push_back(e);
              if (std::holds_alternative<Trade>(e) && ++trades > MOST_TRADES)
              {
                throw std::runtime_error("one command printed more than " +
                                         std::to_string(MOST_TRADES) + " trades");
              }
            },
            book(c))
  {
  }

  RejectReason send(const InboundCommand& c)
  {
    events.clear();
    trades = 0;
    engine.submit(c, 1);
    return refusalIn(events);
  }

  static Book book(const Config& c)
  {
    if constexpr (std::is_same_v<Book, LadderBook>)
    {
      const int64_t levels = (c.maxPrice.raw() - c.minPrice.raw()) / c.tickSize.raw() + 1;
      return LadderBook(LadderBook::Config{.basePriceRaw = c.minPrice.raw(),
                                           .tickRaw = c.tickSize.raw(),
                                           .numLevels = static_cast<int32_t>(levels),
                                           .maxOrders = 64});
    }
    else
    {
      return Book{};
    }
  }
};

// What a refusal leaves as it was.
template <class Book>
struct State
{
  uint64_t hash;
  std::vector<OrderId> alive;
  size_t holds;
  Amount reserved;
  std::vector<std::tuple<OrderId, int64_t, int64_t, int64_t>> queue;  // id, price, shown, hidden

  explicit State(const Desk<Book>& d)
      : hash(d.engine.stateHash()), alive(d.alive()), holds(d.holds()), reserved(d.reserved())
  {
    d.engine.book().forEachOrder(
        [&](const RestingOrder& o)
        { queue.emplace_back(o.id, o.price.raw(), o.leaves.raw(), o.hidden.raw()); });
  }
  bool operator==(const State&) const = default;
};

template <class Book>
void expectRefused(Desk<Book>& d, const InboundCommand& c, const std::string& line)
{
  const State<Book> before(d);
  EXPECT_EQ(d.send(c), Lines{line});
  const State<Book> after(d);
  EXPECT_TRUE(after == before) << "the refusal changed something";
}

template <class Book>
Quantity whole(const Desk<Book>& d, OrderId id)
{
  const auto* o = d.engine.book().find(id);
  return o == nullptr ? Quantity{} : o->leaves + o->hidden;
}

template <class Book>
Quantity shown(const Desk<Book>& d, OrderId id)
{
  const auto* o = d.engine.book().find(id);
  return o == nullptr ? Quantity{} : o->leaves;
}

double tradedBy(const std::vector<OutboundEvent>& events, OrderId id)
{
  double sum = 0;
  for (const OutboundEvent& e : events)
  {
    if (const auto* x = std::get_if<OrderExecuted>(&e); x != nullptr && x->id == id)
    {
      sum += x->lastQty.toDouble();
    }
  }
  return sum;
}

constexpr Side SIDES[] = {Side::BUY, Side::SELL};

template <class Book>
struct IcebergPeaks : ::testing::Test
{
};
TYPED_TEST_SUITE(IcebergPeaks, DeskBooks);

// ---- new orders -------------------------------------------------------------

TYPED_TEST(IcebergPeaks, AnOrderHasAtMostTheGivenNumberOfThem)
{
  ASSERT_EQ(Config{}.maxIcebergPeaks, 100u);
  struct Way
  {
    const char* name;
    void (*make)(NewOrder&);
  };
  const Way ways[] = {
      {"limit", [](NewOrder&) {}},
      {"post-only flag", [](NewOrder& o)
       { o.postOnly = true; }},
      {"POST_ONLY", [](NewOrder& o)
       { o.tif = TimeInForce::POST_ONLY; }},
      {"IOC", [](NewOrder& o)
       { o.tif = TimeInForce::IOC; }},
      {"pegged", [](NewOrder& o)
       { o.peg = o.side == Side::BUY ? PegRef::Bid : PegRef::Ask; }},
  };
  const int64_t peak = qty(0.1).raw();
  for (const int64_t n : {1, 2, 7, 100})
  {
    for (const Side side : SIDES)
    {
      for (const Way& way : ways)
      {
        SCOPED_TRACE(std::string(way.name) + ", " + std::to_string(n) + " peaks, " +
                     (side == Side::BUY ? "buy" : "sell"));
        // 100 is what an instrument that says nothing gets.
        Desk<TypeParam> d(n == 100 ? deskConfig() : with(deskConfig(), static_cast<uint32_t>(n)));
        d.send(plain(90, Side::BUY, 90, 1, THIRD));
        d.send(plain(91, Side::SELL, 110, 1, THIRD));
        const auto order = [&](OrderId id, int64_t total)
        {
          NewOrder o = iceberg(id, side, priceFor(side, 95), 0, 0.1);
          o.quantity = raw(total);
          way.make(o);
          return o;
        };
        expectRefused(d, order(1, n * peak + 1), refused(1, WHALE, BAD_SIZE));
        for (const int64_t total : {n * peak, (n - 1) * peak + 1})
        {
          const OrderId id = total == n * peak ? 2 : 3;
          d.send(order(id, total));
          EXPECT_EQ(refusalIn(d.events()), FINE) << total;
          if (way.make != ways[3].make)
          {
            EXPECT_EQ(whole(d, id).raw(), total);
            EXPECT_EQ(shown(d, id).raw(), std::min(total, peak));
          }
        }
      }
    }
  }
}

// The size of a peak is held to the minimum and the lot with a limit on the
// number and without one. One that shows everything is not asked at all.
TYPED_TEST(IcebergPeaks, APeakIsASizeTheInstrumentTakes)
{
  struct Case
  {
    double minQty, lot, total, peak;
    RejectReason answer;
  };
  const Case cases[] = {
      {2, 0.5, 10, 2, FINE},
      {2, 0.5, 10, 2.5, FINE},
      {2, 0.5, 10, 9.5, FINE},
      {2, 0.5, 10, 1.5, BAD_SIZE},
      {2, 0.5, 10, 2.25, BAD_SIZE},
      {2, 0.5, 10, 9.75, BAD_SIZE},
      {2, 0.5, 10, 0.00000001, BAD_SIZE},
      {2, 0, 10, 2.00000001, FINE},
      {2, 0, 10, 1.99999999, BAD_SIZE},
      {0, 0.5, 10, 0.5, FINE},
      {0, 0.5, 10, 0.75, BAD_SIZE},
      {2, 0.5, 10, 0, FINE},
      {2, 0.5, 10, -0.25, FINE},
      {2, 0.5, 10, 10, FINE},
      {2, 0.5, 10, 10.25, FINE},
      {2, 0.5, 10, 1000, FINE},
  };
  for (const Case& c : cases)
  {
    for (const uint32_t limit : {0u, 100u})
    {
      SCOPED_TRACE(text(c.total) + " by " + text(c.peak) + ", minimum " + text(c.minQty) +
                   ", lot " + text(c.lot) + ", limit " + std::to_string(limit));
      Desk<TypeParam> d(with(deskConfig(), limit, c.minQty, c.lot));
      d.send(iceberg(1, Side::BUY, 95, c.total, c.peak));
      EXPECT_EQ(refusalIn(d.events()), c.answer);
      EXPECT_EQ(d.isAlive(1), c.answer == FINE);
    }
  }
  // Shown whole is one peak whatever the field says.
  Desk<TypeParam> one(with(deskConfig(), 1, 2, 0.5));
  OrderId id = 1;
  for (const double peak : {0.0, -0.25, 10.0, 10.25})
  {
    one.send(iceberg(id, Side::SELL, 105, 10, peak));
    EXPECT_EQ(refusalIn(one.events()), FINE) << peak;
    EXPECT_EQ(shown(one, id++), qty(10)) << peak;
  }
}

TYPED_TEST(IcebergPeaks, TheyAreCountedAtAnySizeAndScale)
{
  struct Case
  {
    int64_t total, peak;
    uint32_t limit;
    RejectReason answer;
  };
  constexpr uint32_t WIDEST = (std::numeric_limits<uint32_t>::max)();
  const Case cases[] = {
      {MOST, MOST / 100, 100, BAD_SIZE},
      {MOST, MOST / 100 + 1, 100, FINE},
      {MOST, 1, 100, BAD_SIZE},
      {MOST, MOST - 1, 2, FINE},
      {MOST, MOST - 1, 1, BAD_SIZE},
      {MOST, MOST, 1, FINE},
      {MOST, 1, 0, FINE},
      // These counts do not fit in 32 bits, and the last one just does.
      {MOST, 1, WIDEST, BAD_SIZE},
      {MOST, int64_t{1} << 31, WIDEST, BAD_SIZE},
      {MOST, (int64_t{1} << 31) + 1, WIDEST, FINE},
      {1'000'000'000, 1, 0, FINE},
      {1'000'000'000, 1, WIDEST, FINE},
  };
  for (const Case& c : cases)
  {
    for (const Side side : SIDES)
    {
      SCOPED_TRACE(std::to_string(c.total) + " by " + std::to_string(c.peak) + ", limit " +
                   std::to_string(c.limit));
      Pit<TypeParam> p(with(deskConfig(), c.limit));
      NewOrder o = iceberg(1, side, 95, 0, 0);
      o.quantity = raw(c.total);
      o.visibleQuantity = raw(c.peak);
      EXPECT_EQ(p.send(o), c.answer);
      EXPECT_EQ(p.engine.book().find(1) != nullptr, c.answer == FINE);
    }
  }

  // Cents and thousandths: a size of 1 is a raw 1000.
  Config coarse = deskConfig();
  coarse.priceScale = 100;
  coarse.qtyScale = 1000;
  coarse.tickSize = Price::fromRaw(1);
  coarse.minPrice = Price::fromRaw(6000);
  coarse.maxPrice = Price::fromRaw(14000);
  coarse.minQty = raw(5);
  coarse.lotSize = raw(5);
  const std::tuple<int64_t, int64_t, RejectReason> sizes[] = {
      {1000, 10, FINE}, {1005, 10, BAD_SIZE}, {500, 5, FINE}, {505, 5, BAD_SIZE}, {100, 12, BAD_SIZE}};
  for (const auto& [total, peak, answer] : sizes)
  {
    Pit<TypeParam> p(coarse);
    NewOrder o = iceberg(1, Side::BUY, 0, 0, 0);
    o.price = Price::fromRaw(9500);
    o.quantity = raw(total);
    o.visibleQuantity = raw(peak);
    EXPECT_EQ(p.send(o), answer) << total << " by " << peak;
  }
}

// ---- the order of the reasons ------------------------------------------------

TYPED_TEST(IcebergPeaks, TheyAreAskedAfterTheLotAndBeforeTheOtherLimits)
{
  Config config = with(deskConfig(), 10, 5, 1);
  config.maxOrderQty = qty(50);
  struct Case
  {
    double total, peak, price;
    RejectReason answer;
  };
  constexpr double OFF_TICK = 95.005;
  constexpr double OFF_BAND = 20;
  const Case cases[] = {
      {7.5, 1.5, 95, RejectReason::LotSizeViolation},
      {60.5, 5, 95, RejectReason::LotSizeViolation},
      {60, 5, 95, BAD_SIZE},
      {60, 4, 95, BAD_SIZE},
      {60, 6, 95, RejectReason::OrderTooLarge},
      {50, 4, OFF_TICK, BAD_SIZE},
      {50, 5, OFF_TICK, RejectReason::TickSizeViolation},
      {50, 5.5, OFF_BAND, BAD_SIZE},
      {50, 5, OFF_BAND, RejectReason::InvalidPrice},
      {50, 5, 95, FINE},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(text(c.total) + " by " + text(c.peak) + " at " + text(c.price));
    Desk<TypeParam> d(config);
    NewOrder o = iceberg(1, Side::BUY, c.price, c.total, c.peak);
    d.send(o);
    EXPECT_EQ(refusalIn(d.events()), c.answer);

    Quote q = quoteOf(2, 3, c.price, c.total, 0, 0, WHALE, 0);
    q.visibleQuantity = qty(c.peak);
    d.send(q);
    EXPECT_EQ(refusalIn(d.events()), c.answer) << "quote";

    if (c.price == 95)
    {
      o.id = 4;
      o.type = OrderType::STOP_LIMIT;
      o.triggerPrice = px(110);
      d.send(o);
      EXPECT_EQ(refusalIn(d.events()), c.answer) << "stop";
    }
  }

  // An amend has the peak it came with.
  const std::tuple<double, double, RejectReason> amends[] = {
      {60.5, 95, RejectReason::LotSizeViolation},
      {61, 95, BAD_SIZE},
      {60, 95, RejectReason::OrderTooLarge},
      {61, OFF_TICK, BAD_SIZE},
      {50, OFF_TICK, RejectReason::TickSizeViolation},
      {50, OFF_BAND, RejectReason::InvalidPrice},
      {50, 95, FINE},
  };
  Desk<TypeParam> d(config);
  d.send(iceberg(1, Side::BUY, 95, 20, 6));
  for (const auto& [total, price, answer] : amends)
  {
    d.send(amendOf(1, price, total, WHALE));
    EXPECT_EQ(refusalIn(d.events()), answer) << "amend to " << total << " at " << price;
  }
}

// ---- reduce-only -------------------------------------------------------------

// The position the account has is opened against THIRD at 100.
template <class Book>
void open(Desk<Book>& d, Side closing, double size)
{
  d.send(plain(80, closing, 100, size, THIRD));
  d.send(plain(81, opposite(closing), 100, size, WHALE));
}

TYPED_TEST(IcebergPeaks, AReduceOnlyOrderIsMeasuredAtTheSizeItIsCutTo)
{
  for (const Side side : SIDES)
  {
    for (const double position : {10.0, 10.5})
    {
      SCOPED_TRACE(text(position) + (side == Side::BUY ? " short" : " long"));
      const double price = priceFor(side, 95);
      Desk<TypeParam> d(with(perpDeskConfig(), 10));
      open(d, side, position);

      NewOrder o = iceberg(1, side, price, 500, 1);
      o.reduceOnly = true;
      if (position > 10)
      {
        expectRefused(d, o, refused(1, WHALE, BAD_SIZE));
      }
      else
      {
        d.send(o);
        EXPECT_EQ(refusalIn(d.events()), FINE);
        EXPECT_EQ(whole(d, 1), qty(10));
        d.send(cancelOf(1, WHALE));
      }

      o.id = 2;
      o.quantity = qty(5);
      d.send(o);
      ASSERT_TRUE(d.isAlive(2));
      if (position > 10)
      {
        expectRefused(d, amendOf(2, price, 500, WHALE), notCanceled(2, WHALE, BAD_SIZE));
      }
      else
      {
        d.send(amendOf(2, price, 500, WHALE));
        EXPECT_EQ(refusalIn(d.events()), FINE);
        EXPECT_EQ(whole(d, 2), qty(10));
      }
    }
  }
}

// The position can be smaller than the peak. What an amend adds later stays
// hidden all the same: only an order sent as one piece is shown as one.
TYPED_TEST(IcebergPeaks, AnIcebergCutBelowItsPeakKeepsThePeak)
{
  for (const Side side : SIDES)
  {
    for (const auto& [peak, afterAmend] : {std::pair{4.0, 4.0}, {5.0, 5.0}, {6.0, 8.0}, {0.0, 8.0}})
    {
      SCOPED_TRACE(text(peak) + (side == Side::BUY ? " short" : " long"));
      Desk<TypeParam> d(with(perpDeskConfig(), 10));
      open(d, side, 3);
      NewOrder o = iceberg(1, side, priceFor(side, 95), 6, peak);
      o.reduceOnly = true;
      d.send(o);
      EXPECT_EQ(shown(d, 1), qty(3));
      EXPECT_EQ(whole(d, 1), qty(3));

      d.send(plain(82, side, 100, 7, THIRD));
      d.send(plain(83, opposite(side), 100, 7, WHALE));
      d.send(amendOf(1, priceFor(side, 95), 8, WHALE));
      EXPECT_EQ(refusalIn(d.events()), FINE);
      EXPECT_EQ(shown(d, 1), qty(afterAmend));
      EXPECT_EQ(whole(d, 1), qty(8));
    }
  }
}

// ---- amends -------------------------------------------------------------------

TYPED_TEST(IcebergPeaks, AnAmendThatAsksForMoreIsRefusedAndChangesNothing)
{
  struct Case
  {
    uint32_t limit;  // when the amend comes; the order came under 10
    double total, buyPrice;
    bool ok;
  };
  const Case cases[] = {
      {10, 10.5, 95, false},
      {10, 20, 95, false},
      {10, 10.5, 96, false},
      {10, 10, 96, true},
      {10, 9.5, 94, true},
      {10, 5, 95, true},
      {11, 10.5, 95, true},
      {0, 50, 95, true},
      {4, 10, 96, false},
      {4, 4.5, 94, false},
      {4, 4, 96, true},
      // Smaller, or the same, at the price it has.
      {4, 10, 95, true},
      {4, 9.5, 95, true},
      {4, 4.5, 95, true},
      {1, 1.5, 95, true},
  };
  for (const Case& c : cases)
  {
    for (const Side side : SIDES)
    {
      for (const AmendQty means : {AmendQty::WholeOrder, AmendQty::Remaining})
      {
        SCOPED_TRACE(text(c.total) + " at " + text(priceFor(side, c.buyPrice)) + ", limit " +
                     std::to_string(c.limit));
        const double was = priceFor(side, 95);
        Desk<TypeParam> d(with(deskConfig(), 10));
        d.send(iceberg(1, side, was, 10, 1));
        d.send(plain(2, side, was, 3, OTHER));
        d.send(peaksLimit(c.limit));
        ModifyOrder m = amendOf(1, priceFor(side, c.buyPrice), c.total, WHALE);
        m.qtyMeans = means;
        if (!c.ok)
        {
          expectRefused(d, m, notCanceled(1, WHALE, BAD_SIZE));
          EXPECT_EQ(whole(d, 1), qty(10));
          // It is still the first in its queue, one peak of it.
          d.send(plain(3, opposite(side), was, 2, THIRD));
          EXPECT_EQ(tradedBy(d.events(), 1), 1);
          EXPECT_EQ(tradedBy(d.events(), 2), 1);
          continue;
        }
        d.send(m);
        EXPECT_EQ(refusalIn(d.events()), FINE);
        EXPECT_EQ(whole(d, 1), qty(c.total));
        EXPECT_EQ(shown(d, 1), qty(1));
      }
    }
  }
}

// An order filled 6 of 10 has four peaks left, whatever it started with.
TYPED_TEST(IcebergPeaks, AnAmendCountsThemInTheSizeLeft)
{
  const std::tuple<AmendQty, double, bool> cases[] = {
      {AmendQty::WholeOrder, 10, true},
      {AmendQty::WholeOrder, 10.5, false},
      {AmendQty::Remaining, 4, true},
      {AmendQty::Remaining, 4.5, false},
  };
  for (const auto& [means, total, ok] : cases)
  {
    for (const double price : {95.0, 96.0})
    {
      SCOPED_TRACE(text(total) + " at " + text(price));
      Desk<TypeParam> d(with(deskConfig(), 10));
      d.send(iceberg(1, Side::BUY, 95, 10, 1));
      d.send(plain(2, Side::SELL, 95, 6, OTHER));
      ASSERT_EQ(whole(d, 1), qty(4));
      d.send(peaksLimit(4));
      ModifyOrder m = amendOf(1, price, total, WHALE);
      m.qtyMeans = means;
      if (ok)
      {
        d.send(m);
        EXPECT_EQ(refusalIn(d.events()), FINE);
        EXPECT_EQ(whole(d, 1), qty(4));
      }
      else
      {
        expectRefused(d, m, notCanceled(1, WHALE, BAD_SIZE));
      }
    }
  }
}

TYPED_TEST(IcebergPeaks, AnOrderShownWholeStaysShownWhole)
{
  for (const double peak : {0.0, 10.0, 20.0})
  {
    Desk<TypeParam> d(with(deskConfig(), 1));
    d.send(iceberg(1, Side::BUY, 95, 10, peak));
    d.send(amendOf(1, 96, 500, WHALE));
    EXPECT_EQ(refusalIn(d.events()), FINE) << peak;
    EXPECT_EQ(shown(d, 1), qty(500)) << peak;
  }
}

// The whole of an order can be in a last look and none of it in the book. It
// has a peak there too.
TYPED_TEST(IcebergPeaks, AnOrderThatIsHeldIsAskedByItsPeak)
{
  for (const bool maker : {true, false})
  {
    for (const double total : {10.0, 4.0})
    {
      SCOPED_TRACE(std::string(maker ? "maker" : "taker") + " of " + text(total));
      Desk<TypeParam> d(with(deskConfig(), 10));
      NewOrder first = maker ? iceberg(1, Side::SELL, 100, total, 1) : plain(2, Side::SELL, 100, 10, OTHER);
      first.lastLook = true;
      d.send(first);
      d.send(maker ? plain(2, Side::BUY, 100, 10, OTHER) : iceberg(1, Side::BUY, 100, total, 1));
      ASSERT_GT(d.holds(), 0u);
      ASSERT_EQ(d.engine.book().find(1), nullptr);
      const double better = maker ? 101 : 99;
      expectRefused(d, amendOf(1, 100, 10.5, WHALE), notCanceled(1, WHALE, BAD_SIZE));
      expectRefused(d, amendOf(1, better, 10.5, WHALE), notCanceled(1, WHALE, BAD_SIZE));
      d.send(amendOf(1, better, 10, WHALE));
      EXPECT_EQ(refusalIn(d.events()), FINE);
    }
  }
}

// ---- quotes -------------------------------------------------------------------

TYPED_TEST(IcebergPeaks, AQuoteThatBreaksTheRuleLeavesTheOldOne)
{
  struct Case
  {
    double bid, ask, peak;
    bool ok;
  };
  const Case cases[] = {
      {10.5, 5, 1, false},
      {5, 10.5, 1, false},
      {20, 20, 1, false},
      {5, 5, 0.25, false},  // below the minimum
      {5, 5, 0.75, false},  // not whole lots
      {5, 0.5, 0.75, false},
      {10, 10, 1, true},
      {20, 20, 0, true},
      {20, 20, 20, true},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(text(c.bid) + " and " + text(c.ask) + " by " + text(c.peak));
    Desk<TypeParam> d(with(deskConfig(), 10, 0.5, 0.5));
    Quote q = quoteOf(1, 2, 95, 5, 105, 5, WHALE, 0);
    q.visibleQuantity = qty(1);
    d.send(q);
    ASSERT_EQ(d.resting(), (std::vector<OrderId>{1, 2}));
    q = quoteOf(1, 2, 96, c.bid, 104, c.ask, WHALE, 0);
    q.visibleQuantity = qty(c.peak);
    if (c.ok)
    {
      d.send(q);
      EXPECT_EQ(refusalIn(d.events()), FINE);
      EXPECT_EQ(whole(d, 1), qty(c.bid));
      EXPECT_EQ(whole(d, 2), qty(c.ask));
    }
    else
    {
      expectRefused(d, q, refused(1, WHALE, BAD_SIZE));
    }
  }
}

TYPED_TEST(IcebergPeaks, ALadderPlacesTheLevelsThatKeepTheRule)
{
  for (const bool bidIsBad : {true, false})
  {
    Desk<TypeParam> d(with(deskConfig(), 10));
    QuoteLadder l = ladderOf(10, 20, {{95, 5, 105, 5}, {94, 5, 106, 5}, {93, 5, 107, 5}}, WHALE, 0);
    l.visibleQuantity = qty(1);
    d.send(l);
    ASSERT_EQ(d.resting().size(), 6u);
    l = ladderOf(10, 20,
                 {{95.5, 10, 104.5, 10},
                  {94.5, bidIsBad ? 11.0 : 10.0, 105.5, bidIsBad ? 10.0 : 11.0},
                  {93.5, 10, 106.5, 10}},
                 WHALE, 0);
    l.visibleQuantity = qty(1);
    EXPECT_EQ(std::ranges::count(d.send(l), refused(11, WHALE, BAD_SIZE)), 1);
    const std::tuple<OrderId, double, double> expected[] = {
        {10, 95.5, 10}, {11, 94, 5}, {12, 93.5, 10}, {20, 104.5, 10}, {21, 106, 5}, {22, 106.5, 10}};
    for (const auto& [id, price, total] : expected)
    {
      SCOPED_TRACE(id);
      ASSERT_NE(d.engine.book().find(id), nullptr);
      EXPECT_EQ(d.engine.book().find(id)->price, px(price));
      EXPECT_EQ(whole(d, id), qty(total));
      EXPECT_EQ(shown(d, id), qty(1));
    }
  }
}

TYPED_TEST(IcebergPeaks, AReduceOnlyQuoteIsMeasuredAtTheSizeItIsCutTo)
{
  for (const Side side : SIDES)
  {
    for (const double position : {10.0, 10.5})
    {
      for (const bool ladder : {false, true})
      {
        SCOPED_TRACE(text(position) + (side == Side::BUY ? " short" : " long") +
                     (ladder ? ", ladder" : ""));
        Desk<TypeParam> d(with(perpDeskConfig(), 10));
        open(d, side, position);
        const bool buys = side == Side::BUY;
        const auto quote = [&](double away, double size) -> InboundCommand
        {
          const Rung r{100 - away, buys ? size : 0, 100 + away, buys ? 0 : size};
          if (ladder)
          {
            QuoteLadder l = ladderOf(1, 11, {r}, WHALE, 0);
            l.reduceOnly = true;
            l.visibleQuantity = qty(1);
            return l;
          }
          Quote q = quoteOf(1, 11, r.bidPrice, r.bidQty, r.askPrice, r.askQty, WHALE, 0);
          q.reduceOnly = true;
          q.visibleQuantity = qty(1);
          return q;
        };
        const OrderId leg = buys ? 1 : 11;
        d.send(quote(5, 5));
        ASSERT_EQ(d.resting(), std::vector<OrderId>{leg});
        if (position > 10)
        {
          expectRefused(d, quote(4, 500), refused(1, WHALE, BAD_SIZE));
        }
        else
        {
          d.send(quote(4, 500));
          EXPECT_EQ(refusalIn(d.events()), FINE);
          EXPECT_EQ(whole(d, leg), qty(10));
        }
      }
    }
  }
}

// ---- stops ----------------------------------------------------------------------

struct Conditional
{
  const char* name;
  OrderType type;
  double buyFires;  // the last price that fires a buy
  bool rests;       // what it does not trade
};
constexpr Conditional CONDITIONALS[] = {
    {"stop-limit", OrderType::STOP_LIMIT, 105, true},
    {"take-profit-limit", OrderType::TAKE_PROFIT_LIMIT, 95, true},
    {"trailing stop", OrderType::TRAILING_STOP, 105, false},
    {"stop", OrderType::STOP_MARKET, 105, false},
    {"take-profit", OrderType::TAKE_PROFIT_MARKET, 95, false},
};

NewOrder conditional(const Conditional& kind, OrderId id, Side side, double total, double peak)
{
  NewOrder o = kind.type == OrderType::TRAILING_STOP
                   ? trailingStop(id, side, 4, total, WHALE, 0)
                   : stopOrder(id, kind.type, side, priceFor(side, kind.buyFires),
                               kind.rests ? priceFor(side, 107) : 0, total, WHALE, 0);
  o.visibleQuantity = qty(peak);
  return o;
}

TYPED_TEST(IcebergPeaks, AStopIsAskedWhenItIsSentAndNotWhenItFires)
{
  for (const Conditional& kind : CONDITIONALS)
  {
    for (const Side side : SIDES)
    {
      SCOPED_TRACE(std::string(kind.name) + (side == Side::BUY ? " buy" : " sell"));
      Desk<TypeParam> d(with(deskConfig(), 10));
      d.trade(100);
      expectRefused(d, conditional(kind, 1, side, 10.5, 1), refused(1, WHALE, BAD_SIZE));
      d.send(conditional(kind, 2, side, 10, 1));
      ASSERT_EQ(d.waiting(), std::vector<OrderId>{2});
      d.send(peaksLimit(2));
      EXPECT_EQ(d.waiting(), std::vector<OrderId>{2});
      expectRefused(d, conditional(kind, 3, side, 10, 1), refused(3, WHALE, BAD_SIZE));

      d.send(plain(4, opposite(side), priceFor(side, 106), 4, OTHER));
      d.trade(priceFor(side, kind.buyFires));
      EXPECT_TRUE(d.waiting().empty());
      EXPECT_EQ(refusalIn(d.events()), FINE);
      EXPECT_EQ(tradedBy(d.events(), 2), 4);
      EXPECT_EQ(whole(d, 2), qty(kind.rests ? 6 : 0));
      EXPECT_EQ(shown(d, 2), qty(kind.rests ? 1 : 0));
    }
  }
  // One that shows itself whole has no peak to ask about.
  for (const Conditional& kind : CONDITIONALS)
  {
    Desk<TypeParam> d(with(deskConfig(), 10, 2, 0.5));
    d.trade(100);
    for (const double peak : {0.0, 10.0, 10.25})
    {
      const auto id = static_cast<OrderId>(1 + 4 * peak);
      d.send(conditional(kind, id, Side::SELL, 10, peak));
      EXPECT_EQ(refusalIn(d.events()), FINE) << kind.name << " " << peak;
    }
    EXPECT_EQ(d.waiting().size(), 3u) << kind.name;
  }
}

// ---- the limit, live --------------------------------------------------------------

auto limitsOf(const SetRiskLimits& r)
{
  return std::tuple(r.fields, r.luldBps, r.luldHaltNs.ns, r.maxOrderQty.raw(),
                    r.maxOrderNotional.raw(), r.maxOpenOrders, r.maxPositionQty.raw(),
                    r.initialMarginBps, r.maintenanceMarginBps, r.maxIcebergPeaks);
}

TYPED_TEST(IcebergPeaks, TheLimitIsChangedAloneAndLeavesRestingOrders)
{
  Config config = with(perpDeskConfig(), 10);
  config.maxOrderQty = qty(500);
  config.maxOpenOrders = 20;
  config.maxPositionQty = qty(700);
  config.luldBps = 900;
  config.luldHaltNs = DurationNs{5};
  Desk<TypeParam> d(config);
  d.send(iceberg(1, Side::BUY, 95, 10, 1));
  SetRiskLimits expected = d.engine.riskLimits();
  EXPECT_TRUE(expected.fields & RiskLimitField::RiskIcebergPeaks);
  EXPECT_EQ(expected.maxIcebergPeaks, 10u);

  // Everything else the record has is not asked for.
  SetRiskLimits r = peaksLimit(3);
  r.maxOrderQty = qty(1);
  r.maxOpenOrders = 1;
  r.maxPositionQty = qty(1);
  r.luldBps = 1;
  r.initialMarginBps = 1;
  EXPECT_EQ(d.send(r), Lines{});
  expected.maxIcebergPeaks = 3;
  EXPECT_EQ(limitsOf(d.engine.riskLimits()), limitsOf(expected));
  EXPECT_EQ(whole(d, 1), qty(10));
  EXPECT_EQ(shown(d, 1), qty(1));

  r = peaksLimit(1);
  r.fields = RiskLimitField::RiskMaxOpenOrders;
  r.maxOpenOrders = 30;
  d.send(r);
  expected.maxOpenOrders = 30;
  EXPECT_EQ(limitsOf(d.engine.riskLimits()), limitsOf(expected));

  expectRefused(d, iceberg(2, Side::BUY, 95, 3.5, 1), refused(2, WHALE, BAD_SIZE));
  d.send(iceberg(2, Side::BUY, 95, 3, 1));
  EXPECT_TRUE(d.isAlive(2));

  d.engine.setMaxIcebergPeaks(5);
  expected.maxIcebergPeaks = 5;
  EXPECT_EQ(limitsOf(d.engine.riskLimits()), limitsOf(expected));
  expectRefused(d, iceberg(3, Side::BUY, 95, 5.5, 1), refused(3, WHALE, BAD_SIZE));
  d.send(iceberg(3, Side::BUY, 95, 5, 1));
  EXPECT_EQ(d.resting(), (std::vector<OrderId>{1, 2, 3}));

  // The one that came first trades to its end.
  d.send(plain(4, Side::SELL, 95, 18, THIRD));
  EXPECT_EQ(tradedBy(d.events(), 1), 10);
}

TEST(IcebergPeaksControl, TheOperatorSetsTheLimit)
{
  InstrumentRegistry registry{SymbolScales{}};
  std::vector<InboundCommand> forwarded;
  ControlApi api(registry, [&](const InboundCommand& c)
                 { forwarded.push_back(c); });
  registry.listInstrument(deskConfig());
  const auto ask = [&](const std::string& fields)
  {
    forwarded.clear();
    return api.handle(R"({"method":"setRiskLimits","symbol":1)" + fields + "}");
  };

  for (const uint32_t n : {7u, 0u, 1u, 4294967295u})
  {
    SCOPED_TRACE(n);
    EXPECT_EQ(ask(",\"maxIcebergPeaks\":" + std::to_string(n)), ControlApi::ok());
    ASSERT_EQ(forwarded.size(), 1u);
    const auto* r = std::get_if<SetRiskLimits>(&forwarded[0]);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(limitsOf(*r), limitsOf(peaksLimit(n)));
    Pit<MatchingBook> p(deskConfig());
    p.send(*r);
    EXPECT_EQ(p.engine.riskLimits().maxIcebergPeaks, n);
  }
  for (const char* bad : {"4294967296", "18446744073709551616", "-1", "1.5", "\"seven\"", "\"\"", "true", "null"})
  {
    EXPECT_EQ(ask(std::string(",\"maxIcebergPeaks\":") + bad), R"({"ok":false,"error":"bad_field"})")
        << bad;
    EXPECT_TRUE(forwarded.empty()) << bad;
  }
  EXPECT_EQ(ask(R"(,"maxOpenOrders":5)"), ControlApi::ok());
  ASSERT_EQ(forwarded.size(), 1u);
  EXPECT_EQ(std::get<SetRiskLimits>(forwarded[0]).fields, RiskLimitField::RiskMaxOpenOrders);
  EXPECT_EQ(ask(""), R"({"ok":false,"error":"no_limits_named"})");
}

// ---- restarts ---------------------------------------------------------------------

// An iceberg that rests, one that waits as a stop and one in a last look, all
// of ten peaks, and then a limit of two.
TYPED_TEST(IcebergPeaks, OrdersFromBeforeTheLimitComeBackAfterARestart)
{
  Desk<TypeParam> live(with(deskConfig(), 10));
  live.trade(100);
  live.send(iceberg(1, Side::BUY, 95, 10, 1));
  live.send(conditional(CONDITIONALS[0], 2, Side::BUY, 10, 1));
  NewOrder maker = iceberg(3, Side::SELL, 101, 10, 1);
  maker.lastLook = true;
  live.send(maker);
  live.send(plain(4, Side::BUY, 101, 10, OTHER));
  ASSERT_GT(live.holds(), 0u);
  live.send(peaksLimit(2));

  const auto restored = live.restored();
  const auto replayed = live.replayed();
  struct Step
  {
    const char* name;
    std::function<void(Desk<TypeParam>&)> go;
    RejectReason answer{FINE};
    OrderId trades{0};  // one of the three, and how much of it
    double size{0};
  };
  const auto sends = [](const InboundCommand& c)
  {
    return [c](Desk<TypeParam>& d)
    { d.send(c); };
  };
  const auto declines = [](Desk<TypeParam>& d)
  {
    while (d.holds() > 0)
    {
      d.decide(false);
    }
  };
  const auto accepts = [](Desk<TypeParam>& d)
  { d.decide(true); };
  const Step steps[] = {
      {"too many", sends(iceberg(10, Side::BUY, 90, 2.5, 1)), BAD_SIZE},
      {"as many as allowed", sends(iceberg(11, Side::BUY, 90, 2, 1))},
      {"another price", sends(amendOf(1, 94, 10, WHALE)), BAD_SIZE},
      {"another price while held", sends(amendOf(3, 102, 10, WHALE)), BAD_SIZE},
      {"the fill is declined", declines},
      {"the taker goes", sends(cancelOf(4, OTHER))},
      {"the maker is asked again", sends(plain(5, Side::BUY, 101, 7, THIRD))},
      {"and fills one peak", accepts, FINE, 3, 1},
      {"but no more", declines},
      {"the second taker goes", sends(cancelOf(5, THIRD))},
      {"the maker goes", sends(cancelOf(3, WHALE))},
      {"the resting one trades", sends(plain(12, Side::SELL, 95, 8, THIRD)), FINE, 1, 8},
      {"and goes", sends(cancelOf(1, WHALE))},
      {"something for the stop", sends(plain(13, Side::SELL, 106, 4, OTHER))},
      {"the stop fires", [](auto& d)
       { d.trade(105); }, FINE, 2, 4},
      {"what is left of it trades", sends(plain(14, Side::SELL, 107, 6, OTHER)), FINE, 2, 6},
  };
  for (Desk<TypeParam>* d : {restored.get(), replayed.get()})
  {
    SCOPED_TRACE(d == restored.get() ? "snapshot" : "journal");
    EXPECT_EQ(d->engine.stateHash(), live.engine.stateHash());
    EXPECT_EQ(limitsOf(d->engine.riskLimits()), limitsOf(live.engine.riskLimits()));
    EXPECT_EQ(d->engine.riskLimits().maxIcebergPeaks, 2u);
    EXPECT_EQ(d->alive(), live.alive());
  }
  for (const Step& step : steps)
  {
    SCOPED_TRACE(step.name);
    step.go(live);
    EXPECT_EQ(refusalIn(live.events()), step.answer);
    EXPECT_EQ(tradedBy(live.events(), step.trades), step.size);
    for (Desk<TypeParam>* d : {restored.get(), replayed.get()})
    {
      step.go(*d);
      EXPECT_EQ(d->lines(), live.lines()) << (d == restored.get() ? "snapshot" : "journal");
      EXPECT_EQ(d->engine.stateHash(), live.engine.stateHash());
    }
  }
  EXPECT_EQ(live.resting(), std::vector<OrderId>{11});
}

TYPED_TEST(IcebergPeaks, AShardKeepsTheLimitAndTheOrders)
{
  for (const bool snapshot : {true, false})
  {
    SCOPED_TRACE(snapshot ? "snapshot and tail" : "journal only");
    JournalDir dir("iceberg_peaks");
    const Config config = with(journalConfig(), 10);
    const auto shard = [&]
    {
      return std::make_unique<ShardOn<TypeParam>>(dir, Journal::Sync::Off, false, keepEverything(),
                                                  deskBook<TypeParam>(64), config);
    };
    uint64_t state = 0;
    {
      const auto s = shard();
      (*s)->start();
      ASSERT_TRUE(s->send(iceberg(1, Side::BUY, 95, 10, 1)));
      ASSERT_TRUE(s->send(peaksLimit(2)));
      if (snapshot)
      {
        ASSERT_TRUE((*s)->checkpointNow());
      }
      ASSERT_TRUE(s->send(iceberg(2, Side::SELL, 105, 2, 1)));
      ASSERT_TRUE(s->send(iceberg(3, Side::SELL, 105, 3, 1)));
      ASSERT_TRUE(s->rests(1) && s->rests(2) && !s->rests(3));
      state = s->state();
      (*s)->stop();
    }
    const auto s = shard();
    (*s)->start();
    EXPECT_EQ((*s)->recoveredFromSnapshotRecords() > 0, snapshot);
    EXPECT_EQ(s->state(), state);
    EXPECT_EQ((*s)->engine().riskLimits().maxIcebergPeaks, 2u);
    ASSERT_TRUE(s->rests(1) && s->rests(2));
    s->send(iceberg(4, Side::BUY, 94, 3, 1));
    EXPECT_FALSE(s->rests(4));
    s->send(plain(5, Side::SELL, 95, 9, OTHER));
    ASSERT_TRUE(s->rests(1));
    EXPECT_EQ((*s)->engine().book().find(1)->leaves, qty(1));
    s->send(cancelOf(1, WHALE));
    EXPECT_FALSE(s->rests(1));
    (*s)->stop();
  }
}

// ---- ways in ------------------------------------------------------------------------

TEST(IcebergPeaksWire, AFixClientIsToldTheReason)
{
  Perimeter venue({}, with(journalConfig(), 10));
  const int port = venue.openFix({WHALE});
  FixPeer<TcpConnection> client;
  ASSERT_TRUE(client.connectTo(port));
  ASSERT_TRUE(client.logonWithReset());
  ASSERT_EQ(client.read().type(), "A");
  const auto order = [&](const char* id, const char* total)
  {
    return client.admin("D", {{11, id}, {55, "1"}, {54, "1"}, {38, total}, {44, "95"}, {40, "2"}, {111, "1"}});
  };
  ASSERT_TRUE(order("1", "10.5"));
  FixMessage m = client.read();
  EXPECT_EQ(m.type(), "8");
  EXPECT_EQ(m[150], "8");
  EXPECT_EQ(m[39], "8");
  EXPECT_EQ(m[11], "1");
  EXPECT_EQ(m[58], "InvalidQuantity");

  ASSERT_TRUE(order("2", "10"));
  EXPECT_EQ(client.read()[150], "0");
  ASSERT_TRUE(client.admin("G", {{41, "2"}, {11, "3"}, {55, "1"}, {54, "1"}, {38, "10.5"}, {44, "95"}, {40, "2"}}));
  m = client.read();
  EXPECT_EQ(m.type(), "9");
  EXPECT_EQ(m[434], "2");
  EXPECT_EQ(m[58], "InvalidQuantity");
  EXPECT_EQ(venue.openOrders(WHALE), 1u);
}

TEST(IcebergPeaksWire, AnSbeClientIsToldTheReason)
{
  using Out = SbePeer::Out;
  Perimeter venue({}, with(journalConfig(), 10));
  const int port = venue.openSbe({WHALE});
  SbePeer client;
  ASSERT_TRUE(client.connectTo(port));
  QuoteLadder l = ladderOf(4, 14, {{95, 11, 105, 5}}, WHALE, 0);
  l.visibleQuantity = qty(1);
  const std::pair<OrderId, InboundCommand> sent[] = {
      {1, iceberg(1, Side::BUY, 95, 10.5, 1)}, {4, l}};
  // An id and a symbol come before the reason in both of these reports.
  const auto reason = [](const SbePeer::Frame& f)
  { return static_cast<RejectReason>(f.bytes[sbe::kHeaderSize + 12]); };
  for (const auto& [id, command] : sent)
  {
    SCOPED_TRACE(id);
    ASSERT_TRUE(client.send(command));
    const SbePeer::Frame f = client.read();
    ASSERT_TRUE(f.is(Out::Rejected));
    EXPECT_EQ(f.orderId(), id);
    EXPECT_EQ(reason(f), BAD_SIZE);
  }
  ASSERT_TRUE(client.send(iceberg(6, Side::BUY, 95, 10, 1)));
  EXPECT_TRUE(client.read().is(Out::Accepted));
  ASSERT_TRUE(client.send(amendOf(6, 95, 10.5, WHALE)));
  const SbePeer::Frame f = client.read();
  ASSERT_TRUE(f.is(Out::CancelRejected));
  EXPECT_EQ(f.orderId(), 6u);
  EXPECT_EQ(reason(f), BAD_SIZE);
}

TEST(IcebergPeaksWire, AJsonClientIsToldTheReason)
{
  const SymbolScales scales;
  Pit<MatchingBook> p(with(deskConfig(), 10));
  const auto answer = [&](const std::string& json)
  {
    const auto command = RestJson::decode(scales, json);
    EXPECT_TRUE(command.has_value()) << json;
    std::string out;
    if (command)
    {
      p.send(*command);
      for (const OutboundEvent& e : p.events)
      {
        out += RestJson::encode(scales, e);
      }
    }
    return out;
  };
  const std::string start = R"({"action":"new","symbol":1,"side":"buy","price":95,"visible":1,"account":7,)";
  const std::string refusal = answer(start + R"("id":1,"qty":10.5})");
  EXPECT_NE(refusal.find(R"("type":"rejected")"), std::string::npos) << refusal;
  EXPECT_NE(refusal.find(R"("reason":"InvalidQuantity")"), std::string::npos) << refusal;
  answer(start + R"("id":2,"qty":10})");
  EXPECT_NE(p.engine.book().find(2), nullptr);
  const std::string amend = answer(R"({"action":"modify","id":2,"symbol":1,"qty":10.5,"account":7})");
  EXPECT_NE(amend.find(R"("reason":"InvalidQuantity")"), std::string::npos) << amend;
}

// ---- what it is for -------------------------------------------------------------------

// A size of 10 that shows one unit at a time would print a billion trades.
TYPED_TEST(IcebergPeaks, ACommandPrintsNoMoreTradesThanPeaksAndOrders)
{
  constexpr size_t PEAKS = 100;
  constexpr size_t OTHERS = 3;
  for (const Side side : SIDES)
  {
    for (const bool auction : {false, true})
    {
      for (const bool takes : {false, true})  // the iceberg, rather than being taken
      {
        size_t most = 0;
        for (const int64_t peak : {int64_t{1}, qty(0.01).raw(), qty(0.1).raw() - 1, qty(0.1).raw(),
                                   qty(1).raw(), qty(3).raw()})
        {
          SCOPED_TRACE(std::string(side == Side::BUY ? "buy by " : "sell by ") + std::to_string(peak) +
                       (auction ? ", auction" : "") + (takes ? ", takes" : ""));
          Pit<TypeParam> p(deskConfig());
          if (auction)
          {
            p.send(AdminCmd{kDeskSymbol, AdminAction::BeginPreOpen, {}});
          }
          NewOrder ice = iceberg(1, side, 100, 10, 0);
          ice.visibleQuantity = raw(peak);
          if (auction && takes)
          {
            ice.type = OrderType::MARKET;
          }
          size_t printed = 0;
          const auto send = [&](const InboundCommand& c)
          {
            const RejectReason r = p.send(c);
            printed = std::max(printed, p.trades);
            return r;
          };
          const RejectReason answer = peak < qty(0.1).raw() ? BAD_SIZE : FINE;
          if (!takes)
          {
            EXPECT_EQ(send(ice), answer);
          }
          const Side others = takes ? opposite(side) : side;
          for (OrderId id = 2; id < 2 + OTHERS; ++id)
          {
            send(plain(id, others, 100, 4, OTHER));
          }
          if (takes)
          {
            EXPECT_EQ(send(ice), answer);
          }
          else
          {
            send(plain(9, opposite(side), 100, 22, THIRD));
          }
          if (auction)
          {
            EXPECT_EQ(printed, 0u);
            send(AdminCmd{kDeskSymbol, AdminAction::OpenContinuous, {}});
          }
          EXPECT_LE(printed, PEAKS + OTHERS);
          if (answer == FINE)
          {
            EXPECT_EQ(p.engine.book().find(1), nullptr) << "it traded whole";
          }
          most = std::max(most, printed);
        }
        if (!takes)
        {
          EXPECT_GE(most, PEAKS);
        }
      }
    }
  }
}

}  // namespace
