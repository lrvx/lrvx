/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What the slippage models measure an order against, and how low they take the
// price of a sale.

#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/strategy/strategy.h"

#include "support/simulator_harness.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::test_simulator;

namespace
{

constexpr SymbolId OTHER = 2;

int64_t raw(double price) { return Price::fromDouble(price).raw(); }

void showOther(Simulator& sim, const Simulator::Levels& bids, const Simulator::Levels& asks)
{
  const auto levels = [](const Simulator::Levels& from)
  {
    std::pmr::vector<BookLevel> to;
    for (const auto& [price, qty] : from)
    {
      to.emplace_back(Price::fromDouble(price), Quantity::fromDouble(qty));
    }
    return to;
  };
  sim.exec.onBookUpdate(OTHER, levels(bids), levels(asks));
}

SlippageProfile ticks(int32_t count, double tickSize)
{
  SlippageProfile p;
  p.model = SlippageModel::FIXED_TICKS;
  p.ticks = count;
  p.tickSize = Price::fromDouble(tickSize);
  return p;
}

SlippageProfile bps(double points)
{
  SlippageProfile p;
  p.model = SlippageModel::FIXED_BPS;
  p.bps = points;
  return p;
}

SlippageProfile impact(double coefficient)
{
  SlippageProfile p;
  p.model = SlippageModel::VOLUME_IMPACT;
  p.impactCoeff = coefficient;
  return p;
}

// Symbols 1 and 2, which declare the given ticks.
std::unique_ptr<SymbolRegistry> withTicks(double first, double second = 0.01)
{
  auto registry = std::make_unique<SymbolRegistry>();
  for (const auto& [name, tick] : {std::pair{"AAA", first}, std::pair{"BBB", second}})
  {
    SymbolInfo info;
    info.exchange = "test";
    info.symbol = name;
    info.type = InstrumentType::Spot;
    info.tickSize = Price::fromDouble(tick);
    info.tickSizeKnown = true;
    registry->registerSymbol(info);
  }
  return registry;
}

// Sends the order, which has to fill at once and in one piece, and tells the
// raw price.
int64_t priceOf(Simulator& sim, const Order& order)
{
  const size_t before = sim.exec.fills().size();
  sim.exec.submitOrder(order);
  EXPECT_EQ(sim.exec.fills().size(), before + 1);
  if (sim.exec.fills().size() == before)
  {
    return 0;
  }
  EXPECT_EQ(sim.exec.fills().back().quantity, order.quantity);
  return sim.exec.fills().back().price.raw();
}

int64_t priceOf(Simulator& sim, Side side, double qty)
{
  return priceOf(sim, market(static_cast<OrderId>(sim.exec.fills().size() + 1), side, qty));
}

}  // namespace

// ===== Volume impact: the whole side of the book =====

// 0.01 at the best price and 1.99 at the next make 99.9005 (100.0995 for a
// buyer) on average; the shift is 0.01 * 2 / 50.01 of that.
TEST(SlippageLimits, AnOrderIsMeasuredAgainstEverythingItsSideShows)
{
  Simulator seller;
  seller.exec.setDefaultSlippage(impact(0.01));
  seller.depth({{100.0, 0.01}, {99.9, 50.0}}, {{101.0, 3.0}});
  EXPECT_EQ(priceOf(seller, Side::SELL, 2.0), 9'990'050'000 - 3'995'221);

  Simulator buyer;
  buyer.exec.setDefaultSlippage(impact(0.01));
  buyer.depth({{99.0, 3.0}}, {{100.0, 0.01}, {100.1, 50.0}});
  EXPECT_EQ(priceOf(buyer, Side::BUY, 2.0), 10'009'950'000 + 4'003'179);
}

TEST(SlippageLimits, LevelsTheOrderDoesNotReachCount)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.1));
  // 1 of 20 shown on either side, a shift of 0.5 %.
  sim.depth({{100.0, 5.0}, {99.0, 10.0}, {50.0, 5.0}}, {{200.0, 5.0}, {201.0, 10.0}, {300.0, 5.0}});

  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(99.5));
  EXPECT_EQ(priceOf(sim, Side::BUY, 1.0), raw(201.0));
}

