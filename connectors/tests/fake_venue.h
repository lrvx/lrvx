/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An offline Bybit or Bitget for the tests of the order executors: a transport
 * that records every request and answers it from a script, and a rig with an
 * executor, a tracker and a bus around it.
 *
 * An answer comes in one of three ways: from inside post() or get(), later from
 * the transport's own thread as CurlTransport does it, or only when the test
 * gives it.
 */

#pragma once

#include "lrvx-connectors/bitget/authenticated_rest_client.h"
#include "lrvx-connectors/bitget/bitget_exchange_connector.h"
#include "lrvx-connectors/bitget/bitget_order_executor.h"
#include "lrvx-connectors/bybit/authenticated_rest_client.h"
#include "lrvx-connectors/bybit/bybit_exchange_connector.h"
#include "lrvx-connectors/bybit/bybit_order_executor.h"

#include <lrvx/book/bus/book_update_bus.h>
#include <lrvx/book/bus/trade_bus.h>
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
#include <simdjson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace lrvx::test
{

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// Waits for a condition another thread brings about. The limit only bounds a
// failure: a passing test never gets near it.
template <typename Pred>
bool eventually(Pred&& pred, milliseconds limit = std::chrono::seconds(30))
{
  const auto deadline = Clock::now() + limit;
  while (!pred())
  {
    if (Clock::now() > deadline)
    {
      return false;
    }
    std::this_thread::sleep_for(milliseconds(1));
  }
  return true;
}

inline int64_t unixMsNow()
{
  return std::chrono::duration_cast<milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// ----- Requests and answers -----

struct Request
{
  bool isGet{false};
  std::string path;
  std::string rawQuery;
  std::map<std::string, std::string> query;
  std::string body;
  std::map<std::string, std::string> headers;
  Clock::time_point at{};
  std::thread::id thread;

  // A member of the JSON body: the text of a string, the JSON of anything else.
  // The ids of an order can be in a list of their own.
  std::optional<std::string> field(const std::string& name) const
  {
    simdjson::dom::parser parser;
    simdjson::dom::element value;
    const auto parsed = parser.parse(body);
    if (parsed[name].get(value) != simdjson::SUCCESS &&
        parsed["orderIdList"].at(0)[name].get(value) != simdjson::SUCCESS)
    {
      return std::nullopt;
    }
    std::string_view text;
    return value.get(text) == simdjson::SUCCESS ? std::string(text) : simdjson::minify(value);
  }

  // The order the request is about, by the client order id in it.
  OrderId order() const
  {
    for (const char* name :
         {"orderLinkId", "clientOid", "stopLossClientOid", "stopSurplusClientOid"})
    {
      if (isGet)
      {
        if (const auto it = query.find(name); it != query.end())
        {
          return std::strtoull(it->second.c_str(), nullptr, 10);
        }
      }
      else if (const auto value = field(name))
      {
        return std::strtoull(value->c_str(), nullptr, 10);
      }
    }
    return 0;
  }
};

struct Reply
{
  enum class When
  {
    Inside,  // before post() or get() returns
    Later,   // from the transport's own thread
    Held,    // when the test calls FakeVenue::answer
  };

  std::string text;
  bool isError{false};
  When when{When::Inside};
};

inline Reply answer(std::string body) { return {std::move(body), false, Reply::When::Inside}; }
inline Reply error(std::string text) { return {std::move(text), true, Reply::When::Inside}; }
inline Reply later(Reply r)
{
  r.when = Reply::When::Later;
  return r;
}
inline Reply held() { return {"", false, Reply::When::Held}; }

class FakeVenue final : public ITransport
{
 public:
  using Handler = std::function<Reply(const Request&)>;

  FakeVenue()
  {
    _thread = std::thread(
        [this]
        {
          run();
        });
  }

  ~FakeVenue() override
  {
    {
      std::lock_guard lock(_m);
      _stopping = true;
    }
    _cv.notify_all();
    _thread.join();
  }

  // Called for every request, without a lock held, on the thread that sends it.
  void setHandler(Handler h)
  {
    std::lock_guard lock(_m);
    _handler = std::move(h);
  }

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    take(false, url, body, headers, std::move(onSuccess), std::move(onError));
  }

  void get(std::string_view url,
           const std::vector<std::pair<std::string_view, std::string_view>>& headers,
           MoveOnlyFunction<void(std::string_view)> onSuccess,
           MoveOnlyFunction<void(std::string_view)> onError) override
  {
    take(true, url, {}, headers, std::move(onSuccess), std::move(onError));
  }

  std::vector<Request> requests() const
  {
    std::lock_guard lock(_m);
    return {_requests.begin(), _requests.end()};
  }

  std::vector<Request> requests(const std::function<bool(const Request&)>& wanted) const
  {
    std::lock_guard lock(_m);
    std::vector<Request> out;
    std::copy_if(_requests.begin(), _requests.end(), std::back_inserter(out), wanted);
    return out;
  }

  std::size_t count(const std::function<bool(const Request&)>& wanted) const
  {
    std::lock_guard lock(_m);
    return static_cast<std::size_t>(std::count_if(_requests.begin(), _requests.end(), wanted));
  }

  std::size_t count() const
  {
    std::lock_guard lock(_m);
    return _requests.size();
  }

  std::size_t heldCount() const
  {
    std::lock_guard lock(_m);
    return _held.size();
  }

  // Answers a held request, the oldest unless `index` says another, on the
  // calling thread. False when there is none.
  bool answerHeld(const Reply& reply, std::size_t index = 0)
  {
    Callbacks callbacks;
    {
      std::lock_guard lock(_m);
      if (index >= _held.size())
      {
        return false;
      }
      const auto it = _held.begin() + static_cast<std::ptrdiff_t>(index);
      callbacks = std::move(*it);
      _held.erase(it);
    }
    callbacks.call(reply);
    return true;
  }

 private:
  struct Callbacks
  {
    MoveOnlyFunction<void(std::string_view)> onSuccess;
    MoveOnlyFunction<void(std::string_view)> onError;

    void call(const Reply& reply)
    {
      auto& f = reply.isError ? onError : onSuccess;
      if (f)
      {
        f(reply.text);
      }
    }
  };

  void take(bool isGet, std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError)
  {
    Request request;
    request.isGet = isGet;
    request.at = Clock::now();
    request.thread = std::this_thread::get_id();
    request.body = body;
    for (const auto& [name, value] : headers)
    {
      request.headers.emplace(name, value);
    }
    const auto scheme = url.find("://");
    const auto path = url.find('/', scheme == std::string_view::npos ? 0 : scheme + 3);
    const std::string_view target = path == std::string_view::npos ? "" : url.substr(path);
    const auto mark = target.find('?');
    request.path = target.substr(0, mark);
    if (mark != std::string_view::npos)
    {
      request.rawQuery = target.substr(mark + 1);
      std::string_view rest = request.rawQuery;
      while (!rest.empty())
      {
        const std::string_view pair = rest.substr(0, rest.find('&'));
        rest.remove_prefix(std::min(rest.size(), pair.size() + 1));
        const auto eq = pair.find('=');
        request.query.emplace(pair.substr(0, eq),
                              eq == std::string_view::npos ? "" : pair.substr(eq + 1));
      }
    }

    Handler handler;
    {
      std::lock_guard lock(_m);
      _requests.push_back(request);
      handler = _handler;
    }
    const Reply reply = handler ? handler(request) : error("request not sent: no handler");
    Callbacks callbacks{std::move(onSuccess), std::move(onError)};
    switch (reply.when)
    {
      case Reply::When::Inside:
        callbacks.call(reply);
        return;
      case Reply::When::Later:
      {
        std::lock_guard lock(_m);
        _later.emplace_back(std::move(callbacks), reply);
        break;
      }
      case Reply::When::Held:
      {
        std::lock_guard lock(_m);
        _held.push_back(std::move(callbacks));
        break;
      }
    }
    _cv.notify_all();
  }

  void run()
  {
    std::unique_lock lock(_m);
    while (true)
    {
      _cv.wait(lock,
               [&]
               {
                 return _stopping || !_later.empty();
               });
      if (_stopping)
      {
        return;
      }
      auto [callbacks, reply] = std::move(_later.front());
      _later.pop_front();
      lock.unlock();
      callbacks.call(reply);
      callbacks = {};
      lock.lock();
    }
  }

  mutable std::mutex _m;
  std::condition_variable _cv;
  Handler _handler;
  std::deque<Request> _requests;
  std::deque<std::pair<Callbacks, Reply>> _later;
  std::deque<Callbacks> _held;
  bool _stopping{false};
  std::thread _thread;
};

// ----- What the venues say -----

// An order as a venue lists it. created is in unix milliseconds; 0 leaves the
// field out.
struct ListedOrder
{
  std::string exchangeId;
  std::string clientId;
  int64_t created{0};
};

// One way to place an order: its endpoints, its answers and the questions about
// it. BybitRoute has one; Bitget has four.
struct BybitRoute
{
  template <typename Policies>
  using Executor = BybitOrderExecutorT<Policies>;

  static constexpr const char* kExchange = "bybit";
  static constexpr const char* kPlacePath = "/v5/order/create";
  static constexpr const char* kCancelPath = "/v5/order/cancel";
  static constexpr const char* kReplacePath = "/v5/order/amend";
  static constexpr const char* kClientIdField = "orderLinkId";
  static constexpr const char* kCancelClientIdField = "orderLinkId";
  static constexpr bool kAnswersWithList = true;
  static constexpr bool kKeepsClientIdOnReplace = true;
  static constexpr bool kIsHeldBack = false;

  template <typename Policies, typename... Extra>
  static auto make(ITransport& transport, SymbolRegistry& registry, OrderTracker& tracker,
                   Extra&&... extra)
  {
    return std::make_unique<Executor<Policies>>(
        std::make_unique<AuthenticatedRestClient>("key", "secret", "https://venue.invalid",
                                                  &transport),
        &registry, &tracker, std::forward<Extra>(extra)...);
  }

  static void shape(Order&) {}

  // Puts a price of the order off the tick.
  static void misprice(Order& order) { order.price = Price::fromDouble(60000.15); }

  template <typename Ex>
  static void submit(Ex& ex, const Order& order)
  {
    ex.submitOrder(order);
  }

  static std::string accepted(const std::string& exchangeId)
  {
    return R"({"retCode":0,"retMsg":"OK","result":{"orderId":")" + exchangeId +
           R"("},"retExtInfo":{},"time":1672211918471})";
  }

  static std::string code(const std::string& code, const std::string& text)
  {
    return R"({"retCode":)" + code + R"(,"retMsg":")" + text +
           R"(","result":{},"retExtInfo":{},"time":1672211918471})";
  }

  static std::string cancelled(const std::string& exchangeId, const std::string& = {})
  {
    return accepted(exchangeId);
  }

  static std::string refused() { return code("110007", "ab not enough for new order"); }
  static constexpr const char* kRefusalText = "ab not enough for new order";

  static std::vector<std::string> unknownCodes()
  {
    return {"10000", "10016", "170001", "170007", "170032", "170146", "170234"};
  }

  // The venue has already seen this client order id.
  static std::vector<std::string> repeatCodes() { return {"110072", "170141", "10014"}; }

  static std::vector<std::string> lookupPaths()
  {
    return {"/v5/order/realtime", "/v5/order/history"};
  }

  static std::map<std::string, std::string> lookupQuery(OrderId id)
  {
    return {{"category", "linear"}, {"symbol", "BTCUSDT"}, {"orderLinkId", std::to_string(id)}};
  }

  static std::string listed(const std::vector<ListedOrder>& orders)
  {
    std::string s = R"({"retCode":0,"retMsg":"OK","result":{"list":[)";
    for (std::size_t i = 0; i < orders.size(); ++i)
    {
      const ListedOrder& o = orders[i];
      s += std::string(i ? "," : "") + R"({"orderId":")" + o.exchangeId + R"(","orderLinkId":")" +
           o.clientId + R"(","symbol":"BTCUSDT","price":"60000.10","qty":"0.010","side":"Buy")" +
           R"(,"orderStatus":"New","cumExecQty":"0.000")";
      if (o.created != 0)
      {
        s += R"(,"createdTime":")" + std::to_string(o.created) + R"(","updatedTime":")" +
             std::to_string(o.created) + R"(")";
      }
      s += "}";
    }
    return s +
           R"(],"nextPageCursor":"","category":"linear"},"retExtInfo":{},"time":1672211918471})";
  }

  static std::string found(const ListedOrder& order) { return listed({order}); }
  static std::vector<Reply> absents() { return {answer(listed({}))}; }
};

