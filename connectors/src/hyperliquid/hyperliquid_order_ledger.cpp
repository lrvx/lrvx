/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

namespace lrvx
{

namespace
{

constexpr uint64_t bitOf(OrderEventStatus s) { return uint64_t{1} << static_cast<unsigned>(s); }

static_assert(static_cast<unsigned>(OrderEventStatus::REPLACED_GAS) < 64);

bool isTerminal(OrderEventStatus s)
{
  return s == OrderEventStatus::FILLED || s == OrderEventStatus::CANCELED ||
         s == OrderEventStatus::REJECTED || s == OrderEventStatus::EXPIRED ||
         s == OrderEventStatus::REPLACED;
}

// Refusals of a request about a live order: they say nothing of the order's
// own life, so they do not bar its SUBMITTED.
constexpr uint64_t kRequestRefusals =
    bitOf(OrderEventStatus::REPLACE_REJECTED) | bitOf(OrderEventStatus::REJECTED_RATE_LIMIT);

}  // namespace

HyperliquidOrderLedger::HyperliquidOrderLedger(std::chrono::seconds retention, size_t maxFinished,
                                               std::chrono::milliseconds turnWait)
    : _retention(retention), _maxFinished(maxFinished), _turnWait(turnWait)
{
}

HyperliquidOrderLedger::Turn::Turn(Turn&& other) noexcept : _ledger(other._ledger), _id(other._id)
{
  other._ledger = nullptr;
}

HyperliquidOrderLedger::Turn& HyperliquidOrderLedger::Turn::operator=(Turn&& other) noexcept
{
  if (this != &other)
  {
    release();
    _ledger = other._ledger;
    _id = other._id;
    other._ledger = nullptr;
  }
  return *this;
}

HyperliquidOrderLedger::Turn::~Turn() { release(); }

void HyperliquidOrderLedger::Turn::release()
{
  if (_ledger)
  {
    _ledger->releaseTurn(_id);
    _ledger = nullptr;
  }
}

HyperliquidOrderLedger::Turn HyperliquidOrderLedger::turn(OrderId id)
{
  const std::thread::id me = std::this_thread::get_id();
  std::unique_lock lock(_mutex);
  if (const auto it = _turns.find(id); it != _turns.end() && it->second.thread == me)
  {
    ++it->second.holds;
    return Turn(this, id);
  }
  const bool free = _turnReleased.wait_for(lock, _turnWait,
                                           [&]
                                           {
                                             return !_turns.contains(id);
                                           });
  if (!free)
  {
    return Turn{};
  }
  _turns.emplace(id, TurnHolder{me, 1});
  return Turn(this, id);
}

void HyperliquidOrderLedger::releaseTurn(OrderId id)
{
  {
    std::lock_guard lock(_mutex);
    const auto it = _turns.find(id);
    if (it == _turns.end() || --it->second.holds > 0)
    {
      return;
    }
    _turns.erase(it);
  }
  _turnReleased.notify_all();
}

bool HyperliquidOrderLedger::registerOrder(std::string_view cloid, const Order& order,
                                           bool inTracker)
{
  std::lock_guard lock(_mutex);
  std::string key(cloid);
  if (_byCloid.contains(key) || _entries.contains(order.id) || _reserved.contains(order.id))
  {
    return false;
  }
  Entry& entry = _entries[order.id];
  entry.order = order;
  entry.cloid = key;
  entry.tracked = inTracker;
  _byCloid.emplace(std::move(key), order.id);
  return true;
}

Quantity HyperliquidOrderLedger::track(OrderId id)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(id);
  if (!entry || entry->tracked)
  {
    return Quantity{};
  }
  entry->tracked = true;
  const Quantity handed = Quantity::fromRaw(entry->untrackedQty);
  entry->untrackedQty = 0;
  return handed;
}