TEST(SlippageLimits, TheOtherSideAndOtherSymbolsDoNotCount)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.1));
  showOther(sim, {{100.0, 7000.0}, {99.0, 7000.0}}, {{101.0, 7000.0}, {102.0, 7000.0}});
  sim.depth({{100.0, 5.0}, {99.0, 15.0}}, {{200.0, 1.0}, {201.0, 9.0}});

  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(99.5));  // 1 of 20
  EXPECT_EQ(priceOf(sim, Side::BUY, 1.0), raw(202.0));  // 1 of 10
}

TEST(SlippageLimits, WithOneLevelTheLevelIsAllThereIs)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.01));
  sim.book(100.0, 200.0, 10.0, 20.0);

  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(99.9));
  EXPECT_EQ(priceOf(sim, Side::BUY, 1.0), raw(200.1));
}

// An order the book does not cover trades at the last level shown. It is twice
// the book, a shift of 2 %.
TEST(SlippageLimits, AnOrderLargerThanTheBookIsMeasuredInFull)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.01));
  sim.depth({{100.0, 2.0}, {99.0, 2.0}}, {{101.0, 1.0}});

  EXPECT_EQ(priceOf(sim, Side::SELL, 8.0), raw(97.02));
}

// What a taker took is not shown to the next one until a book shows it again.
TEST(SlippageLimits, AnOrderIsMeasuredAgainstWhatEarlierOrdersLeft)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.18));
  const auto show = [&]
  { sim.depth({{100.0, 4.0}, {99.0, 16.0}}, {{101.0, 1.0}}); };

  show();
  EXPECT_EQ(priceOf(sim, Side::SELL, 2.0), raw(98.2));  // 2 of 20
  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(99.0));  // 1 of 18
  show();
  EXPECT_EQ(priceOf(sim, Side::SELL, 2.0), raw(98.2));
}

TEST(SlippageLimits, EveryBookIsMeasuredAsItIs)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.1));
  sim.depth({{100.0, 5.0}, {99.0, 15.0}}, {{101.0, 1.0}});
  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(99.5));  // 1 of 20
  sim.depth({{100.0, 5.0}, {99.0, 45.0}}, {{101.0, 1.0}});
  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(99.8));  // 1 of 50
  sim.depth({{100.0, 5.0}}, {{101.0, 1.0}});
  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(98.0));  // 1 of 5
}

TEST(SlippageLimits, ATriggeredStopIsMeasuredAgainstTheWholeSideToo)
{
  Simulator sim;
  sim.exec.setDefaultSlippage(impact(0.1));
  sim.depth({{100.0, 5.0}, {99.0, 15.0}}, {{101.0, 1.0}});
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 98.0));
  ASSERT_TRUE(sim.exec.fills().empty());

  sim.depth({{98.0, 5.0}, {97.0, 15.0}}, {{99.0, 1.0}});
  sim.trade(98.0, 1.0, Side::BUY);
  ASSERT_EQ(sim.exec.fills().size(), 1u);
  EXPECT_EQ(sim.exec.fills()[0].price, Price::fromDouble(97.51));  // 98 less 0.5 %
}

TEST(SlippageLimits, WithoutABookThereIsNothingToMeasureAgainst)
{
  for (const Side side : kBothSides)
  {
    Simulator sim;
    sim.exec.setDefaultSlippage(impact(0.5));
    sim.trade(100.0, 1.0, Side::SELL);
    EXPECT_EQ(priceOf(sim, side, 3.0), raw(100.0));
    sim.bar(105.0);
    EXPECT_EQ(priceOf(sim, side, 3.0), raw(105.0));
  }
}

