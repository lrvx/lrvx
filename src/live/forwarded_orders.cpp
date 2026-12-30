/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/live/forwarded_orders.h"

#include <algorithm>

namespace lrvx
{

void ForwardedOrders::put(Route route, const Order& order)
{
  std::lock_guard lock(_mutex);
  if (keepsFor(route))
  {
    _orders[order.id] = order;
  }
}

void ForwardedOrders::putOco(const Order& first, const Order& second)
{
  std::lock_guard lock(_mutex);
  if (!keepsFor(Route::Executor))
  {
    return;
  }
  _orders[first.id] = first;
  _orders[second.id] = second;
  _ocoSibling[first.id] = second.id;
  _ocoSibling[second.id] = first.id;
}

OrderId ForwardedOrders::nextLegId(OrderId first)
{
  const SubscriberId issuer = issuerOf(first);
  std::lock_guard lock(_mutex);
  _legIssuers.push_back(issuer);
  return kRunnerOrderIdBase + _legIssuers.size();
}

SubscriberId ForwardedOrders::issuerOf(OrderId id) const
{
  if (id > kRunnerOrderIdBase)
  {
    std::lock_guard lock(_mutex);
    if (const OrderId leg = id - kRunnerOrderIdBase; leg <= _legIssuers.size())
    {
      return _legIssuers[leg - 1];
    }
  }
  // An order id is (subscriber id << 32) + n.
  return static_cast<SubscriberId>(id >> 32);
}

void ForwardedOrders::erase(OrderId id)
{
  if (keepsNothing())
  {
    return;
  }
  std::lock_guard lock(_mutex);
  _orders.erase(id);
  if (const auto it = _ocoSibling.find(id); it != _ocoSibling.end())
  {
    const OrderId sibling = it->second;
    _ocoSibling.erase(it);
    _ocoSibling.erase(sibling);
    _orders.erase(sibling);
  }
}

void ForwardedOrders::eraseSymbol(SymbolId symbol)
{
  std::lock_guard lock(_mutex);
  // order: not observable -- every order of the symbol is dropped
  std::erase_if(_orders,
                [&](const auto& entry)
                { return entry.second.symbol == symbol; });
  // order: not observable -- every pair whose legs are gone is dropped
  std::erase_if(_ocoSibling,
                [&](const auto& entry)
                { return _orders.find(entry.first) == _orders.end(); });
}

std::vector<OrderId> ForwardedOrders::idsOf(SymbolId symbol) const
{
  std::vector<OrderId> ids;
  {
    std::lock_guard lock(_mutex);
    // order: not observable -- sorted below
    for (const auto& [id, order] : _orders)
    {
      if (order.symbol == symbol)
      {
        ids.push_back(id);
      }
    }
  }
  std::ranges::sort(ids);
  return ids;
}

std::optional<Order> ForwardedOrders::find(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const auto it = _orders.find(id);
  return it == _orders.end() ? std::nullopt : std::optional<Order>{it->second};
}

bool ForwardedOrders::replace(const Order& order)
{
  std::lock_guard lock(_mutex);
  const auto it = _orders.find(order.id);
  if (it == _orders.end())
  {
    return false;
  }
  it->second = order;
  return true;
}

void ForwardedOrders::countFill(OrderId id, Quantity filled)
{
  if (filled.raw() <= 0 || keepsNothing())
  {
    return;
  }
  std::lock_guard lock(_mutex);
  const auto it = _orders.find(id);
  if (it == _orders.end())
  {
    return;
  }
  Order& order = it->second;
  const int64_t left = std::max<int64_t>(order.quantity.raw() - order.filledQuantity.raw(), 0);
  order.filledQuantity =
      Quantity::fromRaw(order.filledQuantity.raw() + std::min(filled.raw(), left));
}

// With _mutex held. An order on its way in is dropped when what it was meant
// for has been detached, or an executor has taken over, since it set out.
bool ForwardedOrders::keepsFor(Route route) const noexcept
{
  const bool executor = (hooks() & kExecutor) != 0;
  return route == Route::Executor ? executor : !executor && !keepsNothing();
}

void ForwardedOrders::noteGate(Hook gate, bool attached)
{
  std::lock_guard lock(_mutex);
  const uint8_t before = hooks();
  const uint8_t after =
      attached ? static_cast<uint8_t>(before | gate) : static_cast<uint8_t>(before & ~gate);
  _hooks.store(after, std::memory_order_release);
  if ((after & kExecutor) == 0 && ((before & kGates) == 0 || (after & kGates) == 0))
  {
    clearLocked();
  }
}

void ForwardedOrders::noteExecutor(bool attached)
{
  std::lock_guard lock(_mutex);
  const uint8_t before = hooks();
  if (!attached && (before & kExecutor) == 0)
  {
    return;
  }
  _hooks.store(attached ? static_cast<uint8_t>(before | kExecutor)
                        : static_cast<uint8_t>(before & ~kExecutor),
               std::memory_order_release);
  clearLocked();
}

void ForwardedOrders::clearLocked()
{
  _orders.clear();
  _ocoSibling.clear();
}

}  // namespace lrvx