// The parts common to every Bitget route.
struct BitgetCommon
{
  template <typename Policies>
  using Executor = BitgetOrderExecutorT<Policies>;

  static constexpr const char* kExchange = "bitget";
  static constexpr const char* kReplacePath = "/api/v2/mix/order/modify-order";
  static constexpr const char* kLeveragePath = "/api/v2/mix/account/set-leverage";
  static constexpr const char* kClientIdField = "clientOid";
  static constexpr const char* kCancelClientIdField = "clientOid";
  static constexpr bool kKeepsClientIdOnReplace = false;
  static constexpr bool kIsHeldBack = false;

  template <typename Policies, typename... Extra>
  static auto make(ITransport& transport, SymbolRegistry& registry, OrderTracker& tracker,
                   Extra&&... extra)
  {
    Bitget::Params params;
    params.productType = "USDT-FUTURES";
    params.marginCoin = "USDT";
    params.marginMode = "crossed";
    return std::make_unique<Executor<Policies>>(
        std::make_unique<BitgetAuthenticatedRestClient>("key", "secret", "phrase",
                                                        "https://venue.invalid", &transport),
        &registry, &tracker, params, std::forward<Extra>(extra)...);
  }

  static std::string accepted(const std::string& exchangeId)
  {
    return R"({"code":"00000","msg":"success","requestTime":1695806875837,"data":{"orderId":")" +
           exchangeId + R"("}})";
  }

  static std::string code(const std::string& code, const std::string& text)
  {
    return R"({"code":")" + code + R"(","msg":")" + text +
           R"(","requestTime":1695806875837,"data":null})";
  }

  static std::string cancelled(const std::string& exchangeId, const std::string& = {})
  {
    return accepted(exchangeId);
  }

  static std::string refused()
  {
    return code("40762", "The order size is greater than the max open size");
  }
  static constexpr const char* kRefusalText = "The order size is greater than the max open size";

  static std::vector<std::string> unknownCodes() { return {"40010", "40015", "40725", "45001"}; }
  static std::vector<std::string> repeatCodes() { return {}; }

  static std::vector<Reply> absentCodes()
  {
    std::vector<Reply> out;
    for (const char* c : {"40109", "40768"})
    {
      const std::string body = code(c, "Order does not exist");
      out.push_back(answer(body));
      out.push_back(error("HTTP 400: " + body));
    }
    return out;
  }
};

