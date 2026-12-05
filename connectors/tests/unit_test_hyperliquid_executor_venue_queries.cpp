/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid executor where it must ask the venue afterwards: an order
 * whose answer was lost, the oid of a modified order's replacement, the
 * clients pointing at one network, and status events shared with the user
 * stream through the ledger.
 *
 * The /exchange transport answers on the caller's thread, or holds the answer
 * for the test to deliver later from its own thread. The /info transport
 * answers meta from a fixture (BTC = 0, ETH = 1, ATOM = 2) and every other
 * request from what the test set, or fails it.
 *
 * Offline: no network, no key, no signing.
 */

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
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/abstract_logger.h>
#include <lrvx/net/abstract_transport.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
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
constexpr const char* kUser = "0x1111111111111111111111111111111111111111";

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

template <typename F>
bool waitUntil(F&& pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(5000))
{
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!pred())
  {
    if (std::chrono::steady_clock::now() >= end)
    {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

class RecordingLogger final : public ILogger
{
 public:
  void info(std::string_view) override {}
  void warn(std::string_view) override {}
  void error(std::string_view line) override
  {
    std::lock_guard lk(_m);
    _errors.emplace_back(line);
  }

  std::vector<std::string> errors()
  {
    std::lock_guard lk(_m);
    return _errors;
  }

 private:
  std::mutex _m;
  std::vector<std::string> _errors;
};

class FakeSigner final : public hl::ISigner
{
 public:
  std::string address() const override { return "0x00000000000000000000000000000000000000aa"; }

  std::optional<hl::HlSig> signL1(std::string_view, uint64_t, std::optional<std::string_view>,
                                  std::optional<uint64_t>, bool) override
  {
    return hl::HlSig{kSigR, kSigS, 28};
  }

  std::optional<hl::HlSig> signUserSigned(std::string_view, std::string_view,
                                          std::span<const hl::TypedField>) override
  {
    return std::nullopt;
  }
};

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

std::string actionType(const std::string& action)
{
  static const std::regex re(R"re(^\{"type":"([A-Za-z0-9]+)")re");
  std::smatch m;
  return std::regex_search(action, m, re) ? m[1].str() : std::string{};
}

std::string firstCloid(const std::string& s)
{
  static const std::regex cloid(R"re("c":"(0x[0-9a-f]{32})")re");
  std::smatch m;
  return std::regex_search(s, m, cloid) ? m[1].str() : std::string{};
}

// The /exchange side. Each answer is the next one queued for the action's
// type, or a success shaped for it (orders resting under oid 1000, 1001, ...;
// cancels succeeding; a modify accepted; a trailing stop on oid 900). An
// answer starting with '!' is a transport error. With hold set, answers are
// kept for deliver().
class ExchangeTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    const std::string action = actionOf(std::string{body});
    const std::string type = actionType(action);
    std::string reply;
    std::function<void(const std::string&)> hook;
    bool keep = false;
    {
      std::lock_guard lk(_m);
      actions.push_back(action);
      auto& queue = replies[type];
      if (!queue.empty())
      {
        reply = queue.front();
        queue.pop_front();
      }
      else
      {
        reply = defaultReply(type);
      }
      hook = onPost;
      keep = hold;
    }
    if (hook)
    {
      hook(action);
    }
    if (keep)
    {
      std::lock_guard lk(_m);
      held.push_back({std::move(reply), std::move(onSuccess), std::move(onError)});
      return;
    }
    answer(reply, onSuccess, onError);
  }

  void deliver()
  {
    std::vector<Held> out;
    {
      std::lock_guard lk(_m);
      out.swap(held);
    }
    for (auto& h : out)
    {
      answer(h.reply, h.onSuccess, h.onError);
    }
  }

  void queue(const std::string& type, std::string reply)
  {
    std::lock_guard lk(_m);
    replies[type].push_back(std::move(reply));
  }

  std::vector<std::string> actionsOfType(const std::string& type)
  {
    std::lock_guard lk(_m);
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

  std::mutex _m;
  std::vector<std::string> actions;
  std::map<std::string, std::deque<std::string>> replies;
  std::function<void(const std::string& action)> onPost;
  bool hold{false};
  uint64_t nextOid{1000};

 private:
  struct Held
  {
    std::string reply;
    MoveOnlyFunction<void(std::string_view)> onSuccess;
    MoveOnlyFunction<void(std::string_view)> onError;
  };
  std::vector<Held> held;

  static void answer(const std::string& reply, MoveOnlyFunction<void(std::string_view)>& onSuccess,
                     MoveOnlyFunction<void(std::string_view)>& onError)
  {
    if (!reply.empty() && reply[0] == '!')
    {
      onError(std::string_view{reply}.substr(1));
      return;
    }
    onSuccess(reply);
  }

  std::string defaultReply(const std::string& type)
  {
    if (type == "order")
    {
      return R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":)" +
             std::to_string(nextOid++) + "}}]}}}";
    }
    if (type == "cancel" || type == "cancelByCloid")
    {
      return R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success"]}}})";
    }
    if (type == "trailingStop")
    {
      return R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":900}}})";
    }
    return R"({"status":"ok","response":{"type":"default"}})";
  }
};

// The /info side. meta comes from the fixture; a request whose body contains
// a text given to replyTo gets that reply; any other request type is
// answered with the next reply queued for it, then with the last one given,
// and fails while there is none.
class InfoTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    const std::string text{body};
    if (text == R"({"type":"meta"})")
    {
      onSuccess(meta);
      return;
    }
    static const std::regex re(R"re("type":"([A-Za-z]+)")re");
    std::smatch m;
    const std::string type = std::regex_search(text, m, re) ? m[1].str() : std::string{};
    std::string reply;
    {
      std::lock_guard lk(_m);
      requests.push_back(text);
      auto& r = replies[type];
      if (const auto it = std::ranges::find_if(matched,
                                               [&](const auto& m)
                                               {
                                                 return text.find(m.first) != std::string::npos;
                                               });
          it != matched.end())
      {
        reply = it->second;
      }
      else if (r.size() > 1)
      {
        reply = r.front();
        r.pop_front();
      }
      else if (!r.empty())
      {
        reply = r.front();
      }
    }
    if (reply.empty())
    {
      onError("HTTP 503: unavailable");
      return;
    }
    onSuccess(reply);
  }

  void reply(const std::string& type, std::string text)
  {
    std::lock_guard lk(_m);
    replies[type].push_back(std::move(text));
  }

  void replyTo(std::string needle, std::string text)
  {
    std::lock_guard lk(_m);
    matched.emplace_back(std::move(needle), std::move(text));
  }

  std::vector<std::string> requestsOfType(const std::string& type)
  {
    std::lock_guard lk(_m);
    std::vector<std::string> out;
    for (const auto& r : requests)
    {
      if (r.find("\"type\":\"" + type + "\"") != std::string::npos)
      {
        out.push_back(r);
      }
    }
    return out;
  }

  std::string meta{readFixture("meta.json")};

 private:
  std::mutex _m;
  std::vector<std::string> requests;
  std::map<std::string, std::deque<std::string>> replies;
  std::vector<std::pair<std::string, std::string>> matched;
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

