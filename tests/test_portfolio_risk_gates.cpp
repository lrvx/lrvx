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

#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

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
