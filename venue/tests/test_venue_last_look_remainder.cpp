/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the owner of an order is told it has left while last look holds parts of it.
 * A held part has not traded and is still the order's, so what is left and what has
 * traded add up to what was sent in every report, whichever hold is answered first.
 */
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx/book/ladder_book.h"

#include <gtest/gtest.h>

#include <string>
#include <type_traits>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr OrderId ORDER = 100;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

// Every order has an account of its own.
NewOrder limit(OrderId id, Side side, double quantity)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(100);
  o.quantity = qty(quantity);
  o.accountId = id;
  return o;
}

NewOrder lastLook(NewOrder o)
{
  o.lastLook = true;
  return o;
}

NewOrder immediate(NewOrder o)
{
  o.tif = TimeInForce::IOC;
  return o;
}

struct Report
{
  Quantity left;
  Quantity traded;
  Quantity shown;
};

template <class Book>
class Venue
{
 public:
  void send(const InboundCommand& c) { engine_.submit(c, 1); }

  void answer(size_t hold, bool accept)
  {
    send(LastLookDecision{holds_.at(hold).heldId, SYM, accept, {}, holds_.at(hold).makerAccount});
  }

  const std::vector<FillHeld>& holds() const { return holds_; }
  // Every report on ORDER that says what it has left.
  const std::vector<Report>& reports() const { return reports_; }

  Quantity shown() const
  {
    const RestingOrder* o = engine_.book().find(ORDER);
    return o == nullptr ? Quantity{} : o->leaves;
  }

  // What its owner reads on reconnecting.
  void expectListed(Quantity traded) const
  {
    const auto open = engine_.snapshotAccount(ORDER).openOrders;
    ASSERT_EQ(open.size(), traded == qty(10) ? 0U : 1U);
    if (!open.empty())
    {
      EXPECT_EQ(open[0].id, ORDER);
      EXPECT_EQ(open[0].price, px(100));
      EXPECT_EQ(open[0].leaves + traded, qty(10));
      EXPECT_EQ(open[0].cumQty, traded);
    }
  }

 private:
  static SymbolConfig config()
  {
    SymbolConfig c;
    c.id = SYM;
    c.tickSize = px(0.01);
    c.lastLookWindowNs = DurationNs{1000};
    return c;
  }

  static Book makeBook()
  {
    if constexpr (std::is_same_v<Book, LadderBook>)
    {
      return Book{LadderBook::Config{0, px(0.01).raw(), 16000, 64}};
    }
    else
    {
      return Book{};
    }
  }

  void on(const OutboundEvent& e)
  {
    if (const auto* h = std::get_if<FillHeld>(&e))
    {
      holds_.push_back(*h);
    }
    else if (const auto* a = std::get_if<OrderAccepted>(&e); a != nullptr && a->id == ORDER)
    {
      reports_.push_back({a->leavesQty, a->cumQty, a->displayQty});
    }
    else if (const auto* x = std::get_if<OrderExecuted>(&e); x != nullptr && x->id == ORDER)
    {
      reports_.push_back({x->leavesQty, x->cumQty, x->displayLeaves});
    }
    else if (const auto* m = std::get_if<OrderModified>(&e); m != nullptr && m->id == ORDER)
    {
      reports_.push_back({m->leavesQty, m->cumQty, m->displayLeaves});
    }
  }

  std::vector<FillHeld> holds_;
  std::vector<Report> reports_;
  MatchingEngine<Book> engine_{config(), [this](const OutboundEvent& e)
                               { on(e); }, makeBook()};
};

// The parts of ORDER that are held: all but 3 of its 10, or the whole of it.
const std::vector<std::vector<double>> PARTS{{3, 4}, {4, 6}, {2, 3, 5}, {5, 2}};

