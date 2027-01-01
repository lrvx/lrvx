/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The pre-trade gate against the state the snapshot reports.
//
// The two disagreed in four ways, and every one of them was silent: a
// single-strategy desk had every opening order refused while snapshot()
// showed a clean book; a normal flattening by one of two strategies armed the
// kill switch on the other; risk-reducing orders were refused by the state
// limits, which is exactly when you need them; and a drawdown cap without a
// capital base did nothing at all.

#include "lrvx/risk/portfolio_risk.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx::risk;

namespace
{

StrategyAccount gross(double value)
{
  StrategyAccount a;
  a.gross_exposure = value;
  return a;
}

StrategyAccount pnl(double realized)
{
  StrategyAccount a;
  a.realized_pnl = realized;
  return a;
}

void expectBreach(const std::optional<Breach>& breach, const std::string& rule, double value, double limit)
{
  ASSERT_TRUE(breach.has_value());
  EXPECT_EQ(breach->rule, rule);
  EXPECT_DOUBLE_EQ(breach->value, value);
  EXPECT_DOUBLE_EQ(breach->limit, limit);
}

}  // namespace

// A desk running one strategy holds 100% of its own book by definition. The
// gate refused every opening order it ever sent, at the concentration cap
// from the documented quick-start config, and the snapshot the operator was
// looking at reported no breach and no accounts.
TEST(PortfolioRiskGate, SingleStrategyIsNotConcentrationRisk)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.40;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  EXPECT_FALSE(agg.checkOrder("solo", 10'000.0, "buy").has_value());

  agg.update("solo", gross(5'000.0), field_mask::GROSS_EXPOSURE);
  EXPECT_FALSE(agg.checkOrder("solo", 10'000.0, "buy").has_value());

  const auto snap = agg.snapshot();
  EXPECT_FALSE(snap.kill_switch_active);
  EXPECT_TRUE(snap.active_breaches.empty());
}

// Two strategies, one of them holding no exposure. Counting registered rows
// rather than contributing ones made the other strategy "100% of gross" the
// moment it took its first position.
TEST(PortfolioRiskGate, IdleRowIsNotAContributor)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.40;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  StrategyAccount idle;
  idle.trade_count = 0;
  agg.update("beta", idle, field_mask::TRADE_COUNT);
  agg.update("alpha", gross(1'000.0), field_mask::GROSS_EXPOSURE);

  const auto snap = agg.snapshot();
  EXPECT_FALSE(snap.kill_switch_active);
  EXPECT_TRUE(snap.active_breaches.empty());
  EXPECT_FALSE(agg.checkOrder("alpha", 100.0, "buy").has_value());
}

// The scenario the audit called routine: a balanced pair where one side
// closes out and goes flat. Trading for the whole portfolio used to halt
// there, clearable only by hand and armed again on the next update.
TEST(PortfolioRiskGate, FlatteningOneOfTwoStrategiesDoesNotHaltThePortfolio)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.60;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  agg.update("a", gross(10'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("b", gross(10'000.0), field_mask::GROSS_EXPOSURE);
  ASSERT_FALSE(agg.snapshot().kill_switch_active);

  agg.update("b", gross(0.0), field_mask::GROSS_EXPOSURE);

  const auto snap = agg.snapshot();
  EXPECT_FALSE(snap.kill_switch_active);
  EXPECT_TRUE(snap.active_breaches.empty());
  EXPECT_FALSE(agg.checkOrder("a", 500.0, "buy").has_value());
}

// Concentration still fires when two strategies really are lopsided.
TEST(PortfolioRiskGate, ConcentrationStillFiresWithTwoContributors)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.60;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  agg.update("a", gross(8'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("b", gross(2'000.0), field_mask::GROSS_EXPOSURE);

  const auto snap = agg.snapshot();
  EXPECT_TRUE(snap.kill_switch_active);
  ASSERT_FALSE(snap.active_breaches.empty());
  EXPECT_EQ(snap.active_breaches.front().rule, "max_concentration_pct");
}

// The gate's comparison has to be the breach list's comparison. There used to
// be a window exactly one unit in the last place wide, at the limit, where
// orders were refused and the snapshot showed nothing to explain it.
TEST(PortfolioRiskGate, DailyLossBoundaryMatchesTheBreachList)
{
  RiskRules rules;
  rules.max_daily_loss = 10'000.0;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  agg.update("a", pnl(-10'000.0), field_mask::REALIZED_PNL);
  EXPECT_TRUE(agg.snapshot().active_breaches.empty());
  EXPECT_FALSE(agg.checkOrder("a", 100.0, "buy").has_value());

  agg.update("a", pnl(-10'000.01), field_mask::REALIZED_PNL);
  EXPECT_FALSE(agg.snapshot().active_breaches.empty());
  EXPECT_TRUE(agg.checkOrder("a", 100.0, "buy").has_value());
}

// The sign of the cap carries no meaning; the breach list has always read it
// as a magnitude. Read literally by the gate, a negative cap refused every
// order from a flat start and only released after 10,001 of profit, which is
// not reachable without trading.
TEST(PortfolioRiskGate, NegativeDailyLossCapIsAMagnitude)
{
  RiskRules rules;
  rules.max_daily_loss = -10'000.0;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  agg.update("a", pnl(0.0), field_mask::REALIZED_PNL);
  EXPECT_FALSE(agg.checkOrder("a", 100.0, "buy").has_value());

  agg.update("a", pnl(5'000.0), field_mask::REALIZED_PNL);
  EXPECT_FALSE(agg.checkOrder("a", 100.0, "buy").has_value());

  agg.update("a", pnl(-10'001.0), field_mask::REALIZED_PNL);
  EXPECT_TRUE(agg.checkOrder("a", 100.0, "buy").has_value());
}

// A reduce passes every state limit right up to the point where the kill
// switch takes over, which is exactly the stretch where a desk needs to be
// able to get out. Daily loss at the cap, gross a hair under it and
// concentration just inside its cap: a buy is refused, the matching reduce is
// not.
TEST(PortfolioRiskGate, ReduceOrdersPassTheStateLimits)
{
  RiskRules rules;
  rules.max_daily_loss = 10'000.0;
  rules.max_gross_exposure = 50'000.0;
  rules.max_concentration_pct = 0.99;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  StrategyAccount deep;
  deep.realized_pnl = -10'000.0;
  deep.gross_exposure = 49'000.0;
  agg.update("a", deep, field_mask::REALIZED_PNL | field_mask::GROSS_EXPOSURE);
  agg.update("b", gross(1'000.0), field_mask::GROSS_EXPOSURE);

  ASSERT_FALSE(agg.snapshot().kill_switch_active);
  EXPECT_TRUE(agg.checkOrder("a", 10'000.0, "buy").has_value());
  EXPECT_FALSE(agg.checkOrder("a", 10'000.0, "reduce").has_value());
}

// A caller who reports only gross exposure -- the shape of every example in
// the docs -- still gets its sells recognised as risk-reducing. Reading an
// unreported net as zero made every order look like it increased exposure.
TEST(PortfolioRiskGate, SellReducesWhenOnlyGrossIsReported)
{
  RiskRules rules;
  rules.max_gross_exposure = 50'000.0;
  PortfolioRiskAggregator agg(rules, 100'000.0);

  agg.update("a", gross(49'000.0), field_mask::GROSS_EXPOSURE);

  EXPECT_FALSE(agg.checkOrder("a", 10'000.0, "sell").has_value());
  EXPECT_TRUE(agg.checkOrder("a", 10'000.0, "buy").has_value());
}

// A drawdown cap needs something to measure against. With the default
// initial equity of zero the rule was dead: a 500,000 loss reported 0.0000
// and let every order through.
TEST(PortfolioRiskGate, DrawdownRuleRefusesToStartWithoutCapital)
{
  RiskRules rules;
  rules.max_drawdown_pct = 0.20;

  EXPECT_THROW(PortfolioRiskAggregator(rules, 0.0), std::invalid_argument);
  EXPECT_THROW(PortfolioRiskAggregator(rules, -1.0), std::invalid_argument);
  EXPECT_NO_THROW(PortfolioRiskAggregator(rules, 100'000.0));

  RiskRules noDrawdown;
  noDrawdown.max_gross_exposure = 1'000.0;
  EXPECT_NO_THROW(PortfolioRiskAggregator(noDrawdown, 0.0));
}

// Drawdown is a fraction and cannot exceed one. A small positive peak against
// a large loss used to print 500001.0 -- "50,000,100%" -- into the snapshot,
// into the breach text and into every report downstream.
TEST(PortfolioRiskGate, DrawdownIsClampedToOne)
{
  RiskRules rules;
  rules.max_drawdown_pct = 0.20;
  PortfolioRiskAggregator agg(rules, 1.0);

  agg.update("a", pnl(1'000.0), field_mask::REALIZED_PNL);
  agg.update("a", pnl(-500'000.0), field_mask::REALIZED_PNL);

  const auto snap = agg.snapshot();
  EXPECT_LE(snap.drawdown_pct, 1.0);
  EXPECT_GT(snap.drawdown_pct, 0.99);
}

// A NaN or infinite value from one strategy used to reach every portfolio
// total, and every comparison with NaN is false, so no limit fired for any
// strategy (#724). update() now refuses it before writing anything.
namespace
{

struct NumericField
{
  uint8_t bit;
  const char* name;
  double StrategyAccount::*member;
};

const NumericField kNumericFields[] = {
    {field_mask::REALIZED_PNL, "realized_pnl", &StrategyAccount::realized_pnl},
    {field_mask::UNREALIZED_PNL, "unrealized_pnl", &StrategyAccount::unrealized_pnl},
    {field_mask::FEES, "fees", &StrategyAccount::fees},
    {field_mask::GROSS_EXPOSURE, "gross_exposure", &StrategyAccount::gross_exposure},
    {field_mask::NET_EXPOSURE, "net_exposure", &StrategyAccount::net_exposure},
};

const double kNotFinite[] = {std::numeric_limits<double>::quiet_NaN(),
                             std::numeric_limits<double>::infinity(),
                             -std::numeric_limits<double>::infinity()};

}  // namespace

TEST(PortfolioRiskUpdate, RefusesANonFiniteValueAndKeepsTheLastGoodRow)
{
  for (const auto& field : kNumericFields)
  {
    for (const double bad : kNotFinite)
    {
      PortfolioRiskAggregator agg(RiskRules{}, 100'000.0);
      StrategyAccount good;
      good.*field.member = 250.0;
      agg.update("b", good, field.bit);

      StrategyAccount next;
      next.*field.member = bad;
      try
      {
        agg.update("b", next, field.bit);
        ADD_FAILURE() << field.name << " = " << bad << " was accepted";
      }
      catch (const std::invalid_argument& e)
      {
        const std::string what = e.what();
        EXPECT_NE(what.find(field.name), std::string::npos) << what;
        EXPECT_NE(what.find("\"b\""), std::string::npos) << what;
      }

      const auto snap = agg.snapshot();
      ASSERT_EQ(snap.accounts.size(), 1u) << field.name;
      EXPECT_EQ(snap.accounts.front().*field.member, 250.0) << field.name << " = " << bad;
    }
  }
}

TEST(PortfolioRiskUpdate, RefusedValueDoesNotCreateAStrategy)
{
  PortfolioRiskAggregator agg(RiskRules{}, 100'000.0);
  StrategyAccount bad;
  bad.unrealized_pnl = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW(agg.update("new", bad, field_mask::UNREALIZED_PNL), std::invalid_argument);
  EXPECT_TRUE(agg.snapshot().accounts.empty());
}

TEST(PortfolioRiskUpdate, FieldsOutsideTheMaskAreNotChecked)
{
  PortfolioRiskAggregator agg(RiskRules{}, 100'000.0);
  StrategyAccount a;
  a.realized_pnl = 10.0;
  a.unrealized_pnl = std::numeric_limits<double>::quiet_NaN();
  EXPECT_NO_THROW(agg.update("a", a, field_mask::REALIZED_PNL));
  EXPECT_EQ(agg.snapshot().total_daily_pnl, 10.0);
}

// The issue's case: A's loss has to trip the kill switch and keep an order
// out, whatever B reported after it.
TEST(PortfolioRiskUpdate, ALossStillTripsTheKillSwitchAfterARefusedUpdate)
{
  RiskRules rules;
  rules.max_daily_loss = 100.0;
  rules.max_drawdown_pct = 0.1;
  rules.max_gross_exposure = 1'000.0;
  PortfolioRiskAggregator agg(rules, 10'000.0);

  StrategyAccount a;
  a.unrealized_pnl = -9'000.0;
  a.gross_exposure = 5'000.0;
  agg.update("a", a, field_mask::UNREALIZED_PNL | field_mask::GROSS_EXPOSURE);

  StrategyAccount b;
  b.unrealized_pnl = std::numeric_limits<double>::quiet_NaN();
  b.gross_exposure = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW(agg.update("b", b, field_mask::UNREALIZED_PNL | field_mask::GROSS_EXPOSURE),
               std::invalid_argument);

  EXPECT_TRUE(agg.snapshot().kill_switch_active);
  EXPECT_TRUE(agg.checkOrder("b", 1'000'000.0, "buy").has_value());
}

// Fees are what was paid, so they take away from the PnL.
namespace
{

StrategyAccount paid(double fees, double realized = 0.0)
{
  StrategyAccount a = pnl(realized);
  a.fees = fees;
  return a;
}

constexpr uint8_t kPnlAndFees = field_mask::REALIZED_PNL | field_mask::FEES;

RiskRules lossCap(double cap)
{
  RiskRules rules;
  rules.max_daily_loss = cap;
  return rules;
}

RiskRules drawdownCap(double cap)
{
  RiskRules rules;
  rules.max_drawdown_pct = cap;
  return rules;
}

void expectSameState(const PortfolioSnapshot& now, const PortfolioSnapshot& before)
{
  EXPECT_EQ(now.total_daily_pnl, before.total_daily_pnl);
  EXPECT_EQ(now.current_equity, before.current_equity);
  EXPECT_EQ(now.peak_equity, before.peak_equity);
  EXPECT_EQ(now.drawdown_pct, before.drawdown_pct);
  EXPECT_EQ(now.kill_switch_active, before.kill_switch_active);
  EXPECT_EQ(now.active_breaches.size(), before.active_breaches.size());
  ASSERT_EQ(now.accounts.size(), before.accounts.size());
  for (std::size_t i = 0; i < now.accounts.size(); ++i)
  {
    const auto& row = now.accounts[i];
    const auto& old = before.accounts[i];
    EXPECT_EQ(row.name, old.name);
    EXPECT_EQ(row.trade_count, old.trade_count);
    for (const auto& field : kNumericFields)
    {
      EXPECT_EQ(row.*field.member, old.*field.member) << field.name;
    }
  }
}

// What a refused update says.
std::string refusal(PortfolioRiskAggregator& agg, const std::string& name, const StrategyAccount& fields,
                    uint8_t mask)
{
  try
  {
    agg.update(name, fields, mask);
  }
  catch (const std::invalid_argument& e)
  {
    return e.what();
  }
  ADD_FAILURE() << "accepted";
  return {};
}

}  // namespace

TEST(PortfolioRiskFees, TheDailyPnlIsWhatIsLeftAfterThem)
{
  const struct
  {
    double realized;
    double unrealized;
    double fees;
    double daily;
  } table[] = {
      {0.0, 0.0, 0.0, 0.0},
      {100.0, 0.0, 0.0, 100.0},
      {0.0, -40.0, 0.0, -40.0},
      {0.0, 0.0, 2.5, -2.5},
      {100.0, -40.0, 2.5, 57.5},
      {2.5, 0.0, 2.5, 0.0},
      {-250.0, -150.0, 150.0, -550.0},
  };
  for (const auto& row : table)
  {
    SCOPED_TRACE(std::to_string(row.realized) + ", " + std::to_string(row.unrealized) + ", fees " +
                 std::to_string(row.fees));
    StrategyAccount a = paid(row.fees, row.realized);
    a.unrealized_pnl = row.unrealized;
    EXPECT_EQ(a.dailyPnl(), row.daily);

    PortfolioRiskAggregator agg({}, 10'000.0);
    agg.update("a", a, field_mask::ALL);
    const auto snap = agg.snapshot();
    ASSERT_EQ(snap.accounts.size(), 1u);
    EXPECT_EQ(snap.accounts.front().fees, row.fees);
    EXPECT_EQ(snap.accounts.front().dailyPnl(), row.daily);
    EXPECT_EQ(snap.total_fees, row.fees);
    EXPECT_EQ(snap.total_daily_pnl, row.daily);
    EXPECT_EQ(snap.current_equity, 10'000.0 + row.daily);
  }
}

TEST(PortfolioRiskFees, OfAllStrategiesAreAddedUp)
{
  PortfolioRiskAggregator agg({}, 10'000.0);
  agg.update("a", paid(1.5, 100.0), kPnlAndFees);
  agg.update("b", paid(4.0, -20.0), kPnlAndFees);
  agg.update("c", pnl(10.0), field_mask::REALIZED_PNL);

  auto snap = agg.snapshot();
  EXPECT_EQ(snap.total_fees, 5.5);
  EXPECT_EQ(snap.total_daily_pnl, 84.5);
  EXPECT_EQ(snap.current_equity, 10'084.5);

  // The fees of the day so far, not one more fee.
  agg.update("a", paid(2.5), field_mask::FEES);
  snap = agg.snapshot();
  EXPECT_EQ(snap.total_fees, 6.5);
  EXPECT_EQ(snap.total_daily_pnl, 83.5);

  agg.remove("b");
  snap = agg.snapshot();
  EXPECT_EQ(snap.total_fees, 2.5);
  EXPECT_EQ(snap.total_daily_pnl, 107.5);
}

TEST(PortfolioRiskFees, NeverRaiseThePeakAndCountAsDrawdown)
{
  PortfolioRiskAggregator agg({}, 10'000.0);
  agg.update("a", paid(500.0), field_mask::FEES);
  auto snap = agg.snapshot();
  EXPECT_EQ(snap.peak_equity, 10'000.0);
  EXPECT_EQ(snap.current_equity, 9'500.0);
  EXPECT_DOUBLE_EQ(snap.drawdown_pct, 0.05);

  // The peak is reached by what is left of a profit of 3000.
  agg.update("a", pnl(3'000.0), field_mask::REALIZED_PNL);
  snap = agg.snapshot();
  EXPECT_EQ(snap.peak_equity, 12'500.0);
  EXPECT_EQ(snap.drawdown_pct, 0.0);

  agg.update("a", paid(1'750.0), field_mask::FEES);
  snap = agg.snapshot();
  EXPECT_EQ(snap.peak_equity, 12'500.0);
  EXPECT_EQ(snap.current_equity, 11'250.0);
  EXPECT_DOUBLE_EQ(snap.drawdown_pct, 0.10);
}

TEST(PortfolioRiskFees, CountTowardsTheDailyLossLimit)
{
  PortfolioRiskAggregator agg(lossCap(550.0), 10'000.0);
  agg.update("a", pnl(-400.0), field_mask::REALIZED_PNL);
  agg.update("b", paid(150.0), field_mask::FEES);
  EXPECT_TRUE(agg.snapshot().active_breaches.empty());
  EXPECT_FALSE(agg.snapshot().kill_switch_active);
  EXPECT_FALSE(agg.checkOrder("a", 100.0, "buy").has_value());

  agg.update("b", paid(150.25), field_mask::FEES);
  const auto snap = agg.snapshot();
  EXPECT_TRUE(snap.kill_switch_active);
  ASSERT_EQ(snap.active_breaches.size(), 1u);
  expectBreach(snap.active_breaches.front(), "max_daily_loss", -550.25, -550.0);
  expectBreach(agg.checkOrder("a", 100.0, "buy"), "kill_switch_active", 1.0, 0.0);

  agg.resetKillSwitch();
  expectBreach(agg.checkOrder("a", 100.0, "buy"), "max_daily_loss", -550.25, -550.0);
}

TEST(PortfolioRiskFees, AboveTheProfitAreALoss)
{
  PortfolioRiskAggregator agg(lossCap(40.0), 10'000.0);
  agg.update("a", paid(140.0, 100.0), kPnlAndFees);
  EXPECT_FALSE(agg.snapshot().kill_switch_active);
  agg.update("a", paid(140.5), field_mask::FEES);
  EXPECT_TRUE(agg.snapshot().kill_switch_active);
}

TEST(PortfolioRiskFees, CountTowardsTheDrawdownLimit)
{
  PortfolioRiskAggregator agg(drawdownCap(0.125), 10'000.0);
  agg.update("a", paid(250.0, -1'000.0), kPnlAndFees);
  EXPECT_EQ(agg.snapshot().drawdown_pct, 0.125);
  EXPECT_FALSE(agg.snapshot().kill_switch_active);
  EXPECT_FALSE(agg.checkOrder("a", 100.0, "buy").has_value());

  agg.update("a", paid(260.0), field_mask::FEES);
  const auto snap = agg.snapshot();
  EXPECT_TRUE(snap.kill_switch_active);
  ASSERT_EQ(snap.active_breaches.size(), 1u);
  expectBreach(snap.active_breaches.front(), "max_drawdown_pct", 0.126, 0.125);

  agg.resetKillSwitch();
  expectBreach(agg.checkOrder("a", 100.0, "buy"), "max_drawdown_pct", 0.126, 0.125);
}

TEST(PortfolioRiskFees, ANegativeValueIsRefusedAndTheMessageSaysWhatToDo)
{
  PortfolioRiskAggregator agg({}, 10'000.0);
  const std::string what = refusal(agg, "maker", paid(-2.5), field_mask::FEES);
  for (const char* part : {"fees for strategy", "\"maker\"", "-2.5", "paid", "rebate", "realized_pnl"})
  {
    EXPECT_NE(what.find(part), std::string::npos) << part << " in: " << what;
  }
}

TEST(PortfolioRiskFees, EveryValueBelowZeroIsRefused)
{
  for (const double bad : {-1e300, -100.0, -0.01, -std::numeric_limits<double>::min(),
                           -std::numeric_limits<double>::denorm_min()})
  {
    for (const uint8_t mask : {field_mask::FEES, field_mask::ALL})
    {
      SCOPED_TRACE(bad);
      PortfolioRiskAggregator agg({}, 10'000.0);
      EXPECT_NE(refusal(agg, "maker", paid(bad), mask).find("rebate"), std::string::npos);
      EXPECT_TRUE(agg.snapshot().accounts.empty());
    }
  }
}

TEST(PortfolioRiskFees, ARefusedValueChangesNothing)
{
  RiskRules rules = lossCap(1'000.0);
  rules.max_drawdown_pct = 0.5;
  rules.max_gross_exposure = 10'000.0;
  PortfolioRiskAggregator agg(rules, 10'000.0);
  StrategyAccount good = paid(10.0, 200.0);
  good.unrealized_pnl = 20.0;
  good.gross_exposure = 9'000.0;
  good.trade_count = 3;
  agg.update("a", good, field_mask::ALL & ~field_mask::NET_EXPOSURE);
  agg.update("a", pnl(100.0), field_mask::REALIZED_PNL);
  const auto before = agg.snapshot();
  ASSERT_FALSE(before.kill_switch_active);

  // One would trip the kill switch, the other raise the peak.
  for (const double realized : {-5'000.0, 5'000.0})
  {
    StrategyAccount bad = paid(-2.5, realized);
    bad.unrealized_pnl = realized;
    bad.gross_exposure = 50'000.0;
    bad.net_exposure = -9'000.0;
    bad.trade_count = 99;
    for (const char* name : {"a", "new"})
    {
      SCOPED_TRACE(std::string(name) + ", " + std::to_string(realized));
      refusal(agg, name, bad, field_mask::ALL);
      expectSameState(agg.snapshot(), before);
    }
  }
  // Still read as long 9000: no net has been taken from the refused calls.
  EXPECT_FALSE(agg.checkOrder("a", 9'000.0, "sell").has_value());
}

TEST(PortfolioRiskFees, ARefusedValueDoesNotArmTheKillSwitchAgain)
{
  PortfolioRiskAggregator agg(lossCap(100.0), 10'000.0);
  agg.update("a", pnl(-200.0), field_mask::REALIZED_PNL);
  agg.resetKillSwitch();
  refusal(agg, "a", paid(-2.5), field_mask::FEES);
  EXPECT_FALSE(agg.snapshot().kill_switch_active);
  agg.update("a", paid(2.5), field_mask::FEES);
  EXPECT_TRUE(agg.snapshot().kill_switch_active);
}

TEST(PortfolioRiskFees, ANegativeValueOutsideTheMaskIsNotRead)
{
  PortfolioRiskAggregator agg({}, 10'000.0);
  agg.update("a", paid(10.0), field_mask::FEES);
  EXPECT_NO_THROW(agg.update("a", paid(-2.5, 100.0), field_mask::ALL & ~field_mask::FEES));
  const auto snap = agg.snapshot();
  EXPECT_EQ(snap.total_fees, 10.0);
  EXPECT_EQ(snap.total_daily_pnl, 90.0);
}

TEST(PortfolioRiskFees, MinusZeroIsZero)
{
  PortfolioRiskAggregator agg({}, 10'000.0);
  agg.update("a", paid(5.0, 100.0), kPnlAndFees);
  EXPECT_NO_THROW(agg.update("a", paid(-0.0), field_mask::FEES));
  EXPECT_EQ(agg.snapshot().total_fees, 0.0);
  EXPECT_EQ(agg.snapshot().total_daily_pnl, 100.0);
}

TEST(PortfolioRiskFees, AValueThatIsNotFiniteIsCalledThat)
{
  for (const double bad : kNotFinite)
  {
    SCOPED_TRACE(bad);
    PortfolioRiskAggregator agg({}, 10'000.0);
    EXPECT_EQ(refusal(agg, "a", paid(bad), field_mask::FEES),
              "portfolio risk: fees for strategy \"a\" is " + std::to_string(bad) +
                  ", not a finite number");
  }
}

// The side is a closed input set. Treat every spelling of the three valid
// values identically, and never turn an unknown side into a buy.
TEST(PortfolioRiskGate, CheckOrderValidatesSideCaseInsensitively)
{
  RiskRules rules;
  rules.max_gross_exposure = 1'000.0;
  PortfolioRiskAggregator agg(rules, 10'000.0);

  StrategyAccount shortAccount = gross(1'000.0);
  shortAccount.net_exposure = -1'000.0;
  agg.update("short", shortAccount,
             field_mask::GROSS_EXPOSURE | field_mask::NET_EXPOSURE);

  const auto sell = agg.checkOrder("short", 500.0, "SeLl");
  ASSERT_TRUE(sell.has_value());
  EXPECT_EQ(sell->rule, "max_gross_exposure");

  EXPECT_FALSE(agg.checkOrder("short", 500.0, "BuY").has_value());
  EXPECT_FALSE(agg.checkOrder("short", 500.0, "ReDuCe").has_value());

  for (const std::string side : {"short", "", "purchase"})
  {
    const auto invalid = agg.checkOrder("short", 1.0, side);
    ASSERT_TRUE(invalid.has_value());
    EXPECT_EQ(invalid->rule, "invalid_order");
    EXPECT_NE(invalid->detail.find(side), std::string::npos);
  }
}

TEST(PortfolioRiskGate, CheckOrderRejectsNonFiniteNotional)
{
  PortfolioRiskAggregator agg({}, 10'000.0);
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();

  for (const double notional : {nan, inf, -inf})
  {
    const auto invalid = agg.checkOrder("strategy", notional, "buy");
    ASSERT_TRUE(invalid.has_value());
    EXPECT_EQ(invalid->rule, "invalid_order");
    EXPECT_NE(invalid->detail.find("notional"), std::string::npos);
  }
}

// A strategy that reports only its gross exposure is read as long of that size.
// A sell of N against a gross of G leaves |G - N|, so it reduces risk below 2G
// and adds N - 2G from there on.
namespace
{

StrategyAccount grossAndNet(double grossValue, double net)
{
  StrategyAccount a;
  a.gross_exposure = grossValue;
  a.net_exposure = net;
  return a;
}

RiskRules grossCap(double cap)
{
  RiskRules rules;
  rules.max_gross_exposure = cap;
  return rules;
}

}  // namespace

TEST(PortfolioRiskSellAgainstGross, PassesTheGrossCapUpToWhatItLeaves)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(9'000.0), field_mask::GROSS_EXPOSURE);

  // Closing in parts, closing whole, a smaller short, the same size short, a
  // larger short below the cap and one exactly at it.
  for (const double notional : {1.0, 4'500.0, 9'000.0, 12'000.0, 17'999.0, 18'000.0, 18'500.0, 19'000.0})
  {
    EXPECT_FALSE(agg.checkOrder("s", notional, "sell").has_value()) << notional;
  }
}

TEST(PortfolioRiskSellAgainstGross, IsRefusedOnceTheShortItLeavesIsOverTheGrossCap)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(9'000.0), field_mask::GROSS_EXPOSURE);

  expectBreach(agg.checkOrder("s", 19'001.0, "sell"), "max_gross_exposure", 10'001.0, 10'000.0);
  expectBreach(agg.checkOrder("s", 19'500.0, "sell"), "max_gross_exposure", 10'500.0, 10'000.0);
  expectBreach(agg.checkOrder("s", 5'000'000.0, "sell"), "max_gross_exposure", 4'991'000.0, 10'000.0);
  expectBreach(agg.checkOrder("s", 19'500.0, "SeLl"), "max_gross_exposure", 10'500.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, SmallPositionMayTurnIntoALargerShortUnderTheCap)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(3'000.0), field_mask::GROSS_EXPOSURE);

  EXPECT_FALSE(agg.checkOrder("s", 6'000.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 8'000.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 13'000.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 13'001.0, "sell"), "max_gross_exposure", 10'001.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, OtherStrategiesCountTowardsTheGrossCap)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(3'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("other", gross(4'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("third", gross(1'500.0), field_mask::GROSS_EXPOSURE);

  // 8500 used: 1500 are left for what the sell adds beyond 6000.
  EXPECT_FALSE(agg.checkOrder("s", 5'999.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 7'500.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 7'600.0, "sell"), "max_gross_exposure", 10'100.0, 10'000.0);

  // The position of the strategy itself decides, not the total.
  EXPECT_FALSE(agg.checkOrder("third", 4'500.0, "sell").has_value());
  expectBreach(agg.checkOrder("third", 5'000.0, "sell"), "max_gross_exposure", 10'500.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, ANetReportedByAnotherStrategyDoesNotMatter)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(3'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("other", grossAndNet(4'000.0, -4'000.0), field_mask::GROSS_EXPOSURE | field_mask::NET_EXPOSURE);

  EXPECT_FALSE(agg.checkOrder("s", 9'000.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 9'500.0, "sell"), "max_gross_exposure", 10'500.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, ConcentrationIsTheShareTheSellLeaves)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.60;
  PortfolioRiskAggregator agg(rules);
  agg.update("s", gross(3'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("other", gross(4'000.0), field_mask::GROSS_EXPOSURE);
  ASSERT_FALSE(agg.snapshot().kill_switch_active);

  // A short of 6000 next to the other 4000 is exactly the cap.
  EXPECT_FALSE(agg.checkOrder("s", 5'999.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 6'000.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 9'000.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 12'000.0, "sell"), "max_concentration_pct", 9'000.0 / 13'000.0, 0.60);
}

TEST(PortfolioRiskSellAgainstGross, ConcentrationNeedsASecondStrategyWithExposure)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.40;
  PortfolioRiskAggregator agg(rules);
  agg.update("s", gross(3'000.0), field_mask::GROSS_EXPOSURE);
  EXPECT_FALSE(agg.checkOrder("s", 50'000.0, "sell").has_value());

  agg.update("flat", gross(0.0), field_mask::GROSS_EXPOSURE);
  EXPECT_FALSE(agg.checkOrder("s", 50'000.0, "sell").has_value());
}

TEST(PortfolioRiskSellAgainstGross, TheGrossCapAnswersBeforeConcentration)
{
  RiskRules rules = grossCap(10'000.0);
  rules.max_concentration_pct = 0.55;
  PortfolioRiskAggregator agg(rules);
  agg.update("s", gross(3'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("other", gross(3'500.0), field_mask::GROSS_EXPOSURE);
  ASSERT_FALSE(agg.snapshot().kill_switch_active);

  expectBreach(agg.checkOrder("s", 9'000.0, "sell"), "max_concentration_pct", 6'000.0 / 9'500.0, 0.55);
  expectBreach(agg.checkOrder("s", 10'000.0, "sell"), "max_gross_exposure", 10'500.0, 10'000.0);
}

// The kill switch was reset by hand and the loss is still there: only orders
// that reduce risk go through.
TEST(PortfolioRiskSellAgainstGross, ABrokenDailyLossStopsASellFromTwiceThePosition)
{
  RiskRules rules;
  rules.max_daily_loss = 1'000.0;
  PortfolioRiskAggregator agg(rules, 100'000.0);
  StrategyAccount losing = gross(9'000.0);
  losing.realized_pnl = -1'500.0;
  agg.update("s", losing, field_mask::REALIZED_PNL | field_mask::GROSS_EXPOSURE);
  agg.resetKillSwitch();
  ASSERT_FALSE(agg.snapshot().kill_switch_active);

  for (const double notional : {1'000.0, 9'000.0, 17'999.0, 17'999.99})
  {
    EXPECT_FALSE(agg.checkOrder("s", notional, "sell").has_value()) << notional;
  }
  for (const double notional : {18'000.0, 18'000.01, 50'000.0})
  {
    SCOPED_TRACE(notional);
    expectBreach(agg.checkOrder("s", notional, "sell"), "max_daily_loss", -1'500.0, -1'000.0);
  }
  for (const char* side : {"buy", "sell"})
  {
    SCOPED_TRACE(side);
    expectBreach(agg.checkOrder("s", 0.0, side), "max_daily_loss", -1'500.0, -1'000.0);
  }
}

TEST(PortfolioRiskSellAgainstGross, ABrokenDrawdownStopsASellFromTwiceThePosition)
{
  RiskRules rules;
  rules.max_drawdown_pct = 0.10;
  PortfolioRiskAggregator agg(rules, 100'000.0);
  StrategyAccount losing = gross(9'000.0);
  losing.realized_pnl = -25'000.0;
  agg.update("s", losing, field_mask::REALIZED_PNL | field_mask::GROSS_EXPOSURE);
  agg.resetKillSwitch();
  ASSERT_FALSE(agg.snapshot().kill_switch_active);

  EXPECT_FALSE(agg.checkOrder("s", 9'000.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 17'999.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 18'000.0, "sell"), "max_drawdown_pct", 0.25, 0.10);
  expectBreach(agg.checkOrder("s", 50'000.0, "sell"), "max_drawdown_pct", 0.25, 0.10);
}

// At exactly twice the position the exposure stays the same, and a cap that is
// already exceeded refuses that too.
TEST(PortfolioRiskSellAgainstGross, AnExceededGrossCapStopsASellFromTwiceThePosition)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(9'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("other", gross(3'000.0), field_mask::GROSS_EXPOSURE);
  agg.resetKillSwitch();

  EXPECT_FALSE(agg.checkOrder("s", 9'000.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 17'999.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 18'000.0, "sell"), "max_gross_exposure", 12'000.0, 10'000.0);
  expectBreach(agg.checkOrder("s", 18'500.0, "sell"), "max_gross_exposure", 12'500.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, AnExceededConcentrationStopsASellFromTwiceThePosition)
{
  RiskRules rules;
  rules.max_concentration_pct = 0.60;
  PortfolioRiskAggregator agg(rules);
  agg.update("s", gross(8'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("other", gross(2'000.0), field_mask::GROSS_EXPOSURE);
  agg.resetKillSwitch();

  EXPECT_FALSE(agg.checkOrder("s", 8'000.0, "sell").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 15'999.0, "sell").has_value());
  expectBreach(agg.checkOrder("s", 16'000.0, "sell"), "max_concentration_pct", 0.80, 0.60);
}

TEST(PortfolioRiskSellAgainstGross, ANegativeNotionalIsReadByItsAbsoluteValue)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(9'000.0), field_mask::GROSS_EXPOSURE);

  for (const double notional : {-9'000.0, -17'999.0, -18'000.0, -19'000.0})
  {
    EXPECT_FALSE(agg.checkOrder("s", notional, "sell").has_value()) << notional;
  }
  expectBreach(agg.checkOrder("s", -19'500.0, "sell"), "max_gross_exposure", 10'500.0, 10'000.0);
  expectBreach(agg.checkOrder("s", -2'000.0, "buy"), "max_gross_exposure", 11'000.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, ReduceAndBuyDoNotDependOnTheSizeOfThePosition)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(9'000.0), field_mask::GROSS_EXPOSURE);

  EXPECT_FALSE(agg.checkOrder("s", 18'000.0, "reduce").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 5'000'000.0, "reduce").has_value());
  EXPECT_FALSE(agg.checkOrder("s", 1'000.0, "buy").has_value());
  expectBreach(agg.checkOrder("s", 1'001.0, "buy"), "max_gross_exposure", 10'001.0, 10'000.0);
  expectBreach(agg.checkOrder("s", 18'000.0, "buy"), "max_gross_exposure", 27'000.0, 10'000.0);
}

TEST(PortfolioRiskSellAgainstGross, WithoutAPositionTheWholeSellIsAdded)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("other", gross(1'000.0), field_mask::GROSS_EXPOSURE);
  agg.update("flat", gross(0.0), field_mask::GROSS_EXPOSURE);
  agg.update("closed", gross(5'000.0), field_mask::GROSS_EXPOSURE);
  agg.remove("closed");

  for (const std::string name : {"unknown", "flat", "closed"})
  {
    SCOPED_TRACE(name);
    EXPECT_FALSE(agg.checkOrder(name, 9'000.0, "sell").has_value());
    expectBreach(agg.checkOrder(name, 9'500.0, "sell"), "max_gross_exposure", 10'500.0, 10'000.0);
  }
}

TEST(PortfolioRiskSellAgainstGross, TheKillSwitchRefusesEverySize)
{
  PortfolioRiskAggregator agg(grossCap(10'000.0));
  agg.update("s", gross(11'000.0), field_mask::GROSS_EXPOSURE);
  ASSERT_TRUE(agg.snapshot().kill_switch_active);

  for (const std::string side : {"sell", "buy", "reduce"})
  {
    for (const double notional : {1'000.0, 11'000.0, 22'000.0, 50'000.0})
    {
      const auto breach = agg.checkOrder("s", notional, side);
      ASSERT_TRUE(breach.has_value()) << side << " " << notional;
      EXPECT_EQ(breach->rule, "kill_switch_active") << side << " " << notional;
    }
  }
}

// With a reported net the whole order is added when it does not bring the net
// closer to zero. 0 stands for an allowed order, a value below 1 for the share
// of the concentration rule, any other for the total of the gross rule.
TEST(PortfolioRiskSellAgainstGross, AReportedNetIsReadInsteadOfTheGross)
{
  const std::array<double, 6> notionals{1'000.0, 4'000.0, 7'999.0, 8'000.0, 8'500.0, 5'000'000.0};
  const double fiveOfSix = 5'000.0 / 6'000.0;
  const double eightOfNine = 8'000.0 / 9'000.0;
  const struct
  {
    double net;
    const char* side;
    std::array<double, 6> values;
  } table[] = {
      {4'000.0, "sell", {0.0, 0.0, 0.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {4'000.0, "buy", {fiveOfSix, eightOfNine, 12'999.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {-4'000.0, "sell", {fiveOfSix, eightOfNine, 12'999.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {-4'000.0, "buy", {0.0, 0.0, 0.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {0.0, "sell", {fiveOfSix, eightOfNine, 12'999.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {0.0, "buy", {fiveOfSix, eightOfNine, 12'999.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {1'000.0, "sell", {0.0, eightOfNine, 12'999.0, 13'000.0, 13'500.0, 5'005'000.0}},
      {1'000.0, "buy", {fiveOfSix, eightOfNine, 12'999.0, 13'000.0, 13'500.0, 5'005'000.0}},
  };

  RiskRules rules = grossCap(10'000.0);
  rules.max_concentration_pct = 0.80;
  for (const auto& row : table)
  {
    // The net reported once is remembered when later updates bring only gross.
    PortfolioRiskAggregator agg(rules);
    agg.update("s", grossAndNet(2'000.0, row.net), field_mask::GROSS_EXPOSURE | field_mask::NET_EXPOSURE);
    agg.update("other", gross(1'000.0), field_mask::GROSS_EXPOSURE);
    agg.update("s", gross(4'000.0), field_mask::GROSS_EXPOSURE);
    ASSERT_FALSE(agg.snapshot().kill_switch_active);

    for (std::size_t i = 0; i < notionals.size(); ++i)
    {
      SCOPED_TRACE("net " + std::to_string(row.net) + ", " + row.side + " " + std::to_string(notionals[i]));
      const auto breach = agg.checkOrder("s", notionals[i], row.side);
      if (row.values[i] == 0.0)
      {
        EXPECT_FALSE(breach.has_value());
        continue;
      }
      const bool share = row.values[i] < 1.0;
      expectBreach(breach, share ? "max_concentration_pct" : "max_gross_exposure", row.values[i],
                   share ? 0.80 : 10'000.0);
    }
  }
}

// Every comparison with NaN is false, so a rule set to NaN would never fire.
namespace
{

struct NamedRule
{
  const char* name;
  std::optional<double> RiskRules::*member;
};

const NamedRule kDrawdown{"max_drawdown_pct", &RiskRules::max_drawdown_pct};
const NamedRule kDailyLoss{"max_daily_loss", &RiskRules::max_daily_loss};
const NamedRule kGrossExposure{"max_gross_exposure", &RiskRules::max_gross_exposure};
const NamedRule kConcentration{"max_concentration_pct", &RiskRules::max_concentration_pct};

const NamedRule kRules[] = {kDrawdown, kDailyLoss, kGrossExposure, kConcentration};
const NamedRule kShares[] = {kDrawdown, kConcentration};
const NamedRule kMoney[] = {kDailyLoss, kGrossExposure};

RiskRules oneRule(const NamedRule& rule, std::optional<double> value)
{
  RiskRules rules;
  rules.*rule.member = value;
  return rules;
}

// What the constructor says about rules it refuses.
std::string refusal(const RiskRules& rules, double equity)
{
  try
  {
    PortfolioRiskAggregator agg(rules, equity);
  }
  catch (const std::invalid_argument& e)
  {
    return e.what();
  }
  ADD_FAILURE() << "accepted";
  return {};
}

// The book has a drawdown of 0.1, a loss of 1000, a gross exposure of 4000 and
// 0.75 of it in one strategy.
std::vector<Breach> breachesWithOneRule(const NamedRule& rule, std::optional<double> value)
{
  PortfolioRiskAggregator agg(oneRule(rule, value), 10'000.0);
  StrategyAccount losing = gross(3'000.0);
  losing.realized_pnl = -1'000.0;
  agg.update("s", losing, field_mask::REALIZED_PNL | field_mask::GROSS_EXPOSURE);
  agg.update("other", gross(1'000.0), field_mask::GROSS_EXPOSURE);
  return agg.snapshot().active_breaches;
}

}  // namespace

TEST(PortfolioRiskRules, ANanRuleIsRefusedByName)
{
  RiskRules valid;
  valid.max_drawdown_pct = 0.2;
  valid.max_daily_loss = 1'000.0;
  valid.max_gross_exposure = 50'000.0;
  valid.max_concentration_pct = 0.6;

  for (const auto& rule : kRules)
  {
    for (RiskRules rules : {RiskRules{}, valid})
    {
      rules.*rule.member = std::numeric_limits<double>::quiet_NaN();
      // Without capital a drawdown rule is refused too, but NaN is named first.
      for (const double equity : {100'000.0, 0.0})
      {
        SCOPED_TRACE(std::string(rule.name) + ", equity " + std::to_string(equity));
        try
        {
          PortfolioRiskAggregator agg(rules, equity);
          ADD_FAILURE() << "accepted";
        }
        catch (const std::invalid_argument& e)
        {
          const std::string what = e.what();
          EXPECT_NE(what.find(rule.name), std::string::npos) << what;
          EXPECT_NE(what.find("nan"), std::string::npos) << what;
          EXPECT_EQ(what.find("initial_equity"), std::string::npos) << what;
        }
      }
    }
  }
}

TEST(PortfolioRiskRules, ANanShareIsCalledThat)
{
  for (const auto& rule : kShares)
  {
    EXPECT_EQ(refusal(oneRule(rule, std::numeric_limits<double>::quiet_NaN()), 10'000.0),
              "portfolio risk: " + std::string(rule.name) + " is nan; leave the rule unset for no limit");
  }
}

TEST(PortfolioRiskRules, AnUnsetRuleIsNeverExceeded)
{
  for (const auto& rule : kRules)
  {
    SCOPED_TRACE(rule.name);
    EXPECT_TRUE(breachesWithOneRule(rule, std::nullopt).empty());
  }
}

TEST(PortfolioRiskRules, ALimitInMoneyMayBeOfAnySize)
{
  for (const auto& rule : kMoney)
  {
    for (const double value : {1.0, 1.0000001, 20.0, 100.0})
    {
      SCOPED_TRACE(std::string(rule.name) + " = " + std::to_string(value));
      const auto breaches = breachesWithOneRule(rule, value);
      ASSERT_EQ(breaches.size(), 1u);
      EXPECT_EQ(breaches.front().rule, rule.name);
      EXPECT_EQ(std::abs(breaches.front().limit), value);
    }
    for (const double value : {1e9, std::numeric_limits<double>::infinity()})
    {
      SCOPED_TRACE(std::string(rule.name) + " = " + std::to_string(value));
      EXPECT_TRUE(breachesWithOneRule(rule, value).empty());
    }
  }
}

TEST(PortfolioRiskRules, AZeroRuleIsTaken)
{
  for (const auto& rule : kRules)
  {
    for (const double value : {0.0, -0.0})
    {
      SCOPED_TRACE(std::string(rule.name) + " = " + std::to_string(value));
      const auto breaches = breachesWithOneRule(rule, value);
      ASSERT_EQ(breaches.size(), 1u);
      EXPECT_EQ(breaches.front().rule, rule.name);
      EXPECT_EQ(breaches.front().limit, 0.0);
    }
  }
}

TEST(PortfolioRiskRules, ANegativeLimitInMoneyIsTaken)
{
  for (const auto& rule : kMoney)
  {
    SCOPED_TRACE(rule.name);
    const auto breaches = breachesWithOneRule(rule, -0.05);
    ASSERT_EQ(breaches.size(), 1u);
    EXPECT_EQ(breaches.front().rule, rule.name);
    EXPECT_EQ(breaches.front().limit, -0.05);
  }
}

TEST(PortfolioRiskRules, AMinusInfinityLimitInMoneyIsTaken)
{
  const double minusInfinity = -std::numeric_limits<double>::infinity();
  // The loss is compared with the absolute value of its cap.
  EXPECT_TRUE(breachesWithOneRule(kDailyLoss, minusInfinity).empty());
  EXPECT_EQ(breachesWithOneRule(kGrossExposure, minusInfinity).size(), 1u);
}

TEST(PortfolioRiskRules, ANegativeDailyLossCapsTheLossAtItsAbsoluteValue)
{
  EXPECT_TRUE(breachesWithOneRule(kDailyLoss, -1'000.0).empty());
  const auto breaches = breachesWithOneRule(kDailyLoss, -999.0);
  ASSERT_EQ(breaches.size(), 1u);
  EXPECT_EQ(breaches.front().limit, -999.0);
}

// No share is above 1, so a cap of 1 or more would never be exceeded: 20 meant
// as percent would turn the rule off.
TEST(PortfolioRiskRules, AShareOutsideZeroToOneIsRefused)
{
  const struct
  {
    double value;
    const char* text;
  } table[] = {
      {1.0, "1"},
      {1.0000001, "1"},
      {20.0, "20"},
      {37.5, "37.5"},
      {100.0, "100"},
      {std::numeric_limits<double>::infinity(), "inf"},
      {-std::numeric_limits<double>::denorm_min(), "-"},
      {-0.01, "-0.01"},
      {-std::numeric_limits<double>::infinity(), "-inf"},
  };
  for (const auto& rule : kShares)
  {
    for (const auto& row : table)
    {
      // Without capital a drawdown rule is refused too, but the share is named
      // first.
      for (const double equity : {100'000.0, 0.0})
      {
        SCOPED_TRACE(std::string(rule.name) + " = " + std::to_string(row.value) + ", equity " +
                     std::to_string(equity));
        const std::string what = refusal(oneRule(rule, row.value), equity);
        for (const char* part : {rule.name, row.text, "fraction", "0.20", "unset"})
        {
          EXPECT_NE(what.find(part), std::string::npos) << part << " in: " << what;
        }
        EXPECT_EQ(what.find("initial_equity"), std::string::npos) << what;
      }
    }
  }
}

TEST(PortfolioRiskRules, AWrongShareIsNamedNextToGoodRules)
{
  RiskRules rules;
  rules.max_drawdown_pct = 0.2;
  rules.max_daily_loss = 1'000.0;
  rules.max_gross_exposure = 50'000.0;
  rules.max_concentration_pct = 60.0;
  for (const double equity : {100'000.0, 0.0})
  {
    const std::string what = refusal(rules, equity);
    EXPECT_NE(what.find("max_concentration_pct"), std::string::npos) << what;
    EXPECT_EQ(what.find("max_drawdown_pct"), std::string::npos) << what;
  }
}

TEST(PortfolioRiskRules, AShareIsUsedAsGiven)
{
  const double belowOne = std::nextafter(1.0, 0.0);
  const struct
  {
    double cap;
    double at;
    double over;
  } table[] = {
      {0.0, 0.0, 0.5},
      {-0.0, 0.0, 0.5},
      {0.2, 200'000.0, 200'000.5},
      {0.5, 500'000.0, 500'000.5},
      {0.999999, 999'999.0, 999'999.5},
      {belowOne, 999'999.5, 1'000'000.0},
  };
  // A loss of so much out of a million.
  for (const auto& row : table)
  {
    SCOPED_TRACE(std::to_string(row.cap));
    PortfolioRiskAggregator agg(drawdownCap(row.cap), 1'000'000.0);
    agg.update("a", pnl(-row.at), field_mask::REALIZED_PNL);
    EXPECT_TRUE(agg.snapshot().active_breaches.empty());
    EXPECT_FALSE(agg.checkOrder("a", 1.0, "buy").has_value());

    agg.update("a", pnl(-row.over), field_mask::REALIZED_PNL);
    const auto snap = agg.snapshot();
    EXPECT_TRUE(snap.kill_switch_active);
    ASSERT_EQ(snap.active_breaches.size(), 1u);
    EXPECT_EQ(snap.active_breaches.front().limit, row.cap);
    agg.resetKillSwitch();
    expectBreach(agg.checkOrder("a", 1.0, "buy"), "max_drawdown_pct", row.over / 1'000'000.0, row.cap);
  }
}

TEST(PortfolioRiskRules, AConcentrationIsUsedAsGiven)
{
  const struct
  {
    double cap;
    double large;
    double small;
    bool exceeded;
  } table[] = {
      {0.0, 1.0, 1.0, true},
      {-0.0, 1.0, 1.0, true},
      {0.2, 1.0, 1.0, true},
      {0.6, 6.0, 4.0, false},
      {0.6, 61.0, 39.0, true},
      {0.999999, 999'999.0, 1.0, false},
      {0.999999, 999'999.5, 0.5, true},
      {std::nextafter(1.0, 0.0), 999'999.5, 0.5, false},
      {std::nextafter(1.0, 0.0), 1e300, 1.0, true},
  };
  for (const auto& row : table)
  {
    SCOPED_TRACE(std::to_string(row.cap) + ", " + std::to_string(row.large) + " to " +
                 std::to_string(row.small));
    PortfolioRiskAggregator agg(oneRule(kConcentration, row.cap));
    agg.update("small", gross(row.small), field_mask::GROSS_EXPOSURE);
    EXPECT_FALSE(agg.snapshot().kill_switch_active);
    agg.update("large", gross(row.large), field_mask::GROSS_EXPOSURE);
    const auto snap = agg.snapshot();
    EXPECT_EQ(snap.kill_switch_active, row.exceeded);
    ASSERT_EQ(snap.active_breaches.size(), row.exceeded ? 1u : 0u);
    if (row.exceeded)
    {
      EXPECT_EQ(snap.active_breaches.front().limit, row.cap);
    }
  }
}
