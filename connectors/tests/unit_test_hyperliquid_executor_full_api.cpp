/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid executor built on ready clients: an ExchangeClient over a
 * transport that records every request and answers it on the caller's thread,
 * a signer that records what it is asked to sign, and an InfoClient whose
 * transport answers the meta request from a fixture (BTC = 0, ETH = 1,
 * ATOM = 2, szDecimals 5, 4, 2).
 *
 * What is checked is what leaves the process (the exact L1 action the signer
 * signs, and the body that goes with it), what reaches the bus, the order
 * tracker, and the order ledger shared with the user stream.
 *
 * Offline: no network, no key, no signing.
 */

#include "lrvx-connectors/hyperliquid/hl_actions.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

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
#include <lrvx/util/base/time.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr const char* kApiUrl = "https://api.example.test";
constexpr const char* kVault = "0xabcdef0123456789abcdef0123456789abcdef01";
constexpr const char* kBuilder = "0xfedcba9876543210fedcba9876543210fedcba98";
constexpr const char* kCloidOnly = "0x0000000000000000000000000000abcd";

constexpr const char* kSigR = "0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e";
constexpr const char* kSigS = "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e";

std::string readFixture(const std::string& name)
{
  const std::string path = std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/exec/" + name;
  std::ifstream in(path);
  EXPECT_TRUE(in.good()) << "missing fixture " << path;
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

uint64_t wallMs()
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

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
  struct L1Call
  {
    std::string actionJson;
    uint64_t nonceMs{0};
    std::optional<std::string> vaultAddress;
    std::optional<uint64_t> expiresAfterMs;
    bool isMainnet{true};
  };

  std::string address() const override { return "0x00000000000000000000000000000000000000aa"; }

  std::optional<hl::HlSig> signL1(std::string_view actionJson, uint64_t nonceMs,
                                  std::optional<std::string_view> vaultAddress,
                                  std::optional<uint64_t> expiresAfterMs, bool isMainnet) override
  {
    std::lock_guard lk(_m);
    L1Call call;
    call.actionJson = std::string{actionJson};
    call.nonceMs = nonceMs;
    if (vaultAddress)
    {
      call.vaultAddress = std::string{*vaultAddress};
    }
    call.expiresAfterMs = expiresAfterMs;
    call.isMainnet = isMainnet;
    l1Calls.push_back(std::move(call));
    return hl::HlSig{kSigR, kSigS, 28};
  }

  std::optional<hl::HlSig> signUserSigned(std::string_view, std::string_view,
                                          std::span<const hl::TypedField>) override
  {
    std::lock_guard lk(_m);
    ++userSignedCalls;
    return std::nullopt;
  }

  std::vector<L1Call> l1Calls;
  int userSignedCalls{0};

 private:
  std::mutex _m;
};

// The "type" of an action JSON, read off its first key.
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

std::vector<std::string> cloidsIn(const std::string& s)
{
  static const std::regex cloid(R"re("c":"(0x[0-9a-f]{32})")re");
  std::vector<std::string> out;
  for (std::sregex_iterator it(s.begin(), s.end(), cloid), e; it != e; ++it)
  {
    out.push_back((*it)[1].str());
  }
  return out;
}

std::string maskCloids(const std::string& s)
{
  static const std::regex cloid(R"("c":"0x[0-9a-f]{32}")");
  return std::regex_replace(s, cloid, R"("c":"CLOID")");
}

std::string groupingOf(const std::string& action)
{
  const std::string key = "\"grouping\":";
  const auto at = action.find(key);
  if (at == std::string::npos)
  {
    return "<no grouping>";
  }
  const auto start = at + key.size();
  if (action[start] == '"')
  {
    return action.substr(start, action.find('"', start + 1) - start + 1);
  }
  return action.substr(start, action.find('}', start) - start + 1);
}

// The /exchange side. Answers every request at once with the next canned
// answer queued for the action's type, or a success shaped for it: every
// order of an order action resting under a fresh oid (from 1000 up), every
// cancel succeeding, a trailing stop on oid 900, a TWAP running as 4242.
// An answer starting with '!' is delivered as a transport error.
class ExchangeTransport final : public ITransport
{
 public:
  struct Call
  {
    std::string url;
    std::string body;
  };

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    const std::string text{body};
    calls.push_back({std::string{url}, text});
    if (onPost)
    {
      onPost(text);
    }
    const std::string type = actionType(actionOf(text));
    std::string reply;
    auto& queue = replies[type];
    if (!queue.empty())
    {
      reply = queue.front();
      queue.pop_front();
    }
    else
    {
      reply = defaultReply(type, actionOf(text));
    }
    if (!reply.empty() && reply[0] == '!')
    {
      onError(std::string_view{reply}.substr(1));
      return;
    }
    onSuccess(reply);
  }

  std::vector<std::string> actions() const
  {
    std::vector<std::string> out;
    for (const auto& c : calls)
    {
      out.push_back(actionOf(c.body));
    }
    return out;
  }

  std::vector<std::string> actionsOfType(std::string_view type) const
  {
    std::vector<std::string> out;
    for (const auto& c : calls)
    {
      const std::string a = actionOf(c.body);
      if (actionType(a) == type)
      {
        out.push_back(a);
      }
    }
    return out;
  }

  std::vector<Call> calls;
  std::map<std::string, std::deque<std::string>> replies;
  std::function<void(const std::string& body)> onPost;
  uint64_t nextOid{1000};

 private:
  std::string defaultReply(const std::string& type, const std::string& action)
  {
    if (type == "order")
    {
      std::string statuses;
      const size_t n = countOf(action, "{\"a\":");
      for (size_t i = 0; i < n; ++i)
      {
        statuses += (i ? "," : "");
        statuses += "{\"resting\":{\"oid\":" + std::to_string(nextOid++) + "}}";
      }
      return R"({"status":"ok","response":{"type":"order","data":{"statuses":[)" + statuses +
             "]}}}";
    }
    if (type == "cancel" || type == "cancelByCloid")
    {
      const size_t n = countOf(action, type == "cancel" ? "{\"a\":" : "{\"asset\":");
      std::string statuses;
      for (size_t i = 0; i < n; ++i)
      {
        statuses += (i ? ",\"success\"" : "\"success\"");
      }
      return R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[)" + statuses +
             "]}}}";
    }
    if (type == "trailingStop")
    {
      return R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":900}}})";
    }
    if (type == "twapOrder")
    {
      return R"({"status":"ok","response":{"type":"twapOrder","data":{"status":{"running":{"twapId":4242}}}}})";
    }
    if (type == "twapCancel")
    {
      return R"({"status":"ok","response":{"type":"twapCancel","data":{"status":"success"}}})";
    }
    return R"({"status":"ok","response":{"type":"default"}})";
  }
};

// The /info side: answers the meta request from the fixture, or fails it.
class InfoTransport final : public ITransport
{
 public:
  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    urls.push_back(std::string{url});
    bodies.push_back(std::string{body});
    if (failMeta || body != R"({"type":"meta"})")
    {
      onError("HTTP 502: bad gateway");
      return;
    }
    onSuccess(meta);
  }

  std::vector<std::string> urls;
  std::vector<std::string> bodies;
  bool failMeta{false};
  std::string meta{readFixture("meta.json")};
};

class EventLog final : public IOrderExecutionListener
{
 public:
  EventLog() : IOrderExecutionListener(31) {}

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

struct Harness
{
  std::shared_ptr<ExchangeTransport> exchangeTransport{std::make_shared<ExchangeTransport>()};
  std::shared_ptr<InfoTransport> infoTransport{std::make_shared<InfoTransport>()};
  std::shared_ptr<FakeSigner> signer{std::make_shared<FakeSigner>()};
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  EventLog log;
  SymbolId btc{0};
  SymbolId eth{0};
  SymbolId atom{0};
  // Registered here, absent from the venue's meta.
  SymbolId doge{0};
  std::unique_ptr<HyperliquidOrderExecutor> executor;

  explicit Harness(HyperliquidExecutorOptions options = {}, bool metaFails = false)
  {
    infoTransport->failMeta = metaFails;
    auto reg = [&](const char* name)
    {
      SymbolInfo info;
      info.exchange = "hyperliquid";
      info.symbol = name;
      info.type = InstrumentType::Future;
      return registry.registerSymbol(info);
    };
    btc = reg("BTC");
    eth = reg("ETH");
    atom = reg("ATOM");
    doge = reg("DOGE");

    auto exchange = std::make_shared<hl::ExchangeClient>(exchangeTransport, kApiUrl, signer, true);
    auto info = std::make_shared<hl::InfoClient>(infoTransport, kApiUrl);
    executor = std::make_unique<HyperliquidOrderExecutor>(
        exchange, info, &registry, &tracker, std::make_shared<NullLogger>(), std::move(options));
    bus.subscribe(&log);
    bus.start();
    executor->setOrderBus(&bus);
  }

  ~Harness() { bus.stop(); }

  std::vector<OrderEvent> events()
  {
    bus.flush();
    return log.events();
  }

  std::vector<OrderEvent> eventsFor(OrderId id)
  {
    std::vector<OrderEvent> out;
    for (const auto& e : events())
    {
      if (e.order.id == id)
      {
        out.push_back(e);
      }
    }
    return out;
  }

  std::vector<OrderEventStatus> statusesFor(OrderId id)
  {
    std::vector<OrderEventStatus> out;
    for (const auto& e : eventsFor(id))
    {
      out.push_back(e.status);
    }
    return out;
  }

  std::vector<OrderEvent> fillsFor(OrderId id)
  {
    std::vector<OrderEvent> out;
    for (const auto& e : eventsFor(id))
    {
      if (e.status == OrderEventStatus::FILLED || e.status == OrderEventStatus::PARTIALLY_FILLED)
      {
        out.push_back(e);
      }
    }
    return out;
  }

  std::vector<std::string> signedActions() const
  {
    std::vector<std::string> out;
    for (const auto& c : signer->l1Calls)
    {
      out.push_back(c.actionJson);
    }
    return out;
  }

