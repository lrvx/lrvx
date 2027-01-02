/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A spot buy on Bybit pays its fee in the coin bought: of 1 BTC the account gets
 * 0.999. The private topics tell of it in two ways, execFee with feeCurrency for
 * one execution and cumFeeDetail for the order so far, and the two topics are not
 * ordered. Offline: frames in the shape of Bybit's documentation go into
 * handlePrivateMessage, and what reaches a position is read from a real bus.
 */

#include "lrvx-connectors/bybit/bybit_exchange_connector.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/live/runner.h>
#include <lrvx/log/atomic_logger.h>
#include <lrvx/position/multi_mode_position_tracker.h>
#include <lrvx/position/position_tracker.h>
#include <lrvx/strategy/strategy.h>

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr OrderId kOrder = (OrderId{1} << 32) + 1;

Quantity qty(double value) { return Quantity::fromDouble(value); }

struct Seen
{
  OrderEventStatus status;
  Quantity fill;
  Quantity fee;

  bool operator==(const Seen&) const = default;
};

std::ostream& operator<<(std::ostream& out, const Seen& s)
{
  return out << "{status " << static_cast<int>(s.status) << ", fill " << s.fill.toDouble()
             << ", fee " << s.fee.toDouble() << "}";
}

Seen part(double fill, double fee)
{
  return {OrderEventStatus::PARTIALLY_FILLED, qty(fill), qty(fee)};
}

Seen full(double fill, double fee) { return {OrderEventStatus::FILLED, qty(fill), qty(fee)}; }

class Listener final : public IOrderExecutionListener
{
 public:
  Listener() : IOrderExecutionListener(43) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    last = ev;
    if (ev.status == OrderEventStatus::FILLED || ev.status == OrderEventStatus::PARTIALLY_FILLED)
    {
      fills.push_back({ev.status, ev.fillQty, ev.baseFee});
    }
    if (runner)
    {
      runner->onOrderEvent(ev);
    }
  }

  std::vector<Seen> fills;
  OrderEvent last;
  Runner* runner{nullptr};
};

struct Venue
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  OrderExecutionBus orderBus;
  SymbolRegistry registry;
  Listener listener;
  MultiModePositionTracker net{44};
  PositionTracker lots{45};
  std::unique_ptr<BybitExchangeConnector> connector;

  Venue()
  {
    AtomicLoggerOptions logOpts;
    logOpts.directory =
        (std::filesystem::temp_directory_path() / "lrvx_bybit_coin_fee_logs").string();
    logOpts.basename = "coin_fee.log";
    std::filesystem::create_directories(logOpts.directory);

    BybitConfig cfg;
    cfg.privateEndpoint = "wss://unused.invalid";
    cfg.enablePrivate = true;
    connector = std::make_unique<BybitExchangeConnector>(
        cfg, &bookBus, &tradeBus, &orderBus, &registry, std::make_shared<AtomicLogger>(logOpts));
    orderBus.subscribe(&listener);
    orderBus.subscribe(&net);
    orderBus.subscribe(&lots);
    orderBus.start();
  }

  ~Venue() { orderBus.stop(); }

  void hear(const std::string& frame)
  {
    connector->handlePrivateMessage(frame);
    orderBus.flush();
  }

  // What both position trackers say, which is one number.
  double position()
  {
    EXPECT_EQ(net.getPosition(symbol()), lots.getPosition(symbol()));
    return net.getPosition(symbol()).toDouble();
  }

  SymbolId symbol() { return registry.getSymbolId("bybit", "BTCUSDT").value(); }
};

struct Execution
{
  const char* id{"e1"};
  const char* qty{"1"};
  const char* fee{"0.001"};
  const char* coin{"BTC"};
  const char* extra{"[]"};
  const char* side{"Buy"};
  const char* price{"100"};
  const char* category{"spot"};
  const char* orderId{"777"};
  const char* symbol{"BTCUSDT"};
};

std::string frame(const Execution& e)
{
  std::string s = R"({"topic":"execution","data":[{"category":")";
  s += std::string(e.category) + R"(","symbol":")" + e.symbol + R"(","execFee":")" + e.fee;
  s += std::string(R"(","execId":")") + e.id + R"(","execPrice":")" + e.price;
  s += std::string(R"(","execQty":")") + e.qty + R"(","execType":"Trade","orderId":")" + e.orderId;
  s += R"(","orderLinkId":")" + std::to_string(kOrder);
  s += R"(","orderType":"Limit","side":")";
  s += std::string(e.side) + R"(","execTime":"1672364174443","extraFees":)" + e.extra;
  s += std::string(R"(,"feeCurrency":")") + e.coin + R"("}]})";
  return s;
}

