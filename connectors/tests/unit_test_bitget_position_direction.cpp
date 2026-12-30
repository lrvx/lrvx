/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Which way an order moves a Bitget position, in the requests the executor
 * sends and in the events the private stream turns into fills.
 *
 * The venue spells direction differently in its two position modes
 * (https://www.bitget.com/api-doc/classic/contract/trade/Place-Order):
 *
 *   one-way   side is the side of the trade; reduceOnly=YES limits it
 *   hedge     side is the side of the position; tradeSide opens or closes it,
 *             so closing a long is side=buy, tradeSide=close
 *
 * Order::side is the side of the trade in both.
 */

#include "lrvx-connectors/bitget/authenticated_rest_client.h"
#include "lrvx-connectors/bitget/bitget_exchange_connector.h"
#include "lrvx-connectors/bitget/bitget_order_executor.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/atomic_logger.h>
#include <lrvx/position/multi_mode_position_tracker.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace lrvx;
using PositionMode = Bitget::PositionMode;

namespace
{

class FakeTransport final : public ITransport
{
 public:
  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)>) override
  {
    if (!url.ends_with("set-leverage"))
    {
      orders.emplace_back(body);
    }
    onSuccess(R"({"code":"00000","msg":"success","data":{"orderId":"BG-1"}})");
  }

  std::vector<std::string> orders;
};

class Events final : public IOrderExecutionListener
{
 public:
  Events() : IOrderExecutionListener(61) {}
  void onOrderEvent(const OrderEvent& ev) override
  {
    std::lock_guard lock(_m);
    _events.push_back(ev);
  }
  std::vector<OrderEvent> all()
  {
    std::lock_guard lock(_m);
    return _events;
  }

 private:
  std::mutex _m;
  std::vector<OrderEvent> _events;
};

struct ExecutorRig
{
  FakeTransport transport;
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  Events events;
  SymbolId sym;
  std::unique_ptr<BitgetOrderExecutorT<NoPolicies>> ex;

  explicit ExecutorRig(PositionMode mode)
  {
    SymbolInfo info;
    info.exchange = "bitget";
    info.symbol = "BTCUSDT";
    info.type = InstrumentType::Future;
    sym = registry.registerSymbol(info);

    Bitget::Params p;
    p.productType = "USDT-FUTURES";
    p.marginCoin = "USDT";
    p.marginMode = "crossed";
    p.positionMode = mode;
    ex = std::make_unique<BitgetOrderExecutorT<NoPolicies>>(
        std::make_unique<BitgetAuthenticatedRestClient>("k", "s", "p", "https://unused.invalid",
                                                        &transport),
        &registry, &tracker, p);
    bus.subscribe(&events);
    bus.start();
    ex->setOrderBus(&bus);
  }
  ~ExecutorRig() { bus.stop(); }

  Order order(OrderType type, Side side, bool reduceOnly, HoldSide holdSide) const
  {
    Order o;
    o.id = 7;
    o.symbol = sym;
    o.side = side;
    o.type = type;
    o.quantity = Quantity::fromDouble(1.0);
    if (type != OrderType::MARKET && type != OrderType::STOP_MARKET)
    {
      o.price = Price::fromDouble(60000.0);
    }
    if (type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT)
    {
      o.triggerPrice = Price::fromDouble(60000.0);
    }
    o.flags.reduceOnly = reduceOnly ? 1 : 0;
    o.flags.holdSide = static_cast<uint8_t>(holdSide);
    return o;
  }

  std::vector<OrderEvent> drain()
  {
    bus.flush();
    return events.all();
  }
};

// Every request an order can go out as: the plain endpoint, the plan endpoint,
// and the plain endpoint with a preset stop after the leverage is set.
struct Path
{
  const char* name;
  OrderType type;
  bool withLeverage;
};
constexpr Path kPaths[] = {{"market", OrderType::MARKET, false},
                           {"limit", OrderType::LIMIT, false},
                           {"stop market", OrderType::STOP_MARKET, false},
                           {"stop limit", OrderType::STOP_LIMIT, false},
                           {"market with leverage", OrderType::MARKET, true}};

void send(ExecutorRig& r, const Path& path, const Order& o)
{
  if (path.withLeverage)
  {
    r.ex->submitOrderWithLeverage(o, 10, 50000.0, 0.0);
  }
  else
  {
    r.ex->submitOrder(o);
  }
}

// The members of the request that say which way the order goes, as sent.
std::string direction(const std::string& body)
{
  std::string out;
  for (const char* key : {"side", "reduceOnly", "tradeSide", "posSide"})
  {
    const std::string member = "\"" + std::string(key) + "\":\"";
    for (size_t at = body.find(member); at != std::string::npos; at = body.find(member, at + 1))
    {
      const size_t from = at + member.size();
      out += std::string(out.empty() ? "" : " ") + key + "=" +
             body.substr(from, body.find('"', from) - from);
    }
  }
  return out;
}

struct Case
{
  Side side;
  bool reduceOnly;
  HoldSide holdSide;
  const char* want;
};

