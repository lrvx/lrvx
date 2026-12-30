/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Unrealized PnL on the strategy context.
//
// The context carried an average entry price that nothing in the engine ever
// wrote -- there was no source for it, since the position manager interface
// only reported a quantity -- so it read back as zero and the PnL came out as
// position times mark. A long unit bought at 100 and marked at 110 reported
// +110 instead of +10. A rule of the form "close when the loss passes X"
// therefore never fired on a long and fired on the first tick of a short.

#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/position/multi_mode_position_tracker.h"
#include "lrvx/position/position_tracker.h"
#include "lrvx/strategy/strategy.h"

#include <gtest/gtest.h>

#include <memory_resource>
#include <optional>
#include <vector>

using namespace lrvx;

namespace
{

SymbolId registerSymbol(SymbolRegistry& registry, const std::string& name)
{
  SymbolInfo info;
  info.exchange = "TEST";
  info.symbol = name;
  info.tickSize = Price::fromDouble(0.01);
  return registry.registerSymbol(info);
}

Order makeOrder(OrderId id, SymbolId sym, Side side, double price, double qty)
{
  Order o{};
  o.id = id;
  o.symbol = sym;
  o.side = side;
  o.price = Price::fromDouble(price);
  o.quantity = Quantity::fromDouble(qty);
  return o;
}

class ObservingStrategy : public Strategy
{
 public:
  using Strategy::Strategy;

  void start() override {}
  void stop() override {}

  std::vector<std::optional<double>> seenPnl;
  std::vector<std::optional<Price>> seenEntry;

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    seenEntry.push_back(c.avgEntryPrice);
    seenPnl.push_back(c.unrealizedPnl(ev.trade.price));
  }
};

TradeEvent tradeAt(SymbolId sym, double price)
{
  TradeEvent ev;
  ev.trade.symbol = sym;
  ev.trade.price = Price::fromDouble(price);
  ev.trade.quantity = Quantity::fromDouble(1.0);
  return ev;
}

}  // namespace

TEST(StrategyUnrealizedPnl, LongReportsProfitNotNotional)
{
  SymbolRegistry registry;
  const SymbolId sym = registerSymbol(registry, "SYM1");

  PositionTracker positions{2};
  ObservingStrategy strategy{1, std::vector<SymbolId>{sym}, registry};
  strategy.setPositionManager(&positions);

  positions.onOrderFilled(makeOrder(1, sym, Side::BUY, 100.0, 1.0));
  strategy.onTrade(tradeAt(sym, 110.0));

  ASSERT_EQ(strategy.seenPnl.size(), 1u);
  ASSERT_TRUE(strategy.seenEntry[0].has_value());
  EXPECT_NEAR(strategy.seenEntry[0]->toDouble(), 100.0, 0.01);
  ASSERT_TRUE(strategy.seenPnl[0].has_value());
  EXPECT_NEAR(*strategy.seenPnl[0], 10.0, 0.01);
}

TEST(StrategyUnrealizedPnl, ShortReportsProfitNotNotional)
{
  SymbolRegistry registry;
  const SymbolId sym = registerSymbol(registry, "SYM1");

  PositionTracker positions{2};
  ObservingStrategy strategy{1, std::vector<SymbolId>{sym}, registry};
  strategy.setPositionManager(&positions);

  positions.onOrderFilled(makeOrder(1, sym, Side::SELL, 100.0, 1.0));
  strategy.onTrade(tradeAt(sym, 110.0));

  ASSERT_EQ(strategy.seenPnl.size(), 1u);
  ASSERT_TRUE(strategy.seenPnl[0].has_value());
  EXPECT_NEAR(*strategy.seenPnl[0], -10.0, 0.01);
}

// The practical shape of the bug: a stop rule on a long. At an entry of
// 100,000 and a mark of 99,000 the loss is 1,000, well past a 500 threshold.
// Reported as position times mark it came out as +99,000 and the rule never
// fired.
TEST(StrategyUnrealizedPnl, LossThresholdFiresOnALong)
{
  SymbolRegistry registry;
  const SymbolId sym = registerSymbol(registry, "SYM1");

  PositionTracker positions{2};
  ObservingStrategy strategy{1, std::vector<SymbolId>{sym}, registry};
  strategy.setPositionManager(&positions);

  positions.onOrderFilled(makeOrder(1, sym, Side::BUY, 100000.0, 1.0));
  strategy.onTrade(tradeAt(sym, 99000.0));

  ASSERT_TRUE(strategy.seenPnl[0].has_value());
  EXPECT_NEAR(*strategy.seenPnl[0], -1000.0, 0.01);
  EXPECT_LT(*strategy.seenPnl[0], -500.0);
}

// Nothing to report when the position is flat: the PnL is zero, not unknown.
TEST(StrategyUnrealizedPnl, FlatPositionReportsZero)
{
  SymbolRegistry registry;
  const SymbolId sym = registerSymbol(registry, "SYM1");

  PositionTracker positions{2};
  ObservingStrategy strategy{1, std::vector<SymbolId>{sym}, registry};
  strategy.setPositionManager(&positions);

  strategy.onTrade(tradeAt(sym, 110.0));

  ASSERT_TRUE(strategy.seenPnl[0].has_value());
  EXPECT_DOUBLE_EQ(*strategy.seenPnl[0], 0.0);
  EXPECT_FALSE(strategy.seenEntry[0].has_value());
}

