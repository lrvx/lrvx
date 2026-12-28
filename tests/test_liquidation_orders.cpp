/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// A liquidation that goes through an executor is an order like any other: it
// has a latency, it can wait for a market, it can end without a fill. One
// position has one such order at a time, and what it traded is booked once.

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/liquidation_engine.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <deque>
#include <functional>
#include <map>
#include <random>
#include <set>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{
constexpr SymbolId OTHER = 2;
// Ids below are orders of the tests, the engine numbers its own far above.
constexpr OrderId kOwnOrders = 1'000;

using Ids = std::vector<uint64_t>;

// Where a position is kept.
enum class Home
{
  Standalone,
  Isolated,
  Cross,
};

constexpr Home kHomes[] = {Home::Standalone, Home::Isolated, Home::Cross};

const char* nameOf(Home home)
{
  switch (home)
  {
    case Home::Standalone:
      return "standalone";
    case Home::Isolated:
      return "isolated leg";
    case Home::Cross:
      return "cross leg";
  }
  return "?";
}

// Written down for a long position; for a short one every price is mirrored at
// 100 and every size changes its sign. No slippage, no maintenance margin, a
// fund of 1000.
struct Desk : SidedSimulator
{
  const Home home;
  LiquidationEngine engine;
  std::deque<Account> accounts;

  Desk(Side side, Home where) : SidedSimulator(side, QueueModel::TOB), home(where)
  {
    engine.setLiquidationSlippageBps(0.0);
    engine.setInsuranceFundCapital(1000.0);
    engine.setExecutor(&exec);
  }

  double sign() const { return side == Side::BUY ? 1.0 : -1.0; }

  Account& account(uint64_t id)
  {
    return *std::ranges::find(accounts, id, [](const Account& a)
                              { return a.accountId(); });
  }

  // An account with one position and `equity` behind it.
  void hold(uint64_t id, double qty, double entry, double equity, SymbolId sym = SYM)
  {
    if (home == Home::Standalone)
    {
      engine.openPosition({.accountId = id,
                           .symbol = sym,
                           .quantity = Quantity::fromDouble(sign() * qty),
                           .entryPrice = price(entry),
                           .equity = Volume::fromDouble(equity)});
      return;
    }
    const bool isCross = home == Home::Cross;
    Account& a = accounts.emplace_back(id, isCross ? equity : 0.0);
    a.setMarginMode(isCross ? MarginMode::Cross : MarginMode::Isolated);
    a.openPosition(sym, sign() * qty, price(entry).toDouble(), isCross ? 0.0 : equity);
    engine.attachAccount(&a);
  }

  // The size of the position in the direction the test is written for.
  double held(uint64_t id, SymbolId sym = SYM) const
  {
    double total = 0.0;
    const auto add = [&](const LeveragedPosition& p)
    {
      total += p.accountId == id && p.symbol == sym ? sign() * p.quantity.toDouble() : 0.0;
    };
    std::ranges::for_each(engine.positions(), add);
    for (const Account& a : accounts)
    {
      std::ranges::for_each(a.positions(), add);
    }
    return total;
  }

  void drop(uint64_t id, SymbolId sym = SYM)
  {
    home == Home::Standalone ? engine.closePosition(id, sym) : account(id).closePosition(sym);
  }

  Desk& at(int64_t ns)
  {
    Simulator::at(ns);
    return *this;
  }

  // Fifty lots where the position can be closed at `bid`.
  Desk& quote(double bid, SymbolId sym = SYM)
  {
    const std::pmr::vector<BookLevel> closing{{price(bid), Quantity::fromDouble(50.0)}};
    const std::pmr::vector<BookLevel> away{{price(bid + 1.0), Quantity::fromDouble(50.0)}};
    side == Side::BUY ? exec.onBookUpdate(sym, closing, away)
                      : exec.onBookUpdate(sym, away, closing);
    return *this;
  }

  LiquidationOutcome mark(double p, SymbolId sym = SYM)
  {
    return engine.onMark(sym, price(p).toDouble());
  }

  LiquidationOutcome tick(int64_t ns, double p) { return at(ns).quote(p).mark(p); }

  // The liquidation orders the executor reported about, in their order.
  std::vector<OrderId> orders() const
  {
    std::vector<OrderId> ids;
    for (const auto& ev : events)
    {
      if (ev.order.id >= kOwnOrders && std::ranges::find(ids, ev.order.id) == ids.end())
      {
        ids.push_back(ev.order.id);
      }
    }
    return ids;
  }

  // What the liquidation orders traded.
  double closed(SymbolId sym = SYM) const
  {
    int64_t total = 0;
    for (const auto& f : exec.fills())
    {
      if (f.orderId >= kOwnOrders && f.symbol == sym)
      {
        total += f.side == side ? -f.quantity.raw() : f.quantity.raw();
      }
    }
    return Quantity::fromRaw(total).toDouble();
  }

  // The marks that closed something, and how many positions each.
  std::vector<uint32_t> cascades() const
  {
    std::vector<uint32_t> sizes = engine.cascadeSizesPerTick();
    std::erase(sizes, 0u);
    return sizes;
  }

