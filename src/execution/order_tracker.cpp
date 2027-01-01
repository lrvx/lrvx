#include "lrvx/execution/order_tracker.h"
#include "lrvx/log/log.h"
#include "lrvx/util/performance/profile.h"

#include <algorithm>
#include <utility>

namespace lrvx
{

namespace
{

OrderEventStatus openStatus(Quantity filled)
{
  return filled.isZero() ? OrderEventStatus::SUBMITTED : OrderEventStatus::PARTIALLY_FILLED;
}

bool isEnd(OrderEventStatus status)
{
  return status == OrderEventStatus::FILLED || status == OrderEventStatus::CANCELED ||
         status == OrderEventStatus::REJECTED || status == OrderEventStatus::EXPIRED;
}

// All that the order has filled once the venue has said `ev`.
Quantity filledAfter(const OrderState& state, const OrderEvent& ev)
{
  if (!ev.order.filledQuantity.isZero())
  {
    return std::max(state.filled, ev.order.filledQuantity);
  }
  switch (ev.status)
  {
    case OrderEventStatus::PARTIALLY_FILLED:
      return state.filled + ev.fillQty;
    case OrderEventStatus::FILLED:
      return std::max(state.filled + ev.fillQty, state.localOrder.quantity);
    default:
      return state.filled;
  }
}

}  // namespace

OrderTracker::OrderTracker(size_t capacity) : _capacity(capacity)
{
  // Sized once so the bound is also a memory bound: the map never rehashes
  // past the configured capacity on the order path. The exchange-id index
  // carries at most one entry per tracked order, so it shares the bound.
  _orders.reserve(capacity);
  _byExchangeOrderId.reserve(capacity);
}

void OrderTracker::indexExchangeIdLocked(const std::string& exchangeOrderId, OrderId id)
{
  if (exchangeOrderId.empty())
  {
    // Pre-ack and paper submits carry no exchange id. Indexing them would
    // collide every id-less order into one "" key.
    return;
  }
  // When a venue reuses an id (or a replace keeps it), the newest holder
  // owns the mapping.
  _byExchangeOrderId.insert_or_assign(exchangeOrderId, id);
}

void OrderTracker::unindexExchangeIdLocked(const OrderState& state, OrderId id)
{
  if (state.exchangeOrderId.empty())
  {
    return;
  }
  auto it = _byExchangeOrderId.find(state.exchangeOrderId);
  // Erase only our own mapping: a reused exchange id may already point at a
  // newer order, and pruning the old holder must not take that entry out.
  if (it != _byExchangeOrderId.end() && it->second == id)
  {
    _byExchangeOrderId.erase(it);
  }
}

bool OrderTracker::makeRoomLocked()
{
  if (_orders.size() < _capacity)
  {
    return true;
  }

  // Full: recycle the history. The scan is O(capacity) but only runs on an
  // insert that would otherwise breach the bound, and it reclaims every
  // terminal entry at once, so it is amortised over the whole batch.
  pruneTerminalLocked();
  return _orders.size() < _capacity;
}

void OrderTracker::pruneTerminalLocked()
{
  for (auto it = _orders.begin(); it != _orders.end();)
  {
    if (it->second.isTerminal() && it->second.replacesPending == 0)
    {
      unindexExchangeIdLocked(it->second, it->first);
      it = _orders.erase(it);
    }
    else
    {
      ++it;
    }
  }
}

// Each of these lets go of the mutex before it logs: a logger may ask the
// tracker about the order, or wait for a thread that does.

bool OrderTracker::onSubmitted(const Order& order, std::string_view exchangeOrderId, std::string_view clientOrderId)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onSubmitted");

  std::unique_lock<std::mutex> lock(_mutex);

  if (!_orders.contains(order.id) && !makeRoomLocked())
  {
    lock.unlock();
    LRVX_LOG_ERROR("[OrderTracker] Refusing orderId=" << order.id << ": tracker full at "
                                                      << _capacity << " live orders.");
    return false;
  }

