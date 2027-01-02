/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order_price_rule.h"
#include "lrvx/execution/order_tracker.h"
#include "lrvx/util/base/time.h"
#include "lrvx/util/memory/id_map.h"
#include "lrvx/util/performance/busy_backoff.h"
#include "lrvx/util/performance/force_inline.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace lrvx
{

// What a strategy has heard of its orders. It holds every order that is still
// working and the last kFinishedKept that ended; an older one is forgotten.
class OwnOrders
{
 public:
  static constexpr size_t kFinishedKept = 1024;

  void note(const OrderEvent& ev)
  {
    // A fill of an order somebody else sent, or of one that had the id before.
    if (ev.order.id == OrderId{} || ev.isOfEarlierOrder)
    {
      return;
    }
    switch (ev.status)
    {
      // News about an order that leave it in the state it was in.
      case OrderEventStatus::TRAILING_UPDATED:
      case OrderEventStatus::QUEUE_POSITION_UPDATED:
      case OrderEventStatus::MARKET_POSITION_CHANGED:
      case OrderEventStatus::REPLACE_ACCEPTED:
        return;
      case OrderEventStatus::REPLACE_SUBMITTED:
      case OrderEventStatus::REPLACE_REJECTED:
      {
        // A cancel sent before was of an order that will not come, or of one
        // that another replacement brings.
        std::lock_guard<Lock> lock(_lock);
        takeCancelAhead(ev.newOrder.id);
        return;
      }
      default:
        break;
    }

    std::lock_guard<Lock> lock(_lock);
    if (ev.status == OrderEventStatus::REPLACED)
    {
      noteReplaced(ev);
      return;
    }
    if (ev.isRefusedCancel())
    {
      noteRefusedCancel(ev.order.id);
      return;
    }
    if (ev.status == OrderEventStatus::PENDING_CANCEL)
    {
      notePendingCancel(ev);
      return;
    }

    const auto [entry, isNew] = entryOf(ev.order.id);
    // Another request that was refused leaves the order working, and a cancel
    // that came too late is refused after the last fill.
    const bool ofAnother = mayBeOfAnother(ev);
    const bool isOver =
        ofAnother ? entry->confirmed || entry->state.isTerminal() : !goesOn(*entry);
    const bool isFill =
        ev.status == OrderEventStatus::FILLED || ev.status == OrderEventStatus::PARTIALLY_FILLED;
    if (isOver && !isFill)
    {
      return;
    }
    entry->confirmed = !ofAnother;
    State& state = entry->state;
    stamp(state, ev, isNew);
    state.localOrder = ev.order;
    if (isFill)
    {
      state.filled += ev.fillQty;
      if (isOver)
      {
        return;  // it traded before the end and is reported after it
      }
    }
    setStatus(state, opensAfterAFill(ev.status, state) ? OrderEventStatus::PARTIALLY_FILLED
                                                       : ev.status);
  }

  std::optional<OrderState> get(OrderId id) const
  {
    _lock.lockToRead();
    std::lock_guard<Lock> lock(_lock, std::adopt_lock);
    const Entry* entry = _orders.find(id);
    if (entry == nullptr)
    {
      return std::nullopt;
    }
    const State& state = entry->state;
    return OrderState{.localOrder = state.localOrder,
                      .status = state.status,
                      .filled = state.filled,
                      .createdAt = state.createdAt,
                      .lastUpdate = state.lastUpdate};
  }

  std::optional<OrderEventStatus> getStatus(OrderId id) const
  {
    _lock.lockToRead();
    std::lock_guard<Lock> lock(_lock, std::adopt_lock);
    const Entry* entry = _orders.find(id);
    return entry ? std::optional<OrderEventStatus>{entry->state.status} : std::nullopt;
  }

  void clear()
  {
    std::lock_guard<Lock> lock(_lock);
    _orders.clear();
    _last = nullptr;
    _lastId = {};
    _finished.clear();
    _oldestFinished = 0;
    _cancelsAhead.clear();
  }

 private:
  static constexpr size_t kCancelsAheadKept = 64;

  // An OrderState without the ids of the venue, which no event brings.
  struct State
  {
    Order localOrder;
    OrderEventStatus status{OrderEventStatus::NEW};
    Quantity filled{};
    TimePoint createdAt{};
    TimePoint lastUpdate{};

    bool isTerminal() const noexcept { return isTerminalStatus(status); }
  };
  struct Entry
  {
    State state;
    OrderEventStatus beforeCancel{};  // read while the status is PENDING_CANCEL
    OrderId replacedBy{};             // read while the status is REPLACED
    // The number of the last cancel. An order takes its cancel along to a new id,
    // and the old id keeps the number.
    uint64_t cancel{};
    // The venue has spoken of the order. REPLACED alone does not say so: an
    // order that waits to be sent can be replaced too, and refused after that.
    bool confirmed{false};
  };

  // The entry of the order an event is about. The events of an order mostly come
  // one after another, so the last entry is kept at hand. No event drops the
  // order it is about, so only clear() has to let go of it.
  std::pair<Entry*, bool> entryOf(OrderId id)
  {
    if (id == _lastId)
    {
      return {_last, false};
    }
    const auto found = _orders.insert(id);
    _last = found.first;
    _lastId = id;
    return found;
  }

  void notePendingCancel(const OrderEvent& ev)
  {
    const OrderId id = ev.order.id;
    Entry* entry = id == _lastId ? _last : _orders.find(id);
    if (entry == nullptr || entry->state.isTerminal())
    {
      // The order is one that a replacement on its way is to bring. It may never
      // come, and nothing tells that when the order to be replaced ends first.
      takeCancelAhead(id);
      if (_cancelsAhead.size() == kCancelsAheadKept)
      {
        _cancelsAhead.erase(_cancelsAhead.begin());
      }
      _cancelsAhead.push_back(id);
      return;
    }
    State& state = entry->state;
    if (state.status != ev.status)
    {
      entry->beforeCancel = state.status;
    }
    entry->cancel = ++_cancels;
    entry->confirmed = true;
    stamp(state, ev, false);
    state.localOrder = ev.order;
    state.status = ev.status;
  }

  // Whether an order still to come under the id has its cancel already.
  bool takeCancelAhead(OrderId id) { return std::erase(_cancelsAhead, id) != 0; }

  // The refusal can name any id the order has had since the cancel was sent. One
  // the order left before is of an earlier cancel, and the last is on its way.
  void noteRefusedCancel(OrderId id)
  {
    takeCancelAhead(id);
    Entry* entry = _orders.find(id);
    const Entry* named = entry;
    while (entry != nullptr && entry->state.status == OrderEventStatus::REPLACED)
    {
      entry = _orders.find(entry->replacedBy);
    }
    if (entry != nullptr && entry->state.status == OrderEventStatus::PENDING_CANCEL &&
        entry->cancel == named->cancel)
    {
      entry->state.status = entry->beforeCancel;
    }
  }

  // REJECTED_RATE_LIMIT does not say which request was refused, a submit or a
  // cancel of the order. An id is refused as a duplicate because another order
  // works under it.
  static bool mayBeOfAnother(const OrderEvent& ev)
  {
    return ev.status == OrderEventStatus::REJECTED_RATE_LIMIT ||
           (ev.status == OrderEventStatus::REJECTED && ev.rejectReason == kRejectDuplicateOrderId);
  }

  // A venue can report the first fill of an order before the order itself.
  static bool opensAfterAFill(OrderEventStatus status, const State& state)
  {
    return (status == OrderEventStatus::SUBMITTED || status == OrderEventStatus::ACCEPTED) &&
           !state.filled.isZero();
  }

  // Whether the order can still change. One that ended with a refusal that may
  // have been of another request can: the refusal came before any news of the
  // order, and then the venue goes on to speak of an order that works.
  bool goesOn(Entry& entry)
  {
    if (mayComeBack(entry))
    {
      bringBack(entry);
    }
    return !entry.state.isTerminal();
  }

  static bool mayComeBack(const Entry& entry)
  {
    return entry.state.isTerminal() && !entry.confirmed;
  }

  void bringBack(Entry& entry)
  {
    std::rotate(_finished.begin(), _finished.begin() + _oldestFinished, _finished.end());
    _oldestFinished = 0;
    std::erase(_finished, entry.state.localOrder.id);
    entry.state.status = OrderEventStatus::ACCEPTED;
  }

  // Whether the order was replaced, once or more, and had the id `id` after that.
  bool wentOnTo(const Entry& entry, OrderId id) const
  {
    const Entry* at = &entry;
    while (at->state.status == OrderEventStatus::REPLACED)
    {
      if (at->replacedBy == id)
      {
        return true;
      }
      at = _orders.find(at->replacedBy);
      if (at == nullptr)
      {
        return false;
      }
    }
    return false;
  }

  // A replacement works on as the order did. It keeps the id unless the
  // executor gave it one of its own; a live runner reports no new order at all.
  // Its quantity is what was left to fill, so its fills are counted anew.
  void noteReplaced(const OrderEvent& ev)
  {
    const bool sameId = ev.newOrder.id == OrderId{} || ev.newOrder.id == ev.order.id;
    const auto [entry, isNew] = entryOf(ev.order.id);
    State& old = entry->state;
    if (!isNew && !goesOn(*entry))
    {
      return;
    }
    if (isNew)
    {
      old.status = OrderEventStatus::ACCEPTED;
    }
    stamp(old, ev, isNew);
    if (sameId)
    {
      if (ev.newOrder.id == OrderId{})
      {
        old.localOrder = ev.order;
        return;
      }
      old.localOrder = ev.newOrder;
      old.filled = ev.newOrder.filledQuantity;
      return;
    }
    const bool cancelSent = old.status == OrderEventStatus::PENDING_CANCEL;
    OrderEventStatus working = cancelSent ? entry->beforeCancel : old.status;
    old.localOrder = ev.order;

    const auto [added, isUnheardOf] = _orders.insert(ev.newOrder.id);
    State& next = added->state;
    // An order can go back to an id it had before.
    const bool comesBack = mayComeBack(*added) || wentOnTo(*added, ev.order.id);
    if (comesBack)
    {
      // Before the old order ends, so that it takes the place this one leaves.
      bringBack(*added);
    }
    const bool starts = isUnheardOf || comesBack;
    const bool cancelAhead = takeCancelAhead(ev.newOrder.id);
    // A cancel on its way goes on to the new id, unless the order has ended there
    // or got another.
    const bool takesCancel =
        (cancelSent || cancelAhead) && (starts || (!next.isTerminal() && next.status != OrderEventStatus::PENDING_CANCEL));
    added->confirmed = entry->confirmed || (!starts && added->confirmed);
    entry->confirmed = true;
    entry->replacedBy = ev.newOrder.id;
    setStatus(old, OrderEventStatus::REPLACED);
    if (starts)
    {
      stamp(next, ev, isUnheardOf);
      next.localOrder = ev.newOrder;
      next.filled = ev.newOrder.filledQuantity;
      if (working == OrderEventStatus::PARTIALLY_FILLED && next.filled.isZero())
      {
        working = OrderEventStatus::ACCEPTED;
      }
      next.status = working;
    }
    if (takesCancel)
    {
      added->beforeCancel = next.status;
      added->cancel = cancelAhead ? ++_cancels : entry->cancel;
      next.status = OrderEventStatus::PENDING_CANCEL;
    }
  }

  // The time of the event, which in a backtest is the simulated one.
  static void stamp(State& state, const OrderEvent& ev, bool isNew)
  {
    state.lastUpdate = ev.exchangeTsNs ? fromUnixNs(ev.exchangeTsNs) : now();
    if (isNew)
    {
      state.createdAt = state.lastUpdate;
    }
  }

  // The last use of `state`: making room may drop another order, never this one.
  void setStatus(State& state, OrderEventStatus status)
  {
    state.status = status;
    if (!state.isTerminal())
    {
      return;
    }
    const OrderId id = state.localOrder.id;
    if (_finished.size() < kFinishedKept)
    {
      _finished.push_back(id);
      return;
    }
    _orders.erase(_finished[_oldestFinished]);
    _finished[_oldestFinished] = id;
    _oldestFinished = (_oldestFinished + 1) % kFinishedKept;
  }

  // Held for one look or one change, and most of the time nobody else wants it.
  // An event goes before the readers that wait, however often they ask. Nobody
  // sleeps: the strategy reads in its handlers too, in the thread of the events.
  class Lock
  {
   public:
    void lock() noexcept
    {
      if (_held.exchange(true, std::memory_order_acquire)) [[unlikely]]
      {
        wait();
      }
    }
    void lockToRead() noexcept
    {
      if (_eventsWaiting.load(std::memory_order_relaxed) != 0 ||
          _held.exchange(true, std::memory_order_acquire)) [[unlikely]]
      {
        waitToRead();
      }
    }
    void unlock() noexcept { _held.store(false, std::memory_order_release); }

   private:
    LRVX_NO_INLINE void wait() noexcept
    {
      _eventsWaiting.fetch_add(1, std::memory_order_relaxed);
      BusyBackoff backoff(BackoffMode::AGGRESSIVE);
      do
      {
        backoff.pause();
      } while (_held.load(std::memory_order_relaxed) ||
               _held.exchange(true, std::memory_order_acquire));
      _eventsWaiting.fetch_sub(1, std::memory_order_relaxed);
    }
    LRVX_NO_INLINE void waitToRead() noexcept
    {
      BusyBackoff backoff(BackoffMode::AGGRESSIVE);
      do
      {
        backoff.pause();
      } while (_eventsWaiting.load(std::memory_order_relaxed) != 0 ||
               _held.load(std::memory_order_relaxed) ||
               _held.exchange(true, std::memory_order_acquire));
    }

    std::atomic<bool> _held{false};
    std::atomic<int> _eventsWaiting{0};
  };

  mutable Lock _lock;
  IdMap<Entry> _orders;  // a run that keeps no more orders than before takes no memory
  Entry* _last{nullptr};
  OrderId _lastId{};
  std::vector<OrderId> _finished;  // a ring once full
  size_t _oldestFinished{0};
  std::vector<OrderId> _cancelsAhead;  // of orders that are still to come
  uint64_t _cancels{0};
};

}  // namespace lrvx
