/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid executor on every asset class: first-dex perps, builder-dex
 * perps and spot pairs. The info side answers from trimmed venue fixtures
 * under hyperliquid/exec/: meta (BTC, ETH, ATOM), perpDexs (null, xyz, flx),
 * allPerpMetas (the first 3, 8 and 4 coins of those dexes), meta of dex xyz
 * (its first 8 coins) and spotMeta (8 pairs and their tokens). The exchange
 * side records what the signer is asked to sign.
 *
 * Offline: no network, no key, no signing.
 */

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_market.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"

#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/abstract_execution_listener.h>
#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_price_rule.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/abstract_logger.h>
#include <lrvx/net/abstract_transport.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace lrvx;

namespace
{

constexpr const char* kApiUrl = "https://api.example.test";

constexpr const char* kSigR = "0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e";
constexpr const char* kSigS = "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e";

constexpr const char* kSpotReduceOnly = "Reduce-only is invalid for spot trading.";
constexpr const char* kSpotTrigger = "Placing trigger orders is not enabled on spot trading yet.";
constexpr const char* kSpotTrailing =
    "Placing trailing stop orders is not enabled on spot trading yet.";
constexpr const char* kSpotNotSupported = "Spot not supported";

std::string readFixture(const std::string& name)
{
  const std::string path = std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/exec/" + name;
  std::ifstream in(path);
  EXPECT_TRUE(in.good()) << "missing fixture " << path;
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Exact decimals, no detour through double.
Price px(const char* text) { return *hl::Decimal{text}.price(); }
Quantity qty(const char* text) { return *hl::Decimal{text}.quantity(); }

bool contains(const std::string& s, std::string_view part)
{
  return s.find(part) != std::string::npos;
}

class NullLogger final : public ILogger
{
 public:
  void info(std::string_view) override {}
  void warn(std::string_view) override {}
  void error(std::string_view) override {}
};

class FakeSigner final : public hl::ISigner
{
 public:
  std::string address() const override { return "0x00000000000000000000000000000000000000aa"; }

  std::optional<hl::HlSig> signL1(std::string_view actionJson, uint64_t,
                                  std::optional<std::string_view>, std::optional<uint64_t>,
                                  bool) override
  {
    std::lock_guard lk(_m);
    actions.emplace_back(actionJson);
    return hl::HlSig{kSigR, kSigS, 28};
  }

  std::optional<hl::HlSig> signUserSigned(std::string_view, std::string_view,
                                          std::span<const hl::TypedField>) override
  {
    return std::nullopt;
  }

  std::vector<std::string> actions;

 private:
  std::mutex _m;
};

std::string actionType(const std::string& action)
{
  static const std::regex re(R"re(^\{"type":"([A-Za-z0-9]+)")re");
  std::smatch m;
  return std::regex_search(action, m, re) ? m[1].str() : std::string{};
}

std::string actionOf(const std::string& body)
{
  const std::string head = "{\"action\":";
  const auto end = body.find(",\"nonce\":");
  if (body.rfind(head, 0) != 0 || end == std::string::npos)
  {
    return "<malformed body: " + body + ">";
  }
  return body.substr(head.size(), end - head.size());
}

size_t countOf(const std::string& s, const std::string& needle)
{
  size_t n = 0;
  for (size_t at = s.find(needle); at != std::string::npos; at = s.find(needle, at + 1))
  {
    ++n;
  }
  return n;
}

std::string maskCloids(const std::string& s)
{
  static const std::regex cloid(R"("c":"0x[0-9a-f]{32}")");
  return std::regex_replace(s, cloid, R"("c":"CLOID")");
}

// The /exchange side: every order rests under a fresh oid from 1000 up, every
// cancel succeeds, a TWAP runs as 4242 and is cancelled, anything else is a
// plain success.
class ExchangeTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)>) override
  {
    const std::string action = actionOf(std::string{body});
    actions.push_back(action);
    const std::string type = actionType(action);
    if (type == "order")
    {
      std::string statuses;
      const size_t n = countOf(action, "{\"a\":");
      for (size_t i = 0; i < n; ++i)
      {
        statuses += (i ? "," : "");
        statuses += "{\"resting\":{\"oid\":" + std::to_string(nextOid++) + "}}";
      }
      onSuccess(R"({"status":"ok","response":{"type":"order","data":{"statuses":[)" + statuses +
                "]}}}");
      return;
    }
    if (type == "cancel")
    {
      onSuccess(R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})");
      return;
    }
    if (type == "twapOrder")
    {
      onSuccess(
          R"({"status":"ok","response":{"type":"twapOrder","data":{"status":{"running":{"twapId":4242}}}}})");
      return;
    }
    if (type == "twapCancel")
    {
      onSuccess(R"({"status":"ok","response":{"type":"twapCancel","data":{"status":"success"}}})");
      return;
    }
    onSuccess(R"({"status":"ok","response":{"type":"default"}})");
  }

  std::vector<std::string> ofType(std::string_view type) const
  {
    std::vector<std::string> out;
    for (const auto& a : actions)
    {
      if (actionType(a) == type)
      {
        out.push_back(a);
      }
    }
    return out;
  }

  std::vector<std::string> actions;
  uint64_t nextOid{1000};
};

// The /info side: answers each metadata request from its fixture. A type can
// be made to fail a number of times (-1: always) with the venue's HTTP error.
class InfoTransport final : public ITransport
{
 public:
  InfoTransport()
  {
    answers["meta"] = readFixture("meta.json");
    answers["perpDexs"] = readFixture("perpDexs.json");
    answers["allPerpMetas"] = readFixture("allPerpMetas.json");
    answers["spotMeta"] = readFixture("spotMeta.json");
  }

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    urls.emplace_back(url);
    bodies.emplace_back(body);
    static const std::regex re(R"re(^\{"type":"([A-Za-z0-9]+)"\}$)re");
    std::smatch m;
    const std::string text{body};
    const std::string type = std::regex_search(text, m, re) ? m[1].str() : std::string{};
    auto fail = failures.find(type);
    if (fail != failures.end() && fail->second != 0)
    {
      if (fail->second > 0)
      {
        --fail->second;
      }
      onError("HTTP 502: bad gateway");
      return;
    }
    auto it = answers.find(type);
    if (it == answers.end())
    {
      onError("HTTP 422: Failed to deserialize the JSON body into the target type");
      return;
    }
    onSuccess(it->second);
  }

  size_t count(const std::string& body) const
  {
    return static_cast<size_t>(std::count(bodies.begin(), bodies.end(), body));
  }

  std::map<std::string, std::string> answers;
  std::map<std::string, int> failures;
  std::vector<std::string> urls;
  std::vector<std::string> bodies;
};

class EventLog final : public IOrderExecutionListener
{
 public:
  EventLog() : IOrderExecutionListener(37) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    std::lock_guard<std::mutex> lk(_m);
    _events.push_back(ev);
  }

  std::vector<OrderEvent> events()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _events;
  }

 private:
  std::mutex _m;
  std::vector<OrderEvent> _events;
};

constexpr const char* kMeta = R"({"type":"meta"})";
constexpr const char* kPerpDexs = R"({"type":"perpDexs"})";
constexpr const char* kAllPerpMetas = R"({"type":"allPerpMetas"})";
constexpr const char* kSpotMeta = R"({"type":"spotMeta"})";