struct OrderFrame
{
  const char* status{"PartiallyFilled"};
  const char* filled{"1"};
  const char* fees{R"({"BTC":"0.001"})"};
  const char* average{"100"};
  const char* side{"Buy"};
  const char* category{"spot"};
  const char* orderId{"777"};
  const char* symbol{"BTCUSDT"};
};

std::string frame(const OrderFrame& o)
{
  std::string s = R"({"topic":"order","data":[{"category":")";
  s += std::string(o.category) + R"(","symbol":")" + o.symbol + R"(","orderId":")" + o.orderId;
  s += R"(","orderLinkId":")" + std::to_string(kOrder);
  s += std::string(R"(","side":")") + o.side + R"(","orderStatus":")" + o.status;
  s += std::string(R"(","price":"100","qty":"2","avgPrice":")") + o.average;
  s += std::string(R"(","cumExecQty":")") + o.filled;
  s += R"(","orderType":"Limit","updatedTime":"1672364262457","feeCurrency":"","cumFeeDetail":)";
  s += std::string(o.fees) + "}]}";
  return s;
}

}  // namespace

TEST(BybitCoinFee, AnExecutionTellsItsOwn)
{
  Venue v;
  v.hear(frame(Execution{}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0.001)}));
  EXPECT_DOUBLE_EQ(v.position(), 0.999);
  EXPECT_EQ(v.net.getAverageEntryPrice(v.symbol()), Price::fromDouble(100));
  EXPECT_EQ(v.lots.getAverageEntryPrice(v.symbol()), Price::fromDouble(100));
}

TEST(BybitCoinFee, AnOrderFrameTellsTheTotal)
{
  Venue v;
  v.hear(frame(OrderFrame{}));
  v.hear(frame(OrderFrame{.status = "Filled", .filled = "2", .fees = R"({"BTC":"0.0025"})"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0.001), full(1, 0.0015)}));
  EXPECT_DOUBLE_EQ(v.position(), 1.9975);
}

// Whichever topic is first, and with an execution told twice.
TEST(BybitCoinFee, IsCountedOnceAcrossTheTwoTopics)
{
  const std::string first = frame(Execution{});
  const std::string second = frame(Execution{.id = "e2", .fee = "0.002"});
  const std::string half = frame(OrderFrame{});
  const std::string whole =
      frame(OrderFrame{.status = "Filled", .filled = "2", .fees = R"({"BTC":"0.003"})"});
  for (const auto& frames : std::vector<std::vector<std::string>>{{first, half, second, whole},
                                                                  {half, first, whole, second},
                                                                  {first, second, half, whole},
                                                                  {half, whole, first, second},
                                                                  {whole, half, second, first},
                                                                  {first, whole, second, half},
                                                                  {second, whole, first, half},
                                                                  {first, first, second, second},
                                                                  {second, first, whole, whole}})
  {
    Venue v;
    for (const std::string& f : frames)
    {
      v.hear(f);
    }
    EXPECT_DOUBLE_EQ(v.position(), 1.997);
  }
}

// An execution the stream lost is made up for by the order topic.
TEST(BybitCoinFee, OfALostExecutionComesWithTheOrder)
{
  Venue v;
  v.hear(frame(Execution{.id = "e2", .fee = "0.002"}));
  v.hear(frame(OrderFrame{.status = "Filled", .filled = "2", .fees = R"({"BTC":"0.003"})"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0.002), full(1, 0.001)}));
}

TEST(BybitCoinFee, GoesOutWithTheFillBeforeTheEndOfTheOrder)
{
  for (const char* status : {"PartiallyFilledCanceled", "Cancelled"})
  {
    Venue v;
    v.hear(frame(OrderFrame{.status = status}));
    EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0.001)}));
    EXPECT_DOUBLE_EQ(v.position(), 0.999);
  }
}

