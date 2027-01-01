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

// The keys the ledger hands out itself start above what engine ids count up to.
constexpr OrderId kFirstOwnKey = OrderId{1} << 63;

}  // namespace

HyperliquidOrderLedger::HyperliquidOrderLedger(std::chrono::seconds retention, size_t maxFinished,
                                               std::chrono::milliseconds turnWait)
    : _retention(retention), _maxFinished(maxFinished), _turnWait(turnWait)
{
}

HyperliquidOrderLedger::Turn::Turn(Turn&& other) noexcept : _ledger(other._ledger), _key(other._key)
{
  other._ledger = nullptr;
}

HyperliquidOrderLedger::Turn& HyperliquidOrderLedger::Turn::operator=(Turn&& other) noexcept
{
  if (this != &other)
  {
    release();
    _ledger = other._ledger;
    _key = other._key;
    other._ledger = nullptr;
  }
  return *this;
}

HyperliquidOrderLedger::Turn::~Turn() { release(); }

void HyperliquidOrderLedger::Turn::release()
{
  if (_ledger)
  {
    _ledger->releaseTurn(_key);
    _ledger = nullptr;
  }
}

HyperliquidOrderLedger::Turn HyperliquidOrderLedger::turn(OrderId key)
{
  const std::thread::id me = std::this_thread::get_id();
  std::unique_lock lock(_mutex);
  if (const auto it = _turns.find(key); it != _turns.end() && it->second.thread == me)
  {
    ++it->second.holds;
    return Turn(this, key);
  }
  const bool free = _turnReleased.wait_for(lock, _turnWait,
                                           [&]
                                           {
                                             return !_turns.contains(key);
                                           });
  if (!free)
  {
    return Turn{};
  }
  _turns.emplace(key, TurnHolder{me, 1});
  return Turn(this, key);
}

void HyperliquidOrderLedger::releaseTurn(OrderId key)
{
  {
    std::lock_guard lock(_mutex);
    const auto it = _turns.find(key);
    if (it == _turns.end() || --it->second.holds > 0)
    {
      return;
    }
    _turns.erase(it);
  }
  _turnReleased.notify_all();
}

std::optional<OrderId> HyperliquidOrderLedger::registerOrder(std::string_view cloid,
                                                             const Order& order)
{
  std::lock_guard lock(_mutex);
  std::string text(cloid);
  if (_byCloid.contains(text) || _reserved.contains(order.id))
  {
    return std::nullopt;
  }
  OrderId key = keyOfLocked(order.id);
  if (const auto known = _entries.find(key); known != _entries.end())
  {
    if (!known->second.completed || known->second.terminal != OrderEventStatus::REJECTED)
    {
      return std::nullopt;
    }
    if (key == order.id)
    {
      std::erase(_completed, key);
      forgetLocked(known);
    }
    else
    {
      // The first order under the id is still known by it.
      key = newKeyLocked();
      _keys.insert_or_assign(order.id, key);
    }
  }
  Entry& entry = _entries[key];
  entry.order = HyperliquidLedgerOrder(order, key);
  entry.cloid = text;
  entry.tracked = true;
  _byCloid.emplace(std::move(text), key);
  return key;
}

std::optional<HyperliquidLedgerOrder> HyperliquidOrderLedger::findById(OrderId id) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(keyOfLocked(id));
  return entry ? std::optional{entry->order} : std::nullopt;
}

OrderId HyperliquidOrderLedger::idOf(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return entry ? entry->order.id : key;
}

std::string HyperliquidOrderLedger::cloidOf(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return entry ? entry->cloid : std::string{};
}

OrderId HyperliquidOrderLedger::keyOfLocked(OrderId id) const
{
  const auto it = _keys.find(id);
  return it == _keys.end() ? id : it->second;
}

OrderId HyperliquidOrderLedger::newKeyLocked()
{
  OrderId key = kFirstOwnKey + _lastKey++;
  while (_entries.contains(key) || _reserved.contains(key))
  {
    key = kFirstOwnKey + _lastKey++;
  }
  return key;
}

std::optional<OrderId> HyperliquidOrderLedger::keyOfReplacementLocked(const Entry& old,
                                                                      const Order& replacement)
{
  if (replacement.id == old.order.id)
  {
    return newKeyLocked();
  }
  if (_entries.contains(keyOfLocked(replacement.id)) || _reserved.contains(replacement.id))
  {
    return std::nullopt;
  }
  return replacement.id;
}