  OrderEventStatus lastStatusOf(OrderId id) const
  {
    OrderEventStatus status{};
    for (const auto& ev : events)
    {
      status = ev.order.id == id ? ev.status : status;
    }
    return status;
  }
};

void inEveryHome(const std::function<void(Desk&)>& test)
{
  for (const Home home : kHomes)
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(nameOf(home)) + (side == Side::BUY ? ", long" : ", short"));
      Desk desk(side, home);
      test(desk);
    }
  }
}

void expectNothing(const LiquidationOutcome& out)
{
  EXPECT_EQ(out.liquidated, Ids{});
  EXPECT_EQ(out.adlClosedOut, Ids{});
  EXPECT_EQ(out.liquidationsCount, 0u);
  EXPECT_EQ(out.insurancePaymentsCount, 0u);
  EXPECT_EQ(out.insuranceFundDelta, 0.0);
}

void expectClosed(const LiquidationOutcome& out, const Ids& accounts, double paidByFund)
{
  EXPECT_EQ(out.liquidated, accounts);
  EXPECT_EQ(out.liquidationsCount, accounts.size());
  EXPECT_NEAR(out.insuranceFundDelta, -paidByFund, 1e-9);
}
}  // namespace

// One order for one position.

TEST(LiquidationOrders, AreBookedInTheSameCallWithoutALatency)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 96.0));
        expectClosed(desk.tick(10, 90.0), {1}, 5.0);
        expectNothing(desk.tick(20, 90.0));
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.closed(), 1.0);
        EXPECT_EQ(desk.held(1), 0.0);
        EXPECT_EQ(desk.engine.insuranceFundBalance(), 995.0);
      });
}

TEST(LiquidationOrders, OneIsEnoughWhileItIsOnItsWay)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        for (const int64_t ns : {0, 10, 20, 30, 40})
        {
          SCOPED_TRACE(ns);
          expectNothing(desk.tick(ns, 90.0));
          EXPECT_EQ(desk.held(1), 1.0);
          EXPECT_EQ(desk.orders().size(), 1u);
        }
        expectClosed(desk.tick(50, 90.0), {1}, 5.0);
        EXPECT_EQ(desk.held(1), 0.0);
        for (const int64_t ns : {60, 70, 110})
        {
          SCOPED_TRACE(ns);
          expectNothing(desk.tick(ns, 90.0));
        }
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.closed(), 1.0);
        EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
        EXPECT_EQ(desk.cascades(), (std::vector<uint32_t>{1}));
        EXPECT_EQ(desk.engine.insuranceFundBalance(), 995.0);
      });
}

TEST(LiquidationOrders, TheTotalsDoNotDependOnTheLatency)
{
  for (const int64_t latency : {0, 10, 50, 70})
  {
    SCOPED_TRACE("latency " + std::to_string(latency));
    inEveryHome(
        [&](Desk& desk)
        {
          desk.exec.setSubmitAckLatency(latency, 0);
          desk.engine.setInsuranceFundCapital(6.0);
          desk.hold(1, 1.0, 100.0, 5.0);     // loses 10, short of 5
          desk.hold(2, 2.0, 100.0, 4.0);     // loses 20, short of 16
          desk.hold(3, 1.0, 100.0, 50.0);    // healthy
          desk.hold(4, -1.0, 100.0, 100.0);  // gains 10
          desk.hold(5, -5.0, 95.0, 100.0);   // gains 25, the first in the queue
          for (int64_t ns = 0; ns <= 120; ns += 10)
          {
            desk.tick(ns, 90.0);
          }
          EXPECT_EQ(desk.closed(), 3.0);
          EXPECT_EQ(desk.orders().size(), 2u);
          EXPECT_EQ(desk.engine.liquidationsCount(), 2u);
          EXPECT_EQ(desk.cascades(), (std::vector<uint32_t>{2}));
          EXPECT_EQ(desk.engine.deficitsPaidByFund(), (std::vector<double>{6.0}));
          EXPECT_EQ(desk.engine.deficitsPaidByAdl(), (std::vector<double>{15.0}));
          EXPECT_EQ(desk.engine.insuranceFundBalance(), 0.0);
          EXPECT_EQ(desk.held(1), 0.0);
          EXPECT_EQ(desk.held(2), 0.0);
          EXPECT_EQ(desk.held(3), 1.0);
          EXPECT_EQ(desk.held(4), -1.0);
          EXPECT_EQ(desk.held(5), 0.0);
        });
  }
}

TEST(LiquidationOrders, OneWaitsWhileThereIsNoMarket)
{
  for (const bool otherSideIsQuoted : {false, true})
  {
    SCOPED_TRACE(otherSideIsQuoted ? "one side of the book" : "no book");
    inEveryHome(
        [&](Desk& desk)
        {
          desk.hold(1, 1.0, 100.0, 5.0);
          for (const int64_t ns : {0, 10, 20, 30})
          {
            SCOPED_TRACE(ns);
            desk.at(ns);
            if (otherSideIsQuoted)
            {
              desk.levels({}, {{91.0, 5.0}});
            }
            expectNothing(desk.mark(90.0));
          }
          EXPECT_EQ(desk.orders().size(), 1u);
          EXPECT_EQ(desk.held(1), 1.0);
          expectClosed(desk.tick(40, 90.0), {1}, 5.0);
          expectNothing(desk.tick(50, 90.0));
          EXPECT_EQ(desk.orders().size(), 1u);
          EXPECT_EQ(desk.closed(), 1.0);
          EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
        });
  }
}