  const auto it = _orders.find(order.id);
  if ((it != _orders.end() && it->second.status != OrderEventStatus::REJECTED) ||
      isAwaitedLocked(order.id))
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] Duplicate orderId=" << order.id << ", ignoring insert.");
    return false;
  }
  if (it != _orders.end())
  {
    rememberFormerLocked(it->second.exchangeOrderId, order.id);
    unindexExchangeIdLocked(it->second, order.id);
  }

  auto& state = _orders[order.id];
  state = {};
  state.generation = ++_lastGeneration;
  state.localOrder = order;
  state.exchangeOrderId = std::string(exchangeOrderId);
  state.clientOrderId = std::string(clientOrderId);
  state.status = OrderEventStatus::SUBMITTED;
  state.createdAt = now();
  state.lastUpdate = state.createdAt;
  indexExchangeIdLocked(state.exchangeOrderId, order.id);
  return true;
}

bool OrderTracker::onFilled(OrderId id, Quantity fill)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onFilled");

  std::unique_lock<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onFilled for unknown orderId=" << id);
    return false;
  }

  auto& state = it->second;
  if (state.isTerminal())
  {
    const auto status = static_cast<int>(state.status);
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onFilled for terminal order " << id << " (status=" << status << ")");
    return false;
  }

  state.filled += fill;
  state.lastUpdate = now();

  if (state.filled.raw() >= state.localOrder.quantity.raw())
  {
    state.status = OrderEventStatus::FILLED;
  }
  else
  {
    state.status = OrderEventStatus::PARTIALLY_FILLED;
  }
  return true;
}

bool OrderTracker::onPendingCancel(OrderId id)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onPendingCancel");

  std::unique_lock<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onPendingCancel for unknown orderId=" << id);
    return false;
  }

  auto& state = it->second;
  if (state.isTerminal())
  {
    return false;
  }

  state.status = OrderEventStatus::PENDING_CANCEL;
  state.lastUpdate = now();
  return true;
}

bool OrderTracker::onCanceled(OrderId id)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onCanceled");

  std::unique_lock<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onCanceled for unknown orderId=" << id);
    return false;
  }

  auto& state = it->second;
  if (state.isTerminal())
  {
    return false;
  }

  state.status = OrderEventStatus::CANCELED;
  state.lastUpdate = now();
  return true;
}

CancelRequest OrderTracker::onCancelRequested(OrderId id)
{
  using Action = CancelRequest::Action;
  std::lock_guard<std::mutex> lock(_mutex);

  CancelRequest request;
  request.order.localOrder.id = id;
  // The id of a rejected order can be the one that a replace is to give.
  for (auto& [clientOrderId, pending] : _pendingReplaces)
  {
    if (!pending.isDone && pending.newOrder.id == id && pending.order.id != id)
    {
      pending.isCancelRequested = true;
      request.action = Action::Wait;
      request.order.localOrder = pending.newOrder;
      return request;
    }
  }
  const auto it = _orders.find(id);
  if (it == _orders.end())
  {
    return request;
  }
  auto& state = it->second;
  request.order = state;
  if (state.status == OrderEventStatus::REPLACED)
  {
    return request;
  }
  state.isCancelRequested = true;
  // The order is not at the venue any more: there may be another one to cancel.
  state.isCancelRefused = state.heldEnd.has_value();
  request.action = state.isCancelRefused ? Action::Wait : Action::Send;
  return request;
}

bool OrderTracker::onCanceled(OrderId id, uint64_t generation)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onCanceled");

  std::lock_guard<std::mutex> lock(_mutex);

  Entry* const state = findLocked(id, generation);
  if (!state)
  {
    return false;
  }
  // The venue can have put another order in its place all the same.
  state->isCancelRequested = state->replacesPending > 0;
  if (state->isTerminal())
  {
    return false;
  }
  state->status = OrderEventStatus::CANCELED;
  state->lastUpdate = now();
  return true;
}