struct Harness
{
  std::shared_ptr<ExchangeTransport> exchangeTransport{std::make_shared<ExchangeTransport>()};
  std::shared_ptr<InfoTransport> infoTransport{std::make_shared<InfoTransport>()};
  std::shared_ptr<FakeSigner> signer{std::make_shared<FakeSigner>()};
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  EventLog log;
  std::unique_ptr<HyperliquidOrderExecutor> executor;

  // `prepare` runs before construction, to change what the info side answers;
  // `configure` adds to the executor's options.
  explicit Harness(HyperliquidAssetClasses classes = HyperliquidAssetClasses::all(),
                   const std::function<void(InfoTransport&)>& prepare = {},
                   const std::function<void(HyperliquidExecutorOptions&)>& configure = {})
  {
    if (prepare)
    {
      prepare(*infoTransport);
    }
    HyperliquidExecutorOptions options;
    options.assetClasses = classes;
    if (configure)
    {
      configure(options);
    }
    auto exchange = std::make_shared<hl::ExchangeClient>(exchangeTransport, kApiUrl, signer, true);
    auto info = std::make_shared<hl::InfoClient>(infoTransport, kApiUrl);
    executor = std::make_unique<HyperliquidOrderExecutor>(
        exchange, info, &registry, &tracker, std::make_shared<NullLogger>(), std::move(options));
    bus.subscribe(&log);
    bus.start();
    executor->setOrderBus(&bus);
  }

  ~Harness() { bus.stop(); }

  SymbolId sym(const std::string& name)
  {
    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = name;
    info.type = (name.find('/') != std::string::npos || name.starts_with("@"))
                    ? InstrumentType::Spot
                    : InstrumentType::Future;
    return registry.registerSymbol(info);
  }

  std::vector<OrderEvent> eventsFor(OrderId id)
  {
    bus.flush();
    std::vector<OrderEvent> out;
    for (const auto& e : log.events())
    {
      if (e.order.id == id)
      {
        out.push_back(e);
      }
    }
    return out;
  }

  // The one event of an order, which must be a rejection; its reason.
  std::string rejection(OrderId id)
  {
    const auto evs = eventsFor(id);
    EXPECT_EQ(evs.size(), 1u) << "order " << id;
    if (evs.empty())
    {
      return "<no event>";
    }
    EXPECT_TRUE(evs[0].status == OrderEventStatus::REJECTED ||
                evs[0].status == OrderEventStatus::REPLACE_REJECTED)
        << "order " << id << " status " << static_cast<int>(evs[0].status);
    return evs[0].rejectReason;
  }

  OrderEventStatus lastStatus(OrderId id)
  {
    const auto evs = eventsFor(id);
    return evs.empty() ? OrderEventStatus::NEW : evs.back().status;
  }

  // The masked orders of the last order action signed.
  std::string lastOrderAction() const
  {
    const auto orders = exchangeTransport->ofType("order");
    return orders.empty() ? std::string{"<no order action>"} : maskCloids(orders.back());
  }

  size_t signedCount() const { return signer->actions.size(); }
};

Order limit(OrderId id, SymbolId sym, Side side, const char* price, const char* size)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(size);
  o.timeInForce = TimeInForce::GTC;
  return o;
}

Order market(OrderId id, SymbolId sym, Side side, const char* price, const char* size)
{
  Order o = limit(id, sym, side, price, size);
  o.type = OrderType::MARKET;
  o.timeInForce = TimeInForce::IOC;
  return o;
}

Order reduceOnly(Order o)
{
  o.flags.reduceOnly = 1;
  return o;
}

Order trigger(OrderId id, SymbolId sym, OrderType type, const char* triggerPx, const char* size)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = Side::SELL;
  o.type = type;
  o.triggerPrice = px(triggerPx);
  o.price = px(triggerPx);
  o.quantity = qty(size);
  return o;
}

std::string orderAction(const std::string& orders, const std::string& grouping = "\"na\"")
{
  return R"({"type":"order","orders":[)" + orders + R"(],"grouping":)" + grouping + "}";
}

std::string wire(int asset, bool isBuy, const char* price, const char* size, bool reduce = false,
                 const char* tif = "Gtc")
{
  return R"({"a":)" + std::to_string(asset) + R"(,"b":)" + (isBuy ? "true" : "false") +
         R"(,"p":")" + price + R"(","s":")" + size + R"(","r":)" + (reduce ? "true" : "false") +
         R"(,"t":{"limit":{"tif":")" + tif + R"("}},"c":"CLOID"})";
}

struct ResultRecord
{
  int calls{0};
  bool ok{false};
  std::string detail;

  HyperliquidOrderExecutor::ResultCallback callback()
  {
    return [this](bool isOk, const std::string& d)
    {
      ++calls;
      ok = isOk;
      detail = d;
    };
  }
};

struct TwapRecord
{
  int calls{0};
  hl::Result<uint64_t> result;

  HyperliquidOrderExecutor::TwapCallback callback()
  {
    return [this](hl::Result<uint64_t> r)
    {
      ++calls;
      result = std::move(r);
    };
  }
};

HyperliquidTwapRequest twap(SymbolId sym, const char* size, bool reduce)
{
  HyperliquidTwapRequest r;
  r.symbol = sym;
  r.side = Side::BUY;
  r.quantity = qty(size);
  r.reduceOnly = reduce;
  r.minutes = 30;
  r.randomize = false;
  return r;
}

}  // namespace

TEST(HyperliquidExecutorAssetClasses, EveryEnabledClassIsReadThroughTheInfoClientOnceEach)
{
  Harness h;
  EXPECT_EQ(h.infoTransport->bodies.size(), 4u);
  EXPECT_EQ(h.infoTransport->count(kMeta), 1u);
  EXPECT_EQ(h.infoTransport->count(kPerpDexs), 1u);
  EXPECT_EQ(h.infoTransport->count(kAllPerpMetas), 1u);
  EXPECT_EQ(h.infoTransport->count(kSpotMeta), 1u);
  for (const auto& url : h.infoTransport->urls)
  {
    EXPECT_EQ(url, std::string(kApiUrl) + "/info");
  }
  EXPECT_TRUE(h.executor->assetsLoaded());
  for (auto c : {HyperliquidAssetClass::Perp, HyperliquidAssetClass::BuilderPerp,
                 HyperliquidAssetClass::Spot})
  {
    EXPECT_TRUE(h.executor->assetsLoaded(c)) << static_cast<int>(c);
    EXPECT_EQ(h.executor->assetLoadError(c), "") << static_cast<int>(c);
  }
  EXPECT_EQ(h.signedCount(), 0u);
}