TEST(LiquidationOrders, OneWaitsForTheEndOfAnOutage)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setVenueAvailability(&desk.venue);
        desk.venue.scheduleOutageEx(100, 100, OutageType::SubmitOnlyDown, OnOutage::HOLD);
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.tick(50, 100.0);
        for (const int64_t ns : {110, 130, 150, 190})
        {
          SCOPED_TRACE(ns);
          expectNothing(desk.tick(ns, 90.0));
        }
        EXPECT_EQ(desk.closed(), 0.0);
        expectClosed(desk.tick(200, 90.0), {1}, 5.0);
        expectNothing(desk.tick(210, 90.0));
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.closed(), 1.0);
        EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
      });
}

TEST(LiquidationOrders, OneWaitsForTheOpenOfTheNextBar)
{
  inEveryHome(
      [](Desk& desk)
      {
        const auto flatBar = [&](double p)
        { desk.exec.onBar(SYM, desk.price(p), desk.price(p), desk.price(p), desk.price(p)); };
        desk.hold(1, 1.0, 100.0, 5.0);
        flatBar(90.0);
        desk.inBarCallback(
            [&]
            {
              expectNothing(desk.mark(90.0));
              expectNothing(desk.mark(90.0));
              expectNothing(desk.mark(89.0));
            });
        EXPECT_EQ(desk.closed(), 0.0);
        flatBar(90.0);
        EXPECT_EQ(desk.closed(), 1.0);
        expectClosed(desk.mark(90.0), {1}, 5.0);
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.held(1), 0.0);
      });
}

TEST(LiquidationOrders, TwoPositionsOfOneSymbolHaveOneEach)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.hold(2, 2.0, 100.0, 4.0);
        for (const int64_t ns : {0, 10, 20})
        {
          expectNothing(desk.tick(ns, 90.0));
        }
        EXPECT_EQ(desk.orders().size(), 2u);
        // The first takes the lot at 90, the second goes below it.
        desk.at(50).levels({{90.0, 1.0}, {88.0, 50.0}}, {{91.0, 5.0}});
        expectClosed(desk.mark(90.0), {1, 2}, 5.0 + 20.0);
        EXPECT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.closed(), 3.0);
        EXPECT_EQ(desk.cascades(), (std::vector<uint32_t>{2}));
      });
}

TEST(LiquidationOrders, PositionsOnOppositeSidesHaveOneEach)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.hold(2, -2.0, 80.0, 4.0);
        for (const int64_t ns : {0, 10, 20})
        {
          expectNothing(desk.tick(ns, 90.0));
        }
        // One sells at 90, the other buys at 91.
        expectClosed(desk.tick(50, 90.0), {1, 2}, 5.0 + 18.0);
        expectNothing(desk.tick(60, 90.0));
        EXPECT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.closed(), 1.0 - 2.0);
        EXPECT_EQ(desk.held(1), 0.0);
        EXPECT_EQ(desk.held(2), 0.0);
      });
}

// What it traded is booked at the next mark that walks the position.

TEST(LiquidationOrders, AreBookedAtThePriceTheyTradedAt)
{
  struct Case
  {
    const char* name;
    double fill;
    double mark;
    double paidByFund;
    double returned;  // what an account keeps
  };
  const Case cases[] = {
      {"worse than the mark that sent it", 80.0, 80.0, 15.0, 0.0},
      {"the mark is far from the trade", 85.0, 95.0, 10.0, 0.0},
      {"the position is healthy again", 97.0, 97.0, 0.0, 2.0},
      {"at a profit", 103.0, 103.0, 0.0, 8.0},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    inEveryHome(
        [&](Desk& desk)
        {
          desk.exec.setSubmitAckLatency(50, 0);
          desk.hold(1, 1.0, 100.0, 5.0);
          expectNothing(desk.tick(0, 90.0));
          desk.at(50).quote(c.fill);
          expectClosed(desk.mark(c.mark), {1}, c.paidByFund);
          EXPECT_EQ(desk.held(1), 0.0);
          EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
          EXPECT_EQ(desk.engine.insuranceFundBalance(), 1000.0 - c.paidByFund);
          if (desk.home != Home::Standalone)
          {
            EXPECT_EQ(desk.account(1).equity().toDouble(), c.returned);
          }
        });
  }
}

TEST(LiquidationOrders, AreBookedAtTheFirstMarkAfterTheTrade)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        desk.at(50).quote(88.0);
        desk.at(60).quote(99.0);
        EXPECT_EQ(desk.closed(), 1.0);
        EXPECT_EQ(desk.held(1), 1.0);
        EXPECT_EQ(desk.engine.liquidationsCount(), 0u);
        desk.at(70).quote(99.5);
        expectClosed(desk.mark(99.5), {1}, 7.0);
        EXPECT_EQ(desk.held(1), 0.0);
      });
}

