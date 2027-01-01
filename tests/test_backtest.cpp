/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/replay/abstract_event_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include "support/cost_model.h"

#include <gtest/gtest.h>
#include <cmath>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

using namespace lrvx;

class BacktestTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _test_dir = std::filesystem::temp_directory_path() / "lrvx_backtest_test";
    std::filesystem::remove_all(_test_dir);
    std::filesystem::create_directories(_test_dir);
  }

  void TearDown() override { std::filesystem::remove_all(_test_dir); }

  std::filesystem::path _test_dir;
};

TEST_F(BacktestTest, SimulatedClockBasic)
{
  SimulatedClock clock;
  EXPECT_EQ(clock.nowNs().raw(), 0);

  clock.advanceTo(UnixNanos::fromRaw(1000));
  EXPECT_EQ(clock.nowNs().raw(), 1000);

  clock.advanceTo(UnixNanos::fromRaw(500));
  EXPECT_EQ(clock.nowNs().raw(), 1000);

  clock.advanceTo(UnixNanos::fromRaw(2000));
  EXPECT_EQ(clock.nowNs().raw(), 2000);

  clock.reset(UnixNanos::fromRaw(100));
  EXPECT_EQ(clock.nowNs().raw(), 100);
}

TEST_F(BacktestTest, SimulatedExecutorMarketOrderFill)
{
  SimulatedClock clock;
  SimulatedExecutor executor(clock);

  std::vector<OrderEvent> events;
  executor.setOrderEventCallback([&events](const OrderEvent& ev)
                                 { events.push_back(ev); });

  std::pmr::monotonic_buffer_resource pool(4096);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);

  bids.emplace_back(Price::fromDouble(100.0), Quantity::fromDouble(10.0));
  asks.emplace_back(Price::fromDouble(101.0), Quantity::fromDouble(10.0));

  executor.onBookUpdate(1, bids, asks);

  Order buyOrder;
  buyOrder.id = 1;
  buyOrder.symbol = 1;
  buyOrder.side = Side::BUY;
  buyOrder.type = OrderType::MARKET;
  buyOrder.quantity = Quantity::fromDouble(1.0);

  executor.submitOrder(buyOrder);

  ASSERT_EQ(events.size(), 3);
  EXPECT_EQ(events[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(events[1].status, OrderEventStatus::ACCEPTED);
  EXPECT_EQ(events[2].status, OrderEventStatus::FILLED);

  ASSERT_EQ(executor.fills().size(), 1);
  EXPECT_EQ(executor.fills()[0].orderId, 1);
  EXPECT_DOUBLE_EQ(executor.fills()[0].price.toDouble(), 101.0);
  EXPECT_DOUBLE_EQ(executor.fills()[0].quantity.toDouble(), 1.0);
}

TEST_F(BacktestTest, SimulatedExecutorLimitOrderFill)
{
  SimulatedClock clock;
  SimulatedExecutor executor(clock);

  std::vector<OrderEvent> events;
  executor.setOrderEventCallback([&events](const OrderEvent& ev)
                                 { events.push_back(ev); });

  std::pmr::monotonic_buffer_resource pool(4096);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);

  bids.emplace_back(Price::fromDouble(100.0), Quantity::fromDouble(10.0));
  asks.emplace_back(Price::fromDouble(105.0), Quantity::fromDouble(10.0));

  executor.onBookUpdate(1, bids, asks);

  Order limitBuy;
  limitBuy.id = 1;
  limitBuy.symbol = 1;
  limitBuy.side = Side::BUY;
  limitBuy.type = OrderType::LIMIT;
  limitBuy.price = Price::fromDouble(102.0);
  limitBuy.quantity = Quantity::fromDouble(1.0);

  executor.submitOrder(limitBuy);

  EXPECT_EQ(executor.fills().size(), 0);

  asks.clear();
  asks.emplace_back(Price::fromDouble(101.0), Quantity::fromDouble(10.0));
  executor.onBookUpdate(1, bids, asks);

  // The order was resting at 102 when the ask came down through it, so that is
  // where it trades and it provided the liquidity.
  ASSERT_EQ(executor.fills().size(), 1);
  EXPECT_DOUBLE_EQ(executor.fills()[0].price.toDouble(), 102.0);
  EXPECT_TRUE(executor.fills()[0].isMaker);
}

