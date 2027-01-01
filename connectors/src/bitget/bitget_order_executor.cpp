/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/bitget/bitget_order_executor.h"
#include "lrvx-connectors/bitget/authenticated_rest_client.h"
#include "lrvx-connectors/execution/order_tif.h"
#include "lrvx-connectors/execution/request_outcome.h"
#include "lrvx-connectors/execution/venue_order_events.h"
#include "lrvx-connectors/execution/venue_price.h"

#include <lrvx/common.h>
#include <lrvx/engine/symbol_registry.h>
#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order_price_rule.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/log.h>
#include <lrvx/util/base/time.h>

#include <simdjson.h>

#include <algorithm>
#include <array>
#include <charconv>

namespace lrvx
{

template <typename Policies>
BitgetOrderExecutorT<Policies>::~BitgetOrderExecutorT()
{
  // The search and the rate limiter send through the client, so they stop
  // before the answers still on their way are cut off.
  _sent.stop();
  _policies.rateLimit.stop();
  _lifeline->close();
}

static constexpr std::string_view kPathPlace = "/api/v2/mix/order/place-order";
static constexpr std::string_view kPathPlan = "/api/v2/mix/order/place-plan-order";
static constexpr std::string_view kPathCancel = "/api/v2/mix/order/cancel-order";
static constexpr std::string_view kPathCancelPlan = "/api/v2/mix/order/cancel-plan-order";
static constexpr std::string_view kPathModify = "/api/v2/mix/order/modify-order";
static constexpr std::string_view kPathSetLeverage = "/api/v2/mix/account/set-leverage";
static constexpr std::string_view kPathPosTpsl = "/api/v2/mix/order/place-pos-tpsl";
static constexpr std::string_view kPathModifyTpsl = "/api/v2/mix/order/modify-tpsl-order";
static constexpr std::string_view kPathDetail = "/api/v2/mix/order/detail";
static constexpr std::string_view kPathPlanPending = "/api/v2/mix/order/orders-plan-pending";
static constexpr std::string_view kPathPlanHistory = "/api/v2/mix/order/orders-plan-history";

// Prices are not rounded here at all. Bitget refuses a price with more digits
// than the instrument quotes, so the digit count is a property of the
// instrument -- but rounding to it moves the price the strategy asked for, and
// rounding to the registry default (two digits, which every live symbol had
// before the venue's tick was loaded) moved protective triggers on anything
// quoted finer. A price off a known tick is refused before a request is built
// (venue_price::offTickReason, the simulator's rule and reason), so whatever
// is sent is on the tick and its exact decimal is the venue's own format; with
// the tick unknown the price goes out exactly as given.

namespace
{

// Codes that say neither yes nor no: a timeout or a failure inside the venue,
// after which the order may be working.
bool isOutcomeUnknown(std::string_view code)
{
  constexpr std::array<std::string_view, 4> kCodes{"40010", "40015", "40725", "45001"};
  return std::find(kCodes.begin(), kCodes.end(), code) != kCodes.end();
}

// Bitget answers {"code":"00000","msg":"success","data":...} on success and
// another code with a msg on refusal. A body that is not that shape says
// nothing about the order.
VenueAck readBitgetAck(std::string_view resp)
{
  VenueAck out;
  simdjson::dom::parser parser;
  simdjson::padded_string padded(resp);
  auto parsed = parser.parse(padded);
  if (parsed.error())
  {
    out.reason = "unparseable response: " + std::string(resp.substr(0, 200));
    return out;
  }
  auto doc = parsed.value();
  std::string_view code;
  if (doc["code"].get_string().get(code))
  {
    out.reason = "response has no code: " + std::string(resp.substr(0, 200));
    return out;
  }
  out.code = std::string(code);
  if (code != "00000")
  {
    std::string_view msg;
    (void)doc["msg"].get_string().get(msg);
    out.reason = msg.empty() ? "code=" + out.code : std::string(msg) + " (code=" + out.code + ")";
    out.outcome = isOutcomeUnknown(code) ? RequestOutcome::Unknown : RequestOutcome::Refused;
    return out;
  }
  out.outcome = RequestOutcome::Accepted;
  auto data = doc["data"];
  std::string_view id;
  if (!data.error())
  {
    const simdjson::dom::element dataEl = data.value_unsafe();
    simdjson::dom::array arr;
    if (!dataEl.get_array().get(arr))
    {
      for (auto el : arr)
      {
        if (!el["orderId"].get_string().get(id))
        {
          out.orderId = std::string(id);
          break;
        }
      }
    }
    else if (!dataEl["orderId"].get_string().get(id))
    {
      out.orderId = std::string(id);
    }
  }
  return out;
}

// Reads what order/detail (one order in data) and orders-plan-* (a list in
// data.entrustedList, null when empty) say about one clientOid.
OrderLookup readBitgetLookup(std::string_view resp, std::string_view clientOid)
{
  OrderLookup out;
  const VenueAck ack = readBitgetAck(resp);
  if (ack.code == "40109" || ack.code == "40768")
  {
    out.outcome = OrderLookup::Outcome::Absent;
    return out;
  }
  if (!ack.accepted())
  {
    out.reason = ack.reason;
    return out;
  }
  simdjson::dom::parser parser;
  simdjson::padded_string padded(resp);
  simdjson::dom::object data;
  if (parser.parse(padded)["data"].get_object().get(data))
  {
    out.reason = "response has no data: " + std::string(resp.substr(0, 200));
    return out;
  }

  const auto take = [&](simdjson::dom::element entry)
  {
    std::string_view text;
    if (entry["clientOid"].get_string().get(text) || text != clientOid)
    {
      return;
    }
    int64_t createdMs = 0;
    if (!entry["cTime"].get_string().get(text))
    {
      std::from_chars(text.data(), text.data() + text.size(), createdMs);
    }
    // The id may have been used before; the newest order is the one sent now.
    if (out.outcome != OrderLookup::Outcome::Found || createdMs > out.createdMs)
    {
      out.outcome = OrderLookup::Outcome::Found;
      out.createdMs = createdMs;
      out.exchangeOrderId.clear();
      if (!entry["orderId"].get_string().get(text))
      {
        out.exchangeOrderId = std::string(text);
      }
    }
  };

  simdjson::dom::element list;
  if (data["entrustedList"].get(list))
  {
    take(data);
  }
  else
  {
    simdjson::dom::array entries;
    if (list.is_null() || (!list.get_array().get(entries) && entries.size() == 0))
    {
      out.outcome = OrderLookup::Outcome::Absent;
      return out;
    }
    for (auto entry : entries)
    {
      take(entry);
    }
  }
  if (out.outcome != OrderLookup::Outcome::Found)
  {
    out.reason = "the venue answered with other orders";
  }
  return out;
}

// Names the order by the venue's id, or by the id it was sent with while the
// venue's is not known.
void appendOrderRef(std::string& body, OrderId id, const OrderState& state)
{
  if (!state.exchangeOrderId.empty())
  {
    body.append("\"orderId\":\"").append(state.exchangeOrderId).append("\"");
    return;
  }
  body.append("\"clientOid\":\"")
      .append(state.clientOrderId.empty() ? std::to_string(id) : state.clientOrderId)
      .append("\"");
}

// The answer to a cancel of a plan order lists the orders it cancelled and the
// ones it did not, both under the code of success.
VenueAck readPlanCancelAck(std::string_view resp, OrderId id, const OrderState& state)
{
  VenueAck out = readBitgetAck(resp);
  if (!out.accepted())
  {
    return out;
  }
  const std::string clientOid =
      state.clientOrderId.empty() ? std::to_string(id) : state.clientOrderId;
  simdjson::dom::parser parser;
  simdjson::padded_string padded(resp);
  const auto data = parser.parse(padded)["data"];
  const auto find = [&](std::string_view list) -> std::optional<simdjson::dom::element>
  {
    simdjson::dom::array entries;
    if (data[list].get_array().get(entries))
    {
      return std::nullopt;
    }
    for (auto entry : entries)
    {
      std::string_view value;
      if ((!entry["orderId"].get_string().get(value) && !value.empty() &&
           value == state.exchangeOrderId) ||
          (!entry["clientOid"].get_string().get(value) && value == clientOid))
      {
        return entry;
      }
    }
    return std::nullopt;
  };

  if (const auto refused = find("failureList"))
  {
    std::string_view why;
    (void)(*refused)["errorMsg"].get_string().get(why);
    out.outcome = RequestOutcome::Refused;
    out.reason = why.empty() ? "the venue did not cancel the order" : std::string(why);
  }
  else if (!find("successList"))
  {
    out.outcome = RequestOutcome::Unknown;
    out.reason = "the answer does not name the order: " + std::string(resp.substr(0, 200));
  }
  return out;
}

// What orders-plan-history says became of the plan order with this id of the
// venue. The status is empty when the answer does not have the order.
struct PlanOrderEnd
{
  std::string status;
  std::string triggeredOrderId;
};

PlanOrderEnd readPlanOrderEnd(std::string_view resp, std::string_view exchangeOrderId)
{
  PlanOrderEnd out;
  simdjson::dom::parser parser;
  simdjson::padded_string padded(resp);
  simdjson::dom::array entries;
  if (parser.parse(padded)["data"]["entrustedList"].get_array().get(entries))
  {
    return out;
  }
  for (auto entry : entries)
  {
    std::string_view text;
    if (entry["orderId"].get_string().get(text) || text != exchangeOrderId)
    {
      continue;
    }
    if (!entry["planStatus"].get_string().get(text))
    {
      out.status = std::string(text);
    }
    if (!entry["executeOrderId"].get_string().get(text))
    {
      out.triggeredOrderId = std::string(text);
    }
    break;
  }
  return out;
}

bool isPlanOrder(OrderType type)
{
  return type == OrderType::STOP_MARKET || type == OrderType::TAKE_PROFIT_MARKET ||
         type == OrderType::STOP_LIMIT || type == OrderType::TAKE_PROFIT_LIMIT;
}

std::string lookupQuery(const SymbolInfo& info, const Bitget::Params& params,
                        const std::string& clientOid)
{
  return "symbol=" + info.symbol + "&productType=" + params.productType + "&clientOid=" + clientOid;
}

std::vector<LookupRequest> planLookups(const std::string& query, std::string_view planType)
{
  const std::string full = query + "&planType=" + std::string(planType);
  return {{std::string(kPathPlanPending), full}, {std::string(kPathPlanHistory), full}};
}

std::string_view bitgetForceToken(NormalizedTif tif)
{
  switch (tif)
  {
    case NormalizedTif::GTC:
      return "gtc";
    case NormalizedTif::IOC:
      return "ioc";
    case NormalizedTif::FOK:
      return "fok";
    case NormalizedTif::POST_ONLY:
      return "post_only";
    case NormalizedTif::UNSUPPORTED:
      return "";
  }
  return "";
}

// Which position an order acts on in hedge mode: a BUY opens a long or closes a
// short, a SELL the other way round.
bool actsOnLong(const Order& order)
{
  return (order.side == Side::BUY) != (order.flags.reduceOnly != 0);
}

// In one-way mode `side` is the side of the trade, and reduceOnly is a field of
// its own. In hedge mode `side` is the side of the position and tradeSide says
// whether the order opens or closes it, so closing a long is buy + close.
void appendDirection(std::string& body, const Order& order, const Bitget::Params& params)
{
  const bool closes = order.flags.reduceOnly != 0;
  if (params.positionMode != Bitget::PositionMode::Hedge)
  {
    body.append("\"side\":\"").append(order.side == Side::BUY ? "buy" : "sell").append("\",");
    if (closes)
    {
      body.append("\"reduceOnly\":\"YES\",");
    }
    return;
  }
  const bool isLong = actsOnLong(order);
  body.append("\"side\":\"").append(isLong ? "buy" : "sell").append("\",");
  body.append("\"tradeSide\":\"").append(closes ? "close" : "open").append("\",");
  if (static_cast<HoldSide>(order.flags.holdSide) != HoldSide::Unspecified)
  {
    body.append("\"posSide\":\"").append(isLong ? "long" : "short").append("\",");
  }
}

// The reason to refuse an order whose holdSide names the other position than its
// side and reduceOnly do, or nullptr.
const char* holdSideConflict(const Order& order, const Bitget::Params& params)
{
  const auto holdSide = static_cast<HoldSide>(order.flags.holdSide);
  if (params.positionMode != Bitget::PositionMode::Hedge || holdSide == HoldSide::Unspecified ||
      actsOnLong(order) == (holdSide == HoldSide::Long))
  {
    return nullptr;
  }
  return order.flags.reduceOnly != 0
             ? "holdSide does not match: a reduceOnly SELL closes a long, a reduceOnly BUY a short"
             : "holdSide does not match: without reduceOnly a BUY opens a long, a SELL a short";
}

}  // namespace

// setLeverage, submitOrderWithLeverage, placePosTpsl and modifyPosTpsl are
// ordinary REST requests against the same venue budget as a submit, and the
// trailing stop walks modifyPosTpsl on every bar -- the paths that used to
// skip the limiter were the ones that fire most often. Neither setLeverage
// nor modifyPosTpsl carries an OrderId to report against, so a refusal is a
// log line rather than an event; kNoOrderId only names that in the log.
static constexpr OrderId kNoOrderId = 0;

static constexpr const char* kRateLimited = "client-side rate limit";

template <typename Policies>
void BitgetOrderExecutorT<Policies>::setLeverage(const std::string& symbol, int leverage)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, symbol, leverage]
      {
        sendSetLeverage(symbol, leverage);
      },
      [symbol]
      {
        LRVX_LOG_WARN("[BitgetOE] setLeverage for " << symbol
                                                    << " refused by the client-side rate limit");
      });
}

