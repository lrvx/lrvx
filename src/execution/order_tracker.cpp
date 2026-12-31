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
    if (it->second.isTerminal())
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

  auto [it, inserted] = _orders.try_emplace(order.id);
  auto& state = it->second;
  if (!inserted)
  {
    if (state.status != OrderEventStatus::REJECTED)
    {
      lock.unlock();
      LRVX_LOG_WARN("[OrderTracker] Duplicate orderId=" << order.id << ", ignoring insert.");
      return false;
    }
    unindexExchangeIdLocked(state, order.id);
  }

  state.localOrder = order;
  state.exchangeOrderId = std::string(exchangeOrderId);
  state.clientOrderId = std::string(clientOrderId);
  state.filled = Quantity{};
  state.status = OrderEventStatus::SUBMITTED;
  state.isEndedByVenue = false;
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

  return replace(oldId, newOrder, newExchangeId, newClientOrderId, false);
}

bool OrderTracker::onAmended(OrderId oldId, const Order& newOrder, std::string_view exchangeId, std::string_view clientOrderId)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onAmended");

  return replace(oldId, newOrder, exchangeId, clientOrderId, true);
}

bool OrderTracker::replace(OrderId oldId, Order newOrder, std::string_view exchangeOrderId,
                           std::string_view clientOrderId, bool inPlace)
{
  std::string exchangeId(exchangeOrderId);
  // What is known of the order at the venue that the new entry stands for.
  std::optional<Entry> known;

  std::unique_lock<std::mutex> lock(_mutex);

  if (!inPlace)
  {
    known = endPendingReplaceLocked(newOrder.id, exchangeOrderId);
  }
  else
  {
    const auto current = findAmendedLocked(oldId, exchangeOrderId);
    if (!current)
    {
      lock.unlock();
      LRVX_LOG_WARN("[OrderTracker] Amend of replaced orderId=" << oldId << ", ignoring it.");
      return false;
    }
    newOrder.id = newOrder.id == oldId ? *current : newOrder.id;
    oldId = *current;
  }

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
    // An amended order that cannot move to its new id goes on under the old one.
    if (!keepsId && !old.isTerminal() && !(inPlace && isTaken))
    {
      old.status = OrderEventStatus::REPLACED;
      old.lastUpdate = now();
    }
  }

  // Order matters: the superseded entry is terminal by now, so on a full
  // tracker an amend chain recycles its own history instead of being refused.
  if (!_orders.contains(newOrder.id) && !makeRoomLocked())
  {
    lock.unlock();
    LRVX_LOG_ERROR("[OrderTracker] Refusing replace into orderId=" << newOrder.id << ": tracker full at "
                                                                   << _capacity << " live orders.");
    return false;
  }

  if (isTaken)
  {
    lock.unlock();
    LRVX_LOG_WARN("[OrderTracker] Duplicate orderId=" << newOrder.id << " on replace.");
    return false;
  }

  auto [newIt, inserted] = _orders.try_emplace(newOrder.id);
  auto& state = newIt->second;
  if (!inserted)
  {
    unindexExchangeIdLocked(state, newOrder.id);
  }

  state.localOrder = newOrder;
  state.exchangeOrderId = std::move(exchangeId);
  state.clientOrderId = std::string(clientOrderId);
  state.filled = known ? known->filled : Quantity{};
  // The venue can answer after the end of the order.
  state.isEndedByVenue = known && known->isEndedByVenue;
  // The answer to a cancel ends an amended order, but not the one that a replace
  // puts in its place.
  const bool isOver = known && (known->isEndedByVenue ||
                                (inPlace && (known->status == OrderEventStatus::CANCELED ||
                                             known->status == OrderEventStatus::EXPIRED)));
  // Full by the count is not over: a later amend can have made the order bigger.
  state.status = isOver ? known->status : openStatus(state.filled);
  state.lastUpdate = now();
  if (inserted || !keepsId)
  {
    state.createdAt = state.lastUpdate;
  }
  indexExchangeIdLocked(state.exchangeOrderId, newOrder.id);
  return true;
}

std::optional<OrderId> OrderTracker::findAmendedLocked(OrderId id,
                                                       std::string_view exchangeOrderId) const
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
  if (entry != _orders.end() && entry->second.status == OrderEventStatus::REPLACED)
  {
    return std::nullopt;
  }
  return id;
}