void expectDirections(PositionMode mode, const std::vector<Case>& cases)
{
  for (const Path& path : kPaths)
  {
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(path.name) + (c.side == Side::BUY ? " BUY" : " SELL") +
                   (c.reduceOnly ? " reduceOnly" : "") + " holdSide " +
                   std::to_string(static_cast<int>(c.holdSide)));
      ExecutorRig r(mode);
      send(r, path, r.order(path.type, c.side, c.reduceOnly, c.holdSide));
      ASSERT_EQ(r.transport.orders.size(), 1u);
      EXPECT_EQ(direction(r.transport.orders[0]), c.want) << r.transport.orders[0];
    }
  }
}

TEST(BitgetPositionDirection, OneWayRequestCarriesReduceOnly)
{
  expectDirections(PositionMode::OneWay,
                   {{Side::BUY, false, HoldSide::Unspecified, "side=buy"},
                    {Side::SELL, false, HoldSide::Unspecified, "side=sell"},
                    {Side::BUY, true, HoldSide::Unspecified, "side=buy reduceOnly=YES"},
                    {Side::SELL, true, HoldSide::Unspecified, "side=sell reduceOnly=YES"},
                    // There is one position: holdSide has nothing to choose.
                    {Side::SELL, true, HoldSide::Short, "side=sell reduceOnly=YES"},
                    {Side::BUY, false, HoldSide::Short, "side=buy"}});
}

TEST(BitgetPositionDirection, HedgeRequestNamesThePositionSide)
{
  expectDirections(PositionMode::Hedge,
                   {{Side::BUY, false, HoldSide::Unspecified, "side=buy tradeSide=open"},
                    {Side::SELL, false, HoldSide::Unspecified, "side=sell tradeSide=open"},
                    {Side::SELL, true, HoldSide::Unspecified, "side=buy tradeSide=close"},
                    {Side::BUY, true, HoldSide::Unspecified, "side=sell tradeSide=close"},
                    {Side::BUY, false, HoldSide::Long, "side=buy tradeSide=open posSide=long"},
                    {Side::SELL, false, HoldSide::Short, "side=sell tradeSide=open posSide=short"},
                    {Side::SELL, true, HoldSide::Long, "side=buy tradeSide=close posSide=long"},
                    {Side::BUY, true, HoldSide::Short, "side=sell tradeSide=close posSide=short"}});
}

// A BUY cannot open a short, and a reduceOnly SELL cannot reduce one. Sent as it
// is, the order would act on the position the strategy did not name.
TEST(BitgetPositionDirection, HedgeOrderNamingTheOtherPositionIsRefused)
{
  const Case cases[] = {{Side::BUY, false, HoldSide::Short, "a BUY opens a long"},
                        {Side::SELL, false, HoldSide::Long, "a BUY opens a long"},
                        {Side::SELL, true, HoldSide::Short, "a reduceOnly SELL closes a long"},
                        {Side::BUY, true, HoldSide::Long, "a reduceOnly SELL closes a long"}};
  for (const Path& path : kPaths)
  {
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(path.name) + ": " + c.want);
      ExecutorRig r(PositionMode::Hedge);
      send(r, path, r.order(path.type, c.side, c.reduceOnly, c.holdSide));
      EXPECT_TRUE(r.transport.orders.empty()) << r.transport.orders[0];
      const auto events = r.drain();
      ASSERT_EQ(events.size(), 1u);
      EXPECT_EQ(events[0].status, OrderEventStatus::REJECTED);
      EXPECT_EQ(events[0].order.id, 7u);
      EXPECT_NE(events[0].rejectReason.find("holdSide does not match"), std::string::npos)
          << events[0].rejectReason;
      EXPECT_NE(events[0].rejectReason.find(c.want), std::string::npos) << events[0].rejectReason;
    }
  }
}

struct StreamRig
{
  BookUpdateBus bookBus;
  TradeBus tradeBus;
  OrderExecutionBus orderBus;
  SymbolRegistry registry;
  std::unique_ptr<BitgetExchangeConnector> connector;
  Events events;
  MultiModePositionTracker net{62, PositionAggregationMode::NET};
  MultiModePositionTracker perSide{63, PositionAggregationMode::PER_SIDE};
  OrderId nextId{1};

  StreamRig()
  {
    const auto dir = std::filesystem::temp_directory_path() / "lrvx_bitget_direction_logs";
    std::filesystem::create_directories(dir);
    AtomicLoggerOptions log;
    log.directory = dir.string();
    log.basename = "bitget_direction.log";
    BitgetConfig cfg;
    cfg.publicEndpoint = cfg.privateEndpoint = "wss://unused.invalid";
    cfg.enablePrivate = true;
    cfg.symbols = {{"BTCUSDT", InstrumentType::Future, BitgetConfig::BookDepth::Depth5}};
    connector = std::make_unique<BitgetExchangeConnector>(
        cfg, &bookBus, &tradeBus, &orderBus, &registry, std::make_shared<AtomicLogger>(log));
    orderBus.subscribe(&events);
    orderBus.subscribe(&net);
    orderBus.subscribe(&perSide);
    orderBus.start();
  }
  ~StreamRig() { orderBus.stop(); }

