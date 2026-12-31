/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The de-duplication half of the live-fill contract, tested twice over: on
 * FillWatermark directly, and through the Bitget connector on the case the
 * watermark exists for -- the venue re-pushing an order's current state after
 * a private resubscribe, which without it books the same fill a second time.
 *
 * The cross-topic case (Bybit announcing one execution on both private
 * topics) lives in unit_test_bybit_fill_contract.cpp; what is pinned here is
 * the component both connectors share and the repeat-push case no acceptance
 * test covers.
 */

#include "lrvx-connectors/bitget/bitget_exchange_connector.h"
#include "lrvx-connectors/execution/fill_watermark.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/log/atomic_logger.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

Quantity qty(double v) { return Quantity::fromDouble(v); }
Price px(double v) { return Price::fromDouble(v); }

std::string tempLogDir()
{
  auto dir = std::filesystem::temp_directory_path() / "lrvx_fill_watermark_logs";
  std::filesystem::create_directories(dir);
  return dir.string();
}

struct SeenFill
{
  OrderEventStatus dispatchedAs;
  double fillQty;
  double fillPrice;
};

class FillListener final : public IOrderExecutionListener
{
 public:
  FillListener() : IOrderExecutionListener(71) {}

  void onOrderPartiallyFilled(const Order&, Quantity fillQty, Price fillPrice) override
  {
    push({OrderEventStatus::PARTIALLY_FILLED, fillQty.toDouble(), fillPrice.toDouble()});
  }

  void onOrderFilled(const Order&, Quantity fillQty, Price fillPrice) override
  {
    push({OrderEventStatus::FILLED, fillQty.toDouble(), fillPrice.toDouble()});
  }

  std::vector<SeenFill> fills()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _fills;
  }

 private:
  void push(SeenFill f)
  {
    std::lock_guard<std::mutex> lk(_m);
    _fills.push_back(f);
  }

  std::mutex _m;
  std::vector<SeenFill> _fills;
};

std::string ordersFrame(const char* status, const char* fillPrice, const char* baseVolume,
                        const char* accBaseVolume)
{
  std::string s;
  s += R"({"action":"snapshot","arg":{"instType":"USDT-FUTURES","channel":"orders",)"
       R"("instId":"default"},"data":[{"instId":"BTCUSDT","orderId":"9001",)"
       R"("clientOid":"4242","price":"60000","size":"3","orderType":"limit","side":"buy",)"
       R"("fillPrice":")";
  s += fillPrice;
  s += R"(","tradeId":"7001","baseVolume":")";
  s += baseVolume;
  s += R"(","fillTime":"1700000000000","accBaseVolume":")";
  s += accBaseVolume;
  s += R"(","priceAvg":"60000","status":")";
  s += status;
  s += R"(","cTime":"1700000000000","uTime":"1700000000000"}],"ts":1700000000000})";
  return s;
}

struct BitgetFixture
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  OrderExecutionBus orderBus;
  SymbolRegistry registry;
  std::shared_ptr<AtomicLogger> logger;
  std::unique_ptr<BitgetExchangeConnector> connector;
  FillListener listener;

  explicit BitgetFixture(const char* logName)
  {
    AtomicLoggerOptions logOpts;
    logOpts.directory = tempLogDir();
    logOpts.basename = logName;
    logger = std::make_shared<AtomicLogger>(logOpts);

    BitgetConfig cfg;
    cfg.publicEndpoint = "wss://unused.invalid";
    cfg.privateEndpoint = "wss://unused.invalid";
    cfg.enablePrivate = true;
    cfg.symbols = {{"BTCUSDT", InstrumentType::Future, BitgetConfig::BookDepth::Depth5}};
    connector = std::make_unique<BitgetExchangeConnector>(cfg, &bookBus, &tradeBus, &orderBus,
                                                          &registry, logger);

    orderBus.subscribe(&listener);
    bookBus.start();
    tradeBus.start();
    orderBus.start();
  }

  ~BitgetFixture()
  {
    bookBus.stop();
    tradeBus.stop();
    orderBus.stop();
  }
};

}  // namespace

TEST(FillWatermark, ReportsOnlyWhatACumulativeTotalAdds)
{
  FillWatermark watermark;

  EXPECT_TRUE(watermark.reported(1).isZero());
  EXPECT_EQ(watermark.advance(1, qty(1.0)).toDouble(), 1.0);
  EXPECT_EQ(watermark.reported(1).toDouble(), 1.0);

  // The same total again -- the other channel reporting the same execution.
  EXPECT_TRUE(watermark.advance(1, qty(1.0)).isZero());
  EXPECT_EQ(watermark.advance(1, qty(3.0)).toDouble(), 2.0);

  // A total that went backwards is a stale frame, not a negative fill.
  EXPECT_TRUE(watermark.advance(1, qty(2.0)).isZero());
  EXPECT_EQ(watermark.reported(1).toDouble(), 3.0);
}

