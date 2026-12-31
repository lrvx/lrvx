/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

#include <utility>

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

bool HyperliquidOrderLedger::registerOrder(std::string_view cloid, const Order& order)
{
  std::lock_guard lock(_mutex);
  std::string key(cloid);
  if (_byCloid.contains(key) || _reserved.contains(order.id))
  {
    return false;
  }
  if (const auto known = _entries.find(order.id); known != _entries.end())
  {
    if (!known->second.completed || known->second.terminal != OrderEventStatus::REJECTED)
    {
      return false;
    }
    std::erase(_completed, order.id);
    forgetLocked(known);
  }
  Entry& entry = _entries[order.id];
  entry.order = order;
  entry.cloid = key;
  _byCloid.emplace(std::move(key), order.id);
  return true;
}

bool HyperliquidOrderLedger::reused(OrderId id, std::string_view cloid) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  return entry && entry->cloid != cloid;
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
  const std::optional<OrderId> waiting = withoutOidLocked(byCloid->second, oid).earliest;
  const Entry& entry = _entries.at(byCloid->second);
  if (!waiting && entry.pendingReplacement)
  {
    const Order replacement = *entry.pendingReplacement;
    replaceLocked(byCloid, replacement, Clock::now());
  }
  else if (!waiting && entry.replaceAborted)
  {
    return false;
  }
  const OrderId owner = waiting.value_or(byCloid->second);
  _byOid.emplace(oid, owner);
  _entries.at(owner).oids.push_back(oid);
  return owner == byCloid->second;
}

size_t HyperliquidOrderLedger::possibleOwners(std::string_view cloid, uint64_t oid) const
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return 0;
  }
  return withoutOidLocked(byCloid->second, oid).count +
         (_entries.at(byCloid->second).pendingReplacement ? 1 : 0);
}

HyperliquidOrderLedger::Waiting HyperliquidOrderLedger::withoutOidLocked(OrderId named,
                                                                         uint64_t oid) const
{
  const std::string& cloid = _entries.at(named).cloid;
  Waiting waiting;
  for (std::optional<OrderId> id = named; id;)
  {
    const Entry* entry = entryLocked(*id);
    // Forgotten, or its id names an order sent under another cloid by now.
    if (!entry || entry->cloid != cloid)
    {
      break;
    }
    if (entry->oids.empty())
    {
      waiting.earliest = id;
      ++waiting.count;
    }
    else if (oid > entry->oids.front())
    {
      break;
    }
    else
    {
      waiting = Waiting{};
    }
    id = entry->predecessor;
  }
  return waiting;
}

bool HyperliquidOrderLedger::bindOwnOid(OrderId id, uint64_t oid)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(id);
  if (!entry)
  {
    return false;
  }
  const auto [bound, inserted] = _byOid.emplace(oid, id);
  if (inserted)
  {
    entry->oids.push_back(oid);
  }
  return bound->second == id;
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

bool HyperliquidOrderLedger::beginReplace(std::string_view cloid, OrderId old,
                                          const Order& replacement)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end() || byCloid->second != old || _entries.contains(replacement.id) ||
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
  entry.replaceLeftOpen = false;
  _reserved.insert(replacement.id);
  return true;
}

bool HyperliquidOrderLedger::commitReplace(std::string_view cloid, OrderId replacement,
                                           Clock::time_point now)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return false;
  }
  const Entry& entry = _entries.at(byCloid->second);
  if (!entry.pendingReplacement || entry.pendingReplacement->id != replacement)
  {
    return false;
  }
  const Order pending = *entry.pendingReplacement;
  replaceLocked(byCloid, pending, now);
  return true;
}

bool HyperliquidOrderLedger::abortReplace(std::string_view cloid, OrderId replacement)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return false;
  }
  Entry& entry = _entries.at(byCloid->second);
  if (!entry.pendingReplacement || entry.pendingReplacement->id != replacement)
  {
    return false;
  }
  abortLocked(entry);
  return true;
}

void HyperliquidOrderLedger::abortLocked(Entry& entry)
{
  _reserved.erase(entry.pendingReplacement->id);
  entry.pendingReplacement.reset();
  entry.replaceAborted = true;
}

void HyperliquidOrderLedger::leaveReplaceOpen(OrderId id, OrderId replacement)
{
  std::lock_guard lock(_mutex);
  if (Entry* entry = entryLocked(id);
      entry && entry->pendingReplacement && entry->pendingReplacement->id == replacement)
  {
    entry->replaceLeftOpen = true;
  }
}