TEST_F(BacktestTest, SimulatedExecutorCancelOrder)
{
  SimulatedClock clock;
  SimulatedExecutor executor(clock);

  std::vector<OrderEvent> events;
  executor.setOrderEventCallback([&events](const OrderEvent& ev)
                                 { events.push_back(ev); });

  std::pmr::monotonic_buffer_resource pool(4096);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);

  bids.emplace_back(Price::fromDouble(100.0), Quantity::fromDouble(10.0));
  asks.emplace_back(Price::fromDouble(110.0), Quantity::fromDouble(10.0));

  executor.onBookUpdate(1, bids, asks);

  Order limitBuy;
  limitBuy.id = 1;
  limitBuy.symbol = 1;
  limitBuy.side = Side::BUY;
  limitBuy.type = OrderType::LIMIT;
  limitBuy.price = Price::fromDouble(102.0);
  limitBuy.quantity = Quantity::fromDouble(1.0);

  executor.submitOrder(limitBuy);
  executor.cancelOrder(1);

  bool hasCanceled = false;
  for (const auto& ev : events)
  {
    if (ev.status == OrderEventStatus::CANCELED)
    {
      hasCanceled = true;
      break;
    }
  }
  EXPECT_TRUE(hasCanceled);
}

TEST_F(BacktestTest, BacktestResultPnlTracking)
{
  BacktestConfig config;
  config.feeRate = 0.0;  // No fees for this test
  BacktestResult result(config);

  Fill buyFill;
  buyFill.orderId = 1;
  buyFill.symbol = 1;
  buyFill.side = Side::BUY;
  buyFill.price = Price::fromDouble(100.0);
  buyFill.quantity = Quantity::fromDouble(1.0);
  buyFill.timestampNs = UnixNanos::fromRaw(1000);

  result.recordFill(buyFill);

  Fill sellFill;
  sellFill.orderId = 2;
  sellFill.symbol = 1;
  sellFill.side = Side::SELL;
  sellFill.price = Price::fromDouble(110.0);
  sellFill.quantity = Quantity::fromDouble(1.0);
  sellFill.timestampNs = UnixNanos::fromRaw(2000);

  result.recordFill(sellFill);

  auto stats = result.computeStats();
  EXPECT_DOUBLE_EQ(stats.totalPnl, 10.0);
  EXPECT_EQ(stats.totalTrades, 1);
  EXPECT_EQ(stats.winningTrades, 1);
  EXPECT_EQ(stats.losingTrades, 0);
}

TEST_F(BacktestTest, BacktestResultDrawdown)
{
  BacktestConfig config;
  config.feeRate = 0.0;  // No fees for this test
  BacktestResult result(config);

  Fill buy1;
  buy1.orderId = 1;
  buy1.symbol = 1;
  buy1.side = Side::BUY;
  buy1.price = Price::fromDouble(100.0);
  buy1.quantity = Quantity::fromDouble(1.0);
  buy1.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(buy1);

  Fill sell1;
  sell1.orderId = 2;
  sell1.symbol = 1;
  sell1.side = Side::SELL;
  sell1.price = Price::fromDouble(120.0);
  sell1.quantity = Quantity::fromDouble(1.0);
  sell1.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(sell1);

  Fill buy2;
  buy2.orderId = 3;
  buy2.symbol = 1;
  buy2.side = Side::BUY;
  buy2.price = Price::fromDouble(120.0);
  buy2.quantity = Quantity::fromDouble(1.0);
  buy2.timestampNs = UnixNanos::fromRaw(3000);
  result.recordFill(buy2);

  Fill sell2;
  sell2.orderId = 4;
  sell2.symbol = 1;
  sell2.side = Side::SELL;
  sell2.price = Price::fromDouble(100.0);
  sell2.quantity = Quantity::fromDouble(1.0);
  sell2.timestampNs = UnixNanos::fromRaw(4000);
  result.recordFill(sell2);

  auto stats = result.computeStats();
  EXPECT_DOUBLE_EQ(stats.totalPnl, 0.0);
  EXPECT_DOUBLE_EQ(stats.maxDrawdown, 20.0);
}

