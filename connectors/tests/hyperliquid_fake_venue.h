/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A Hyperliquid the executor tests can script: the /exchange and /info
 * endpoints as in-process transports, a signer that signs nothing real, and a
 * harness that puts an executor, and when asked a user stream, on one ledger,
 * tracker and bus.
 *
 * Offline: no network, no key, no signing.
 */

#pragma once

#include "hyperliquid_stream_frames.h"

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_executor.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_user_stream.h"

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
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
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
#include <thread>
#include <utility>
#include <vector>

namespace lrvx::hltest
{

inline constexpr const char* kApiUrl = "https://api.example.test";

inline constexpr const char* kSigR =
    "0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e";
inline constexpr const char* kSigS =
    "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e";

inline std::string readFixture(const std::string& name)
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

inline size_t countOf(std::string_view text, std::string_view needle)
{
  size_t n = 0;
  for (size_t at = text.find(needle); at != std::string_view::npos;
       at = text.find(needle, at + needle.size()))
  {
    ++n;
  }
  return n;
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

// Signs nothing: every signature is the same, or missing while `refuse` is
// set.
class FakeSigner final : public hl::ISigner
{
 public:
  std::string address() const override { return "0x00000000000000000000000000000000000000aa"; }

  std::optional<hl::HlSig> signL1(std::string_view, uint64_t, std::optional<std::string_view>,
                                  std::optional<uint64_t>, bool) override
  {
    if (refuse)
    {
      return std::nullopt;
    }
    return hl::HlSig{kSigR, kSigS, 28};
  }

  std::optional<hl::HlSig> signUserSigned(std::string_view, std::string_view,
                                          std::span<const hl::TypedField>) override
  {
    return std::nullopt;
  }

  std::atomic<bool> refuse{false};
};

inline std::string actionOf(const std::string& body)
{
  const std::string head = "{\"action\":";
  const auto end = body.find(",\"nonce\":");
  if (body.rfind(head, 0) != 0 || end == std::string::npos)
  {
    return "<malformed body: " + body + ">";
  }
  return body.substr(head.size(), end - head.size());
}

inline std::string actionType(const std::string& action)
{
  static const std::regex re(R"re(^\{"type":"([A-Za-z0-9]+)")re");
  std::smatch m;
  return std::regex_search(action, m, re) ? m[1].str() : std::string{};
}

// The client order ids an order action carries, in the action's order.
inline std::vector<std::string> cloidsOf(const std::string& action)
{
  static const std::regex cloid(R"re("c":"(0x[0-9a-f]{32})")re");
  std::vector<std::string> out;
  for (auto it = std::sregex_iterator(action.begin(), action.end(), cloid);
       it != std::sregex_iterator(); ++it)
  {
    out.push_back((*it)[1].str());
  }
  return out;
}

inline std::string firstCloid(const std::string& s)
{
  const auto all = cloidsOf(s);
  return all.empty() ? std::string{} : all.front();
}

// An answer to an order action, one status per order.
inline std::string orderAnswer(const std::vector<std::string>& statuses)
{
  std::string list;
  for (const auto& s : statuses)
  {
    list += list.empty() ? s : "," + s;
  }
  return R"({"status":"ok","response":{"type":"order","data":{"statuses":[)" + list + "]}}}";
}

inline std::string resting(uint64_t oid)
{
  return R"({"resting":{"oid":)" + std::to_string(oid) + "}}";
}

inline std::string filled(uint64_t oid, const std::string& totalSz)
{
  return R"({"filled":{"totalSz":")" + totalSz + R"(","avgPx":"60000.0","oid":)" +
         std::to_string(oid) + "}}";
}

// The /exchange side. Each answer is the next one queued for the action's
// type, or a success shaped for it (orders resting under oid 1000, 1001, ...;
// cancels succeeding; a modify accepted; a trailing stop on oid 900). An
// answer starting with '!' is a transport error. With hold set, answers are
// kept for deliver(); holdType keeps those of one action type only.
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
        reply = defaultReply(type, action);
      }
      hook = onPost;
      keep = hold && (holdType.empty() || holdType == type);
    }
    if (hook)
    {
      hook(action);
    }
    if (keep)
    {
      std::lock_guard lk(_m);
      held.push_back({type, std::move(reply), std::move(onSuccess), std::move(onError)});
      return;
    }
    answer(reply, onSuccess, onError);
  }

  // Answers what was held, or only the requests of one action type.
  void deliver(const std::string& type = {})
  {
    std::vector<Held> out;
    {
      std::lock_guard lk(_m);
      std::vector<Held> rest;
      for (auto& h : held)
      {
        (type.empty() || h.type == type ? out : rest).push_back(std::move(h));
      }
      held = std::move(rest);
    }
    for (auto& h : out)
    {
      answer(h.reply, h.onSuccess, h.onError);
    }
  }

  // Answers one of the held requests, counted from the oldest.
  void deliverAt(size_t index)
  {
    std::optional<Held> one;
    {
      std::lock_guard lk(_m);
      ASSERT_LT(index, held.size());
      one.emplace(std::move(held[index]));
      held.erase(held.begin() + static_cast<std::ptrdiff_t>(index));
    }
    answer(one->reply, one->onSuccess, one->onError);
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

  std::vector<std::string> allActions()
  {
    std::lock_guard lk(_m);
    return actions;
  }

  std::mutex _m;
  std::vector<std::string> actions;
  std::map<std::string, std::deque<std::string>> replies;
  std::function<void(const std::string& action)> onPost;
  bool hold{false};
  std::string holdType;
  uint64_t nextOid{1000};

 private:
  struct Held
  {
    std::string type;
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

  std::string defaultReply(const std::string& type, const std::string& action)
  {
    if (type == "order")
    {
      std::vector<std::string> statuses;
      for (size_t n = std::max<size_t>(countOf(action, "{\"a\":"), 1); n != 0; --n)
      {
        statuses.push_back(resting(nextOid++));
      }
      return orderAnswer(statuses);
    }
    if (type == "cancel" || type == "cancelByCloid")
    {
      const size_t n = countOf(action, type == "cancel" ? "{\"a\":" : "{\"asset\":");
      std::string list = "\"success\"";
      for (size_t i = 1; i < n; ++i)
      {
        list += ",\"success\"";
      }
      return R"({"status":"ok","response":{"type":"cancel","data":{"statuses":[)" + list + "]}}}";
    }
    if (type == "trailingStop")
    {
      return R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":900}}})";
    }
    return R"({"status":"ok","response":{"type":"default"}})";
  }
};

// The /info side. The asset maps come from the fixtures; a request whose body
// contains a text given to replyTo gets the next reply given for that text;
// any other request type is answered with the next reply queued for it. The
// last reply is repeated, and a request with no reply fails. A reply starting
// with '!' is a transport error. With hold set, answers are kept for
// deliver().
class InfoTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    const std::string text{body};
    if (const auto assets = assetMap(text))
    {
      onSuccess(*assets);
      return;
    }
    static const std::regex re(R"re("type":"([A-Za-z]+)")re");
    std::smatch m;
    const std::string type = std::regex_search(text, m, re) ? m[1].str() : std::string{};
    std::string reply;
    std::function<void(const std::string&)> hook;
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
        reply = next(it->second);
      }
      else
      {
        reply = next(r);
      }
      hook = onRequest;
    }
    if (hook)
    {
      hook(text);
    }
    {
      std::lock_guard lk(_m);
      if (hold)
      {
        held.push_back({std::move(reply), std::move(onSuccess), std::move(onError)});
        return;
      }
    }
    answer(reply, onSuccess, onError);
  }

  // Answers what was held and stops holding.
  void deliver()
  {
    std::vector<Held> out;
    {
      std::lock_guard lk(_m);
      hold = false;
      out.swap(held);
    }
    for (auto& h : out)
    {
      answer(h.reply, h.onSuccess, h.onError);
    }
  }

  size_t heldCount()
  {
    std::lock_guard lk(_m);
    return held.size();
  }

  void reply(const std::string& type, std::string text)
  {
    std::lock_guard lk(_m);
    replies[type].push_back(std::move(text));
  }

  void replyTo(const std::string& needle, std::string text)
  {
    std::lock_guard lk(_m);
    const auto it = std::ranges::find_if(matched,
                                         [&](const auto& m)
                                         {
                                           return m.first == needle;
                                         });
    if (it != matched.end())
    {
      it->second.push_back(std::move(text));
      return;
    }
    matched.emplace_back(needle, std::deque<std::string>{std::move(text)});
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

  // Every request but those for an asset map.
  std::vector<std::string> allRequests()
  {
    std::lock_guard lk(_m);
    return requests;
  }

  void setHold(bool on)
  {
    std::lock_guard lk(_m);
    hold = on;
  }

  // Runs on the asking thread, before the answer.
  void setOnRequest(std::function<void(const std::string& body)> hook)
  {
    std::lock_guard lk(_m);
    onRequest = std::move(hook);
  }

  std::string meta{readFixture("meta.json")};

 private:
  struct Held
  {
    std::string reply;
    MoveOnlyFunction<void(std::string_view)> onSuccess;
    MoveOnlyFunction<void(std::string_view)> onError;
  };

  static std::string next(std::deque<std::string>& queue)
  {
    if (queue.empty())
    {
      return {};
    }
    std::string out = queue.front();
    if (queue.size() > 1)
    {
      queue.pop_front();
    }
    return out;
  }

  static void answer(const std::string& reply, MoveOnlyFunction<void(std::string_view)>& onSuccess,
                     MoveOnlyFunction<void(std::string_view)>& onError)
  {
    if (reply.empty())
    {
      onError("HTTP 503: unavailable");
      return;
    }
    if (reply[0] == '!')
    {
      onError(std::string_view{reply}.substr(1));
      return;
    }
    onSuccess(reply);
  }

  std::optional<std::string> assetMap(const std::string& text) const
  {
    if (text == R"({"type":"meta"})")
    {
      return meta;
    }
    for (const char* type : {"perpDexs", "allPerpMetas", "spotMeta"})
    {
      if (text == std::string{R"({"type":")"} + type + R"("})")
      {
        return readFixture(std::string{type} + ".json");
      }
    }
    return std::nullopt;
  }

  std::mutex _m;
  std::vector<std::string> requests;
  std::map<std::string, std::deque<std::string>> replies;
  std::vector<std::pair<std::string, std::deque<std::string>>> matched;
  std::vector<Held> held;
  std::function<void(const std::string&)> onRequest;
  bool hold{false};
};

// Keeps every event. The hooks run on the bus thread, onReplaced from the
// typed callback, which the bus calls ahead of onOrderEvent. Set them before
// the first event they are for.
class EventLog final : public IOrderExecutionListener
{
 public:
  EventLog() : IOrderExecutionListener(37) {}

  void onOrderReplaced(const Order& oldOrder, const Order& newOrder) override
  {
    if (onReplaced)
    {
      onReplaced(oldOrder, newOrder);
    }
  }

  void onOrderEvent(const OrderEvent& ev) override
  {
    {
      std::lock_guard<std::mutex> lk(_m);
      _events.push_back(ev);
    }
    if (onEvent)
    {
      onEvent(ev);
    }
  }

  std::vector<OrderEvent> events()
  {
    std::lock_guard<std::mutex> lk(_m);
    return _events;
  }

  std::function<void(const Order& oldOrder, const Order& newOrder)> onReplaced;
  std::function<void(const OrderEvent&)> onEvent;

 private:
  std::mutex _m;
  std::vector<OrderEvent> _events;
};

// Asks the venue for kUser's orders every 5 ms for two seconds.
inline HyperliquidExecutorOptions queryOptions()
{
  HyperliquidExecutorOptions o;
  o.accountAddress = kUser;
  o.venueQueryBackoff.assign(400, std::chrono::milliseconds{5});
  return o;
}

// Asks `questions` times, 5 ms apart.
inline HyperliquidExecutorOptions shortQueryOptions(size_t questions)
{
  HyperliquidExecutorOptions o = queryOptions();
  o.venueQueryBackoff.assign(questions, std::chrono::milliseconds{5});
  return o;
}

template <typename Executor>
struct HarnessT
{
  std::shared_ptr<ExchangeTransport> exchangeTransport{std::make_shared<ExchangeTransport>()};
  std::shared_ptr<InfoTransport> infoTransport{std::make_shared<InfoTransport>()};
  std::shared_ptr<FakeSigner> signer{std::make_shared<FakeSigner>()};
  std::shared_ptr<HyperliquidOrderLedger> ledger{std::make_shared<HyperliquidOrderLedger>()};
  std::shared_ptr<RecordingLogger> logger{std::make_shared<RecordingLogger>()};
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  EventLog log;
  SymbolId btc{0};
  std::unique_ptr<Executor> executor;

  // Set by openStream.
  std::shared_ptr<hl::WsClient> ws;
  std::unique_ptr<HyperliquidUserStream> stream;
  std::atomic<size_t> foreignFills{0};

  // A ledger given in the options is the harness's own.
  explicit HarnessT(HyperliquidExecutorOptions options = queryOptions(),
                    std::string exchangeUrl = kApiUrl, std::string infoUrl = kApiUrl,
                    bool mainnet = true, size_t trackerCapacity = config::ORDER_TRACKER_CAPACITY)
      : tracker(trackerCapacity)
  {
    btc = addSymbol("BTC");

    if (options.ledger)
    {
      ledger = options.ledger;
    }
    options.ledger = ledger;
    auto exchange =
        std::make_shared<hl::ExchangeClient>(exchangeTransport, exchangeUrl, signer, mainnet);
    auto infoClient = std::make_shared<hl::InfoClient>(infoTransport, infoUrl);
    executor = std::make_unique<Executor>(exchange, infoClient, &registry, &tracker, logger,
                                          std::move(options));
    bus.subscribe(&log);
    bus.start();
    executor->setOrderBus(&bus);
  }

  ~HarnessT()
  {
    stream.reset();
    executor.reset();
    bus.stop();
  }

  SymbolId addSymbol(const std::string& name)
  {
    SymbolInfo info;
    info.exchange = "hyperliquid";
    info.symbol = name;
    info.type = InstrumentType::Future;
    return registry.registerSymbol(info);
  }

  // Puts the account's private stream on the executor's ledger and bus, with
  // no gap to close, so that every later frame is live. Without withTracker
  // the stream has no tracker of its own.
  void openStream(bool withTracker = true)
  {
    auto streamInfo = std::make_shared<InfoTransport>();
    streamInfo->reply("userFillsByTime", fillArray({foreign(kT0, kTid0)}));
    ws = std::make_shared<hl::WsClient>(std::make_unique<FakeSocket>(std::make_shared<SocketLog>()),
                                        logger);
    HyperliquidUserStreamConfig config;
    config.user = kUser;
    config.resumeFrom = HyperliquidFillWatermark{kT0, {kTid0}};
    HyperliquidUserStreamHandlers handlers;
    handlers.onForeignFill = [this](const hl::UserFill&)
    {
      ++foreignFills;
    };
    stream = std::make_unique<HyperliquidUserStream>(
        ws, std::make_shared<hl::InfoClient>(streamInfo, kApiUrl), ledger,
        withTracker ? &tracker : nullptr, &bus, logger, std::move(config), std::move(handlers));
    ASSERT_TRUE(stream->start());
    ws->handleOpen();
    ASSERT_TRUE(waitUntil(
        [&]
        {
          return !stream->catchingUp();
        }));
  }

  void feed(const std::string& frame) { ws->handleMessage(frame); }

  // The venue's one frame for a modify that kept the cloid.
  void feedModify(const std::string& cloid, uint64_t newOid, uint64_t oldOid)
  {
    feed(orderUpdatesFrame({{newOid, cloid, "open"}, {oldOid, cloid, "canceled"}}));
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

  Order stopMarket(OrderId id, double trigger = 58000.0, double size = 0.5) const
  {
    Order o = limit(id, trigger, size);
    o.side = Side::SELL;
    o.type = OrderType::STOP_MARKET;
    o.price = Price{};
    o.triggerPrice = Price::fromDouble(trigger);
    return o;
  }

  // Submits an order the venue rests under the next oid, and returns its cloid.
  std::string rest(const Order& o)
  {
    executor->submitOrder(o);
    const auto orders = exchangeTransport->actionsOfType("order");
    return orders.empty() ? std::string{} : firstCloid(orders.back());
  }

  // Sends the modify and loses its answer: `error` arrives after the request
  // has left. What /info is to say must be set before.
  void loseModify(OrderId oldId, const Order& replacement,
                  const std::string& error = "HTTP 502: bad gateway")
  {
    exchangeTransport->queue("modify", "!" + error);
    exchangeTransport->hold = true;
    executor->replaceOrder(oldId, replacement);
    exchangeTransport->hold = false;
    exchangeTransport->deliver("modify");
  }

  size_t questions() { return infoTransport->allRequests().size(); }
};

using Harness = HarnessT<HyperliquidOrderExecutor>;

inline std::string frontendOrder(uint64_t oid, const std::string& cloid, const std::string& sz,
                                 const std::string& origSz, const std::string& px = "60000.0")
{
  return R"({"coin":"BTC","side":"B","limitPx":")" + px + R"(","sz":")" + sz + R"(","oid":)" +
         std::to_string(oid) +
         R"(,"timestamp":1796478205056,"triggerCondition":"N/A","isTrigger":false,)"
         R"("triggerPx":"0.0","children":[],"isPositionTpsl":false,"reduceOnly":false,)"
         R"("orderType":"Limit","origSz":")" +
         origSz + R"(","tif":"Gtc","cloid":")" + cloid + R"("})";
}