  bool nothingSent() const
  {
    return exchangeTransport->calls.empty() && signer->l1Calls.empty() &&
           signer->userSignedCalls == 0;
  }
};

Order limitOrder(OrderId id, SymbolId sym, Side side, double price, double size,
                 TimeInForce tif = TimeInForce::GTC)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = side;
  o.type = OrderType::LIMIT;
  o.price = px(price);
  o.quantity = qty(size);
  o.timeInForce = tif;
  return o;
}

Order postOnly(Order o)
{
  o.flags.postOnly = 1;
  return o;
}

Order reduceOnly(Order o)
{
  o.flags.reduceOnly = 1;
  return o;
}

Order stopMarket(OrderId id, SymbolId sym)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = Side::SELL;
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(58000.0);
  o.quantity = qty(0.5);
  o.flags.reduceOnly = 1;
  return o;
}

Order trailing(OrderId id, SymbolId sym, Side side, double offset, int32_t callbackBps,
               double activation = 0.0)
{
  Order o;
  o.id = id;
  o.symbol = sym;
  o.side = side;
  o.type = OrderType::TRAILING_STOP;
  o.quantity = qty(0.5);
  o.trailingOffset = px(offset);
  o.trailingCallbackRate = callbackBps;
  o.triggerPrice = px(activation);
  return o;
}

std::string orderAction(const std::string& orders, const std::string& grouping = "\"na\"")
{
  return R"({"type":"order","orders":[)" + orders + R"(],"grouping":)" + grouping + "}";
}

std::string limitWire(int asset, bool isBuy, const char* price, const char* size, bool reduce,
                      const char* tif)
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

HyperliquidTwapRequest twapRequest(SymbolId sym, int minutes)
{
  HyperliquidTwapRequest r;
  r.symbol = sym;
  r.side = Side::BUY;
  r.quantity = qty(1.5);
  r.reduceOnly = false;
  r.minutes = minutes;
  r.randomize = true;
  return r;
}

// One call of every kind the executor signs.
void exerciseEveryAction(Harness& h)
{
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001));
  const std::vector<Order> batch{limitOrder(2, h.btc, Side::BUY, 59000.0, 0.001),
                                 limitOrder(3, h.eth, Side::SELL, 3000.5, 0.05)};
  h.executor->submitOrders(batch);
  const std::vector<OrderId> cancels{2, 3};
  h.executor->cancelOrders(cancels);
  h.executor->cancelOrder(1);
  h.executor->submitOrder(trailing(4, h.btc, Side::SELL, 250.0, 0));
  h.executor->updateIsolatedMargin(h.eth, Volume::fromDouble(12.5));
  h.executor->scheduleCancel(msToUnixNs(static_cast<int64_t>(wallMs()) + 60000));
  h.executor->scheduleCancel(std::nullopt);
  h.executor->submitTwap(twapRequest(h.btc, 30),
                         [](hl::Result<uint64_t>)
                         {
                         });
  h.executor->cancelTwap(h.btc, 77738308);
  h.executor->setLeverage(h.btc, 5, true);
  h.executor->placePosTpsl(h.btc, Side::BUY, px(55000.0), px(70000.0), qty(0.001), 5, 6);
}

const std::set<std::string> kEveryActionType{
    "order",          "cancel",    "trailingStop", "updateIsolatedMargin",
    "scheduleCancel", "twapOrder", "twapCancel",   "updateLeverage"};

}  // namespace

TEST(HyperliquidExecutorFullApi, ConstructionReadsTheAssetMapThroughTheInfoClient)
{
  Harness h;
  ASSERT_EQ(h.infoTransport->bodies.size(), 1u);
  EXPECT_EQ(h.infoTransport->bodies[0], R"({"type":"meta"})");
  EXPECT_EQ(h.infoTransport->urls[0], std::string(kApiUrl) + "/info");
  EXPECT_TRUE(h.executor->assetsLoaded());
  EXPECT_TRUE(h.nothingSent());

  // ATOM is the third entry of the fixture's universe.
  h.executor->submitOrder(limitOrder(1, h.atom, Side::BUY, 5.123, 12.5));
  ASSERT_EQ(h.exchangeTransport->calls.size(), 1u);
  EXPECT_EQ(h.exchangeTransport->calls[0].url, std::string(kApiUrl) + "/exchange");
  EXPECT_EQ(maskCloids(h.signedActions().at(0)),
            orderAction(limitWire(2, true, "5.123", "12.5", false, "Gtc")));
}

TEST(HyperliquidExecutorFullApi, SizesFollowEachCoinsSzDecimals)
{
  Harness h;
  // ATOM takes 2 size decimals, BTC 5.
  h.executor->submitOrder(limitOrder(1, h.atom, Side::BUY, 5.123, 12.505));
  h.executor->submitOrder(limitOrder(2, h.btc, Side::BUY, 60000.0, 0.00001));
  ASSERT_EQ(h.exchangeTransport->calls.size(), 1u);
  EXPECT_EQ(h.statusesFor(1), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_EQ(maskCloids(h.signedActions().at(0)),
            orderAction(limitWire(0, true, "60000", "0.00001", false, "Gtc")));
}

TEST(HyperliquidExecutorFullApi, VaultAddressIsOnEverySignedAction)
{
  HyperliquidExecutorOptions options;
  options.vaultAddress = kVault;
  Harness h(std::move(options));
  exerciseEveryAction(h);

  ASSERT_EQ(h.signer->l1Calls.size(), h.exchangeTransport->calls.size());
  std::set<std::string> types;
  for (size_t i = 0; i < h.signer->l1Calls.size(); ++i)
  {
    const auto& call = h.signer->l1Calls[i];
    types.insert(actionType(call.actionJson));
    EXPECT_EQ(call.vaultAddress, std::optional<std::string>{kVault}) << call.actionJson;
    EXPECT_NE(
        h.exchangeTransport->calls[i].body.find(std::string(R"("vaultAddress":")") + kVault + "\""),
        std::string::npos)
        << h.exchangeTransport->calls[i].body;
  }
  for (const auto& t : kEveryActionType)
  {
    EXPECT_TRUE(types.count(t)) << "no " << t << " action was signed";
  }
}

TEST(HyperliquidExecutorFullApi, NoVaultMeansNoVaultAnywhere)
{
  Harness h;
  exerciseEveryAction(h);
  ASSERT_FALSE(h.signer->l1Calls.empty());
  for (size_t i = 0; i < h.signer->l1Calls.size(); ++i)
  {
    EXPECT_FALSE(h.signer->l1Calls[i].vaultAddress.has_value());
    EXPECT_FALSE(h.signer->l1Calls[i].expiresAfterMs.has_value());
    EXPECT_EQ(h.exchangeTransport->calls[i].body.find("vaultAddress"), std::string::npos);
    EXPECT_EQ(h.exchangeTransport->calls[i].body.find("expiresAfter"), std::string::npos);
  }
}

TEST(HyperliquidExecutorFullApi, ExpiresAfterIsSendTimePlusTheOptionOnEveryAction)
{
  HyperliquidExecutorOptions options;
  options.expiresAfter = std::chrono::milliseconds(30000);
  Harness h(std::move(options));

  const uint64_t before = wallMs();
  exerciseEveryAction(h);
  const uint64_t after = wallMs();

  ASSERT_EQ(h.signer->l1Calls.size(), h.exchangeTransport->calls.size());
  std::set<std::string> types;
  for (size_t i = 0; i < h.signer->l1Calls.size(); ++i)
  {
    const auto& call = h.signer->l1Calls[i];
    types.insert(actionType(call.actionJson));
    ASSERT_TRUE(call.expiresAfterMs.has_value()) << call.actionJson;
    EXPECT_GE(*call.expiresAfterMs, before + 30000) << call.actionJson;
    // The nonce can run a few ms ahead of the wall clock, and send time may
    // be read from either.
    EXPECT_LE(*call.expiresAfterMs, std::max(after, call.nonceMs) + 30000) << call.actionJson;
    EXPECT_NE(h.exchangeTransport->calls[i].body.find(
                  ",\"expiresAfter\":" + std::to_string(*call.expiresAfterMs) + "}"),
              std::string::npos)
        << h.exchangeTransport->calls[i].body;
  }
  for (const auto& t : kEveryActionType)
  {
    EXPECT_TRUE(types.count(t)) << "no " << t << " action was signed";
  }
}

TEST(HyperliquidExecutorFullApi, BuilderGoesOnOrderActionsOnly)
{
  HyperliquidExecutorOptions options;
  options.builder = hl::action::Builder{kBuilder, 10, {}};
  Harness h(std::move(options));
  exerciseEveryAction(h);

  const std::string builderJson = std::string(R"(,"builder":{"b":")") + kBuilder + R"(","f":10}})";
  int orderActions = 0;
  for (const auto& action : h.signedActions())
  {
    if (actionType(action) == "order")
    {
      ++orderActions;
      EXPECT_TRUE(action.ends_with(builderJson)) << action;
    }
    else
    {
      EXPECT_EQ(action.find("builder"), std::string::npos) << action;
    }
  }
  EXPECT_EQ(orderActions, 3);  // submitOrder, submitOrders, placePosTpsl
  EXPECT_EQ(maskCloids(h.signedActions().at(0)),
            R"({"type":"order","orders":[)" + limitWire(0, true, "60000", "0.001", false, "Gtc") +
                R"(],"grouping":"na","builder":{"b":")" + kBuilder + R"(","f":10}})");
}

TEST(HyperliquidExecutorFullApi, PriorityRateOnlyWhenEveryOrderIsIocOrEveryOrderAPlainAlo)
{
  HyperliquidExecutorOptions options;
  options.priorityRate = 12345;
  Harness h(std::move(options));
  const std::string priority = R"({"p":12345})";

  auto groupingOfBatch = [&](std::vector<Order> orders)
  {
    const size_t before = h.signer->l1Calls.size();
    h.executor->submitOrders(orders);
    if (h.signer->l1Calls.size() != before + 1)
    {
      return std::string("<not sent>");
    }
    return groupingOf(h.signer->l1Calls.back().actionJson);
  };

  OrderId id = 100;
  auto lim = [&](TimeInForce tif)
  {
    return limitOrder(++id, h.btc, Side::BUY, 60000.0, 0.001, tif);
  };
  Order market = limitOrder(++id, h.eth, Side::BUY, 3000.0, 0.05);
  market.type = OrderType::MARKET;

  EXPECT_EQ(groupingOfBatch({lim(TimeInForce::IOC)}), priority);
  EXPECT_EQ(groupingOfBatch({market}), priority);
  EXPECT_EQ(groupingOfBatch({lim(TimeInForce::IOC), reduceOnly(lim(TimeInForce::IOC))}), priority);
  EXPECT_EQ(groupingOfBatch({postOnly(lim(TimeInForce::GTC)), postOnly(lim(TimeInForce::GTC))}),
            priority);
  EXPECT_EQ(groupingOfBatch({lim(TimeInForce::POST_ONLY)}), priority);

  EXPECT_EQ(groupingOfBatch({lim(TimeInForce::GTC)}), "\"na\"");
  EXPECT_EQ(groupingOfBatch({reduceOnly(postOnly(lim(TimeInForce::GTC)))}), "\"na\"");
  EXPECT_EQ(groupingOfBatch(
                {postOnly(lim(TimeInForce::GTC)), reduceOnly(postOnly(lim(TimeInForce::GTC)))}),
            "\"na\"");
  EXPECT_EQ(groupingOfBatch({lim(TimeInForce::IOC), postOnly(lim(TimeInForce::GTC))}), "\"na\"");
  EXPECT_EQ(groupingOfBatch({lim(TimeInForce::GTC), lim(TimeInForce::IOC)}), "\"na\"");

  // submitOrder follows the same rule.
  h.executor->submitOrder(lim(TimeInForce::IOC));
  EXPECT_EQ(groupingOf(h.signer->l1Calls.back().actionJson), priority);
  h.executor->submitOrder(lim(TimeInForce::GTC));
  EXPECT_EQ(groupingOf(h.signer->l1Calls.back().actionJson), "\"na\"");
  h.executor->submitOrder(stopMarket(++id, h.btc));
  EXPECT_EQ(groupingOf(h.signer->l1Calls.back().actionJson), "\"na\"");

  // A position TP/SL keeps its own grouping.
  h.executor->placePosTpsl(h.btc, Side::BUY, px(55000.0), px(70000.0), qty(0.001), 150, 151);
  EXPECT_EQ(groupingOf(h.signer->l1Calls.back().actionJson), "\"positionTpsl\"");

  // Nothing but order actions carries it.
  for (const auto& action : h.signedActions())
  {
    if (actionType(action) != "order")
    {
      EXPECT_EQ(action.find("\"p\":12345"), std::string::npos) << action;
    }
  }

  h.executor->submitOrder(limitOrder(200, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::IOC));
  EXPECT_EQ(maskCloids(h.signer->l1Calls.back().actionJson),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Ioc"), priority));
}

TEST(HyperliquidExecutorFullApi, NoPriorityRateMeansPlainGrouping)
{
  Harness h;
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::IOC));
  EXPECT_EQ(groupingOf(h.signer->l1Calls.back().actionJson), "\"na\"");
}

TEST(HyperliquidExecutorFullApi, FastCancelFlagsNonTriggerCancelsOnly)
{
  Harness h;
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001));  // oid 1000
  h.executor->submitOrder(stopMarket(2, h.btc));                             // oid 1001
  h.executor->submitOrder(limitOrder(3, h.eth, Side::BUY, 3000.5, 0.05));    // oid 1002
  ASSERT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
  ASSERT_EQ(h.tracker.get(2)->exchangeOrderId, "1001");
  ASSERT_EQ(h.tracker.get(3)->exchangeOrderId, "1002");

  const std::vector<OrderId> one{1};
  h.executor->cancelOrders(one);
  EXPECT_EQ(h.signer->l1Calls.back().actionJson,
            R"({"type":"cancel","cancels":[{"a":0,"o":1000}],"f":true})");

  h.executor->cancelOrder(2);
  const std::string triggerCancel = h.signer->l1Calls.back().actionJson;
  EXPECT_TRUE(actionType(triggerCancel) == "cancel" || actionType(triggerCancel) == "cancelByCloid")
      << triggerCancel;
  EXPECT_EQ(triggerCancel.find("\"f\""), std::string::npos) << triggerCancel;

  h.executor->cancelOrder(3);
  const std::string plainCancel = h.signer->l1Calls.back().actionJson;
  EXPECT_TRUE(plainCancel.ends_with(",\"f\":true}")) << plainCancel;
}