struct BitgetRoute : BitgetCommon
{
  static constexpr const char* kPlacePath = "/api/v2/mix/order/place-order";
  static constexpr const char* kCancelPath = "/api/v2/mix/order/cancel-order";
  static constexpr bool kAnswersWithList = false;

  static void shape(Order&) {}
  static void misprice(Order& order) { order.price = Price::fromDouble(60000.15); }

  template <typename Ex>
  static void submit(Ex& ex, const Order& order)
  {
    ex.submitOrder(order);
  }

  static std::vector<std::string> lookupPaths() { return {"/api/v2/mix/order/detail"}; }

  static std::map<std::string, std::string> lookupQuery(OrderId id)
  {
    return {
        {"symbol", "BTCUSDT"}, {"productType", "USDT-FUTURES"}, {"clientOid", std::to_string(id)}};
  }

  static std::string found(const ListedOrder& o)
  {
    std::string s =
        R"({"code":"00000","msg":"success","requestTime":1695806875837,"data":{"symbol":"BTCUSDT")"
        R"(,"size":"0.01","orderId":")" +
        o.exchangeId + R"(","clientOid":")" + o.clientId +
        R"(","baseVolume":"0","price":"60000.1","state":"live","side":"buy")";
    if (o.created != 0)
    {
      s += R"(,"cTime":")" + std::to_string(o.created) + R"(","uTime":")" +
           std::to_string(o.created) + R"(")";
    }
    return s + "}}";
  }

  static std::vector<Reply> absents() { return absentCodes(); }
};