inline std::string orderStatusAnswer(uint64_t oid, const std::string& cloid,
                                     const std::string& status, const std::string& sz = "0.5",
                                     const std::string& px = "60000.0",
                                     const std::string& origSz = "0.5")
{
  return R"({"status":"order","order":{"order":)" + frontendOrder(oid, cloid, sz, origSz, px) +
         R"(,"status":")" + status + R"(","statusTimestamp":1796478205777}})";
}

inline std::string openOrder(uint64_t oid, const std::string& cloid,
                             const std::string& px = "58000.0")
{
  return R"({"coin":"BTC","side":"B","limitPx":")" + px + R"(","sz":"0.5","oid":)" +
         std::to_string(oid) + R"(,"timestamp":1796478205777,"origSz":"0.5","cloid":")" + cloid +
         R"("})";
}

// Waits until the executor has stopped asking orderStatus, and says whether it
// did within the wait.
template <typename H>
bool orderStatusAskingStops(H& h)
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
template <typename H>
bool loggedError(H& h, const std::string& text)
{
  return std::ranges::any_of(h.logger->errors(),
                             [&](const std::string& line)
                             {
                               return line.find(text) != std::string::npos;
                             });
}

// The order's events, by status.
template <typename H>
std::vector<OrderEventStatus> statusesOf(H& h, OrderId id)
{
  std::vector<OrderEventStatus> out;
  for (const auto& e : h.eventsFor(id))
  {
    out.push_back(e.status);
  }
  return out;
}

}  // namespace lrvx::hltest
