/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Who pays when a closed position lost more than what was behind it: first the
// insurance fund, then the winners on the other side of the same contract.

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/liquidation_engine.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <set>

using namespace lrvx;
using lrvx::test_simulator::kBothSides;

namespace
{
constexpr SymbolId A = 1;
constexpr SymbolId B = 2;
constexpr SymbolId C = 3;

using Ids = std::vector<uint64_t>;
using Amounts = std::vector<double>;
using Marks = std::vector<std::pair<SymbolId, double>>;

// Where a position is kept.
enum class Home
{
  Standalone,
  Isolated,
  Cross,
};

constexpr Home kHomes[] = {Home::Standalone, Home::Isolated, Home::Cross};
constexpr Home kAccounts[] = {Home::Isolated, Home::Cross};

const char* nameOf(Home home)
{
  switch (home)
  {
    case Home::Standalone:
      return "standalone";
    case Home::Isolated:
      return "isolated";
    case Home::Cross:
      return "cross";
  }
  return "?";
}

struct Leg
{
  SymbolId symbol;
  double qty;
  double entry;
};

// Written down for a price that falls and bankrupts longs; the mirrored run
// turns every price around 100 and changes the sign of every size. Closing
// costs nothing, there is no maintenance margin and no fund unless the test
// says so.
struct Venue
{
  const Side side;
  const Home home;
  LiquidationEngine engine;
  std::deque<Account> accounts;
  std::map<SymbolId, double> marks;

  Venue(Side ours, Home where) : side(ours), home(where)
  {
    engine.setLiquidationSlippageBps(0.0);
  }

  double sign() const { return side == Side::BUY ? 1.0 : -1.0; }
  double price(double p) const { return side == Side::BUY ? p : 200.0 - p; }

  void hold(uint64_t id, double qty, double entry, double equity, SymbolId sym = A)
  {
    if (home == Home::Standalone)
    {
      engine.openPosition({.accountId = id,
                           .symbol = sym,
                           .quantity = Quantity::fromDouble(sign() * qty),
                           .entryPrice = Price::fromDouble(price(entry)),
                           .equity = Volume::fromDouble(equity)});
      return;
    }
    const bool isCross = home == Home::Cross;
    Account& account = accounts.emplace_back(id, isCross ? equity : 0.0);
    account.setMarginMode(isCross ? MarginMode::Cross : MarginMode::Isolated);
    account.openPosition(sym, sign() * qty, price(entry), isCross ? 0.0 : equity);
    engine.attachAccount(&account);
  }

  // A cross account with several legs, wherever the others are kept.
  Account& cross(uint64_t id, double equity, const std::vector<Leg>& legs)
  {
    Account& account = accounts.emplace_back(id, equity);
    for (const Leg& leg : legs)
    {
      account.openPosition(leg.symbol, sign() * leg.qty, price(leg.entry));
    }
    engine.attachAccount(&account);
    return account;
  }

  const Account& account(uint64_t id) const
  {
    return *std::ranges::find(accounts, id, [](const Account& a)
                              { return a.accountId(); });
  }

  double held(uint64_t id, SymbolId sym = A) const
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

  LiquidationOutcome mark(double p, SymbolId sym = A)
  {
    marks[sym] = price(p);
    return engine.onMark(sym, price(p));
  }

  LiquidationOutcome mark(const Marks& all)
  {
    Marks mirrored;
    for (const auto& [sym, p] : all)
    {
      marks[sym] = price(p);
      mirrored.emplace_back(sym, price(p));
    }
    return engine.onMarks(mirrored);
  }

  // What the accounts and the fund are worth at the last marks.
  double wealth() const
  {
    double total = engine.insuranceFundBalance();
    for (const Account& a : accounts)
    {
      total += a.equity().toDouble();
      for (const LeveragedPosition& p : a.positions())
      {
        total += p.equity.toDouble() +
                 p.quantity.toDouble() * (marks.at(p.symbol) - p.entryPrice.toDouble());
      }
    }
    return total;
  }
};

void inHomes(std::span<const Home> homes, const std::function<void(Venue&)>& test)
{
  for (const Home home : homes)
  {
    for (const Side side : kBothSides)
    {
      SCOPED_TRACE(std::string(nameOf(home)) + (side == Side::BUY ? "" : ", mirrored"));
      Venue venue(side, home);
      test(venue);
    }
  }
}

void expectAmounts(Amounts got, Amounts expected)
{
  std::ranges::sort(got);
  std::ranges::sort(expected);
  ASSERT_EQ(got.size(), expected.size()) << ::testing::PrintToString(got);
  for (size_t i = 0; i < got.size(); ++i)
  {
    EXPECT_NEAR(got[i], expected[i], 1e-6) << ::testing::PrintToString(got);
  }
}

Ids sorted(Ids ids)
{
  std::ranges::sort(ids);
  return ids;
}
}  // namespace