bool OrderTracker::onCancelRefused(OrderId id, uint64_t generation)
{
  std::lock_guard<std::mutex> lock(_mutex);

  if (!_orders.contains(id))
  {
    return true;
  }
  Entry* const state = findLocked(id, generation);
  if (!state || state->status == OrderEventStatus::REPLACED)
  {
    return false;
  }
  if (state->replacesPending > 0)
  {
    state->isCancelRefused = true;
    return false;
  }
  state->isCancelRequested = false;
  return true;
}

bool OrderTracker::onExpired(OrderId id)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onExpired");

  std::unique_lock<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onExpired for unknown orderId=" << id);
    return false;
  }

  auto& state = it->second;
  if (state.isTerminal())
  {
    return false;
  }

  state.status = OrderEventStatus::EXPIRED;
  state.lastUpdate = now();
  return true;
}

bool OrderTracker::onRejected(OrderId id, std::string_view reason, TimePoint enteredBy)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onRejected");

  std::unique_lock<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onRejected for unknown orderId=" << id);
    return false;
  }

  auto& state = it->second;
  if (state.createdAt > enteredBy)
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] Late rejection of an earlier order under orderId="
                  << id << ", ignoring it: " << reason);
    return false;
  }
  if (state.isTerminal())
  {
    return false;
  }

  state.status = OrderEventStatus::REJECTED;
  state.lastUpdate = now();

  lock.unlock();
  LRVX_LOG_ERROR("[OrderTracker] Order " << id << " rejected: " << reason);
  return true;
}

bool OrderTracker::onReplaced(OrderId oldId, const Order& newOrder, std::string_view newExchangeId, std::string_view newClientOrderId)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onReplaced");

  std::unique_lock<std::mutex> lock(_mutex);
  const Replaced result = replaceLocked(oldId, newOrder, newExchangeId, newClientOrderId, false);
  lock.unlock();
  logReplace(result, oldId, newOrder.id);
  return result == Replaced::Done;
}

std::optional<Amendment> OrderTracker::onAmended(OrderId oldId, const Order& newOrder,
                                                 std::string_view exchangeId,
                                                 std::string_view clientOrderId)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onAmended");

  std::unique_lock<std::mutex> lock(_mutex);

  const auto id = findAmendedLocked(oldId, exchangeId);
  if (!id)
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] Amend of replaced orderId=" << oldId << ", ignoring it.");
    return std::nullopt;
  }
  Amendment amendment{newOrder, newOrder};
  amendment.order.id = *id;
  if (newOrder.id == oldId)
  {
    amendment.newOrder.id = *id;
  }
  bool isTaken = false;
  if (const auto it = _orders.find(*id); it != _orders.end())
  {
    const Entry& state = it->second;
    if (newOrder.triggerPrice.isZero())
    {
      amendment.newOrder.triggerPrice = state.localOrder.triggerPrice;
    }
    amendment.order = state.localOrder;
    amendment.order.filledQuantity = state.filled;
    amendment.newOrder.filledQuantity = state.filled;
    amendment.isOver = state.isEndedByVenue || state.status == OrderEventStatus::CANCELED ||
                       state.status == OrderEventStatus::EXPIRED;
    if (amendment.isOver)
    {
      return amendment;
    }
    const auto holder = _orders.find(amendment.newOrder.id);
    isTaken = amendment.newOrder.id != *id && holder != _orders.end() &&
              holder->second.status != OrderEventStatus::REJECTED;
    if (isTaken)
    {
      amendment.newOrder.id = *id;
    }
  }
  const Replaced result =
      replaceLocked(*id, amendment.newOrder, exchangeId, clientOrderId, true);
  lock.unlock();
  logReplace(isTaken ? Replaced::Taken : result, *id, newOrder.id);
  if (result != Replaced::Done)
  {
    return std::nullopt;
  }
  return amendment;
}

bool OrderTracker::onTriggerAsked(OrderId id, Price trigger)
{
  std::scoped_lock lock(_mutex);
  const auto it = findCurrentLocked(id);
  if (it == _orders.end())
  {
    return true;
  }
  Entry& state = it->second;
  const bool isOther = trigger != state.localOrder.triggerPrice;
  if (state.hasTriggered || !state.filled.isZero())
  {
    return isOther && trigger != state.askedTrigger;
  }
  if (isOther || !state.askedTrigger.isZero())
  {
    state.askedTrigger = trigger;
  }
  return !state.askedTrigger.isZero();
}