struct BitgetLeverageRoute : BitgetRoute
{
  // The order leaves once its leverage is set. A cancel before that drops it and
  // is no request.
  static constexpr bool kIsHeldBack = true;

  template <typename Ex>
  static void submit(Ex& ex, const Order& order)
  {
    ex.submitOrderWithLeverage(order, 10);
  }
};

struct BitgetPlanRoute : BitgetCommon
{
  static constexpr const char* kPlacePath = "/api/v2/mix/order/place-plan-order";
  static constexpr const char* kCancelPath = "/api/v2/mix/order/cancel-plan-order";
  static constexpr const char* kPlanType = "normal_plan";
  static constexpr bool kAnswersWithList = true;

  static void shape(Order& order)
  {
    order.type = OrderType::STOP_MARKET;
    order.triggerPrice = Price::fromDouble(58000.1);
  }
  static void misprice(Order& order) { order.triggerPrice = Price::fromDouble(58000.15); }

  template <typename Ex>
  static void submit(Ex& ex, const Order& order)
  {
    ex.submitOrder(order);
  }

  static std::string cancelled(const std::string& exchangeId, const std::string& clientId = {})
  {
    return cancelAnswer(entry(exchangeId, clientId), "");
  }
  // The orders the venue cancelled and the ones it did not, entries joined with commas.
  static std::string cancelAnswer(const std::string& done, const std::string& refused)
  {
    return R"({"code":"00000","msg":"success","requestTime":1695806875837,"data":{"successList":[)" +
           done + R"(],"failureList":[)" + refused + "]}}";
  }
  static std::string entry(const std::string& exchangeId, const std::string& clientId)
  {
    return R"({"orderId":")" + exchangeId + R"(","clientOid":")" + clientId + R"("})";
  }
  static std::string refusal(const std::string& exchangeId, const std::string& clientId,
                             const std::string& why)
  {
    return R"({"orderId":")" + exchangeId + R"(","clientOid":")" + clientId + R"(","errorMsg":")" +
           why + R"("})";
  }

  static std::vector<std::string> lookupPaths()
  {
    return {"/api/v2/mix/order/orders-plan-pending", "/api/v2/mix/order/orders-plan-history"};
  }

  static std::map<std::string, std::string> lookupQuery(OrderId id) { return query(id, kPlanType); }

  static std::string listed(const std::vector<ListedOrder>& orders)
  {
    return listed(orders, kPlanType);
  }
  static std::string found(const ListedOrder& order) { return listed({order}); }

  static std::vector<Reply> absents()
  {
    std::vector<Reply> out = absentCodes();
    out.push_back(answer(listed({})));
    out.push_back(answer(
        R"({"code":"00000","msg":"success","requestTime":1695806875837,"data":{"entrustedList":null,"endId":null}})"));
    return out;
  }

 protected:
  static std::map<std::string, std::string> query(OrderId id, const char* planType)
  {
    return {{"symbol", "BTCUSDT"},
            {"productType", "USDT-FUTURES"},
            {"clientOid", std::to_string(id)},
            {"planType", planType}};
  }

  static std::string listed(const std::vector<ListedOrder>& orders, const std::string& planType)
  {
    std::string s =
        R"({"code":"00000","msg":"success","requestTime":1695806875837,"data":{"entrustedList":[)";
    for (std::size_t i = 0; i < orders.size(); ++i)
    {
      const ListedOrder& o = orders[i];
      s += std::string(i ? "," : "") + R"({"planType":")" + planType +
           R"(","symbol":"BTCUSDT","size":"0.01","orderId":")" + o.exchangeId +
           R"(","clientOid":")" + o.clientId + R"(","triggerPrice":"58000.1","planStatus":"live")";
      if (o.created != 0)
      {
        s += R"(,"cTime":")" + std::to_string(o.created) + R"(","uTime":")" +
             std::to_string(o.created) + R"(")";
      }
      s += "}";
    }
    return s + R"(],"endId":""}})";
  }
};