// The other side of the contract pays.

TEST(LiquidationDeficits, AdlClosesTheOppositeSideOnly)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.hold(1, 10.0, 100.0, 50.0);
            venue.hold(2, 10.0, 50.0, 500.0);
            venue.hold(3, -10.0, 100.0, 1000.0);
            const auto out = venue.mark(90.0);
            EXPECT_EQ(out.liquidated, Ids{1});
            EXPECT_EQ(out.adlClosedOut, Ids{3});
            EXPECT_EQ(out.adlCloseoutsCount, 1u);
            EXPECT_EQ(venue.engine.deficitsPaidByAdl(), Amounts{50.0});
            EXPECT_EQ(venue.held(2), 10.0);
            EXPECT_EQ(venue.held(3), 0.0);
            if (venue.home != Home::Standalone)
            {
              // It gained 100 and pays 50 of it.
              EXPECT_EQ(venue.account(3).equity().toDouble(), 1050.0);
            }
          });
}

TEST(LiquidationDeficits, WinnersOfTheSameSideDoNotPayWhenNobodyElseCan)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.engine.setInsuranceFundCapital(20.0);
            venue.hold(1, 10.0, 100.0, 50.0);
            venue.hold(2, 10.0, 50.0, 500.0);
            venue.hold(3, -10.0, 80.0, 1000.0);  // opposite, but it loses
            const auto out = venue.mark(90.0);
            EXPECT_EQ(out.liquidated, Ids{1});
            EXPECT_EQ(out.adlClosedOut, Ids{});
            EXPECT_EQ(venue.engine.deficitsPaidByFund(), Amounts{20.0});
            EXPECT_EQ(venue.engine.deficitsPaidByAdl(), Amounts{});
            EXPECT_EQ(venue.held(2), 10.0);
            EXPECT_EQ(venue.held(3), -10.0);
          });
}

TEST(LiquidationDeficits, TheQueueOfASideFollowsTheRanking)
{
  struct Case
  {
    AdlRanking ranking;
    Ids queue;
    Amounts paid;
  };
  // Accounts 11 to 14 gain 10, 40, 20 and 10 with 5, 40, 100 and 5 behind them.
  // 11 and 14 are equal, so the lower id goes first.
  const Case cases[] = {
      {AdlRanking::PnlRatio, {11, 14, 12, 13}, {10.0, 10.0, 40.0, 20.0}},
      {AdlRanking::Binance, {12, 11, 14, 13}, {40.0, 10.0, 10.0, 20.0}},
      {AdlRanking::Bybit, {12, 11, 14, 13}, {40.0, 10.0, 10.0, 20.0}},
      {AdlRanking::PositionSize, {12, 13, 11, 14}, {40.0, 20.0, 10.0, 10.0}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(static_cast<int>(c.ranking));
    for (const Home home : kHomes)
    {
      SCOPED_TRACE(nameOf(home));
      Venue venue(Side::BUY, home);
      venue.engine.setAdlRanking(c.ranking);
      venue.hold(15, 50.0, 50.0, 1.0);  // the largest and the richest, on the losing side
      venue.hold(14, -1.0, 100.0, 5.0);
      venue.hold(13, -2.0, 100.0, 100.0);
      venue.hold(12, -4.0, 100.0, 40.0);
      venue.hold(11, -1.0, 100.0, 5.0);
      venue.hold(1, 20.0, 100.0, 60.0);  // short of 140
      const auto out = venue.mark(90.0);
      EXPECT_EQ(out.adlClosedOut, c.queue);
      EXPECT_EQ(venue.engine.deficitsPaidByAdl(), c.paid);
      EXPECT_EQ(venue.held(15), 50.0);
    }
  }
}

TEST(LiquidationDeficits, AnotherSymbolIsAnotherContract)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.hold(1, 10.0, 100.0, 50.0, A);  // short of 50
            venue.hold(2, 10.0, 100.0, 80.0, B);  // short of 20
            venue.hold(3, -10.0, 100.0, 1.0, A);  // gains 100
            venue.hold(4, -10.0, 100.0, 1.0, B);  // gains 100
            venue.hold(5, -10.0, 150.0, 1.0, C);  // gains 500
            const auto out = venue.mark({{A, 90.0}, {B, 90.0}, {C, 100.0}});
            EXPECT_EQ(sorted(out.liquidated), (Ids{1, 2}));
            EXPECT_EQ(sorted(out.adlClosedOut), (Ids{3, 4}));
            expectAmounts(venue.engine.deficitsPaidByAdl(), {50.0, 20.0});
            EXPECT_EQ(venue.held(5, C), -10.0);
          });
}