void OrderTracker::logReplace(Replaced result, OrderId oldId, OrderId newId) const
{
  switch (result)
  {
    case Replaced::Done:
      return;
    case Replaced::Full:
      LRVX_LOG_ERROR("[OrderTracker] Refusing replace into orderId="
                     << newId << " of orderId=" << oldId << ": tracker full at " << _capacity
                     << " live orders.");
      return;
    case Replaced::Taken:
      LRVX_LOG_WARN("[OrderTracker] Duplicate orderId=" << newId << " on replace of orderId="
                                                        << oldId << ".");
      return;
  }
}

OrderTracker::Replaced OrderTracker::replaceLocked(OrderId oldId, const Order& newOrder,
                                                   std::string_view exchangeOrderId,
                                                   std::string_view clientOrderId, bool inPlace)
{
  std::string exchangeId(exchangeOrderId);
  // What is known of the order at the venue that the new entry stands for.
  std::optional<Entry> known;

  const bool keepsId = newOrder.id == oldId;
  const auto holder = _orders.find(newOrder.id);
  const bool isTaken =
      !keepsId && holder != _orders.end() && holder->second.status != OrderEventStatus::REJECTED;

  if (const auto oldIt = _orders.find(oldId); oldIt != _orders.end())
  {
    auto& old = oldIt->second;
    if (inPlace && exchangeId.empty())
    {
      exchangeId = old.exchangeOrderId;
    }
    // An order without an exchange id can have got the one of its replacement
    // from the stream: they have the same client id.
    if (inPlace || (keepsId && !exchangeId.empty() && old.exchangeOrderId == exchangeId))
    {
      known = old;
    }
    // The venue took a cancel of the order and put another in its place.
    const bool isOnlyCancelTaken =
        old.isCancelRequested && old.status == OrderEventStatus::CANCELED;
    if (!keepsId && (!old.isTerminal() || old.heldEnd || isOnlyCancelTaken))
    {
      old.status = OrderEventStatus::REPLACED;
      old.lastUpdate = now();
    }
    if (!inPlace)
    {
      old.replacesPending = 0;
      old.heldEnd.reset();
    }
  }

  // Order matters: the superseded entry is terminal by now, so on a full
  // tracker an amend chain recycles its own history instead of being refused.
  if (!_orders.contains(newOrder.id) && !makeRoomLocked())
  {
    return Replaced::Full;
  }
  if (isTaken)
  {
    return Replaced::Taken;
  }

  auto [newIt, inserted] = _orders.try_emplace(newOrder.id);
  auto& state = newIt->second;
  if (!inserted)
  {
    if (state.exchangeOrderId != exchangeId)
    {
      rememberFormerLocked(state.exchangeOrderId, newOrder.id);
    }
    unindexExchangeIdLocked(state, newOrder.id);
  }

  const TimePoint createdAt = state.createdAt;
  if (!inPlace || !keepsId)
  {
    state = {};
    state.generation = ++_lastGeneration;
  }
  state.localOrder = newOrder;
  state.exchangeOrderId = std::move(exchangeId);
  state.clientOrderId = std::string(clientOrderId);
  state.filled = known ? known->filled : Quantity{};
  // The venue can answer after the end of the order.
  state.isEndedByVenue = known && known->isEndedByVenue;
  if (known)
  {
    state.askedTrigger = known->askedTrigger;
    state.isWaitingForTrigger = known->isWaitingForTrigger;
    state.hasTriggered = known->hasTriggered;
  }
  // Full by the count is not over: an amend can have made the order bigger.
  state.status = state.isEndedByVenue ? known->status : openStatus(state.filled);
  state.lastUpdate = now();
  state.createdAt = inserted || !keepsId ? state.lastUpdate : createdAt;
  indexExchangeIdLocked(state.exchangeOrderId, newOrder.id);
  if (const auto oldIt = _orders.find(oldId); inPlace && !keepsId && oldIt != _orders.end())
  {
    oldIt->second.amendedTo.emplace(newOrder.id, state.generation);
  }
  return Replaced::Done;
}

