/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/bybit/bybit_order_executor.h"
#include "lrvx-connectors/bybit/authenticated_rest_client.h"
#include "lrvx-connectors/execution/order_tif.h"
#include "lrvx-connectors/execution/request_outcome.h"
#include "lrvx-connectors/execution/venue_order_events.h"
#include "lrvx-connectors/execution/venue_price.h"

#include <lrvx/backtest/modified_order.h>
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
BybitOrderExecutorT<Policies>::~BybitOrderExecutorT()
{
  // The search and the rate limiter send through the client, so they stop
  // before the answers still on their way are cut off.
  _sent.stop();
  _policies.rateLimit.stop();
  _lifeline->close();
}

namespace
{

// Bybit V5's tif token spelling; "" means the tif has no wire representation
// on this venue (GTD) and the caller must reject before building a body.
std::string_view bybitTifToken(NormalizedTif tif)
{
  switch (tif)
  {
    case NormalizedTif::GTC:
      return "GTC";
    case NormalizedTif::IOC:
      return "IOC";
    case NormalizedTif::FOK:
      return "FOK";
    case NormalizedTif::POST_ONLY:
      return "PostOnly";
    case NormalizedTif::UNSUPPORTED:
      return "";
  }
  return "";
}

// Standard stop/take-profit trigger-direction convention (rise=1, fall=2):
// a stop is placed on the far side of the current price from a favourable
// move, a take-profit on the near side. Independent of Bybit-account state,
// unlike the tradeSide/posMode question elsewhere in this file -- this is just "which way
// does the trigger price sit relative to the position being protected".
int triggerDirectionFor(OrderType type, Side side)
{
  const bool isStop = (type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT);
  const bool sellSide = (side == Side::SELL);
  if (isStop)
  {
    return sellSide ? 2 : 1;  // sell-stop fires on the way down, buy-stop on the way up
  }
  return sellSide ? 1 : 2;  // sell take-profit fires on the way up, buy on the way down
}

bool isConditionalOrder(OrderType type)
{
  return type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT ||
         type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TAKE_PROFIT_LIMIT;
}

// Codes that say neither yes nor no: a server error or timeout, after which the
// order may be working.
bool isOutcomeUnknown(int64_t retCode)
{
  constexpr std::array<int64_t, 7> kCodes{10000, 10016, 170001, 170007, 170032, 170146, 170234};
  return std::find(kCodes.begin(), kCodes.end(), retCode) != kCodes.end();
}

// Bybit v5 answers {"retCode":0,...} on success and a non-zero retCode with a
// retMsg on refusal. A body that is not that shape (a gateway's HTML page, a
// truncated answer) says nothing about the order.
VenueAck readBybitAck(std::string_view response)
{
  VenueAck out;
  simdjson::dom::parser parser;
  simdjson::padded_string padded(response);
  auto parsed = parser.parse(padded);
  if (parsed.error())
  {
    out.reason = "unparseable response: " + std::string(response.substr(0, 200));
    return out;
  }
  auto doc = parsed.value();
  auto retCode = doc["retCode"].get_int64();
  if (retCode.error())
  {
    out.reason = "response has no retCode: " + std::string(response.substr(0, 200));
    return out;
  }
  const int64_t code = retCode.value_unsafe();
  out.code = std::to_string(code);
  if (code != 0)
  {
    std::string_view msg;
    (void)doc["retMsg"].get_string().get(msg);
    out.reason = "retCode=" + out.code + " retMsg=" + std::string(msg);
    out.outcome = isOutcomeUnknown(code) ? RequestOutcome::Unknown : RequestOutcome::Refused;
    return out;
  }
  out.outcome = RequestOutcome::Accepted;
  std::string_view id;
  if (!doc["result"]["orderId"].get_string().get(id))
  {
    out.orderId = std::string(id);
  }
  return out;
}

// Reads what order/realtime and order/history say about one orderLinkId.
OrderLookup readBybitLookup(std::string_view response, OrderId id)
{
  OrderLookup out;
  const VenueAck ack = readBybitAck(response);
  if (ack.code == "110001" || ack.code == "170213")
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
  simdjson::padded_string padded(response);
  simdjson::dom::array list;
  if (parser.parse(padded)["result"]["list"].get_array().get(list))
  {
    out.reason = "response has no result.list: " + std::string(response.substr(0, 200));
    return out;
  }
  if (list.size() == 0)
  {
    out.outcome = OrderLookup::Outcome::Absent;
    return out;
  }
  const std::string linkId = std::to_string(id);
  for (auto entry : list)
  {
    std::string_view text;
    if (entry["orderLinkId"].get_string().get(text) || text != linkId)
    {
      continue;
    }
    int64_t createdMs = 0;
    if (!entry["createdTime"].get_string().get(text))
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
  body.append("\"orderLinkId\":\"")
      .append(state.clientOrderId.empty() ? std::to_string(id) : state.clientOrderId)
      .append("\"");
}

}  // namespace

template <typename Policies>
void BybitOrderExecutorT<Policies>::publishRejection(const Order& order, const std::string& reason)
{
  LRVX_LOG_ERROR("[BybitOrderExecutor] " << reason << " (orderId=" << order.id << ")");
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
void BybitOrderExecutorT<Policies>::publishCancelRejected(const Order& order,
                                                          const std::string& reason)
{
  LRVX_LOG_ERROR("[BybitOrderExecutor] cancel rejected: " << reason << " (orderId=" << order.id
                                                          << ")");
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
void BybitOrderExecutorT<Policies>::publishReplaceRejected(const Order& order,
                                                           const Order& newOrder,
                                                           const std::string& reason)
{
  LRVX_LOG_ERROR("[BybitOrderExecutor] replace rejected: " << reason << " (orderId=" << order.id
                                                           << ")");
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
void BybitOrderExecutorT<Policies>::publishReplaced(const Order& order, const Order& newOrder)
{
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

template <typename Policies>
void BybitOrderExecutorT<Policies>::publishRateLimited(const Order& order)
{
  if (_orderBus)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::REJECTED_RATE_LIMIT;
    ev.order = order;
    ev.rejectReason = "client-side rate limit";
    _orderBus->publish(std::move(ev));
  }
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::submitOrder(const Order& order)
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
void BybitOrderExecutorT<Policies>::sendSubmitOrder(const Order& order)
{
  auto info = _registry->getSymbolInfo(order.symbol);
  if (!info.has_value())
  {
    publishRejection(order, "No symbol info registered");
    return;
  }

  if (order.type == OrderType::TRAILING_STOP)
  {
    // Bybit's trailing stop is a position-attached parameter on
    // /v5/position/trading-stop, not an order/create body -- there is no
    // wire shape here that would make this a real trailing stop rather
    // than a resting limit the strategy mistakes for one. Reject loudly
    // instead of sending something that looks accepted but protects
    // nothing.
    publishRejection(order, "Bybit trailing stop is not supported via order/create");
    return;
  }
  if (order.type == OrderType::ICEBERG)
  {
    publishRejection(order, "Bybit iceberg (visible-quantity) orders are not supported");
    return;
  }

  const NormalizedTif tif = normalizeTif(order.timeInForce, order.flags.postOnly);
  if (tif == NormalizedTif::UNSUPPORTED)
  {
    publishRejection(order, "Bybit has no native good-till-date order");
    return;
  }

  // The simulator's tick rule, when the tick is known: refused here with its
  // reason rather than sent for the venue to refuse with another.
  if (const char* offTick = venue_price::offTickReason(order, *info))
  {
    publishRejection(order, offTick);
    return;
  }
  if (const char* offLot = venue_price::offLotReason(order, *info))
  {
    publishRejection(order, offLot);
    return;
  }

  const bool isConditional = isConditionalOrder(order.type);
  const bool priceIsLimit =
      (order.type == OrderType::LIMIT || order.type == OrderType::STOP_LIMIT ||
       order.type == OrderType::TAKE_PROFIT_LIMIT);

  std::string body;
  body.reserve(256);
  body.append("{\"category\":\"").append(Bybit::toString(info->type)).append("\",");
  body.append("\"symbol\":\"").append(info->symbol).append("\",");
  // The client order id. Bybit echoes it on every private "order" and
  // "execution" frame for this order, and it is the only id the engine's
  // OrderTracker and position book recognise -- without it every fill comes
  // back under the venue's own orderId and matches nothing. Bybit allows up to
  // 36 characters here; a decimal OrderId is far inside that.
  body.append("\"orderLinkId\":\"").append(std::to_string(order.id)).append("\",");
  body.append("\"side\":\"").append(order.side == Side::BUY ? "Buy" : "Sell").append("\",");
  body.append("\"orderType\":\"").append(priceIsLimit ? "Limit" : "Market").append("\",");
  body.append("\"qty\":\"").append(order.quantity.toString()).append("\",");
  // Bybit reads the qty of a spot market buy as quote currency unless told
  // otherwise ("Spot: Market Buy order by value by default", v5 order/create).
  // Order::quantity is base asset everywhere in the engine, and the lot check
  // above is against the base step, so every spot market order names its unit.
  if (!priceIsLimit && info->type == InstrumentType::Spot)
  {
    body.append("\"marketUnit\":\"baseCoin\",");
  }
  if (priceIsLimit)
  {
    body.append("\"price\":\"").append(venue_price::wireDecimal(order.price)).append("\",");
  }
  body.append("\"timeInForce\":\"").append(bybitTifToken(tif)).append("\",");
  body.append("\"reduceOnly\":").append(order.flags.reduceOnly ? "true" : "false");
  if (isConditional)
  {
    body.append(",\"triggerPrice\":\"")
        .append(venue_price::wireDecimal(order.triggerPrice))
        .append("\"");
    body.append(",\"triggerDirection\":")
        .append(std::to_string(triggerDirectionFor(order.type, order.side)));
  }
  body.append("}");

  LRVX_LOG("[BybitOrderExecutor] Submitting order: id="
           << order.id << " symbol=" << info->symbol << " side="
           << (order.side == Side::BUY ? "Buy" : "Sell") << " qty=" << order.quantity.toDouble()
           << " price=" << order.price.toDouble() << " category=" << Bybit::toString(info->type));

  std::string query;
  query.append("category=").append(Bybit::toString(info->type));
  query.append("&symbol=").append(info->symbol);
  query.append("&orderLinkId=").append(std::to_string(order.id));
  // realtime keeps the open orders and the latest closed ones, history the rest.
  const auto sent =
      _sent.open(order, {{"/v5/order/realtime", query}, {"/v5/order/history", query}});
  if (!sent)
  {
    return;
  }
  const auto wait = _policies.timeout.trackSubmit(order.id);

  const PostCall call;
  _client->post("/v5/order/create", body,
                guarded(_lifeline,
                        [this, sent, wait](std::string_view response)
                        {
                          onSubmitAnswer(sent, wait, readBybitAck(response));
                        }),
                guarded(_lifeline,
                        [this, sent, wait, call](std::string_view error)
                        {
                          onSubmitAnswer(sent, wait, readSendError(error, call, readBybitAck));
                        }));
  call.returned();
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::onSubmitAnswer(const std::shared_ptr<SentOrder>& sent,
                                                   TimeoutOrderTracker::Wait wait,
                                                   const VenueAck& ack)
{
  if (ack.accepted())
  {
    LRVX_LOG("[BybitOrderExecutor] Order submitted. id=" << sent->order.id
                                                         << " → exchangeOrderId=" << ack.orderId);
  }
  _policies.timeout.clear(wait);
  _sent.settle(sent, ack);
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::lookUp(const SentOrder& sent, const LookupRequest& request,
                                           std::function<void(OrderLookup)> onAnswer)
{
  const OrderId id = sent.order.id;
  _policies.rateLimit.gate(
      id,
      [this, id, request, onAnswer]
      {
        const auto read = [id](std::string_view body)
        {
          return readBybitLookup(body, id);
        };
        _client->get(request.path, request.query,
                     guarded(_lifeline,
                             [read, onAnswer](std::string_view body)
                             {
                               onAnswer(read(body));
                             }),
                     guarded(_lifeline,
                             [read, onAnswer](std::string_view error)
                             {
                               onAnswer(readLookupError(error, read));
                             }));
      },
      [onAnswer]
      {
        OrderLookup refused;
        refused.reason = "client-side rate limit";
        onAnswer(refused);
      });
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::cancelOrder(OrderId orderId)
{
  // Read before the rate-limit gate so that a refused cancel is reported
  // against the order it was trying to cancel. An unknown order goes through
  // the gate as well: its submit may still be waiting there.
  Order target;
  target.id = orderId;
  if (const auto state = _orderTracker->get(orderId))
  {
    target = state->localOrder;
  }
  _policies.rateLimit.gate(
      orderId,
      [this, orderId]
      {
        sendCancelOrder(orderId);
      },
      [this, target]
      {
        publishRateLimited(target);
      });
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::sendCancelOrder(OrderId orderId)
{
  const auto state = _orderTracker->get(orderId);
  if (!state)
  {
    Order unknown;
    unknown.id = orderId;
    publishCancelRejected(unknown, kRejectUnknownOrder);
    return;
  }

  const Order target = state->localOrder;
  // The order goes on under another id, and the venue would cancel it there.
  if (state->status == OrderEventStatus::REPLACED)
  {
    publishCancelRejected(target, kRejectUnknownOrder);
    return;
  }
  auto info = _registry->getSymbolInfo(target.symbol);
  if (!info.has_value())
  {
    publishCancelRejected(target, "no symbol info registered");
    return;
  }

  std::string body;
  body.reserve(128);
  body.append("{\"category\":\"").append(Bybit::toString(info->type)).append("\",");
  body.append("\"symbol\":\"").append(info->symbol).append("\",");
  appendOrderRef(body, orderId, *state);
  body.append("}");

  LRVX_LOG_INFO("[BybitOrderExecutor] Cancelling order: localId=" << orderId << " exchangeId="
                                                                  << state->exchangeOrderId);

  const auto wait = _policies.timeout.trackCancel(orderId);

  _client->post(
      "/v5/order/cancel", body,
      guarded(_lifeline,
              [this, orderId, target, wait](std::string_view response)
              {
                const VenueAck ack = readBybitAck(response);
                if (!ack.accepted())
                {
                  _policies.timeout.clear(wait);
                  publishCancelRejected(target, ack.reason);
                  return;
                }
                _policies.timeout.clearPending(orderId);
                LRVX_LOG_INFO("[BybitOrderExecutor] Cancel successful: orderId=" << orderId);
                _orderTracker->onCanceled(orderId);
              }),
      guarded(_lifeline,
              [this, target, wait](std::string_view err)
              {
                _policies.timeout.clear(wait);
                publishCancelRejected(target, "transport error: " + std::string(err));
              }));
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::replaceOrder(OrderId oldOrderId, const Order& newOrder)
{
  Order target = newOrder;
  target.id = oldOrderId;
  if (const auto state = _orderTracker->get(oldOrderId))
  {
    target = state->localOrder;
  }
  _policies.rateLimit.gate(
      oldOrderId,
      [this, oldOrderId, newOrder]
      {
        sendReplaceOrder(oldOrderId, newOrder);
      },
      [this, target]
      {
        publishRateLimited(target);
      });
}

template <typename Policies>
void BybitOrderExecutorT<Policies>::sendReplaceOrder(OrderId oldOrderId, const Order& newOrder)
{
  const auto state = _orderTracker->get(oldOrderId);
  if (!state)
  {
    Order unknown = newOrder;
    unknown.id = oldOrderId;
    publishReplaceRejected(unknown, newOrder, kRejectUnknownOrder);
    return;
  }
  const Order target = state->localOrder;
  // The venue takes a trigger, a price and a size, and keeps the rest of the order.
  Order amended = replacementOf(target, newOrder);
  // A new size is what is left to fill; the venue's counts what has filled too.
  amended.quantity = newOrder.quantity + state->filled;
  amended.filledQuantity = state->filled;
  // The order goes on under another id, and the venue would amend it there.
  if (state->status == OrderEventStatus::REPLACED)
  {
    publishReplaceRejected(target, amended, kRejectUnknownOrder);
    return;
  }
  // A strategy's modify keeps the id of its order.
  if (newOrder.id != oldOrderId && _orderTracker->isIdTaken(newOrder.id))
  {
    publishReplaceRejected(target, amended, kRejectDuplicateOrderId);
    return;
  }

  auto info = _registry->getSymbolInfo(target.symbol);
  if (!info.has_value())
  {
    publishReplaceRejected(target, amended, "no symbol info registered");
    return;
  }
  if (const char* offTick = venue_price::offTickReason(amended, *info))
  {
    publishReplaceRejected(target, amended, offTick);
    return;
  }
  if (const char* offLot = venue_price::offLotReason(newOrder, *info))
  {
    publishReplaceRejected(target, amended, offLot);
    return;
  }
  // Nothing left to fill would end a partly filled order.
  if (newOrder.quantity <= Quantity{})
  {
    publishReplaceRejected(target, amended, "order size is not positive");
    return;
  }

  std::string qty = amended.quantity.toString();
  std::string price = venue_price::wireDecimal(amended.price);
  const std::string trigger = venue_price::wireDecimal(amended.triggerPrice);

  std::string body;
  body.reserve(160 + qty.size() + price.size() + trigger.size());
  body.append("{\"category\":\"").append(Bybit::toString(info->type)).append("\",");
  body.append("\"symbol\":\"").append(info->symbol).append("\",");
  appendOrderRef(body, oldOrderId, *state);
  body.append(",\"qty\":\"").append(qty).append("\"");
  // The trigger at the venue can be another than here: an earlier change is on its
  // way, or its answer was lost. An order that fills at market is always told. A
  // limit order works on past its trigger, and then the venue refuses to take one,
  // so the tracker says when it has to be told.
  const bool namesTrigger = !newOrder.triggerPrice.isZero() &&
                            (worksAtTrigger(amended.type) ||
                             _orderTracker->onTriggerAsked(oldOrderId, amended.triggerPrice));
  if (namesTrigger)
  {
    body.append(",\"triggerPrice\":\"").append(trigger).append("\"");
  }
  // One that fills at market has no price to change.
  if (!worksAtTrigger(amended.type))
  {
    body.append(",\"price\":\"").append(price).append("\"");
  }
  body.append("}");

  LRVX_LOG_INFO("[BybitOrderExecutor] Replacing order: localId="
                << oldOrderId << " exchangeId=" << state->exchangeOrderId << " newQty=" << qty
                << " newPrice=" << price << " newTrigger=" << trigger);

  const auto wait = _policies.timeout.trackReplace(oldOrderId);

  _client->post(
      "/v5/order/amend", body,
      guarded(_lifeline,
              [this, oldOrderId, amended, target, wait, namesTrigger,
               clientId = state->clientOrderId](std::string_view response)
              {
                _policies.timeout.clear(wait);

                const VenueAck ack = readBybitAck(response);
                if (!ack.accepted())
                {
                  publishReplaceRejected(target, amended, ack.reason);
                  return;
                }

                LRVX_LOG_INFO("[BybitOrderExecutor] Replace successful: orderId=" << oldOrderId);
                Order taken = amended;
                if (!namesTrigger)
                {
                  taken.triggerPrice = Price{};
                }
                // The amended order keeps both of its ids at the venue.
                const auto amendment =
                    _orderTracker->onAmended(oldOrderId, taken, ack.orderId, clientId);
                if (amendment && amendment->isOver)
                {
                  publishReplaceRejected(amendment->order, amendment->newOrder,
                                         "the order was over by the time the amend was answered");
                }
                else if (amendment)
                {
                  publishReplaced(amendment->order, amendment->newOrder);
                }
              }),
      guarded(_lifeline,
              [this, amended, target, wait](std::string_view err)
              {
                _policies.timeout.clear(wait);
                publishReplaceRejected(target, amended, "transport error: " + std::string(err));
              }));
}

// Explicit instantiations
template class BybitOrderExecutorT<NoPolicies>;
template class BybitOrderExecutorT<WithRateLimit>;
template class BybitOrderExecutorT<WithTimeout>;
template class BybitOrderExecutorT<FullPolicies>;

}  // namespace lrvx