TEST(HyperliquidExecutorFullApi, FastCancelNeverRidesWithATriggerOrdersCancel)
{
  Harness h;
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001));  // oid 1000
  h.executor->submitOrder(stopMarket(2, h.btc));                             // oid 1001
  h.executor->submitOrder(trailing(3, h.btc, Side::SELL, 250.0, 0));         // oid 900
  const size_t before = h.signer->l1Calls.size();

  const std::vector<OrderId> ids{1, 2, 3};
  h.executor->cancelOrders(ids);
  ASSERT_GT(h.signer->l1Calls.size(), before);
  bool namedStop = false;
  bool namedTrailing = false;
  for (size_t i = before; i < h.signer->l1Calls.size(); ++i)
  {
    const std::string& a = h.signer->l1Calls[i].actionJson;
    const bool hasStop = a.find("\"o\":1001") != std::string::npos;
    const bool hasTrailing = a.find("\"o\":900") != std::string::npos;
    namedStop |= hasStop;
    namedTrailing |= hasTrailing;
    if (hasStop || hasTrailing)
    {
      EXPECT_EQ(a.find("\"f\""), std::string::npos) << a;
    }
  }
  EXPECT_TRUE(namedStop);
  EXPECT_TRUE(namedTrailing);
}

TEST(HyperliquidExecutorFullApi, FastCancelOffLeavesTheFlagOut)
{
  HyperliquidExecutorOptions options;
  options.fastCancel = false;
  Harness h(std::move(options));
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001));
  const std::vector<OrderId> one{1};
  h.executor->cancelOrders(one);
  EXPECT_EQ(h.signer->l1Calls.back().actionJson,
            R"({"type":"cancel","cancels":[{"a":0,"o":1000}]})");
  h.executor->submitOrder(limitOrder(2, h.btc, Side::BUY, 60000.0, 0.001));
  h.executor->cancelOrder(2);
  EXPECT_EQ(h.signer->l1Calls.back().actionJson.find("\"f\""), std::string::npos);
}

TEST(HyperliquidExecutorFullApi, TimeInForceMapsToTheVenuesTif)
{
  Harness h;
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::GTC));
  h.executor->submitOrder(limitOrder(2, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::IOC));
  h.executor->submitOrder(postOnly(limitOrder(3, h.btc, Side::BUY, 60000.0, 0.001)));
  h.executor->submitOrder(limitOrder(4, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::POST_ONLY));

  const auto actions = h.signedActions();
  ASSERT_EQ(actions.size(), 4u);
  EXPECT_EQ(maskCloids(actions[0]),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Gtc")));
  EXPECT_EQ(maskCloids(actions[1]),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Ioc")));
  EXPECT_EQ(maskCloids(actions[2]),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Alo")));
  EXPECT_EQ(maskCloids(actions[3]),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Alo")));
  for (OrderId id = 1; id <= 4; ++id)
  {
    EXPECT_EQ(h.statusesFor(id), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED}));
  }
}

TEST(HyperliquidExecutorFullApi, FokAndGtdAreRejectedAndNothingIsSent)
{
  Harness h;
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::FOK));
  h.executor->submitOrder(limitOrder(2, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::GTD));
  const std::vector<Order> batch{
      limitOrder(3, h.btc, Side::BUY, 60000.0, 0.001, TimeInForce::FOK),
  };
  h.executor->submitOrders(batch);

  EXPECT_TRUE(h.nothingSent());
  for (OrderId id = 1; id <= 3; ++id)
  {
    EXPECT_EQ(h.statusesFor(id), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}))
        << "order " << id;
    EXPECT_FALSE(h.tracker.exists(id));
  }
}

TEST(HyperliquidExecutorFullApi, TrailingStopByPriceOffsetWithoutActivation)
{
  Harness h;
  Order o = reduceOnly(trailing(1, h.btc, Side::SELL, 250.0, 0));
  h.executor->submitOrder(o);

  ASSERT_EQ(h.signer->l1Calls.size(), 1u);
  EXPECT_EQ(
      h.signer->l1Calls[0].actionJson,
      R"({"type":"trailingStop","asset":0,"isBuy":false,"sz":"0.5","reduceOnly":true,"retracement":{"px":"250"},"activationPx":null})");
}

TEST(HyperliquidExecutorFullApi, TrailingStopByCallbackRateWithActivation)
{
  Harness h;
  h.executor->submitOrder(trailing(1, h.eth, Side::BUY, 0.0, 125, 3100.5));

  ASSERT_EQ(h.signer->l1Calls.size(), 1u);
  EXPECT_EQ(
      h.signer->l1Calls[0].actionJson,
      R"({"type":"trailingStop","asset":1,"isBuy":true,"sz":"0.5","reduceOnly":false,"retracement":{"pct":"1.25%"},"activationPx":"3100.5"})");
}

TEST(HyperliquidExecutorFullApi, TrailingStopPercentIsTheExactDecimalOfTheBasisPoints)
{
  Harness h;
  const std::vector<std::pair<int32_t, std::string>> cases{
      {125, "1.25%"}, {100, "1%"}, {5, "0.05%"}, {1, "0.01%"}, {250, "2.5%"}, {1000, "10%"}};
  OrderId id = 0;
  for (const auto& [bps, pct] : cases)
  {
    h.executor->submitOrder(trailing(++id, h.btc, Side::SELL, 0.0, bps));
    ASSERT_EQ(h.signer->l1Calls.size(), id);
    EXPECT_NE(h.signer->l1Calls.back().actionJson.find(R"("retracement":{"pct":")" + pct + "\"}"),
              std::string::npos)
        << bps << " bps: " << h.signer->l1Calls.back().actionJson;
  }
}