HyperliquidExecutorOptions queryOptions()
{
  HyperliquidExecutorOptions o;
  o.accountAddress = kUser;
  o.venueQueryBackoff.assign(400, std::chrono::milliseconds{5});
  return o;
}

struct Harness
{
  std::shared_ptr<ExchangeTransport> exchangeTransport{std::make_shared<ExchangeTransport>()};
  std::shared_ptr<InfoTransport> infoTransport{std::make_shared<InfoTransport>()};
  std::shared_ptr<HyperliquidOrderLedger> ledger{std::make_shared<HyperliquidOrderLedger>()};
  std::shared_ptr<RecordingLogger> logger{std::make_shared<RecordingLogger>()};
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  EventLog log;
  SymbolId btc{0};
  std::unique_ptr<HyperliquidOrderExecutor> executor;

  explicit Harness(HyperliquidExecutorOptions options = queryOptions(),
                   std::string exchangeUrl = kApiUrl, std::string infoUrl = kApiUrl,
                   bool mainnet = true)
  {
    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = "BTC";
    info.type = InstrumentType::Future;
    btc = registry.registerSymbol(info);

    options.ledger = ledger;
    auto exchange = std::make_shared<hl::ExchangeClient>(exchangeTransport, exchangeUrl,
                                                         std::make_shared<FakeSigner>(), mainnet);
    auto infoClient = std::make_shared<hl::InfoClient>(infoTransport, infoUrl);
    executor = std::make_unique<HyperliquidOrderExecutor>(exchange, infoClient, &registry, &tracker,
                                                          logger, std::move(options));
    bus.subscribe(&log);
    bus.start();
    executor->setOrderBus(&bus);
  }