bool HyperliquidOrderLedger::bindOid(std::string_view cloid, uint64_t oid)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return false;
  }
  if (const auto bound = _byOid.find(oid); bound != _byOid.end())
  {
    return bound->second == byCloid->second;
  }
  Entry& entry = _entries.at(byCloid->second);
  if (!entry.oids.empty())
  {
    if (entry.pendingReplacement)
    {
      const Order replacement = *entry.pendingReplacement;
      replaceLocked(byCloid, replacement, false, Clock::now());
      _byOid.emplace(oid, replacement.id);
      _entries.at(replacement.id).oids.push_back(oid);
      return true;
    }
    if (entry.replaceAborted)
    {
      return false;
    }
  }
  _byOid.emplace(oid, byCloid->second);
  entry.oids.push_back(oid);
  return true;
}

std::optional<uint64_t> HyperliquidOrderLedger::oidOf(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  if (!entry || entry->oids.empty())
  {
    return std::nullopt;
  }
  return entry->oids.back();
}

bool HyperliquidOrderLedger::beginReplace(std::string_view cloid, const Order& replacement)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end() || _entries.contains(replacement.id) ||
      _reserved.contains(replacement.id))
  {
    return false;
  }
  Entry& entry = _entries.at(byCloid->second);
  if (entry.completed || entry.pendingReplacement)
  {
    return false;
  }
  entry.pendingReplacement = replacement;
  _reserved.insert(replacement.id);
  return true;
}

bool HyperliquidOrderLedger::commitReplace(std::string_view cloid, Clock::time_point now)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return false;
  }
  const Entry& entry = _entries.at(byCloid->second);
  if (!entry.pendingReplacement)
  {
    return false;
  }
  const Order replacement = *entry.pendingReplacement;
  replaceLocked(byCloid, replacement, false, now);
  return true;
}

bool HyperliquidOrderLedger::abortReplace(std::string_view cloid)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return false;
  }
  Entry& entry = _entries.at(byCloid->second);
  if (!entry.pendingReplacement)
  {
    return false;
  }
  _reserved.erase(entry.pendingReplacement->id);
  entry.pendingReplacement.reset();
  entry.replaceAborted = true;
  return true;
}

bool HyperliquidOrderLedger::replaceOrder(std::string_view cloid, const Order& replacement,
                                          Clock::time_point now)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end() || _entries.contains(replacement.id) ||
      _reserved.contains(replacement.id) ||
      _entries.at(byCloid->second).pendingReplacement.has_value())
  {
    return false;
  }
  replaceLocked(byCloid, replacement, true, now);
  return true;
}

void HyperliquidOrderLedger::replaceLocked(
    std::unordered_map<std::string, OrderId>::iterator byCloid, const Order& replacement,
    bool tracked, Clock::time_point now)
{
  const OrderId oldId = byCloid->second;
  Entry& old = _entries.at(oldId);
  if (old.pendingReplacement)
  {
    _reserved.erase(old.pendingReplacement->id);
    old.pendingReplacement.reset();
  }
  old.replaced = true;
  // Claimed under the committing lock, so no report the other thread reads
  // after the commit can end the order first.
  if (!old.terminal)
  {
    Replace due{old.order, replacement};
    due.order.filledQuantity = Quantity::fromRaw(old.publishedQty);
    // The venue had the order, so its sequence starts with SUBMITTED even
    // when the replace is the first report of it.
    due.submitted = claimLocked(old, OrderEventStatus::SUBMITTED);
    claimLocked(old, OrderEventStatus::REPLACED);
    _replaceDue.insert_or_assign(oldId, std::move(due));
  }
  Entry& entry = _entries[replacement.id];
  entry.order = replacement;
  entry.cloid = byCloid->first;
  entry.tracked = tracked;
  // The replace is reported on the old order; nobody publishes the
  // replacement's SUBMITTED.
  entry.claimed |= bitOf(OrderEventStatus::SUBMITTED);
  byCloid->second = replacement.id;
  // May evict the old entry at once (a bound of zero finished orders).
  completeLocked(oldId, now);
}

bool HyperliquidOrderLedger::knows(OrderId id) const
{
  std::lock_guard lock(_mutex);
  return _entries.contains(id) || _reserved.contains(id);
}