TEST(HyperliquidExecutorFullApi, TrailingStopNeedsExactlyOneOfOffsetAndRate)
{
  Harness h;
  h.executor->submitOrder(trailing(1, h.btc, Side::SELL, 0.0, 0));
  h.executor->submitOrder(trailing(2, h.btc, Side::SELL, 250.0, 125));
  EXPECT_TRUE(h.nothingSent());
  EXPECT_EQ(h.statusesFor(1), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_EQ(h.statusesFor(2), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_FALSE(h.tracker.exists(1));
  EXPECT_FALSE(h.tracker.exists(2));
}

TEST(HyperliquidExecutorFullApi, AcceptedTrailingStopIsPendingTriggerUnderItsOid)
{
  Harness h;
  h.exchangeTransport->replies["trailingStop"].push_back(
      R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":77738308}}})");
  h.executor->submitOrder(trailing(7, h.btc, Side::SELL, 250.0, 0));

  EXPECT_EQ(h.statusesFor(7), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                             OrderEventStatus::PENDING_TRIGGER}));
  const auto st = h.tracker.get(7);
  ASSERT_TRUE(st.has_value());
  EXPECT_EQ(st->exchangeOrderId, "77738308");
  EXPECT_TRUE(h.tracker.isActive(7));
  // A fill of it on the user stream must resolve to the order.
  const auto byOid = h.executor->ledger()->findByOid(77738308);
  ASSERT_TRUE(byOid.has_value());
  EXPECT_EQ(byOid->id, 7u);
}

TEST(HyperliquidExecutorFullApi, RefusedTrailingStopIsRejectedWithTheVenuesReason)
{
  Harness h;
  h.exchangeTransport->replies["trailingStop"].push_back(
      R"({"status":"err","response":"Insufficient margin to place order."})");
  h.executor->submitOrder(trailing(7, h.btc, Side::SELL, 250.0, 0));
  const auto evs = h.eventsFor(7);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
  EXPECT_NE(evs[0].rejectReason.find("Insufficient margin to place order."), std::string::npos)
      << evs[0].rejectReason;
  EXPECT_EQ(h.tracker.getStatus(7), OrderEventStatus::REJECTED);
}

TEST(HyperliquidExecutorFullApi, IcebergIsStillRejected)
{
  Harness h;
  Order o = limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001);
  o.type = OrderType::ICEBERG;
  h.executor->submitOrder(o);
  EXPECT_TRUE(h.nothingSent());
  EXPECT_EQ(h.statusesFor(1), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
}

TEST(HyperliquidExecutorFullApi, BatchGoesOutAsOneActionWithOneSignature)
{
  Harness h;
  const std::vector<Order> batch{
      limitOrder(21, h.btc, Side::BUY, 60000.0, 0.001),
      limitOrder(22, h.eth, Side::SELL, 3000.5, 0.05, TimeInForce::IOC),
      postOnly(limitOrder(23, h.atom, Side::BUY, 5.123, 12.5)),
  };
  h.exchangeTransport->replies["order"].push_back(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
      R"({"resting":{"oid":2001}},)"
      R"({"filled":{"totalSz":"0.05","avgPx":"2999.9","oid":2002}},)"
      R"({"error":"Order must have minimum value of $10."}]}}})");
  h.executor->submitOrders(batch);

  ASSERT_EQ(h.signer->l1Calls.size(), 1u);
  ASSERT_EQ(h.exchangeTransport->calls.size(), 1u);
  const std::string& action = h.signer->l1Calls[0].actionJson;
  EXPECT_EQ(maskCloids(action),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Gtc") + "," +
                        limitWire(1, false, "3000.5", "0.05", false, "Ioc") + "," +
                        limitWire(2, true, "5.123", "12.5", false, "Alo")));
  EXPECT_EQ(actionOf(h.exchangeTransport->calls[0].body), action);

  const auto cloids = cloidsIn(action);
  ASSERT_EQ(cloids.size(), 3u);
  EXPECT_EQ(std::set<std::string>(cloids.begin(), cloids.end()).size(), 3u);

  // Resting.
  EXPECT_EQ(h.statusesFor(21), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED}));
  ASSERT_TRUE(h.tracker.get(21).has_value());
  EXPECT_EQ(h.tracker.get(21)->exchangeOrderId, "2001");
  EXPECT_EQ(h.tracker.get(21)->clientOrderId, cloids[0]);
  EXPECT_TRUE(h.tracker.isActive(21));

  // Filled in full on arrival, after the SUBMITTED every order starts with.
  EXPECT_EQ(h.statusesFor(22),
            (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED, OrderEventStatus::FILLED}));
  const auto fills = h.fillsFor(22);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].status, OrderEventStatus::FILLED);
  EXPECT_EQ(fills[0].fillQty.raw(), qty(0.05).raw());
  EXPECT_EQ(fills[0].fillPrice.raw(), px(2999.9).raw());
  ASSERT_TRUE(h.tracker.get(22).has_value());
  EXPECT_EQ(h.tracker.get(22)->exchangeOrderId, "2002");
  EXPECT_FALSE(h.tracker.isActive(22));

  // Refused on its own, by the venue: it reached it, so SUBMITTED leads.
  const auto rejected = h.eventsFor(23);
  ASSERT_EQ(rejected.size(), 2u);
  EXPECT_EQ(rejected[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(rejected[1].status, OrderEventStatus::REJECTED);
  EXPECT_NE(rejected[1].rejectReason.find("Order must have minimum value of $10."),
            std::string::npos)
      << rejected[1].rejectReason;
  EXPECT_EQ(h.tracker.getStatus(23), OrderEventStatus::REJECTED);

  // The ledger knows the two that reached the venue by cloid and by oid.
  const auto ledger = h.executor->ledger();
  ASSERT_TRUE(ledger);
  for (size_t i = 0; i < 3; ++i)
  {
    const auto byCloid = ledger->findByCloid(cloids[i]);
    ASSERT_TRUE(byCloid.has_value()) << cloids[i];
    EXPECT_EQ(byCloid->id, batch[i].id);
  }
  ASSERT_TRUE(ledger->findByOid(2001).has_value());
  EXPECT_EQ(ledger->findByOid(2001)->id, 21u);
  ASSERT_TRUE(ledger->findByOid(2002).has_value());
  EXPECT_EQ(ledger->findByOid(2002)->id, 22u);
  EXPECT_EQ(ledger->published(22).raw(), qty(0.05).raw());
}

TEST(HyperliquidExecutorFullApi, BatchRefusedAsAWholeRejectsEveryOrder)
{
  Harness h;
  const std::vector<Order> batch{
      limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001),
      limitOrder(2, h.eth, Side::SELL, 3000.5, 0.05),
  };
  h.exchangeTransport->replies["order"].push_back(
      R"({"status":"err","response":"User or API Wallet does not exist."})");
  h.executor->submitOrders(batch);

  ASSERT_EQ(h.exchangeTransport->calls.size(), 1u);
  for (OrderId id : {OrderId{1}, OrderId{2}})
  {
    const auto evs = h.eventsFor(id);
    ASSERT_EQ(evs.size(), 1u) << "order " << id;
    EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
    EXPECT_NE(evs[0].rejectReason.find("User or API Wallet does not exist."), std::string::npos)
        << evs[0].rejectReason;
    EXPECT_EQ(h.tracker.getStatus(id), OrderEventStatus::REJECTED);
  }
}

TEST(HyperliquidExecutorFullApi, BatchTransportErrorRejectsEveryOrder)
{
  Harness h;
  const std::vector<Order> batch{
      limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001),
      limitOrder(2, h.eth, Side::SELL, 3000.5, 0.05),
  };
  h.exchangeTransport->replies["order"].push_back("!connection reset");
  h.executor->submitOrders(batch);
  for (OrderId id : {OrderId{1}, OrderId{2}})
  {
    const auto evs = h.eventsFor(id);
    ASSERT_EQ(evs.size(), 1u) << "order " << id;
    EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
    EXPECT_NE(evs[0].rejectReason.find("connection reset"), std::string::npos);
  }
}

// Trigger and trailing orders are rejected from a batch; the plain orders
// still go out.
TEST(HyperliquidExecutorFullApi, TriggerAndTrailingOrdersCannotBeBatched)
{
  Harness h;
  const std::vector<Order> batch{
      limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001),
      stopMarket(2, h.btc),
      trailing(3, h.btc, Side::SELL, 250.0, 0),
  };
  h.executor->submitOrders(batch);

  EXPECT_EQ(h.statusesFor(2), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_EQ(h.statusesFor(3), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_FALSE(h.tracker.exists(2));
  EXPECT_FALSE(h.tracker.exists(3));
  for (const auto& action : h.signedActions())
  {
    EXPECT_EQ(action.find("trigger"), std::string::npos) << action;
    EXPECT_NE(actionType(action), "trailingStop");
  }

  ASSERT_EQ(h.signedActions().size(), 1u);
  EXPECT_EQ(maskCloids(h.signedActions()[0]),
            orderAction(limitWire(0, true, "60000", "0.001", false, "Gtc")));
  EXPECT_EQ(h.statusesFor(1), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED}));
}

TEST(HyperliquidExecutorFullApi, EmptyBatchSendsNothing)
{
  Harness h;
  h.executor->submitOrders(std::span<const Order>{});
  EXPECT_TRUE(h.nothingSent());
  EXPECT_TRUE(h.events().empty());
}