TEST(HyperliquidExecutorAssetClasses, DefaultOptionsReadMetaOnlyAndRefuseOtherClassesUnasked)
{
  Harness h(HyperliquidAssetClasses{});
  ASSERT_EQ(h.infoTransport->bodies.size(), 1u);
  EXPECT_EQ(h.infoTransport->bodies[0], kMeta);
  EXPECT_TRUE(h.executor->assetsLoaded());
  EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::Perp));
  EXPECT_FALSE(h.executor->assetsLoaded(HyperliquidAssetClass::Spot));
  EXPECT_FALSE(h.executor->assetsLoaded(HyperliquidAssetClass::BuilderPerp));
  EXPECT_EQ(h.executor->assetLoadError(HyperliquidAssetClass::Spot), "not enabled");
  EXPECT_EQ(h.executor->assetLoadError(HyperliquidAssetClass::BuilderPerp), "not enabled");

  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  h.executor->submitOrder(limit(2, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.0123"));
  const std::string spot = h.rejection(1);
  EXPECT_TRUE(contains(spot, "PURR/USDC")) << spot;
  EXPECT_TRUE(contains(spot, "not enabled")) << spot;
  EXPECT_TRUE(contains(spot, "assetClasses")) << spot;
  const std::string builder = h.rejection(2);
  EXPECT_TRUE(contains(builder, "xyz:XYZ100")) << builder;
  EXPECT_TRUE(contains(builder, "not enabled")) << builder;
  EXPECT_EQ(h.infoTransport->bodies.size(), 1u) << "a class not enabled is never fetched";
  EXPECT_EQ(h.signedCount(), 0u);

  h.executor->submitOrder(limit(3, h.sym("ATOM"), Side::BUY, "5.123", "12.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(2, true, "5.123", "12.5")));
}

TEST(HyperliquidExecutorAssetClasses, PerpOfTheFirstDexKeepsItsIndexInMeta)
{
  Harness h;
  h.executor->submitOrder(limit(1, h.sym("ATOM"), Side::BUY, "5.123", "12.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(2, true, "5.123", "12.5")));
  h.executor->submitOrder(limit(2, h.sym("BTC"), Side::SELL, "61234", "0.00123"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(0, false, "61234", "0.00123")));
}

TEST(HyperliquidExecutorAssetClasses, BuilderDexPerpIsNumberedByDexIndexAndIndexInItsMeta)
{
  Harness h;
  // xyz is dex 1 in perpDexs, flx dex 2.
  h.executor->submitOrder(limit(1, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.0123"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110000, true, "2457.3", "0.0123")));
  h.executor->submitOrder(limit(2, h.sym("xyz:GOLD"), Side::SELL, "4123.5", "0.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110003, false, "4123.5", "0.5")));
  h.executor->submitOrder(limit(3, h.sym("xyz:TSLA"), Side::BUY, "412.35", "1.25"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110001, true, "412.35", "1.25")));
  // Every coin of flx is delisted in the fixture, so dex 2 is checked
  // through leverage, which a delisted coin still takes.
  h.executor->setLeverage(h.sym("flx:TSLA"), 3, false);
  h.executor->setLeverage(h.sym("flx:COIN"), 3, false);
  const auto lev = h.exchangeTransport->ofType("updateLeverage");
  ASSERT_EQ(lev.size(), 2u);
  EXPECT_EQ(lev[0], R"({"type":"updateLeverage","asset":120000,"isCross":false,"leverage":3})");
  EXPECT_EQ(lev[1], R"({"type":"updateLeverage","asset":120003,"isCross":false,"leverage":3})");
}

// allPerpMetas lists a dex's universe in the order the dex's own `meta` does:
// every coin of dex xyz's meta goes out as 110000 + its index there.
TEST(HyperliquidExecutorAssetClasses, BuilderDexAssetIdsMatchTheDexsOwnMeta)
{
  Harness h;
  auto meta = hl::parse<hl::PerpMeta>(readFixture("meta_xyz.json"));
  ASSERT_TRUE(meta) << meta.error;
  ASSERT_EQ(meta.value.universe.size(), 8u);
  OrderId id = 1;
  for (size_t i = 0; i < meta.value.universe.size(); ++i, ++id)
  {
    const auto& coin = meta.value.universe[i].name;
    h.executor->submitOrder(limit(id, h.sym(coin), Side::BUY, "100", "1"));
    EXPECT_EQ(h.lastOrderAction(),
              orderAction(wire(hl::builderPerpAssetId(1, static_cast<int>(i)), true, "100", "1")))
        << coin;
  }
}

TEST(HyperliquidExecutorAssetClasses, SpotPairIsNumberedBySpotIndexAndSizedByItsBaseToken)
{
  Harness h;
  // PURR (szDecimals 0) / USDC: the canonical pair, coin "PURR/USDC".
  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "4.5342", "5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10000, true, "4.5342", "5")));
  // HYPE (szDecimals 2) / USDC is pair @107, by its coin and by token names.
  h.executor->submitOrder(limit(2, h.sym("@107"), Side::BUY, "35.123", "1.25"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10107, true, "35.123", "1.25")));
  h.executor->submitOrder(limit(3, h.sym("HYPE/USDC"), Side::SELL, "35.123", "1.25"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10107, false, "35.123", "1.25")));
  // The same base against other quotes.
  h.executor->submitOrder(limit(4, h.sym("HYPE/USDT0"), Side::BUY, "35.1", "0.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10207, true, "35.1", "0.5")));
  h.executor->submitOrder(limit(5, h.sym("HYPE/USDH"), Side::BUY, "35.1", "0.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10232, true, "35.1", "0.5")));
  // UBTC (szDecimals 5).
  h.executor->submitOrder(limit(6, h.sym("UBTC/USDC"), Side::BUY, "97123", "0.00012"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10142, true, "97123", "0.00012")));
  // RANK/USDC is @73, whose index is not its position in spotMeta's universe.
  h.executor->submitOrder(limit(7, h.sym("RANK/USDC"), Side::BUY, "0.012345", "10.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10073, true, "0.012345", "10.5")));
  h.executor->submitOrder(limit(8, h.sym("@73"), Side::BUY, "0.012345", "10.5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10073, true, "0.012345", "10.5")));
}

TEST(HyperliquidExecutorAssetClasses, EverySpotPairOfTheAnswerGoesOutAs10000PlusItsIndex)
{
  Harness h;
  auto meta = hl::parse<hl::SpotMeta>(readFixture("spotMeta.json"));
  ASSERT_TRUE(meta) << meta.error;
  OrderId id = 1;
  for (const auto& pair : meta.value.universe)
  {
    h.executor->submitOrder(limit(id++, h.sym(pair.name), Side::BUY, "10", "1"));
    EXPECT_EQ(h.lastOrderAction(), orderAction(wire(hl::spotAssetId(pair.index), true, "10", "1")))
        << pair.name;
  }
}

TEST(HyperliquidExecutorAssetClasses, SpotSizeFollowsTheBaseTokensSzDecimals)
{
  Harness h;
  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "4.5", "5.5"));
  EXPECT_EQ(h.rejection(1), kRejectQuantityOffLot);
  h.executor->submitOrder(limit(2, h.sym("HYPE/USDC"), Side::BUY, "35.1", "1.255"));
  EXPECT_EQ(h.rejection(2), kRejectQuantityOffLot);
  EXPECT_EQ(h.signedCount(), 0u);
}

// 0.0001234 is a valid spot price at szDecimals 0 or 1, not above 2
// (8 - szDecimals decimals). A perp allows 6 - szDecimals.
TEST(HyperliquidExecutorAssetClasses, SpotPricesMayHaveEightMinusSzDecimalsDecimals)
{
  Harness h;
  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "0.0001234", "100000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10000, true, "0.0001234", "100000")));
  h.executor->submitOrder(limit(2, h.sym("@1"), Side::BUY, "0.0001234", "100000"));
  EXPECT_EQ(h.rejection(2), kRejectPriceOffTick);

  // szDecimals 2 everywhere: 6 decimals on spot, 4 on either kind of perp.
  h.executor->submitOrder(limit(3, h.sym("HYPE/USDC"), Side::BUY, "0.012345", "1000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10107, true, "0.012345", "1000")));
  h.executor->submitOrder(limit(4, h.sym("ATOM"), Side::BUY, "0.012345", "1000"));
  EXPECT_EQ(h.rejection(4), kRejectPriceOffTick);
  h.executor->submitOrder(limit(5, h.sym("xyz:INTC"), Side::BUY, "0.012345", "1000"));
  EXPECT_EQ(h.rejection(5), kRejectPriceOffTick);
  h.executor->submitOrder(limit(6, h.sym("ATOM"), Side::BUY, "0.0123", "1000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(2, true, "0.0123", "1000")));
  h.executor->submitOrder(limit(7, h.sym("xyz:INTC"), Side::BUY, "0.0123", "1000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110005, true, "0.0123", "1000")));

  // UBTC (szDecimals 5) allows 3 decimals.
  h.executor->submitOrder(limit(8, h.sym("UBTC/USDC"), Side::BUY, "1.2345", "1"));
  EXPECT_EQ(h.rejection(8), kRejectPriceOffTick);
  h.executor->submitOrder(limit(9, h.sym("UBTC/USDC"), Side::BUY, "1.234", "1"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10142, true, "1.234", "1")));
}

// A market order's IOC limit is moved onto the grid of its class, up for a
// buy: 5 significant figures, then the class's decimals.
TEST(HyperliquidExecutorAssetClasses, MarketLimitIsSnappedToTheGridOfItsClass)
{
  Harness h;
  h.executor->submitOrder(market(1, h.sym("PURR/USDC"), Side::BUY, "0.00123456", "100000"));
  EXPECT_EQ(h.lastOrderAction(),
            orderAction(wire(10000, true, "0.0012346", "100000", false, "Ioc")));
  h.executor->submitOrder(market(2, h.sym("HYPE/USDC"), Side::BUY, "0.00123456", "1000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10107, true, "0.001235", "1000", false, "Ioc")));
  h.executor->submitOrder(market(3, h.sym("ATOM"), Side::BUY, "0.00123456", "1000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(2, true, "0.0013", "1000", false, "Ioc")));
  h.executor->submitOrder(market(4, h.sym("xyz:INTC"), Side::BUY, "0.00123456", "1000"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110005, true, "0.0013", "1000", false, "Ioc")));
}

TEST(HyperliquidExecutorAssetClasses, ReduceOnlyOnSpotIsRefusedLocally)
{
  Harness h;
  const SymbolId purr = h.sym("PURR/USDC");
  h.executor->submitOrder(reduceOnly(limit(1, purr, Side::SELL, "4.6", "5")));
  const std::string reason = h.rejection(1);
  EXPECT_TRUE(contains(reason, kSpotReduceOnly)) << reason;
  EXPECT_TRUE(contains(reason, "PURR/USDC")) << reason;
  EXPECT_EQ(h.signedCount(), 0u);

  // In a batch only that leg is refused.
  const std::vector<Order> batch{reduceOnly(limit(2, purr, Side::SELL, "4.6", "5")),
                                 limit(3, purr, Side::BUY, "4.5", "5"),
                                 reduceOnly(limit(4, h.sym("BTC"), Side::SELL, "61234", "0.001"))};
  h.executor->submitOrders(batch);
  EXPECT_TRUE(contains(h.rejection(2), kSpotReduceOnly));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10000, true, "4.5", "5") + "," +
                                             wire(0, false, "61234", "0.001", true)));

  // A perp of a builder dex takes reduce-only as any perp does.
  h.executor->submitOrder(reduceOnly(limit(5, h.sym("xyz:XYZ100"), Side::SELL, "2457.3", "0.01")));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110000, false, "2457.3", "0.01", true)));
}

TEST(HyperliquidExecutorAssetClasses, TriggerAndTrailingOrdersOnSpotAreRefusedLocally)
{
  Harness h;
  const SymbolId purr = h.sym("PURR/USDC");
  const SymbolId hype = h.sym("@107");
  h.executor->submitOrder(trigger(1, purr, OrderType::STOP_MARKET, "4", "5"));
  h.executor->submitOrder(trigger(2, purr, OrderType::STOP_LIMIT, "4", "5"));
  h.executor->submitOrder(trigger(3, hype, OrderType::TAKE_PROFIT_MARKET, "40", "1"));
  h.executor->submitOrder(trigger(4, hype, OrderType::TAKE_PROFIT_LIMIT, "40", "1"));
  for (OrderId id : {OrderId{1}, OrderId{2}, OrderId{3}, OrderId{4}})
  {
    const std::string reason = h.rejection(id);
    EXPECT_TRUE(contains(reason, kSpotTrigger)) << id << ": " << reason;
  }

  Order trail;
  trail.id = 5;
  trail.symbol = purr;
  trail.side = Side::SELL;
  trail.type = OrderType::TRAILING_STOP;
  trail.quantity = qty("5");
  trail.trailingCallbackRate = 100;
  h.executor->submitOrder(trail);
  const std::string reason = h.rejection(5);
  EXPECT_TRUE(contains(reason, kSpotTrailing)) << reason;
  EXPECT_TRUE(contains(reason, "PURR/USDC")) << reason;

  h.executor->placePosTpsl(purr, Side::BUY, px("4"), px("5"), qty("5"), 6, 7);
  EXPECT_TRUE(contains(h.rejection(6), kSpotTrigger)) << h.rejection(6);
  EXPECT_TRUE(contains(h.rejection(7), kSpotTrigger)) << h.rejection(7);
  EXPECT_EQ(h.signedCount(), 0u);

  // The same orders on a builder-dex perp go out.
  const SymbolId xyz = h.sym("xyz:XYZ100");
  h.executor->submitOrder(trigger(8, xyz, OrderType::STOP_LIMIT, "2400", "0.01"));
  h.executor->placePosTpsl(xyz, Side::BUY, px("2000"), px("3000"), qty("0.01"), 9, 10);
  const auto orders = h.exchangeTransport->ofType("order");
  ASSERT_EQ(orders.size(), 2u);
  EXPECT_TRUE(contains(orders[0], R"({"a":110000,"b":false,"p":"2400")")) << orders[0];
  EXPECT_EQ(countOf(orders[1], R"({"a":110000,)"), 2u) << orders[1];
  EXPECT_TRUE(contains(orders[1], R"("grouping":"positionTpsl")")) << orders[1];
}

TEST(HyperliquidExecutorAssetClasses, LeverageAndIsolatedMarginOnSpotAreRefusedLocally)
{
  Harness h;
  const SymbolId purr = h.sym("PURR/USDC");
  ResultRecord lev;
  h.executor->setLeverage(purr, 3, true, lev.callback());
  EXPECT_EQ(lev.calls, 1);
  EXPECT_FALSE(lev.ok);
  EXPECT_TRUE(contains(lev.detail, kSpotNotSupported)) << lev.detail;
  EXPECT_TRUE(contains(lev.detail, "PURR/USDC")) << lev.detail;
  ResultRecord margin;
  h.executor->updateIsolatedMargin(purr, Volume::fromDouble(5.0), margin.callback());
  EXPECT_EQ(margin.calls, 1);
  EXPECT_FALSE(margin.ok);
  EXPECT_TRUE(contains(margin.detail, kSpotNotSupported)) << margin.detail;
  EXPECT_EQ(h.signedCount(), 0u);

  const SymbolId xyz = h.sym("xyz:XYZ100");
  ResultRecord xyzLev;
  h.executor->setLeverage(xyz, 3, false, xyzLev.callback());
  EXPECT_TRUE(xyzLev.ok) << xyzLev.detail;
  ResultRecord xyzMargin;
  h.executor->updateIsolatedMargin(xyz, Volume::fromDouble(5.0), xyzMargin.callback());
  EXPECT_TRUE(xyzMargin.ok) << xyzMargin.detail;
  ASSERT_EQ(h.signer->actions.size(), 2u);
  EXPECT_EQ(h.signer->actions[0],
            R"({"type":"updateLeverage","asset":110000,"isCross":false,"leverage":3})");
  EXPECT_EQ(h.signer->actions[1],
            R"({"type":"updateIsolatedMargin","asset":110000,"isBuy":true,"ntli":5000000})");
}

TEST(HyperliquidExecutorAssetClasses, SpotTwapGoesOutUnlessReduceOnly)
{
  Harness h;
  const SymbolId purr = h.sym("PURR/USDC");
  TwapRecord ro;
  h.executor->submitTwap(twap(purr, "30", true), ro.callback());
  EXPECT_EQ(ro.calls, 1);
  EXPECT_FALSE(ro.result.ok());
  EXPECT_TRUE(contains(ro.result.error, kSpotReduceOnly)) << ro.result.error;
  TwapRecord offLot;
  h.executor->submitTwap(twap(purr, "30.5", false), offLot.callback());
  EXPECT_EQ(offLot.result.error, kRejectQuantityOffLot);
  EXPECT_EQ(h.signedCount(), 0u);

  TwapRecord ok;
  h.executor->submitTwap(twap(purr, "30", false), ok.callback());
  ASSERT_TRUE(ok.result.ok()) << ok.result.error;
  EXPECT_EQ(ok.result.value, 4242u);
  ASSERT_EQ(h.signer->actions.size(), 1u);
  EXPECT_EQ(
      h.signer->actions[0],
      R"({"type":"twapOrder","twap":{"a":10000,"b":true,"s":"30","r":false,"m":30,"t":false}})");
  ResultRecord cancelled;
  h.executor->cancelTwap(purr, 4242, cancelled.callback());
  EXPECT_TRUE(cancelled.ok) << cancelled.detail;
  ASSERT_EQ(h.signer->actions.size(), 2u);
  EXPECT_EQ(h.signer->actions[1], R"({"type":"twapCancel","a":10000,"t":4242})");
}

TEST(HyperliquidExecutorAssetClasses, SpotOrderIsCancelledAndModifiedByItsSpotAsset)
{
  Harness h;
  const SymbolId purr = h.sym("PURR/USDC");
  h.executor->submitOrder(limit(1, purr, Side::BUY, "4.5", "5"));
  ASSERT_EQ(h.lastStatus(1), OrderEventStatus::SUBMITTED);

  Order n = limit(2, purr, Side::BUY, "4.4", "6");
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);
  const auto modifies = h.exchangeTransport->ofType("modify");
  ASSERT_EQ(modifies.size(), 1u);
  EXPECT_EQ(maskCloids(modifies[0]), R"({"type":"modify","oid":1000,"order":)" +
                                         wire(10000, true, "4.4", "6", false, "Alo") + "}");

  // A reduce-only replacement is refused as a reduce-only order would be.
  h.executor->replaceOrder(2, reduceOnly(limit(3, purr, Side::BUY, "4.3", "6")));
  const auto evs = h.eventsFor(2);
  ASSERT_FALSE(evs.empty());
  EXPECT_EQ(evs.back().status, OrderEventStatus::REPLACE_REJECTED);
  EXPECT_TRUE(contains(evs.back().rejectReason, kSpotReduceOnly)) << evs.back().rejectReason;
  EXPECT_EQ(h.exchangeTransport->ofType("modify").size(), 1u);

  h.executor->cancelOrder(2);
  const auto cancels = h.exchangeTransport->ofType("cancel");
  ASSERT_EQ(cancels.size(), 0u) << "the replacement has no oid yet: it is cancelled by cloid";
  const auto byCloid = h.exchangeTransport->ofType("cancelByCloid");
  ASSERT_EQ(byCloid.size(), 1u);
  EXPECT_TRUE(contains(byCloid[0], R"({"asset":10000,"cloid":")")) << byCloid[0];
}

TEST(HyperliquidExecutorAssetClasses, FailedSpotMetaLeavesPerpsTradable)
{
  Harness h(HyperliquidAssetClasses::all(),
            [](InfoTransport& t)
            {
              t.failures["spotMeta"] = -1;
            });
  EXPECT_FALSE(h.executor->assetsLoaded());
  EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::Perp));
  EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::BuilderPerp));
  EXPECT_FALSE(h.executor->assetsLoaded(HyperliquidAssetClass::Spot));
  const std::string why = h.executor->assetLoadError(HyperliquidAssetClass::Spot);
  EXPECT_TRUE(contains(why, "spotMeta")) << why;
  EXPECT_TRUE(contains(why, "HTTP 502")) << why;

  h.executor->submitOrder(limit(1, h.sym("BTC"), Side::BUY, "61234", "0.001"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(0, true, "61234", "0.001")));
  h.executor->submitOrder(limit(2, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.01"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110000, true, "2457.3", "0.01")));
  h.executor->submitOrder(limit(3, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  const std::string reason = h.rejection(3);
  EXPECT_TRUE(contains(reason, "spot")) << reason;
  EXPECT_TRUE(contains(reason, "PURR/USDC")) << reason;
  EXPECT_TRUE(contains(reason, "HTTP 502")) << reason;
  EXPECT_EQ(h.exchangeTransport->ofType("order").size(), 2u);
}

TEST(HyperliquidExecutorAssetClasses, FailedMetaLeavesSpotAndBuilderDexesTradable)
{
  Harness h(HyperliquidAssetClasses::all(),
            [](InfoTransport& t)
            {
              t.failures["meta"] = -1;
            });
  EXPECT_FALSE(h.executor->assetsLoaded());
  EXPECT_FALSE(h.executor->assetsLoaded(HyperliquidAssetClass::Perp));
  EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::Spot));
  EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::BuilderPerp));

  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10000, true, "4.5", "5")));
  h.executor->submitOrder(limit(2, h.sym("xyz:TSLA"), Side::BUY, "412.35", "1"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110001, true, "412.35", "1")));
  h.executor->submitOrder(limit(3, h.sym("BTC"), Side::BUY, "61234", "0.001"));
  const std::string reason = h.rejection(3);
  EXPECT_TRUE(contains(reason, "asset map not loaded")) << reason;
  EXPECT_TRUE(contains(reason, "BTC")) << reason;
  EXPECT_TRUE(contains(reason, "meta")) << reason;
}

TEST(HyperliquidExecutorAssetClasses, EitherBuilderDexSourceFailingStopsOnlyBuilderDexes)
{
  for (const char* failing : {"perpDexs", "allPerpMetas"})
  {
    Harness h(HyperliquidAssetClasses::all(),
              [&](InfoTransport& t)
              {
                t.failures[failing] = -1;
              });
    EXPECT_FALSE(h.executor->assetsLoaded(HyperliquidAssetClass::BuilderPerp)) << failing;
    EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::Perp)) << failing;
    EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::Spot)) << failing;
    EXPECT_TRUE(contains(h.executor->assetLoadError(HyperliquidAssetClass::BuilderPerp), failing))
        << h.executor->assetLoadError(HyperliquidAssetClass::BuilderPerp);

    h.executor->submitOrder(limit(1, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.01"));
    const std::string reason = h.rejection(1);
    EXPECT_TRUE(contains(reason, failing)) << reason;
    EXPECT_TRUE(contains(reason, "xyz:XYZ100")) << reason;
    h.executor->submitOrder(limit(2, h.sym("BTC"), Side::BUY, "61234", "0.001"));
    h.executor->submitOrder(limit(3, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
    EXPECT_EQ(h.exchangeTransport->ofType("order").size(), 2u) << failing;
  }
}

// A class that failed is fetched again by the first use of one of its
// symbols, alone: the other classes are not asked again.
TEST(HyperliquidExecutorAssetClasses, AFailedClassIsRetriedOnItsOwn)
{
  Harness h(HyperliquidAssetClasses::all(),
            [](InfoTransport& t)
            {
              t.failures["spotMeta"] = 1;
              t.failures["allPerpMetas"] = 1;
            });
  ASSERT_FALSE(h.executor->assetsLoaded(HyperliquidAssetClass::Spot));
  ASSERT_EQ(h.infoTransport->bodies.size(), 4u);

  // The fake answers inline, so the retry has loaded the map by the time the
  // order is looked up again.
  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10000, true, "4.5", "5")));
  EXPECT_EQ(h.infoTransport->count(kSpotMeta), 2u);
  EXPECT_EQ(h.infoTransport->count(kMeta), 1u);
  EXPECT_EQ(h.infoTransport->count(kAllPerpMetas), 1u);

  h.executor->submitOrder(limit(2, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.01"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110000, true, "2457.3", "0.01")));
  EXPECT_EQ(h.infoTransport->count(kAllPerpMetas), 2u);
  EXPECT_EQ(h.infoTransport->count(kPerpDexs), 2u);
  EXPECT_EQ(h.infoTransport->count(kSpotMeta), 2u);
  EXPECT_TRUE(h.executor->assetsLoaded());

  h.executor->submitOrder(limit(3, h.sym("@107"), Side::BUY, "35.1", "1"));
  h.executor->submitOrder(limit(4, h.sym("xyz:TSLA"), Side::BUY, "412.35", "1"));
  EXPECT_EQ(h.infoTransport->bodies.size(), 7u);
}

TEST(HyperliquidExecutorAssetClasses, RetriesOfAFailingClassAreThrottled)
{
  Harness h(HyperliquidAssetClasses::all(),
            [](InfoTransport& t)
            {
              t.failures["spotMeta"] = -1;
            });
  const SymbolId purr = h.sym("PURR/USDC");
  h.executor->submitOrder(limit(1, purr, Side::BUY, "4.5", "5"));
  h.executor->submitOrder(limit(2, purr, Side::BUY, "4.5", "5"));
  h.executor->submitOrder(limit(3, h.sym("@107"), Side::BUY, "35.1", "1"));
  EXPECT_EQ(h.infoTransport->count(kSpotMeta), 2u) << "one retry per 2 s";
  EXPECT_EQ(h.infoTransport->bodies.size(), 5u);
  for (OrderId id : {OrderId{1}, OrderId{2}, OrderId{3}})
  {
    EXPECT_TRUE(contains(h.rejection(id), "spotMeta")) << h.rejection(id);
  }
  EXPECT_EQ(h.signedCount(), 0u);
}

TEST(HyperliquidExecutorAssetClasses, NamesOutsideTheirClassMapAreRefusedWithoutARequest)
{
  Harness h;
  // A spot token's name is not a perp, a perp's dex must exist, outcome sides
  // are not traded.
  const std::vector<std::pair<OrderId, std::string>> names{
      {1, "PURR"},     {2, "xyz:NOPE"}, {3, "abc:FOO"},  {4, "@9999"},
      {5, "FOO/USDC"}, {6, "#10"},      {7, "HYPE/PURR"}};
  for (const auto& [id, name] : names)
  {
    h.executor->submitOrder(limit(id, h.sym(name), Side::BUY, "10", "1"));
  }
  for (const auto& [id, name] : names)
  {
    const std::string reason = h.rejection(id);
    EXPECT_TRUE(contains(reason, name)) << reason;
  }
  EXPECT_TRUE(contains(h.rejection(6), "outcome")) << h.rejection(6);
  EXPECT_EQ(h.signedCount(), 0u);
  EXPECT_EQ(h.infoTransport->bodies.size(), 4u);
}

TEST(HyperliquidExecutorAssetClasses, ABaseQuoteSpellingOfSeveralPairsIsRefused)
{
  Harness h(
      HyperliquidAssetClasses::all(),
      [](InfoTransport& t)
      {
        t.answers["spotMeta"] =
            R"({"universe":[{"tokens":[1,0],"name":"PURR/USDC","index":0,"isCanonical":true},)"
            R"({"tokens":[2,0],"name":"@1","index":1,"isCanonical":false},)"
            R"({"tokens":[2,0],"name":"@5","index":5,"isCanonical":false}],)"
            R"("tokens":[{"name":"USDC","szDecimals":8,"weiDecimals":8,"index":0},)"
            R"({"name":"PURR","szDecimals":0,"weiDecimals":5,"index":1},)"
            R"({"name":"HFUN","szDecimals":2,"weiDecimals":8,"index":2}]})";
      });
  h.executor->submitOrder(limit(1, h.sym("HFUN/USDC"), Side::BUY, "10", "1"));
  const std::string reason = h.rejection(1);
  EXPECT_TRUE(contains(reason, "@1")) << reason;
  EXPECT_TRUE(contains(reason, "@5")) << reason;
  h.executor->submitOrder(limit(2, h.sym("@5"), Side::BUY, "10", "1"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10005, true, "10", "1")));
  h.executor->submitOrder(limit(3, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(10000, true, "4.5", "5")));
}

// perpDexs and allPerpMetas must agree on which dex sits at an index: a dex
// whose coins do not carry the name perpDexs gives that index is left out
// rather than traded under another dex's asset ids.
TEST(HyperliquidExecutorAssetClasses, ADexWhoseNamesDisagreeWithPerpDexsIsLeftOut)
{
  Harness h(HyperliquidAssetClasses::all(),
            [](InfoTransport& t)
            {
              auto& dexs = t.answers["perpDexs"];
              const auto at = dexs.find("\"name\": \"xyz\"");
              ASSERT_NE(at, std::string::npos);
              dexs.replace(at, std::string("\"name\": \"xyz\"").size(), "\"name\": \"abc\"");
            });
  EXPECT_TRUE(h.executor->assetsLoaded(HyperliquidAssetClass::BuilderPerp));
  h.executor->submitOrder(limit(1, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.01"));
  EXPECT_TRUE(contains(h.rejection(1), "xyz:XYZ100"));
  h.executor->submitOrder(limit(2, h.sym("abc:XYZ100"), Side::BUY, "2457.3", "0.01"));
  EXPECT_TRUE(contains(h.rejection(2), "abc:XYZ100"));
  h.executor->setLeverage(h.sym("flx:TSLA"), 3, false);
  const auto lev = h.exchangeTransport->ofType("updateLeverage");
  ASSERT_EQ(lev.size(), 1u);
  EXPECT_EQ(lev[0], R"({"type":"updateLeverage","asset":120000,"isCross":false,"leverage":3})");
}

// The fixture marks every coin of flx isDelisted. No order goes out on one;
// the reason names the coin as delisted.
TEST(HyperliquidExecutorAssetClasses, OrdersOnADelistedCoinAreRefusedLocally)
{
  Harness h;
  const SymbolId tsla = h.sym("flx:TSLA");
  const SymbolId coin = h.sym("flx:COIN");
  auto expectDelisted = [](const std::string& reason, const std::string& name)
  {
    EXPECT_TRUE(contains(reason, name)) << reason;
    EXPECT_TRUE(contains(reason, "delisted")) << reason;
  };

  h.executor->submitOrder(limit(1, tsla, Side::BUY, "412.35", "1"));
  expectDelisted(h.rejection(1), "flx:TSLA");
  h.executor->submitOrder(reduceOnly(market(2, coin, Side::SELL, "250.5", "2")));
  expectDelisted(h.rejection(2), "flx:COIN");
  h.executor->submitOrder(trigger(3, tsla, OrderType::STOP_MARKET, "400", "1"));
  expectDelisted(h.rejection(3), "flx:TSLA");

  Order trail;
  trail.id = 4;
  trail.symbol = tsla;
  trail.side = Side::SELL;
  trail.type = OrderType::TRAILING_STOP;
  trail.quantity = qty("1");
  trail.trailingCallbackRate = 100;
  h.executor->submitOrder(trail);
  expectDelisted(h.rejection(4), "flx:TSLA");

  h.executor->placePosTpsl(coin, Side::BUY, px("200"), px("300"), qty("2"), 5, 6);
  expectDelisted(h.rejection(5), "flx:COIN");
  expectDelisted(h.rejection(6), "flx:COIN");

  TwapRecord t;
  h.executor->submitTwap(twap(tsla, "1", false), t.callback());
  EXPECT_EQ(t.calls, 1);
  ASSERT_FALSE(t.result.ok());
  expectDelisted(t.result.error, "flx:TSLA");
  EXPECT_EQ(h.signedCount(), 0u);

  // In a batch only the delisted leg is refused.
  const std::vector<Order> batch{limit(7, tsla, Side::BUY, "412.35", "1"),
                                 limit(8, h.sym("xyz:TSLA"), Side::BUY, "412.35", "1")};
  h.executor->submitOrders(batch);
  expectDelisted(h.rejection(7), "flx:TSLA");
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(110001, true, "412.35", "1")));
}

// An order resting on a coin before it was delisted can still be cancelled;
// it cannot be modified into a new one.
TEST(HyperliquidExecutorAssetClasses, OrdersRestingOnADelistedCoinAreStillCancelled)
{
  Harness h;
  const SymbolId tsla = h.sym("flx:TSLA");
  const SymbolId coin = h.sym("flx:COIN");
  const Order resting = limit(1, tsla, Side::BUY, "412.35", "1");
  h.tracker.onSubmitted(resting, "777", "");
  const Order byCloid = limit(2, coin, Side::BUY, "250.5", "2");
  h.tracker.onSubmitted(byCloid, "", "0x0000000000000000000000000000abcd");

  Order n = limit(3, tsla, Side::BUY, "412.3", "1");
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::REPLACE_REJECTED);
  EXPECT_TRUE(contains(evs[0].rejectReason, "delisted")) << evs[0].rejectReason;
  EXPECT_EQ(h.signedCount(), 0u);

  h.executor->cancelOrder(1);
  const auto cancels = h.exchangeTransport->ofType("cancel");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_EQ(cancels[0], R"({"type":"cancel","cancels":[{"a":120000,"o":777}],"f":true})");
  h.executor->cancelOrders(std::vector<OrderId>{2});
  const auto byCloids = h.exchangeTransport->ofType("cancelByCloid");
  ASSERT_EQ(byCloids.size(), 1u);
  EXPECT_EQ(
      byCloids[0],
      R"({"type":"cancelByCloid","cancels":[{"asset":120003,"cloid":"0x0000000000000000000000000000abcd"}],"f":true})");

  ResultRecord cancelled;
  h.executor->cancelTwap(tsla, 4242, cancelled.callback());
  EXPECT_TRUE(cancelled.ok) << cancelled.detail;
}

// In the fixture xyz:HOOD is marginMode "noCross" (and onlyIsolated) and
// flx:CRCL "strictIsolated": cross leverage is refused on both, isolated goes
// out.
TEST(HyperliquidExecutorAssetClasses, CrossLeverageOnAnIsolatedOnlyCoinIsRefusedLocally)
{
  Harness h;
  const SymbolId hood = h.sym("xyz:HOOD");
  const SymbolId crcl = h.sym("flx:CRCL");

  ResultRecord hoodCross;
  h.executor->setLeverage(hood, 3, true, hoodCross.callback());
  EXPECT_EQ(hoodCross.calls, 1);
  EXPECT_FALSE(hoodCross.ok);
  EXPECT_TRUE(contains(hoodCross.detail, "xyz:HOOD")) << hoodCross.detail;
  EXPECT_TRUE(contains(hoodCross.detail, "noCross")) << hoodCross.detail;
  ResultRecord crclCross;
  h.executor->setLeverage(crcl, 3, true, crclCross.callback());
  EXPECT_FALSE(crclCross.ok);
  EXPECT_TRUE(contains(crclCross.detail, "flx:CRCL")) << crclCross.detail;
  EXPECT_TRUE(contains(crclCross.detail, "strictIsolated")) << crclCross.detail;
  EXPECT_EQ(h.signedCount(), 0u);

  ResultRecord hoodIsolated;
  h.executor->setLeverage(hood, 3, false, hoodIsolated.callback());
  EXPECT_TRUE(hoodIsolated.ok) << hoodIsolated.detail;
  ResultRecord xyzCross;
  h.executor->setLeverage(h.sym("xyz:XYZ100"), 3, true, xyzCross.callback());
  EXPECT_TRUE(xyzCross.ok) << xyzCross.detail;
  ASSERT_EQ(h.signer->actions.size(), 2u);
  EXPECT_EQ(h.signer->actions[0],
            R"({"type":"updateLeverage","asset":110004,"isCross":false,"leverage":3})");
  EXPECT_EQ(h.signer->actions[1],
            R"({"type":"updateLeverage","asset":110000,"isCross":true,"leverage":3})");
}

// The same entries exist on the first dex (HPOS: delisted and
// strictIsolated), and an answer may carry onlyIsolated alone.
TEST(HyperliquidExecutorAssetClasses, CrossLeverageIsRefusedOnTheFirstDexToo)
{
  Harness h(HyperliquidAssetClasses{},
            [](InfoTransport& t)
            {
              t.answers["meta"] =
                  R"({"universe":[{"szDecimals":5,"name":"BTC","maxLeverage":40},)"
                  R"({"szDecimals":0,"name":"HPOS","maxLeverage":3,"onlyIsolated":true,)"
                  R"("isDelisted":true,"marginMode":"strictIsolated"},)"
                  R"({"szDecimals":2,"name":"OLD","maxLeverage":3,"onlyIsolated":true}]})";
            });
  ResultRecord hpos;
  h.executor->setLeverage(h.sym("HPOS"), 3, true, hpos.callback());
  EXPECT_FALSE(hpos.ok);
  EXPECT_TRUE(contains(hpos.detail, "strictIsolated")) << hpos.detail;
  ResultRecord old;
  h.executor->setLeverage(h.sym("OLD"), 3, true, old.callback());
  EXPECT_FALSE(old.ok);
  EXPECT_TRUE(contains(old.detail, "OLD")) << old.detail;
  EXPECT_TRUE(contains(old.detail, "onlyIsolated")) << old.detail;
  EXPECT_EQ(h.signedCount(), 0u);

  h.executor->submitOrder(limit(1, h.sym("HPOS"), Side::BUY, "10", "1"));
  EXPECT_TRUE(contains(h.rejection(1), "delisted")) << h.rejection(1);
  h.executor->submitOrder(limit(2, h.sym("OLD"), Side::BUY, "10", "1"));
  EXPECT_EQ(h.lastOrderAction(), orderAction(wire(2, true, "10", "1")));
  ResultRecord btc;
  h.executor->setLeverage(h.sym("BTC"), 3, true, btc.callback());
  EXPECT_TRUE(btc.ok) << btc.detail;
}

// "strictIsolated" also forbids taking margin off an open position, which
// the venue refuses: a negative amount on such a coin is refused locally.
// Adding margin goes out, and so does removing it on a "noCross" coin.
TEST(HyperliquidExecutorAssetClasses, RemovingMarginFromAStrictIsolatedCoinIsRefusedLocally)
{
  Harness h;
  const SymbolId crcl = h.sym("flx:CRCL");
  const SymbolId hood = h.sym("xyz:HOOD");

  ResultRecord remove;
  h.executor->updateIsolatedMargin(crcl, Volume::fromDouble(-5.0), remove.callback());
  EXPECT_EQ(remove.calls, 1);
  EXPECT_FALSE(remove.ok);
  EXPECT_TRUE(contains(remove.detail, "flx:CRCL")) << remove.detail;
  EXPECT_TRUE(contains(remove.detail, "strictIsolated")) << remove.detail;
  EXPECT_EQ(h.signedCount(), 0u);

  ResultRecord add;
  h.executor->updateIsolatedMargin(crcl, Volume::fromDouble(5.0), add.callback());
  EXPECT_TRUE(add.ok) << add.detail;
  ResultRecord hoodRemove;
  h.executor->updateIsolatedMargin(hood, Volume::fromDouble(-5.0), hoodRemove.callback());
  EXPECT_TRUE(hoodRemove.ok) << hoodRemove.detail;
  EXPECT_EQ(h.signedCount(), 2u);
}

namespace
{

constexpr const char* kBuilderAddress = "0x1234567890abcdef1234567890abcdef12345678";

std::function<void(HyperliquidExecutorOptions&)> builderFee(int fee)
{
  return [fee](HyperliquidExecutorOptions& o)
  {
    o.builder = hl::action::Builder{kBuilderAddress, fee, {}};
  };
}

std::string withBuilder(const std::string& action, int fee)
{
  return action.substr(0, action.size() - 1) + R"(,"builder":{"b":")" + kBuilderAddress +
         R"(","f":)" + std::to_string(fee) + "}}";
}

}  // namespace