TEST(FillWatermark, OrdersAreIndependent)
{
  FillWatermark watermark;

  EXPECT_EQ(watermark.advance(1, qty(2.0)).toDouble(), 2.0);
  EXPECT_EQ(watermark.advance(2, qty(5.0)).toDouble(), 5.0);
  EXPECT_TRUE(watermark.advance(1, qty(2.0)).isZero());
  EXPECT_EQ(watermark.reported(2).toDouble(), 5.0);
}

// A completed order keeps its watermark, because the duplicate of the last
// fill arrives on the other channel after the terminal status. It is only the
// eviction window that ends.
TEST(FillWatermark, ACompletedOrderStillRejectsItsDuplicate)
{
  FillWatermark watermark;

  EXPECT_EQ(watermark.advance(7, qty(3.0)).toDouble(), 3.0);
  watermark.complete(7);
  watermark.complete(7);  // idempotent

  EXPECT_TRUE(watermark.advance(7, qty(3.0)).isZero())
      << "the terminal fill announced on a second channel must add nothing";
}

TEST(FillWatermark, EvictsCompletedOrdersOnceTheHistoryIsFull)
{
  FillWatermark watermark(2);

  for (OrderId id = 1; id <= 3; ++id)
  {
    EXPECT_EQ(watermark.advance(id, qty(1.0)).toDouble(), 1.0);
    watermark.complete(id);
  }

  // Order 1 fell out of the two-deep history; the two newest are still held.
  EXPECT_TRUE(watermark.reported(1).isZero());
  EXPECT_EQ(watermark.reported(2).toDouble(), 1.0);
  EXPECT_EQ(watermark.reported(3).toDouble(), 1.0);
}

// The order topic gives the average price of the whole order, so a new part is
// priced to make everything published average it.
TEST(FillWatermarkAverage, TheFirstQuantityIsPricedAtTheAverage)
{
  FillWatermark watermark;

  const auto first = watermark.advanceToAverage(1, qty(2.0), px(105.0));
  EXPECT_EQ(first.quantity, qty(2.0));
  EXPECT_EQ(first.price, px(105.0));
  EXPECT_EQ(watermark.reported(1), qty(2.0));
}

// The first quantity is not computed back from a total: 0.001 at 60010.12345678
// is 60.01012345 with the last digits cut off, and dividing it again gives
// another price.
TEST(FillWatermarkAverage, TheFirstPriceIsTheVenuesToTheLastDigit)
{
  struct Case
  {
    double quantity;
    double price;
  };
  for (const Case& c :
       {Case{0.001, 60010.12345678}, Case{3.0, 100.33333333}, Case{0.00000001, 0.12345678}})
  {
    SCOPED_TRACE(c.quantity);
    FillWatermark watermark;
    const auto first = watermark.advanceToAverage(1, qty(c.quantity), px(c.price));
    EXPECT_EQ(first.quantity, qty(c.quantity));
    EXPECT_EQ(first.price, px(c.price));
  }
}

TEST(FillWatermarkAverage, TheRestMakesUpTheAverage)
{
  FillWatermark watermark;

  EXPECT_EQ(watermark.advance(1, qty(1.0), px(100.0)), qty(1.0));
  const auto rest = watermark.advanceToAverage(1, qty(2.0), px(105.0));
  EXPECT_EQ(rest.quantity, qty(1.0));
  EXPECT_EQ(rest.price, px(110.0));
  EXPECT_EQ(watermark.reported(1), qty(2.0));
}

// Trades 1 at 100, 1 at 110, 2 at 95, 4 at 120, every one of them published
// either with its own price or from the average after it: 100, 105, 100, 110.
TEST(FillWatermarkAverage, BothFormsRememberWhatTheyPublished)
{
  struct Trade
  {
    double cumulative;
    double quantity;
    double price;
    double average;
  };
  const Trade trades[] = {{1, 1, 100, 100}, {2, 1, 110, 105}, {4, 2, 95, 100}, {8, 4, 120, 110}};

  for (unsigned fromAverage = 0; fromAverage < 16; ++fromAverage)
  {
    SCOPED_TRACE(fromAverage);
    FillWatermark watermark;
    for (unsigned i = 0; i < 4; ++i)
    {
      const Trade& t = trades[i];
      if (fromAverage & (1u << i))
      {
        const auto added = watermark.advanceToAverage(1, qty(t.cumulative), px(t.average));
        EXPECT_EQ(added.quantity, qty(t.quantity));
        EXPECT_EQ(added.price, px(t.price));
      }
      else
      {
        EXPECT_EQ(watermark.advance(1, qty(t.cumulative), px(t.price)), qty(t.quantity));
      }
    }
  }
}