TEST_F(BacktestTest, BacktestRunnerWithGeneratedData)
{
  replay::WriterConfig writer_config{.output_dir = _test_dir};
  replay::BinaryLogWriter writer(writer_config);

  int64_t base_ts = 1000000000LL;

  std::vector<double> prices = {100.0, 101.0, 102.0, 103.0, 104.0, 105.0};

  for (size_t i = 0; i < prices.size(); ++i)
  {
    int64_t ts = base_ts + static_cast<int64_t>(i) * 1000000000LL;

    replay::BookRecordHeader book_header{};
    book_header.exchange_ts_ns = ts;
    book_header.recv_ts_ns = ts + 100;
    book_header.seq = static_cast<uint32_t>(i);
    book_header.symbol_id = 1;
    book_header.bid_count = 1;
    book_header.ask_count = 1;
    book_header.type = 0;

    std::vector<replay::BookLevel> bids = {
        {static_cast<int64_t>((prices[i] - 0.5) * 1000000), 10 * 1000000}};
    std::vector<replay::BookLevel> asks = {
        {static_cast<int64_t>((prices[i] + 0.5) * 1000000), 10 * 1000000}};

    writer.writeBook(book_header, bids, asks);

    replay::TradeRecord trade{};
    trade.exchange_ts_ns = ts + 500;
    trade.recv_ts_ns = ts + 600;
    trade.price_raw = static_cast<int64_t>(prices[i] * 1000000);
    trade.qty_raw = 1 * 1000000;
    trade.trade_id = static_cast<uint32_t>(i);
    trade.symbol_id = 1;
    trade.side = 1;

    writer.writeTrade(trade);
  }

  writer.close();

  replay::ReaderFilter filter;
  filter.symbols = {1};

  auto reader = replay::createMultiSegmentReader(_test_dir, filter);

  BacktestRunner runner;

  size_t trade_count = 0;
  size_t book_count = 0;

  class CountingStrategy : public IStrategy
  {
   public:
    CountingStrategy(size_t& tc, size_t& bc) : _trade_count(tc), _book_count(bc) {}
    SubscriberId id() const override { return 1; }
    void onTrade(const TradeEvent&) override { _trade_count++; }
    void onBookUpdate(const BookUpdateEvent&) override { _book_count++; }

   private:
    size_t& _trade_count;
    size_t& _book_count;
  };

  CountingStrategy strategy(trade_count, book_count);
  runner.setStrategy(&strategy);

  runner.run(*reader);

  EXPECT_EQ(trade_count, prices.size());
  EXPECT_EQ(book_count, prices.size());
}

TEST_F(BacktestTest, BacktestStatsCalculation)
{
  BacktestConfig config;
  config.feeRate = 0.0;  // No fees for this test
  BacktestResult result(config);

  std::vector<std::pair<double, double>> trades = {
      {100.0, 110.0}, {110.0, 105.0}, {105.0, 115.0}, {115.0, 112.0}, {112.0, 120.0}};

  OrderId orderId = 0;
  int64_t ts = 0;

  for (const auto& [entry, exit] : trades)
  {
    Fill buyFill;
    buyFill.orderId = ++orderId;
    buyFill.symbol = 1;
    buyFill.side = Side::BUY;
    buyFill.price = Price::fromDouble(entry);
    buyFill.quantity = Quantity::fromDouble(1.0);
    buyFill.timestampNs = UnixNanos::fromRaw(ts++);
    result.recordFill(buyFill);

    Fill sellFill;
    sellFill.orderId = ++orderId;
    sellFill.symbol = 1;
    sellFill.side = Side::SELL;
    sellFill.price = Price::fromDouble(exit);
    sellFill.quantity = Quantity::fromDouble(1.0);
    sellFill.timestampNs = UnixNanos::fromRaw(ts++);
    result.recordFill(sellFill);
  }

  auto stats = result.computeStats();

  EXPECT_EQ(stats.totalTrades, 5);
  EXPECT_EQ(stats.winningTrades, 3);
  EXPECT_EQ(stats.losingTrades, 2);
  EXPECT_DOUBLE_EQ(stats.winRate, 0.6);

  double expectedPnl = (110 - 100) + (105 - 110) + (115 - 105) + (112 - 115) + (120 - 112);
  EXPECT_DOUBLE_EQ(stats.totalPnl, expectedPnl);

  EXPECT_GT(stats.profitFactor, 0);
}