template <typename Policies>
std::string BitgetOrderExecutorT<Policies>::setLeverageBody(const std::string& symbol,
                                                            int leverage) const
{
  std::string body;
  body.reserve(128);
  body.append("{\"symbol\":\"")
      .append(symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",")
      .append("\"leverage\":\"")
      .append(std::to_string(leverage))
      .append("\"}");
  return body;
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendSetLeverage(const std::string& symbol, int leverage)
{
  _client->post(
      std::string(kPathSetLeverage), setLeverageBody(symbol, leverage),
      [symbol, leverage](std::string_view resp)
      {
        const VenueAck ack = readBitgetAck(resp);
        if (!ack.accepted())
        {
          LRVX_LOG_ERROR("[BitgetOE] setLeverage failed for " << symbol << ": " << ack.reason);
        }
        else
        {
          LRVX_LOG_INFO("[BitgetOE] Leverage set to " << leverage << "x for " << symbol);
        }
      },
      [symbol](std::string_view err)
      {
        LRVX_LOG_ERROR("[BitgetOE] setLeverage transport: " << err);
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::submitOrderWithLeverage(const Order& order, int leverage,
                                                             double slPrice, double tpPrice)
{
  _policies.rateLimit.gate(
      order.id,
      [this, order, leverage, slPrice, tpPrice]
      {
        sendSubmitOrderWithLeverage(order, leverage, slPrice, tpPrice);
      },
      [this, order]
      {
        publishRateLimited(order);
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendSubmitOrderWithLeverage(const Order& order, int leverage,
                                                                 double slPrice, double tpPrice)
{
  // Everything that can refuse the order here comes before the leverage of the
  // symbol is changed for it.
  auto request = newOrderRequest(order, slPrice, tpPrice);
  if (!request)
  {
    return;
  }
  const auto sent = _sent.open(order, std::move(request->lookups));
  if (!sent)
  {
    return;
  }
  hold(sent);

  const auto refuse = [this, sent](const std::string& reason)
  {
    if (drop(sent))
    {
      _sent.settle(sent, {RequestOutcome::Refused, "", reason});
    }
  };
  _client->post(
      std::string(kPathSetLeverage),
      setLeverageBody(_registry->getSymbolInfo(order.symbol)->symbol, leverage),
      guarded(_lifeline,
              [this, sent, refuse, leverage, path = request->path,
               body = std::move(request->body)](std::string_view resp)
              {
                const VenueAck ack = readBitgetAck(resp);
                if (!ack.accepted())
                {
                  refuse("setLeverage failed: " + ack.reason);
                  return;
                }
                LRVX_LOG_INFO("[BitgetOE] Leverage " << leverage << "x, submitting order");
                // The order is a request of its own against the same budget.
                _policies.rateLimit.gate(
                    sent->order.id,
                    [this, sent, path, body]
                    {
                      sendHeld(sent, path, body);
                    },
                    [this, sent]
                    {
                      if (drop(sent) &&
                          _orderTracker->onRejected(sent->order.id, kRateLimited, sent->openedAt))
                      {
                        publishRateLimited(sent->order);
                      }
                    });
              }),
      guarded(_lifeline,
              [refuse](std::string_view err)
              {
                refuse("setLeverage transport: " + std::string(err));
              }));
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::hold(const std::shared_ptr<SentOrder>& sent)
{
  std::lock_guard lock(_heldMutex);
  _held[sent->order.id] = {.sent = sent};
}

template <typename Policies>
bool BitgetOrderExecutorT<Policies>::drop(const std::shared_ptr<SentOrder>& sent)
{
  std::lock_guard lock(_heldMutex);
  const auto it = _held.find(sent->order.id);
  if (it == _held.end() || it->second.sent != sent)
  {
    return false;
  }
  _held.erase(it);
  return true;
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendHeld(const std::shared_ptr<SentOrder>& sent,
                                              const std::string& path, const std::string& body)
{
  const OrderId id = sent->order.id;
  {
    std::lock_guard lock(_heldMutex);
    const auto it = _held.find(id);
    if (it == _held.end() || it->second.sent != sent)
    {
      return;
    }
    it->second.isLeaving = true;
  }

  place(sent, path, body);

  bool isCancelled = false;
  {
    std::lock_guard lock(_heldMutex);
    const auto it = _held.find(id);
    // An order refused by now has freed its id, and another may be held under it.
    if (it != _held.end() && it->second.sent == sent)
    {
      isCancelled = it->second.isCancelled;
      _held.erase(it);
    }
  }
  if (isCancelled)
  {
    cancelOrder(id);
  }
}

template <typename Policies>
bool BitgetOrderExecutorT<Policies>::isHeld(OrderId id)
{
  std::lock_guard lock(_heldMutex);
  return _held.contains(id);
}

template <typename Policies>
bool BitgetOrderExecutorT<Policies>::cancelHeld(OrderId id)
{
  std::shared_ptr<SentOrder> sent;
  {
    std::lock_guard lock(_heldMutex);
    const auto it = _held.find(id);
    if (it == _held.end())
    {
      return false;
    }
    if (it->second.isLeaving)
    {
      it->second.isCancelled = true;
      return true;
    }
    sent = std::move(it->second.sent);
    _held.erase(it);
  }
  if (_orderTracker->onCanceled(id) && _orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::CANCELED;
    ev.order = sent->order;
    _orderBus->publish(std::move(ev));
  }
  return true;
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::publishRejection(const Order& order, const std::string& reason)
{
  LRVX_LOG_ERROR("[BitgetOE] " << reason << " (orderId=" << order.id << ")");
  if (_orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::REJECTED;
    ev.order = order;
    ev.rejectReason = reason;
    _orderBus->publish(std::move(ev));
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::publishCancelRejected(const Order& order,
                                                           const std::string& reason)
{
  LRVX_LOG_ERROR("[BitgetOE] cancel rejected: " << reason << " (orderId=" << order.id << ")");
  if (_orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::REJECTED;
    ev.order = order;
    ev.rejectReason = std::string(kCancelRejectedPrefix) + reason;
    _orderBus->publish(std::move(ev));
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::publishReplaceRejected(const Order& order,
                                                            const Order& newOrder,
                                                            const std::string& reason)
{
  LRVX_LOG_ERROR("[BitgetOE] replace rejected: " << reason << " (orderId=" << order.id << ")");
  if (_orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::REPLACE_REJECTED;
    ev.order = order;
    ev.newOrder = newOrder;
    ev.rejectReason = reason;
    _orderBus->publish(std::move(ev));
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::publishReplaced(const Order& order, const Order& newOrder)
{
  LRVX_LOG_INFO("[BitgetOE] replaced (orderId=" << order.id << ", newOrderId=" << newOrder.id
                                                << ")");
  if (_orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::REPLACED;
    ev.order = order;
    ev.newOrder = newOrder;
    ev.publishNs = nowMonoNanos();
    _orderBus->publish(std::move(ev));
  }
}

// The request never left the process. The tracker is left alone: a cancel or a
// replace leaves its order as it was, and a new order is not in it yet, but for
// one that waited for its leverage.
template <typename Policies>
void BitgetOrderExecutorT<Policies>::publishRateLimited(const Order& order)
{
  if (_orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::REJECTED_RATE_LIMIT;
    ev.order = order;
    ev.rejectReason = kRateLimited;
    _orderBus->publish(std::move(ev));
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::submitOrder(const Order& order)
{
  _policies.rateLimit.gate(
      order.id,
      [this, order]
      {
        sendSubmitOrder(order);
      },
      [this, order]
      {
        publishRateLimited(order);
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendSubmitOrder(const Order& order)
{
  auto request = newOrderRequest(order);
  if (!request)
  {
    return;
  }
  if (const auto sent = _sent.open(order, std::move(request->lookups)))
  {
    place(sent, request->path, request->body);
  }
}

template <typename Policies>
std::optional<typename BitgetOrderExecutorT<Policies>::NewOrderRequest>
BitgetOrderExecutorT<Policies>::newOrderRequest(const Order& order, double slPrice, double tpPrice)
{
  auto info = _registry->getSymbolInfo(order.symbol);
  if (!info)
  {
    publishRejection(order, "unknown symbol");
    return std::nullopt;
  }

  // The simulator's tick rule, when the tick is known: refused here with its
  // reason rather than sent for the venue to refuse with another.
  if (const char* offTick = venue_price::offTickReason(order, *info))
  {
    publishRejection(order, offTick);
    return std::nullopt;
  }
  if (const char* offLot = venue_price::offLotReason(order, *info))
  {
    publishRejection(order, offLot);
    return std::nullopt;
  }
  if (const char* conflict = holdSideConflict(order, _params))
  {
    publishRejection(order, conflict);
    return std::nullopt;
  }

  if (isPlanOrder(order.type))
  {
    if (slPrice > 0 || tpPrice > 0)
    {
      publishRejection(order, "a conditional order cannot carry a preset stop-loss or take-profit");
      return std::nullopt;
    }
    return planOrderRequest(order, *info);
  }

  if (order.type == OrderType::TRAILING_STOP)
  {
    publishRejection(order, "Bitget trailing stop is not implemented by this connector");
    return std::nullopt;
  }
  if (order.type == OrderType::ICEBERG)
  {
    publishRejection(order, "Bitget iceberg (visible-quantity) orders are not implemented");
    return std::nullopt;
  }

  bool isMarket = (order.type == OrderType::MARKET);

  const NormalizedTif tif = normalizeTif(order.timeInForce, order.flags.postOnly);
  if (!isMarket && tif == NormalizedTif::UNSUPPORTED)
  {
    publishRejection(order, "Bitget has no native good-till-date order");
    return std::nullopt;
  }

  const Price slPx = slPrice > 0 ? Price::fromDouble(slPrice) : Price{};
  const Price tpPx = tpPrice > 0 ? Price::fromDouble(tpPrice) : Price{};
  if (venue_price::isOffTick(slPx, *info) || venue_price::isOffTick(tpPx, *info))
  {
    publishRejection(order, kRejectTriggerOffTick);
    return std::nullopt;
  }

  std::string body;
  body.reserve(384);
  body.append("{\"symbol\":\"")
      .append(info->symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginMode\":\"")
      .append(_params.marginMode)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",")
      .append("\"size\":\"")
      .append(order.quantity.toString())
      .append("\",");

  if (!isMarket)
  {
    body.append("\"price\":\"").append(venue_price::wireDecimal(order.price)).append("\",");
  }

  appendDirection(body, order, _params);

  body.append("\"orderType\":\"").append(isMarket ? "market" : "limit").append("\",");

  if (!isMarket)
  {
    // force carries the order's own timeInForce/postOnly now, not a static
    // config value that ignored per-order intent.
    body.append("\"force\":\"").append(bitgetForceToken(tif)).append("\",");
  }

  if (slPrice > 0)
  {
    body.append("\"presetStopLossPrice\":\"").append(venue_price::wireDecimal(slPx)).append("\",");
  }
  if (tpPrice > 0)
  {
    body.append("\"presetStopSurplusPrice\":\"")
        .append(venue_price::wireDecimal(tpPx))
        .append("\",");
  }

  body.append("\"clientOid\":\"").append(std::to_string(order.id)).append("\"}");

  return NewOrderRequest{
      std::string(kPathPlace),
      std::move(body),
      {{std::string(kPathDetail), lookupQuery(*info, _params, std::to_string(order.id))}}};
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::place(const std::shared_ptr<SentOrder>& sent,
                                           const std::string& path, const std::string& body)
{
  sent->markSent();
  const auto wait = _policies.timeout.trackSubmit(sent->order.id);

  const PostCall call;
  _client->post(path, body,
                guarded(_lifeline,
                        [this, sent, wait](std::string_view resp)
                        {
                          onSubmitAnswer(sent, wait, readBitgetAck(resp));
                        }),
                guarded(_lifeline,
                        [this, sent, wait, call](std::string_view err)
                        {
                          onSubmitAnswer(sent, wait, readSendError(err, call, readBitgetAck));
                        }));
  call.returned();
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::onSubmitAnswer(const std::shared_ptr<SentOrder>& sent,
                                                    TimeoutOrderTracker::Wait wait,
                                                    const VenueAck& ack)
{
  _policies.timeout.clear(wait);
  _sent.settle(sent, ack);
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::lookUp(const SentOrder& sent, const LookupRequest& request,
                                            std::function<void(OrderLookup)> onAnswer)
{
  _policies.rateLimit.gate(
      sent.order.id,
      [this, clientOid = sent.clientOrderId, request, onAnswer]
      {
        const auto read = [clientOid](std::string_view resp)
        {
          return readBitgetLookup(resp, clientOid);
        };
        _client->get(request.path, request.query,
                     guarded(_lifeline,
                             [read, onAnswer](std::string_view resp)
                             {
                               onAnswer(read(resp));
                             }),
                     guarded(_lifeline,
                             [read, onAnswer](std::string_view err)
                             {
                               onAnswer(readLookupError(err, read));
                             }));
      },
      [onAnswer]
      {
        OrderLookup refused;
        refused.reason = kRateLimited;
        onAnswer(refused);
      });
}

template <typename Policies>
std::optional<typename BitgetOrderExecutorT<Policies>::NewOrderRequest>
BitgetOrderExecutorT<Policies>::planOrderRequest(const Order& order, const SymbolInfo& info)
{
  // A STOP_LIMIT is a stop plus the limit price that bounds what it may fill
  // at; sending it as a plan order of type "market" with no price, which is
  // what this path used to do for every conditional order, turns it into a
  // stop-market at the venue and removes that bound with no rejection and no
  // event. The limit price is what the strategy asked for, so an order that
  // cannot carry it is rejected instead of approximated.
  const bool isLimitPlan =
      (order.type == OrderType::STOP_LIMIT || order.type == OrderType::TAKE_PROFIT_LIMIT);
  if (isLimitPlan && order.price.raw() <= 0)
  {
    publishRejection(order, "conditional limit order without a limit price");
    return std::nullopt;
  }

  std::string body;
  body.reserve(320);
  body.append("{\"planType\":\"normal_plan\",")
      .append("\"symbol\":\"")
      .append(info.symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginMode\":\"")
      .append(_params.marginMode)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",")
      .append("\"size\":\"")
      .append(order.quantity.toString())
      .append("\",")
      .append("\"triggerPrice\":\"")
      .append(venue_price::trimmedDecimal(order.triggerPrice))
      .append("\",")
      .append("\"triggerType\":\"mark_price\",");

  appendDirection(body, order, _params);

  body.append("\"orderType\":\"").append(isLimitPlan ? "limit" : "market").append("\",");

  if (isLimitPlan)
  {
    body.append("\"price\":\"").append(venue_price::trimmedDecimal(order.price)).append("\",");
  }

  body.append("\"clientOid\":\"").append(std::to_string(order.id)).append("\"}");

  return NewOrderRequest{
      std::string(kPathPlan), std::move(body),
      planLookups(lookupQuery(info, _params, std::to_string(order.id)), "normal_plan")};
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::cancelOrder(OrderId id)
{
  if (cancelHeld(id))
  {
    return;
  }
  // Read before the rate-limit gate so that a refused cancel is reported
  // against the order it was trying to cancel. An unknown order goes through
  // the gate as well: its submit may still be waiting there. The send path
  // reads the tracker again: a deferred cancel runs later, and the order it
  // names may have moved on in the meantime.
  Order target;
  target.id = id;
  if (const auto st = _orderTracker->get(id))
  {
    target = st->localOrder;
  }
  _policies.rateLimit.gate(
      id,
      [this, id]
      {
        sendCancelOrder(id);
      },
      [this, target]
      {
        publishRateLimited(target);
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendCancelOrder(OrderId id)
{
  if (cancelHeld(id))
  {
    return;
  }
  const CancelRequest request = _orderTracker->onCancelRequested(id);
  const Order& target = request.order.localOrder;
  if (request.action == CancelRequest::Action::Refuse)
  {
    publishCancelRejected(target, kRejectUnknownOrder);
    return;
  }
  if (request.action == CancelRequest::Action::Wait)
  {
    return;  // onReplaceAnswer() goes on with it
  }
  auto info = _registry->getSymbolInfo(target.symbol);
  if (!info)
  {
    refuseCancel(request.order, "no symbol info registered");
    return;
  }

  const bool isPlan = isPlanOrder(target.type);
  const std::string_view endpoint = isPlan ? kPathCancelPlan : kPathCancel;

  std::string body;
  body.reserve(128);
  body.append("{\"symbol\":\"")
      .append(info->symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",");

  if (isPlan)
  {
    // Without the list the venue cancels every plan order of the symbol.
    body.append("\"planType\":\"normal_plan\",\"orderIdList\":[{");
    appendOrderRef(body, id, request.order);
    body.append("}]}");
  }
  else
  {
    appendOrderRef(body, id, request.order);
    body.append("}");
  }

  const auto wait = _policies.timeout.trackCancel(id);

  _client->post(std::string(endpoint), body,
                guarded(_lifeline,
                        [this, id, isPlan, order = request.order, wait](std::string_view resp)
                        {
                          const VenueAck ack =
                              isPlan ? readPlanCancelAck(resp, id, order) : readBitgetAck(resp);
                          if (ack.accepted())
                          {
                            _policies.timeout.clearPending(order.localOrder.id);
                            _orderTracker->onCanceled(order.localOrder.id, order.generation);
                          }
                          else
                          {
                            _policies.timeout.clear(wait);
                            onCancelRefused(order, isPlan, ack.reason);
                          }
                        }),
                guarded(_lifeline,
                        [this, isPlan, order = request.order, wait](std::string_view err)
                        {
                          _policies.timeout.clear(wait);
                          onCancelRefused(order, isPlan, "transport error: " + std::string(err));
                        }));
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::onCancelRefused(const OrderState& order, bool isPlan,
                                                     const std::string& reason)
{
  const auto info = _registry->getSymbolInfo(order.localOrder.symbol);
  if (!isPlan || order.exchangeOrderId.empty() || !info)
  {
    refuseCancel(order, reason);
    return;
  }

  const auto refuse = [this, order, reason]
  {
    refuseCancel(order, reason);
  };
  _policies.rateLimit.gate(
      order.localOrder.id,
      [this, order, refuse,
       query = "symbol=" + info->symbol + "&productType=" + _params.productType +
               "&orderId=" + order.exchangeOrderId + "&planType=normal_plan"]
      {
        _client->get(
            std::string(kPathPlanHistory), query,
            guarded(_lifeline,
                    [this, order, refuse](std::string_view resp)
                    {
                      const PlanOrderEnd end = readPlanOrderEnd(resp, order.exchangeOrderId);
                      std::string what;
                      if (end.status == "executed")
                      {
                        what = "the order has triggered";
                        if (!end.triggeredOrderId.empty())
                        {
                          what += ", the venue's order is " + end.triggeredOrderId;
                        }
                      }
                      else if (end.status == "fail_execute" || end.status == "fail_trigger")
                      {
                        what = "the order is over, it failed to trigger";
                      }
                      else if (end.status != "cancelled")
                      {
                        refuse();
                        return;
                      }
                      const OrderId id = order.localOrder.id;
                      const bool isToTell =
                          !what.empty() && _orderTracker->onCancelRefused(id, order.generation);
                      _policies.timeout.clearPending(id);
                      _orderTracker->onCanceled(id, order.generation);
                      if (isToTell)
                      {
                        publishCancelRejected(order.localOrder, what);
                      }
                    }),
            guarded(_lifeline,
                    [refuse](std::string_view)
                    {
                      refuse();
                    }));
      },
      refuse);
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::refuseCancel(const OrderState& order,
                                                  const std::string& reason)
{
  if (_orderTracker->onCancelRefused(order.localOrder.id, order.generation))
  {
    publishCancelRejected(order.localOrder, reason);
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::replaceOrder(OrderId oldId, const Order& newOrd)
{
  Order target = newOrd;
  target.id = oldId;
  if (const auto st = _orderTracker->get(oldId))
  {
    target = st->localOrder;
  }
  _policies.rateLimit.gate(
      oldId,
      [this, oldId, newOrd]
      {
        sendReplaceOrder(oldId, newOrd);
      },
      [this, target]
      {
        publishRateLimited(target);
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendReplaceOrder(OrderId oldId, const Order& newOrd)
{
  const auto st = _orderTracker->get(oldId);
  if (!st)
  {
    Order unknown = newOrd;
    unknown.id = oldId;
    publishReplaceRejected(unknown, newOrd, kRejectUnknownOrder);
    return;
  }

  const Order target = st->localOrder;
  // The venue takes a price and a size, and keeps the rest of the order.
  const Order replacement = replacementOf(target, newOrd);
  if (st->status == OrderEventStatus::REPLACED)
  {
    publishReplaceRejected(target, replacement, kRejectUnknownOrder);
    return;
  }
  if (isHeld(oldId))
  {
    publishReplaceRejected(target, replacement,
                           "the order is not sent yet: its leverage is being set");
    return;
  }
  auto info = _registry->getSymbolInfo(target.symbol);
  if (!info)
  {
    publishReplaceRejected(target, replacement, "no symbol info registered");
    return;
  }
  if (const char* offTick = venue_price::offTickReason(replacement, *info))
  {
    publishReplaceRejected(target, replacement, offTick);
    return;
  }
  if (const char* offLot = venue_price::offLotReason(replacement, *info))
  {
    publishReplaceRejected(target, replacement, offLot);
    return;
  }
  if (replacement.quantity <= Quantity{})
  {
    publishReplaceRejected(target, replacement, "order size is not positive");
    return;
  }

  // A strategy's modify keeps the id of its order. To the venue the replacement
  // is another order, with a clientOid of its own.
  const std::string clientOid = newOrd.id == oldId
                                    ? replacementClientOrderId(newOrd.id, ++_replaceSerial)
                                    : std::to_string(newOrd.id);

  std::string body;
  body.reserve(256);
  body.append("{");
  appendOrderRef(body, oldId, *st);
  body.append(",\"symbol\":\"")
      .append(info->symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",")
      .append("\"newPrice\":\"")
      .append(venue_price::wireDecimal(replacement.price))
      .append("\",")
      .append("\"newSize\":\"")
      .append(replacement.quantity.toString())
      .append("\",")
      .append("\"newClientOid\":\"")
      .append(clientOid)
      .append("\"}");

  const auto sent =
      _sent.openReplace(oldId, replacement, clientOid,
                        {{std::string(kPathDetail), lookupQuery(*info, _params, clientOid)}});
  if (!sent)
  {
    publishReplaceRejected(
        target, replacement,
        _orderTracker->exists(oldId) ? kRejectDuplicateOrderId : kRejectUnknownOrder);
    return;
  }
  const auto wait = _policies.timeout.trackReplace(oldId);

  const PostCall call;
  _client->post(std::string(kPathModify), body,
                guarded(_lifeline,
                        [this, sent, wait](std::string_view resp)
                        {
                          onSubmitAnswer(sent, wait, readBitgetAck(resp));
                        }),
                guarded(_lifeline,
                        [this, sent, wait, call](std::string_view err)
                        {
                          onSubmitAnswer(sent, wait, readSendError(err, call, readBitgetAck));
                        }));
  call.returned();
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::onReplaceAnswer(const ReplaceAnswer& answer,
                                                     const std::string* refusal)
{
  // Whoever hears of an event can destroy the executor.
  const std::shared_ptr<Lifeline> life = _lifeline;
  if (answer.isNews && refusal)
  {
    publishReplaceRejected(answer.order, answer.newOrder, *refusal);
  }
  else if (answer.isNews)
  {
    publishReplaced(answer.order, answer.newOrder);
  }
  if (answer.heldEnd && _orderBus && life->isOpen())
  {
    OrderEvent end = *answer.heldEnd;
    end.publishNs = nowMonoNanos();
    _orderBus->publish(std::move(end));
  }
  if (answer.isCancelRefused && life->isOpen())
  {
    publishCancelRejected(answer.newOrder, kRejectUnknownOrder);
  }
  if (answer.toCancel && life->isOpen())
  {
    cancelOrder(*answer.toCancel);
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::placePosTpsl(SymbolId symbol, HoldSide holdSide,
                                                  double slPrice, double tpPrice, OrderId localId)
{
  _policies.rateLimit.gate(
      localId,
      [this, symbol, holdSide, slPrice, tpPrice, localId]
      {
        sendPlacePosTpsl(symbol, holdSide, slPrice, tpPrice, localId);
      },
      [this, symbol, localId]
      {
        // A protective stop that never left the process is worth an event:
        // the position is unprotected and only this connector knows it.
        Order refused;
        refused.id = localId;
        refused.symbol = symbol;
        publishRateLimited(refused);
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendPlacePosTpsl(SymbolId symbol, HoldSide holdSide,
                                                      double slPrice, double tpPrice,
                                                      OrderId localId)
{
  // The order this protective request is reported against: the local id the
  // caller tracks it by, on the position's symbol.
  Order tracked;
  tracked.id = localId;
  tracked.symbol = symbol;

  auto info = _registry->getSymbolInfo(symbol);
  if (!info)
  {
    publishRejection(tracked, "placePosTpsl: unknown symbol");
    return;
  }
  if (holdSide == HoldSide::Unspecified)
  {
    publishRejection(tracked, "placePosTpsl: holdSide must be Long or Short");
    return;
  }
  if (slPrice <= 0 && tpPrice <= 0)
  {
    publishRejection(tracked, "placePosTpsl: neither slPrice nor tpPrice is set");
    return;
  }
  const Price slPx = slPrice > 0 ? Price::fromDouble(slPrice) : Price{};
  const Price tpPx = tpPrice > 0 ? Price::fromDouble(tpPrice) : Price{};
  if (venue_price::isOffTick(slPx, *info) || venue_price::isOffTick(tpPx, *info))
  {
    publishRejection(tracked, kRejectTriggerOffTick);
    return;
  }

  std::string body;
  body.reserve(384);
  body.append("{\"symbol\":\"")
      .append(info->symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",")
      .append("\"holdSide\":\"")
      .append(holdSide == HoldSide::Long ? "long" : "short")
      .append("\",")
      .append("\"planType\":\"")
      .append(slPrice > 0 && tpPrice > 0 ? "profit_loss"
              : slPrice > 0              ? "pos_loss"
                                         : "pos_profit")
      .append("\",");
  if (slPrice > 0)
  {
    body.append("\"stopLossTriggerPrice\":\"")
        .append(venue_price::trimmedDecimal(slPx))
        .append("\",")
        .append("\"stopLossTriggerType\":\"mark_price\",");
  }
  if (tpPrice > 0)
  {
    body.append("\"stopSurplusTriggerPrice\":\"")
        .append(venue_price::trimmedDecimal(tpPx))
        .append("\",")
        .append("\"stopSurplusTriggerType\":\"mark_price\",");
  }
  // This request has no clientOid of its own, only one for each leg.
  body.append(slPrice > 0 ? "\"stopLossClientOid\":\"" : "\"stopSurplusClientOid\":\"")
      .append(std::to_string(localId))
      .append("\"}");

  const std::string query = lookupQuery(*info, _params, std::to_string(localId));
  if (const auto sent = _sent.open(tracked, planLookups(query, "profit_loss")))
  {
    place(sent, std::string(kPathPosTpsl), body);
  }
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::modifyPosTpsl(SymbolId symbol,
                                                   const std::string& exchangeOrderId,
                                                   double newTriggerPrice, double qty)
{
  _policies.rateLimit.gate(
      kNoOrderId,
      [this, symbol, exchangeOrderId, newTriggerPrice, qty]
      {
        sendModifyPosTpsl(symbol, exchangeOrderId, newTriggerPrice, qty);
      },
      [exchangeOrderId]
      {
        LRVX_LOG_WARN("[BitgetOE] modifyPosTpsl for "
                      << exchangeOrderId
                      << " refused by the client-side rate limit: the stop "
                         "stays where the venue last accepted it");
      });
}

template <typename Policies>
void BitgetOrderExecutorT<Policies>::sendModifyPosTpsl(SymbolId symbol,
                                                       const std::string& exchangeOrderId,
                                                       double newTriggerPrice, double qty)
{
  // The order being moved, as the tracker knows it, so a refusal reaches the
  // strategy as REPLACE_REJECTED on that order rather than as a log line
  // while the stop stays where the venue last accepted it.
  Order current;
  current.symbol = symbol;
  if (auto localId = _orderTracker->findLocalIdByExchangeOrderId(exchangeOrderId))
  {
    if (auto st = _orderTracker->get(*localId))
    {
      current = st->localOrder;
    }
  }
  Order moved = current;
  moved.triggerPrice = Price::fromDouble(newTriggerPrice);
  moved.quantity = Quantity::fromDouble(qty);

  auto info = _registry->getSymbolInfo(symbol);
  if (!info)
  {
    publishReplaceRejected(current, moved, "modifyPosTpsl: unknown symbol");
    return;
  }
  if (venue_price::isOffTick(moved.triggerPrice, *info))
  {
    publishReplaceRejected(current, moved, kRejectTriggerOffTick);
    return;
  }

  std::string body;
  body.reserve(256);
  body.append("{\"orderId\":\"")
      .append(exchangeOrderId)
      .append("\",")
      .append("\"symbol\":\"")
      .append(info->symbol)
      .append("\",")
      .append("\"productType\":\"")
      .append(_params.productType)
      .append("\",")
      .append("\"marginCoin\":\"")
      .append(_params.marginCoin)
      .append("\",")
      .append("\"size\":\"")
      .append(moved.quantity.toString())
      .append("\",")
      .append("\"triggerPrice\":\"")
      .append(venue_price::trimmedDecimal(moved.triggerPrice))
      .append("\",")
      .append("\"triggerType\":\"mark_price\"}");

  _client->post(
      std::string(kPathModifyTpsl), body,
      guarded(_lifeline,
              [this, current, moved, exchangeOrderId](std::string_view resp)
              {
                const VenueAck ack = readBitgetAck(resp);
                if (!ack.accepted())
                {
                  publishReplaceRejected(
                      current, moved,
                      "modifyPosTpsl: " + ack.reason + " (orderId=" + exchangeOrderId + ")");
                }
              }),
      guarded(_lifeline,
              [this, current, moved, exchangeOrderId](std::string_view err)
              {
                publishReplaceRejected(current, moved,
                                       "modifyPosTpsl: transport error: " + std::string(err) +
                                           " (orderId=" + exchangeOrderId + ")");
              }));
}

// Explicit instantiations
template class BitgetOrderExecutorT<NoPolicies>;
template class BitgetOrderExecutorT<WithRateLimit>;
template class BitgetOrderExecutorT<WithTimeout>;
template class BitgetOrderExecutorT<FullPolicies>;

}  // namespace lrvx
