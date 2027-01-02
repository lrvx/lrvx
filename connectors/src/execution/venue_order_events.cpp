/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/execution/venue_order_events.h"
#include "lrvx-connectors/util/safe_parse.h"

#include <lrvx/util/base/time.h>

#include <utility>

namespace lrvx
{

namespace
{

void publish(OrderExecutionBus& bus, OrderEvent ev)
{
  ev.publishNs = nowMonoNanos();
  bus.publish(std::move(ev));
}

}  // namespace

void publishVenueEvent(OrderTracker* tracker, OrderExecutionBus& bus, const VenueOrderName& name,
                       OrderEvent ev, bool isNews)
{
  using Action = VenueReport::Action;
  VenueReport report;
  if (tracker)
  {
    report = tracker->onVenueEvent(ev, name.exchangeOrderId, name.clientId, name.clientOrderId);
  }
  if (report.replaced)
  {
    OrderEvent replaced;
    replaced.status = OrderEventStatus::REPLACED;
    replaced.order = report.replaced->first;
    replaced.newOrder = report.replaced->second;
    replaced.recvNs = ev.recvNs;
    replaced.exchangeTsNs = ev.exchangeTsNs;
    publish(bus, std::move(replaced));
  }
  if (!isNews || report.action == Action::Hold)
  {
    return;
  }
  if (report.id)
  {
    ev.order.id = *report.id;
  }
  if (report.action == Action::PublishFillOnly)
  {
    const bool isFill =
        ev.status == OrderEventStatus::PARTIALLY_FILLED || ev.status == OrderEventStatus::FILLED;
    if (!isFill || (ev.fillQty.isZero() && ev.baseFee.isZero()))
    {
      return;
    }
    ev.status = OrderEventStatus::PARTIALLY_FILLED;
    ev.isOfEarlierOrder = report.isOfEarlierOrder;
  }
  publish(bus, std::move(ev));
}

std::string replacementClientOrderId(OrderId id, uint64_t serial)
{
  return std::to_string(id) + "-" + std::to_string(serial);
}

std::optional<OrderId> parseClientOrderId(std::string_view text)
{
  if (const size_t dash = text.find('-'); dash != std::string_view::npos)
  {
    if (!util::parseUint64(text.substr(dash + 1)))
    {
      return std::nullopt;
    }
    text = text.substr(0, dash);
  }
  const auto id = util::parseUint64(text);
  return id ? std::optional<OrderId>(static_cast<OrderId>(*id)) : std::nullopt;
}

Order replacementOf(const Order& current, const Order& newOrder)
{
  Order order = newOrder;
  order.symbol = current.symbol;
  order.side = current.side;
  order.type = current.type;
  order.timeInForce = current.timeInForce;
  order.flags = current.flags;
  // None given means none asked for; only an order that waits for one has one to change.
  if (order.triggerPrice.isZero() || current.triggerPrice.isZero())
  {
    order.triggerPrice = current.triggerPrice;
  }
  return order;
}

}  // namespace lrvx