  ~Harness()
  {
    executor.reset();
    bus.stop();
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

  size_t countFor(OrderId id, OrderEventStatus s)
  {
    size_t n = 0;
    for (const auto& e : eventsFor(id))
    {
      n += e.status == s ? 1 : 0;
    }
    return n;
  }

  bool waitStatus(OrderId id, OrderEventStatus s)
  {
    return waitUntil(
        [&]
        {
          return countFor(id, s) > 0;
        });
  }

  Order limit(OrderId id, double price = 60000.0, double size = 0.5) const
  {
    Order o;
    o.id = id;
    o.symbol = btc;
    o.side = Side::BUY;
    o.type = OrderType::LIMIT;
    o.price = Price::fromDouble(price);
    o.quantity = Quantity::fromDouble(size);
    o.timeInForce = TimeInForce::GTC;
    return o;
  }

  // Submits an order the venue rests under the next oid, and returns its cloid.
  std::string rest(const Order& o)
  {
    executor->submitOrder(o);
    const auto orders = exchangeTransport->actionsOfType("order");
    return orders.empty() ? std::string{} : firstCloid(orders.back());
  }
};

std::string frontendOrder(uint64_t oid, const std::string& cloid, const std::string& sz,
                          const std::string& origSz)
{
  return R"({"coin":"BTC","side":"B","limitPx":"60000.0","sz":")" + sz + R"(","oid":)" +
         std::to_string(oid) +
         R"(,"timestamp":1796478205056,"triggerCondition":"N/A","isTrigger":false,)"
         R"("triggerPx":"0.0","children":[],"isPositionTpsl":false,"reduceOnly":false,)"
         R"("orderType":"Limit","origSz":")" +
         origSz + R"(","tif":"Gtc","cloid":")" + cloid + R"("})";
}

std::string orderStatusAnswer(uint64_t oid, const std::string& cloid, const std::string& status,
                              const std::string& sz = "0.5")
{
  return R"({"status":"order","order":{"order":)" + frontendOrder(oid, cloid, sz, "0.5") +
         R"(,"status":")" + status + R"(","statusTimestamp":1796478205777}})";
}

std::string openOrder(uint64_t oid, const std::string& cloid)
{
  return R"({"coin":"BTC","side":"B","limitPx":"58000.0","sz":"0.5","oid":)" + std::to_string(oid) +
         R"(,"timestamp":1796478205777,"origSz":"0.5","cloid":")" + cloid + R"("})";
}

TEST(HyperliquidExecutorClients, ClientsOnDifferentHostsRefuseEveryCall)
{
  Harness h(queryOptions(), "https://api.hyperliquid.xyz", "https://api.hyperliquid-testnet.xyz");
  EXPECT_FALSE(h.executor->assetsLoaded());
  const std::string why = h.executor->assetLoadError(HyperliquidAssetClass::Perp);
  EXPECT_NE(why.find("api.hyperliquid.xyz"), std::string::npos) << why;
  EXPECT_NE(why.find("api.hyperliquid-testnet.xyz"), std::string::npos) << why;

  h.executor->submitOrder(h.limit(1));
  std::optional<std::string> twap;
  h.executor->submitTwap(
      HyperliquidTwapRequest{h.btc, Side::BUY, Quantity::fromDouble(0.01), false, 30, false},
      [&](hl::Result<uint64_t> r)
      {
        twap = r.error;
      });
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  EXPECT_EQ(h.eventsFor(1)[0].rejectReason, why);
  ASSERT_TRUE(twap);
  EXPECT_EQ(*twap, why);
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("order").empty());
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("twapOrder").empty());
}

TEST(HyperliquidExecutorClients, TheNetworkSignedForMustBeTheHostsNetwork)
{
  {
    Harness h(queryOptions(), "https://api.hyperliquid-testnet.xyz",
              "https://api.hyperliquid-testnet.xyz", /*mainnet=*/true);
    EXPECT_FALSE(h.executor->assetsLoaded());
    EXPECT_NE(h.executor->assetLoadError(HyperliquidAssetClass::Perp).find("signs for mainnet"),
              std::string::npos);
    h.executor->submitOrder(h.limit(1));
    EXPECT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
    EXPECT_TRUE(h.exchangeTransport->actionsOfType("order").empty());
  }
  {
    Harness h(queryOptions(), "https://api.hyperliquid.xyz", "https://api.hyperliquid.xyz",
              /*mainnet=*/false);
    EXPECT_FALSE(h.executor->assetsLoaded());
    EXPECT_NE(h.executor->assetLoadError(HyperliquidAssetClass::Perp).find("signs for the testnet"),
              std::string::npos);
  }
  for (const bool mainnet : {true, false})
  {
    const std::string url =
        mainnet ? "https://api.hyperliquid.xyz" : "https://API.hyperliquid-testnet.xyz";
    Harness h(queryOptions(), url, url, mainnet);
    EXPECT_TRUE(h.executor->assetsLoaded()) << url;
  }
}