TEST_F(BacktestTest, HighPricePnlNoOverflow)
{
  // BTC at $50,000 with 0.5 BTC position
  // price_raw = 50000 * 1e8 = 5e12
  // qty_raw = 0.5 * 1e8 = 5e7
  // product = 2.5e20 — overflows int64 without __int128
  BacktestConfig config;
  config.feeRate = 0.0;
  BacktestResult result(config);

  Fill buy;
  buy.orderId = 1;
  buy.symbol = 1;
  buy.side = Side::BUY;
  buy.price = Price::fromDouble(50000.0);
  buy.quantity = Quantity::fromDouble(0.5);
  buy.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(buy);

  Fill sell;
  sell.orderId = 2;
  sell.symbol = 1;
  sell.side = Side::SELL;
  sell.price = Price::fromDouble(51000.0);
  sell.quantity = Quantity::fromDouble(0.5);
  sell.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(sell);

  auto stats = result.computeStats();
  // PnL = (51000 - 50000) * 0.5 = 500
  EXPECT_NEAR(stats.totalPnl, 500.0, 0.01);
  EXPECT_EQ(stats.totalTrades, 1);
  EXPECT_EQ(stats.winningTrades, 1);
  EXPECT_NEAR(stats.finalCapital, 100500.0, 0.01);
}

TEST_F(BacktestTest, HighPriceShortPnlNoOverflow)
{
  BacktestConfig config;
  config.feeRate = 0.0;
  BacktestResult result(config);

  Fill sell;
  sell.orderId = 1;
  sell.symbol = 1;
  sell.side = Side::SELL;
  sell.price = Price::fromDouble(80000.0);
  sell.quantity = Quantity::fromDouble(1.0);
  sell.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(sell);

  Fill buy;
  buy.orderId = 2;
  buy.symbol = 1;
  buy.side = Side::BUY;
  buy.price = Price::fromDouble(75000.0);
  buy.quantity = Quantity::fromDouble(1.0);
  buy.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(buy);

  auto stats = result.computeStats();
  // Short PnL = (80000 - 75000) * 1.0 = 5000
  EXPECT_NEAR(stats.totalPnl, 5000.0, 0.01);
  EXPECT_EQ(stats.winningTrades, 1);
}

TEST_F(BacktestTest, HighPriceFeeNoOverflow)
{
  BacktestConfig config;
  config.feeRate = 0.001;  // 0.1%
  BacktestResult result(config);

  Fill buy;
  buy.orderId = 1;
  buy.symbol = 1;
  buy.side = Side::BUY;
  buy.price = Price::fromDouble(100000.0);
  buy.quantity = Quantity::fromDouble(2.0);
  buy.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(buy);

  Fill sell;
  sell.orderId = 2;
  sell.symbol = 1;
  sell.side = Side::SELL;
  sell.price = Price::fromDouble(100000.0);
  sell.quantity = Quantity::fromDouble(2.0);
  sell.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(sell);

  auto stats = result.computeStats();
  // Notional = 100000 * 2.0 = 200000 per fill
  // Fee per fill = 200000 * 0.001 = 200
  // Total fees = 200 + 200 = 400
  EXPECT_NEAR(stats.totalFees, 400.0, 1.0);
  EXPECT_NEAR(stats.totalPnl, 0.0, 0.01);
  EXPECT_NEAR(stats.netPnl, -400.0, 1.0);
}

TEST_F(BacktestTest, HighPriceWeightedAverageNoOverflow)
{
  // Add to position at two different high prices — tests weighted average calc
  BacktestConfig config;
  config.feeRate = 0.0;
  BacktestResult result(config);

  Fill buy1;
  buy1.orderId = 1;
  buy1.symbol = 1;
  buy1.side = Side::BUY;
  buy1.price = Price::fromDouble(50000.0);
  buy1.quantity = Quantity::fromDouble(1.0);
  buy1.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(buy1);

  Fill buy2;
  buy2.orderId = 2;
  buy2.symbol = 1;
  buy2.side = Side::BUY;
  buy2.price = Price::fromDouble(60000.0);
  buy2.quantity = Quantity::fromDouble(1.0);
  buy2.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(buy2);

  // Close at 58000: avg entry = 55000, PnL = (58000-55000)*2 = 6000
  Fill sell;
  sell.orderId = 3;
  sell.symbol = 1;
  sell.side = Side::SELL;
  sell.price = Price::fromDouble(58000.0);
  sell.quantity = Quantity::fromDouble(2.0);
  sell.timestampNs = UnixNanos::fromRaw(3000);
  result.recordFill(sell);

  auto stats = result.computeStats();
  EXPECT_NEAR(stats.totalPnl, 6000.0, 0.01);
  EXPECT_EQ(stats.totalTrades, 1);
  EXPECT_EQ(stats.winningTrades, 1);
}