TEST(LiquidationOrders, AMarkOfAnotherSymbolDoesNotWalkAPosition)
{
  inEveryHome(
      [](Desk& desk)
      {
        if (desk.home == Home::Cross)
        {
          return;  // a cross account is one risk, any mark walks it
        }
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.tick(0, 90.0);
        desk.at(50).quote(90.0);
        expectNothing(desk.mark(50.0, OTHER));
        EXPECT_EQ(desk.held(1), 1.0);
        expectClosed(desk.mark(90.0), {1}, 5.0);
      });
}

TEST(LiquidationOrders, ADeficitThatArrivesLateIsPaidByAdl)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.engine.setInsuranceFundCapital(0.0);
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.hold(2, -1.0, 100.0, 50.0);
        EXPECT_EQ(desk.tick(0, 90.0).adlClosedOut, Ids{});
        EXPECT_EQ(desk.tick(20, 90.0).adlClosedOut, Ids{});
        const auto out = desk.tick(50, 90.0);
        EXPECT_EQ(out.liquidated, Ids{1});
        EXPECT_EQ(out.adlClosedOut, Ids{2});
        EXPECT_EQ(desk.engine.deficitsPaidByAdl(), (std::vector<double>{5.0}));
        EXPECT_EQ(desk.held(2), 0.0);
        if (desk.home != Home::Standalone)
        {
          EXPECT_EQ(desk.account(2).equity().toDouble(), 55.0);
        }
      });
}

// An order that ended leaves the position to the next one.

TEST(LiquidationOrders, AnotherIsSentWhenTheOrderWasCanceled)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.mark(90.0));
        ASSERT_EQ(desk.orders().size(), 1u);
        desk.exec.cancelAllOrders(SYM);
        EXPECT_EQ(desk.lastStatusOf(desk.orders().front()), OrderEventStatus::CANCELED);

        // A healthy position needs none.
        desk.quote(97.0);
        expectNothing(desk.mark(97.0));
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.held(1), 1.0);

        desk.quote(90.0);
        expectClosed(desk.mark(90.0), {1}, 5.0);
        EXPECT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.closed(), 1.0);
      });
}

TEST(LiquidationOrders, AnotherIsSentWhenTheOrderWasRefused)
{
  // The order of the strategy used up the limit of the venue.
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setRateLimitPolicy(budget(1, 1000));
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.at(100).quote(90.0);
        desk.exec.submitOrder(desk.order(1, 1.0, 50.0));
        expectNothing(desk.mark(90.0));
        ASSERT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.lastStatusOf(desk.orders().front()), OrderEventStatus::REJECTED_RATE_LIMIT);
        EXPECT_EQ(desk.held(1), 1.0);

        expectClosed(desk.tick(5000, 90.0), {1}, 5.0);
        EXPECT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.closed(), 1.0);
      });
}

TEST(LiquidationOrders, WhatAPartialFillLeftIsSentAgain)
{
  // Self-trade prevention takes the 0.4 of the resting order out of the
  // liquidation of the same account.
  for (const int64_t latency : {0, 50})
  {
    SCOPED_TRACE("latency " + std::to_string(latency));
    inEveryHome(
        [&](Desk& desk)
        {
          const auto quote = [&]
          { desk.levels({{90.0, 50.0}}, {{95.0, 5.0}}); };
          desk.exec.setSTPMode(STPMode::Decrement);
          desk.hold(0, 1.0, 100.0, 5.0);
          desk.at(0);
          quote();
          desk.exec.submitOrder(desk.order(1, 0.4, 91.0));
          desk.exec.setSubmitAckLatency(latency, 0);

          desk.at(10).mark(90.0);
          if (latency != 0)
          {
            EXPECT_EQ(desk.closed(), 0.0);
            EXPECT_EQ(desk.held(0), 1.0);
            desk.at(60);
            quote();
            EXPECT_EQ(desk.closed(), 0.6);
            const auto out = desk.mark(90.0);
            EXPECT_EQ(out.liquidated, Ids{0});
            EXPECT_NEAR(desk.held(0), 0.4, 1e-9);
          }
          for (int64_t ns = 70; ns <= 200; ns += 10)
          {
            desk.at(ns);
            quote();
            desk.mark(90.0);
          }
          EXPECT_EQ(desk.orders().size(), 2u);
          EXPECT_EQ(desk.closed(), 1.0);
          EXPECT_EQ(desk.held(0), 0.0);
          EXPECT_EQ(desk.engine.liquidationsCount(), 2u);
          EXPECT_NEAR(desk.engine.insuranceFundBalance(), 995.0, 1e-9);
        });
  }
}