  // One order filled whole. `fields` are the members that say which way it went.
  OrderEvent fill(const std::string& fields, const char* size = "1", const char* price = "60000")
  {
    const std::string id = std::to_string(nextId++);
    connector->handlePrivateMessage(
        R"({"action":"snapshot","arg":{"instType":"USDT-FUTURES","channel":"orders",)"
        R"("instId":"default"},"data":[{"instId":"BTCUSDT","orderId":"90)" +
        id + R"(","clientOid":")" + id + R"(","price":"0","size":")" + size +
        R"(","orderType":"market",)" + fields + R"(,"fillPrice":")" + price +
        R"(","baseVolume":")" + size + R"(","accBaseVolume":")" + size +
        R"(","status":"filled"}],"ts":1700000000000})");
    orderBus.flush();
    const auto all = events.all();
    return all.empty() ? OrderEvent{} : all.back();
  }
};

std::string hedge(const char* side, const char* tradeSide, const char* posSide)
{
  return std::string(R"("posMode":"hedge_mode","side":")") + side + R"(","tradeSide":")" +
         tradeSide + R"(","posSide":")" + posSide + R"(")";
}

TEST(BitgetPositionDirection, HedgeFillCarriesTheSideOfTheTrade)
{
  struct
  {
    std::string fields;
    Side side;
    bool closes;
    HoldSide holdSide;
  } const cases[] = {
      {hedge("buy", "open", "long"), Side::BUY, false, HoldSide::Long},
      {hedge("buy", "close", "long"), Side::SELL, true, HoldSide::Long},
      {hedge("sell", "open", "short"), Side::SELL, false, HoldSide::Short},
      {hedge("sell", "close", "short"), Side::BUY, true, HoldSide::Short},
      {hedge("buy", "burst_close_long", "long"), Side::SELL, true, HoldSide::Long},
      {hedge("sell", "reduce_close_short", "short"), Side::BUY, true, HoldSide::Short},
      // posSide is what names the position; side stands in when it is missing.
      {hedge("sell", "close", "long"), Side::SELL, true, HoldSide::Long},
      {hedge("buy", "close", "short"), Side::BUY, true, HoldSide::Short},
      {R"("posMode":"hedge_mode","side":"buy","tradeSide":"close")", Side::SELL, true,
       HoldSide::Long},
      {R"("posMode":"hedge_mode","side":"sell","tradeSide":"open")", Side::SELL, false,
       HoldSide::Short},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.fields);
    StreamRig r;
    const OrderEvent ev = r.fill(c.fields);
    ASSERT_EQ(ev.status, OrderEventStatus::FILLED);
    EXPECT_EQ(ev.order.side, c.side);
    EXPECT_EQ(ev.order.flags.reduceOnly != 0, c.closes);
    EXPECT_EQ(static_cast<HoldSide>(ev.order.flags.holdSide), c.holdSide);
    EXPECT_EQ(ev.fillQty, Quantity::fromDouble(1.0));
  }
}

TEST(BitgetPositionDirection, OneWayFillKeepsTheSideOfTheFrame)
{
  const std::string oneWay = R"("posMode":"one_way_mode","posSide":"net","reduceOnly":"yes",)";
  for (const std::string& mode : {oneWay, std::string{}})
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      const std::string name = side == Side::BUY ? "buy" : "sell";
      SCOPED_TRACE(mode + name);
      StreamRig r;
      const OrderEvent ev =
          r.fill(mode + R"("side":")" + name + R"(","tradeSide":")" + name + "\"");
      ASSERT_EQ(ev.status, OrderEventStatus::FILLED);
      EXPECT_EQ(ev.order.side, side);
      EXPECT_EQ(static_cast<HoldSide>(ev.order.flags.holdSide), HoldSide::Unspecified);
    }
  }
}

// Both positions open at once, then part of each closed: the trackers hold what
// the venue does.
TEST(BitgetPositionDirection, HedgePositionsAddUp)
{
  StreamRig r;
  const SymbolId sym = r.fill(hedge("buy", "open", "long"), "3").order.symbol;
  r.fill(hedge("sell", "open", "short"), "2");
  r.fill(hedge("buy", "close", "long"), "1", "61000");
  r.fill(hedge("sell", "close", "short"), "2", "59000");

  const auto perSide = r.perSide.snapshot(sym);
  EXPECT_EQ(perSide.longQty, Quantity::fromDouble(2.0));
  EXPECT_EQ(perSide.shortQty, Quantity{});
  // 1 x (61000 - 60000) on the long and 2 x (60000 - 59000) on the short.
  EXPECT_DOUBLE_EQ(perSide.realizedPnl.toDouble(), 3000.0);
  EXPECT_EQ(r.net.snapshot(sym).netQty(), Quantity::fromDouble(2.0));
}

}  // namespace