namespace
{

constexpr int64_t kMillionCoins = 100'000'000'000'000;  // in raws

Fill rawFill(Side side, int64_t price, int64_t quantity)
{
  static OrderId nextId = 1;
  Fill fill;
  fill.orderId = nextId;
  fill.symbol = 1;
  fill.side = side;
  fill.price = Price::fromRaw(price);
  fill.quantity = Quantity::fromRaw(quantity);
  fill.timestampNs = UnixNanos::fromRaw(static_cast<int64_t>(nextId) * 1000);
  ++nextId;
  return fill;
}

Side otherSide(Side side) { return side == Side::BUY ? Side::SELL : Side::BUY; }

BacktestResult freeOfFees()
{
  BacktestConfig config;
  config.initialCapital = 1'000'000.0;
  config.feeRate = 0.0;
  return BacktestResult(config);
}

}  // namespace

// A million coins at 0.00001234, then a thousand times as many at 0.00001300:
// 1 * 1234 + 1000 * 1300 = 1001 * 1299 + 935.
TEST_F(BacktestTest, SmallFillsMoveTheEntryPriceOfACheapCoin)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    const int64_t sign = side == Side::BUY ? 1 : -1;
    BacktestResult result = freeOfFees();
    result.recordFill(rawFill(side, 1234, kMillionCoins));
    for (int i = 0; i < 1000; ++i)
    {
      result.recordFill(rawFill(side, 1300, kMillionCoins));
    }
    ASSERT_EQ(result.openPositions().size(), 1u);
    EXPECT_EQ(result.openPositions()[0].entryPrice.raw(), 1299);
    // Marked at the last fill: 1001 * 1300 - 1301234 = 66.
    EXPECT_EQ(result.openPositions()[0].unrealizedPnl.raw(), sign * 66'000'000);

    // 1001 * 2000 - 1301234 = 700766 raws for each million.
    result.recordFill(rawFill(otherSide(side), 2000, 1001 * kMillionCoins));
    ASSERT_EQ(result.trades().size(), 1u);
    EXPECT_EQ(result.trades()[0].side, side);
    EXPECT_EQ(result.trades()[0].entryPrice.raw(), 1299);
    EXPECT_EQ(result.trades()[0].pnl.raw(), sign * 700'766'000'000);
    EXPECT_DOUBLE_EQ(result.computeStats().totalPnl, static_cast<double>(sign) * 7007.66);
  }
}

// Four millions have cost 5134 for each, 2 more than 4 * 1283. What the
// shown price leaves out is shared out between the trades.
TEST_F(BacktestTest, PartsOfAPositionBringWhatOneCloseBrings)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    const int64_t sign = side == Side::BUY ? 1 : -1;
    BacktestResult inParts = freeOfFees();
    BacktestResult atOnce = freeOfFees();
    for (BacktestResult* result : {&inParts, &atOnce})
    {
      result->recordFill(rawFill(side, 1234, kMillionCoins));
      result->recordFill(rawFill(side, 1300, 3 * kMillionCoins));
    }

    atOnce.recordFill(rawFill(otherSide(side), 1300, 4 * kMillionCoins));
    ASSERT_EQ(atOnce.trades().size(), 1u);
    EXPECT_EQ(atOnce.trades()[0].pnl.raw(), sign * 66'000'000);

    inParts.recordFill(rawFill(otherSide(side), 1300, 2 * kMillionCoins));
    ASSERT_EQ(inParts.openPositions().size(), 1u);
    EXPECT_EQ(inParts.openPositions()[0].entryPrice.raw(), 1283);
    EXPECT_EQ(inParts.openPositions()[0].unrealizedPnl.raw(), sign * 33'000'000);
    inParts.recordFill(rawFill(otherSide(side), 1300, 2 * kMillionCoins));
    ASSERT_EQ(inParts.trades().size(), 2u);
    for (const TradeRecord& trade : inParts.trades())
    {
      EXPECT_EQ(trade.entryPrice.raw(), 1283);
      EXPECT_EQ(trade.pnl.raw(), sign * 33'000'000);
    }
  }
}