// A position's stop-loss and take-profit: the trigger price of the order is the
// stop-loss, its price the take-profit.
struct BitgetTpslRoute : BitgetPlanRoute
{
  static constexpr const char* kPlacePath = "/api/v2/mix/order/place-pos-tpsl";
  static constexpr const char* kPlanType = "profit_loss";
  static constexpr const char* kClientIdField = "stopLossClientOid";

  static void shape(Order& order) { order.triggerPrice = Price::fromDouble(58000.1); }

  template <typename Ex>
  static void submit(Ex& ex, const Order& order)
  {
    ex.placePosTpsl(order.symbol, HoldSide::Long, order.triggerPrice.toDouble(),
                    order.price.toDouble(), order.id);
  }

  static std::string accepted(const std::string& exchangeId)
  {
    return R"({"code":"00000","msg":"success","requestTime":1695806875837,"data":[{"orderId":")" +
           exchangeId + R"("}]})";
  }

  static std::map<std::string, std::string> lookupQuery(OrderId id) { return query(id, kPlanType); }

  static std::string listed(const std::vector<ListedOrder>& orders)
  {
    return BitgetPlanRoute::listed(orders, kPlanType);
  }
  static std::string found(const ListedOrder& order) { return listed({order}); }
};

// ----- The rig -----

class Events final : public IOrderExecutionListener
{
 public:
  Events() : IOrderExecutionListener(31) {}

  void onOrderEvent(const OrderEvent& ev) override
  {
    std::function<void(const OrderEvent&)> hook;
    {
      std::lock_guard lock(_m);
      _events.push_back(ev);
      hook = _hook;
    }
    if (hook)
    {
      hook(ev);
    }
  }

  // Runs on the consumer thread of the bus, for every event.
  void setHook(std::function<void(const OrderEvent&)> hook)
  {
    std::lock_guard lock(_m);
    _hook = std::move(hook);
  }

  std::vector<OrderEvent> all() const
  {
    std::lock_guard lock(_m);
    return _events;
  }

 private:
  mutable std::mutex _m;
  std::vector<OrderEvent> _events;
  std::function<void(const OrderEvent&)> _hook;
};

inline SymbolId registerBtc(SymbolRegistry& registry, const std::string& exchange)
{
  SymbolInfo info;
  info.exchange = exchange;
  info.symbol = "BTCUSDT";
  info.type = InstrumentType::Future;
  info.tickSize = Price::fromDouble(0.1);
  info.tickSizeKnown = true;
  return registry.registerSymbol(info);
}

inline RateLimitConfig limitOf(uint32_t capacity, uint32_t perSecond, RateLimitPolicy policy)
{
  RateLimitConfig cfg;
  cfg.capacity = capacity;
  cfg.refillRate = perSecond;
  cfg.policy = policy;
  return cfg;
}

// Asks every few milliseconds. "No such order" is final once asked `window`
// after the submit.
inline LostOrderTiming quickTiming(milliseconds window = milliseconds(0))
{
  LostOrderTiming t;
  t.delays = {milliseconds(1), milliseconds(2)};
  t.repeat = milliseconds(3);
  t.acceptWindow = window;
  return t;
}

// An executor over a scripted venue. Unless a test says otherwise the venue
// accepts everything (order 7 gets the id "EX-7"), and a question about an order
// is answered with "HTTP 503", which settles nothing.
template <typename Route, typename Policies = NoPolicies>
class Rig
{
 public:
  using Lookup = std::function<Reply(const Request&)>;