OrderTracker::Entries::iterator OrderTracker::findCurrentLocked(OrderId id)
{
  auto it = _orders.find(id);
  while (it != _orders.end() && it->second.amendedTo)
  {
    const auto [nextId, generation] = *it->second.amendedTo;
    const auto next = _orders.find(nextId);
    if (next == _orders.end() || next->second.generation != generation)
    {
      break;
    }
    it = next;
  }
  return it;
}

std::optional<OrderId> OrderTracker::findAmendedLocked(OrderId id,
                                                       std::string_view exchangeOrderId)
{
  const auto entry = _orders.find(id);
  if (exchangeOrderId.empty() && entry != _orders.end())
  {
    exchangeOrderId = entry->second.exchangeOrderId;
  }
  const auto holder = _byExchangeOrderId.find(exchangeOrderId);
  if (holder != _byExchangeOrderId.end() &&
      _orders.at(holder->second).status != OrderEventStatus::REPLACED)
  {
    return holder->second;
  }
  const auto current = findCurrentLocked(id);
  if (current == _orders.end())
  {
    return id;
  }
  if (current->second.status == OrderEventStatus::REPLACED)
  {
    return std::nullopt;
  }
  return current->first;
}

OrderTracker::Entry* OrderTracker::findLocked(OrderId id, uint64_t generation)
{
  const auto it = _orders.find(id);
  return it != _orders.end() && it->second.generation == generation ? &it->second : nullptr;
}

bool OrderTracker::isAwaitedLocked(OrderId id) const
{
  return std::ranges::any_of(_pendingReplaces,
                             [id](const auto& entry)
                             {
                               const PendingReplace& pending = entry.second;
                               return !pending.isDone && pending.newOrder.id == id &&
                                      pending.order.id != id;
                             });
}

void OrderTracker::rememberFormerLocked(const std::string& exchangeOrderId, OrderId id)
{
  if (exchangeOrderId.empty() || !_formerIds.insert_or_assign(exchangeOrderId, id).second)
  {
    return;
  }
  _formerIdsByAge.push_back(exchangeOrderId);
  if (_formerIdsByAge.size() > _capacity)
  {
    _formerIds.erase(_formerIdsByAge.front());
    _formerIdsByAge.pop_front();
  }
}

bool OrderTracker::onPendingReplace(OrderId oldId, const Order& newOrder,
                                    std::string_view clientOrderId)
{
  std::lock_guard<std::mutex> lock(_mutex);

  const auto old = _orders.find(oldId);
  const auto holder = _orders.find(newOrder.id);
  const bool isTaken =
      newOrder.id != oldId &&
      ((holder != _orders.end() && holder->second.status != OrderEventStatus::REJECTED) ||
       isAwaitedLocked(newOrder.id));
  if (old == _orders.end() || isTaken)
  {
    return false;
  }
  const auto [it, inserted] = _pendingReplaces.try_emplace(std::string(clientOrderId));
  if (!inserted)
  {
    return false;
  }
  it->second.order = old->second.localOrder;
  it->second.generation = old->second.generation;
  it->second.newOrder = newOrder;
  ++old->second.replacesPending;
  return true;
}

OrderTracker::Replaced OrderTracker::finishReplaceLocked(PendingReplace& pending,
                                                         std::string_view clientOrderId,
                                                         std::string_view exchangeOrderId)
{
  const OrderId oldId = pending.order.id;
  bool isCancelRequested = pending.isCancelRequested;
  if (Entry* const old = findLocked(oldId, pending.generation))
  {
    pending.order = old->localOrder;
    pending.order.filledQuantity = old->filled;
    isCancelRequested = isCancelRequested || old->isCancelRequested;
  }
  pending.isDone = true;
  if (isCancelRequested)
  {
    pending.toCancel = pending.newOrder.id;
  }
  const Replaced result =
      replaceLocked(oldId, pending.newOrder, exchangeOrderId, clientOrderId, false);
  pending.newGeneration = result == Replaced::Done ? _lastGeneration : 0;
  return result;
}