TEST(LiquidationOrders, ARestThatIsHealthyIsLeftAlone)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSTPMode(STPMode::Decrement);
        desk.hold(0, 1.0, 100.0, 5.0);
        desk.at(0).levels({{90.0, 50.0}}, {{95.0, 5.0}});
        desk.exec.submitOrder(desk.order(1, 0.4, 91.0));
        desk.exec.setSubmitAckLatency(50, 0);
        expectNothing(desk.at(10).mark(90.0));

        // Closed at 99: the rest has lost nothing.
        for (int64_t ns = 60; ns <= 200; ns += 10)
        {
          desk.at(ns).levels({{99.0, 50.0}}, {{104.0, 5.0}});
          desk.mark(99.0);
        }
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.closed(), 0.6);
        EXPECT_NEAR(desk.held(0), 0.4, 1e-9);
        EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
        EXPECT_EQ(desk.engine.insuranceFundBalance(), 1000.0);
      });
}

// A position that is gone.

TEST(LiquidationOrders, AreCanceledWithThePositionTheCallerClosed)
{
  for (const bool onItsWay : {true, false})
  {
    SCOPED_TRACE(onItsWay ? "on its way" : "resting without a market");
    inEveryHome(
        [&](Desk& desk)
        {
          desk.exec.setSubmitAckLatency(onItsWay ? 50 : 0, 0);
          desk.hold(1, 1.0, 100.0, 5.0);
          desk.at(0);
          if (onItsWay)
          {
            desk.quote(90.0);
          }
          expectNothing(desk.mark(90.0));
          ASSERT_EQ(desk.orders().size(), 1u);
          expectNothing(desk.at(5).mark(99.0));
          desk.at(10).drop(1);
          expectNothing(desk.at(20).mark(90.0));

          expectNothing(desk.tick(60, 90.0));
          expectNothing(desk.tick(120, 90.0));
          EXPECT_EQ(desk.orders().size(), 1u);
          EXPECT_EQ(desk.lastStatusOf(desk.orders().front()), OrderEventStatus::CANCELED);
          EXPECT_EQ(desk.closed(), 0.0);
          EXPECT_EQ(desk.engine.liquidationsCount(), 0u);
          EXPECT_EQ(desk.engine.insuranceFundBalance(), 1000.0);
        });
  }
}

TEST(LiquidationOrders, AreCanceledWithThePositionAdlTook)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.engine.setInsuranceFundCapital(0.0);
        desk.hold(1, -1.0, 100.0, 5.0);
        desk.hold(2, 1.0, 100.0, 5.0);
        // The first is under water at 110 and its order is on its way when the
        // second goes bankrupt at 80.
        desk.exec.setSubmitAckLatency(50, 0);
        expectNothing(desk.tick(0, 110.0));
        ASSERT_EQ(desk.orders().size(), 1u);
        desk.exec.setSubmitAckLatency(0, 0);
        const auto out = desk.tick(10, 80.0);
        EXPECT_EQ(out.liquidated, Ids{2});
        EXPECT_EQ(out.adlClosedOut, Ids{1});
        EXPECT_EQ(desk.held(1), 0.0);
        ASSERT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.lastStatusOf(desk.orders().front()), OrderEventStatus::CANCELED);

        expectNothing(desk.tick(20, 80.0));
        expectNothing(desk.tick(60, 80.0));
        EXPECT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.closed(), 1.0);
        EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
      });
}

TEST(LiquidationOrders, AreCanceledWhenThePositionTurnedAround)
{
  for (const bool filled : {false, true})
  {
    SCOPED_TRACE(filled ? "filled" : "on its way");
    inEveryHome(
        [&](Desk& desk)
        {
          desk.exec.setSubmitAckLatency(50, 0);
          desk.hold(1, 1.0, 100.0, 5.0);
          expectNothing(desk.tick(0, 90.0));
          if (filled)
          {
            desk.at(50).quote(90.0);
            ASSERT_EQ(desk.closed(), 1.0);
          }
          // Only an account hands its positions out.
          if (desk.home == Home::Standalone)
          {
            return;
          }
          desk.account(1).positionsMut().front().quantity = Quantity::fromDouble(-desk.sign());
          desk.account(1).positionsMut().front().entryPrice = desk.price(90.0);

          expectNothing(desk.tick(filled ? 60 : 40, 90.0));
          expectNothing(desk.tick(120, 90.0));
          EXPECT_EQ(desk.held(1), -1.0);
          EXPECT_EQ(desk.orders().size(), 1u);
          EXPECT_EQ(desk.closed(), filled ? 1.0 : 0.0);
          EXPECT_EQ(desk.lastStatusOf(desk.orders().front()),
                    filled ? OrderEventStatus::FILLED : OrderEventStatus::CANCELED);

          expectNothing(desk.tick(130, 100.0));
          // It closes at the other side of the book, at 101.
          expectClosed(desk.tick(180, 100.0), {1}, 6.0);
          EXPECT_EQ(desk.held(1), 0.0);
        });
  }
}

TEST(LiquidationOrders, WhatFilledForAPositionThatIsGoneIsNotBooked)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        desk.hold(2, 1.0, 100.0, 50.0);
        expectNothing(desk.tick(0, 90.0));
        expectNothing(desk.tick(10, 99.0));
        desk.at(50).quote(90.0);
        EXPECT_EQ(desk.closed(), 1.0);
        desk.drop(1);
        const auto balance = [&]
        { return desk.home == Home::Standalone ? 0.0 : desk.account(1).equity().toDouble(); };
        const double before = balance();
        expectNothing(desk.mark(90.0));
        expectNothing(desk.tick(60, 90.0));
        EXPECT_EQ(desk.held(2), 1.0);
        EXPECT_EQ(desk.engine.liquidationsCount(), 0u);
        EXPECT_EQ(desk.engine.insuranceFundBalance(), 1000.0);
        EXPECT_EQ(balance(), before);
        EXPECT_EQ(desk.orders().size(), 1u);
      });
}