TEST(SlippageLimits, ALimitOrderThatTakesDoesNotSlip)
{
  for (const SlippageProfile& profile : {ticks(5, 0.01), bps(50.0), impact(0.5)})
  {
    SCOPED_TRACE(static_cast<int>(profile.model));
    Simulator sim;
    sim.exec.setDefaultSlippage(profile);
    sim.depth({{100.0, 5.0}, {99.0, 15.0}}, {{101.0, 5.0}, {102.0, 15.0}});
    EXPECT_EQ(priceOf(sim, limit(1, Side::SELL, 1.0, 90.0)), raw(100.0));
    EXPECT_EQ(priceOf(sim, limit(2, Side::BUY, 1.0, 110.0)), raw(101.0));
  }
}

// ===== The price of a sale stops at one tick =====

namespace
{

// Each would take a sale at 1.00, one lot against a bid of five, below zero.
const std::vector<std::pair<const char*, SlippageProfile>>& steepModels()
{
  static const std::vector<std::pair<const char*, SlippageProfile>> models{
      {"fixed_ticks", ticks(500, 0.01)}, {"fixed_bps", bps(20'000.0)}, {"volume_impact", impact(10.0)}};
  return models;
}

}  // namespace

TEST(SlippageLimits, NoModelTakesASaleBelowOneTick)
{
  for (const double tick : {0.01, 0.05})
  {
    const auto registry = withTicks(tick);
    for (const auto& [name, profile] : steepModels())
    {
      SCOPED_TRACE(std::string(name) + ", tick " + std::to_string(tick));
      Simulator sim;
      sim.exec.setSymbolRegistry(registry.get());
      sim.exec.setDefaultSlippage(profile);
      sim.book(1.0, 1.1);
      EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(tick));
    }
  }
}

TEST(SlippageLimits, WithoutATickASaleStopsAtOneRawUnit)
{
  // 200 million raw units are 2.00.
  for (const SlippageProfile& profile : {ticks(200'000'000, 0.0), bps(20'000.0), impact(10.0)})
  {
    SCOPED_TRACE(static_cast<int>(profile.model));
    Simulator sim;
    sim.exec.setDefaultSlippage(profile);
    sim.book(1.0, 1.1);
    EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), 1);
  }
}

TEST(SlippageLimits, ASaleStopsThereWhateverPricedIt)
{
  const auto registry = withTicks(0.01);
  for (const Feed feed : {Feed::Book, Feed::TopOfBook, Feed::Trade, Feed::Bar})
  {
    SCOPED_TRACE(static_cast<int>(feed));
    Simulator sim;
    sim.exec.setSymbolRegistry(registry.get());
    sim.exec.setDefaultSlippage(ticks(500, 0.01));
    sim.feed(feed, 1.0);
    EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(0.01));
  }
}

TEST(SlippageLimits, AStopThatSellsStopsThereToo)
{
  const auto registry = withTicks(0.01);
  Simulator sim;
  sim.exec.setSymbolRegistry(registry.get());
  sim.exec.setDefaultSlippage(ticks(500, 0.01));
  sim.trade(2.0, 1.0, Side::SELL);
  sim.exec.submitOrder(conditional(1, OrderType::STOP_MARKET, Side::SELL, 1.0, 1.5));
  sim.trade(1.0, 1.0, Side::SELL);

  ASSERT_EQ(sim.exec.fills().size(), 1u);
  EXPECT_EQ(sim.exec.fills()[0].price, Price::fromDouble(0.01));
}

TEST(SlippageLimits, EverySymbolHasItsOwnTick)
{
  const auto registry = withTicks(0.01, 0.25);
  Simulator sim;
  sim.exec.setSymbolRegistry(registry.get());
  sim.exec.setDefaultSlippage(bps(20'000.0));
  sim.exec.setSymbolSlippage(OTHER, ticks(8, 0.25));
  sim.book(1.0, 1.1);
  showOther(sim, {{1.0, 5.0}}, {{1.25, 5.0}});

  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(0.01));
  Order other = market(9, Side::SELL, 1.0);
  other.symbol = OTHER;
  EXPECT_EQ(priceOf(sim, other), raw(0.25));
}

TEST(SlippageLimits, TheLimitBeginsBelowOneTick)
{
  const auto registry = withTicks(0.01);
  const auto sale = [&](const SlippageProfile& profile, double bid)
  {
    Simulator sim;
    sim.exec.setSymbolRegistry(registry.get());
    sim.exec.setDefaultSlippage(profile);
    sim.book(bid, 2.0);
    return priceOf(sim, Side::SELL, 1.0);
  };

  EXPECT_EQ(sale(ticks(98, 0.01), 1.0), raw(0.02));
  EXPECT_EQ(sale(ticks(99, 0.01), 1.0), raw(0.01));
  EXPECT_EQ(sale(ticks(100, 0.01), 1.0), raw(0.01));
  EXPECT_EQ(sale(bps(9'800.0), 1.0), raw(0.02));
  EXPECT_EQ(sale(bps(10'000.0), 1.0), raw(0.01));
  EXPECT_EQ(sale(ticks(1, 0.01), 0.01), raw(0.01));
}

// 60 % off 1.00 is 0.40, which is no price of a symbol that trades in halves.
TEST(SlippageLimits, APriceBetweenZeroAndOneTickBecomesOneTick)
{
  const auto registry = withTicks(0.5);
  Simulator sim;
  sim.exec.setSymbolRegistry(registry.get());
  sim.exec.setDefaultSlippage(bps(6'000.0));
  sim.book(1.0, 1.5);

  EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(0.5));
}

// The model may take the price down, never up.
TEST(SlippageLimits, ASaleBelowOneTickKeepsItsPrice)
{
  const auto registry = withTicks(1.0);
  for (const SlippageProfile& profile : {ticks(1, 1.0), bps(10.0), impact(1.0)})
  {
    Simulator sim;
    sim.exec.setSymbolRegistry(registry.get());
    sim.exec.setDefaultSlippage(profile);
    sim.book(0.5, 2.0);
    EXPECT_EQ(priceOf(sim, Side::SELL, 1.0), raw(0.5));
  }
}

TEST(SlippageLimits, PurchasesHaveNoLimit)
{
  const auto registry = withTicks(0.01);
  const std::vector<int64_t> prices{raw(6.0), raw(3.0), raw(3.0)};
  for (size_t i = 0; i < steepModels().size(); ++i)
  {
    SCOPED_TRACE(steepModels()[i].first);
    Simulator sim;
    sim.exec.setSymbolRegistry(registry.get());
    sim.exec.setDefaultSlippage(steepModels()[i].second);
    sim.book(0.5, 1.0);
    EXPECT_EQ(priceOf(sim, Side::BUY, 1.0), prices[i]);
  }
}

// The slippage of the runner's configuration and the ticks of its strategy.
TEST(SlippageLimits, ASaleInABacktestStopsAtOneTick)
{
  struct Seller : Strategy
  {
    explicit Seller(const SymbolRegistry& registry) : Strategy(1, SymbolId{1}, registry) {}
    void start() override {}
    void onSymbolBar(SymbolContext&, const BarEvent&) override
    {
      if (!sent)
      {
        sent = true;
        emitMarketSell(1, Quantity::fromDouble(1.0));
      }
    }
    bool sent{false};
  };
  const auto registry = withTicks(0.01);
  BacktestConfig config;
  config.defaultSlippage = ticks(500, 0.01);
  BacktestRunner runner(config);
  Seller seller(*registry);
  runner.setStrategy(&seller);

  std::vector<BarEvent> bars;
  for (int64_t n = 1; n <= 2; ++n)
  {
    BarEvent ev{};
    ev.symbol = 1;
    ev.barType = BarType::Time;
    ev.bar.open = ev.bar.high = ev.bar.low = ev.bar.close = Price::fromDouble(1.0);
    ev.bar.startTime = TimePoint{std::chrono::minutes{n}};
    ev.bar.endTime = TimePoint{std::chrono::minutes{n + 1}};
    bars.push_back(ev);
  }
  runner.runBars(bars);

  const auto& fills = runner.executor().fills();
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, Price::fromDouble(0.01));
}