  FakeVenue venue;
  SymbolRegistry registry;
  OrderTracker tracker;
  OrderExecutionBus bus;
  Events events;
  SymbolId sym;
  std::unique_ptr<typename Route::template Executor<Policies>> ex;

  explicit Rig(std::size_t trackerCapacity = 4096) : tracker(trackerCapacity)
  {
    sym = registerBtc(registry, Route::kExchange);
    ex = Route::template make<Policies>(venue, registry, tracker);
    wire();
  }

  explicit Rig(RateLimitConfig limit)
  {
    sym = registerBtc(registry, Route::kExchange);
    ex = Route::template make<Policies>(venue, registry, tracker, std::move(limit));
    wire();
  }

  ~Rig()
  {
    ex.reset();
    events.setHook(nullptr);
    bus.stop();
  }

  Order order(OrderId id) const
  {
    Order o;
    o.id = id;
    o.symbol = sym;
    o.side = Side::BUY;
    o.type = OrderType::LIMIT;
    o.price = Price::fromDouble(60000.1);
    o.quantity = Quantity::fromDouble(0.01);
    Route::shape(o);
    return o;
  }

  void submit(OrderId id) { Route::submit(*ex, order(id)); }

  // The venue's answer to the submit of `id`.
  void answerSubmit(OrderId id, Reply reply) { set(_submits, id, std::move(reply)); }
  // Its answer to a question about `id`.
  void answerLookup(OrderId id, Lookup lookup) { set(_lookups, id, std::move(lookup)); }
  void answerLookup(OrderId id, Reply reply)
  {
    answerLookup(id,
                 [reply = std::move(reply)](const Request&)
                 {
                   return reply;
                 });
  }
  // Its answer to every other request on `path`.
  void answerPath(const std::string& path, Reply reply) { set(_paths, path, std::move(reply)); }

  // Its answer to a cancel, whichever endpoint the cancel goes to.
  void answerCancel(const Reply& reply)
  {
    for (const char* path : kCancelPaths)
    {
      answerPath(path, reply);
    }
  }

  // Called for every request before it is answered, on the thread that sends it.
  void setProbe(std::function<void(const Request&)> probe)
  {
    std::lock_guard lock(_m);
    _probe = std::move(probe);
  }

  // Submits an order whose answer is lost after the request left.
  void lose(OrderId id, const std::string& how = "Operation timed out")
  {
    answerSubmit(id, later(error(how)));
    submit(id);
  }

  std::vector<Request> posts(const std::string& path) const
  {
    return venue.requests(
        [&](const Request& r)
        {
          return !r.isGet && r.path == path;
        });
  }

  std::vector<Request> cancels() const
  {
    return venue.requests(
        [](const Request& r)
        {
          return std::ranges::find(kCancelPaths, r.path) != std::end(kCancelPaths);
        });
  }

  std::vector<Request> lookups(OrderId id) const
  {
    return venue.requests(
        [&](const Request& r)
        {
          return r.isGet && r.order() == id;
        });
  }

  // How many times the venue was asked about the order. One question can take a
  // request to each of the lookup paths; the first path starts it.
  std::size_t rounds(OrderId id) const
  {
    return venue.count(
        [&, first = Route::lookupPaths().front()](const Request& r)
        {
          return r.isGet && r.path == first && r.order() == id;
        });
  }

  bool askedTimes(OrderId id, std::size_t n)
  {
    return eventually(
        [&]
        {
          return rounds(id) >= n;
        });
  }

  std::vector<OrderEvent> drain()
  {
    bus.flush();
    return events.all();
  }

  std::vector<OrderEvent> eventsOf(OrderId id)
  {
    std::vector<OrderEvent> out = drain();
    std::erase_if(out,
                  [&](const OrderEvent& ev)
                  {
                    return ev.order.id != id;
                  });
    return out;
  }

  bool gotEvent(OrderId id)
  {
    return eventually(
        [&]
        {
          return !eventsOf(id).empty();
        });
  }

  std::string exchangeId(OrderId id) const
  {
    const auto state = tracker.get(id);
    return state ? state->exchangeOrderId : "";
  }

  bool gotExchangeId(OrderId id, const std::string& expected)
  {
    return eventually(
        [&]
        {
          return exchangeId(id) == expected;
        });
  }

  // Another lost order serves as the clock: it is on the same schedule and never
  // settles, so an order still being asked about would have been asked again by
  // the time this returns.
  void passRounds(std::size_t n = 5)
  {
    if (!_clockRunning)
    {
      _clockRunning = true;
      lose(kClock);
    }
    ASSERT_TRUE(askedTimes(kClock, rounds(kClock) + n)) << "the search does not run";
  }

  static constexpr OrderId kClock = 900000;
  static constexpr const char* kCancelPaths[] = {
      "/v5/order/cancel", "/api/v2/mix/order/cancel-order", "/api/v2/mix/order/cancel-plan-order"};