bool HyperliquidOrderLedger::reused(OrderId key, std::string_view cloid) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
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
  if (oid <= entry.oidBefore && !waiting)
  {
    // Of an order that was replaced and is forgotten.
    return false;
  }
  if (!waiting && entry.pendingReplacement)
  {
    const HyperliquidLedgerOrder replacement = *entry.pendingReplacement;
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
    if (oid <= entry->oidBefore || (!entry->oids.empty() && oid <= entry->oids.front()))
    {
      waiting = Waiting{};
    }
    else if (entry->oids.empty())
    {
      waiting.earliest = id;
      ++waiting.count;
    }
    else
    {
      break;
    }
    id = entry->predecessor;
  }
  return waiting;
}

bool HyperliquidOrderLedger::bindOwnOid(OrderId key, uint64_t oid)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(key);
  if (!entry)
  {
    return false;
  }
  const auto [bound, inserted] = _byOid.emplace(oid, key);
  if (inserted)
  {
    entry->oids.push_back(oid);
  }
  return bound->second == key;
}

std::optional<uint64_t> HyperliquidOrderLedger::oidOf(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  if (!entry || entry->oids.empty())
  {
    return std::nullopt;
  }
  return entry->oids.back();
}

std::optional<OrderId> HyperliquidOrderLedger::beginReplace(std::string_view cloid, OrderId old,
                                                            const Order& replacement)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end() || byCloid->second != old)
  {
    return std::nullopt;
  }
  Entry& entry = _entries.at(byCloid->second);
  if (entry.completed || entry.pendingReplacement)
  {
    return std::nullopt;
  }
  const std::optional<OrderId> key = keyOfReplacementLocked(entry, replacement);
  if (!key)
  {
    return std::nullopt;
  }
  entry.pendingReplacement.emplace(replacement, *key);
  entry.replaceLeftOpen = false;
  _reserved.insert(*key);
  return key;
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
  if (!entry.pendingReplacement || entry.pendingReplacement->key != replacement)
  {
    return false;
  }
  const HyperliquidLedgerOrder pending = *entry.pendingReplacement;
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
  if (!entry.pendingReplacement || entry.pendingReplacement->key != replacement)
  {
    return false;
  }
  abortLocked(entry);
  return true;
}

void HyperliquidOrderLedger::abortLocked(Entry& entry)
{
  _reserved.erase(entry.pendingReplacement->key);
  entry.pendingReplacement.reset();
  entry.replaceAborted = true;
}

void HyperliquidOrderLedger::leaveReplaceOpen(OrderId key, OrderId replacement)
{
  std::lock_guard lock(_mutex);
  if (Entry* entry = entryLocked(key);
      entry && entry->pendingReplacement && entry->pendingReplacement->key == replacement)
  {
    entry->replaceLeftOpen = true;
  }
}

std::optional<HyperliquidOrderLedger::Replace> HyperliquidOrderLedger::takeFailedReplace(
    OrderId key)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(key);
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
  if (byCloid == _byCloid.end())
  {
    return false;
  }
  const Entry& old = _entries.at(byCloid->second);
  const std::optional<OrderId> key =
      old.pendingReplacement ? std::nullopt : keyOfReplacementLocked(old, replacement);
  if (!key)
  {
    return false;
  }
  replaceLocked(byCloid, HyperliquidLedgerOrder(replacement, *key), now);
  return true;
}

void HyperliquidOrderLedger::replaceLocked(
    std::unordered_map<std::string, OrderId>::iterator byCloid,
    const HyperliquidLedgerOrder& replacement, Clock::time_point now)
{
  const OrderId oldKey = byCloid->second;
  Entry& old = _entries.at(oldKey);
  if (old.pendingReplacement)
  {
    _reserved.erase(old.pendingReplacement->key);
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
    _replaceDue.insert_or_assign(oldKey, std::move(due));
  }
  Entry& entry = _entries[replacement.key];
  entry.order = replacement;
  entry.cloid = byCloid->first;
  entry.predecessor = oldKey;
  entry.oidBefore = old.oids.empty() ? old.oidBefore : old.oids.back();
  if (replacement.key != replacement.id)
  {
    _keys.insert_or_assign(replacement.id, replacement.key);
  }
  // The venue takes no modify of a canceled order, so the cancel came after.
  entry.canceled = std::exchange(old.canceled, false);
  // The replace is reported on the old order; nobody publishes the
  // replacement's SUBMITTED.
  entry.claimed |= bitOf(OrderEventStatus::SUBMITTED);
  byCloid->second = replacement.key;
  // May evict the old entry at once (a bound of zero finished orders).
  completeLocked(oldKey, now);
}

