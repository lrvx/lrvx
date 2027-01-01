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

namespace lrvx::venue
{

// Live orders that an amend has given a new clientOrderId.
//
// A FIX order is entered under a ClOrdID that is also its venue id, so its
// first name needs no index. Every replace after that brings a new one, and
// the next request names the order by it. Only those orders are here: a venue
// nobody replaces on over FIX keeps this empty, and every path that touches it
// tests for that first.
class OrderNames
{
 public:
  // `name` replaces whatever name the order was given before.
  void rename(OrderId id, uint64_t account, uint64_t name)
  {
    forget(id);
    byOrder_[id] = Name{account, name};
    byAccount_[account][name] = id;
  }

  void forget(OrderId id)
  {
    if (byOrder_.empty())
    {
      return;
    }
    const auto it = byOrder_.find(id);
    if (it == byOrder_.end())
    {
      return;
    }
    const auto own = byAccount_.find(it->second.account);
    own->second.erase(it->second.name);
    if (own->second.empty())
    {
      byAccount_.erase(own);
    }
    byOrder_.erase(it);
  }

  // The order `account` calls `name`, or nullptr. Names are the account's own:
  // two accounts may use one number.
  const OrderId* find(uint64_t account, uint64_t name) const noexcept
  {
    if (byOrder_.empty())
    {
      return nullptr;
    }
    const auto own = byAccount_.find(account);
    if (own == byAccount_.end())
    {
      return nullptr;
    }
    const auto it = own->second.find(name);
    return it == own->second.end() ? nullptr : &it->second;
  }

  bool empty() const noexcept { return byOrder_.empty(); }

  // Every order some account calls `name`. For a request that speaks for no
  // account of its own; it asks each account that has a renamed order.
  template <class Fn>
  void forEachCalled(uint64_t name, Fn&& fn) const
  {
    // order: not observable -- the callers ask whether there is one order, and which
    for (const auto& [account, names] : byAccount_)
    {
      if (const auto it = names.find(name); it != names.end())
      {
        fn(it->second);
      }
    }
  }

  bool renamed(OrderId id) const noexcept
  {
    return !byOrder_.empty() && byOrder_.count(id) != 0;
  }

  // Nothing is folded for an empty index, so a venue without renamed orders
  // hashes as it did before there was one.
  uint64_t hashInto(uint64_t h) const
  {
    for (const OrderId id : sortedKeysOf(byOrder_))
    {
      const Name& n = byOrder_.at(id);
      h = mix(h, hash_tags::kRenamedOrder);
      h = mix(h, id);
      h = mix(h, n.account);
      h = mix(h, n.name);
    }
    return h;
  }

 private:
  struct Name
  {
    uint64_t account{0};
    uint64_t name{0};
  };

  std::unordered_map<OrderId, Name> byOrder_;
  std::unordered_map<uint64_t, std::unordered_map<uint64_t, OrderId>> byAccount_;
};

}  // namespace lrvx::venue