// Longs and shorts bankrupt in one mark.

TEST(LiquidationDeficits, OfBothSidesAreSettledApart)
{
  struct Case
  {
    const char* name;
    double fund;
    Amounts fromFund;
    Amounts fromWinners;  // of the longs' deficit of 60, of the shorts' of 20
  };
  const Case cases[] = {
      {"no fund", 0.0, {}, {60.0, 20.0}},
      {"a fund for half", 40.0, {40.0}, {30.0, 10.0}},
      {"a fund for nearly all", 79.0, {79.0}, {0.75, 0.25}},
      {"a fund for all", 80.0, {80.0}, {}},
      {"a fund for more", 1000.0, {80.0}, {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    inHomes(kHomes,
            [&](Venue& venue)
            {
              venue.engine.setInsuranceFundCapital(c.fund);
              venue.hold(1, 10.0, 100.0, 40.0);     // loses 100
              venue.hold(2, -10.0, 80.0, 80.0);     // loses 100
              venue.hold(3, -10.0, 100.0, 1000.0);  // gains 100
              venue.hold(4, 10.0, 80.0, 1000.0);    // gains 100
              const auto out = venue.mark(90.0);
              EXPECT_EQ(sorted(out.liquidated), (Ids{1, 2}));
              EXPECT_EQ(out.liquidationsCount, 2u);

              expectAmounts(venue.engine.deficitsPaidByFund(), c.fromFund);
              EXPECT_EQ(out.insurancePaymentsCount, c.fromFund.size());
              EXPECT_EQ(venue.engine.insurancePaymentsCount(), c.fromFund.size());
              EXPECT_NEAR(venue.engine.insuranceFundBalance(), std::max(0.0, c.fund - 80.0), 1e-9);
              EXPECT_NEAR(out.insuranceFundDelta, -std::min(c.fund, 80.0), 1e-9);

              expectAmounts(venue.engine.deficitsPaidByAdl(), c.fromWinners);
              const bool pay = !c.fromWinners.empty();
              EXPECT_EQ(sorted(out.adlClosedOut), pay ? (Ids{3, 4}) : Ids{});
              EXPECT_EQ(venue.held(3), pay ? 0.0 : -10.0);
              EXPECT_EQ(venue.held(4), pay ? 0.0 : 10.0);
              if (pay && venue.home != Home::Standalone)
              {
                EXPECT_NEAR(venue.account(3).equity().toDouble(), 1100.0 - c.fromWinners[0], 1e-6);
                EXPECT_NEAR(venue.account(4).equity().toDouble(), 1100.0 - c.fromWinners[1], 1e-6);
              }
              if (venue.home != Home::Standalone)
              {
                EXPECT_NEAR(venue.wealth(), 40.0 + 80.0 + 2000.0 - 100.0 - 100.0 + 200.0 + c.fund,
                            1e-6);
              }
            });
  }
}

TEST(LiquidationDeficits, OneSideDoesNotPayForTheOther)
{
  // Nobody gains on the longs' side, so what the shorts owe stays unpaid.
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.hold(1, 10.0, 100.0, 40.0);
            venue.hold(2, -10.0, 80.0, 80.0);
            venue.hold(3, -10.0, 100.0, 1000.0);
            venue.hold(4, -10.0, 100.0, 2000.0);
            const auto out = venue.mark(90.0);
            EXPECT_EQ(sorted(out.liquidated), (Ids{1, 2}));
            EXPECT_EQ(out.adlClosedOut, Ids{3});
            EXPECT_EQ(venue.engine.deficitsPaidByAdl(), Amounts{60.0});
            EXPECT_EQ(venue.held(4), -10.0);
          });
}

