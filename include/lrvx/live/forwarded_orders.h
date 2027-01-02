/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/engine/abstract_subscriber.h"
#include "lrvx/execution/order.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace lrvx
{

/// The orders a live host has at work, by id, and the ids of the OCO second
/// legs sent to an executor. A Modify carries an id, a price and a quantity;
/// this is where the rest of the order comes from, for the executor that
/// replaces it and for the gates that judge the change. One per host: its
/// strategies share the executor and the gates, and a strategy may modify or
/// cancel an order another one placed.
///
/// Kept while an executor or a gate is attached, and empty otherwise, so a
/// host with neither pays for nothing. Without an executor it starts with the
/// first gate and ends with the last: what the host did to an order while no
/// gate watched is not known here. Attaching, detaching or swapping an
/// executor starts it over, because the orders of one are unknown to the next.
///
/// Only an order that can rest and passed the gates is kept, and an entry goes
/// with its cancel or when the order is reported closed; a reported status
/// alone takes nothing off. The two legs of an OCO go together. filledQuantity
/// of an entry counts the fills reported since the order was placed or last
/// modified, but not a late one of the order that the venue replaced.
///
/// Signals arrive from more than one consumer thread, fills and closes from
/// the threads that report them, hence the lock. It is never held while a
/// gate, an executor or a strategy runs.
class ForwardedOrders
{
 public:
  /// What keeps the record.
  enum Hook : uint8_t
  {
    kKillSwitch = 1,
    kOrderValidator = 2,
    kRiskManager = 4,
    kExecutor = 8,
  };

  /// Who works the orders: an executor, or the host's user from on_signal.
  enum class Route : uint8_t
  {
    Executor,
    OnSignal,
  };

  bool keepsNothing() const noexcept { return hooks() == 0; }

  /// Gates and no executor: orders are worked from on_signal, and the gates
  /// judge a Modify of them by this record.
  bool servesGatesAlone() const noexcept
  {
    const uint8_t attached = hooks();
    return attached != 0 && (attached & kExecutor) == 0;
  }

  /// Attach or detach a gate. `setSlot` puts it where signals read it, or
  /// takes it away. The record is kept before the first order can be put to a
  /// new gate and until none can be put to the last one. One change at a time,
  /// so the record and the slots agree on what is attached.
  template <typename SetSlot>
  void changeGate(Hook gate, bool attached, SetSlot&& setSlot)
  {
    std::lock_guard change(_changeMutex);
    if (attached)
    {
      noteGate(gate, true);
      setSlot();
    }
    else
    {
      setSlot();
      noteGate(gate, false);
    }
  }

  /// Attach, detach or swap the executor, likewise.
  template <typename SetSlot>
  void changeExecutor(bool attached, SetSlot&& setSlot)
  {
    std::lock_guard change(_changeMutex);
    noteExecutor(attached);
    setSlot();
  }

  void put(Route route, const Order& order);

  /// The two legs of an OCO. The venue cancels one when the other fills or is
  /// cancelled, so whatever takes one off the record takes both.
  void putOco(const Order& first, const Order& second);

  void erase(OrderId id);
  void eraseSymbol(SymbolId symbol);

  /// The orders on record for `symbol`, in the order of their ids.
  std::vector<OrderId> idsOf(SymbolId symbol) const;

  /// A copy of what is on record under `id`.
  std::optional<Order> find(OrderId id) const;

  /// Puts `order` in place of the one on record under its id. False when there
  /// is none any more; nothing is added then.
  bool replace(const Order& order);

  /// A reported fill of the order. Counting stops at the whole quantity: no
  /// less than nothing can be left, however much is reported.
  void countFill(OrderId id, Quantity filled);

  /// An id for the second leg of the OCO whose first leg is `first`. From the
  /// runner's own block, as the backtest runner counts them, so no strategy's
  /// (subscriber id << 32) + n can equal one.
  OrderId nextLegId(OrderId first);

  /// The strategy whose order it is. A second leg is its first leg's for good,
  /// on record or not: the venue may fill it before a cancel gets there.
  SubscriberId issuerOf(OrderId id) const;

 private:
  static constexpr uint8_t kGates = kKillSwitch | kOrderValidator | kRiskManager;

  uint8_t hooks() const noexcept { return _hooks.load(std::memory_order_acquire); }

  bool keepsFor(Route route) const noexcept;
  void noteGate(Hook gate, bool attached);
  void noteExecutor(bool attached);
  void clearLocked();

  // Serializes attaching and detaching. Taken before _mutex, never by a signal.
  std::mutex _changeMutex;
  mutable std::mutex _mutex;
  // The hooks attached, as a set of Hook bits. Written with _mutex held, read
  // without it by a signal that may have nothing to do here.
  std::atomic<uint8_t> _hooks{0};
  std::unordered_map<OrderId, Order> _orders;
  // Each OCO leg on record -> the other leg.
  std::unordered_map<OrderId, OrderId> _ocoSibling;
  // Whose the second legs are, in the order their ids were given out.
  std::vector<SubscriberId> _legIssuers;
};

}  // namespace lrvx