// Answers the holds that `open` leaves on ORDER in every way there is, from the
// first and from the last, and reads each report.
template <class Book, class Open>
void expectEveryReportAddsUp(const Open& open)
{
  size_t holds = 0;
  {
    Venue<Book> v;
    open(v);
    holds = v.holds().size();
  }
  ASSERT_GE(holds, 2U);
  for (unsigned accepted = 0; accepted < 1U << holds; ++accepted)
  {
    for (const bool lastFirst : {false, true})
    {
      SCOPED_TRACE("accepted " + std::to_string(accepted) + (lastFirst ? ", last first" : ""));
      Venue<Book> v;
      open(v);
      Quantity traded;
      v.expectListed(traded);
      for (size_t i = 0; i < holds; ++i)
      {
        const size_t hold = lastFirst ? holds - 1 - i : i;
        const bool accept = (accepted >> hold & 1U) != 0;
        const size_t before = v.reports().size();
        v.answer(hold, accept);
        traded += accept ? v.holds().at(hold).qty : Quantity{};
        ASSERT_GT(v.reports().size(), before);
        EXPECT_EQ(v.reports().back().traded, traded);
        EXPECT_EQ(v.reports().back().shown, v.shown());
        v.expectListed(traded);
      }
      for (const Report& r : v.reports())
      {
        EXPECT_EQ(r.left + r.traded, qty(10));
      }
    }
  }
}

}  // namespace

template <class Book>
class LastLookRemainder : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(LastLookRemainder, Books);

TYPED_TEST(LastLookRemainder, OfAMaker)
{
  for (const double peak : {0.0, 3.0})
  {
    for (const std::vector<double>& parts : PARTS)
    {
      SCOPED_TRACE("peak " + std::to_string(peak) + ", first " + std::to_string(parts[0]));
      expectEveryReportAddsUp<TypeParam>(
          [&](Venue<TypeParam>& v)
          {
            NewOrder order = lastLook(limit(ORDER, Side::SELL, 10));
            order.visibleQuantity = qty(peak);
            v.send(order);
            OrderId id = 1;
            for (const double part : parts)
            {
              v.send(immediate(limit(id++, Side::BUY, part)));
            }
          });
    }
  }
}

TYPED_TEST(LastLookRemainder, OfATaker)
{
  for (const double peak : {0.0, 2.0})
  {
    for (const std::vector<double>& parts : PARTS)
    {
      SCOPED_TRACE("peak " + std::to_string(peak) + ", first " + std::to_string(parts[0]));
      expectEveryReportAddsUp<TypeParam>(
          [&](Venue<TypeParam>& v)
          {
            OrderId id = 1;
            for (const double part : parts)
            {
              v.send(lastLook(limit(id++, Side::SELL, part)));
            }
            NewOrder order = limit(ORDER, Side::BUY, 10);
            order.visibleQuantity = qty(peak);
            v.send(order);
          });
    }
  }
}

// A stop takes when its price trades.
TYPED_TEST(LastLookRemainder, OfAStopThatFired)
{
  for (const std::vector<double>& parts : PARTS)
  {
    SCOPED_TRACE("first " + std::to_string(parts[0]));
    expectEveryReportAddsUp<TypeParam>(
        [&](Venue<TypeParam>& v)
        {
          v.send(limit(50, Side::SELL, 1));
          OrderId id = 1;
          for (const double part : parts)
          {
            v.send(lastLook(limit(id++, Side::SELL, part)));
          }
          NewOrder order = limit(ORDER, Side::BUY, 10);
          order.type = OrderType::STOP_LIMIT;
          order.triggerPrice = px(100);
          v.send(order);
          v.send(immediate(limit(51, Side::BUY, 1)));
        });
  }
}

// The report that it rests counts what is held as left, and not as shown.
TYPED_TEST(LastLookRemainder, AStopThatFiredShowsWhatRests)
{
  Venue<TypeParam> v;
  v.send(limit(50, Side::SELL, 1));
  v.send(lastLook(limit(1, Side::SELL, 7)));
  NewOrder order = limit(ORDER, Side::BUY, 10);
  order.type = OrderType::STOP_LIMIT;
  order.triggerPrice = px(100);
  v.send(order);
  v.send(immediate(limit(51, Side::BUY, 1)));
  ASSERT_EQ(v.holds().size(), 1U);
  EXPECT_EQ(v.shown(), qty(3));
  EXPECT_EQ(v.reports().back().left, qty(10));
  EXPECT_EQ(v.reports().back().shown, qty(3));
}

// Taken for 6 on its way in, and for the 4 that rested as a maker.
TYPED_TEST(LastLookRemainder, OfAnOrderHeldOnBothSides)
{
  expectEveryReportAddsUp<TypeParam>(
      [](Venue<TypeParam>& v)
      {
        v.send(lastLook(limit(1, Side::SELL, 6)));
        v.send(lastLook(limit(ORDER, Side::BUY, 10)));
        v.send(immediate(limit(2, Side::SELL, 4)));
      });
}
