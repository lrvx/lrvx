/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/order.h"
#include "lrvx/strategy/signal.h"

namespace lrvx
{

/// The order a signal asks for. A signal that asks for something else (a
/// cancel, a modify, an OCO, a liquidity operation) comes back as a market
/// order: the caller handles those before it gets here.
inline Order orderFromSignal(const Signal& signal)
{
  OrderType type = OrderType::MARKET;
  switch (signal.type)
  {
    case SignalType::Limit:
      type = OrderType::LIMIT;
      break;
    case SignalType::StopMarket:
      type = OrderType::STOP_MARKET;
      break;
    case SignalType::StopLimit:
      type = OrderType::STOP_LIMIT;
      break;
    case SignalType::TakeProfitMarket:
      type = OrderType::TAKE_PROFIT_MARKET;
      break;
    case SignalType::TakeProfitLimit:
      type = OrderType::TAKE_PROFIT_LIMIT;
      break;
    case SignalType::TrailingStop:
      type = OrderType::TRAILING_STOP;
      break;
    default:
      break;
  }

  return Order{.id = signal.orderId,
               .side = signal.side,
               .price = signal.price,
               .quantity = signal.quantity,
               .type = type,
               .symbol = signal.symbol,
               .timeInForce = signal.timeInForce,
               .flags = {.reduceOnly = signal.reduceOnly, .postOnly = signal.postOnly},
               .triggerPrice = signal.triggerPrice,
               .trailingOffset = signal.trailingOffset,
               .trailingCallbackRate = signal.trailingCallbackRate};
}

/// The first of the two limit orders an OCO asks for. It keeps the signal's id
/// and price; the second one's price is the signal's triggerPrice, and neither
/// has a trigger.
inline Order firstOcoLeg(const Signal& oco)
{
  Order leg = orderFromSignal(oco);
  leg.type = OrderType::LIMIT;
  leg.triggerPrice = Price{};
  return leg;
}

/// The signal that would place `order` as it stands. An iceberg order has no
/// signal of its own and comes back as the limit order it is.
inline Signal signalFromOrder(const Order& order)
{
  SignalType type = SignalType::Limit;
  switch (order.type)
  {
    case OrderType::MARKET:
      type = SignalType::Market;
      break;
    case OrderType::STOP_MARKET:
      type = SignalType::StopMarket;
      break;
    case OrderType::STOP_LIMIT:
      type = SignalType::StopLimit;
      break;
    case OrderType::TAKE_PROFIT_MARKET:
      type = SignalType::TakeProfitMarket;
      break;
    case OrderType::TAKE_PROFIT_LIMIT:
      type = SignalType::TakeProfitLimit;
      break;
    case OrderType::TRAILING_STOP:
      type = SignalType::TrailingStop;
      break;
    case OrderType::LIMIT:
    case OrderType::ICEBERG:
      break;
  }

  return Signal{.type = type,
                .symbol = order.symbol,
                .side = order.side,
                .price = order.price,
                .quantity = order.quantity,
                .orderId = order.id,
                .triggerPrice = order.triggerPrice,
                .trailingOffset = order.trailingOffset,
                .trailingCallbackRate = order.trailingCallbackRate,
                .timeInForce = order.timeInForce,
                .reduceOnly = order.flags.reduceOnly != 0,
                .postOnly = order.flags.postOnly != 0};
}

}  // namespace lrvx
