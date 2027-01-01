/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2027 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/order.h>
#include <lrvx/execution/order_tracker.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace lrvx
{

// How a private stream names an order.
struct VenueOrderName
{
  std::string_view exchangeOrderId;
  // The id this process gave the order; absent when it was placed elsewhere.
  std::optional<OrderId> clientId;
  // The text the order was sent with, for a venue where an id can stand for
  // several orders, one after another.
  std::string_view clientOrderId;
};

// Publishes an event of a private stream under the id that the tracker has the
// order under by now, after telling the tracker of it. The first report of an
// order that a replace has made goes out after REPLACED, and the end of an order
// that another one is taking the place of does not go out, see VenueReport.
// Without a tracker the event goes out as it is.
//
// `isNews` is false for a report that repeats what has been published: only the
// tracker is told.
void publishVenueEvent(OrderTracker* tracker, OrderExecutionBus& bus, const VenueOrderName& name,
                       OrderEvent ev, bool isNews = true);

// The client order id of an order that takes the place of another one under the
// same id: "7-1" is another order to the venue than "7". `serial` is never the
// same twice, not in another run either.
std::string replacementClientOrderId(OrderId id, uint64_t serial);

// The id in a client order id of either form; nullopt for any other text.
std::optional<OrderId> parseClientOrderId(std::string_view text);

// What a replace makes of `current`: the venue takes a new price, a new trigger
// and a new size, and whatever `newOrder` says of the rest, that stays. A trigger
// it leaves at zero stays too.
Order replacementOf(const Order& current, const Order& newOrder);

}  // namespace lrvx