 private:
  void wire()
  {
    venue.setHandler(
        [this](const Request& r)
        {
          return reply(r);
        });
    bus.subscribe(&events);
    bus.start();
    ex->setOrderBus(&bus);
    ex->setLostOrderTiming(quickTiming());
  }

  template <typename Map, typename Value>
  void set(Map& map, const typename Map::key_type& key, Value value)
  {
    std::lock_guard lock(_m);
    map[key] = std::move(value);
  }

  template <typename Map>
  std::optional<typename Map::mapped_type> find(Map& map, const typename Map::key_type& key)
  {
    std::lock_guard lock(_m);
    const auto it = map.find(key);
    return it == map.end() ? std::nullopt : std::make_optional(it->second);
  }

  Reply reply(const Request& r)
  {
    std::function<void(const Request&)> probe;
    {
      std::lock_guard lock(_m);
      probe = _probe;
    }
    if (probe)
    {
      probe(r);
    }

    const OrderId id = r.order();
    if (r.isGet)
    {
      if (r.query.contains("orderId"))
      {
        // What became of a plan order that could not be cancelled.
        return find(_paths, r.path).value_or(answer(BitgetPlanRoute::listed({})));
      }
      const auto lookup = find(_lookups, id);
      return lookup ? (*lookup)(r) : later(error("HTTP 503: Service Unavailable"));
    }
    if (const auto scripted = find(_paths, r.path))
    {
      return *scripted;
    }
    if (r.path == Route::kPlacePath)
    {
      return find(_submits, id).value_or(answer(Route::accepted("EX-" + std::to_string(id))));
    }
    if (r.path == Route::kReplacePath)
    {
      // An amend at Bybit keeps the order's id; a modify at Bitget gives a new one.
      const auto named = r.field(Route::kKeepsClientIdOnReplace ? "orderId" : "newClientOid");
      return answer(Route::accepted(Route::kKeepsClientIdOnReplace
                                        ? named.value_or("EX-" + std::to_string(id))
                                        : "EX-" + named.value_or("")));
    }
    return answer(Route::cancelled(r.field("orderId").value_or("EX-" + std::to_string(id)),
                                   r.field("clientOid").value_or("")));
  }

  std::mutex _m;
  std::map<OrderId, Reply> _submits;
  std::map<OrderId, Lookup> _lookups;
  std::map<std::string, Reply> _paths;
  std::function<void(const Request&)> _probe;
  bool _clockRunning{false};
};

inline void expectOnly(const std::vector<OrderEvent>& events, OrderEventStatus status, OrderId id,
                       const std::string& reasonPart)
{
  ASSERT_EQ(events.size(), 1u) << "expected exactly one event";
  EXPECT_EQ(events[0].status, status);
  EXPECT_EQ(events[0].order.id, id);
  EXPECT_NE(events[0].rejectReason.find(reasonPart), std::string::npos) << events[0].rejectReason;
}

// Every member of `expected` with its value; other members are allowed.
inline void expectQuery(const Request& request, const std::map<std::string, std::string>& expected)
{
  for (const auto& [name, value] : expected)
  {
    const auto it = request.query.find(name);
    EXPECT_TRUE(it != request.query.end() && it->second == value)
        << "expected " << name << "=" << value << " in " << request.path << "?" << request.rawQuery;
  }
}

// ----- The private streams -----

class SilentLogger final : public ILogger
{
 public:
  void info(std::string_view) override {}
  void warn(std::string_view) override {}
  void error(std::string_view) override {}
};

struct BybitStream
{
  using Connector = BybitExchangeConnector;
  using Route = BybitRoute;

  static BybitConfig config()
  {
    BybitConfig cfg;
    cfg.publicEndpoint = "wss://unused.invalid";
    cfg.privateEndpoint = "wss://unused.invalid";
    cfg.enablePrivate = true;
    cfg.symbols = {{"BTCUSDT", InstrumentType::Future, BybitConfig::BookDepth::Top50}};
    return cfg;
  }

  static std::string openFrame(const std::string& exchangeId, const std::string& clientId)
  {
    return orderFrame(exchangeId, clientId, "New", "0");
  }