bool HyperliquidOrderLedger::replaced(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  return entry && entry->replaced;
}

std::optional<HyperliquidOrderLedger::Replace> HyperliquidOrderLedger::takeReplace(OrderId oldId)
{
  std::lock_guard lock(_mutex);
  const auto it = _replaceDue.find(oldId);
  if (it == _replaceDue.end())
  {
    return std::nullopt;
  }
  Replace due = std::move(it->second);
  _replaceDue.erase(it);
  return due;
}

std::optional<Order> HyperliquidOrderLedger::findByCloid(std::string_view cloid) const
{
  std::lock_guard lock(_mutex);
  const auto it = _byCloid.find(std::string(cloid));
  if (it == _byCloid.end())
  {
    return std::nullopt;
  }
  return _entries.at(it->second).order;
}

std::optional<Order> HyperliquidOrderLedger::findByOid(uint64_t oid) const
{
  std::lock_guard lock(_mutex);
  const auto it = _byOid.find(oid);
  if (it == _byOid.end())
  {
    return std::nullopt;
  }
  return _entries.at(it->second).order;
}

std::optional<Order> HyperliquidOrderLedger::find(std::string_view cloid, uint64_t oid) const
{
  std::lock_guard lock(_mutex);
  if (const auto it = _byOid.find(oid); it != _byOid.end())
  {
    return _entries.at(it->second).order;
  }
  if (cloid.empty())
  {
    return std::nullopt;
  }
  const auto it = _byCloid.find(std::string(cloid));
  if (it == _byCloid.end())
  {
    return std::nullopt;
  }
  // A bound oid of this entry was answered above, so here the oid is either
  // none or one no remembered order owns.
  const Entry& entry = _entries.at(it->second);
  if (oid != 0 && !entry.oids.empty())
  {
    return std::nullopt;
  }
  return entry.order;
}

std::optional<HyperliquidOrderLedger::Increment> HyperliquidOrderLedger::onInlineTotal(
    OrderId id, Quantity totalSz, Price avgPx)
{
  if (totalSz.raw() <= 0 || avgPx.raw() <= 0)
  {
    return std::nullopt;
  }
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(id);
  if (!entry)
  {
    return std::nullopt;
  }
  const Quantity published = Quantity::fromRaw(entry->publishedQty);
  if (totalSz <= published)
  {
    return std::nullopt;
  }

  const Quantity remainder = totalSz - published;
  Price price = avgPx;
  if (published.raw() > 0)
  {
    // Earlier increments went out at their own prices; the remainder carries
    // whatever notional is left for the whole to average avgPx.
    const Volume left = totalSz * avgPx - entry->publishedNotional;
    const Price agreeing = left / remainder;
    if (agreeing.raw() > 0)
    {
      price = agreeing;
    }
  }

  return publishLocked(*entry, remainder, price, totalSz);
}

std::optional<HyperliquidOrderLedger::Increment> HyperliquidOrderLedger::onStreamFill(OrderId id,
                                                                                      uint64_t tid,
                                                                                      Quantity sz,
                                                                                      Price px)
{
  if (sz.raw() <= 0 || px.raw() <= 0)
  {
    return std::nullopt;
  }
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(id);
  if (!entry || !entry->tids.insert(tid).second)
  {
    return std::nullopt;
  }

  const Quantity streamed = Quantity::fromRaw(entry->streamQty) + sz;
  entry->streamQty = streamed.raw();
  const Quantity published = Quantity::fromRaw(entry->publishedQty);
  if (streamed <= published)
  {
    return std::nullopt;
  }

  // The stream's total was at or below the published mark before this fill,
  // so what it adds is never more than the fill itself.
  return publishLocked(*entry, streamed - published, px, streamed);
}

HyperliquidOrderLedger::Increment HyperliquidOrderLedger::publishLocked(Entry& entry, Quantity qty,
                                                                        Price price,
                                                                        Quantity cumulative)
{
  entry.publishedQty = cumulative.raw();
  entry.publishedNotional += qty * price;
  if (!entry.tracked)
  {
    entry.untrackedQty += qty.raw();
  }
  return Increment{qty, price, cumulative, cumulative >= entry.order.quantity, entry.tracked};
}

