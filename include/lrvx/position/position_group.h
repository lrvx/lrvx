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
#include "lrvx/position/average_cost.h"

#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lrvx
{

using PositionId = uint64_t;
using GroupId = uint64_t;

struct IndividualPosition
{
  PositionId positionId{};
  OrderId originOrderId{};
  SymbolId symbol{};
  Side side{};
  Price entryPrice{};
  int64_t entryRest{0};  // what the rounding of entryPrice leaves out (detail::AverageCost)
  Quantity quantity{};
  Price realizedPnl{};
  bool closed{false};
  GroupId groupId{0};              // 0 = ungrouped
  double contractMultiplier{1.0};  // scales realized PnL (options: 100, ES: 50)
};

struct PositionGroup
{
  GroupId groupId{};
  GroupId parentGroupId{0};  // 0 = top-level group
  std::vector<PositionId> positionIds;
  std::vector<GroupId> subGroupIds;

  Quantity netPosition(const std::unordered_map<PositionId, IndividualPosition>& positions) const
  {
    int64_t total = 0;
    for (auto pid : positionIds)
    {
      auto it = positions.find(pid);
      if (it == positions.end() || it->second.closed)
      {
        continue;
      }
      int64_t qty = it->second.quantity.raw();
      if (it->second.side == Side::SELL)
      {
        qty = -qty;
      }
      total += qty;
    }
    return Quantity::fromRaw(total);
  }

  Price groupRealizedPnl(const std::unordered_map<PositionId, IndividualPosition>& positions) const
  {
    int64_t total = 0;
    for (auto pid : positionIds)
    {
      auto it = positions.find(pid);
      if (it != positions.end())
      {
        total += it->second.realizedPnl.raw();
      }
    }
    return Price::fromRaw(total);
  }
};

class PositionGroupTracker
{
 public:
  PositionGroupTracker() = default;

  // Open a new individual position from an order fill
  PositionId openPosition(OrderId orderId, SymbolId symbol, Side side,
                          Price entryPrice, Quantity qty, double contractMultiplier = 1.0)
  {
    PositionId pid = _nextPositionId++;
    IndividualPosition pos{};
    pos.positionId = pid;
    pos.originOrderId = orderId;
    pos.symbol = symbol;
    pos.side = side;
    pos.entryPrice = entryPrice;
    pos.quantity = qty;
    pos.contractMultiplier = contractMultiplier;
    _positions[pid] = pos;
    _orderToPosition[orderId] = pid;
    int64_t signedQty = (side == Side::SELL) ? -qty.raw() : qty.raw();
    _symbolNetQty[symbol] += signedQty;
    return pid;
  }

  // Close (or partially close) a position
  //
  // Closing an already-closed position is a no-op. It used to book the PnL a
  // second time and push the net position further negative on every call:
  // three closes of a 10-unit long at +200 each read back as -20 units and
  // 600 realized. The quantity is zeroed on the way out for the same reason --
  // it stayed at its opening size, so partialClose kept double-counting
  // against a position that was already gone. Both in-tree engines check
  // `closed` before calling; a caller reaching this from outside did not.
  void closePosition(PositionId pid, Price exitPrice)
  {
    auto it = _positions.find(pid);
    if (it == _positions.end())
    {
      return;
    }
    auto& pos = it->second;
    if (pos.closed)
    {
      return;
    }
    const int64_t pnlRaw = takePnl(pos, pos.quantity, exitPrice);
    pos.realizedPnl = Price::fromRaw(pos.realizedPnl.raw() + pnlRaw);
    _symbolRealizedPnl[pos.symbol] += pnlRaw;
    int64_t signedQty = (pos.side == Side::SELL) ? -pos.quantity.raw() : pos.quantity.raw();
    _symbolNetQty[pos.symbol] -= signedQty;
    pos.quantity = Quantity{};
    pos.closed = true;
  }

  void partialClose(PositionId pid, Quantity closeQty, Price exitPrice)
  {
    auto it = _positions.find(pid);
    if (it == _positions.end())
    {
      return;
    }
    auto& pos = it->second;
    int64_t closeRaw = std::min(closeQty.raw(), pos.quantity.raw());

    const int64_t pnlRaw = takePnl(pos, Quantity::fromRaw(closeRaw), exitPrice);
    pos.realizedPnl = Price::fromRaw(pos.realizedPnl.raw() + pnlRaw);
    _symbolRealizedPnl[pos.symbol] += pnlRaw;
    int64_t signedClose = (pos.side == Side::SELL) ? -closeRaw : closeRaw;
    _symbolNetQty[pos.symbol] -= signedClose;
    pos.quantity = Quantity::fromRaw(pos.quantity.raw() - closeRaw);

    if (pos.quantity.raw() == 0)
    {
      pos.closed = true;
    }
  }

  GroupId createGroup(GroupId parentGroupId = 0)
  {
    GroupId gid = _nextGroupId++;
    PositionGroup group{};
    group.groupId = gid;
    group.parentGroupId = parentGroupId;
    _groups[gid] = group;

    if (parentGroupId != 0)
    {
      auto it = _groups.find(parentGroupId);
      if (it != _groups.end())
      {
        it->second.subGroupIds.push_back(gid);
      }
    }
    return gid;
  }

  bool assignToGroup(PositionId pid, GroupId gid)
  {
    auto pit = _positions.find(pid);
    if (pit == _positions.end())
    {
      return false;
    }
    auto git = _groups.find(gid);
    if (git == _groups.end())
    {
      return false;
    }
    pit->second.groupId = gid;
    git->second.positionIds.push_back(pid);
    return true;
  }

  // All positions (open and closed), keyed by id. Lets engines that walk the
  // whole book (e.g. option expiry settlement) enumerate without copying.
  const std::unordered_map<PositionId, IndividualPosition>& positions() const { return _positions; }

  IndividualPosition* getPosition(PositionId pid)
  {
    auto it = _positions.find(pid);
    return it != _positions.end() ? &it->second : nullptr;
  }

  const IndividualPosition* getPosition(PositionId pid) const
  {
    auto it = _positions.find(pid);
    return it != _positions.end() ? &it->second : nullptr;
  }

  IndividualPosition* getPositionByOrder(OrderId orderId)
  {
    auto it = _orderToPosition.find(orderId);
    if (it == _orderToPosition.end())
    {
      return nullptr;
    }
    return getPosition(it->second);
  }

  const IndividualPosition* getPositionByOrder(OrderId orderId) const
  {
    auto it = _orderToPosition.find(orderId);
    if (it == _orderToPosition.end())
    {
      return nullptr;
    }
    return getPosition(it->second);
  }

  const PositionGroup* getGroup(GroupId gid) const
  {
    auto it = _groups.find(gid);
    return it != _groups.end() ? &it->second : nullptr;
  }

  Quantity netPosition(SymbolId symbol) const
  {
    auto it = _symbolNetQty.find(symbol);
    return it != _symbolNetQty.end() ? Quantity::fromRaw(it->second) : Quantity{};
  }

  void addToNetCache(SymbolId symbol, int64_t signedQtyRaw)
  {
    _symbolNetQty[symbol] += signedQtyRaw;
  }

  Quantity groupNetPosition(GroupId gid) const
  {
    auto it = _groups.find(gid);
    if (it == _groups.end())
    {
      return Quantity{};
    }
    Quantity net = it->second.netPosition(_positions);
    // Include sub-groups recursively
    for (auto subGid : it->second.subGroupIds)
    {
      net = Quantity::fromRaw(net.raw() + groupNetPosition(subGid).raw());
    }
    return net;
  }

  Price realizedPnl(SymbolId symbol) const
  {
    auto it = _symbolRealizedPnl.find(symbol);
    return it != _symbolRealizedPnl.end() ? Price::fromRaw(it->second) : Price{};
  }

  Price totalRealizedPnl() const
  {
    int64_t total = 0;
    // order: not observable -- integer sum, addition is associative
    for (const auto& [_, pnl] : _symbolRealizedPnl)
    {
      total += pnl;
    }
    return Price::fromRaw(total);
  }

  Price groupRealizedPnl(GroupId gid) const
  {
    auto it = _groups.find(gid);
    if (it == _groups.end())
    {
      return Price{};
    }
    int64_t total = it->second.groupRealizedPnl(_positions).raw();
    for (auto subGid : it->second.subGroupIds)
    {
      total += groupRealizedPnl(subGid).raw();
    }
    return Price::fromRaw(total);
  }

  Volume groupUnrealizedPnl(GroupId gid, Price currentPrice) const
  {
    auto it = _groups.find(gid);
    if (it == _groups.end())
    {
      return Volume{};
    }

    int64_t pnl = 0;
    for (auto pid : it->second.positionIds)
    {
      auto pit = _positions.find(pid);
      if (pit == _positions.end() || pit->second.closed)
      {
        continue;
      }
      const auto& pos = pit->second;
      pnl += entryOf(pos).pnl(pos.quantity, pos.quantity, currentPrice, pos.side != Side::SELL).raw();
    }
    for (auto subGid : it->second.subGroupIds)
    {
      pnl += groupUnrealizedPnl(subGid, currentPrice).raw();
    }
    return Volume::fromRaw(pnl);
  }

  size_t openPositionCount() const
  {
    size_t count = 0;
    // order: not observable -- count, order doesn't affect it
    for (const auto& [_, pos] : _positions)
    {
      if (!pos.closed)
      {
        ++count;
      }
    }
    return count;
  }

  size_t openPositionCount(SymbolId symbol) const
  {
    size_t count = 0;
    // order: not observable -- count, order doesn't affect it
    for (const auto& [_, pos] : _positions)
    {
      if (pos.symbol == symbol && !pos.closed)
      {
        ++count;
      }
    }
    return count;
  }

  // Get all open positions for a symbol. Sorted by PositionId: this hands
  // pointers out to the caller in map order otherwise, and bucket order is a
  // property of the standard library, not of the data.
  std::vector<const IndividualPosition*> getOpenPositions(SymbolId symbol) const
  {
    std::vector<PositionId> ids;
    // order: sorted below, before the result is handed out
    for (const auto& [pid, pos] : _positions)
    {
      if (pos.symbol == symbol && !pos.closed)
      {
        ids.push_back(pid);
      }
    }
    std::sort(ids.begin(), ids.end());

    std::vector<const IndividualPosition*> result;
    result.reserve(ids.size());
    for (PositionId pid : ids)
    {
      result.push_back(&_positions.at(pid));
    }
    return result;
  }

  // Iterate all open positions, in PositionId order. Sorted for the same
  // reason as getOpenPositions() above: fn runs in map order otherwise, and
  // that order is not reproducible across standard libraries.
  template <typename Func>
  void forEachOpen(Func&& fn) const
  {
    std::vector<PositionId> ids;
    // order: sorted below, before fn is invoked
    for (const auto& [pid, pos] : _positions)
    {
      if (!pos.closed)
      {
        ids.push_back(pid);
      }
    }
    std::sort(ids.begin(), ids.end());

    for (PositionId pid : ids)
    {
      fn(_positions.at(pid));
    }
  }

  void pruneClosedPositions()
  {
    std::unordered_set<PositionId> pruned;
    // order: not observable -- each erase only touches its own key; no
    // accumulator is folded across this traversal
    for (auto it = _positions.begin(); it != _positions.end();)
    {
      if (it->second.closed)
      {
        pruned.insert(it->first);
        // The order may have opened another position after this one closed.
        if (auto of = _orderToPosition.find(it->second.originOrderId);
            of != _orderToPosition.end() && of->second == it->first)
        {
          _orderToPosition.erase(of);
        }
        it = _positions.erase(it);
      }
      else
      {
        ++it;
      }
    }

    if (!pruned.empty())
    {
      // order: not observable -- each group's prune only touches its own
      // positionIds vector, independent of every other group
      for (auto& [_, group] : _groups)
      {
        std::erase_if(group.positionIds, [&](PositionId pid)
                      { return pruned.count(pid); });
      }
    }
  }

 private:
  static detail::AverageCost entryOf(const IndividualPosition& pos)
  {
    return {pos.entryPrice, pos.entryRest};
  }

  // What closing `qty` of the position brings. The caller takes the quantity
  // off the position.
  static int64_t takePnl(IndividualPosition& pos, Quantity qty, Price exitPrice)
  {
    detail::AverageCost entry = entryOf(pos);
    const Volume pnl = entry.pnl(pos.quantity, qty, exitPrice, pos.side != Side::SELL);
    entry.reduce(pos.quantity, qty);
    pos.entryRest = entry.rest;
    // A double holds 53 bits of it, so it is asked only when it is needed.
    return pos.contractMultiplier == 1.0
               ? pnl.raw()
               : static_cast<int64_t>(static_cast<double>(pnl.raw()) * pos.contractMultiplier);
  }

  PositionId _nextPositionId{1};
  GroupId _nextGroupId{1};
  std::unordered_map<PositionId, IndividualPosition> _positions;
  std::unordered_map<OrderId, PositionId> _orderToPosition;
  std::unordered_map<GroupId, PositionGroup> _groups;
  std::unordered_map<SymbolId, int64_t> _symbolNetQty;
  std::unordered_map<SymbolId, int64_t> _symbolRealizedPnl;
};

}  // namespace lrvx