TEST(LiquidationDeficits, OfSeveralPositionsOnASideAreOne)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.engine.setInsuranceFundCapital(10.0);
            venue.hold(1, 10.0, 100.0, 50.0);
            venue.hold(2, 5.0, 100.0, 20.0);
            venue.hold(3, -10.0, 100.0, 10.0);  // gains 100
            const auto out = venue.mark(90.0);
            EXPECT_EQ(sorted(out.liquidated), (Ids{1, 2}));
            EXPECT_EQ(out.insurancePaymentsCount, 1u);
            EXPECT_EQ(out.adlClosedOut, Ids{3});
            EXPECT_EQ(venue.engine.deficitsPaidByFund(), Amounts{10.0});
            EXPECT_EQ(venue.engine.deficitsPaidByAdl(), Amounts{70.0});
          });
}

TEST(LiquidationDeficits, WithoutAdlOnlyTheFundPays)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.engine.setAdlEnabled(false);
            venue.engine.setInsuranceFundCapital(40.0);
            venue.hold(1, 10.0, 100.0, 40.0);
            venue.hold(2, -10.0, 80.0, 80.0);
            venue.hold(3, -10.0, 100.0, 1000.0);
            venue.hold(4, 10.0, 80.0, 1000.0);
            const auto out = venue.mark(90.0);
            EXPECT_EQ(out.adlClosedOut, Ids{});
            EXPECT_EQ(venue.engine.deficitsPaidByFund(), Amounts{40.0});
            EXPECT_EQ(venue.held(3), -10.0);
            EXPECT_EQ(venue.held(4), 10.0);
          });
}

// A cross account.

TEST(LiquidationDeficits, ACrossAccountWithALegLeftHasNone)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.engine.addTier(0.0, 0.005);
            venue.engine.setInsuranceFundCapital(1000.0);
            const Account& account = venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
            venue.hold(2, -10.0, 100.0, 1000.0, B);

            const auto out = venue.mark({{A, 110.0}, {B, 89.9}});
            EXPECT_EQ(out.liquidated, Ids{1});
            EXPECT_EQ(out.adlClosedOut, Ids{});
            EXPECT_EQ(out.insurancePaymentsCount, 0u);
            EXPECT_EQ(venue.engine.insuranceFundBalance(), 1000.0);
            EXPECT_EQ(account.equity(), Volume::fromDouble(-91.0));
            EXPECT_EQ(venue.held(1, A), 10.0);
            EXPECT_EQ(venue.held(1, B), 0.0);
            EXPECT_EQ(venue.held(2, B), -10.0);

            // It goes on with the balance below zero.
            const auto next = venue.mark({{A, 112.0}, {B, 80.0}});
            EXPECT_EQ(next.liquidated, Ids{});
            EXPECT_EQ(account.equity(), Volume::fromDouble(-91.0));

            // The last leg closes at 105 and brings 50.
            const auto last = venue.mark(105.0);
            EXPECT_EQ(last.liquidated, Ids{1});
            EXPECT_NEAR(last.insuranceFundDelta, -41.0, 1e-9);
            EXPECT_EQ(account.equity(), Volume{});
            EXPECT_EQ(account.positionCount(), 0u);
          });
}

TEST(LiquidationDeficits, ACrossAccountThatRecoversPaysItself)
{
  inHomes(kAccounts,
          [](Venue& venue)
          {
            venue.engine.addTier(0.0, 0.005);
            venue.engine.setInsuranceFundCapital(1000.0);
            Account& account = venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
            venue.mark({{A, 110.0}, {B, 89.9}});
            venue.mark(120.0);
            account.closePosition(A);
            EXPECT_EQ(account.equity(), Volume::fromDouble(109.0));
            EXPECT_EQ(venue.engine.insuranceFundBalance(), 1000.0);
          });
}

TEST(LiquidationDeficits, ALongOptionIsNothingToClose)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "" : "mirrored");
    Venue venue(side, Home::Cross);
    venue.engine.setInsuranceFundCapital(1000.0);
    Account& account = venue.cross(1, 10.0, {{A, 10.0, 100.0}});
    account.openPosition(B, 2.0, 5.0, 0.0, 1.0, /*isLongOption=*/true);
    account.setMark(B, 7.0);
    const auto out = venue.mark(90.0);
    EXPECT_EQ(out.liquidated, Ids{1});
    EXPECT_NEAR(out.insuranceFundDelta, -90.0, 1e-9);
    EXPECT_EQ(account.equity(), Volume{});
    ASSERT_EQ(account.positionCount(), 1u);
    EXPECT_TRUE(account.positions().front().isLongOption);
  }
}

// Which contracts the deficit of a cross account belongs to.