std::optional<ReplaceAnswer> OrderTracker::onReplaceAccepted(std::string_view clientOrderId,
                                                             std::string_view exchangeOrderId)
{
  std::unique_lock<std::mutex> lock(_mutex);

  auto node = _pendingReplaces.extract(std::string(clientOrderId));
  if (!node)
  {
    return std::nullopt;
  }
  PendingReplace& pending = node.mapped();
  ReplaceAnswer answer;
  answer.isNews = !pending.isDone;
  Replaced result = Replaced::Done;
  if (answer.isNews)
  {
    result = finishReplaceLocked(pending, clientOrderId, exchangeOrderId);
  }
  // The reports were of another order that was given the same client id, by an
  // earlier run for one. The answer is about this one.
  else if (const Entry* const reported = findLocked(pending.newOrder.id, pending.newGeneration);
           reported && !exchangeOrderId.empty() && reported->exchangeOrderId != exchangeOrderId)
  {
    if (reported->isCancelRequested)
    {
      pending.toCancel = pending.newOrder.id;
    }
    result = replaceLocked(pending.newOrder.id, pending.newOrder, exchangeOrderId, clientOrderId,
                           false);
  }
  answer.order = pending.order;
  answer.newOrder = pending.newOrder;
  answer.toCancel = pending.toCancel;
  lock.unlock();
  logReplace(result, answer.order.id, answer.newOrder.id);
  return answer;
}

std::optional<ReplaceAnswer> OrderTracker::onReplaceRefused(std::string_view clientOrderId)
{
  std::lock_guard<std::mutex> lock(_mutex);

  auto node = _pendingReplaces.extract(std::string(clientOrderId));
  if (!node)
  {
    return std::nullopt;
  }
  const PendingReplace& pending = node.mapped();
  ReplaceAnswer answer;
  answer.isNews = !pending.isDone;
  answer.order = pending.order;
  answer.newOrder = pending.newOrder;
  answer.toCancel = pending.toCancel;
  if (pending.isDone)
  {
    return answer;
  }
  answer.isCancelRefused = pending.isCancelRequested;
  // The order that stays: another request can have put a new one under the id.
  if (const auto it = _orders.find(pending.order.id); it != _orders.end())
  {
    answer.order = it->second.localOrder;
    answer.order.filledQuantity = it->second.filled;
  }
  Entry* const old = findLocked(pending.order.id, pending.generation);
  if (!old || old->replacesPending == 0 || --old->replacesPending > 0)
  {
    return answer;
  }
  if (old->heldEnd)
  {
    old->status = old->heldEnd->status;
    old->isEndedByVenue = true;
    old->lastUpdate = now();
    answer.heldEnd = std::move(old->heldEnd);
    old->heldEnd.reset();
  }
  else if (old->isCancelRequested && old->isCancelRefused)
  {
    answer.toCancel = pending.order.id;
  }
  if (old->isCancelRefused)
  {
    old->isCancelRequested = false;
    old->isCancelRefused = false;
  }
  return answer;
}

bool OrderTracker::isReplacePending(std::string_view clientOrderId) const
{
  std::lock_guard<std::mutex> lock(_mutex);
  const auto it = _pendingReplaces.find(clientOrderId);
  return it != _pendingReplaces.end() && !it->second.isDone;
}

bool OrderTracker::hearsTheVenue() const
{
  std::lock_guard<std::mutex> lock(_mutex);
  return _hearsTheVenue;
}