TEST_F(BacktestTest, AFlipOpensAtThePriceOfTheFillWithNothingLeftOver)
{
  BacktestResult result = freeOfFees();
  result.recordFill(rawFill(Side::BUY, 1234, kMillionCoins));
  result.recordFill(rawFill(Side::BUY, 1300, 3 * kMillionCoins));
  result.recordFill(rawFill(Side::SELL, 1300, 6 * kMillionCoins));
  ASSERT_EQ(result.trades().size(), 1u);
  EXPECT_EQ(result.trades()[0].pnl.raw(), 66'000'000);
  ASSERT_EQ(result.openPositions().size(), 1u);
  EXPECT_EQ(result.openPositions()[0].side, Side::SELL);
  EXPECT_EQ(result.openPositions()[0].entryPrice.raw(), 1300);
  EXPECT_EQ(result.openPositions()[0].unrealizedPnl.raw(), 0);

  // 2 * 1300 + 1301 = 3901, bought back at 1290, and two more are a long.
  result.recordFill(rawFill(Side::SELL, 1301, kMillionCoins));
  result.recordFill(rawFill(Side::BUY, 1290, 5 * kMillionCoins));
  ASSERT_EQ(result.trades().size(), 2u);
  EXPECT_EQ(result.trades()[1].side, Side::SELL);
  EXPECT_EQ(result.trades()[1].entryPrice.raw(), 1300);
  EXPECT_EQ(result.trades()[1].pnl.raw(), 31'000'000);
  // Each of them is as old as the fill that opened it, whatever was added.
  EXPECT_EQ(result.trades()[0].entryTimeNs, result.fills()[0].timestampNs);
  EXPECT_EQ(result.trades()[1].entryTimeNs, result.fills()[2].timestampNs);
  result.recordFill(rawFill(Side::SELL, 1290, 2 * kMillionCoins));
  EXPECT_EQ(result.trades()[2].pnl.raw(), 0);
}

#if LRVX_HAS_NATIVE_INT128

// The same fills with the sides changed over give the same trades with the
// opposite profit, and both are what the whole cost of the position says.
TEST_F(BacktestTest, TradesCountTheWholeCostForALongAndForAShort)
{
  for (const test_cost::FillSizes& sizes : test_cost::kFillSizes)
  {
    for (uint64_t seed = 1; seed <= 20; ++seed)
    {
      SCOPED_TRACE(std::string(sizes.name) + ", seed " + std::to_string(seed));
      std::mt19937_64 rng(seed);
      BacktestResult result = freeOfFees();
      BacktestResult mirror = freeOfFees();
      test_cost::PositionCost model;
      int64_t total = 0;
      UnixNanos opened{};
      for (int step = 0; step < 300; ++step)
      {
        const test_cost::CostFill next = test_cost::someFill(rng, sizes, model);
        const int64_t before = model.position();
        const int64_t entry = model.average();
        const bool closes = before != 0 && (before > 0) != (next.side == Side::BUY);
        const int64_t won = model.fill(next.side, next.price, next.quantity);
        total += won;
        const Fill fill = rawFill(next.side, next.price, next.quantity);
        Fill opposite = fill;
        opposite.side = otherSide(fill.side);
        result.recordFill(fill);
        mirror.recordFill(opposite);

        if (closes)
        {
          const TradeRecord& trade = result.trades().back();
          ASSERT_EQ(trade.side, before > 0 ? Side::BUY : Side::SELL) << "step " << step;
          ASSERT_EQ(trade.entryPrice.raw(), entry) << "step " << step;
          ASSERT_EQ(trade.quantity.raw(), std::min(std::abs(before), next.quantity))
              << "step " << step;
          ASSERT_EQ(trade.pnl.raw(), won) << "step " << step;
          ASSERT_EQ(mirror.trades().back().pnl.raw(), -won) << "step " << step;
          ASSERT_EQ(mirror.trades().back().entryPrice.raw(), entry) << "step " << step;
          ASSERT_EQ(trade.entryTimeNs, opened) << "step " << step;
          ASSERT_EQ(mirror.trades().back().entryTimeNs, opened) << "step " << step;
        }
        if (before == 0 || (before > 0) != (model.position() > 0))
        {
          opened = fill.timestampNs;
        }

        const int64_t mark = test_cost::somePrice(rng, sizes, next.price);
        const int64_t position = model.position();
        for (BacktestResult* each : {&result, &mirror})
        {
          SCOPED_TRACE(each == &result ? "as filled" : "mirrored");
          const int64_t sign = each == &result ? 1 : -1;
          each->markPrice(1, Price::fromRaw(mark));
          const std::vector<OpenPosition> open = each->openPositions();
          ASSERT_EQ(open.size(), position == 0 ? 0u : 1u) << "step " << step;
          if (position != 0)
          {
            ASSERT_EQ(open[0].side, sign * position > 0 ? Side::BUY : Side::SELL);
            ASSERT_EQ(open[0].quantity.raw(), std::abs(position)) << "step " << step;
            ASSERT_EQ(open[0].entryPrice.raw(), model.average()) << "step " << step;
            ASSERT_EQ(open[0].unrealizedPnl.raw(),
                      sign * model.profitOf(std::abs(position), mark))
                << "step " << step;
          }
        }
      }
      EXPECT_EQ(result.computeStats().totalPnl, Volume::fromRaw(total).toDouble());
      EXPECT_EQ(mirror.computeStats().totalPnl, Volume::fromRaw(-total).toDouble());
    }
  }
}