TEST(HyperliquidExecutorFullApi, CancelsGoAsOneCancelAndOneCancelByCloid)
{
  Harness h;
  h.executor->submitOrder(limitOrder(41, h.btc, Side::BUY, 60000.0, 0.001));  // oid 1000
  h.executor->submitOrder(limitOrder(42, h.eth, Side::BUY, 3000.5, 0.05));    // oid 1001
  // Acknowledged by the venue without an oid: known by cloid only.
  ASSERT_TRUE(
      h.tracker.onSubmitted(limitOrder(43, h.atom, Side::BUY, 5.123, 12.5), "", kCloidOnly));
  const size_t before = h.signer->l1Calls.size();

  h.exchangeTransport->replies["cancel"].push_back(
      R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success",{"error":"Order was never placed, already canceled, or filled."}]}}})");
  const std::vector<OrderId> ids{41, 42, 43};
  h.executor->cancelOrders(ids);

  ASSERT_EQ(h.signer->l1Calls.size(), before + 2);
  const auto cancels = h.exchangeTransport->actionsOfType("cancel");
  const auto byCloid = h.exchangeTransport->actionsOfType("cancelByCloid");
  ASSERT_EQ(cancels.size(), 1u);
  ASSERT_EQ(byCloid.size(), 1u);
  EXPECT_EQ(cancels[0],
            R"({"type":"cancel","cancels":[{"a":0,"o":1000},{"a":1,"o":1001}],"f":true})");
  EXPECT_EQ(byCloid[0], std::string(R"({"type":"cancelByCloid","cancels":[{"asset":2,"cloid":")") +
                            kCloidOnly + R"("}],"f":true})");

  EXPECT_FALSE(h.tracker.isActive(41));
  EXPECT_EQ(h.tracker.getStatus(41), std::optional<OrderEventStatus>{OrderEventStatus::CANCELED});
  EXPECT_FALSE(h.tracker.isActive(43));

  const auto evs = h.eventsFor(42);
  ASSERT_FALSE(evs.empty());
  EXPECT_EQ(evs.back().status, OrderEventStatus::REJECTED);
  EXPECT_NE(evs.back().rejectReason.find("Order was never placed, already canceled, or filled."),
            std::string::npos)
      << evs.back().rejectReason;
  EXPECT_TRUE(h.tracker.isActive(42)) << "a refused cancel leaves the order live";
  for (const auto& e : h.eventsFor(41))
  {
    EXPECT_NE(e.status, OrderEventStatus::REJECTED);
  }
}

TEST(HyperliquidExecutorFullApi, CancelsRefusedAsAWholeAreEachRejected)
{
  Harness h;
  h.executor->submitOrder(limitOrder(41, h.btc, Side::BUY, 60000.0, 0.001));
  h.executor->submitOrder(limitOrder(42, h.eth, Side::BUY, 3000.5, 0.05));
  h.exchangeTransport->replies["cancel"].push_back(
      R"({"status":"err","response":"User or API Wallet does not exist."})");
  const std::vector<OrderId> ids{41, 42};
  h.executor->cancelOrders(ids);

  ASSERT_EQ(h.exchangeTransport->actionsOfType("cancel").size(), 1u);
  for (OrderId id : {OrderId{41}, OrderId{42}})
  {
    const auto evs = h.eventsFor(id);
    ASSERT_FALSE(evs.empty());
    EXPECT_EQ(evs.back().status, OrderEventStatus::REJECTED);
    EXPECT_NE(evs.back().rejectReason.find("User or API Wallet does not exist."),
              std::string::npos);
    EXPECT_TRUE(h.tracker.isActive(id));
  }
}

TEST(HyperliquidExecutorFullApi, NoCancelsSendNothing)
{
  Harness h;
  h.executor->cancelOrders(std::span<const OrderId>{});
  EXPECT_TRUE(h.nothingSent());
}

TEST(HyperliquidExecutorFullApi, OrdersAreInTheLedgerBeforeTheRequestLeaves)
{
  Harness h;
  int checked = 0;
  h.exchangeTransport->onPost = [&](const std::string& body)
  {
    for (const auto& cloid : cloidsIn(body))
    {
      ++checked;
      const auto order = h.executor->ledger()->findByCloid(cloid);
      EXPECT_TRUE(order.has_value()) << "not registered before sending: " << cloid;
    }
  };
  h.executor->submitOrder(limitOrder(1, h.btc, Side::BUY, 60000.0, 0.001));
  const std::vector<Order> batch{limitOrder(2, h.btc, Side::BUY, 59000.0, 0.001),
                                 limitOrder(3, h.eth, Side::SELL, 3000.5, 0.05)};
  h.executor->submitOrders(batch);
  EXPECT_EQ(checked, 3);

  const auto ledger = h.executor->ledger();
  for (OrderId id = 1; id <= 3; ++id)
  {
    const auto st = h.tracker.get(id);
    ASSERT_TRUE(st.has_value());
    const auto byOid = ledger->findByOid(std::stoull(st->exchangeOrderId));
    ASSERT_TRUE(byOid.has_value()) << "oid not bound for order " << id;
    EXPECT_EQ(byOid->id, id);
    const auto byCloid = ledger->findByCloid(st->clientOrderId);
    ASSERT_TRUE(byCloid.has_value());
    EXPECT_EQ(byCloid->id, id);
  }
}

TEST(HyperliquidExecutorFullApi, InlineFillIsPublishedOnceWhicheverDoorReportsIt)
{
  Harness h;
  h.exchangeTransport->replies["order"].push_back(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000","oid":555}}]}}})");
  h.executor->submitOrder(limitOrder(31, h.btc, Side::BUY, 60100.0, 0.4, TimeInForce::IOC));

  const auto fills = h.fillsFor(31);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].status, OrderEventStatus::FILLED);
  EXPECT_EQ(fills[0].fillQty.raw(), qty(0.4).raw());
  EXPECT_EQ(fills[0].fillPrice.raw(), px(60000.0).raw());

  const auto ledger = h.executor->ledger();
  EXPECT_EQ(ledger->published(31).raw(), qty(0.4).raw());
  // The user stream then reports the same execution as two fills.
  EXPECT_FALSE(ledger->onStreamFill(31, 9001, qty(0.25), px(59990.0)).has_value());
  EXPECT_FALSE(ledger->onStreamFill(31, 9002, qty(0.15), px(60016.0)).has_value());
  EXPECT_EQ(h.fillsFor(31).size(), 1u);
}

TEST(HyperliquidExecutorFullApi, InlineFillAfterTheStreamPublishesOnlyTheRest)
{
  auto shared = std::make_shared<HyperliquidOrderLedger>();
  HyperliquidExecutorOptions options;
  options.ledger = shared;
  Harness h(std::move(options));
  ASSERT_EQ(h.executor->ledger().get(), shared.get());

  // The stream reports part of the execution while the request is in flight.
  std::optional<HyperliquidOrderLedger::Increment> streamFirst;
  h.exchangeTransport->onPost = [&](const std::string& body)
  {
    ASSERT_EQ(cloidsIn(body).size(), 1u);
    ASSERT_TRUE(shared->findByCloid(cloidsIn(body)[0]).has_value());
    streamFirst = shared->onStreamFill(31, 7001, qty(0.1), px(59970.0));
  };
  h.exchangeTransport->replies["order"].push_back(
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"filled":{"totalSz":"0.4","avgPx":"60000","oid":555}}]}}})");
  const Order order = limitOrder(31, h.btc, Side::BUY, 60100.0, 0.4, TimeInForce::IOC);
  h.executor->submitOrder(order);

  ASSERT_TRUE(streamFirst.has_value()) << "the stream's fill must resolve to the order";
  EXPECT_EQ(streamFirst->qty.raw(), qty(0.1).raw());

  // The same sequence on a ledger of its own gives what the executor must
  // publish.
  HyperliquidOrderLedger reference;
  ASSERT_TRUE(reference.registerOrder("0x00000000000000000000000000000001", order));
  ASSERT_TRUE(reference.onStreamFill(31, 7001, qty(0.1), px(59970.0)).has_value());
  const auto expected = reference.onInlineTotal(31, qty(0.4), px(60000.0));
  ASSERT_TRUE(expected.has_value());
  EXPECT_EQ(expected->qty.raw(), qty(0.3).raw());
  // (0.4 * 60000 - 0.1 * 59970) / 0.3, to the fixed point's last digit.
  EXPECT_LE(std::abs(expected->price.raw() - px(60010.0).raw()), 1);

  const auto fills = h.fillsFor(31);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].status, OrderEventStatus::FILLED);
  EXPECT_EQ(fills[0].fillQty.raw(), expected->qty.raw());
  EXPECT_EQ(fills[0].fillPrice.raw(), expected->price.raw());

  EXPECT_EQ(shared->published(31).raw(), qty(0.4).raw());
  ASSERT_TRUE(shared->findByOid(555).has_value());
  EXPECT_EQ(shared->findByOid(555)->id, 31u);
  EXPECT_FALSE(shared->onStreamFill(31, 7002, qty(0.3), px(60010.0)).has_value());
  EXPECT_FALSE(shared->onStreamFill(31, 7001, qty(0.1), px(59970.0)).has_value());
}

TEST(HyperliquidExecutorFullApi, WithoutASharedLedgerTheExecutorKeepsItsOwn)
{
  Harness a;
  Harness b;
  ASSERT_TRUE(a.executor->ledger());
  ASSERT_TRUE(b.executor->ledger());
  EXPECT_NE(a.executor->ledger().get(), b.executor->ledger().get());
  EXPECT_EQ(a.executor->ledger().get(), a.executor->ledger().get());
}