TEST(HyperliquidExecutorLostAnswer, AnErrorBeforeTheRequestLeftRejectsAtOnce)
{
  Harness h;
  h.exchangeTransport->queue("order", "!websocket is not connected");
  h.executor->submitOrder(h.limit(1));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::REJECTED);
  EXPECT_NE(evs[0].rejectReason.find("websocket is not connected"), std::string::npos);
  EXPECT_FALSE(h.tracker.isActive(1));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.infoTransport->requestsOfType("orderStatus").empty());
}

TEST(HyperliquidExecutorLostAnswer, AnAnswerLostAfterSendingLeavesTheOrderPendingUntilTheVenueSays)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  ASSERT_FALSE(cloid.empty());
  h.exchangeTransport->deliver();

  // Pending: no event, the tracker holds it by its cloid, a cancel reaches it.
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.infoTransport->requestsOfType("orderStatus").size() >= 2;
      }));
  EXPECT_TRUE(h.eventsFor(1).empty()) << "the order may be live: nothing ends it yet";
  ASSERT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->clientOrderId, cloid);
  EXPECT_TRUE(h.tracker.get(1)->exchangeOrderId.empty());
  const std::string ask = h.infoTransport->requestsOfType("orderStatus")[0];
  EXPECT_NE(ask.find(kUser), std::string::npos) << ask;
  EXPECT_NE(ask.find("\"oid\":\"" + cloid + "\""), std::string::npos) << ask;

  h.infoTransport->reply("orderStatus", R"({"status":"unknownOid"})");
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_NE(evs[0].rejectReason.find("never reached the venue"), std::string::npos)
      << evs[0].rejectReason;
  EXPECT_NE(evs[0].rejectReason.find("HTTP 502"), std::string::npos) << evs[0].rejectReason;
  EXPECT_FALSE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
}

TEST(HyperliquidExecutorLostAnswer, WhilePendingACancelGoesByCloid)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!post request timed out after 5000 ms");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1);
      }));
  h.executor->cancelOrder(1);
  const auto cancels = h.exchangeTransport->actionsOfType("cancelByCloid");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find(cloid), std::string::npos) << cancels[0];
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
}

TEST(HyperliquidExecutorLostAnswer, AnOrderTheVenueHoldsGetsItsOidAndIsSubmitted)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!Recv failure: Connection reset by peer");
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(4242, cloid, "open"));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;

  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::SUBMITTED));
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(1)->exchangeOrderId == "4242";
      }));
  EXPECT_EQ(h.ledger->oidOf(1), 4242u);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("4242"), 1u);
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.eventsFor(1).size(), 1u);

  h.executor->cancelOrder(1);
  const auto cancels = h.exchangeTransport->actionsOfType("cancel");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find("\"o\":4242"), std::string::npos) << cancels[0];
}

TEST(HyperliquidExecutorLostAnswer, AnOrderTheVenueCanceledOrFilledEndsAsTheVenueSays)
{
  {
    Harness h;
    h.exchangeTransport->hold = true;
    h.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(77, cloid, "marginCanceled"));
    h.exchangeTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
    const auto evs = h.eventsFor(1);
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].status, OrderEventStatus::SUBMITTED);
    EXPECT_EQ(evs[1].rejectReason, "marginCanceled");
    EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
    EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::CANCELED);
  }
  {
    Harness h;
    h.exchangeTransport->hold = true;
    h.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(78, cloid, "filled", "0.0"));
    h.exchangeTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::ACCEPTED));
    const auto evs = h.eventsFor(1);
    ASSERT_EQ(evs.size(), 2u);
    // orderStatus carries no price: the size goes out on the order, not as a
    // fill that would move a position at price 0.
    EXPECT_EQ(evs[1].order.filledQuantity, Quantity::fromDouble(0.5));
    EXPECT_EQ(evs[1].fillQty.raw(), 0);
    EXPECT_EQ(h.ledger->oidOf(1), 78u);
  }
  {
    Harness h;
    h.exchangeTransport->hold = true;
    h.exchangeTransport->queue("order", "!HTTP 504: gateway timeout");
    const std::string cloid = h.rest(h.limit(1));
    h.infoTransport->reply("orderStatus", orderStatusAnswer(79, cloid, "badAloPxRejected"));
    h.exchangeTransport->deliver();
    ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REJECTED));
    // The venue had the order and refused it: SUBMITTED leads, as it would
    // have had the answer come.
    const auto evs = h.eventsFor(1);
    ASSERT_EQ(evs.size(), 2u);
    EXPECT_EQ(evs[0].status, OrderEventStatus::SUBMITTED);
    EXPECT_EQ(evs[1].status, OrderEventStatus::REJECTED);
    EXPECT_EQ(evs[1].rejectReason, "badAloPxRejected");
    EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REJECTED);
  }
}