TEST(LiquidationOrders, APositionOpenedAfterwardsHasAnOrderOfItsOwn)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        expectNothing(desk.tick(5, 99.0));
        desk.drop(1);
        expectNothing(desk.tick(10, 90.0));

        // The same account and symbol, at another price and size.
        if (desk.home == Home::Standalone)
        {
          desk.hold(1, 2.0, 90.0, 5.0);
        }
        else
        {
          Account& account = desk.account(1);
          account.setEquity(desk.home == Home::Cross ? 5.0 : 0.0);
          account.openPosition(SYM, desk.sign() * 2.0, desk.price(90.0).toDouble(),
                               desk.home == Home::Cross ? 0.0 : 5.0);
        }
        expectNothing(desk.tick(50, 90.0));
        expectNothing(desk.tick(70, 90.0));
        EXPECT_EQ(desk.held(1), 2.0);
        EXPECT_EQ(desk.closed(), 0.0);

        expectNothing(desk.tick(80, 85.0));
        expectClosed(desk.tick(130, 85.0), {1}, 5.0);
        EXPECT_EQ(desk.closed(), 2.0);
        EXPECT_EQ(desk.orders().size(), 2u);
      });
}

TEST(LiquidationOrders, NeverCloseMoreThanThePositionHas)
{
  // The caller took most of it off while the order was on its way.
  for (const double left : {0.25, 0.5})
  {
    SCOPED_TRACE(left);
    inEveryHome(
        [&](Desk& desk)
        {
          if (desk.home == Home::Standalone)
          {
            return;  // nothing but closing changes a position of the engine
          }
          desk.exec.setSubmitAckLatency(50, 0);
          desk.hold(1, 1.0, 100.0, 4.0);
          expectNothing(desk.tick(0, 90.0));
          LeveragedPosition& position = desk.account(1).positionsMut().front();
          position.quantity = Quantity::fromDouble(desk.sign() * left);
          expectNothing(desk.tick(10, 90.0));
          desk.at(50).quote(90.0);
          const auto out = desk.mark(90.0);
          EXPECT_EQ(out.liquidated, Ids{1});
          EXPECT_EQ(desk.account(1).positionCount(), 0u);
          expectNothing(desk.tick(60, 90.0));
          expectNothing(desk.tick(120, 90.0));
          EXPECT_EQ(desk.account(1).positionCount(), 0u);
          // It lost ten a lot on what it had.
          EXPECT_NEAR(desk.account(1).equity().toDouble() + desk.engine.insuranceFundBalance(),
                      1004.0 - 10.0 * left, 1e-9);
          EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
        });
  }
}

TEST(LiquidationOrders, WhatThePositionGrewByIsClosedByTheNext)
{
  inEveryHome(
      [](Desk& desk)
      {
        if (desk.home == Home::Standalone)
        {
          return;
        }
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        desk.account(1).positionsMut().front().quantity = Quantity::fromDouble(desk.sign() * 3.0);
        expectNothing(desk.tick(10, 90.0));
        EXPECT_EQ(desk.tick(50, 90.0).liquidated, Ids{1});
        EXPECT_EQ(desk.held(1), 2.0);
        for (int64_t ns = 60; ns <= 150; ns += 10)
        {
          desk.tick(ns, 90.0);
        }
        EXPECT_EQ(desk.orders().size(), 2u);
        EXPECT_EQ(desk.closed(), 3.0);
        EXPECT_EQ(desk.held(1), 0.0);
        EXPECT_NEAR(desk.engine.insuranceFundBalance(), 975.0, 1e-7);
      });
}

TEST(LiquidationOrders, ADetachedAccountIsOutOfReach)
{
  inEveryHome(
      [](Desk& desk)
      {
        if (desk.home == Home::Standalone)
        {
          return;
        }
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        desk.engine.detachAccount(1);
        desk.accounts.clear();
        for (const int64_t ns : {10, 50, 60})
        {
          expectNothing(desk.tick(ns, 90.0));
        }
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.engine.insuranceFundBalance(), 1000.0);
      });
}

// The executor starts again, or is another one.