// A maker with a negative fee rate is paid in the coin when it sells.
TEST(BybitCoinFee, ARebateIsAdded)
{
  Venue v;
  v.hear(frame(Execution{.fee = "-0.0005", .side = "Sell"}));
  v.hear(frame(OrderFrame{.filled = "2", .fees = R"({"BTC":"-0.0015"})", .side = "Sell"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, -0.0005), part(1, -0.001)}));
  EXPECT_DOUBLE_EQ(v.position(), -1.9985);
}

TEST(BybitCoinFee, InAnotherCurrencyChangesNothing)
{
  Venue v;
  v.hear(frame(Execution{.fee = "0.1", .coin = "USDT", .side = "Sell"}));
  v.hear(frame(Execution{.id = "e2", .fee = "0.1", .coin = "MNT"}));
  v.hear(frame(Execution{.id = "e3", .fee = "0.1", .coin = ""}));
  v.hear(frame(OrderFrame{.filled = "4", .fees = R"({"MNT":"0.2","USDT":"0.1"})"}));
  v.hear(frame(OrderFrame{.filled = "5", .fees = "{}"}));
  v.hear(frame(OrderFrame{.filled = "6", .fees = R"("")"}));
  for (const Seen& seen : v.listener.fills)
  {
    EXPECT_EQ(seen.fee, Quantity{});
  }
  EXPECT_EQ(v.listener.fills.size(), 6u);
}

// USDT is sold for USD, and the fee is in USD.
TEST(BybitCoinFee, InAQuoteCoinTheSymbolBeginsWithChangesNothing)
{
  for (const auto& [symbol, base, quote] :
       {std::array{"USDTUSD", "USDT", "USD"}, std::array{"USDCUSD", "USDC", "USD"},
        std::array{"EURCEUR", "EURC", "EUR"}})
  {
    SCOPED_TRACE(symbol);
    const std::string inQuote = std::string(R"({")") + quote + R"(":"0.05"})";
    const std::string inBase = std::string(R"({")") + base + R"(":"0.05"})";
    Venue sale;
    sale.hear(frame(Execution{.fee = "0.05", .coin = quote, .side = "Sell", .symbol = symbol}));
    sale.hear(frame(
        OrderFrame{.filled = "2", .fees = inQuote.c_str(), .side = "Sell", .symbol = symbol}));
    EXPECT_EQ(sale.listener.fills, (std::vector{part(1, 0), part(1, 0)}));

    Venue buy;
    buy.hear(frame(Execution{.fee = "0.02", .coin = base, .symbol = symbol}));
    buy.hear(frame(OrderFrame{.filled = "2", .fees = inBase.c_str(), .symbol = symbol}));
    EXPECT_EQ(buy.listener.fills, (std::vector{part(1, 0.02), part(1, 0.03)}));
  }
}

// An inverse contract has its fee in BTC too, and the position is in contracts.
TEST(BybitCoinFee, OfAContractChangesNothing)
{
  Venue v;
  v.hear(frame(Execution{.category = "inverse"}));
  v.hear(frame(OrderFrame{.filled = "2", .category = "inverse"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0), part(1, 0)}));
}

TEST(BybitCoinFee, TaxesInTheCoinCount)
{
  Venue v;
  v.hear(frame(Execution{
      .extra = R"([{"feeCoin":"BTC","feeType":"GST","subFeeType":"IND_GST","fee":"0.0002"},)"
               R"({"feeCoin":"USDT","feeType":"GST","subFeeType":"IND_GST","fee":"5"}])"}));
  v.hear(frame(Execution{.id = "e2", .extra = R"("")"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0.0012), part(1, 0.001)}));
}

TEST(BybitCoinFee, ToldOfAfterTheFillGoesOutAlone)
{
  Venue v;
  v.hear(frame(OrderFrame{.fees = "{}"}));
  v.hear(frame(Execution{}));
  v.hear(frame(OrderFrame{}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0), part(0, 0.001)}));
  EXPECT_DOUBLE_EQ(v.position(), 0.999);
}

// The order frame that ends the order is the last word about its fee.
TEST(BybitCoinFee, ToldOfWithTheEndGoesOutBeforeIt)
{
  Venue v;
  v.hear(frame(Execution{.fee = ""}));
  v.hear(frame(OrderFrame{.status = "Cancelled"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0), part(0, 0.001)}));
}