// A position manager written against the old interface reports no entry
// price. The context then says "unknown" rather than handing back the
// notional dressed up as profit.
TEST(StrategyUnrealizedPnl, ManagerWithoutCostBasisReportsUnknown)
{
  class QuantityOnlyManager : public IPositionManager
  {
   public:
    using IPositionManager::IPositionManager;
    void start() override {}
    void stop() override {}
    Quantity getPosition(SymbolId) const override { return Quantity::fromDouble(1.0); }
  };

  SymbolRegistry registry;
  const SymbolId sym = registerSymbol(registry, "SYM1");

  QuantityOnlyManager positions{2};
  ObservingStrategy strategy{1, std::vector<SymbolId>{sym}, registry};
  strategy.setPositionManager(&positions);

  strategy.onTrade(tradeAt(sym, 110.0));

  EXPECT_FALSE(strategy.seenEntry[0].has_value());
  EXPECT_FALSE(strategy.seenPnl[0].has_value());
}

// Both shipped managers answer the question.
TEST(StrategyUnrealizedPnl, MultiModeTrackerReportsItsEntryPrice)
{
  MultiModePositionTracker net{1, PositionAggregationMode::NET};
  EXPECT_FALSE(net.getAverageEntryPrice(100).has_value());

  net.onOrderFilled(makeOrder(1, 100, Side::BUY, 100.0, 2.0));
  net.onOrderFilled(makeOrder(2, 100, Side::BUY, 200.0, 2.0));

  auto entry = net.getAverageEntryPrice(100);
  ASSERT_TRUE(entry.has_value());
  EXPECT_NEAR(entry->toDouble(), 150.0, 0.01);
}

namespace
{

// What a strategy reads without naming a mark, at every callback.
class SelfMarkingStrategy : public Strategy
{
 public:
  using Strategy::Strategy;

  void start() override {}
  void stop() override {}

  std::vector<std::optional<double>> seen;

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent&) override
  {
    seen.push_back(c.unrealizedPnl());
  }
  void onSymbolBook(SymbolContext& c, const BookUpdateEvent&) override
  {
    seen.push_back(c.unrealizedPnl());
  }
  void onSymbolTouch(SymbolContext& c, const BookUpdateEvent&) override
  {
    seen.push_back(c.unrealizedPnl());
  }
};

// Long 2 bought at 100.
class SelfMarkedPnl : public ::testing::Test
{
 protected:
  SelfMarkedPnl()
  {
    strategy.setPositionManager(&positions);
    positions.onOrderFilled(makeOrder(1, sym, Side::BUY, 100.0, 2.0));
  }

  std::optional<double> afterTrade(double price)
  {
    strategy.onTrade(tradeAt(sym, price));
    return strategy.seen.back();
  }

  std::optional<double> afterBook(BookUpdateType type, std::optional<double> bid,
                                  std::optional<double> ask)
  {
    BookUpdateEvent ev(std::pmr::get_default_resource());
    ev.update.symbol = sym;
    ev.update.type = type;
    if (bid)
    {
      ev.update.bids.push_back({Price::fromDouble(*bid), Quantity::fromDouble(1.0)});
    }
    if (ask)
    {
      ev.update.asks.push_back({Price::fromDouble(*ask), Quantity::fromDouble(1.0)});
    }
    strategy.onBookUpdate(ev);
    return strategy.seen.back();
  }

  SymbolRegistry registry;
  SymbolId sym = registerSymbol(registry, "SYM1");
  PositionTracker positions{2};
  SelfMarkingStrategy strategy{1, std::vector<SymbolId>{sym}, registry};
};

}  // namespace

TEST_F(SelfMarkedPnl, MarksAtTheMidOfTheTouch)
{
  EXPECT_EQ(afterTrade(300.0), 400.0);  // no quotes yet: the trade
  EXPECT_EQ(afterBook(BookUpdateType::SNAPSHOT, 109.0, 111.0), 20.0);
  EXPECT_EQ(afterTrade(300.0), 20.0);  // the quotes, not the trade
}

TEST_F(SelfMarkedPnl, FollowsATopOfBookFrame)
{
  EXPECT_EQ(afterBook(BookUpdateType::SNAPSHOT, 109.0, 111.0), 20.0);
  EXPECT_EQ(afterBook(BookUpdateType::TOP_OF_BOOK, 119.0, 121.0), 40.0);
}

TEST_F(SelfMarkedPnl, MarksAtTheLastTradeWhileASideHasNoQuote)
{
  EXPECT_EQ(afterTrade(105.0), 10.0);
  EXPECT_EQ(afterBook(BookUpdateType::SNAPSHOT, std::nullopt, 111.0), 10.0);
  EXPECT_EQ(afterBook(BookUpdateType::SNAPSHOT, 109.0, std::nullopt), 10.0);
}

TEST_F(SelfMarkedPnl, IsUnknownBeforeAnyPrice)
{
  EXPECT_EQ(afterBook(BookUpdateType::SNAPSHOT, 109.0, std::nullopt), std::nullopt);
}

TEST_F(SelfMarkedPnl, IsZeroWhenFlatEvenBeforeAnyPrice)
{
  positions.onOrderFilled(makeOrder(2, sym, Side::SELL, 100.0, 2.0));
  EXPECT_EQ(afterBook(BookUpdateType::SNAPSHOT, 109.0, std::nullopt), 0.0);
}