TEST(LiquidationDeficits, OfACrossAccountIsSharedByWhatItsLegsLost)
{
  struct Case
  {
    double fund;
    Amounts fromWinners;
  };
  const Case cases[] = {
      {0.0, {26.25, 43.75}},
      {7.0, {23.625, 39.375}},
      {70.0, {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.fund);
    inHomes(kHomes,
            [&](Venue& venue)
            {
              venue.engine.setInsuranceFundCapital(c.fund);
              venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
              venue.hold(2, -10.0, 100.0, 1000.0, A);
              venue.hold(3, -10.0, 100.0, 1000.0, B);
              venue.hold(4, 10.0, 50.0, 1000.0, A);
              venue.hold(5, 10.0, 50.0, 1000.0, B);
              EXPECT_EQ(venue.mark({{A, 100.0}, {B, 100.0}}).liquidated, Ids{});

              // The legs lose 30 and 50, 10 is behind them.
              const auto out = venue.mark({{A, 97.0}, {B, 95.0}});
              EXPECT_EQ(out.liquidated, (Ids{1, 1}));
              EXPECT_EQ(out.insurancePaymentsCount, c.fund > 0.0 ? 1u : 0u);
              expectAmounts(venue.engine.deficitsPaidByAdl(), c.fromWinners);
              EXPECT_EQ(sorted(out.adlClosedOut), c.fromWinners.empty() ? Ids{} : (Ids{2, 3}));
              EXPECT_EQ(venue.held(4, A), 10.0);
              EXPECT_EQ(venue.held(5, B), 10.0);
              EXPECT_EQ(venue.account(1).equity(), Volume{});
              if (venue.home != Home::Standalone)
              {
                if (!c.fromWinners.empty())
                {
                  EXPECT_NEAR(venue.account(2).equity().toDouble(), 1030.0 - c.fromWinners[0], 1e-6);
                  EXPECT_NEAR(venue.account(3).equity().toDouble(), 1050.0 - c.fromWinners[1], 1e-6);
                }
                EXPECT_NEAR(venue.wealth(), 10.0 + 4000.0 + 470.0 + 450.0 + c.fund, 1e-6);
              }
            });
  }
}

TEST(LiquidationDeficits, OfALongAndAShortLegGoToOppositeSides)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, -10.0, 100.0}});
            venue.hold(2, -10.0, 100.0, 1000.0, A);
            venue.hold(3, 10.0, 100.0, 1000.0, B);
            venue.hold(4, 10.0, 50.0, 100.0, A);
            venue.hold(5, -10.0, 150.0, 100.0, B);
            const auto out = venue.mark({{A, 97.0}, {B, 105.0}});
            EXPECT_EQ(out.liquidated, (Ids{1, 1}));
            EXPECT_EQ(sorted(out.adlClosedOut), (Ids{2, 3}));
            expectAmounts(venue.engine.deficitsPaidByAdl(), {26.25, 43.75});
            EXPECT_EQ(venue.held(4, A), 10.0);
            EXPECT_EQ(venue.held(5, B), -10.0);
          });
}

TEST(LiquidationDeficits, OfALongAndAShortLegInOneContractGoToBothSides)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            // Either leg loses 20 on a balance of 10.
            venue.cross(1, 10.0, {{A, 1.0, 100.0}, {A, -1.0, 60.0}});
            venue.hold(2, -10.0, 100.0, 1000.0, A);
            venue.hold(3, 10.0, 60.0, 1000.0, A);
            const auto out = venue.mark(80.0);
            EXPECT_EQ(out.liquidated, (Ids{1, 1}));
            EXPECT_EQ(sorted(out.adlClosedOut), (Ids{2, 3}));
            expectAmounts(venue.engine.deficitsPaidByAdl(), {15.0, 15.0});
          });
}

TEST(LiquidationDeficits, ALegThatClosedAtAProfitOwesNothing)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            // -110 and +10 on a balance of 10.
            venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
            venue.hold(2, -10.0, 100.0, 1000.0, A);
            venue.hold(3, -10.0, 120.0, 10.0, B);
            const auto out = venue.mark({{A, 89.0}, {B, 101.0}});
            EXPECT_EQ(out.liquidated, (Ids{1, 1}));
            EXPECT_EQ(out.adlClosedOut, Ids{2});
            expectAmounts(venue.engine.deficitsPaidByAdl(), {90.0});
            EXPECT_EQ(venue.held(3, B), -10.0);
          });
}