TEST(LiquidationOrders, AResetOfTheExecutorForgetsThem)
{
  for (const bool onItsWay : {true, false})
  {
    SCOPED_TRACE(onItsWay ? "on its way" : "resting without a market");
    inEveryHome(
        [&](Desk& desk)
        {
          // Trades of an earlier life, so the list of fills gets shorter.
          desk.at(0).quote(100.0);
          for (OrderId id = 1; id <= 5; ++id)
          {
            desk.exec.submitOrder(market(id, desk.side, 1.0));
          }
          desk.exec.reset();

          desk.exec.setSubmitAckLatency(onItsWay ? 50 : 0, 0);
          desk.hold(1, 1.0, 100.0, 5.0);
          if (onItsWay)
          {
            desk.quote(90.0);
          }
          expectNothing(desk.mark(90.0));
          EXPECT_EQ(desk.orders().size(), 1u);
          desk.exec.reset();
          desk.exec.setSubmitAckLatency(0, 0);

          desk.quote(90.0);
          EXPECT_EQ(desk.closed(), 0.0);
          expectClosed(desk.mark(90.0), {1}, 5.0);
          EXPECT_EQ(desk.orders().size(), 2u);
          EXPECT_EQ(desk.closed(), 1.0);
          EXPECT_EQ(desk.held(1), 0.0);
          expectNothing(desk.tick(100, 90.0));
          EXPECT_EQ(desk.closed(), 1.0);
        });
  }
}

TEST(LiquidationOrders, WhatFilledBeforeTheResetIsNotBookedAfterIt)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        desk.at(50).quote(90.0);
        EXPECT_EQ(desk.closed(), 1.0);
        desk.exec.reset();
        expectNothing(desk.tick(60, 97.0));
        EXPECT_EQ(desk.held(1), 1.0);
        expectNothing(desk.tick(70, 90.0));
        expectClosed(desk.tick(120, 90.0), {1}, 5.0);
        EXPECT_EQ(desk.closed(), 1.0);
      });
}

TEST(LiquidationOrders, AnotherExecutorGetsOrdersOfItsOwn)
{
  inEveryHome(
      [](Desk& desk)
      {
        Desk second(desk.side, Home::Standalone);
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));

        desk.engine.setExecutor(&second.exec);
        second.exec.setSubmitAckLatency(20, 0);
        second.at(10).quote(88.0);
        expectNothing(desk.mark(88.0));
        EXPECT_EQ(second.orders().size(), 1u);

        // The first executor goes on without the engine.
        desk.at(50).quote(50.0);
        expectNothing(desk.mark(88.0));
        EXPECT_EQ(second.orders().size(), 1u);
        second.at(30).quote(88.0);
        expectClosed(desk.mark(88.0), {1}, 7.0);
        EXPECT_EQ(second.closed(), 1.0);
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.held(1), 0.0);
      });
}

TEST(LiquidationOrders, TheSameExecutorKeepsThem)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        desk.engine.setExecutor(&desk.exec);
        expectNothing(desk.tick(10, 90.0));
        expectClosed(desk.tick(50, 90.0), {1}, 5.0);
        EXPECT_EQ(desk.orders().size(), 1u);
        EXPECT_EQ(desk.closed(), 1.0);
      });
}

TEST(LiquidationOrders, ACopyOfAPositionHasAnOrderOfItsOwn)
{
  for (const Side side : kBothSides)
  {
    Desk desk(side, Home::Standalone);
    desk.exec.setSubmitAckLatency(50, 0);
    desk.hold(1, 1.0, 100.0, 5.0);
    expectNothing(desk.tick(0, 90.0));
    LeveragedPosition copy = desk.engine.positions().front();
    copy.accountId = 2;
    desk.engine.openPosition(copy);
    expectNothing(desk.tick(10, 90.0));
    EXPECT_EQ(desk.orders().size(), 2u);
    expectClosed(desk.tick(50, 90.0), {1}, 5.0);
    expectClosed(desk.tick(60, 90.0), {2}, 5.0);
    EXPECT_EQ(desk.closed(), 2.0);
  }
}

TEST(LiquidationOrders, WithoutAnExecutorAPositionIsClosedAtOnce)
{
  inEveryHome(
      [](Desk& desk)
      {
        desk.exec.setSubmitAckLatency(50, 0);
        desk.hold(1, 1.0, 100.0, 5.0);
        expectNothing(desk.tick(0, 90.0));
        desk.engine.setExecutor(nullptr);
        expectClosed(desk.mark(90.0), {1}, 5.0);
        EXPECT_EQ(desk.held(1), 0.0);
      });
}

// A cross account closes one leg at a time.

namespace
{
struct TwoLegs : Desk
{
  Account& account;

  TwoLegs(Side side, double equity) : Desk(side, Home::Cross), account(accounts.emplace_back(1, equity))
  {
    account.openPosition(SYM, sign(), 100.0);
    account.openPosition(OTHER, sign(), 100.0);
    engine.attachAccount(&account);
    exec.setSubmitAckLatency(50, 0);
  }

  LiquidationOutcome tickBoth(int64_t ns, double first, double second)
  {
    at(ns).quote(first, SYM).quote(second, OTHER);
    return engine.onMarks({{SYM, price(first).toDouble()}, {OTHER, price(second).toDouble()}});
  }
};
}  // namespace