TEST(HyperliquidExecutorLostAnswer, WithNoAccountToAskForTheOrderStaysPending)
{
  HyperliquidExecutorOptions options = queryOptions();
  options.accountAddress.reset();
  Harness h(std::move(options));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.infoTransport->requestsOfType("orderStatus").empty());
  EXPECT_TRUE(h.eventsFor(1).empty());
  EXPECT_TRUE(h.tracker.isActive(1));
}

TEST(HyperliquidExecutorLostAnswer, AVaultsOrdersAreAskedForUnderTheVault)
{
  constexpr const char* kVault = "0xabcdef0123456789abcdef0123456789abcdef01";
  HyperliquidExecutorOptions options = queryOptions();
  options.vaultAddress = kVault;
  Harness h(std::move(options));
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  EXPECT_NE(h.infoTransport->requestsOfType("orderStatus")[0].find(kVault), std::string::npos);
}

TEST(HyperliquidExecutorLostAnswer, ALostTrailingStopCannotBeAskedForAndIsNotEnded)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("trailingStop", "!HTTP 502: bad gateway");
  Order o;
  o.id = 3;
  o.symbol = h.btc;
  o.side = Side::SELL;
  o.type = OrderType::TRAILING_STOP;
  o.quantity = Quantity::fromDouble(0.5);
  o.trailingOffset = Price::fromDouble(100.0);
  h.executor->submitOrder(o);
  h.exchangeTransport->deliver();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.eventsFor(3).empty());
  EXPECT_TRUE(h.infoTransport->requestsOfType("orderStatus").empty());
  EXPECT_FALSE(h.ledger->terminalStatus(3).has_value());
}

TEST(HyperliquidExecutorModify, TheReplacementLearnsItsOidFromOpenOrdersNeverTheOldOne)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  ASSERT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
  // The venue's view can lag: first only the old order under the cloid.
  h.infoTransport->reply("openOrders", "[" + openOrder(1000, cloid) + "]");
  h.infoTransport->reply("openOrders", "[" + openOrder(31, "0x0000000000000000000000000000abcd") +
                                           "," + openOrder(5555, cloid) + "]");
  Order n = h.limit(2, 58000.0);
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);

  ASSERT_TRUE(h.tracker.get(2).has_value());
  EXPECT_NE(h.tracker.get(2)->exchangeOrderId, "1000") << "the old oid names the old order";
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.get(2)->exchangeOrderId == "5555";
      }));
  EXPECT_EQ(h.ledger->findByOid(5555)->id, 2u);
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 1u);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("5555"), 2u);
  const auto asked = h.infoTransport->requestsOfType("openOrders");
  ASSERT_GE(asked.size(), 2u);
  EXPECT_NE(asked[0].find(kUser), std::string::npos) << asked[0];

  h.executor->cancelOrder(2);
  const auto cancels = h.exchangeTransport->actionsOfType("cancel");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find("\"o\":5555"), std::string::npos) << cancels[0];
}

TEST(HyperliquidExecutorModify, AnOidTheStreamBoundFirstIsTakenWithoutAsking)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->onPost = [&](const std::string& action)
  {
    if (actionType(action) == "modify")
    {
      // The venue's frame for the modify, before its answer.
      h.ledger->bindOid(cloid, 6000);
    }
  };
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  EXPECT_EQ(h.tracker.get(2)->exchangeOrderId, "6000");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_TRUE(h.infoTransport->requestsOfType("openOrders").empty());
  // The bind committed the replace; nothing took its REPLACED, so the
  // modify's answer publishes it, once.
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  const auto evs = h.eventsFor(1);
  EXPECT_EQ(std::count_if(evs.begin(), evs.end(),
                          [](const OrderEvent& e)
                          {
                            return e.status == OrderEventStatus::REPLACED;
                          }),
            1);
  EXPECT_EQ(evs.back().newOrder.id, 2u);
}

TEST(HyperliquidExecutorModify, UntilItsOidIsKnownTheReplacementIsCancelledByCloid)
{
  Harness h;
  const std::string cloid = h.rest(h.limit(1));
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  ASSERT_TRUE(h.tracker.get(2).has_value());
  ASSERT_TRUE(h.tracker.get(2)->exchangeOrderId.empty());
  h.executor->cancelOrder(2);
  const auto cancels = h.exchangeTransport->actionsOfType("cancelByCloid");
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].find(cloid), std::string::npos) << cancels[0];
  EXPECT_TRUE(h.exchangeTransport->actionsOfType("cancel").empty());
  // The replacement has ended in the tracker: the oid is no longer looked for.
  const size_t asked = h.infoTransport->requestsOfType("openOrders").size();
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  EXPECT_LE(h.infoTransport->requestsOfType("openOrders").size(), asked + 1);
}