TEST(LiquidationDeficits, TheOtherContractIsClosedAtItsOwnMark)
{
  // B was marked earlier; the mark of A brings the account down.
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.cross(1, 20.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
            venue.hold(2, -10.0, 100.0, 1000.0, A);
            venue.hold(3, -10.0, 100.0, 1000.0, B);
            EXPECT_EQ(venue.mark(99.0, B).liquidated, Ids{});
            const auto out = venue.mark(96.0, A);
            EXPECT_EQ(out.liquidated, (Ids{1, 1}));
            // 30 of deficit for losses of 40 and 10.
            expectAmounts(venue.engine.deficitsPaidByAdl(), {24.0, 6.0});
            EXPECT_EQ(sorted(out.adlClosedOut), (Ids{2, 3}));
            if (venue.home != Home::Standalone)
            {
              EXPECT_NEAR(venue.account(2).equity().toDouble(), 1040.0 - 24.0, 1e-6);
              EXPECT_NEAR(venue.account(3).equity().toDouble(), 1010.0 - 6.0, 1e-6);
            }
          });
}

TEST(LiquidationDeficits, AContractWithoutAMarkIsClosedAtItsEntryPrice)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "" : "mirrored");
    Venue venue(side, Home::Cross);
    venue.engine.setInsuranceFundCapital(1000.0);
    // B trades around 5 and nobody has marked it yet.
    venue.cross(1, 20.0, {{A, 10.0, 100.0}});
    venue.accounts.front().openPosition(B, venue.sign() * 10.0, 5.0);
    const auto out = venue.mark(97.0, A);
    EXPECT_EQ(out.liquidated, (Ids{1, 1}));
    EXPECT_NEAR(out.insuranceFundDelta, -10.0, 1e-6);
    EXPECT_EQ(venue.accounts.front().equity(), Volume{});
    EXPECT_EQ(venue.accounts.front().positionCount(), 0u);
  }
}

TEST(LiquidationDeficits, TheLastLegOwesWhenNoneLost)
{
  for (const auto& [last, first] : {std::pair{A, B}, std::pair{B, A}})
  {
    SCOPED_TRACE("last " + std::to_string(last));
    inHomes(kHomes,
            [last, first](Venue& venue)
            {
              venue.engine.addTier(0.0, 0.005);
              venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
              venue.hold(2, -10.0, 120.0, 1000.0, last);
              venue.hold(3, -10.0, 100.0, 1000.0, first);
              // One leg is closed at a loss of 101 and the account is healthy
              // again.
              EXPECT_EQ(venue.mark({{last, 110.0}, {first, 89.9}}).adlClosedOut, Ids{});
              // The other brings 50 and leaves the balance at -41.
              const auto out = venue.mark(105.0, last);
              EXPECT_EQ(out.liquidated, Ids{1});
              EXPECT_EQ(out.adlClosedOut, Ids{2});
              expectAmounts(venue.engine.deficitsPaidByAdl(), {41.0});
              EXPECT_EQ(venue.held(3, first), -10.0);
            });
  }
}

TEST(LiquidationDeficits, TheLastOfSeveralWinningLegsOwes)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            // The legs bring 1, 2 and 3 to a balance of -100 and are closed in
            // that order.
            venue.cross(1, -100.0, {{A, 1.0, 99.0}, {B, 1.0, 98.0}, {A, 1.0, 97.0}});
            venue.hold(2, -1.0, 195.0, 1000.0, A);
            venue.hold(3, -1.0, 195.0, 1000.0, B);
            const auto out = venue.mark({{A, 100.0}, {B, 100.0}});
            EXPECT_EQ(out.liquidated, (Ids{1, 1, 1}));
            EXPECT_EQ(out.adlClosedOut, Ids{2});
            expectAmounts(venue.engine.deficitsPaidByAdl(), {94.0});
            EXPECT_EQ(venue.held(3, B), -1.0);
          });
}

TEST(LiquidationDeficits, WhatTheOwnerLostClosingIsNoDeficit)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "" : "mirrored");
    Venue venue(side, Home::Cross);
    venue.engine.setInsuranceFundCapital(1000.0);
    Account& account = venue.cross(1, 5.0, {{A, 10.0, 100.0}});
    account.setMark(A, venue.price(90.0));
    account.closePosition(A);
    const auto out = venue.mark(90.0);
    EXPECT_EQ(out.liquidated, Ids{});
    EXPECT_EQ(out.insurancePaymentsCount, 0u);
    EXPECT_EQ(venue.engine.insuranceFundBalance(), 1000.0);
    EXPECT_EQ(account.equity(), Volume::fromDouble(-95.0));
  }
}

