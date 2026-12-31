/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/execution/order_group.h"

#include <gtest/gtest.h>

#include <cctype>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

constexpr double kNan = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kEquity = 1'000'000.0;
constexpr uint8_t BUY = 0;

GroupRiskLimits grossLimit(double cap)
{
  GroupRiskLimits limits;
  limits.maxGrossNotional = Quantity::fromDouble(cap);
  return limits;
}

GroupRiskLimits shareLimit(double fraction)
{
  GroupRiskLimits limits;
  limits.maxConcentrationPct = fraction;
  return limits;
}

GroupRiskLimits legQtyLimit(double cap)
{
  GroupRiskLimits limits;
  limits.maxLegQty = Quantity::fromDouble(cap);
  return limits;
}

// One leg per letter, each for a quantity of 1: L is a limit leg at 1000, M is
// a market leg.
OrderGroup basket(const std::string& kinds, const GroupRiskLimits& limits)
{
  OrderGroup g(/*parentSignalId=*/1, OrderGroupPolicy::BestEffort);
  SymbolId symbol = 1;
  for (const char kind : kinds)
  {
    if (kind == 'L')
    {
      g.addLimitLeg(symbol++, BUY, Price::fromDouble(1'000.0), Quantity::fromDouble(1.0));
    }
    else
    {
      g.addMarketLeg(symbol++, BUY, Quantity::fromDouble(1.0));
    }
  }
  g.setRiskLimits(limits);
  return g;
}

std::vector<Price> prices(std::initializer_list<double> values)
{
  std::vector<Price> out;
  for (const double value : values)
  {
    out.push_back(Price::fromDouble(value));
  }
  return out;
}

// The whole numbers written in a text.
std::set<std::uint64_t> numbersIn(const std::string& text)
{
  std::set<std::uint64_t> out;
  for (std::size_t i = 0; i < text.size();)
  {
    if (!std::isdigit(static_cast<unsigned char>(text[i])))
    {
      ++i;
      continue;
    }
    std::uint64_t value = 0;
    for (; i < text.size() && std::isdigit(static_cast<unsigned char>(text[i])); ++i)
    {
      value = value * 10 + static_cast<std::uint64_t>(text[i] - '0');
    }
    out.insert(value);
  }
  return out;
}

void expectAllowed(const GroupRiskBreach& breach)
{
  EXPECT_FALSE(breach.denied) << breach.rule << ": " << breach.detail;
  EXPECT_EQ(breach.rule, "");
  EXPECT_EQ(breach.detail, "");
}

void expectDenied(const GroupRiskBreach& breach, const std::string& rule)
{
  EXPECT_TRUE(breach.denied);
  EXPECT_EQ(breach.rule, rule);
  EXPECT_NE(breach.detail, "");
}

// Denied for want of a price, with each of the numbers in the detail.
void expectNoPrice(const GroupRiskBreach& breach, std::initializer_list<std::uint64_t> numbers)
{
  expectDenied(breach, "missingReference");
  const auto written = numbersIn(breach.detail);
  for (const auto number : numbers)
  {
    EXPECT_TRUE(written.contains(number)) << "no " << number << " in: " << breach.detail;
  }
}

void expectNoEquity(const GroupRiskBreach& breach)
{
  expectDenied(breach, "missingReference");
  EXPECT_NE(breach.detail.find("equity"), std::string::npos) << breach.detail;
}

struct NamedLimits
{
  const char* name;
  GroupRiskLimits limits;
};

// Each limit that needs prices, far from being reached by any basket here.
std::vector<NamedLimits> wideLimits()
{
  return {{"gross notional", grossLimit(500'000.0)}, {"concentration", shareLimit(0.5)}};
}

}  // namespace

TEST(OrderGroupPrecheck, AMarketLegBeyondTheEndOfThePriceListIsRefused)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    const OrderGroup g = basket("LLLML", limits);
    expectNoPrice(g.precheckSubmission(kEquity), {3, 0, 5});
    expectNoPrice(g.precheckSubmission(kEquity, prices({1'000.0})), {3, 1, 5});
    expectNoPrice(g.precheckSubmission(kEquity, prices({1'000.0, 1'000.0})), {3, 2, 5});
    expectNoPrice(g.precheckSubmission(kEquity, prices({1'000.0, 1'000.0, 1'000.0})), {3, 5});
    expectAllowed(g.precheckSubmission(kEquity, prices({1'000.0, 1'000.0, 1'000.0, 1'000.0})));
  }
}

TEST(OrderGroupPrecheck, AListWithThePricesOfTheMarketLegsOnlyIsRefused)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    expectNoPrice(basket("LM", limits).precheckSubmission(kEquity, prices({2'000.0})), {1, 2});
    expectNoPrice(basket("MLLM", limits).precheckSubmission(kEquity, prices({2'000.0, 3'000.0})), {3, 2, 4});
  }
}

TEST(OrderGroupPrecheck, AMarketLegWithAPriceOfZeroIsRefused)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    expectNoPrice(basket("M", limits).precheckSubmission(kEquity, prices({0.0})), {0});
    expectNoPrice(basket("MLM", limits).precheckSubmission(kEquity, prices({1'000.0, 1'000.0, 0.0})), {2});
    expectNoPrice(basket("MMMM", limits).precheckSubmission(kEquity, prices({5.0, 5.0, 5.0, 0.0})), {3});
    expectNoPrice(basket("MMMM", limits).precheckSubmission(kEquity, prices({5.0, 0.0, 5.0, 5.0})), {1});
  }
}

TEST(OrderGroupPrecheck, OfSeveralMarketLegsWithoutAPriceTheFirstIsNamed)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    const OrderGroup g = basket("LMLLM", limits);
    for (const auto& refs : {prices({}), prices({1'000.0, 0.0}), prices({0.0, 0.0, 0.0, 0.0, 0.0})})
    {
      const auto breach = g.precheckSubmission(kEquity, refs);
      expectNoPrice(breach, {1});
      EXPECT_FALSE(numbersIn(breach.detail).contains(4)) << breach.detail;
    }
  }
}

// What is wrong with the prices is told apart: a list that ends before the leg
// and a leg whose own entry is of no use.
TEST(OrderGroupPrecheck, TheDetailSaysWhatIsWrongWithThePrices)
{
  const GroupRiskBreach shortList =
      basket("LLLML", grossLimit(1e6)).precheckSubmission(kEquity, prices({5.0}));
  expectDenied(shortList, "missingReference");
  EXPECT_EQ(shortList.detail,
            "market leg 3 has no reference price (prices: 1, legs: 5); "
            "the list has one entry per leg, limit legs included");

  const GroupRiskBreach zeroEntry =
      basket("LML", grossLimit(1e6)).precheckSubmission(kEquity, prices({5.0, 0.0}));
  expectDenied(zeroEntry, "missingReference");
  EXPECT_EQ(zeroEntry.detail,
            "market leg 1 has no reference price: its entry is 0 or not a finite number");
}

TEST(OrderGroupPrecheck, AMarketLegWithAQuantityOfZeroNeedsAPriceToo)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    OrderGroup g = basket("L", limits);
    g.addMarketLeg(9, BUY, Quantity{});
    expectNoPrice(g.precheckSubmission(kEquity), {1});
    expectAllowed(g.precheckSubmission(kEquity, prices({0.0, 5.0})));
  }
}

TEST(OrderGroupPrecheck, ALimitLegNeverLacksAPrice)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    expectAllowed(basket("LLL", limits).precheckSubmission(kEquity));
    expectAllowed(basket("LLL", limits).precheckSubmission(kEquity, prices({0.0, 0.0, 0.0})));
    expectAllowed(basket("LML", limits).precheckSubmission(kEquity, prices({0.0, 2'000.0, 0.0})));
    // The missing entries at the end belong to limit legs.
    expectAllowed(basket("MLL", limits).precheckSubmission(kEquity, prices({2'000.0})));

    OrderGroup zeroPriced = basket("L", limits);
    zeroPriced.addLimitLeg(9, BUY, Price::fromDouble(0.0), Quantity::fromDouble(1.0));
    expectAllowed(zeroPriced.precheckSubmission(kEquity));
  }
}

TEST(OrderGroupPrecheck, ALimitLegIsReadAtItsOwnPriceNotAtItsEntryInTheList)
{
  // 1000 at the limit price and 2000 at the reference price.
  const auto refs = prices({900'000.0, 2'000.0});
  expectAllowed(basket("LM", grossLimit(3'000.0)).precheckSubmission(kEquity, refs));
  expectDenied(basket("LM", grossLimit(2'999.0)).precheckSubmission(kEquity, refs), "maxGrossNotional");
  expectAllowed(basket("LM", shareLimit(0.003)).precheckSubmission(kEquity, refs));
  expectDenied(basket("LM", shareLimit(0.002)).precheckSubmission(kEquity, refs), "maxConcentrationPct");
}

TEST(OrderGroupPrecheck, TheLegsAreAddedUpAndTheLimitItselfIsAllowed)
{
  const auto refs = prices({0.0, 1'500.0, 0.0, 2'500.0});  // 6000 with the two limit legs
  expectAllowed(basket("LMLM", grossLimit(6'000.0)).precheckSubmission(0.0, refs));
  expectDenied(basket("LMLM", grossLimit(5'999.0)).precheckSubmission(0.0, refs), "maxGrossNotional");
  expectAllowed(basket("LMLM", shareLimit(0.06)).precheckSubmission(100'000.0, refs));
  expectDenied(basket("LMLM", shareLimit(0.06)).precheckSubmission(99'999.0, refs), "maxConcentrationPct");
}

TEST(OrderGroupPrecheck, ANegativeReferencePriceIsAPrice)
{
  const auto refs = prices({-40'000.0, 1'000.0});
  expectAllowed(basket("MM", grossLimit(41'000.0)).precheckSubmission(kEquity, refs));
  expectDenied(basket("MM", grossLimit(40'999.0)).precheckSubmission(kEquity, refs), "maxGrossNotional");
  expectAllowed(basket("MM", shareLimit(0.041)).precheckSubmission(kEquity, refs));
  expectDenied(basket("MM", shareLimit(0.04)).precheckSubmission(kEquity, refs), "maxConcentrationPct");
}

TEST(OrderGroupPrecheck, EntriesBeyondTheLastLegAreIgnored)
{
  for (const auto& [name, limits] : wideLimits())
  {
    SCOPED_TRACE(name);
    expectAllowed(basket("LM", limits).precheckSubmission(kEquity, prices({0.0, 2'000.0, 0.0, 9'000'000.0})));
    expectNoPrice(basket("LM", limits).precheckSubmission(kEquity, prices({5.0, 0.0, 5.0})), {1});
  }
}

TEST(OrderGroupPrecheck, ConcentrationNeedsAPositiveFiniteEquity)
{
  for (const double equity : {0.0, -0.0, -5.0, -kEquity, kNan, kInf, -kInf})
  {
    SCOPED_TRACE(equity);
    expectNoEquity(basket("LM", shareLimit(0.5)).precheckSubmission(equity, prices({0.0, 2'000.0})));
    expectNoEquity(basket("L", shareLimit(0.5)).precheckSubmission(equity));

    GroupRiskLimits both = shareLimit(0.5);
    both.maxGrossNotional = Quantity::fromDouble(500'000.0);
    expectNoEquity(basket("LM", both).precheckSubmission(equity, prices({0.0, 2'000.0})));
  }
  expectNoEquity(basket("L", shareLimit(0.5)).precheckSubmission());
  expectAllowed(basket("L", shareLimit(0.5)).precheckSubmission(2'000.0));
}

TEST(OrderGroupPrecheck, GrossNotionalDoesNotNeedEquity)
{
  for (const double equity : {0.0, -5.0, kNan, kInf, -kInf})
  {
    SCOPED_TRACE(equity);
    expectAllowed(basket("LM", grossLimit(3'000.0)).precheckSubmission(equity, prices({0.0, 2'000.0})));
    expectDenied(basket("LM", grossLimit(2'999.0)).precheckSubmission(equity, prices({0.0, 2'000.0})),
                 "maxGrossNotional");
  }
}

TEST(OrderGroupPrecheck, LegQuantityNeedsNeitherPricesNorEquity)
{
  for (const double equity : {0.0, kNan, kInf})
  {
    SCOPED_TRACE(equity);
    expectAllowed(basket("MLM", legQtyLimit(1.0)).precheckSubmission(equity));
    expectAllowed(basket("MLM", legQtyLimit(1.0)).precheckSubmission(equity, prices({0.0})));
    expectDenied(basket("MLM", legQtyLimit(0.5)).precheckSubmission(equity), "maxLegQty");
  }
}

TEST(OrderGroupPrecheck, WithoutLimitsOrLegsNothingIsNeeded)
{
  expectAllowed(basket("MLM", GroupRiskLimits{}).precheckSubmission());
  expectAllowed(basket("MLM", GroupRiskLimits{}).precheckSubmission(kNan, prices({0.0})));

  GroupRiskLimits all;
  all.maxGrossNotional = Quantity::fromDouble(1.0);
  all.maxConcentrationPct = 0.01;
  all.maxLegQty = Quantity::fromDouble(1.0);
  expectAllowed(basket("", all).precheckSubmission());
  expectAllowed(basket("", all).precheckSubmission(kNan, prices({0.0})));
}

// The legs whose price is known are enough to say that a limit is exceeded.
TEST(OrderGroupPrecheck, AnExceededLimitAnswersBeforeAMissingPrice)
{
  // The market leg without a price stands before the leg that exceeds.
  const std::vector<std::vector<Price>> lists{{}, prices({0.0}), prices({0.0, 0.0})};
  for (const auto& refs : lists)
  {
    SCOPED_TRACE(refs.size());
    expectDenied(basket("ML", grossLimit(999.0)).precheckSubmission(kEquity, refs), "maxGrossNotional");
    expectDenied(basket("LM", grossLimit(999.0)).precheckSubmission(kEquity, refs), "maxGrossNotional");
    expectDenied(basket("ML", shareLimit(0.0009)).precheckSubmission(kEquity, refs), "maxConcentrationPct");
    expectDenied(basket("LM", shareLimit(0.0009)).precheckSubmission(kEquity, refs), "maxConcentrationPct");

    // Not exceeded by the known leg alone.
    expectNoPrice(basket("ML", grossLimit(1'000.0)).precheckSubmission(kEquity, refs), {0});
    expectNoPrice(basket("ML", shareLimit(0.001)).precheckSubmission(kEquity, refs), {0});
  }
}

TEST(OrderGroupPrecheck, AnExceededConcentrationAnswersBeforeAPriceMissingForTheGrossLimit)
{
  GroupRiskLimits limits = grossLimit(500'000.0);
  limits.maxConcentrationPct = 0.0009;
  expectDenied(basket("ML", limits).precheckSubmission(kEquity), "maxConcentrationPct");
}

TEST(OrderGroupPrecheck, AnExceededGrossLimitAnswersBeforeConcentrationAndEquity)
{
  GroupRiskLimits limits = grossLimit(999.0);
  limits.maxConcentrationPct = 0.0009;
  for (const double equity : {kEquity, 0.0, kNan, kInf})
  {
    SCOPED_TRACE(equity);
    expectDenied(basket("L", limits).precheckSubmission(equity), "maxGrossNotional");
    expectDenied(basket("ML", limits).precheckSubmission(equity), "maxGrossNotional");
  }
}

TEST(OrderGroupPrecheck, AnOversizedLegAnswersBeforeEverythingElse)
{
  for (const double equity : {kEquity, 0.0})
  {
    SCOPED_TRACE(equity);
    // The leg without a price stands before the oversized one.
    GroupRiskLimits limits = grossLimit(500'000.0);
    limits.maxConcentrationPct = 0.5;
    limits.maxLegQty = Quantity::fromDouble(2.0);
    OrderGroup g = basket("ML", limits);
    expectDenied(g.precheckSubmission(equity), "missingReference");
    g.addMarketLeg(9, BUY, Quantity::fromDouble(2.5));
    expectDenied(g.precheckSubmission(equity), "maxLegQty");
    expectDenied(g.precheckSubmission(equity, prices({0.0, 0.0, 0.0})), "maxLegQty");

    // A gross limit exceeded by an earlier leg does not come first either.
    limits.maxGrossNotional = Quantity::fromDouble(999.0);
    g.setRiskLimits(limits);
    expectDenied(g.precheckSubmission(equity), "maxLegQty");
  }
}

TEST(OrderGroupPrecheck, AMissingPriceAnswersBeforeAMissingEquity)
{
  for (const double equity : {0.0, -5.0, kNan, kInf})
  {
    SCOPED_TRACE(equity);
    // Without a usable equity the known leg cannot exceed the concentration.
    const OrderGroup g = basket("LLLML", shareLimit(0.0009));
    expectNoPrice(g.precheckSubmission(equity, prices({5.0})), {3, 1, 5});
    expectNoPrice(g.precheckSubmission(equity, prices({5.0, 5.0, 5.0, 0.0})), {3});
    expectNoEquity(g.precheckSubmission(equity, prices({5.0, 5.0, 5.0, 5.0})));
  }
}

// A limit leg of 1000 at an equity of 10000 exceeds each of the earlier limits.
TEST(OrderGroupRiskLimits, ARefusedConcentrationLeavesTheEarlierLimitsInForce)
{
  const NamedLimits earlier[] = {{"maxGrossNotional", grossLimit(999.0)},
                                 {"maxConcentrationPct", shareLimit(0.09)},
                                 {"maxLegQty", legQtyLimit(0.5)}};
  const struct
  {
    double value;
    const char* text;
  } refused[] = {{kNan, "nan"}, {-0.5, "-0.5"}, {-1e-12, "-0.0"}, {-kInf, "-inf"}};

  for (const auto& [rule, limits] : earlier)
  {
    for (const auto& [value, text] : refused)
    {
      SCOPED_TRACE(std::string(rule) + ", then " + text);
      OrderGroup g = basket("L", limits);
      GroupRiskLimits next = grossLimit(500'000.0);
      next.maxConcentrationPct = value;
      next.maxLegQty = Quantity::fromDouble(100.0);
      try
      {
        g.setRiskLimits(next);
        ADD_FAILURE() << "accepted";
      }
      catch (const std::invalid_argument& e)
      {
        const std::string what = e.what();
        EXPECT_NE(what.find("maxConcentrationPct"), std::string::npos) << what;
        EXPECT_NE(what.find(text), std::string::npos) << what;
      }

      EXPECT_EQ(g.riskLimits().maxGrossNotional, limits.maxGrossNotional);
      EXPECT_EQ(g.riskLimits().maxConcentrationPct, limits.maxConcentrationPct);
      EXPECT_EQ(g.riskLimits().maxLegQty, limits.maxLegQty);
      expectDenied(g.precheckSubmission(10'000.0), rule);
    }
  }
}

TEST(OrderGroupRiskLimits, AZeroConcentrationIsNoLimit)
{
  for (const double zero : {0.0, -0.0})
  {
    OrderGroup g = basket("LM", shareLimit(0.09));
    g.setRiskLimits(shareLimit(zero));
    expectAllowed(g.precheckSubmission());
  }
}

TEST(OrderGroupRiskLimits, AnInfiniteConcentrationIsNeverExceeded)
{
  OrderGroup g = basket("L", shareLimit(0.09));
  g.setRiskLimits(shareLimit(kInf));
  EXPECT_EQ(g.riskLimits().maxConcentrationPct, kInf);
  expectAllowed(g.precheckSubmission(1.0));
}
