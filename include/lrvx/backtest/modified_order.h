/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/execution/order.h"

namespace lrvx
{

/// Whether an order of this type works at its trigger: a stop, take-profit or
/// trailing order that fills at market. Everything else works at its limit (a
/// stop-limit keeps its trigger when it is modified).
constexpr bool worksAtTrigger(OrderType type) noexcept
{
  return type == OrderType::STOP_MARKET || type == OrderType::TAKE_PROFIT_MARKET ||
         type == OrderType::TRAILING_STOP;
}

/// The one price a Modify changes: the price the order works at.
constexpr Price workingPrice(const Order& order) noexcept
{
  return worksAtTrigger(order.type) ? order.triggerPrice : order.price;
}

/// Apply a Modify's new price and quantity to `order`, the order it modifies.
/// Shared by BacktestRunner and the Python SimulatedExecutor binding so a
/// modify means the same on both; the live runners read the price it changes
/// from worksAtTrigger as well.
inline void applyModify(Order& order, Price newPrice, Quantity newQuantity)
{
  (worksAtTrigger(order.type) ? order.triggerPrice : order.price) = newPrice;
  order.quantity = newQuantity;
  // The replacement is a fresh order: newQuantity is what is left to work.
  order.filledQuantity = Quantity{};
}

}  // namespace lrvx