#endif  // LRVX_HAS_NATIVE_INT128

TEST_F(BacktestTest, HighPriceMultipleRoundTrips)
{
  // Multiple round trips at BTC prices — cumulative PnL
  BacktestConfig config;
  config.feeRate = 0.0;
  BacktestResult result(config);

  struct Trade
  {
    double entry;
    double exit;
  };
  std::vector<Trade> trades = {
      {50000.0, 52000.0},  // +2000
      {52000.0, 49000.0},  // -3000
      {49000.0, 55000.0},  // +6000
      {55000.0, 53000.0},  // -2000
      {53000.0, 60000.0},  // +7000
  };

  OrderId oid = 0;
  int64_t ts = 0;
  double expectedPnl = 0;

  for (const auto& [entry, exit] : trades)
  {
    Fill buy;
    buy.orderId = ++oid;
    buy.symbol = 1;
    buy.side = Side::BUY;
    buy.price = Price::fromDouble(entry);
    buy.quantity = Quantity::fromDouble(0.5);
    buy.timestampNs = UnixNanos::fromRaw(ts++);
    result.recordFill(buy);

    Fill sell;
    sell.orderId = ++oid;
    sell.symbol = 1;
    sell.side = Side::SELL;
    sell.price = Price::fromDouble(exit);
    sell.quantity = Quantity::fromDouble(0.5);
    sell.timestampNs = UnixNanos::fromRaw(ts++);
    result.recordFill(sell);

    expectedPnl += (exit - entry) * 0.5;
  }

  auto stats = result.computeStats();
  // Expected: (2000 - 3000 + 6000 - 2000 + 7000) * 0.5 = 5000
  EXPECT_NEAR(stats.totalPnl, expectedPnl, 0.01);
  EXPECT_EQ(stats.totalTrades, 5);
  EXPECT_EQ(stats.winningTrades, 3);
  EXPECT_EQ(stats.losingTrades, 2);
  EXPECT_NEAR(stats.winRate, 0.6, 0.001);
}

TEST_F(BacktestTest, ExtremePriceNoOverflow)
{
  // $150,000 BTC with 10 BTC — stress test
  // price_raw = 150000 * 1e8 = 1.5e13
  // qty_raw = 10 * 1e8 = 1e9
  // product = 1.5e22 — massively overflows int64 without __int128
  BacktestConfig config;
  config.feeRate = 0.0;
  BacktestResult result(config);

  Fill buy;
  buy.orderId = 1;
  buy.symbol = 1;
  buy.side = Side::BUY;
  buy.price = Price::fromDouble(150000.0);
  buy.quantity = Quantity::fromDouble(10.0);
  buy.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(buy);

  Fill sell;
  sell.orderId = 2;
  sell.symbol = 1;
  sell.side = Side::SELL;
  sell.price = Price::fromDouble(155000.0);
  sell.quantity = Quantity::fromDouble(10.0);
  sell.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(sell);

  auto stats = result.computeStats();
  // PnL = (155000 - 150000) * 10 = 50000
  EXPECT_NEAR(stats.totalPnl, 50000.0, 0.01);
  EXPECT_NEAR(stats.finalCapital, 150000.0, 0.01);
}