TEST(LiquidationDeficits, LossesPaidForOnceAreNotPaidForAgain)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            Account& account = venue.cross(1, 10.0, {{A, 10.0, 100.0}});
            venue.hold(2, -20.0, 100.0, 1000.0, A);
            venue.hold(3, -10.0, 100.0, 1000.0, A);
            venue.hold(4, -20.0, 100.0, 1000.0, B);
            EXPECT_EQ(venue.mark(90.0, A).adlClosedOut, Ids{2});

            // A new deposit and a new position, lost before the next mark.
            account.addEquity(5.0);
            account.openPosition(B, venue.sign() * 10.0, venue.price(100.0));
            const auto out = venue.mark(90.0, B);
            EXPECT_EQ(out.liquidated, Ids{1});
            EXPECT_EQ(out.adlClosedOut, Ids{4});
            expectAmounts(venue.engine.deficitsPaidByAdl(), {90.0, 95.0});
            EXPECT_EQ(venue.held(3, A), -10.0);
          });
}

TEST(LiquidationDeficits, LossesBeforeTheAccountWasHealthyDoNotCount)
{
  inHomes(kHomes,
          [](Venue& venue)
          {
            venue.engine.addTier(0.0, 0.0045);
            venue.cross(1, 100.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}, {C, 10.0, 100.0}});
            venue.hold(2, -10.0, 100.0, 1000.0, A);
            venue.hold(3, -10.0, 150.0, 1000.0, B);
            venue.hold(4, -20.0, 100.0, 1000.0, C);
            // Only A is closed, for a loss of 200.
            const auto first = venue.mark({{A, 80.0}, {B, 111.0}, {C, 100.0}});
            EXPECT_EQ(first.liquidated, Ids{1});
            EXPECT_EQ(first.adlClosedOut, Ids{});
            EXPECT_EQ(venue.account(1).equity(), Volume::fromDouble(-100.0));

            // C loses 50, B brings 90, 60 is short.
            const auto out = venue.mark({{A, 80.0}, {B, 109.0}, {C, 95.0}});
            EXPECT_EQ(out.liquidated, (Ids{1, 1}));
            EXPECT_EQ(out.adlClosedOut, Ids{4});
            expectAmounts(venue.engine.deficitsPaidByAdl(), {60.0});
            EXPECT_EQ(venue.held(2, A), -10.0);
            EXPECT_EQ(venue.held(3, B), -10.0);
          });
}

// Marks A at 97 and B at 95 every 10 ns until 200, with an executor that has a
// latency: the legs of an account are closed one after another.
struct SlowlyClosed
{
  Ids liquidated;
  Ids closedOut;

  SlowlyClosed(Venue& venue, const std::function<void()>& afterTheFirstLeg = {})
  {
    test_simulator::Simulator sim;
    venue.engine.setExecutor(&sim.exec);
    sim.exec.setSubmitAckLatency(50, 0);
    for (int64_t ns = 0; ns <= 200; ns += 10)
    {
      sim.at(ns);
      for (const auto& [sym, p] : Marks{{A, 97.0}, {B, 95.0}})
      {
        const std::pmr::vector<BookLevel> at{
            {Price::fromDouble(venue.price(p)), Quantity::fromDouble(50.0)}};
        const std::pmr::vector<BookLevel> away{
            {Price::fromDouble(venue.price(p + 1.0)), Quantity::fromDouble(50.0)}};
        venue.side == Side::BUY ? sim.exec.onBookUpdate(sym, at, away)
                                : sim.exec.onBookUpdate(sym, away, at);
      }
      const auto out = venue.mark({{A, 97.0}, {B, 95.0}});
      const bool isFirst = liquidated.empty() && !out.liquidated.empty();
      liquidated.insert(liquidated.end(), out.liquidated.begin(), out.liquidated.end());
      closedOut.insert(closedOut.end(), out.adlClosedOut.begin(), out.adlClosedOut.end());
      if (isFirst && afterTheFirstLeg)
      {
        afterTheFirstLeg();
      }
    }
    venue.engine.setExecutor(nullptr);
  }
};

