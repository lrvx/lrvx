/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/execution/events/order_event.h>
#include <lrvx/execution/order_tracker.h>

#include <algorithm>
#include <optional>
#include <string_view>

namespace lrvx
{

// Tells the executor's tracker what a private stream reports, before the event
// is published. `clientId` is the id this engine sent with the order, absent
// for an order placed elsewhere.
//
// The answer to a request says only that the venue took it. Fills and the end
// of an order come from the stream, and an order the tracker never sees end
// keeps its place there for good.
inline void trackStreamEvent(OrderTracker* tracker, const OrderEvent& ev,
                             std::string_view exchangeOrderId, std::optional<OrderId> clientId)
{
  if (!tracker)
  {
    return;
  }
  // The venue's id goes first: a Bybit amend keeps the client id of the order it
  // replaced, and the tracker has the order under the new id by then.
  std::optional<OrderId> id = tracker->findLocalIdByExchangeOrderId(exchangeOrderId);
  if (!id)
  {
    id = clientId;
  }
  const std::optional<OrderState> state = id ? tracker->get(*id) : std::nullopt;
  if (!state || state->isTerminal() || !tracker->onExchangeOrderId(*id, exchangeOrderId))
  {
    return;
  }

  switch (ev.status)
  {
    case OrderEventStatus::PARTIALLY_FILLED:
      if (!ev.fillQty.isZero())
      {
        tracker->onFilled(*id, ev.fillQty);
      }
      break;
    case OrderEventStatus::FILLED:
    {
      // Filled is the venue's word that nothing is left, also when a part of it
      // was reported before the tracker had the order.
      const int64_t open = state->localOrder.quantity.raw() - state->filled.raw();
      tracker->onFilled(*id, Quantity::fromRaw(std::max(ev.fillQty.raw(), open)));
      break;
    }
    case OrderEventStatus::CANCELED:
      tracker->onCanceled(*id);
      break;
    case OrderEventStatus::REJECTED:
      tracker->onRejected(*id, ev.rejectReason);
      break;
    case OrderEventStatus::EXPIRED:
      tracker->onExpired(*id);
      break;
    default:
      break;
  }
}

}  // namespace lrvx