bool HyperliquidOrderLedger::claimStatus(OrderId id, OrderEventStatus status)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(id);
  if (!entry)
  {
    return false;
  }
  return claimLocked(*entry, status);
}

bool HyperliquidOrderLedger::claimLocked(Entry& entry, OrderEventStatus status)
{
  if (status == OrderEventStatus::PARTIALLY_FILLED)
  {
    return true;
  }
  if (entry.terminal)
  {
    return false;
  }
  const uint64_t bit = bitOf(status);
  switch (status)
  {
    case OrderEventStatus::SUBMITTED:
      if ((entry.claimed & ~kRequestRefusals) != 0)
      {
        return false;
      }
      break;
    case OrderEventStatus::PENDING_TRIGGER:
      if ((entry.claimed &
           (bit | bitOf(OrderEventStatus::ACCEPTED) | bitOf(OrderEventStatus::TRIGGERED))) != 0)
      {
        return false;
      }
      break;
    case OrderEventStatus::ACCEPTED:
      if ((entry.claimed & (bit | bitOf(OrderEventStatus::PENDING_TRIGGER))) != 0)
      {
        return false;
      }
      break;
    case OrderEventStatus::TRIGGERED:
      if ((entry.claimed & bit) != 0)
      {
        return false;
      }
      break;
    default:
      break;
  }
  entry.claimed |= bit;
  if (isTerminal(status))
  {
    entry.terminal = status;
  }
  return true;
}

std::optional<OrderEventStatus> HyperliquidOrderLedger::terminalStatus(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  return entry ? entry->terminal : std::nullopt;
}

Quantity HyperliquidOrderLedger::published(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  return entry ? Quantity::fromRaw(entry->publishedQty) : Quantity{};
}

void HyperliquidOrderLedger::complete(OrderId id, Clock::time_point now)
{
  std::lock_guard lock(_mutex);
  completeLocked(id, now);
}

void HyperliquidOrderLedger::completeLocked(OrderId id, Clock::time_point now)
{
  if (Entry* entry = entryLocked(id); entry && !entry->completed)
  {
    entry->completed = true;
    entry->completedAt = now;
    _completed.push_back(id);
  }
  evictLocked(now);
}

size_t HyperliquidOrderLedger::size() const
{
  std::lock_guard lock(_mutex);
  return _entries.size();
}

HyperliquidOrderLedger::Entry* HyperliquidOrderLedger::entryLocked(OrderId id)
{
  const auto it = _entries.find(id);
  return it == _entries.end() ? nullptr : &it->second;
}

const HyperliquidOrderLedger::Entry* HyperliquidOrderLedger::entryLocked(OrderId id) const
{
  const auto it = _entries.find(id);
  return it == _entries.end() ? nullptr : &it->second;
}

// The deque is in completion order, and completion times come from a steady
// clock, so the expired ones are all at its front.
void HyperliquidOrderLedger::evictLocked(Clock::time_point now)
{
  while (!_completed.empty())
  {
    const auto it = _entries.find(_completed.front());
    const bool overBound = _completed.size() > _maxFinished;
    const bool expired = now - it->second.completedAt > _retention;
    if (!overBound && !expired)
    {
      break;
    }
    // After a modify the cloid names the replacement in this ledger, which
    // outlives this entry.
    if (const auto byCloid = _byCloid.find(it->second.cloid);
        byCloid != _byCloid.end() && byCloid->second == it->first)
    {
      _byCloid.erase(byCloid);
    }
    for (uint64_t oid : it->second.oids)
    {
      _byOid.erase(oid);
    }
    if (it->second.pendingReplacement)
    {
      _reserved.erase(it->second.pendingReplacement->id);
    }
    _entries.erase(it);
    _completed.pop_front();
  }
}

}  // namespace lrvx