bool HyperliquidOrderLedger::knows(OrderId key) const
{
  std::lock_guard lock(_mutex);
  return _entries.contains(key) || _reserved.contains(key);
}

bool HyperliquidOrderLedger::replacePending(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return _reserved.contains(key) || (entry && entry->pendingReplacement);
}

std::optional<OrderId> HyperliquidOrderLedger::cancelConfirmed(OrderId key, std::string_view cloid)
{
  std::lock_guard lock(_mutex);
  const auto byCloid = _byCloid.find(std::string(cloid));
  if (byCloid == _byCloid.end())
  {
    return key;
  }
  Entry& entry = _entries.at(byCloid->second);
  entry.canceled = true;
  if (entry.pendingReplacement)
  {
    return std::nullopt;
  }
  return byCloid->second;
}

bool HyperliquidOrderLedger::canceled(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return entry && entry->canceled && !entry->pendingReplacement;
}

bool HyperliquidOrderLedger::replaced(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return entry && entry->replaced;
}

bool HyperliquidOrderLedger::isIdPassedOn(const HyperliquidLedgerOrder& order) const
{
  std::lock_guard lock(_mutex);
  return keyOfLocked(order.id) != order.key;
}

std::optional<HyperliquidOrderLedger::Replace> HyperliquidOrderLedger::takeReplace(OrderId oldKey)
{
  std::lock_guard lock(_mutex);
  const auto it = _replaceDue.find(oldKey);
  if (it == _replaceDue.end())
  {
    return std::nullopt;
  }
  Replace due = std::move(it->second);
  _replaceDue.erase(it);
  return due;
}

std::optional<OrderId> HyperliquidOrderLedger::trackedIdLocked(OrderId key) const
{
  const Entry* entry = entryLocked(key);
  const OrderId id = entry ? entry->order.id : key;
  if (keyOfLocked(id) != key || (key != id && !entry->tracked))
  {
    return std::nullopt;
  }
  return id;
}

void HyperliquidOrderLedger::trackReplacement(OrderTracker& tracker, OrderId oldId,
                                              OrderId replacement)
{
  // Held throughout: a cancel confirmed or a fill reported meanwhile finds the
  // replacement in the tracker, or is brought along here.
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(replacement);
  if (!entry)
  {
    return;
  }
  const OrderId id = entry->order.id;
  if (keyOfLocked(id) != replacement || (replacement == id ? tracker.exists(id) : entry->tracked))
  {
    return;
  }
  const std::string oid = entry->oids.empty() ? std::string{} : std::to_string(entry->oids.back());
  if (!tracker.onReplaced(oldId, entry->order, oid, entry->cloid))
  {
    return;
  }
  entry->tracked = true;
  trackFillsLocked(tracker, replacement);
  if (entry->canceled && !entry->pendingReplacement)
  {
    tracker.onCanceled(id);
    completeLocked(replacement, Clock::now());
  }
}

void HyperliquidOrderLedger::trackFills(OrderTracker& tracker, OrderId key) const
{
  // Held over the tracker's read and write: two reports of one order must not
  // both add the same difference.
  std::lock_guard lock(_mutex);
  trackFillsLocked(tracker, key);
}

void HyperliquidOrderLedger::trackFillsLocked(OrderTracker& tracker, OrderId key) const
{
  const Entry* entry = entryLocked(key);
  const std::optional<OrderId> id = trackedIdLocked(key);
  const std::optional<OrderState> state = id ? tracker.get(*id) : std::nullopt;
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
    tracker.onFilled(*id, published - state->filled);
    return;
  }
  OrderEvent ev;
  ev.status = published >= entry->order.quantity ? OrderEventStatus::FILLED
                                                 : OrderEventStatus::PARTIALLY_FILLED;
  ev.order = state->localOrder;
  ev.order.filledQuantity = published;
  tracker.onVenueEvent(ev, oid, *id);
}