// A modify places the replacement under the same cloid with an oid the answer
// does not carry. Stream fills under that cloid and the unknown oid must reach
// the replacement; late fills under the old oid stay with the old order.
TEST(HyperliquidExecutorFullApi, ModifyMovesTheCloidToTheReplacementInTheLedger)
{
  auto shared = std::make_shared<HyperliquidOrderLedger>();
  HyperliquidExecutorOptions options;
  options.ledger = shared;
  Harness h(std::move(options));

  h.executor->submitOrder(postOnly(limitOrder(41, h.btc, Side::BUY, 60000.0, 0.4)));
  const auto st = h.tracker.get(41);
  ASSERT_TRUE(st.has_value());
  const std::string cloid = st->clientOrderId;
  const uint64_t oldOid = std::stoull(st->exchangeOrderId);
  ASSERT_TRUE(shared->onStreamFill(41, 7001, qty(0.1), px(60000.0)).has_value());

  h.executor->replaceOrder(41, postOnly(limitOrder(42, h.btc, Side::BUY, 60100.0, 0.3)));
  ASSERT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);

  // The answer committed the replace: the old order ends REPLACED, naming
  // its replacement, and the event is not due again.
  EXPECT_EQ(h.statusesFor(41), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                              OrderEventStatus::REPLACED}));
  const auto replacedEv = h.eventsFor(41).back();
  EXPECT_EQ(replacedEv.order.id, 41u);
  EXPECT_EQ(replacedEv.newOrder.id, 42u);
  EXPECT_EQ(replacedEv.newOrder.price.raw(), px(60100.0).raw());
  EXPECT_EQ(shared->terminalStatus(41), OrderEventStatus::REPLACED);
  EXPECT_FALSE(shared->takeReplace(41).has_value());
  EXPECT_TRUE(h.eventsFor(42).empty());

  const auto byCloid = shared->findByCloid(cloid);
  ASSERT_TRUE(byCloid.has_value());
  EXPECT_EQ(byCloid->id, 42u);
  EXPECT_EQ(byCloid->price.raw(), px(60100.0).raw());
  EXPECT_EQ(byCloid->quantity.raw(), qty(0.3).raw());
  const auto byOldOid = shared->findByOid(oldOid);
  ASSERT_TRUE(byOldOid.has_value());
  EXPECT_EQ(byOldOid->id, 41u);
  EXPECT_EQ(shared->published(41).raw(), qty(0.1).raw());
  EXPECT_EQ(shared->published(42).raw(), 0);

  const uint64_t newOid = oldOid + 1000;
  const auto fresh = shared->find(cloid, newOid);
  ASSERT_TRUE(fresh.has_value());
  EXPECT_EQ(fresh->id, 42u);
  const auto first = shared->onStreamFill(fresh->id, 7002, qty(0.2), px(60100.0));
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(first->qty.raw(), qty(0.2).raw());
  EXPECT_EQ(first->cumulative.raw(), qty(0.2).raw());
  EXPECT_FALSE(first->complete);

  const auto late = shared->find(cloid, oldOid);
  ASSERT_TRUE(late.has_value());
  EXPECT_EQ(late->id, 41u);
  const auto lateInc = shared->onStreamFill(late->id, 7003, qty(0.05), px(60000.0));
  ASSERT_TRUE(lateInc.has_value());
  EXPECT_EQ(lateInc->cumulative.raw(), qty(0.15).raw());

  // Once the new oid is heard it names the replacement on its own.
  ASSERT_TRUE(shared->bindOid(cloid, newOid));
  const auto bound = shared->find("", newOid);
  ASSERT_TRUE(bound.has_value());
  EXPECT_EQ(bound->id, 42u);
  const auto rest = shared->onStreamFill(bound->id, 7004, qty(0.1), px(60100.0));
  ASSERT_TRUE(rest.has_value());
  EXPECT_EQ(rest->cumulative.raw(), qty(0.3).raw());
  EXPECT_TRUE(rest->complete);
}

// A modify the venue refused, or that never reached it, replaced nothing: the
// cloid still names the order that stays live.
TEST(HyperliquidExecutorFullApi, RefusedModifyLeavesTheLedgerAlone)
{
  Harness h;
  h.executor->submitOrder(postOnly(limitOrder(41, h.btc, Side::BUY, 60000.0, 0.4)));
  const auto st = h.tracker.get(41);
  ASSERT_TRUE(st.has_value());
  const std::string cloid = st->clientOrderId;
  const auto ledger = h.executor->ledger();

  h.exchangeTransport->replies["modify"].push_back(
      R"({"status":"err","response":"Cannot modify canceled or filled order"})");
  h.executor->replaceOrder(41, postOnly(limitOrder(42, h.btc, Side::BUY, 60100.0, 0.3)));
  h.exchangeTransport->replies["modify"].push_back("!connection reset");
  h.executor->replaceOrder(41, postOnly(limitOrder(43, h.btc, Side::BUY, 60200.0, 0.3)));
  ASSERT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 2u);

  const auto byCloid = ledger->findByCloid(cloid);
  ASSERT_TRUE(byCloid.has_value());
  EXPECT_EQ(byCloid->id, 41u);
  const auto noOid = ledger->find(cloid, 0);
  ASSERT_TRUE(noOid.has_value());
  EXPECT_EQ(noOid->id, 41u);
  // The order has its own oid, so an oid it never had is not its.
  EXPECT_FALSE(ledger->find(cloid, std::stoull(st->exchangeOrderId) + 1000).has_value());
  EXPECT_FALSE(ledger->onStreamFill(42, 7001, qty(0.1), px(60100.0)).has_value());
  EXPECT_FALSE(ledger->onStreamFill(43, 7001, qty(0.1), px(60200.0)).has_value());
  EXPECT_TRUE(ledger->onStreamFill(41, 7001, qty(0.1), px(60000.0)).has_value());
}

// A replace naming an order the tracker does not know changes nothing and
// says so, as the simulator does: REPLACE_REJECTED on the order that was asked
// about, with reason unknown_order.
TEST(HyperliquidExecutorFullApi, ReplaceOfAnUnknownOrderIsReplaceRejected)
{
  Harness h;
  const Order n = postOnly(limitOrder(42, h.btc, Side::BUY, 60100.0, 0.3));
  h.executor->replaceOrder(41, n);
  const auto evs = h.eventsFor(41);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::REPLACE_REJECTED);
  EXPECT_EQ(evs[0].rejectReason, kRejectUnknownOrder);
  EXPECT_EQ(evs[0].newOrder.id, 42u);
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());
}

// The replacement is tracked under its own engine id: one the tracker
// already holds, the old order's own included, is refused before the modify
// is sent, and the order stays as it was.
TEST(HyperliquidExecutorFullApi, ReplaceReusingAnEngineIdIsRefusedBeforeSending)
{
  Harness h;
  h.executor->submitOrder(postOnly(limitOrder(41, h.btc, Side::BUY, 60000.0, 0.4)));
  h.executor->submitOrder(postOnly(limitOrder(50, h.btc, Side::BUY, 59000.0, 0.4)));
  const auto ledger = h.executor->ledger();
  const std::string cloid = h.tracker.get(41)->clientOrderId;

  h.executor->replaceOrder(41, postOnly(limitOrder(41, h.btc, Side::BUY, 60100.0, 0.3)));
  h.executor->replaceOrder(41, postOnly(limitOrder(50, h.btc, Side::BUY, 60100.0, 0.3)));
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());
  size_t rejected = 0;
  for (const auto& e : h.eventsFor(41))
  {
    if (e.status == OrderEventStatus::REPLACE_REJECTED)
    {
      ++rejected;
      EXPECT_TRUE(e.rejectReason.find("engine order id") != std::string::npos) << e.rejectReason;
    }
  }
  EXPECT_EQ(rejected, 2u);
  EXPECT_EQ(ledger->findByCloid(cloid)->id, 41u);
  EXPECT_FALSE(h.tracker.get(41)->isTerminal());
}

// The same holds for the id of an order whose submit is on its way and not
// answered.
TEST(HyperliquidExecutorFullApi, ReplaceWithTheIdOfAnUnansweredSubmitIsRefusedBeforeSending)
{
  Harness h;
  h.executor->submitOrder(postOnly(limitOrder(41, h.btc, Side::BUY, 60000.0, 0.4)));
  const std::string cloid = h.tracker.get(41)->clientOrderId;
  bool replaced = false;
  h.exchangeTransport->onPost = [&](const std::string& body)
  {
    if (replaced || actionType(actionOf(body)) != "order")
    {
      return;
    }
    replaced = true;
    ASSERT_TRUE(h.tracker.isActive(50));
    ASSERT_EQ(h.executor->ledger()->findByCloid(cloidsIn(body).at(0))->id, 50u);
    h.executor->replaceOrder(41, postOnly(limitOrder(50, h.btc, Side::BUY, 60100.0, 0.3)));
  };
  h.executor->submitOrder(postOnly(limitOrder(50, h.btc, Side::BUY, 59000.0, 0.4)));
  ASSERT_TRUE(replaced);

  EXPECT_TRUE(h.exchangeTransport->actionsOfType("modify").empty());
  EXPECT_EQ(h.statusesFor(41), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED,
                                                              OrderEventStatus::REPLACE_REJECTED}));
  const auto refused = h.eventsFor(41).back();
  EXPECT_TRUE(refused.rejectReason.find("engine order id") != std::string::npos)
      << refused.rejectReason;
  EXPECT_EQ(h.executor->ledger()->findByCloid(cloid)->id, 41u);
  EXPECT_FALSE(h.tracker.get(41)->isTerminal());
  ASSERT_TRUE(h.tracker.get(50).has_value());
  EXPECT_EQ(h.tracker.get(50)->localOrder.price.raw(), px(59000.0).raw());
}

namespace
{

// Holds every /exchange request until deliver(), then answers each from a
// thread of its own with a plain success, as a real transport answers from
// its delivery thread.
class ThreadedTransport final : public ITransport
{
 public:
  ~ThreadedTransport() override
  {
    for (auto& t : _threads)
    {
      if (t.joinable())
      {
        t.join();
      }
    }
  }

  void post(std::string_view, std::string_view,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)>) override
  {
    std::lock_guard lk(_m);
    _held.push_back(std::move(onSuccess));
  }

  void deliver()
  {
    std::lock_guard lk(_m);
    for (auto& onSuccess : _held)
    {
      _threads.emplace_back(
          [cb = std::move(onSuccess)]() mutable
          {
            cb(R"({"status":"ok","response":{"type":"default"}})");
          });
    }
    _held.clear();
  }

 private:
  std::mutex _m;
  std::vector<MoveOnlyFunction<void(std::string_view)>> _held;
  std::vector<std::thread> _threads;
};

}  // namespace

// A caller may drop the executor from a result callback; the destructor must
// not wait for the callback it is called from.
TEST(HyperliquidExecutorFullApi, DestroyingTheExecutorFromInsideItsOwnCallbackReturns)
{
  auto transport = std::make_shared<ThreadedTransport>();
  auto infoTransport = std::make_shared<InfoTransport>();
  SymbolRegistry registry;
  SymbolInfo si;
  si.exchange = "hyperliquid";
  si.symbol = "BTC";
  si.type = InstrumentType::Future;
  const SymbolId btc = registry.registerSymbol(si);
  OrderTracker tracker;
  auto exchange = std::make_shared<hl::ExchangeClient>(transport, kApiUrl,
                                                       std::make_shared<FakeSigner>(), true);
  auto info = std::make_shared<hl::InfoClient>(infoTransport, kApiUrl);
  auto executor = std::make_unique<HyperliquidOrderExecutor>(exchange, info, &registry, &tracker,
                                                             std::make_shared<NullLogger>());
  ASSERT_TRUE(executor->assetsLoaded());

  std::promise<bool> outcome;
  auto destroyed = outcome.get_future();
  executor->setLeverage(btc, 5, true,
                        [&](bool ok, const std::string&)
                        {
                          executor.reset();
                          outcome.set_value(ok);
                        });
  transport->deliver();

  if (destroyed.wait_for(std::chrono::seconds{10}) != std::future_status::ready)
  {
    // The answering thread is stuck in the destructor and can never be
    // joined, so the process cannot unwind.
    std::fprintf(stderr, "the executor destroyed from inside its own callback never returned\n");
    std::fflush(nullptr);
    std::_Exit(1);
  }
  EXPECT_TRUE(destroyed.get());
  EXPECT_EQ(executor, nullptr);
}

