/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/engine/sorted_keys.h"
#include "lrvx-venue/engine/state_hash_tags.h"
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/messages.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace lrvx::venue
{

// Which connection each live order is tied to (see kEverySession). The end of
// the connection takes its orders down, and only the engine knows which of
// them are still alive.
//
// Orders without a session are not here, so a venue where nobody asked for
// cancel-on-disconnect keeps this empty.
class OrderSessions
{
 public:
  // An id can be used again after its order left, so 0 clears.
  void tie(OrderId id, uint32_t session)
  {
    if (session != 0)
    {
      byOrder_[id] = session;
    }
    else
    {
      forget(id);
    }
  }

  void forget(OrderId id)
  {
    if (!byOrder_.empty())
    {
      byOrder_.erase(id);
    }
  }

  // Its orders are tied to none from here on.
  void release(uint32_t session)
  {
    // order: not observable -- each tie is judged on its own
    std::erase_if(byOrder_, [session](const auto& tie)
                  { return tie.second == session; });
  }

  // 0 = none.
  uint32_t of(OrderId id) const
  {
    if (byOrder_.empty())
    {
      return 0;
    }
    const auto it = byOrder_.find(id);
    return it == byOrder_.end() ? 0 : it->second;
  }

  bool empty() const noexcept { return byOrder_.empty(); }

  // Whether the end of `session` takes this order down.
  bool belongs(OrderId id, uint32_t session) const
  {
    const uint32_t own = of(id);
    return own != 0 && (session == kEverySession || own == session);
  }

  // Ascending: their cancels are published in this order.
  std::vector<OrderId> ordersOf(uint32_t session) const
  {
    std::vector<OrderId> ids = sortedKeysOf(byOrder_);
    if (session != kEverySession)
    {
      std::erase_if(ids, [&](OrderId id)
                    { return byOrder_.at(id) != session; });
    }
    return ids;
  }

  // Nothing is folded for an empty table: the hash is then what it was before
  // there was one.
  uint64_t hashInto(uint64_t h) const
  {
    for (const OrderId id : sortedKeysOf(byOrder_))
    {
      h = mix(h, hash_tags::kOrderSession);
      h = mix(h, id);
      h = mix(h, byOrder_.at(id));
    }
    return h;
  }

 private:
  std::unordered_map<OrderId, uint32_t> byOrder_;
};

}  // namespace lrvx::venue