std::optional<HyperliquidOrderLedger::Replace> HyperliquidOrderLedger::takeFailedReplace(OrderId id)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(id);
  if (!entry || !entry->completed || !entry->pendingReplacement || !entry->replaceLeftOpen)
  {
    return std::nullopt;
  }
  Replace failed{entry->order, *entry->pendingReplacement};
  abortLocked(*entry);
  return failed;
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
  replaceLocked(byCloid, replacement, now);
  return true;
}

void HyperliquidOrderLedger::replaceLocked(
    std::unordered_map<std::string, OrderId>::iterator byCloid, const Order& replacement,
    Clock::time_point now)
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
  entry.predecessor = oldId;
  // The venue takes no modify of a canceled order, so the cancel came after.
  entry.canceled = std::exchange(old.canceled, false);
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

bool HyperliquidOrderLedger::replacePending(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  return _reserved.contains(id) || (entry && entry->pendingReplacement);
}

std::optional<OrderId> HyperliquidOrderLedger::cancelConfirmed(OrderId id, std::string_view cloid)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return id;
  }
  Entry& entry = _entries.at(byCloid->second);
  entry.canceled = true;
  if (entry.pendingReplacement)
  {
    return std::nullopt;
  }
  return byCloid->second;
}

bool HyperliquidOrderLedger::canceled(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  return entry && entry->canceled && !entry->pendingReplacement;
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

void HyperliquidOrderLedger::trackReplacement(OrderTracker& tracker, OrderId oldId,
                                              const Order& replacement)
{
  std::string oid;
  std::string cloid;
  {
    std::lock_guard lock(_mutex);
    const Entry* entry = entryLocked(replacement.id);
    if (!entry)
    {
      return;
    }
    cloid = entry->cloid;
    if (!entry->oids.empty())
    {
      oid = std::to_string(entry->oids.back());
    }
  }
  if (tracker.exists(replacement.id) || !tracker.onReplaced(oldId, replacement, oid, cloid))
  {
    return;
  }
  trackFills(tracker, replacement.id);
  // Read last: a cancel confirmed since then finds the order in the tracker.
  if (canceled(replacement.id))
  {
    tracker.onCanceled(replacement.id);
    complete(replacement.id);
  }
}

void HyperliquidOrderLedger::trackFills(OrderTracker& tracker, OrderId id) const
{
  // Held over the tracker's read and write: two reports of one order must not
  // both add the same difference.
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(id);
  const std::optional<OrderState> state = tracker.get(id);
  if (!entry || !state)
  {
    return;
  }
  const Quantity published = Quantity::fromRaw(entry->publishedQty);
  if (published <= state->filled)
  {
    return;
  }
  std::string oid = state->exchangeOrderId;
  if (oid.empty() && !entry->oids.empty())
  {
    oid = std::to_string(entry->oids.back());
  }
  if (oid.empty())
  {
    tracker.onFilled(id, published - state->filled);
    return;
  }
  OrderEvent ev;
  ev.status = published >= entry->order.quantity ? OrderEventStatus::FILLED
                                                 : OrderEventStatus::PARTIALLY_FILLED;
  ev.order = state->localOrder;
  ev.order.filledQuantity = published;
  tracker.onVenueEvent(ev, oid, id);
}

void HyperliquidOrderLedger::trackOid(OrderTracker& tracker, OrderId id, uint64_t oid) const
{
  tracker.onExchangeOrderId(id, std::to_string(oid));
  if (const auto state = tracker.get(id); state && state->isTerminal())
  {
    trackFills(tracker, id);
  }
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
  // A bound oid was answered above, so here the oid is either none or one no
  // remembered order owns.
  const std::optional<OrderId> owner =
      oid == 0 ? it->second : withoutOidLocked(it->second, oid).earliest;
  if (!owner)
  {
    return std::nullopt;
  }
  return _entries.at(*owner).order;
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
  return Increment{qty, price, cumulative, cumulative >= entry.order.quantity};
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
    forgetLocked(it);
    _completed.pop_front();
  }
}

void HyperliquidOrderLedger::forgetLocked(std::unordered_map<OrderId, Entry>::iterator entry)
{
  // After a modify the cloid names the replacement in this ledger, which
  // outlives this entry.
  if (const auto byCloid = _byCloid.find(entry->second.cloid);
      byCloid != _byCloid.end() && byCloid->second == entry->first)
  {
    _byCloid.erase(byCloid);
  }
  for (uint64_t oid : entry->second.oids)
  {
    _byOid.erase(oid);
  }
  if (entry->second.pendingReplacement)
  {
    _reserved.erase(entry->second.pendingReplacement->id);
  }
  _entries.erase(entry);
}

}  // namespace lrvx