void HyperliquidOrderLedger::trackOid(OrderTracker& tracker, OrderId key, uint64_t oid) const
{
  std::lock_guard lock(_mutex);
  const std::optional<OrderId> id = trackedIdLocked(key);
  if (!id)
  {
    return;
  }
  tracker.onExchangeOrderId(*id, std::to_string(oid));
  if (const auto state = tracker.get(*id); state && state->isTerminal())
  {
    trackFillsLocked(tracker, key);
  }
}

void HyperliquidOrderLedger::trackCanceled(OrderTracker& tracker, OrderId key)
{
  std::lock_guard lock(_mutex);
  if (const std::optional<OrderId> id = trackedIdLocked(key))
  {
    tracker.onCanceled(*id);
  }
  // For trackReplacement, which has the order still to come.
  else if (Entry* entry = entryLocked(key); entry && !entry->tracked)
  {
    entry->canceled = true;
  }
}

void HyperliquidOrderLedger::trackRejected(OrderTracker& tracker, OrderId key,
                                           std::string_view reason) const
{
  std::lock_guard lock(_mutex);
  if (const std::optional<OrderId> id = trackedIdLocked(key))
  {
    tracker.onRejected(*id, reason);
  }
}

std::optional<HyperliquidLedgerOrder> HyperliquidOrderLedger::findByCloid(
    std::string_view cloid) const
{
  std::lock_guard lock(_mutex);
  const auto it = _byCloid.find(std::string(cloid));
  if (it == _byCloid.end())
  {
    return std::nullopt;
  }
  return _entries.at(it->second).order;
}

std::optional<HyperliquidLedgerOrder> HyperliquidOrderLedger::findByOid(uint64_t oid) const
{
  std::lock_guard lock(_mutex);
  const auto it = _byOid.find(oid);
  if (it == _byOid.end())
  {
    return std::nullopt;
  }
  return _entries.at(it->second).order;
}

std::optional<HyperliquidLedgerOrder> HyperliquidOrderLedger::find(std::string_view cloid,
                                                                   uint64_t oid) const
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
    OrderId key, Quantity totalSz, Price avgPx)
{
  if (totalSz.raw() <= 0 || avgPx.raw() <= 0)
  {
    return std::nullopt;
  }
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(key);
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

std::optional<HyperliquidOrderLedger::Increment> HyperliquidOrderLedger::onStreamFill(OrderId key,
                                                                                      uint64_t tid,
                                                                                      Quantity sz,
                                                                                      Price px)
{
  if (sz.raw() <= 0 || px.raw() <= 0)
  {
    return std::nullopt;
  }
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(key);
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

bool HyperliquidOrderLedger::claimStatus(OrderId key, OrderEventStatus status)
{
  std::lock_guard lock(_mutex);
  Entry* entry = entryLocked(key);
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

std::optional<OrderEventStatus> HyperliquidOrderLedger::terminalStatus(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return entry ? entry->terminal : std::nullopt;
}

Quantity HyperliquidOrderLedger::published(OrderId key) const
{
  std::lock_guard lock(_mutex);
  const Entry* entry = entryLocked(key);
  return entry ? Quantity::fromRaw(entry->publishedQty) : Quantity{};
}

void HyperliquidOrderLedger::complete(OrderId key, Clock::time_point now)
{
  std::lock_guard lock(_mutex);
  completeLocked(key, now);
}

void HyperliquidOrderLedger::completeLocked(OrderId key, Clock::time_point now)
{
  if (Entry* entry = entryLocked(key); entry && !entry->completed)
  {
    entry->completed = true;
    entry->completedAt = now;
    _completed.push_back(key);
  }
  evictLocked(now);
}

size_t HyperliquidOrderLedger::size() const
{
  std::lock_guard lock(_mutex);
  return _entries.size();
}

HyperliquidOrderLedger::Entry* HyperliquidOrderLedger::entryLocked(OrderId key)
{
  const auto it = _entries.find(key);
  return it == _entries.end() ? nullptr : &it->second;
}

const HyperliquidOrderLedger::Entry* HyperliquidOrderLedger::entryLocked(OrderId key) const
{
  const auto it = _entries.find(key);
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
    _reserved.erase(entry->second.pendingReplacement->key);
  }
  if (const auto named = _keys.find(entry->second.order.id);
      named != _keys.end() && named->second == entry->first)
  {
    _keys.erase(named);
  }
  _entries.erase(entry);
}

}  // namespace lrvx