void OrderTracker::onPendingReplace(OrderId newId)
{
  std::lock_guard<std::mutex> lock(_mutex);
  ++_pendingReplaces[newId].requests;
}

void OrderTracker::onReplaceRejected(OrderId newId)
{
  std::lock_guard<std::mutex> lock(_mutex);
  endPendingReplaceLocked(newId, {});
}

std::optional<OrderTracker::Entry> OrderTracker::endPendingReplaceLocked(
    OrderId newId, std::string_view exchangeOrderId)
{
  const auto it = _pendingReplaces.find(newId);
  if (it == _pendingReplaces.end())
  {
    return std::nullopt;
  }
  auto& pending = it->second;
  std::optional<Entry> report;
  if (auto node = pending.reports.extract(std::string(exchangeOrderId)))
  {
    report = std::move(node.mapped());
  }
  if (--pending.requests == 0)
  {
    _pendingReplaces.erase(it);
  }
  return report;
}

OrderTracker::Entry* OrderTracker::findVenueOrderLocked(const OrderEvent& ev,
                                                        std::string_view exchangeOrderId,
                                                        std::optional<OrderId> clientId)
{
  // The venue's id goes first: a Bybit amend keeps the client id of the order it
  // replaced, and the tracker has the order under the new id by then.
  if (const auto holder = _byExchangeOrderId.find(exchangeOrderId);
      holder != _byExchangeOrderId.end())
  {
    return &_orders.at(holder->second);
  }
  if (!clientId)
  {
    return nullptr;
  }
  // A closed order can be without its exchange id too: the cancel named it by its
  // client id.
  if (const auto it = _orders.find(*clientId);
      it != _orders.end() && it->second.exchangeOrderId.empty() &&
      it->second.status != OrderEventStatus::REJECTED)
  {
    auto& state = it->second;
    state.exchangeOrderId = std::string(exchangeOrderId);
    state.lastUpdate = now();
    indexExchangeIdLocked(state.exchangeOrderId, *clientId);
    return &state;
  }
  if (const auto it = _pendingReplaces.find(*clientId); it != _pendingReplaces.end())
  {
    auto [report, inserted] = it->second.reports.try_emplace(std::string(exchangeOrderId));
    if (inserted)
    {
      report->second.localOrder = ev.order;
    }
    return &report->second;
  }
  return nullptr;
}

void OrderTracker::onVenueEvent(const OrderEvent& ev, std::string_view exchangeOrderId,
                                std::optional<OrderId> clientId)
{
  LRVX_PROFILE_SCOPE("OrderTracker::onVenueEvent");

  if (exchangeOrderId.empty())
  {
    return;
  }

  std::unique_lock<std::mutex> lock(_mutex);

  Entry* const state = findVenueOrderLocked(ev, exchangeOrderId, clientId);
  const bool ends = isEnd(ev.status);
  if (!state || (!ends && ev.status != OrderEventStatus::PARTIALLY_FILLED))
  {
    return;
  }
  // Neither the count of the fills nor the answer to a cancel or a replace is
  // the last word: what the order filled before can still come.
  if (state->isEndedByVenue || state->status == OrderEventStatus::REJECTED)
  {
    return;
  }

  const Quantity filled = filledAfter(*state, ev);
  if (!ends && filled == state->filled)
  {
    return;
  }
  state->filled = filled;
  const bool isClosedByAnswer = state->status == OrderEventStatus::CANCELED ||
                                state->status == OrderEventStatus::EXPIRED;
  if (state->status != OrderEventStatus::REPLACED && (ends || !isClosedByAnswer))
  {
    state->status = ev.status;
  }
  state->isEndedByVenue = ends;
  state->lastUpdate = now();

  if (ev.status == OrderEventStatus::REJECTED)
  {
    const OrderId id = state->localOrder.id;
    lock.unlock();
    LRVX_LOG_ERROR("[OrderTracker] Order " << id << " rejected: " << ev.rejectReason);
  }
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
  if (!state.isTerminal() || !_byExchangeOrderId.contains(state.exchangeOrderId))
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
  return it != _orders.end() && it->second.status != OrderEventStatus::REJECTED;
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