TEST(HyperliquidExecutorModify, AnOrderWithoutACloidNeverHandsItsOidToTheReplacement)
{
  Harness h;
  // An order this executor did not place: the tracker has its oid only.
  h.tracker.onSubmitted(h.limit(1), "777");
  h.executor->replaceOrder(1, h.limit(2, 58000.0));
  ASSERT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  ASSERT_TRUE(h.tracker.get(2).has_value());
  EXPECT_TRUE(h.tracker.get(2)->exchangeOrderId.empty());
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("777"), 1u);
  // Not in the ledger, so not claimed there: the answer publishes the
  // REPLACED itself.
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].newOrder.id, 2u);
}

// While an order whose answer was lost is asked for by cloid, a modify of it
// goes through, and the answer under the cloid names the replacement. The
// order ends with one REPLACED; the replacement's status is not applied to it.
TEST(HyperliquidExecutorLostAnswer,
     AnAnswerUnderTheCloidThatNamesTheReplacementEndsTheOrderReplaced)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1) && !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  // The user stream bound the order's own oid from its "open" report.
  ASSERT_TRUE(h.ledger->bindOid(cloid, 4000));

  h.exchangeTransport->hold = true;
  Order n = h.limit(2, 58000.0);
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);
  ASSERT_EQ(h.exchangeTransport->actionsOfType("modify").size(), 1u);
  h.infoTransport->reply("orderStatus", orderStatusAnswer(6000, cloid, "canceled"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACED));
  EXPECT_EQ(h.ledger->findByOid(6000)->id, 2u);
  EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::REPLACED);
  EXPECT_FALSE(h.tracker.get(1)->exchangeOrderId == "6000")
      << "the replacement's oid was given to the order it replaced";
  EXPECT_NE(h.tracker.getStatus(1), OrderEventStatus::CANCELED);

  h.exchangeTransport->deliver();
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::REPLACED);
  // The venue had the order (it modified it), and nothing of it went out
  // before: its sequence is SUBMITTED, then its end.
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 2u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::SUBMITTED);
  EXPECT_EQ(evs[1].status, OrderEventStatus::REPLACED);
  EXPECT_EQ(evs[1].newOrder.id, 2u);
  EXPECT_TRUE(h.eventsFor(2).empty());
}

// A modify refused while the order's answer is lost is about the request,
// not the order: when the venue later reports the order, its SUBMITTED still
// goes out.
TEST(HyperliquidExecutorLostAnswer, ARefusedModifyOfAPendingOrderDoesNotCostItsSubmitted)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1);
      }));
  // A trigger order cannot be a modify's replacement: refused locally.
  Order stop = h.limit(2, 58000.0);
  stop.type = OrderType::STOP_LIMIT;
  stop.triggerPrice = stop.price;
  h.executor->replaceOrder(1, stop);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));

  h.infoTransport->reply("orderStatus", orderStatusAnswer(4242, cloid, "open"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::SUBMITTED));
  std::vector<OrderEventStatus> statuses;
  for (const auto& e : h.eventsFor(1))
  {
    statuses.push_back(e.status);
  }
  EXPECT_EQ(statuses, (std::vector<OrderEventStatus>{OrderEventStatus::REPLACE_REJECTED,
                                                     OrderEventStatus::SUBMITTED}));
}

// Waits until the executor has stopped asking orderStatus, and says whether it
// did within the wait.
bool orderStatusAskingStops(Harness& h)
{
  size_t before = h.infoTransport->requestsOfType("orderStatus").size();
  for (int i = 0; i < 40; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const size_t now = h.infoTransport->requestsOfType("orderStatus").size();
    if (now == before)
    {
      return true;
    }
    before = now;
  }
  return false;
}

// Whether the executor logged an error naming `text`.
bool loggedError(Harness& h, const std::string& text)
{
  return std::ranges::any_of(h.logger->errors(),
                             [&](const std::string& line)
                             {
                               return line.find(text) != std::string::npos;
                             });
}

// The order's events, by status.
std::vector<OrderEventStatus> statusesOf(Harness& h, OrderId id)
{
  std::vector<OrderEventStatus> out;
  for (const auto& e : h.eventsFor(id))
  {
    out.push_back(e.status);
  }
  return out;
}