  // `traded` just now, `total` so far, of an order for `size`.
  static std::string fillFrame(const std::string& exchangeId, const std::string& clientId,
                               int traded, int total, int size)
  {
    return R"({"id":"5923240c6880ab","topic":"execution","creationTime":1672364262474,"data":[)"
           R"({"category":"linear","symbol":"BTCUSDT","closedSize":"0","execId":"E)" +
           exchangeId + "-" + std::to_string(total) + R"(","execPrice":"60000","execQty":")" +
           std::to_string(traded) + R"(","execType":"Trade","leavesQty":")" +
           std::to_string(size - total) + R"(","orderId":")" + exchangeId + R"(","orderLinkId":")" +
           clientId + R"(","orderPrice":"60000","orderQty":")" + std::to_string(size) +
           R"(","orderType":"Limit","stopOrderType":"UNKNOWN","side":"Buy","execTime":"1746270400353")"
           R"(,"isLeverage":"0","isMaker":false,"seq":140612148849382}]})";
  }

  static std::string endFrame(const std::string& exchangeId, const std::string& clientId,
                              OrderEventStatus end)
  {
    const char* status = end == OrderEventStatus::REJECTED  ? "Rejected"
                         : end == OrderEventStatus::EXPIRED ? "Expired"
                                                            : "Cancelled";
    return orderFrame(exchangeId, clientId, status, "0");
  }

  static std::vector<OrderEventStatus> ends()
  {
    return {OrderEventStatus::CANCELED, OrderEventStatus::REJECTED, OrderEventStatus::EXPIRED};
  }

  static std::string orderFrame(const std::string& exchangeId, const std::string& clientId,
                                const std::string& status, const std::string& cumulative)
  {
    return R"({"id":"5923240c6880ab","topic":"order","creationTime":1672364262474,"data":[)"
           R"({"symbol":"BTCUSDT","orderId":")" +
           exchangeId +
           R"(","side":"Buy","orderType":"Limit","cancelType":"UNKNOWN","price":"60000","qty":"3")"
           R"(,"timeInForce":"GTC","orderStatus":")" +
           status + R"(","orderLinkId":")" + clientId +
           R"(","reduceOnly":false,"leavesQty":"","cumExecQty":")" + cumulative +
           R"(","avgPrice":"60000","positionIdx":0,"createdTime":"1672364262444")"
           R"(,"updatedTime":"1672364262457","rejectReason":"EC_NoError","triggerPrice":"")"
           R"(,"category":"linear"}]})";
  }
};

struct BitgetStream
{
  using Connector = BitgetExchangeConnector;
  using Route = BitgetRoute;

  static BitgetConfig config()
  {
    BitgetConfig cfg;
    cfg.publicEndpoint = "wss://unused.invalid";
    cfg.privateEndpoint = "wss://unused.invalid";
    cfg.enablePrivate = true;
    cfg.symbols = {{"BTCUSDT", InstrumentType::Future, BitgetConfig::BookDepth::Depth5}};
    return cfg;
  }

  static std::string openFrame(const std::string& exchangeId, const std::string& clientId)
  {
    return orderFrame(exchangeId, clientId, "live", "", "0", "3");
  }

  static std::string fillFrame(const std::string& exchangeId, const std::string& clientId,
                               int traded, int total, int size)
  {
    return orderFrame(exchangeId, clientId, total == size ? "filled" : "partially_filled",
                      R"(,"fillPrice":"60000","tradeId":"7)" + std::to_string(total) +
                          R"(","baseVolume":")" + std::to_string(traded) + R"(")",
                      std::to_string(total), std::to_string(size));
  }

  static std::string endFrame(const std::string& exchangeId, const std::string& clientId,
                              OrderEventStatus)
  {
    return orderFrame(exchangeId, clientId, "canceled", "", "0", "3");
  }

  // The orders channel has no status for a refused or an expired order.
  static std::vector<OrderEventStatus> ends() { return {OrderEventStatus::CANCELED}; }

  static std::string orderFrame(const std::string& exchangeId, const std::string& clientId,
                                const std::string& status, const std::string& fill,
                                const std::string& cumulative, const std::string& size)
  {
    return R"({"action":"snapshot","arg":{"instType":"USDT-FUTURES","channel":"orders",)"
           R"("instId":"default"},"data":[{"instId":"BTCUSDT","orderId":")" +
           exchangeId + R"(","clientOid":")" + clientId + R"(","price":"60000","size":")" + size +
           R"(","orderType":"limit","side":"buy")" + fill +
           R"(,"fillTime":"1700000000000","accBaseVolume":")" + cumulative +
           R"(","priceAvg":"60000","status":")" + status +
           R"(","cTime":"1700000000000","uTime":"1700000000000"}],"ts":1700000000000})";
  }
};

// The venue's connector, fed with private frames by hand. It publishes on the
// bus it is given.
template <typename Stream>
class PrivateStream
{
 public:
  PrivateStream(SymbolRegistry& registry, OrderExecutionBus& orderBus, OrderTracker* tracker,
                std::shared_ptr<ILogger> logger = std::make_shared<SilentLogger>())
      : _connector(Stream::config(), &_books, &_trades, &orderBus, &registry, std::move(logger))
  {
    if (tracker)
    {
      _connector.setOrderTracker(tracker);
    }
  }

  void send(const std::string& frame) { _connector.handlePrivateMessage(frame); }

 private:
  BookUpdateBus _books;
  TradeBus _trades;
  typename Stream::Connector _connector;
};

}  // namespace lrvx::test