VenueReport OrderTracker::onVenueEvent(const OrderEvent& ev, std::string_view exchangeOrderId,
                                       std::optional<OrderId> clientId,
                                       std::string_view clientOrderId)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onVenueEvent");

  using Action = VenueReport::Action;
  VenueReport report;
  if (exchangeOrderId.empty())
  {
    return report;
  }

  std::unique_lock<std::mutex> lock(_mutex);
  _hearsTheVenue = true;

  Entry* state = nullptr;
  Replaced result = Replaced::Done;
  // The venue's id goes first: a Bybit amend keeps the client id of the order it
  // replaced, and the tracker has the order under the new id by then.
  if (const auto holder = _byExchangeOrderId.find(exchangeOrderId);
      holder != _byExchangeOrderId.end())
  {
    report.id = holder->second;
    state = &_orders.at(holder->second);
  }
  else if (const auto former = _formerIds.find(exchangeOrderId); former != _formerIds.end())
  {
    report.id = former->second;
    report.isOfEarlierOrder = true;
    report.action = Action::PublishFillOnly;
  }
  else if (const auto pending = _pendingReplaces.find(clientOrderId);
           pending != _pendingReplaces.end() && !pending->second.isDone)
  {
    result = finishReplaceLocked(pending->second, clientOrderId, exchangeOrderId);
    report.id = pending->second.newOrder.id;
    report.replaced.emplace(pending->second.order, pending->second.newOrder);
    state = result == Replaced::Done ? &_orders.at(*report.id) : nullptr;
  }
  else if (const auto it = clientId ? findCurrentLocked(*clientId) : _orders.end();
           it != _orders.end() && it->second.status != OrderEventStatus::REJECTED)
  {
    auto& entry = it->second;
    if (!clientOrderId.empty() && !entry.clientOrderId.empty() &&
        entry.clientOrderId != clientOrderId)
    {
      report.id = it->first;
      report.isOfEarlierOrder = true;
      report.action = Action::PublishFillOnly;
    }
    // A closed order can be without its exchange id too: the cancel named it by
    // its client id.
    else if (entry.exchangeOrderId.empty())
    {
      report.id = it->first;
      state = &entry;
      state->exchangeOrderId = std::string(exchangeOrderId);
      state->lastUpdate = now();
      indexExchangeIdLocked(state->exchangeOrderId, it->first);
    }
  }

  const bool isRejected = state && noteVenueEventLocked(*state, ev, report);
  const std::optional<OrderId> id = report.id;
  const OrderId oldId = report.replaced ? report.replaced->first.id : OrderId{};
  lock.unlock();
  if (result != Replaced::Done)
  {
    logReplace(result, oldId, *id);
  }
  if (isRejected)
  {
    LRVX_LOG_ERROR("[OrderTracker] Order " << *id << " rejected: " << ev.rejectReason);
  }
  return report;
}

bool OrderTracker::noteVenueEventLocked(Entry& state, const OrderEvent& ev, VenueReport& report)
{
  if (ev.status == OrderEventStatus::PENDING_TRIGGER)
  {
    state.isWaitingForTrigger = true;
  }
  // The report of the trigger itself can be left out.
  else if (ev.status == OrderEventStatus::TRIGGERED ||
           (ev.status == OrderEventStatus::SUBMITTED && state.isWaitingForTrigger))
  {
    state.hasTriggered = true;
  }
  const bool ends = isEnd(ev.status);
  if (state.status == OrderEventStatus::REPLACED)
  {
    report.action = VenueReport::Action::PublishFillOnly;
  }
  if (!ends && ev.status != OrderEventStatus::PARTIALLY_FILLED)
  {
    return false;
  }
  // Neither the count of the fills nor the answer to a cancel or a replace is
  // the last word: what the order filled before can still come.
  if (state.isEndedByVenue || state.status == OrderEventStatus::REJECTED)
  {
    return false;
  }

  const Quantity filled = filledAfter(state, ev);
  if (!ends && filled == state.filled)
  {
    return false;
  }
  state.filled = filled;
  state.lastUpdate = now();
  if (state.replacesPending > 0 &&
      (ev.status == OrderEventStatus::CANCELED || ev.status == OrderEventStatus::EXPIRED))
  {
    state.heldEnd = ev;
    state.heldEnd->order.id = *report.id;
    report.action = VenueReport::Action::Hold;
    return false;
  }
  const bool isClosedByAnswer = state.status == OrderEventStatus::CANCELED ||
                                state.status == OrderEventStatus::EXPIRED;
  if (state.status != OrderEventStatus::REPLACED && (ends || !isClosedByAnswer))
  {
    state.status = ev.status;
  }
  state.isEndedByVenue = ends;
  return ev.status == OrderEventStatus::REJECTED;
}