TEST(FillWatermarkAverage, ATotalThatAddsNothingChangesNothing)
{
  FillWatermark watermark;
  EXPECT_EQ(watermark.advance(1, qty(2.0), px(100.0)), qty(2.0));

  for (const double cumulative : {2.0, 1.0, 0.0})
  {
    SCOPED_TRACE(cumulative);
    const auto added = watermark.advanceToAverage(1, qty(cumulative), px(500.0));
    EXPECT_TRUE(added.quantity.isZero());
    EXPECT_TRUE(added.price.isZero());
    EXPECT_TRUE(watermark.advance(1, qty(cumulative), px(500.0)).isZero());
    EXPECT_EQ(watermark.reported(1), qty(2.0));
  }

  // The prices of the repeats did not count: 2 at 100, then 4 at 105.
  EXPECT_EQ(watermark.advanceToAverage(1, qty(4.0), px(105.0)).price, px(110.0));
}

TEST(FillWatermarkAverage, ARestThatWouldNotBePositiveIsPricedAtTheAverage)
{
  // 1 at 100, then 2 in total: at an average of 40 the rest would be -20, at 50
  // it would be 0.
  for (const double average : {40.0, 50.0})
  {
    SCOPED_TRACE(average);
    FillWatermark watermark;
    watermark.advance(1, qty(1.0), px(100.0));
    const auto rest = watermark.advanceToAverage(1, qty(2.0), px(average));
    EXPECT_EQ(rest.quantity, qty(1.0));
    EXPECT_EQ(rest.price, px(average));
  }

  // The smallest positive rest is still a price: 1 at 100, 2 in total at an average of 50.00000001.
  FillWatermark watermark;
  watermark.advance(1, qty(1.0), px(100.0));
  EXPECT_EQ(watermark.advanceToAverage(1, qty(2.0), px(50.00000001)).price, px(0.00000002));
}

TEST(FillWatermarkAverage, OrdersAreIndependent)
{
  FillWatermark watermark;

  watermark.advance(1, qty(1.0), px(100.0));
  EXPECT_EQ(watermark.advanceToAverage(2, qty(2.0), px(105.0)).price, px(105.0));
  EXPECT_EQ(watermark.advanceToAverage(1, qty(2.0), px(105.0)).price, px(110.0));
}

TEST(FillWatermarkAverage, ACompletedOrderKeepsItsPrices)
{
  FillWatermark watermark;

  watermark.advance(1, qty(1.0), px(100.0));
  watermark.complete(1);
  EXPECT_EQ(watermark.advanceToAverage(1, qty(2.0), px(105.0)).price, px(110.0));
}

TEST(FillWatermarkAverage, LargeOrdersDoNotOverflow)
{
  FillWatermark watermark;

  // 1000 at about 100000: 400 at 100000, 600 at 100100.
  watermark.advance(1, qty(400.0), px(100000.0));
  const auto large = watermark.advanceToAverage(1, qty(1000.0), px(100060.0));
  EXPECT_EQ(large.quantity, qty(600.0));
  EXPECT_EQ(large.price, px(100100.0));

  // A billion at about 0.00001: 4e8 at 0.00001, 6e8 at 0.00002.
  watermark.advance(2, qty(4e8), px(0.00001));
  const auto many = watermark.advanceToAverage(2, qty(1e9), px(0.000016));
  EXPECT_EQ(many.quantity, qty(6e8));
  EXPECT_EQ(many.price, px(0.00002));

  // Many small steps to the same size: 1000 parts of 1 at 100000 and up.
  double notional = 0.0;
  for (int i = 1; i <= 1000; ++i)
  {
    const double price = 100000.0 + (i % 2);
    notional += price;
    const auto step = watermark.advanceToAverage(3, qty(i), px(notional / i));
    EXPECT_EQ(step.quantity, qty(1.0));
    ASSERT_NEAR(step.price.toDouble(), price, 0.0001) << "part " << i;
  }
}

// An average is a rounded number: 1, 1 and 1 at 100, 100 and 101 average
// 100.33333333.
TEST(FillWatermarkAverage, ARoundedAverageMovesTheRestOnlyByItsRounding)
{
  FillWatermark watermark;

  watermark.advance(1, qty(2.0), px(100.0));
  const auto rest = watermark.advanceToAverage(1, qty(3.0), px(100.33333333));
  EXPECT_EQ(rest.quantity, qty(1.0));
  EXPECT_NEAR(rest.price.toDouble(), 101.0, 3e-8);
}