// The answer under the cloid names another order's oid while the order has
// none of its own: the executor has nothing else to ask by, logs it, and
// leaves the order pending.
TEST(HyperliquidExecutorLostAnswer, AnAnswerNamingAnotherOrdersOidWithNoOwnOidIsLoggedAndPending)
{
  Harness h;
  h.rest(h.limit(5));
  ASSERT_EQ(h.ledger->findByOid(1000)->id, 5u);

  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return loggedError(h, "names oid 1000");
      }));
  ASSERT_TRUE(orderStatusAskingStops(h));

  for (const auto& ask : h.infoTransport->requestsOfType("orderStatus"))
  {
    EXPECT_NE(ask.find("\"oid\":\"" + cloid + "\""), std::string::npos)
        << "asked by something other than the cloid: " << ask;
  }
  EXPECT_TRUE(loggedError(h, "stays pending"));
  EXPECT_TRUE(h.eventsFor(1).empty());
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_TRUE(h.tracker.get(1)->exchangeOrderId.empty());
  EXPECT_FALSE(h.ledger->oidOf(1).has_value());
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 5u);
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("1000"), 5u);
  EXPECT_TRUE(h.tracker.isActive(5));
}

// The answer under the cloid names another order's oid, but the user stream
// had bound an oid of the order's own: the executor asks by that oid and
// settles the order from that answer.
TEST(HyperliquidExecutorLostAnswer, AnAnswerNamingAnotherOrdersOidSendsTheAskToTheOrdersOwnOid)
{
  Harness h;
  h.rest(h.limit(5));
  ASSERT_EQ(h.ledger->findByOid(1000)->id, 5u);

  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1) && !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  ASSERT_TRUE(h.ledger->bindOid(cloid, 4000));

  h.infoTransport->replyTo("\"oid\":4000", orderStatusAnswer(4000, cloid, "open"));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(1000, cloid, "canceled"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::SUBMITTED));
  ASSERT_TRUE(orderStatusAskingStops(h));

  EXPECT_EQ(statusesOf(h, 1), (std::vector<OrderEventStatus>{OrderEventStatus::SUBMITTED}));
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "4000");
  EXPECT_EQ(h.ledger->findByOid(1000)->id, 5u);
  EXPECT_TRUE(h.tracker.isActive(5));
  EXPECT_EQ(*h.tracker.findLocalIdByExchangeOrderId("1000"), 5u);
}

// A modify of the pending order was given up after its answer was lost, but
// the venue had carried it out and the replacement was since cancelled by
// cloid. The answer under the cloid names the replacement's oid, which the
// order refuses; the executor asks by the order's own oid and settles it from
// that answer.
TEST(HyperliquidExecutorLostAnswer, AnAnswerNamingAGivenUpModifysOidSendsTheAskToTheOrdersOwnOid)
{
  Harness h;
  h.exchangeTransport->hold = true;
  h.exchangeTransport->queue("order", "!HTTP 502: bad gateway");
  const std::string cloid = h.rest(h.limit(1));
  h.exchangeTransport->deliver();
  h.exchangeTransport->hold = false;
  ASSERT_TRUE(waitUntil(
      [&]
      {
        return h.tracker.isActive(1) && !h.infoTransport->requestsOfType("orderStatus").empty();
      }));
  ASSERT_TRUE(h.ledger->bindOid(cloid, 4000));

  h.exchangeTransport->queue("modify", "!HTTP 504: gateway timeout");
  Order n = h.limit(2, 58000.0);
  n.flags.postOnly = 1;
  h.executor->replaceOrder(1, n);
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::REPLACE_REJECTED));
  ASSERT_FALSE(h.ledger->replaced(1));

  h.infoTransport->replyTo("\"oid\":4000", orderStatusAnswer(4000, cloid, "canceled"));
  h.infoTransport->reply("orderStatus", orderStatusAnswer(6000, cloid, "canceled"));
  ASSERT_TRUE(h.waitStatus(1, OrderEventStatus::CANCELED));
  ASSERT_TRUE(orderStatusAskingStops(h));

  EXPECT_FALSE(h.ledger->findByOid(6000).has_value());
  EXPECT_EQ(h.ledger->oidOf(1), 4000u);
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "4000");
  EXPECT_FALSE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.getStatus(1), OrderEventStatus::CANCELED);
  EXPECT_EQ(statusesOf(h, 1), (std::vector<OrderEventStatus>{OrderEventStatus::REPLACE_REJECTED,
                                                             OrderEventStatus::SUBMITTED,
                                                             OrderEventStatus::CANCELED}));
  EXPECT_FALSE(loggedError(h, "stays pending"));
}