TEST(LiquidationOrders, ACrossAccountHasOneAtATime)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    TwoLegs desk(side, 10.0);
    for (const int64_t ns : {0, 10, 20, 30, 40})
    {
      SCOPED_TRACE(ns);
      expectNothing(desk.tickBoth(ns, 90.0, 92.0));
      EXPECT_EQ(desk.orders().size(), 1u);
    }
    EXPECT_EQ(desk.tickBoth(50, 90.0, 92.0).liquidated, Ids{1});
    EXPECT_EQ(desk.closed(SYM), 1.0);
    EXPECT_EQ(desk.closed(OTHER), 0.0);
    EXPECT_EQ(desk.held(1, SYM), 0.0);
    EXPECT_EQ(desk.held(1, OTHER), 1.0);
    EXPECT_EQ(desk.account.equity().toDouble(), 0.0);

    // The other leg alone is under water too.
    for (int64_t ns = 60; ns <= 150; ns += 10)
    {
      desk.tickBoth(ns, 90.0, 92.0);
    }
    EXPECT_EQ(desk.orders().size(), 2u);
    EXPECT_EQ(desk.closed(SYM), 1.0);
    EXPECT_EQ(desk.closed(OTHER), 1.0);
    EXPECT_EQ(desk.account.positionCount(), 0u);
    EXPECT_EQ(desk.engine.liquidationsCount(), 2u);
    EXPECT_EQ(desk.engine.insuranceFundBalance(), 992.0);
  }
}

TEST(LiquidationOrders, ALegThatBecameTheWorstWaitsForTheOrderAtWork)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    TwoLegs desk(side, 10.0);
    expectNothing(desk.tickBoth(0, 90.0, 99.0));
    expectNothing(desk.tickBoth(10, 90.0, 85.0));
    expectNothing(desk.tickBoth(20, 98.0, 85.0));
    ASSERT_EQ(desk.orders().size(), 1u);
    // The first leg closes at 98, which leaves 8 behind a loss of 1.
    EXPECT_EQ(desk.tickBoth(50, 98.0, 99.0).liquidated, Ids{1});
    for (int64_t ns = 60; ns <= 150; ns += 10)
    {
      expectNothing(desk.tickBoth(ns, 98.0, 99.0));
    }
    EXPECT_EQ(desk.orders().size(), 1u);
    EXPECT_EQ(desk.closed(OTHER), 0.0);
    EXPECT_EQ(desk.held(1, OTHER), 1.0);
    EXPECT_EQ(desk.account.equity().toDouble(), 8.0);
    EXPECT_EQ(desk.engine.insuranceFundBalance(), 1000.0);
  }
}

TEST(LiquidationOrders, AccountsDoNotWaitForEachOther)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    Desk desk(side, Home::Cross);
    desk.exec.setSubmitAckLatency(50, 0);
    desk.hold(1, 1.0, 100.0, 5.0);
    desk.hold(2, 1.0, 100.0, 6.0);
    expectNothing(desk.tick(0, 90.0));
    expectNothing(desk.tick(10, 90.0));
    EXPECT_EQ(desk.orders().size(), 2u);
    expectClosed(desk.tick(50, 90.0), {1, 2}, 9.0);
  }
}

// Many positions, a price that wanders, latencies that change: after every
// mark what the positions lost in size is what the orders traded, and nobody
// but the closed accounts and the fund had money taken.
TEST(LiquidationOrders, EveryTradeIsBookedOnceOnAnyMarket)
{
  constexpr int64_t kLatencies[] = {0, 5, 30, 80};
  inEveryHome(
      [&](Desk& desk)
      {
        std::mt19937 rng(static_cast<unsigned>(desk.home) * 2 + static_cast<unsigned>(desk.side));
        // The standard distributions differ between libraries.
        const auto pick = [&](int from, int to)
        { return from + static_cast<int>(rng() % static_cast<unsigned>(to - from + 1)); };
        desk.engine.setInsuranceFundCapital(1e6);
        std::map<uint64_t, double> opened;
        double middle = 100.0;
        uint64_t next = 1;
        for (int i = 1; i <= 1500; ++i)
        {
          middle = std::clamp(middle + 0.5 * pick(-3, 3), 60.0, 140.0);
          desk.exec.setSubmitAckLatency(kLatencies[pick(0, 3)], 0);
          if (pick(0, 4) == 0 && next <= 200)
          {
            const double size = 0.5 * pick(1, 6);
            const double qty = pick(0, 1) == 0 ? size : -size;
            desk.hold(next, qty, middle, 1.0 * pick(1, 8));
            opened[next++] = qty;
          }
          desk.at(i * 10);
          if (pick(0, 9) != 0)
          {
            desk.quote(middle);
          }
          desk.mark(middle);

          double longs = 0.0;
          double shorts = 0.0;
          for (const auto& [id, qty] : opened)
          {
            const double gone = qty - desk.held(id);
            ASSERT_GE(gone * (qty > 0.0 ? 1.0 : -1.0), 0.0) << "account " << id;
            ASSERT_LE(std::abs(gone), std::abs(qty)) << "account " << id;
            (qty > 0.0 ? longs : shorts) += std::abs(gone);
          }
          double sold = 0.0;
          double bought = 0.0;
          for (const auto& f : desk.exec.fills())
          {
            (f.side == desk.side ? bought : sold) += f.quantity.toDouble();
          }
          ASSERT_EQ(longs, sold) << "mark " << i;
          ASSERT_EQ(shorts, bought) << "mark " << i;
        }
        EXPECT_GT(desk.engine.liquidationsCount(), 50u);
      });
}