// Bitget re-pushes an order's current state on every private resubscribe. The
// repeat carries the same accBaseVolume, so it must add nothing.
TEST(BitgetFillContractExtra, RepushedOrderStateDoesNotBookASecondFill)
{
  BitgetFixture f("bitget_repush.log");

  f.connector->handlePrivateMessage(ordersFrame("partially_filled", "60000", "1", "1"));
  f.connector->handlePrivateMessage(ordersFrame("partially_filled", "60000", "1", "1"));
  f.connector->handlePrivateMessage(ordersFrame("filled", "60010", "2", "3"));
  f.connector->handlePrivateMessage(ordersFrame("filled", "60010", "2", "3"));
  f.orderBus.flush();

  const auto fills = f.listener.fills();
  ASSERT_EQ(fills.size(), 2u) << "two executions were pushed twice each; the order's size is 3 and "
                                 "the bus must not deliver 6";
  EXPECT_EQ(fills[0].dispatchedAs, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_DOUBLE_EQ(fills[0].fillQty, 1.0);
  EXPECT_EQ(fills[1].dispatchedAs, OrderEventStatus::FILLED);
  EXPECT_DOUBLE_EQ(fills[1].fillQty, 2.0);
  EXPECT_DOUBLE_EQ(fills[1].fillPrice, 60010.0);
}

// complete() is called from a per-frame path, so the same order reaches it
// once per terminal frame the venue sends -- and venues re-push terminal state
// after a resubscribe. Only the first call may take a slot in the completion
// queue. If every call queued the order again, its own repeats would walk the
// history window forward and evict the entry the window exists to protect: the
// order would be forgotten while its duplicates are still arriving, which is
// exactly the double-booking the watermark is there to stop.
TEST(FillWatermark, RepeatedCompletionOfOneOrderTakesOneHistorySlot)
{
  constexpr size_t kHistory = 4;
  FillWatermark watermark(kHistory);

  EXPECT_EQ(watermark.advance(7, qty(3.0)).toDouble(), 3.0);

  // The venue re-pushes the terminal frame enough times to fill the window on
  // its own.
  for (size_t i = 0; i < kHistory + 1; ++i)
  {
    watermark.complete(7);
  }

  // One unrelated order completes. With one slot per order that is the second
  // entry in a four-deep queue and evicts nothing.
  EXPECT_EQ(watermark.advance(8, qty(1.0)).toDouble(), 1.0);
  watermark.complete(8);

  EXPECT_EQ(watermark.reported(7).toDouble(), 3.0)
      << "order 7 occupies one history slot however many times it completed; it must still be "
         "held after a single unrelated completion";
  EXPECT_TRUE(watermark.advance(7, qty(3.0)).isZero())
      << "and its late duplicate must still add nothing";
  EXPECT_EQ(watermark.reported(8).toDouble(), 1.0);
}

TEST(FillWatermark, OnlyTheFirstCompletionIsTheEnd)
{
  FillWatermark watermark;
  EXPECT_TRUE(watermark.complete(7));
  EXPECT_FALSE(watermark.complete(7));
  EXPECT_TRUE(watermark.complete(8));
}

TEST(FillWatermark, ExecutionsAddUpAndEachCountsOnce)
{
  FillWatermark watermark;
  EXPECT_EQ(watermark.addExecution(7, "a", qty(1.0)), qty(1.0));
  EXPECT_EQ(watermark.addExecution(7, "b", qty(2.0)), qty(3.0));
  EXPECT_EQ(watermark.addExecution(7, "a", qty(1.0)), qty(3.0));
  EXPECT_EQ(watermark.addExecution(8, "a", qty(5.0)), qty(5.0)) << "another order's";
  EXPECT_EQ(watermark.addExecution(7, "", qty(1.0)), qty(4.0));
  EXPECT_EQ(watermark.addExecution(7, "", qty(1.0)), qty(5.0)) << "no id to know a repeat by";
  EXPECT_TRUE(watermark.reported(7).isZero()) << "nothing was published";
}

TEST(FillWatermark, AnExpectedTotalIsReachedByWhatWasPublished)
{
  FillWatermark watermark;
  EXPECT_FALSE(watermark.reachedExpectedTotal(7)) << "an unknown order";
  watermark.advance(7, qty(1.0));
  EXPECT_FALSE(watermark.reachedExpectedTotal(7)) << "no total was named";

  watermark.expectTotal(7, qty(3.0));
  EXPECT_FALSE(watermark.reachedExpectedTotal(7));
  watermark.advance(7, qty(2.0));
  EXPECT_FALSE(watermark.reachedExpectedTotal(7));
  watermark.advance(7, qty(3.0));
  EXPECT_TRUE(watermark.reachedExpectedTotal(7));
}
