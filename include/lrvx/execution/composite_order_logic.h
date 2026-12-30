/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/abstract_executor.h"

#include <cstdint>
#include <optional>
#include <unordered_map>

namespace lrvx
{

class CompositeOrderLogic : public IOrderExecutionListener
{
 public:
  explicit CompositeOrderLogic(SubscriberId id) : IOrderExecutionListener(id) {}

  void setExecutor(IOrderExecutor* executor) noexcept { _executor = executor; }

  // Register OCO: when one fills/cancels, cancel the other
  void registerOCO(OrderId id1, OrderId id2)
  {
    unlink(id1);
    unlink(id2);
    ++_lastPair;
    _pairs[_lastPair] = {.first = id1, .second = id2};
    _pairOf[id1] = _lastPair;
    _pairOf[id2] = _lastPair;
  }

  bool isLinked(OrderId id) const { return _pairOf.contains(id); }

  // The order goes on under another id, and so does its link.
  void renameOrder(OrderId from, OrderId to)
  {
    if (auto node = _pairOf.extract(from))
    {
      Pair& pair = _pairs[node.mapped()];
      (pair.first == from ? pair.first : pair.second) = to;
      node.key() = to;
      _pairOf.insert(std::move(node));
    }
  }

  // The order ends, and its id may name another order from here on. The pair
  // itself lasts until endPair(): until then the other leg can still get a new
  // id or end on its own. Empty when there is no other leg left.
  std::optional<uint64_t> leavePair(OrderId id)
  {
    const auto leg = _pairOf.find(id);
    if (leg == _pairOf.end())
    {
      return std::nullopt;
    }
    const uint64_t number = leg->second;
    _pairOf.erase(leg);
    Pair& pair = _pairs[number];
    (pair.first == id ? pair.first : pair.second).reset();
    if (!pair.first && !pair.second)
    {
      _pairs.erase(number);
      return std::nullopt;
    }
    return number;
  }

  // The leg that is left of a pair, unless it has ended since.
  std::optional<OrderId> endPair(uint64_t number)
  {
    const auto pair = _pairs.extract(number);
    if (!pair)
    {
      return std::nullopt;
    }
    const std::optional<OrderId> left =
        pair.mapped().first ? pair.mapped().first : pair.mapped().second;
    _pairOf.erase(*left);
    return left;
  }

  // The order is no longer a leg of anything, and the other leg works on alone.
  std::optional<OrderId> unlink(OrderId id)
  {
    const std::optional<uint64_t> pair = leavePair(id);
    return pair ? endPair(*pair) : std::nullopt;
  }

  void onOrderFilled(const Order& order) override { handleOCO(order.id); }

  void onOrderCanceled(const Order& order) override { handleOCO(order.id); }

 private:
  void handleOCO(OrderId orderId)
  {
    // The pair is over before the cancel goes out, which avoids recursion.
    if (const std::optional<OrderId> linked = unlink(orderId); linked && _executor)
    {
      _executor->cancelOrder(*linked);
    }
  }

  // A leg that has ended is empty.
  struct Pair
  {
    std::optional<OrderId> first;
    std::optional<OrderId> second;
  };

  IOrderExecutor* _executor{nullptr};
  uint64_t _lastPair{0};
  std::unordered_map<OrderId, uint64_t> _pairOf;
  std::unordered_map<uint64_t, Pair> _pairs;
};

}  // namespace lrvx
