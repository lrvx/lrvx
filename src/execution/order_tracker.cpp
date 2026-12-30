#include "lrvx/execution/order_tracker.h"
#include "lrvx/log/log.h"
#include "lrvx/util/performance/profile.h"

namespace lrvx
{

namespace
{

OrderEventStatus openStatus(Quantity filled, Quantity quantity)
{
  if (filled.isZero())
  {
    return OrderEventStatus::SUBMITTED;
  }
  return filled.raw() >= quantity.raw() ? OrderEventStatus::FILLED
                                        : OrderEventStatus::PARTIALLY_FILLED;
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

bool OrderTracker::replace(OrderId oldId, const Order& newOrder, std::string_view exchangeOrderId,
                           std::string_view clientOrderId, bool inPlace)
{
  const bool keepsId = newOrder.id == oldId;
  std::string exchangeId(exchangeOrderId);
  Quantity filled{};
  // An amend can be answered after the end of the order it changed.
  std::optional<OrderEventStatus> end;

  std::unique_lock<std::mutex> lock(_mutex);

  const auto holder = _orders.find(newOrder.id);
  const bool isTaken =
      !keepsId && holder != _orders.end() && holder->second.status != OrderEventStatus::REJECTED;

  if (const auto oldIt = _orders.find(oldId); oldIt != _orders.end())
  {
    auto& old = oldIt->second;
    if (inPlace)
    {
      filled = old.filled;
      if (exchangeId.empty())
      {
        exchangeId = old.exchangeOrderId;
      }
      if (old.status == OrderEventStatus::CANCELED || old.status == OrderEventStatus::EXPIRED)
      {
        end = old.status;
      }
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
  state.filled = filled;
  state.status = end ? *end : openStatus(filled, newOrder.quantity);
  state.lastUpdate = now();
  if (inserted || !keepsId)
  {
    state.createdAt = state.lastUpdate;
  }
  indexExchangeIdLocked(state.exchangeOrderId, newOrder.id);
  return true;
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