bool OrderTracker::onExchangeOrderId(OrderId id, std::string_view exchangeOrderId,
                                     TimePoint enteredBy)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onExchangeOrderId");

  if (exchangeOrderId.empty())
  {
    return false;
  }

  std::unique_lock<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] onExchangeOrderId for unknown orderId=" << id);
    return false;
  }

  auto& state = it->second;
  if (state.createdAt > enteredBy)
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] Exchange order id " << exchangeOrderId
                                                      << " is of an earlier order under orderId="
                                                      << id << ", ignoring it.");
    return false;
  }
  if (!state.exchangeOrderId.empty())
  {
    return state.exchangeOrderId == exchangeOrderId;
  }
  state.exchangeOrderId = std::string(exchangeOrderId);
  state.lastUpdate = now();
  // An amended order keeps its exchange id under a new local one: the answer to
  // its submit, when it comes after that, does not take the id back.
  if (const auto current = findCurrentLocked(id); current->second.exchangeOrderId.empty())
  {
    current->second.exchangeOrderId = state.exchangeOrderId;
    current->second.lastUpdate = state.lastUpdate;
    indexExchangeIdLocked(state.exchangeOrderId, current->first);
  }
  else if (!state.isTerminal() || !_byExchangeOrderId.contains(state.exchangeOrderId))
  {
    indexExchangeIdLocked(state.exchangeOrderId, id);
  }
  return true;
}

std::optional<OrderState> OrderTracker::get(OrderId id) const
{
  LRVX_PROFILE_SCOPE("OrderTracker::get");

  std::lock_guard<std::mutex> lock(_mutex);

  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    return std::nullopt;
  }
  return it->second;
}

std::optional<OrderId> OrderTracker::findLocalIdByExchangeOrderId(
    std::string_view exchangeOrderId) const
{
  LRVX_PROFILE_SCOPE("OrderTracker::findLocalIdByExchangeOrderId");

  if (exchangeOrderId.empty())
  {
    return std::nullopt;
  }

  std::lock_guard<std::mutex> lock(_mutex);

  auto it = _byExchangeOrderId.find(exchangeOrderId);
  if (it == _byExchangeOrderId.end())
  {
    return std::nullopt;
  }
  return it->second;
}

bool OrderTracker::exists(OrderId id) const
{
  std::lock_guard<std::mutex> lock(_mutex);
  return _orders.count(id) > 0;
}

bool OrderTracker::isIdTaken(OrderId id) const
{
  std::lock_guard<std::mutex> lock(_mutex);
  auto it = _orders.find(id);
  return (it != _orders.end() && it->second.status != OrderEventStatus::REJECTED) ||
         isAwaitedLocked(id);
}

bool OrderTracker::isActive(OrderId id) const
{
  std::lock_guard<std::mutex> lock(_mutex);
  auto it = _orders.find(id);
  return it != _orders.end() && !it->second.isTerminal();
}

std::optional<OrderEventStatus> OrderTracker::getStatus(OrderId id) const
{
  std::lock_guard<std::mutex> lock(_mutex);
  auto it = _orders.find(id);
  if (it == _orders.end())
  {
    return std::nullopt;
  }
  return it->second.status;
}

size_t OrderTracker::activeOrderCount() const
{
  std::lock_guard<std::mutex> lock(_mutex);
  size_t count = 0;
  for (const auto& [id, state] : _orders)
  {
    if (!state.isTerminal())
    {
      ++count;
    }
  }
  return count;
}

size_t OrderTracker::totalOrderCount() const
{
  std::lock_guard<std::mutex> lock(_mutex);
  return _orders.size();
}

void OrderTracker::pruneTerminal()
{
  std::lock_guard<std::mutex> lock(_mutex);
  pruneTerminalLocked();
}

}  // namespace lrvx
