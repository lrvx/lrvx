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
#include "lrvx/execution/order.h"

#include <atomic>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace lrvx
{

/// The reason in the order event of a refused signal: the token of what refused
/// it and, after a colon, the detail that gave.
inline std::string refusalReason(std::string_view token, std::string_view detail = {})
{
  std::string reason{token};
  if (!detail.empty())
  {
    reason += ": ";
    reason += detail;
  }
  return reason;
}

/// What a strategy hears of an order that was refused before it was placed. Of
/// an OCO it knows the first.
inline OrderEvent refusedPlacement(const Order& order, std::string reason)
{
  OrderEvent event;
  event.status = OrderEventStatus::REJECTED;
  event.order = order;
  event.rejectReason = std::move(reason);
  return event;
}

/// What a strategy hears of a Modify that was refused: `order` works on as it is.
inline OrderEvent refusedChange(const Order& order, const Order& newOrder, std::string reason)
{
  OrderEvent event;
  event.status = OrderEventStatus::REPLACE_REJECTED;
  event.order = order;
  event.newOrder = newOrder;
  event.rejectReason = std::move(reason);
  return event;
}

/// Order events made inside an emit. They wait until the callback the signal
/// came from has returned: the strategy does not have the order id before, and
/// one that sends a refused order again would call itself without end.
template <typename Event>
class HeldEvents
{
 public:
  void add(Event event)
  {
    const std::lock_guard lock{_mutex};
    _events.push_back(std::move(event));
    _size = _events.size();
  }

  bool empty() const noexcept { return _size.load() == 0; }

  /// Hands over the events held now. Those that come in the meantime wait for
  /// the next call, and so does the rest when `take` throws.
  template <typename Take>
  void handOver(Take&& take)
  {
    for (size_t due = _size.load(); due > 0; --due)
    {
      std::optional<Event> event;
      {
        const std::lock_guard lock{_mutex};
        if (_events.empty())
        {
          return;
        }
        event = std::move(_events.front());
        _events.pop_front();
        _size = _events.size();
      }
      take(*event);
    }
  }

  void clear()
  {
    const std::lock_guard lock{_mutex};
    _events.clear();
    _size = 0;
  }

 private:
  std::mutex _mutex;
  std::deque<Event> _events;
  // What the events are counted by where nothing was refused.
  std::atomic<size_t> _size{0};
};
using HeldOrderEvents = HeldEvents<OrderEvent>;

}  // namespace lrvx