// A fill without a price is held, and its fee with it.
TEST(BybitCoinFee, WaitsWithAFillThatIsHeld)
{
  Venue v;
  v.hear(frame(OrderFrame{.average = "0"}));
  EXPECT_TRUE(v.listener.fills.empty());
  v.hear(frame(Execution{.price = "0"}));
  EXPECT_TRUE(v.listener.fills.empty());
  v.hear(frame(Execution{.id = "e2"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(2, 0.002)}));
}

// The end of the order has no price for it either.
TEST(BybitCoinFee, WaitsPastTheEndOfTheOrder)
{
  Venue v;
  v.hear(frame(OrderFrame{.status = "Cancelled", .average = "0"}));
  EXPECT_TRUE(v.listener.fills.empty());
  v.hear(frame(Execution{}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0.001)}));
}

// More digits than a quantity has: three fees of 0.000000004 are 0.00000001.
TEST(BybitCoinFee, IsRoundedForTheOrderAndNotForEachExecution)
{
  Venue v;
  for (const char* id : {"e1", "e2", "e3"})
  {
    v.hear(frame(Execution{.id = id, .fee = "0.000000004"}));
  }
  v.hear(frame(OrderFrame{.filled = "3", .fees = R"({"BTC":"0.00000002"})"}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0), part(1, 0.00000001), part(1, 0)}));
}

// The order has been replaced under the id it had when its fee becomes known.
TEST(BybitCoinFee, OfAnEarlierOrderStillCounts)
{
  Venue v;
  OrderTracker tracker;
  v.connector->setOrderTracker(&tracker);
  Order order{};
  order.id = kOrder;
  order.symbol = v.registry.registerSymbol("bybit", "BTCUSDT");
  order.quantity = qty(2);
  ASSERT_TRUE(tracker.onSubmitted(order, "777", std::to_string(kOrder)));
  v.hear(frame(OrderFrame{.fees = "{}"}));
  ASSERT_TRUE(tracker.onReplaced(kOrder, order, "778", std::to_string(kOrder) + "-1"));
  v.hear(frame(Execution{}));
  EXPECT_EQ(v.listener.fills, (std::vector{part(1, 0), part(0, 0.001)}));
  EXPECT_TRUE(v.listener.last.isOfEarlierOrder);
  EXPECT_EQ(v.position(), 0.999);
}

// Nothing trades when it comes, and the strategy reads the new position all the same.
TEST(BybitCoinFee, ToldOfLaterReachesTheContextOfTheStrategy)
{
  class Bot : public Strategy
  {
   public:
    using Strategy::ctx;
    using Strategy::Strategy;
  };

  Venue v;
  const SymbolId symbol = v.registry.registerSymbol("bybit", "BTCUSDT");
  Bot bot(1, symbol, v.registry);
  Runner runner;
  runner.addStrategy(bot);
  runner.start();
  v.listener.runner = &runner;
  v.hear(frame(Execution{.fee = ""}));
  EXPECT_EQ(bot.ctx(symbol).position, qty(1));
  v.hear(frame(OrderFrame{}));
  EXPECT_EQ(bot.ctx(symbol).position, qty(0.999));
  runner.stop();
}

// From the frame to the strategy, and out again at the venue's step.
TEST(BybitCoinFee, TheStrategyCanSellWhatItHasAndIsFlatThen)
{
  class Bot : public Strategy
  {
   public:
    using Strategy::Strategy;
    std::vector<std::pair<double, double>> heard;  // the fill, the position

   protected:
    void onSymbolFill(SymbolContext& ctx, const OrderEvent& ev) override
    {
      EXPECT_EQ(ctx.position, position(ctx.symbolId));
      heard.emplace_back(ev.fillQty.toDouble(), position(ctx.symbolId).toDouble());
    }
  };

  Venue v;
  const SymbolId symbol = v.registry.registerSymbol("bybit", "BTCUSDT");
  Bot bot(1, symbol, v.registry);
  v.registry.applyVenueLot(symbol, qty(0.01));  // a connector does so when it starts
  Runner runner;
  runner.addStrategy(bot);
  runner.start();
  v.listener.runner = &runner;

  v.hear(frame(Execution{}));
  v.hear(frame(Execution{
      .id = "e2", .qty = "0.99", .fee = "0.1", .coin = "USDT", .side = "Sell", .orderId = "778"}));
  runner.stop();
  EXPECT_EQ(bot.heard, (std::vector<std::pair<double, double>>{{1, 0.999}, {0.99, 0}}));
}