// f is in tenths of a basis point: 100 is the venue's 0.1% cap on a perp,
// 1000 its 1% cap on a spot pair.
TEST(HyperliquidExecutorAssetClasses, BuilderFeeAtTheCapsGoesOut)
{
  Harness h(HyperliquidAssetClasses::all(), {}, builderFee(100));
  h.executor->submitOrder(limit(1, h.sym("BTC"), Side::BUY, "61234", "0.001"));
  EXPECT_EQ(h.lastOrderAction(), withBuilder(orderAction(wire(0, true, "61234", "0.001")), 100));
  h.executor->submitOrder(limit(2, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.01"));
  EXPECT_EQ(h.lastOrderAction(),
            withBuilder(orderAction(wire(110000, true, "2457.3", "0.01")), 100));

  Harness spot(HyperliquidAssetClasses::all(), {}, builderFee(1000));
  spot.executor->submitOrder(limit(1, spot.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  EXPECT_EQ(spot.lastOrderAction(), withBuilder(orderAction(wire(10000, true, "4.5", "5")), 1000));
}

TEST(HyperliquidExecutorAssetClasses, BuilderFeeAboveThePerpCapRefusesPerpOrdersOnly)
{
  Harness h(HyperliquidAssetClasses::all(), {}, builderFee(101));
  auto expectCapped = [](const std::string& reason)
  {
    EXPECT_TRUE(contains(reason, "builder fee")) << reason;
    EXPECT_TRUE(contains(reason, "101")) << reason;
    EXPECT_TRUE(contains(reason, "0.1%")) << reason;
  };
  h.executor->submitOrder(limit(1, h.sym("BTC"), Side::BUY, "61234", "0.001"));
  expectCapped(h.rejection(1));
  h.executor->submitOrder(limit(2, h.sym("xyz:XYZ100"), Side::BUY, "2457.3", "0.01"));
  expectCapped(h.rejection(2));
  h.executor->placePosTpsl(h.sym("ETH"), Side::BUY, px("2000"), px("3000"), qty("0.1"), 3, 4);
  expectCapped(h.rejection(3));
  expectCapped(h.rejection(4));
  EXPECT_EQ(h.signedCount(), 0u);

  // In a batch the spot leg goes out with the fee, the perp leg is refused.
  const std::vector<Order> batch{limit(5, h.sym("BTC"), Side::BUY, "61234", "0.001"),
                                 limit(6, h.sym("PURR/USDC"), Side::BUY, "4.5", "5")};
  h.executor->submitOrders(batch);
  expectCapped(h.rejection(5));
  EXPECT_EQ(h.lastOrderAction(), withBuilder(orderAction(wire(10000, true, "4.5", "5")), 101));

  // Actions without a builder are not affected.
  TwapRecord t;
  h.executor->submitTwap(twap(h.sym("BTC"), "0.01", false), t.callback());
  EXPECT_TRUE(t.result.ok()) << t.result.error;
}

TEST(HyperliquidExecutorAssetClasses, BuilderFeeAboveTheSpotCapRefusesEveryOrder)
{
  Harness h(HyperliquidAssetClasses::all(), {}, builderFee(1001));
  h.executor->submitOrder(limit(1, h.sym("PURR/USDC"), Side::BUY, "4.5", "5"));
  const std::string reason = h.rejection(1);
  EXPECT_TRUE(contains(reason, "builder fee")) << reason;
  EXPECT_TRUE(contains(reason, "1%")) << reason;
  h.executor->submitOrder(limit(2, h.sym("BTC"), Side::BUY, "61234", "0.001"));
  EXPECT_TRUE(contains(h.rejection(2), "0.1%")) << h.rejection(2);
  EXPECT_EQ(h.signedCount(), 0u);
}