namespace
{

// Counts what is logged once the test has marked the executor gone.
class WatchingLogger final : public ILogger
{
 public:
  void info(std::string_view) override { note(); }
  void warn(std::string_view) override { note(); }
  void error(std::string_view) override { note(); }

  std::atomic<bool> gone{false};
  std::atomic<int> afterGone{0};

 private:
  void note()
  {
    if (gone)
    {
      ++afterGone;
    }
  }
};

// Keeps every answer callback. answer() runs each on a thread of its own and
// joins it, so the handler behind it has finished when answer() returns.
class HandTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)>) override
  {
    std::lock_guard lk(_m);
    _held.push_back(std::move(onSuccess));
  }

  void answer(const std::string& reply)
  {
    std::vector<MoveOnlyFunction<void(std::string_view)>> held;
    {
      std::lock_guard lk(_m);
      held.swap(_held);
    }
    for (auto& onSuccess : held)
    {
      std::thread t(
          [&]
          {
            onSuccess(reply);
          });
      t.join();
    }
  }

 private:
  std::mutex _m;
  std::vector<MoveOnlyFunction<void(std::string_view)>> _held;
};

}  // namespace

// A result callback may destroy the executor; whatever the handler that ran
// it would do next must not happen, since it would run on a freed executor.
// The executor's own logger stands for any member a handler might touch.
TEST(HyperliquidExecutorFullApi, NothingOfTheExecutorRunsAfterACallbackThatDestroyedIt)
{
  using Start = std::function<void(HyperliquidOrderExecutor&, SymbolId, std::function<void()>)>;
  struct Case
  {
    const char* name;
    std::string reply;
    Start start;
  };
  const std::string ok = R"({"status":"ok","response":{"type":"default"}})";
  const std::vector<Case> cases = {
      {"setLeverage", ok,
       [](HyperliquidOrderExecutor& e, SymbolId s, std::function<void()> done)
       {
         e.setLeverage(s, 5, true,
                       [done](bool, const std::string&)
                       {
                         done();
                       });
       }},
      {"updateIsolatedMargin", ok,
       [](HyperliquidOrderExecutor& e, SymbolId s, std::function<void()> done)
       {
         e.updateIsolatedMargin(s, Volume::fromDouble(1.0),
                                [done](bool, const std::string&)
                                {
                                  done();
                                });
       }},
      {"scheduleCancel", ok,
       [](HyperliquidOrderExecutor& e, SymbolId, std::function<void()> done)
       {
         e.scheduleCancel(std::nullopt,
                          [done](bool, const std::string&)
                          {
                            done();
                          });
       }},
      {"submitTwap",
       R"({"status":"ok","response":{"type":"twapOrder","data":{"status":{"running":{"twapId":4242}}}}})",
       [](HyperliquidOrderExecutor& e, SymbolId s, std::function<void()> done)
       {
         HyperliquidTwapRequest r;
         r.symbol = s;
         r.quantity = qty(0.01);
         r.minutes = 30;
         e.submitTwap(r,
                      [done](hl::Result<uint64_t>)
                      {
                        done();
                      });
       }},
      {"cancelTwap",
       R"({"status":"ok","response":{"type":"twapCancel","data":{"status":"success"}}})",
       [](HyperliquidOrderExecutor& e, SymbolId s, std::function<void()> done)
       {
         e.cancelTwap(s, 4242,
                      [done](bool, const std::string&)
                      {
                        done();
                      });
       }},
  };

  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    auto transport = std::make_shared<HandTransport>();
    auto logger = std::make_shared<WatchingLogger>();
    SymbolRegistry registry;
    SymbolInfo si;
    si.exchange = "hyperliquid";
    si.symbol = "BTC";
    si.type = InstrumentType::Future;
    const SymbolId btc = registry.registerSymbol(si);
    OrderTracker tracker;
    auto executor = std::make_unique<HyperliquidOrderExecutor>(
        std::make_shared<hl::ExchangeClient>(transport, kApiUrl, std::make_shared<FakeSigner>(),
                                             true),
        std::make_shared<hl::InfoClient>(std::make_shared<InfoTransport>(), kApiUrl), &registry,
        &tracker, logger);
    ASSERT_TRUE(executor->assetsLoaded());

    bool called = false;
    c.start(*executor, btc,
            [&]
            {
              executor.reset();
              logger->gone = true;
              called = true;
            });
    transport->answer(c.reply);

    EXPECT_TRUE(called);
    EXPECT_EQ(executor, nullptr);
    EXPECT_EQ(logger->afterGone.load(), 0);
  }
}

TEST(HyperliquidExecutorFullApi, UpdateIsolatedMarginSendsMicroUsd)
{
  Harness h;
  static const std::regex isBuy(R"("isBuy":(true|false))");
  ResultRecord add;
  h.executor->updateIsolatedMargin(h.eth, Volume::fromDouble(12.5), add.callback());
  ResultRecord remove;
  h.executor->updateIsolatedMargin(h.btc, Volume::fromDouble(-2.25), remove.callback());

  const auto actions = h.signedActions();
  ASSERT_EQ(actions.size(), 2u);
  EXPECT_TRUE(std::regex_search(actions[0], isBuy)) << actions[0];
  EXPECT_EQ(std::regex_replace(actions[0], isBuy, R"("isBuy":B)"),
            R"({"type":"updateIsolatedMargin","asset":1,"isBuy":B,"ntli":12500000})");
  EXPECT_EQ(std::regex_replace(actions[1], isBuy, R"("isBuy":B)"),
            R"({"type":"updateIsolatedMargin","asset":0,"isBuy":B,"ntli":-2250000})");
  EXPECT_EQ(add.calls, 1);
  EXPECT_TRUE(add.ok);
  EXPECT_EQ(remove.calls, 1);
  EXPECT_TRUE(remove.ok);
}

TEST(HyperliquidExecutorFullApi, UpdateIsolatedMarginReportsTheVenuesRefusal)
{
  Harness h;
  h.exchangeTransport->replies["updateIsolatedMargin"].push_back(
      R"({"status":"err","response":"Cannot remove margin from cross position."})");
  ResultRecord r;
  h.executor->updateIsolatedMargin(h.eth, Volume::fromDouble(-1.0), r.callback());
  EXPECT_EQ(r.calls, 1);
  EXPECT_FALSE(r.ok);
  EXPECT_NE(r.detail.find("Cannot remove margin from cross position."), std::string::npos)
      << r.detail;

  h.exchangeTransport->replies["updateIsolatedMargin"].push_back("!connection reset");
  ResultRecord t;
  h.executor->updateIsolatedMargin(h.eth, Volume::fromDouble(1.0), t.callback());
  EXPECT_EQ(t.calls, 1);
  EXPECT_FALSE(t.ok);
  EXPECT_NE(t.detail.find("connection reset"), std::string::npos) << t.detail;
}

TEST(HyperliquidExecutorFullApi, ScheduleCancelSendsTheTimeInMilliseconds)
{
  Harness h;
  const int64_t at = static_cast<int64_t>(wallMs()) + 60000;
  ResultRecord set;
  h.executor->scheduleCancel(msToUnixNs(at), set.callback());
  ResultRecord clear;
  h.executor->scheduleCancel(std::nullopt, clear.callback());

  const auto actions = h.signedActions();
  ASSERT_EQ(actions.size(), 2u);
  EXPECT_EQ(actions[0], R"({"type":"scheduleCancel","time":)" + std::to_string(at) + "}");
  EXPECT_EQ(actions[1], R"({"type":"scheduleCancel"})");
  EXPECT_EQ(set.calls, 1);
  EXPECT_TRUE(set.ok);
  EXPECT_EQ(clear.calls, 1);
  EXPECT_TRUE(clear.ok);
}

TEST(HyperliquidExecutorFullApi, ScheduleCancelTooSoonIsRefusedLocally)
{
  Harness h;
  ResultRecord soon;
  h.executor->scheduleCancel(msToUnixNs(static_cast<int64_t>(wallMs()) + 1000), soon.callback());
  ResultRecord past;
  h.executor->scheduleCancel(msToUnixNs(static_cast<int64_t>(wallMs()) - 60000), past.callback());

  EXPECT_TRUE(h.nothingSent());
  EXPECT_EQ(soon.calls, 1);
  EXPECT_FALSE(soon.ok);
  EXPECT_FALSE(soon.detail.empty());
  EXPECT_EQ(past.calls, 1);
  EXPECT_FALSE(past.ok);
  EXPECT_FALSE(past.detail.empty());
}

TEST(HyperliquidExecutorFullApi, ScheduleCancelReportsTheVenuesRefusal)
{
  Harness h;
  h.exchangeTransport->replies["scheduleCancel"].push_back(
      R"({"status":"err","response":"Too many cancel triggers today."})");
  ResultRecord r;
  h.executor->scheduleCancel(msToUnixNs(static_cast<int64_t>(wallMs()) + 60000), r.callback());
  EXPECT_EQ(r.calls, 1);
  EXPECT_FALSE(r.ok);
  EXPECT_NE(r.detail.find("Too many cancel triggers today."), std::string::npos) << r.detail;
}