TEST(HyperliquidExecutorStatus, NoSubmittedAfterTheStreamsAccepted)
{
  Harness h;
  h.exchangeTransport->onPost = [&](const std::string& action)
  {
    if (actionType(action) == "order")
    {
      EXPECT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::ACCEPTED));
    }
  };
  h.rest(h.limit(1));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::SUBMITTED), 0u);
  EXPECT_TRUE(h.tracker.isActive(1));
  EXPECT_EQ(h.tracker.get(1)->exchangeOrderId, "1000");
}

TEST(HyperliquidExecutorStatus, ARefusalTheStreamReportedFirstIsNotRepeated)
{
  {
    Harness h;
    h.exchangeTransport->queue("order",
                               R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                               R"({"error":"Order has invalid price."}]}}})");
    h.exchangeTransport->onPost = [&](const std::string&)
    {
      EXPECT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::REJECTED));
    };
    h.rest(h.limit(1));
    EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 0u);
  }
  {
    Harness h;
    h.exchangeTransport->queue("order",
                               R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                               R"({"error":"Order has invalid price."}]}}})");
    h.rest(h.limit(1));
    EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 1u);
    EXPECT_FALSE(h.ledger->claimStatus(1, OrderEventStatus::REJECTED))
        << "the stream's reject status of the same order must not go out again";
  }
}

TEST(HyperliquidExecutorStatus, ATrailingStopIsPendingAndNeverAccepted)
{
  Harness h;
  Order o;
  o.id = 3;
  o.symbol = h.btc;
  o.side = Side::SELL;
  o.type = OrderType::TRAILING_STOP;
  o.quantity = Quantity::fromDouble(0.5);
  o.trailingOffset = Price::fromDouble(100.0);
  h.executor->submitOrder(o);
  EXPECT_EQ(h.countFor(3, OrderEventStatus::SUBMITTED), 1u);
  EXPECT_EQ(h.countFor(3, OrderEventStatus::PENDING_TRIGGER), 1u);
  EXPECT_FALSE(h.ledger->claimStatus(3, OrderEventStatus::ACCEPTED));
}

TEST(HyperliquidExecutorStatus, AFillAfterAnotherEndIsAFillNotASecondEnd)
{
  Harness h;
  h.exchangeTransport->queue("order",
                             R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                             R"({"filled":{"totalSz":"0.5","avgPx":"60000.0","oid":1234}}]}}})");
  h.exchangeTransport->onPost = [&](const std::string&)
  {
    EXPECT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::CANCELED));
  };
  h.rest(h.limit(1));
  const auto evs = h.eventsFor(1);
  ASSERT_EQ(evs.size(), 1u);
  EXPECT_EQ(evs[0].status, OrderEventStatus::PARTIALLY_FILLED);
  EXPECT_EQ(evs[0].fillQty, Quantity::fromDouble(0.5));
  EXPECT_EQ(evs[0].order.filledQuantity, Quantity::fromDouble(0.5));
}

TEST(HyperliquidExecutorStatus, ACompletingFillClaimsTheEnd)
{
  Harness h;
  h.exchangeTransport->queue("order",
                             R"({"status":"ok","response":{"type":"order","data":{"statuses":[)"
                             R"({"filled":{"totalSz":"0.5","avgPx":"60000.0","oid":1234}}]}}})");
  h.rest(h.limit(1));
  EXPECT_EQ(h.countFor(1, OrderEventStatus::FILLED), 1u);
  EXPECT_EQ(h.ledger->terminalStatus(1), OrderEventStatus::FILLED);
  EXPECT_FALSE(h.ledger->claimStatus(1, OrderEventStatus::CANCELED));
}

TEST(HyperliquidExecutorStatus, ARefusedCancelOfAnEndedOrderIsNotPublished)
{
  Harness h;
  h.rest(h.limit(1));
  ASSERT_TRUE(h.ledger->claimStatus(1, OrderEventStatus::FILLED));
  h.exchangeTransport->queue(
      "cancel", R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[)"
                R"({"error":"Order was never placed, already canceled, or filled."}]}}})");
  h.executor->cancelOrder(1);
  EXPECT_EQ(h.exchangeTransport->actionsOfType("cancel").size(), 1u);
  EXPECT_EQ(h.countFor(1, OrderEventStatus::REJECTED), 0u);

  // While the order has not ended, the refusal is reported.
  h.rest(h.limit(2));
  h.exchangeTransport->queue(
      "cancel", R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[)"
                R"({"error":"Order was never placed, already canceled, or filled."}]}}})");
  h.executor->cancelOrder(2);
  ASSERT_EQ(h.countFor(2, OrderEventStatus::REJECTED), 1u);
  EXPECT_FALSE(h.ledger->terminalStatus(2).has_value())
      << "a refused cancel is not the order's end";
}

}  // namespace