TEST(LiquidationDeficits, LossesBookedAtDifferentMarksAreSharedAlike)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "" : "mirrored");
    Venue venue(side, Home::Cross);
    venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
    venue.hold(2, -10.0, 100.0, 1000.0, A);
    venue.hold(3, -10.0, 100.0, 1000.0, B);
    const SlowlyClosed run(venue);
    EXPECT_EQ(run.liquidated, (Ids{1, 1}));
    EXPECT_EQ(sorted(run.closedOut), (Ids{2, 3}));
    expectAmounts(venue.engine.deficitsPaidByAdl(), {26.25, 43.75});
    EXPECT_NEAR(venue.account(2).equity().toDouble(), 1003.75, 1e-6);
    EXPECT_NEAR(venue.account(3).equity().toDouble(), 1006.25, 1e-6);
    EXPECT_EQ(venue.account(1).equity(), Volume{});
    EXPECT_NEAR(venue.wealth(), 10.0 + 2000.0, 1e-6);
  }
}

TEST(LiquidationDeficits, AnAccountThatWasDetachedStartsAnew)
{
  for (const Side side : kBothSides)
  {
    SCOPED_TRACE(side == Side::BUY ? "" : "mirrored");
    Venue venue(side, Home::Cross);
    Account& account = venue.cross(1, 10.0, {{A, 10.0, 100.0}, {B, 10.0, 100.0}});
    venue.hold(2, -50.0, 100.0, 1000.0, A);
    venue.hold(3, -10.0, 100.0, 1000.0, B);
    // B goes first, for a loss of 50, and A loses 30.
    const SlowlyClosed run(venue,
                           [&]
                           {
                             EXPECT_EQ(venue.held(1, B), 0.0);
                             venue.engine.detachAccount(1);
                             venue.engine.attachAccount(&account);
                           });
    EXPECT_EQ(run.liquidated, (Ids{1, 1}));
    EXPECT_EQ(run.closedOut, Ids{2});
    expectAmounts(venue.engine.deficitsPaidByAdl(), {70.0});
    EXPECT_EQ(venue.held(3, B), -10.0);
  }
}

// Accounts of every kind on a price that jumps. A mark only moves money: what
// everybody has at the new price is the same before and after the engine ran,
// as long as somebody could pay. ADL takes nobody on the side that went
// bankrupt.
TEST(LiquidationDeficits, AMarkOnlyMovesMoney)
{
  size_t fromFund = 0;
  size_t fromWinners = 0;
  size_t unpaid = 0;
  for (unsigned seed = 1; seed <= 20; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    std::mt19937 rng(seed);
    // The standard distributions differ between libraries.
    const auto pick = [&](int from, int to)
    { return from + static_cast<int>(rng() % static_cast<unsigned>(to - from + 1)); };
    Venue isolated(Side::BUY, Home::Isolated);
    LiquidationEngine& engine = isolated.engine;
    engine.setInsuranceFundCapital(50.0 * pick(0, 4));
    engine.addTier(0.0, 0.005);
    std::map<uint64_t, double> opened;
    double middle = 100.0;
    uint64_t next = 1;
    isolated.marks[A] = middle;
    for (int i = 0; i < 300; ++i)
    {
      for (int n = pick(0, 3); n > 0; --n)
      {
        const double size = 0.5 * pick(1, 8);
        const double qty = pick(0, 1) == 0 ? size : -size;
        const double equity = 1.0 * pick(2, 60);
        opened[next] = qty;
        if (pick(0, 1) == 0)
        {
          isolated.hold(next++, qty, middle, equity);
        }
        else
        {
          isolated.cross(next++, equity, {{A, qty, middle}});
        }
      }
      middle = std::clamp(middle + 0.5 * pick(-12, 12), 50.0, 150.0);
      isolated.marks[A] = middle;
      const double before = isolated.wealth();
      const auto out = isolated.mark(middle);
      const double after = isolated.wealth();
      if (engine.insuranceFundBalance() > 0.0)
      {
        ASSERT_NEAR(after, before, 1e-5) << "mark " << i;
      }
      else
      {
        ASSERT_GE(after, before - 1e-5) << "mark " << i;
        unpaid += after > before + 1e-5;
      }
      std::set<bool> bankruptIsLong;
      for (const uint64_t id : out.liquidated)
      {
        bankruptIsLong.insert(opened.at(id) > 0.0);
      }
      for (const uint64_t id : out.adlClosedOut)
      {
        ASSERT_TRUE(bankruptIsLong.contains(opened.at(id) < 0.0)) << "account " << id;
      }
      fromFund += out.insurancePaymentsCount;
      fromWinners += out.adlCloseoutsCount;
    }
  }
  EXPECT_GT(fromFund, 20u);
  EXPECT_GT(fromWinners, 100u);
  EXPECT_LT(unpaid, fromWinners);
}