TEST(HyperliquidExecutorFullApi, TwapOrderActionAndItsId)
{
  Harness h;
  h.exchangeTransport->replies["twapOrder"].push_back(
      R"({"status":"ok","response":{"type":"twapOrder","data":{"status":{"running":{"twapId":77738308}}}}})");
  TwapRecord r;
  h.executor->submitTwap(twapRequest(h.btc, 30), r.callback());

  ASSERT_EQ(h.signer->l1Calls.size(), 1u);
  EXPECT_EQ(h.signer->l1Calls[0].actionJson,
            R"({"type":"twapOrder","twap":{"a":0,"b":true,"s":"1.5","r":false,"m":30,"t":true}})");
  EXPECT_EQ(r.calls, 1);
  ASSERT_TRUE(r.result.ok()) << r.result.error;
  EXPECT_EQ(r.result.value, 77738308u);

  HyperliquidTwapRequest sell;
  sell.symbol = h.atom;
  sell.side = Side::SELL;
  sell.quantity = qty(250.0);
  sell.reduceOnly = true;
  sell.minutes = 1440;
  sell.randomize = false;
  h.executor->submitTwap(sell,
                         [](hl::Result<uint64_t>)
                         {
                         });
  ASSERT_EQ(h.signer->l1Calls.size(), 2u);
  EXPECT_EQ(
      h.signer->l1Calls[1].actionJson,
      R"({"type":"twapOrder","twap":{"a":2,"b":false,"s":"250","r":true,"m":1440,"t":false}})");
}

TEST(HyperliquidExecutorFullApi, TwapMinutesOutsideTheVenuesRangeAreRefusedLocally)
{
  Harness h;
  for (int minutes : {0, 4, 1441, -5})
  {
    TwapRecord r;
    h.executor->submitTwap(twapRequest(h.btc, minutes), r.callback());
    EXPECT_EQ(r.calls, 1) << minutes;
    EXPECT_FALSE(r.result.ok()) << minutes;
  }
  EXPECT_TRUE(h.nothingSent());

  TwapRecord shortest;
  h.executor->submitTwap(twapRequest(h.btc, 5), shortest.callback());
  EXPECT_TRUE(shortest.result.ok()) << shortest.result.error;
  EXPECT_EQ(h.signer->l1Calls.size(), 1u);
}

TEST(HyperliquidExecutorFullApi, TwapRefusalsReachTheCallback)
{
  Harness h;
  h.exchangeTransport->replies["twapOrder"].push_back(
      R"json({"status":"ok","response":{"type":"twapOrder","data":{"status":{"error":"Invalid TWAP duration: 1 min(s)"}}}})json");
  TwapRecord perOrder;
  h.executor->submitTwap(twapRequest(h.btc, 30), perOrder.callback());
  EXPECT_EQ(perOrder.calls, 1);
  EXPECT_FALSE(perOrder.result.ok());
  EXPECT_NE(perOrder.result.error.find("Invalid TWAP duration: 1 min(s)"), std::string::npos)
      << perOrder.result.error;

  h.exchangeTransport->replies["twapOrder"].push_back(
      R"({"status":"err","response":"Insufficient margin to place order."})");
  TwapRecord whole;
  h.executor->submitTwap(twapRequest(h.btc, 30), whole.callback());
  EXPECT_EQ(whole.calls, 1);
  EXPECT_FALSE(whole.result.ok());
  EXPECT_NE(whole.result.error.find("Insufficient margin to place order."), std::string::npos)
      << whole.result.error;
}

TEST(HyperliquidExecutorFullApi, CancelTwap)
{
  Harness h;
  ResultRecord ok;
  h.executor->cancelTwap(h.btc, 77738308, ok.callback());
  ASSERT_EQ(h.signer->l1Calls.size(), 1u);
  EXPECT_EQ(h.signer->l1Calls[0].actionJson, R"({"type":"twapCancel","a":0,"t":77738308})");
  EXPECT_EQ(ok.calls, 1);
  EXPECT_TRUE(ok.ok);

  h.exchangeTransport->replies["twapCancel"].push_back(
      R"({"status":"ok","response":{"type":"twapCancel","data":{"status":{"error":"TWAP was never placed, already canceled, or filled."}}}})");
  ResultRecord gone;
  h.executor->cancelTwap(h.eth, 5, gone.callback());
  EXPECT_EQ(h.signer->l1Calls[1].actionJson, R"({"type":"twapCancel","a":1,"t":5})");
  EXPECT_EQ(gone.calls, 1);
  EXPECT_FALSE(gone.ok);
  EXPECT_NE(gone.detail.find("TWAP was never placed, already canceled, or filled."),
            std::string::npos)
      << gone.detail;

  h.exchangeTransport->replies["twapCancel"].push_back(
      R"({"status":"err","response":"User or API Wallet does not exist."})");
  ResultRecord refused;
  h.executor->cancelTwap(h.btc, 6, refused.callback());
  EXPECT_EQ(refused.calls, 1);
  EXPECT_FALSE(refused.ok);
  EXPECT_NE(refused.detail.find("User or API Wallet does not exist."), std::string::npos);
}

TEST(HyperliquidExecutorFullApi, EveryCallBeforeTheAssetMapLoadsIsRefusedLocally)
{
  Harness h({}, /*metaFails=*/true);
  ASSERT_FALSE(h.executor->assetsLoaded());
  ASSERT_TRUE(h.tracker.onSubmitted(limitOrder(50, h.btc, Side::BUY, 60000.0, 0.001), "777",
                                    "0x00000000000000000000000000000050"));

  const std::vector<Order> batch{limitOrder(51, h.btc, Side::BUY, 60000.0, 0.001)};
  h.executor->submitOrders(batch);
  h.executor->submitOrder(trailing(52, h.btc, Side::SELL, 250.0, 0));
  const std::vector<OrderId> cancels{50};
  h.executor->cancelOrders(cancels);
  ResultRecord margin;
  h.executor->updateIsolatedMargin(h.btc, Volume::fromDouble(1.0), margin.callback());
  TwapRecord twap;
  h.executor->submitTwap(twapRequest(h.btc, 30), twap.callback());
  ResultRecord twapCancel;
  h.executor->cancelTwap(h.btc, 1, twapCancel.callback());

  EXPECT_TRUE(h.nothingSent());
  for (OrderId id : {OrderId{51}, OrderId{52}})
  {
    const auto evs = h.eventsFor(id);
    ASSERT_EQ(evs.size(), 1u) << "order " << id;
    EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
    EXPECT_NE(evs[0].rejectReason.find("BTC"), std::string::npos) << evs[0].rejectReason;
  }
  const auto cancelEvs = h.eventsFor(50);
  ASSERT_EQ(cancelEvs.size(), 1u);
  EXPECT_EQ(cancelEvs[0].status, OrderEventStatus::REJECTED);
  EXPECT_NE(cancelEvs[0].rejectReason.find("BTC"), std::string::npos);
  EXPECT_TRUE(h.tracker.isActive(50));

  EXPECT_EQ(margin.calls, 1);
  EXPECT_FALSE(margin.ok);
  EXPECT_NE(margin.detail.find("BTC"), std::string::npos) << margin.detail;
  EXPECT_EQ(twap.calls, 1);
  EXPECT_FALSE(twap.result.ok());
  EXPECT_NE(twap.result.error.find("BTC"), std::string::npos) << twap.result.error;
  EXPECT_EQ(twapCancel.calls, 1);
  EXPECT_FALSE(twapCancel.ok);
  EXPECT_NE(twapCancel.detail.find("BTC"), std::string::npos) << twapCancel.detail;
}

TEST(HyperliquidExecutorFullApi, EveryCallForASymbolTheVenueDoesNotListIsRefusedLocally)
{
  Harness h;
  ASSERT_TRUE(h.tracker.onSubmitted(limitOrder(50, h.doge, Side::BUY, 0.1, 100.0), "777",
                                    "0x00000000000000000000000000000050"));

  const std::vector<Order> batch{limitOrder(51, h.doge, Side::BUY, 0.1, 100.0)};
  h.executor->submitOrders(batch);
  h.executor->submitOrder(trailing(52, h.doge, Side::SELL, 0.01, 0));
  const std::vector<OrderId> cancels{50};
  h.executor->cancelOrders(cancels);
  ResultRecord margin;
  h.executor->updateIsolatedMargin(h.doge, Volume::fromDouble(1.0), margin.callback());
  TwapRecord twap;
  h.executor->submitTwap(twapRequest(h.doge, 30), twap.callback());
  ResultRecord twapCancel;
  h.executor->cancelTwap(h.doge, 1, twapCancel.callback());

  EXPECT_TRUE(h.nothingSent());
  for (OrderId id : {OrderId{50}, OrderId{51}, OrderId{52}})
  {
    const auto evs = h.eventsFor(id);
    ASSERT_EQ(evs.size(), 1u) << "order " << id;
    EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
    EXPECT_NE(evs[0].rejectReason.find("DOGE"), std::string::npos) << evs[0].rejectReason;
  }
  EXPECT_FALSE(margin.ok);
  EXPECT_NE(margin.detail.find("DOGE"), std::string::npos) << margin.detail;
  EXPECT_FALSE(twap.result.ok());
  EXPECT_NE(twap.result.error.find("DOGE"), std::string::npos) << twap.result.error;
  EXPECT_FALSE(twapCancel.ok);
  EXPECT_NE(twapCancel.detail.find("DOGE"), std::string::npos) << twapCancel.detail;
}

TEST(HyperliquidExecutorFullApi, EveryCallForAnUnknownSymbolIdIsRefusedLocally)
{
  Harness h;
  const SymbolId unknown = 9999;
  const std::vector<Order> batch{limitOrder(51, unknown, Side::BUY, 60000.0, 0.001)};
  h.executor->submitOrders(batch);
  h.executor->submitOrder(trailing(52, unknown, Side::SELL, 250.0, 0));
  ResultRecord margin;
  h.executor->updateIsolatedMargin(unknown, Volume::fromDouble(1.0), margin.callback());
  TwapRecord twap;
  h.executor->submitTwap(twapRequest(unknown, 30), twap.callback());
  ResultRecord twapCancel;
  h.executor->cancelTwap(unknown, 1, twapCancel.callback());

  EXPECT_TRUE(h.nothingSent());
  EXPECT_EQ(h.statusesFor(51), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_EQ(h.statusesFor(52), (std::vector<OrderEventStatus>{OrderEventStatus::REJECTED}));
  EXPECT_EQ(margin.calls, 1);
  EXPECT_FALSE(margin.ok);
  EXPECT_FALSE(margin.detail.empty());
  EXPECT_EQ(twap.calls, 1);
  EXPECT_FALSE(twap.result.ok());
  EXPECT_EQ(twapCancel.calls, 1);
  EXPECT_FALSE(twapCancel.ok);
  EXPECT_FALSE(twapCancel.detail.empty());
}
