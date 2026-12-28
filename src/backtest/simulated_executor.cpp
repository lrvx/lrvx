/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/execution/order_price_rule.h"

#include "lrvx/backtest/latency_profiles.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <ranges>
#include <string>
#include <utility>

namespace lrvx
{

// FIXED_TICKS uses SlippageProfile::tickSize (raw) as the size of one tick.
// If the caller left tickSize zero, a single raw price unit is used as a
// safe fallback.

namespace
{

// A conditional order that has fired fills like the order it became: the
// market-style trio walks the book, the limit-style pair rests at its
// price. It keeps its own type while it does so, because every event it
// emits has to name the order the caller submitted -- a take-profit that
// reported MARKET on its fill told the strategy it had placed something
// it never placed.
bool fillsAsMarket(OrderType type)
{
  return type == OrderType::MARKET || type == OrderType::STOP_MARKET ||
         type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TRAILING_STOP;
}

bool fillsAsLimit(OrderType type)
{
  return type == OrderType::LIMIT || type == OrderType::STOP_LIMIT ||
         type == OrderType::TAKE_PROFIT_LIMIT;
}

// Whether the deadline of a good-till-date order is at `atNs` or earlier.
bool ranOut(const Order& order, int64_t atNs)
{
  return order.timeInForce == TimeInForce::GTD && order.expiresAfter.has_value() &&
         order.expiresAfter->time_since_epoch().count() <= atNs;
}

// Stands in for an order there is no record of: only its id is known.
Order underId(OrderId id, Order order)
{
  order.id = id;
  return order;
}

}  // namespace

SimulatedExecutor::SimulatedExecutor(IClock& clock) : _clock(clock)
{
  _pending_orders.reserve(kDefaultOrderCapacity);
  _conditional_orders.reserve(kDefaultOrderCapacity);
  _fills.reserve(kDefaultFillCapacity);
  _compositeLogic.setExecutor(this);
  _slippageSetFlat.fill(false);
  _orderTickFlat.fill(-1);
  _orderLotFlat.fill(-1);
}

void SimulatedExecutor::setSymbolRegistry(const SymbolRegistry* registry)
{
  _registry = registry;
  _venueTicks = registry != nullptr ? registry->venueTickLog() : nullptr;
  _venueLogOverlay = false;
  _venueLogSeen = _venueTicks ? _venueTicks->revision() : 0;
  _orderTickFlat.fill(-1);
  _orderLotFlat.fill(-1);
}

void SimulatedExecutor::setVenueTickLog(std::shared_ptr<const VenueTickLog> log)
{
  _venueTicks = std::move(log);
  _venueLogOverlay = _venueTicks != nullptr;
  _venueLogSeen = _venueTicks ? _venueTicks->revision() : 0;
  _orderTickFlat.fill(-1);
  _orderLotFlat.fill(-1);
}

// Drops both caches when a tick or lot was applied since they were filled.
// The revision is read before the entries the caches are refilled from, so a
// value applied in between moves it again and is read on the next call.
void SimulatedExecutor::followVenueLog() const
{
  if (!_venueTicks)
  {
    return;
  }
  const uint64_t revision = _venueTicks->revision();
  if (revision == _venueLogSeen)
  {
    return;
  }
  _venueLogSeen = revision;
  _orderTickFlat.fill(-1);
  _orderLotFlat.fill(-1);
}

int64_t SimulatedExecutor::orderTickRaw(SymbolId symbol) const
{
  if (_registry == nullptr)
  {
    return 0;
  }
  followVenueLog();
  if (symbol < kMaxSymbols && _orderTickFlat[symbol] >= 0)
  {
    return _orderTickFlat[symbol];
  }
  const auto info = _registry->getSymbolInfo(symbol);
  if (!info)
  {
    // Not registered yet: answer "unknown" without caching, so a symbol added
    // later is still read.
    return 0;
  }
  int64_t tick = lrvx::orderTickRaw(*info);
  if (_venueLogOverlay)
  {
    if (const auto applied = _venueTicks->tickFor(symbol); applied && applied->raw() > 0)
    {
      tick = applied->raw();
    }
  }
  if (symbol < kMaxSymbols)
  {
    _orderTickFlat[symbol] = tick;
  }
  return tick;
}

int64_t SimulatedExecutor::orderLotRaw(SymbolId symbol) const
{
  if (_registry == nullptr)
  {
    return 0;
  }
  followVenueLog();
  if (symbol < kMaxSymbols && _orderLotFlat[symbol] >= 0)
  {
    return _orderLotFlat[symbol];
  }
  const auto info = _registry->getSymbolInfo(symbol);
  if (!info)
  {
    return 0;
  }
  int64_t lot = lrvx::orderLotRaw(*info);
  if (_venueLogOverlay)
  {
    if (const auto applied = _venueTicks->lotFor(symbol); applied && applied->raw() > 0)
    {
      lot = applied->raw();
    }
  }
  if (symbol < kMaxSymbols)
  {
    _orderLotFlat[symbol] = lot;
  }
  return lot;
}

void SimulatedExecutor::emitRejected(const Order& order, const char* reason)
{
  OrderEvent ev;
  ev.status = OrderEventStatus::REJECTED;
  ev.order = order;
  ev.exchangeTsNs = _clock.nowNs();
  ev.timestamps = timestampsFor(order.id);
  ev.timestamps.rejectedAtNs = ev.exchangeTsNs;
  ev.rejectReason = reason;
  if (findLiveOrder(order.id) == nullptr)
  {
    forgetTimestamps(order.id);
  }
  if (_callback)
  {
    _callback(ev);
  }
}

void SimulatedExecutor::emitReplacement(OrderEventStatus status, const Order& old,
                                        const Order& newOrder)
{
  if (!_callback)
  {
    return;
  }
  OrderEvent ev;
  ev.status = status;
  ev.order = old;
  ev.newOrder = newOrder;
  ev.exchangeTsNs = _clock.nowNs();
  ev.timestamps =
      timestampsFor(status == OrderEventStatus::REPLACED ? newOrder.id : old.id);
  _callback(ev);
}

void SimulatedExecutor::emitReplaceRejected(const Order& order, const Order& newOrder,
                                            const char* reason)
{
  if (!_callback)
  {
    return;
  }
  OrderEvent ev;
  ev.status = OrderEventStatus::REPLACE_REJECTED;
  ev.order = order;
  ev.newOrder = newOrder;
  ev.rejectReason = reason;
  ev.exchangeTsNs = _clock.nowNs();
  if (const auto known = _orderTimestamps.find(order.id); known != _orderTimestamps.end())
  {
    ev.timestamps = known->second;
  }
  _callback(ev);
}

void SimulatedExecutor::setOrderEventCallback(OrderEventCallback cb)
{
  _callback = std::move(cb);
}

void SimulatedExecutor::applyConfig(const BacktestConfig& config)
{
  _defaultSlippage = config.defaultSlippage;
  _slippageSetFlat.fill(false);
  _slippageOverflow.clear();
  for (const auto& [sym, prof] : config.perSymbolSlippage)
  {
    setSymbolSlippage(sym, prof);
  }
  setQueueModel(config.queueModel, config.queueDepth);
  _queuePosMinFraction = config.queuePositionMinChangeFraction;
  setCancelAckLatency(config.cancelAckLatencyNs, config.cancelAckJitterNs);
  _cancelAckSeed = config.cancelAckSeed;
  _cancelAckRng.seed(config.cancelAckSeed);
  setReplaceAckLatency(config.replaceAckLatencyNs, config.replaceAckJitterNs);
  setSubmitAckLatency(config.submitAckLatencyNs, config.submitAckJitterNs);
  setLatencyModel(config.latency);
}

void SimulatedExecutor::reset()
{
  _pending_orders.clear();
  _conditional_orders.clear();
  _firstExpiryNs = std::numeric_limits<int64_t>::max();
  _heldBarOrders.clear();
  _barCallbackDepth = 0;
  _nextEventDepth = 0;
  _fills.clear();
  _trailing_states.clear();
  _netPositionRaw.clear();
  _ladders.clear();
  _marketStatesFlat.fill(MarketState{});
  _marketStatesOverflow.clear();
  _pendingCancels.clear();
  _pendingReplaces.clear();
  _pendingSubmissions.clear();
  _outageBuffer.clear();
  _venueSeenNs.reset();
  _venueFollowed = false;
  _marketSeen = false;
  if (_venue)
  {
    _venue->resetObservation();
  }
  _requestSeq = 0;
  _linkedCancel = false;
  _endedLegs.clear();
  _orderTimestamps.clear();
  _lastEmittedQueueAheadRaw.clear();
  _lastEmittedMarketPosition.clear();
  _brackets.clear();
  _legToBracket.clear();
  _bracketTemplates.clear();
  _iceberg.clear();
  _queueTracker.clear();
  _compositeLogic = CompositeOrderLogic{0};
  _compositeLogic.setExecutor(this);
  _cancelAckRng.seed(_cancelAckSeed);
  _icebergJitterRng.seed(_icebergJitterSeed);
  if (_hasRateLimit)
  {
    _rateLimit = _rateLimitAsInstalled;
  }
}

void SimulatedExecutor::setDefaultSlippage(const SlippageProfile& profile)
{
  _defaultSlippage = profile;
}

void SimulatedExecutor::setSymbolSlippage(SymbolId symbol, const SlippageProfile& profile)
{
  if (symbol < kMaxSymbols)
  {
    _slippageFlat[symbol] = profile;
    _slippageSetFlat[symbol] = true;
    return;
  }
  for (auto& [id, prof] : _slippageOverflow)
  {
    if (id == symbol)
    {
      prof = profile;
      return;
    }
  }
  _slippageOverflow.emplace_back(symbol, profile);
}

void SimulatedExecutor::setQueueModel(QueueModel model, size_t depth)
{
  _queueModel = model;
  _queueTracker.setModel(model, depth);
}

void SimulatedExecutor::setQueueFifoTopN(size_t topN)
{
  _queueTracker.setFifoTopN(topN);
}

void SimulatedExecutor::setTopPriorityShare(double share)
{
  _queueTracker.setTopPriorityShare(share);
}

void SimulatedExecutor::setLmmOrders(const std::vector<OrderId>& ids)
{
  _queueTracker.setLmmOrders(ids);
}

void SimulatedExecutor::setLmmBonusMultiplier(double multiplier)
{
  _queueTracker.setLmmBonusMultiplier(multiplier);
}

void SimulatedExecutor::setOrderPriorityMultiplier(OrderId id, double multiplier)
{
  _queueTracker.setOrderPriorityMultiplier(id, multiplier);
}

void SimulatedExecutor::setQueuePositionMinChangeFraction(double fraction)
{
  _queuePosMinFraction = fraction;
}

static LatencyDistribution makeLegacyDist(int64_t latencyNs, int64_t jitterNs)
{
  if (jitterNs <= 0)
  {
    return LatencyDistribution::constant(latencyNs);
  }
  return LatencyDistribution::uniform(std::max<int64_t>(0, latencyNs - jitterNs),
                                      latencyNs + jitterNs);
}

void SimulatedExecutor::setSubmitAckLatency(int64_t latencyNs, int64_t jitterNs)
{
  _submitAckDist = makeLegacyDist(latencyNs, jitterNs);
}

void SimulatedExecutor::setCancelAckLatency(int64_t latencyNs, int64_t jitterNs)
{
  _cancelAckDist = makeLegacyDist(latencyNs, jitterNs);
}

void SimulatedExecutor::setReplaceAckLatency(int64_t latencyNs, int64_t jitterNs)
{
  _replaceAckDist = makeLegacyDist(latencyNs, jitterNs);
}

void SimulatedExecutor::setSubmitAckLatencyDistribution(const LatencyDistribution& dist)
{
  _submitAckDist = dist;
}

void SimulatedExecutor::setCancelAckLatencyDistribution(const LatencyDistribution& dist)
{
  _cancelAckDist = dist;
}

void SimulatedExecutor::setReplaceAckLatencyDistribution(const LatencyDistribution& dist)
{
  _replaceAckDist = dist;
}

bool SimulatedExecutor::applyLatencyProfile(const char* name)
{
  if (name == nullptr)
  {
    return false;
  }
  std::string n(name);
  BacktestConfig cfg{};
  if (n == "binance_um_futures")
  {
    LatencyProfiles::binance_um_futures(cfg);
  }
  else if (n == "bybit_linear")
  {
    LatencyProfiles::bybit_linear(cfg);
  }
  else if (n == "okx_swap")
  {
    LatencyProfiles::okx_swap(cfg);
  }
  else if (n == "deribit")
  {
    LatencyProfiles::deribit(cfg);
  }
  else if (n == "idealized")
  {
    LatencyProfiles::idealized(cfg);
  }
  else if (n == "adversarial")
  {
    LatencyProfiles::adversarial(cfg);
  }
  else
  {
    return false;
  }
  setSubmitAckLatency(cfg.submitAckLatencyNs, cfg.submitAckJitterNs);
  setCancelAckLatency(cfg.cancelAckLatencyNs, cfg.cancelAckJitterNs);
  setReplaceAckLatency(cfg.replaceAckLatencyNs, cfg.replaceAckJitterNs);
  return true;
}

void SimulatedExecutor::setRateLimitPolicy(const RateLimitPolicy& policy)
{
  _rateLimitAsInstalled = policy;
  _rateLimit = policy;
  _hasRateLimit = _rateLimit.bucketCount() > 0;
}

void SimulatedExecutor::clearRateLimitPolicy()
{
  _rateLimit = RateLimitPolicy{};
  _hasRateLimit = false;
}

void SimulatedExecutor::setSTPGroupMembership(uint64_t accountId, uint64_t groupId)
{
  if (groupId == 0)
  {
    _stpGroupMembership.erase(accountId);
  }
  else
  {
    _stpGroupMembership[accountId] = groupId;
  }
}

uint64_t SimulatedExecutor::stpGroupFor(uint64_t accountId) const
{
  auto it = _stpGroupMembership.find(accountId);
  return it == _stpGroupMembership.end() ? 0 : it->second;
}

bool SimulatedExecutor::sameStpScope(uint64_t a, uint64_t b) const
{
  if (a == b)
  {
    return true;
  }
  const uint64_t ga = stpGroupFor(a);
  const uint64_t gb = stpGroupFor(b);
  return ga != 0 && ga == gb;
}

void SimulatedExecutor::setFokModeByName(const std::string& name)
{
  std::string lower;
  lower.reserve(name.size());
  for (char c : name)
  {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "any_price" || lower == "anyprice")
  {
    _fokMode = FokMode::AnyPrice;
  }
  else if (lower == "single_price" || lower == "singleprice")
  {
    _fokMode = FokMode::SinglePrice;
  }
}

const SlippageProfile& SimulatedExecutor::slippageFor(SymbolId symbol) const
{
  if (symbol < kMaxSymbols && _slippageSetFlat[symbol])
  {
    return _slippageFlat[symbol];
  }
  for (const auto& [id, prof] : _slippageOverflow)
  {
    if (id == symbol)
    {
      return prof;
    }
  }
  return _defaultSlippage;
}

int64_t SimulatedExecutor::applySlippage(int64_t priceRaw, Side side, SymbolId symbol,
                                         Quantity qty, int64_t levelQtyRaw) const
{
  const SlippageProfile& prof = slippageFor(symbol);
  if (prof.model == SlippageModel::NONE)
  {
    return priceRaw;
  }

  int64_t offsetRaw = 0;
  switch (prof.model)
  {
    case SlippageModel::FIXED_TICKS:
    {
      const int64_t tickRaw = (prof.tickSize.raw() > 0) ? prof.tickSize.raw() : 1;
      offsetRaw = static_cast<int64_t>(prof.ticks) * tickRaw;
      break;
    }
    case SlippageModel::FIXED_BPS:
      offsetRaw = static_cast<int64_t>(std::llround(
          static_cast<double>(priceRaw) * (prof.bps * 1e-4)));
      break;
    case SlippageModel::VOLUME_IMPACT:
    {
      // No visible depth (bar/trade-only tapes never set level qty): the model
      // has no denominator, so it cannot say anything about impact. Falling back
      // to "1 raw unit" made ratio ~1e8 and produced a garbage fill price;
      // disabling the model (zero offset) is the honest behaviour.
      if (levelQtyRaw > 0)
      {
        const double ratio = static_cast<double>(qty.raw()) / static_cast<double>(levelQtyRaw);
        offsetRaw = static_cast<int64_t>(
            std::llround(static_cast<double>(priceRaw) * prof.impactCoeff * ratio));
      }
      break;
    }
    case SlippageModel::NONE:
      break;
  }

  return (side == Side::BUY) ? priceRaw + offsetRaw : priceRaw - offsetRaw;
}

void SimulatedExecutor::submitOrder(const Order& order)
{
  if (_barCallbackDepth > 0)
  {
    // The strategy is inside a bar callback, so every price of that bar --
    // open, high, low and close -- is already in the market state. Matching
    // here would hand the order a price it only exists to react to. Hold it;
    // the next bar's open releases it through this same path.
    _heldBarOrders.push_back(order);
    return;
  }

  prepareRequest();
  Order requested = order;
  requested.createdAt = fromUnixNs(_clock.nowNs());
  if (heldBack(BufferedAction::SUBMIT, requested.id))
  {
    _outageBuffer.push_back({.action = BufferedAction::SUBMIT, .order = requested});
    return;
  }
  sendSubmit(std::move(requested));
}

void SimulatedExecutor::prepareRequest()
{
  followVenue(/*marketEvent=*/false);
  releaseHeldRequests();
}

bool SimulatedExecutor::heldBack(BufferedAction action, OrderId orderId)
{
  return (_inTurn && !_outageBuffer.empty()) || mustWait(action, orderId, _outageBuffer.size());
}

bool SimulatedExecutor::mustWait(BufferedAction action, OrderId orderId, size_t before)
{
  if (_venue)
  {
    const int64_t now = _clock.nowNs().raw();
    // A replace is a cancel and a submit in one request.
    const bool cancels = action != BufferedAction::SUBMIT;
    const bool submits = action == BufferedAction::SUBMIT || action == BufferedAction::REPLACE;
    if ((cancels && !_venue->cancelsAllowed(now)) || (submits && !_venue->submitsAllowed(now)))
    {
      return true;
    }
  }
  for (const Order* order : _betweenBooks)
  {
    if (order->id == orderId)
    {
      return true;
    }
  }
  const auto cancelsLive = [&]
  {
    return action == BufferedAction::CANCEL && findLiveOrder(orderId) != nullptr;
  };
  for (size_t i = 0; i < before; ++i)
  {
    const BufferedRequest& held = _outageBuffer[i];
    switch (held.action)
    {
      case BufferedAction::SUBMIT:
        if (held.order.id == orderId)
        {
          return true;
        }
        break;
      case BufferedAction::CANCEL:
        if (held.oldOrderId == orderId)
        {
          return true;
        }
        break;
      case BufferedAction::REPLACE:
        // While only submits are refused, an order can be cancelled although
        // a replace of it waits.
        if ((held.oldOrderId == orderId || held.order.id == orderId) && !cancelsLive())
        {
          return true;
        }
        break;
    }
  }
  return false;
}

bool SimulatedExecutor::mustWait(const BufferedRequest& request, size_t before)
{
  const OrderId id =
      request.action == BufferedAction::SUBMIT ? request.order.id : request.oldOrderId;
  return mustWait(request.action, id, before);
}

void SimulatedExecutor::releaseHeldRequests()
{
  if (_inTurn || _outageBuffer.empty())
  {
    return;
  }
  if (const int64_t now = _clock.nowNs().raw();
      _venue && !_venue->submitsAllowed(now) && !_venue->cancelsAllowed(now))
  {
    return;
  }
  const InTurn turn{_inTurn};
  size_t i = 0;
  while (i < _outageBuffer.size())
  {
    if (mustWait(_outageBuffer[i], i))
    {
      ++i;
      continue;
    }
    // The ones behind it stay in the buffer, where a fill caused by this one
    // is counted for them.
    BufferedRequest request = std::move(_outageBuffer[i]);
    _outageBuffer.erase(_outageBuffer.begin() + static_cast<std::ptrdiff_t>(i));
    switch (request.action)
    {
      case BufferedAction::SUBMIT:
        sendSubmit(std::move(request.order));
        break;
      case BufferedAction::CANCEL:
      {
        if (request.cancelAll == 0)
        {
          sendCancel(request.oldOrderId, /*counted=*/true);
          break;
        }
        std::vector<OrderId> together{request.oldOrderId};
        while (i < _outageBuffer.size() && _outageBuffer[i].cancelAll == request.cancelAll &&
               !mustWait(_outageBuffer[i], i))
        {
          together.push_back(_outageBuffer[i].oldOrderId);
          _outageBuffer.erase(_outageBuffer.begin() + static_cast<std::ptrdiff_t>(i));
        }
        sendCancelAll(together);
        break;
      }
      case BufferedAction::REPLACE:
        sendReplace(request.oldOrderId, request.order, request.filledSince);
        break;
    }
  }
}

void SimulatedExecutor::sendSubmit(Order order)
{
  if (takeEndedLeg(order.id))
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    return;
  }
  order.createdAt = fromUnixNs(_clock.nowNs());

  if (_hasRateLimit &&
      !_rateLimit.tryConsume(RateLimitPolicy::ActionKind::Submit,
                             _clock.nowNs().raw()))
  {
    emitEvent(OrderEventStatus::REJECTED_RATE_LIMIT, order);
    return;
  }

  // A venue refuses a price that is not a whole number of ticks.
  if (const char* why = offTickReason(order, orderTickRaw(order.symbol)))
  {
    emitRejected(order, why);
    return;
  }
  // And a quantity that is not a whole number of lots.
  if (const char* why = offLotReason(order, orderLotRaw(order.symbol)))
  {
    emitRejected(order, why);
    return;
  }

  // reduce_only: order may only reduce existing position. Computed
  // against the simulator-side net position (updated in executeFill).
  // If the order would open or grow the position it is rejected; if
  // it would overshoot zero, the size is truncated to flat.
  //
  // This runs before self-trade prevention, as the guide describes. An order
  // the engine is going to reject on its own terms must not get to cancel or
  // shrink something already resting on the way out.
  if (order.flags.reduceOnly)
  {
    const int64_t netRaw = netPositionRaw(order.symbol);
    const int64_t qtyRaw = order.quantity.raw();
    const int64_t signedQtyRaw = (order.side == Side::BUY) ? qtyRaw : -qtyRaw;

    // No open position → reduce-only can't reduce anything.
    if (netRaw == 0 || (netRaw > 0 && signedQtyRaw > 0) ||
        (netRaw < 0 && signedQtyRaw < 0))
    {
      emitRejected(order, "reduce_only");
      return;
    }

    // Truncate so we don't flip sign.
    order.quantity = Quantity::fromRaw(std::min(qtyRaw, std::abs(netRaw)));
  }

  const bool goesOn = [&]
  {
    const BetweenBooks between{_betweenBooks, order};
    return preventSelfTrade(order);
  }();
  if (!goesOn)
  {
    takeEndedLeg(order.id);
    releaseHeldRequests();
    return;
  }

  // An iceberg works as a limit order that shows one slice at a time.
  if (order.type == OrderType::ICEBERG)
  {
    order.type = OrderType::LIMIT;
    if (const int64_t visibleRaw = order.visibleQuantity.raw(); visibleRaw > 0)
    {
      _iceberg[order.id] =
          IcebergState{.hiddenRaw = std::max<int64_t>(0, order.quantity.raw() - visibleRaw),
                       .visibleRaw = visibleRaw,
                       .refreshLatencyNs = _icebergRefreshLatencyNs};
    }
  }

  emitEvent(OrderEventStatus::SUBMITTED, order);

  // How long this order takes to reach the matching engine: the wire delay
  // the latency model draws, plus whatever the venue's ack model adds. Both
  // are sampled once, here, so a model and an ack profile compose instead of
  // overriding each other.
  //
  // The branch is on the sampled total, not on whether a model is attached:
  // a model that draws zero must reproduce the instant baseline to the
  // nanosecond, and the synchronous path is the only thing that fills inside
  // this call.
  const int64_t deferNs = sampleOrderLatency() + sampleAck(_submitAckDist);
  if (deferNs > 0 || _nextEventDepth > 0)
  {
    // Async path: ACCEPTED defers until the deadline. The order is held
    // aside; finishSubmission runs when it arrives. Inside a next-event
    // window a zero deadline takes this path too, so the order meets the
    // next event and not the state that is already here.
    _pendingSubmissions.push_back({.ackAtNs = _clock.nowNs().raw() + deferNs,
                                   .seq = ++_requestSeq,
                                   .order = order});
  }
  else
  {
    finishSubmission(order, std::nullopt);
  }
  releaseHeldRequests();
}

void SimulatedExecutor::finishSubmission(const Order& order, std::optional<int64_t> ackAtNs)
{
  emitEvent(OrderEventStatus::ACCEPTED, order);
  placeOrder(order, ackAtNs ? Arrival::ACKNOWLEDGED : Arrival::SUBMITTED,
             ackAtNs.value_or(_clock.nowNs().raw()), isConditionalOrder(order.type));
  releaseHeldRequests();
}

void SimulatedExecutor::placeOrder(Order order, Arrival arrival, int64_t arrivedNs,
                                   bool waitsForTrigger)
{
  const auto refuse = [&](const char* reason)
  {
    if (arrival == Arrival::REPLACED)
    {
      finishOrder(order, OrderEventStatus::CANCELED);
      return;
    }
    _iceberg.erase(order.id);
    dropRequestsAbout(order.id);
    emitRejected(order, reason);
  };

  if (takeEndedLeg(order.id))
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    return;
  }
  if (ranOut(order, arrivedNs - 1))
  {
    finishOrder(order, OrderEventStatus::EXPIRED);
    return;
  }

  if (waitsForTrigger)
  {
    if (order.type == OrderType::TRAILING_STOP)
    {
      _trailing_states.emplace_back(order.id, startTrailing(order));
    }
    _conditional_orders.push_back(order);
    noteExpiry(order);
    emitEvent(OrderEventStatus::PENDING_TRIGGER, order);
    return;
  }

  // POST_ONLY: reject any limit that would cross the book (taker semantics
  // are not allowed for post-only). Real exchanges reject these on submit;
  // the simulator must do the same so backtests don't silently fill them
  // as makers via the queue tracker on subsequent ticks.
  if (order.type == OrderType::LIMIT && order.timeInForce == TimeInForce::POST_ONLY &&
      crossesBook(order))
  {
    refuse(arrival == Arrival::ACKNOWLEDGED ? "late_post_only_crossed" : "");
    return;
  }

  // FOK: must fully fill or reject. The simulator only tracks top-of-
  // book qty, so multi-level walking is approximated.
  //   AnyPrice    — accept if TOB crosses the order's limit and TOB
  //                 qty >= order qty. Deeper walks are a follow-up.
  //   SinglePrice — accept only if TOB price exactly matches the
  //                 order's limit AND TOB qty >= order qty; otherwise
  //                 reject with "fok_unfillable".
  if (order.type == OrderType::LIMIT && order.timeInForce == TimeInForce::FOK)
  {
    const MarketState& state = getMarketState(order.symbol);
    const bool buys = order.side == Side::BUY;
    const bool canCross = crossesBook(order);
    const bool exactLevel =
        order.price.raw() == (buys ? state.bestAskRaw : state.bestBidRaw);
    const bool sizeOk = (buys ? state.bestAskQtyRaw : state.bestBidQtyRaw) >=
                        order.quantity.raw() - order.filledQuantity.raw();
    if (!canCross || !sizeOk || (_fokMode == FokMode::SinglePrice && !exactLevel))
    {
      refuse(_fokMode == FokMode::SinglePrice && canCross && !exactLevel ? "fok_unfillable"
                                                                         : "fok_not_fillable");
      return;
    }
  }

  // The order is arriving, not resting: if it crosses, it is the aggressor and
  // it pays the touch.
  if (tryFillOrder(order, /*resting=*/false))
  {
    return;
  }
  // IOC: cancel what did not trade instead of resting it.
  if (order.type == OrderType::LIMIT && order.timeInForce == TimeInForce::IOC)
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    return;
  }
  restOrder(order);
}

TrailingState SimulatedExecutor::startTrailing(const Order& order)
{
  const MarketState& state = getMarketState(order.symbol);
  const Price current =
      state.hasTrade ? Price::fromRaw(state.lastTradeRaw) : Price::fromRaw(state.bestBidRaw);
  const int64_t away = order.side == Side::SELL ? -1 : 1;

  TrailingState trailing;
  trailing.activationPrice = current;
  if (order.trailingOffset.raw() > 0)
  {
    trailing.currentTrigger =
        Price::fromRaw(current.raw() + away * order.trailingOffset.raw());
  }
  else if (order.trailingCallbackRate > 0)
  {
    const int64_t offsetRaw = (current.raw() * order.trailingCallbackRate) / 10000;
    trailing.currentTrigger = Price::fromRaw(snapAgainstOwner(
        current.raw() + away * offsetRaw, orderTickRaw(order.symbol), order.side));
  }
  return trailing;
}

void SimulatedExecutor::restOrder(const Order& order)
{
  // A limit joins the queue at its level. An order the tracker never heard of
  // would report LevelEmpty however much depth rested there, and prints would
  // never advance it.
  if (fillsAsLimit(order.type) && _queueTracker.enabled())
  {
    const MarketState& state = getMarketState(order.symbol);
    Quantity levelQty{};
    if (order.side == Side::BUY && state.hasBid && order.price.raw() == state.bestBidRaw)
    {
      levelQty = Quantity::fromRaw(state.bestBidQtyRaw);
    }
    else if (order.side == Side::SELL && state.hasAsk && order.price.raw() == state.bestAskRaw)
    {
      levelQty = Quantity::fromRaw(state.bestAskQtyRaw);
    }
    _queueTracker.addOrder(order.symbol, order.side, order.price, order.id,
                           Quantity::fromRaw(exposedRaw(order)), levelQty);
    // Seed last-emitted with the arrival ahead so the first
    // queue-position event fires only after a real movement.
    _lastEmittedQueueAheadRaw[order.id] = levelQty.raw();
  }
  _pending_orders.push_back(order);
  noteExpiry(order);
}

bool SimulatedExecutor::crossesBook(const Order& order)
{
  const MarketState& state = getMarketState(order.symbol);
  return order.side == Side::BUY ? state.hasAsk && order.price.raw() >= state.bestAskRaw
                                 : state.hasBid && order.price.raw() <= state.bestBidRaw;
}

bool SimulatedExecutor::preventSelfTrade(Order& order)
{
  if (_stpMode == STPMode::None || order.price.isZero())
  {
    return true;
  }
  const auto better = [&](Price a, Price b)
  { return order.side == Side::BUY ? a < b : a > b; };

  std::vector<std::pair<Price, OrderId>> crossed;
  for (const Order& existing : _pending_orders)
  {
    // Multi-account STP scope: STP only fires when the two orders
    // share an STP scope (same accountId, or both accounts in the
    // same explicit STP group). Default accountId=0 keeps the
    // original single-account self-trade-prevention semantics.
    if (existing.symbol == order.symbol && existing.side != order.side &&
        !better(order.price, existing.price) &&
        sameStpScope(existing.accountId, order.accountId))
    {
      crossed.emplace_back(existing.price, existing.id);
    }
  }
  if (crossed.empty())
  {
    return true;
  }
  // It would trade with the best price first.
  std::ranges::stable_sort(crossed, [&](const auto& a, const auto& b)
                           { return better(a.first, b.first); });

  if (_stpMode == STPMode::CancelNewest)
  {
    emitRejected(order, "stp_cancel_newest");
    return false;
  }
  for (const auto& [price, id] : crossed)
  {
    // The events below re-enter the executor, so each order is looked up
    // again.
    Order* existing = findPendingOrder(id);
    if (existing == nullptr)
    {
      continue;
    }
    if (_stpMode == STPMode::Decrement)
    {
      const int64_t newRaw = order.quantity.raw();
      const int64_t restingRaw = existing->quantity.raw() - existing->filledQuantity.raw();
      if (newRaw < restingRaw)
      {
        // The hidden part of an iceberg goes first, the queue keeps the rest.
        if (auto iceberg = _iceberg.find(id); iceberg != _iceberg.end())
        {
          iceberg->second.hiddenRaw = std::max<int64_t>(0, iceberg->second.hiddenRaw - newRaw);
        }
        existing->quantity = Quantity::fromRaw(existing->quantity.raw() - newRaw);
        _queueTracker.resizeOrder(id, Quantity::fromRaw(exposedRaw(*existing)));
        emitRejected(order, "stp_decrement_newest");
        return false;
      }
      finishOrder(*existing, OrderEventStatus::CANCELED);
      if (newRaw == restingRaw)
      {
        emitRejected(order, "stp_decrement_newest");
        return false;
      }
      order.quantity = Quantity::fromRaw(newRaw - restingRaw);
      continue;
    }
    finishOrder(*existing, OrderEventStatus::CANCELED);
    if (_stpMode == STPMode::CancelBoth)
    {
      emitRejected(order, "stp_cancel_both");
      return false;
    }
  }
  return true;
}

void SimulatedExecutor::cancelOrder(OrderId orderId)
{
  if (std::exchange(_linkedCancel, false))
  {
    cancelLinked(orderId);
    return;
  }
  if (cancelUnsent(orderId))
  {
    return;
  }

  prepareRequest();
  if (heldBack(BufferedAction::CANCEL, orderId))
  {
    _outageBuffer.push_back({.action = BufferedAction::CANCEL, .oldOrderId = orderId});
    return;
  }
  sendCancel(orderId, /*counted=*/true);
}

bool SimulatedExecutor::cancelUnsent(OrderId orderId)
{
  // An order submitted and pulled inside the same bar callback never reached
  // the venue. Drop it where it waits, or the next bar's open would release
  // an order the strategy has already cancelled.
  const auto unsent = std::ranges::find(_heldBarOrders, orderId, &Order::id);
  if (unsent == _heldBarOrders.end())
  {
    return false;
  }
  const Order cancelled = *unsent;
  _heldBarOrders.erase(unsent);
  finishOrder(cancelled, OrderEventStatus::CANCELED);
  return true;
}

void SimulatedExecutor::cancelLinked(OrderId orderId)
{
  if (const Order* live = findLiveOrder(orderId))
  {
    const Order ended = *live;
    std::erase_if(_pendingSubmissions, [&](const PendingSubmission& submission)
                  { return submission.order.id == orderId; });
    finishOrder(ended, OrderEventStatus::CANCELED);
    return;
  }
  const bool onItsWay =
      std::ranges::find(_betweenBooks, orderId, &Order::id) != _betweenBooks.end() ||
      std::ranges::any_of(_outageBuffer, [&](const BufferedRequest& held)
                          { return held.action == BufferedAction::SUBMIT &&
                                   held.order.id == orderId; });
  if (onItsWay)
  {
    _endedLegs.push_back(orderId);
    return;
  }
  cancelUnsent(orderId);
}

bool SimulatedExecutor::takeEndedLeg(OrderId orderId)
{
  return std::erase(_endedLegs, orderId) > 0;
}

void SimulatedExecutor::sendCancel(OrderId orderId, bool counted)
{
  const Order* live = findLiveOrder(orderId);
  if (counted && _hasRateLimit &&
      !_rateLimit.tryConsume(RateLimitPolicy::ActionKind::Cancel,
                             _clock.nowNs().raw()))
  {
    if (live != nullptr)
    {
      emitEvent(OrderEventStatus::REJECTED_RATE_LIMIT, *live);
    }
    return;
  }
  if (live == nullptr)
  {
    return;
  }

  const PendingSubmission* inFlight = findInFlight(orderId);
  if (_cancelAckDist.medianNs() <= 0 && inFlight == nullptr)
  {
    finishOrder(*live, OrderEventStatus::CANCELED);
    return;
  }
  // The order stays where it is until the ack, so it can still fill in the
  // race window. The cancel of an order on its way to the venue reaches it
  // after the order does.
  int64_t ackAtNs = _clock.nowNs().raw() + sampleAck(_cancelAckDist);
  if (inFlight != nullptr)
  {
    ackAtNs = std::max(ackAtNs, inFlight->ackAtNs);
  }
  _pendingCancels.push_back({.orderId = orderId, .ackAtNs = ackAtNs, .seq = ++_requestSeq});
  emitEvent(OrderEventStatus::PENDING_CANCEL, *live);
}

void SimulatedExecutor::cancelAllOrders(SymbolId symbol)
{
  prepareRequest();

  // Orders still held for the next bar's open are part of "all orders" as far
  // as the strategy is concerned -- it submitted them and never got them back.
  std::vector<Order> unsent;
  std::erase_if(_heldBarOrders, [&](const Order& order)
                {
                  if (order.symbol != symbol)
                  {
                    return false;
                  }
                  unsent.push_back(order);
                  return true; });

  std::vector<OrderId> ready;
  std::vector<OrderId> waiting;
  const auto collect = [&](const Order& order)
  {
    if (order.symbol == symbol)
    {
      (heldBack(BufferedAction::CANCEL, order.id) ? waiting : ready).push_back(order.id);
    }
  };
  std::ranges::for_each(_pending_orders, collect);
  std::ranges::for_each(_conditional_orders, collect);
  std::ranges::for_each(_pendingSubmissions, collect, &PendingSubmission::order);
  for (const Order* order : _betweenBooks)
  {
    collect(*order);
  }
  for (const BufferedRequest& held : _outageBuffer)
  {
    if (held.action == BufferedAction::SUBMIT)
    {
      collect(held.order);
    }
  }
  ++_requestSeq;
  for (const OrderId id : waiting)
  {
    _outageBuffer.push_back(
        {.action = BufferedAction::CANCEL, .oldOrderId = id, .cancelAll = _requestSeq});
  }
  sendCancelAll(ready, std::move(unsent));
}

void SimulatedExecutor::sendCancelAll(const std::vector<OrderId>& orderIds,
                                      std::vector<Order> cancelled)
{
  std::vector<OrderId> acknowledged;
  if (_cancelAckDist.medianNs() > 0)
  {
    acknowledged = orderIds;
  }
  else
  {
    // Looked up in one pass over the books instead of one for each order.
    std::vector<std::pair<OrderId, const Order*>> working;
    working.reserve(_pending_orders.size() + _conditional_orders.size());
    const auto collect = [&](const Order& order)
    { working.emplace_back(order.id, &order); };
    std::ranges::for_each(_pending_orders, collect);
    std::ranges::for_each(_conditional_orders, collect);
    std::ranges::sort(working);
    for (const OrderId id : orderIds)
    {
      const auto it =
          std::ranges::lower_bound(working, id, {}, &std::pair<OrderId, const Order*>::first);
      if (it != working.end() && it->first == id)
      {
        cancelled.push_back(*it->second);
      }
      else
      {
        acknowledged.push_back(id);
      }
    }
  }
  finishOrders(cancelled, OrderEventStatus::CANCELED);
  for (const OrderId id : acknowledged)
  {
    sendCancel(id, /*counted=*/false);
  }
}

void SimulatedExecutor::replaceOrder(OrderId oldOrderId, const Order& newOrder)
{
  prepareRequest();
  if (refusesReplacement(oldOrderId, newOrder))
  {
    return;
  }

  // Replacing an order that is still held for the next bar's open rewrites it
  // in place: the venue never saw the original, so there is nothing to cancel
  // and the replacement inherits its place in the hold list.
  const auto unsent = std::ranges::find(_heldBarOrders, oldOrderId, &Order::id);
  if (unsent != _heldBarOrders.end())
  {
    const Order old = std::exchange(*unsent, newOrder);
    renameOrder(old.id, newOrder.id);
    emitReplacement(OrderEventStatus::REPLACED, old, newOrder);
    return;
  }

  if (heldBack(BufferedAction::REPLACE, oldOrderId))
  {
    _outageBuffer.push_back(
        {.action = BufferedAction::REPLACE, .order = newOrder, .oldOrderId = oldOrderId});
    return;
  }
  sendReplace(oldOrderId, newOrder, Quantity{});
}

bool SimulatedExecutor::refusesReplacement(OrderId oldOrderId, const Order& newOrder)
{
  // An off-tick or off-lot replacement is refused and the original order stays
  // as it was.
  const int64_t tickRaw = orderTickRaw(newOrder.symbol);
  const char* why = offTickReason(newOrder, tickRaw);
  // A trailing stop is placed with an offset and no trigger; a replacement
  // may name one, and it has to sit on the grid like any other trigger.
  if (why == nullptr && newOrder.type == OrderType::TRAILING_STOP && tickRaw > 0 &&
      newOrder.triggerPrice.raw() % tickRaw != 0)
  {
    why = kRejectTriggerOffTick;
  }
  if (why == nullptr)
  {
    why = offLotReason(newOrder, orderLotRaw(newOrder.symbol));
  }
  if (why == nullptr)
  {
    return false;
  }
  const Order* old = findOrder(oldOrderId);
  if (old == nullptr)
  {
    old = findLiveOrder(oldOrderId);
  }
  emitReplaceRejected(old != nullptr ? *old : underId(oldOrderId, newOrder), newOrder, why);
  return true;
}

void SimulatedExecutor::sendReplace(OrderId oldOrderId, const Order& newOrder,
                                    Quantity filledSince)
{
  // The order rests in the book, still waits on its trigger, or is on its way
  // to the venue. Anything else -- an id never seen, an order already filled
  // or cancelled -- is refused, so the caller hears that nothing changed.
  const Order* live = findLiveOrder(oldOrderId);
  if (live == nullptr)
  {
    emitReplaceRejected(underId(oldOrderId, newOrder), newOrder, kRejectUnknownOrder);
    return;
  }
  const bool untriggered =
      findPendingOrder(oldOrderId) == nullptr && isConditionalOrder(live->type);
  // A stop stays a stop: its trigger bookkeeping follows its type.
  if (untriggered && newOrder.type != live->type)
  {
    emitReplaceRejected(*live, newOrder, kRejectReplaceChangesType);
    return;
  }

  if (_hasRateLimit &&
      !_rateLimit.tryConsume(RateLimitPolicy::ActionKind::Replace,
                             _clock.nowNs().raw()))
  {
    emitEvent(OrderEventStatus::REJECTED_RATE_LIMIT, *live);
    return;
  }

  PendingReplace replace{.orderId = oldOrderId,
                         .newOrder = newOrder,
                         .untriggered = untriggered,
                         .filledSince = filledSince};
  const PendingSubmission* inFlight = findInFlight(oldOrderId);
  if (_replaceAckDist.medianNs() <= 0 && inFlight == nullptr)
  {
    applyReplace(replace, /*acknowledged=*/false);
    return;
  }
  // The original stays in force until the ack, and can still fill or trigger
  // in the race window.
  replace.ackAtNs = _clock.nowNs().raw() + sampleAck(_replaceAckDist);
  if (inFlight != nullptr)
  {
    replace.ackAtNs = std::max(replace.ackAtNs, inFlight->ackAtNs);
  }
  replace.seq = ++_requestSeq;
  _pendingReplaces.push_back(replace);
  emitReplacement(OrderEventStatus::REPLACE_SUBMITTED, *live, newOrder);
}

void SimulatedExecutor::applyReplace(const PendingReplace& replace, bool acknowledged)
{
  const OrderId id = replace.orderId;
  const auto working = [&]
  { return replace.untriggered ? findConditionalOrder(id) : findPendingOrder(id); };

  Order* live = working();
  if (live == nullptr)
  {
    // It triggered inside the window. The replacement was written for an
    // order still waiting on its trigger, so it is refused and the triggered
    // order works on as placed.
    if (const Order* fired = findPendingOrder(id); fired != nullptr)
    {
      emitReplaceRejected(*fired, replace.newOrder, kRejectLateReplaceAfterTrigger);
    }
    return;
  }
  if (acknowledged)
  {
    emitReplacement(OrderEventStatus::REPLACE_ACCEPTED, *live, replace.newOrder);
    // The callback may have re-entered and moved the books: look again.
    live = working();
    if (live == nullptr)
    {
      return;
    }
  }

  const Order old = *live;
  Order next = replace.newOrder;
  next.createdAt = old.createdAt;
  // What the original filled since the replace was asked for is not left to
  // work any more.
  next.filledQuantity = replace.filledSince;

  if (replace.untriggered)
  {
    *live = next;
    noteExpiry(next);
    renameOrder(id, next.id);
    if (next.type == OrderType::TRAILING_STOP && !next.triggerPrice.isZero())
    {
      // Its trigger lives in the trailing state.
      for (auto& [trailingId, trailing] : _trailing_states)
      {
        if (trailingId == next.id)
        {
          trailing.currentTrigger = next.triggerPrice;
        }
      }
    }
    emitReplacement(OrderEventStatus::REPLACED, old, next);
    return;
  }

  const auto oldIceberg = _iceberg.find(id);
  const bool wasIceberg = oldIceberg != _iceberg.end();
  const int64_t oldLeftRaw = old.quantity.raw() - old.filledQuantity.raw();
  const int64_t oldShownRaw = exposedRaw(old);
  const int64_t oldSliceRaw = wasIceberg ? oldIceberg->second.visibleRaw : oldLeftRaw;

  const bool isIceberg =
      next.type == OrderType::ICEBERG || (wasIceberg && fillsAsLimit(next.type));
  if (next.type == OrderType::ICEBERG)
  {
    next.type = OrderType::LIMIT;
  }
  const int64_t leftRaw = next.quantity.raw() - next.filledQuantity.raw();
  const int64_t visibleRaw =
      next.visibleQuantity.raw() > 0 ? next.visibleQuantity.raw() : leftRaw;
  const int64_t sliceRaw = isIceberg ? std::min(visibleRaw, leftRaw) : leftRaw;

  // The order keeps its place in the queue while it only gets smaller.
  const bool keepsPlace =
      next.symbol == old.symbol && next.side == old.side && next.price == old.price &&
      next.timeInForce == old.timeInForce &&
      (next.type == old.type || (fillsAsLimit(next.type) && fillsAsLimit(old.type))) &&
      leftRaw > 0 && leftRaw <= oldLeftRaw && sliceRaw <= oldSliceRaw;
  if (keepsPlace)
  {
    const int64_t shownRaw = std::min(oldShownRaw, sliceRaw);
    renameOrder(id, next.id);
    if (isIceberg)
    {
      IcebergState& iceberg = _iceberg[next.id];
      iceberg.hiddenRaw = leftRaw - shownRaw;
      iceberg.visibleRaw = visibleRaw;
      if (!wasIceberg)
      {
        iceberg.refreshLatencyNs = _icebergRefreshLatencyNs;
      }
    }
    if (shownRaw < oldShownRaw)
    {
      _queueTracker.resizeOrder(next.id, Quantity::fromRaw(shownRaw));
    }
    *live = next;
    noteExpiry(next);
    emitReplacement(OrderEventStatus::REPLACED, old, next);
    return;
  }

  // Anything else goes to the venue as a new order would: it can cross, it can
  // be refused, and it joins the queue at the back.
  detach(id);
  renameOrder(id, next.id);
  if (leftRaw <= 0)
  {
    emitReplacement(OrderEventStatus::REPLACED, old, next);
    finishOrder(next, OrderEventStatus::CANCELED);
    return;
  }
  if (isIceberg)
  {
    _iceberg[next.id] = IcebergState{.hiddenRaw = leftRaw - sliceRaw,
                                     .visibleRaw = visibleRaw,
                                     .refreshLatencyNs = _icebergRefreshLatencyNs};
  }
  {
    const BetweenBooks between{_betweenBooks, next};
    emitReplacement(OrderEventStatus::REPLACED, old, next);
  }
  placeOrder(next, Arrival::REPLACED, acknowledged ? replace.ackAtNs : _clock.nowNs().raw(),
             isConditionalOrder(next.type) && next.type != old.type);
  releaseHeldRequests();
}

void SimulatedExecutor::detach(OrderId orderId)
{
  const auto isIt = [&](const Order& order)
  { return order.id == orderId; };
  std::erase_if(_pending_orders, isIt);
  std::erase_if(_conditional_orders, isIt);
  std::erase_if(_trailing_states, [&](const auto& state)
                { return state.first == orderId; });
  _queueTracker.removeOrder(orderId);
  _lastEmittedQueueAheadRaw.erase(orderId);
  _lastEmittedMarketPosition.erase(orderId);
  _iceberg.erase(orderId);
}

void SimulatedExecutor::dropRequestsAbout(OrderId orderId)
{
  std::erase_if(_pendingCancels, [&](const PendingCancel& cancel)
                { return cancel.orderId == orderId; });
  std::erase_if(_pendingReplaces, [&](const PendingReplace& replace)
                { return replace.orderId == orderId; });
}

void SimulatedExecutor::renameOrder(OrderId from, OrderId to)
{
  if (from == to)
  {
    return;
  }
  const auto move = [&](auto& byId)
  {
    if (auto node = byId.extract(from))
    {
      byId.insert_or_assign(to, std::move(node.mapped()));
    }
  };
  move(_orderTimestamps);
  move(_iceberg);
  move(_lastEmittedQueueAheadRaw);
  move(_lastEmittedMarketPosition);
  _queueTracker.renameOrder(from, to);
  const auto rename = [&](OrderId& id)
  { id = id == from ? to : id; };
  for (PendingCancel& cancel : _pendingCancels)
  {
    rename(cancel.orderId);
  }
  for (PendingReplace& replace : _pendingReplaces)
  {
    rename(replace.orderId);
  }
  for (BufferedRequest& held : _outageBuffer)
  {
    rename(held.oldOrderId);
  }
  for (auto& [id, trailing] : _trailing_states)
  {
    rename(id);
  }
  _compositeLogic.renameOrder(from, to);
  if (const auto leg = _legToBracket.find(from); leg != _legToBracket.end())
  {
    const uint64_t bracketId = leg->second;
    _legToBracket.erase(leg);
    _legToBracket[to] = bracketId;
    BracketStatus& bracket = _brackets[bracketId];
    rename(bracket.entryOrderId);
    rename(bracket.tpOrderId);
    rename(bracket.stopOrderId);
  }
}

void SimulatedExecutor::finishOrder(Order order, OrderEventStatus status)
{
  finishOrders({&order, 1}, status);
}

void SimulatedExecutor::finishOrders(std::span<const Order> orders, OrderEventStatus status)
{
  // Everything is off the venue before the first event goes out: an event
  // re-enters the executor, and a strategy that cancels all of its orders
  // must not find some of them still working.
  if (orders.size() > 1)
  {
    // The books in one pass instead of one for each order.
    std::vector<OrderId> ids;
    ids.reserve(orders.size());
    std::ranges::transform(orders, std::back_inserter(ids), &Order::id);
    std::ranges::sort(ids);
    const auto finished = [&](const Order& order)
    { return std::ranges::binary_search(ids, order.id); };
    std::erase_if(_pending_orders, finished);
    std::erase_if(_conditional_orders, finished);
  }
  for (const Order& order : orders)
  {
    detach(order.id);
    dropRequestsAbout(order.id);
  }
  for (const Order& order : orders)
  {
    emitEvent(status, order);
    _linkedCancel = true;
    _compositeLogic.onOrderCanceled(order);
    _linkedCancel = false;
  }
}

const Order* SimulatedExecutor::findLiveOrder(OrderId orderId)
{
  if (const Order* order = findPendingOrder(orderId))
  {
    return order;
  }
  if (const Order* order = findConditionalOrder(orderId))
  {
    return order;
  }
  const PendingSubmission* inFlight = findInFlight(orderId);
  return inFlight != nullptr ? &inFlight->order : nullptr;
}

const SimulatedExecutor::PendingSubmission* SimulatedExecutor::findInFlight(OrderId orderId) const
{
  for (const PendingSubmission& submission : _pendingSubmissions)
  {
    if (submission.order.id == orderId)
    {
      return &submission;
    }
  }
  return nullptr;
}

void SimulatedExecutor::settle()
{
  const int64_t now = _clock.nowNs().raw();
  deliverAcks(now);
  expireOrders(now);
  if (!_outageBuffer.empty())
  {
    releaseHeldRequests();
    expireOrders(now);
  }
  if (!_iceberg.empty())
  {
    std::ranges::for_each(_pending_orders, [&](const Order& order)
                          { maybeRefreshIceberg(order); });
  }
}

void SimulatedExecutor::deliverAcks(int64_t untilNs)
{
  if (_pendingSubmissions.empty() && _pendingCancels.empty() && _pendingReplaces.empty())
  {
    return;
  }
  // A request made by a callback on the way meets the next event.
  std::vector<std::pair<int64_t, uint64_t>> due;
  const auto collect = [&](const auto& ack)
  {
    if (ack.ackAtNs <= untilNs)
    {
      due.emplace_back(ack.ackAtNs, ack.seq);
    }
  };
  std::ranges::for_each(_pendingSubmissions, collect);
  std::ranges::for_each(_pendingCancels, collect);
  std::ranges::for_each(_pendingReplaces, collect);
  std::ranges::sort(due);

  const InTurn turn{_inTurn};
  for (const auto& [ackAtNs, seq] : due)
  {
    // An order that ran out before the venue saw the request is gone by then,
    // and so is the request.
    expireOrders(ackAtNs - 1);
    const auto take = [&]<typename Ack>(std::deque<Ack>& acks) -> std::optional<Ack>
    {
      const auto it = std::ranges::lower_bound(acks, seq, {}, &Ack::seq);
      if (it == acks.end() || it->seq != seq)
      {
        return std::nullopt;
      }
      std::optional<Ack> ack = std::move(*it);
      acks.erase(it);
      return ack;
    };
    if (const auto submission = take(_pendingSubmissions))
    {
      finishSubmission(submission->order, ackAtNs);
    }
    else if (const auto cancel = take(_pendingCancels))
    {
      if (const Order* live = findLiveOrder(cancel->orderId))
      {
        finishOrder(*live, OrderEventStatus::CANCELED);
      }
    }
    else if (const auto replace = take(_pendingReplaces))
    {
      applyReplace(*replace, /*acknowledged=*/true);
    }
  }
}

void SimulatedExecutor::noteExpiry(const Order& order)
{
  if (order.timeInForce == TimeInForce::GTD && order.expiresAfter.has_value())
  {
    _firstExpiryNs = std::min<int64_t>(_firstExpiryNs,
                                       order.expiresAfter->time_since_epoch().count());
  }
}

bool SimulatedExecutor::expireOrders(int64_t untilNs)
{
  if (untilNs < _firstExpiryNs)
  {
    return false;
  }
  _firstExpiryNs = std::numeric_limits<int64_t>::max();
  std::vector<Order> expired;
  const auto collect = [&](const Order& order)
  {
    if (ranOut(order, untilNs))
    {
      expired.push_back(order);
    }
    else
    {
      noteExpiry(order);
    }
  };
  std::ranges::for_each(_pending_orders, collect);
  std::ranges::for_each(_conditional_orders, collect);
  finishOrders(expired, OrderEventStatus::EXPIRED);
  return !expired.empty();
}

int64_t SimulatedExecutor::sampleAck(LatencyDistribution& distribution)
{
  if (distribution.medianNs() <= 0)
  {
    return 0;
  }
  const int64_t base = distribution.sample(_cancelAckRng);
  const double slower = _venue ? _venue->latencyMultiplier(_clock.nowNs().raw()) : 1.0;
  return slower > 1.0 ? static_cast<int64_t>(static_cast<double>(base) * slower) : base;
}

int64_t SimulatedExecutor::sampleOrderLatency()
{
  if (!_latency)
  {
    return 0;
  }
  return std::max<int64_t>(0, _latency->orderDelay());
}

void SimulatedExecutor::submitOCO(const OCOParams& params)
{
  _compositeLogic.registerOCO(params.order1.id, params.order2.id);
  submitOrder(params.order1);
  // The first leg can end before the call returns.
  if (_compositeLogic.isLinked(params.order2.id))
  {
    submitOrder(params.order2);
  }
  else
  {
    finishOrder(params.order2, OrderEventStatus::CANCELED);
  }
}

namespace
{
Order legToOrder(const BracketLeg& leg, OrderId id, SymbolId symbol, Quantity qty)
{
  Order o;
  o.id = id;
  o.side = leg.side;
  o.type = leg.type;
  o.price = leg.price;
  o.triggerPrice = leg.triggerPrice;
  o.quantity = qty;
  o.symbol = symbol;
  return o;
}
}  // namespace

void SimulatedExecutor::submitBracket(const BracketOrder& bracket)
{
  const OrderId entryId = bracket.bracketId * 3 + 0;
  const OrderId tpId = bracket.bracketId * 3 + 1;
  const OrderId stopId = bracket.bracketId * 3 + 2;

  BracketStatus st;
  st.bracketId = bracket.bracketId;
  st.state = BracketState::PENDING_ENTRY;
  st.entryOrderId = entryId;
  st.tpOrderId = tpId;
  st.stopOrderId = stopId;
  _brackets[bracket.bracketId] = st;
  _bracketTemplates[bracket.bracketId] = bracket;
  _legToBracket[entryId] = bracket.bracketId;

  submitOrder(legToOrder(bracket.entry, entryId, bracket.symbol,
                         bracket.entry.quantity));
}

void SimulatedExecutor::cancelBracket(uint64_t bracketId)
{
  auto it = _brackets.find(bracketId);
  if (it == _brackets.end())
  {
    return;
  }
  const auto& st = it->second;
  // Cancel every leg that is still resting in the book.
  if (st.state == BracketState::PENDING_ENTRY)
  {
    cancelOrder(st.entryOrderId);
  }
  if (st.state == BracketState::ENTRY_FILLED)
  {
    cancelOrder(st.tpOrderId);
    cancelOrder(st.stopOrderId);
  }
  // ENTRY_FILLED → TP_FILLED/STOP_FILLED transitions already cancel the sibling.
  it->second.state = BracketState::CANCELED;
  _legToBracket.erase(st.entryOrderId);
  _legToBracket.erase(st.tpOrderId);
  _legToBracket.erase(st.stopOrderId);
  _bracketTemplates.erase(bracketId);
}

BracketStatus SimulatedExecutor::bracketStatus(uint64_t bracketId) const
{
  auto it = _brackets.find(bracketId);
  return it == _brackets.end() ? BracketStatus{} : it->second;
}

void SimulatedExecutor::armBracket(BracketStatus& st, const BracketOrder& tpl)
{
  st.state = BracketState::ENTRY_FILLED;
  _legToBracket[st.tpOrderId] = st.bracketId;
  _legToBracket[st.stopOrderId] = st.bracketId;
  submitOrder(legToOrder(tpl.takeProfit, st.tpOrderId, tpl.symbol, st.entryFilled));
  const Order stop = legToOrder(tpl.stop, st.stopOrderId, tpl.symbol, st.entryFilled);
  // The take-profit can end the bracket before the call returns.
  if (st.state == BracketState::ENTRY_FILLED)
  {
    submitOrder(stop);
  }
  else
  {
    finishOrder(stop, OrderEventStatus::CANCELED);
  }
}

void SimulatedExecutor::onBracketFillEvent(const Order& filledOrder)
{
  auto legIt = _legToBracket.find(filledOrder.id);
  if (legIt == _legToBracket.end())
  {
    return;
  }
  const uint64_t bracketId = legIt->second;
  auto stIt = _brackets.find(bracketId);
  auto tplIt = _bracketTemplates.find(bracketId);
  if (stIt == _brackets.end() || tplIt == _bracketTemplates.end())
  {
    return;
  }
  auto& st = stIt->second;
  // A copy: an event of the legs below may cancel the bracket.
  const BracketOrder tpl = tplIt->second;

  if (filledOrder.id == st.entryOrderId)
  {
    const bool entryFullyFilled =
        filledOrder.filledQuantity.raw() >= filledOrder.quantity.raw();

    if (_bracketArmMode == BracketArmMode::OnFullFill)
    {
      if (st.state != BracketState::PENDING_ENTRY || !entryFullyFilled)
      {
        return;
      }
      // Entry fully filled: submit TP + stop scaled to the actual
      // entry fill quantity.
      st.entryFilled = filledOrder.filledQuantity;
      armBracket(st, tpl);
      return;
    }

    // OnPartialFill mode: arm / resize children incrementally
    // on every partial fill.
    if (st.state == BracketState::PENDING_ENTRY)
    {
      // First fill (partial or full): arm both children at the
      // current entry-fill quantity.
      st.entryFilled = filledOrder.filledQuantity;
      armBracket(st, tpl);
      return;
    }
    if (st.state == BracketState::ENTRY_FILLED &&
        filledOrder.filledQuantity.raw() > st.entryFilled.raw())
    {
      // Subsequent partial / final fill: resize children to the new
      // entry-fill quantity via replace.
      st.entryFilled = filledOrder.filledQuantity;
      Order tpReplace = legToOrder(tpl.takeProfit, st.tpOrderId,
                                   tpl.symbol, st.entryFilled);
      Order stopReplace = legToOrder(tpl.stop, st.stopOrderId,
                                     tpl.symbol, st.entryFilled);
      replaceOrder(st.tpOrderId, tpReplace);
      replaceOrder(st.stopOrderId, stopReplace);
      return;
    }
    return;
  }

  if (filledOrder.id == st.tpOrderId && st.state == BracketState::ENTRY_FILLED)
  {
    st.state = BracketState::TP_FILLED;
    _linkedCancel = true;
    cancelOrder(st.stopOrderId);
    return;
  }
  if (filledOrder.id == st.stopOrderId && st.state == BracketState::ENTRY_FILLED)
  {
    st.state = BracketState::STOP_FILLED;
    _linkedCancel = true;
    cancelOrder(st.tpOrderId);
    return;
  }
}

void SimulatedExecutor::setVenueAvailability(VenueAvailability* availability)
{
  _venue = availability;
  _venueFollowed = false;
  _venueSeenNs.reset();
  if (_marketSeen)
  {
    _venueSeenNs = _clock.nowNs().raw();
  }
}

void SimulatedExecutor::followVenue(bool marketEvent)
{
  if (!_venue)
  {
    return;
  }
  const int64_t now = _clock.nowNs().raw();
  if (marketEvent)
  {
    _venue->observe(now);
  }
  if (!_venueSeenNs)
  {
    // The clock can stand anywhere before the first event of the market, so
    // the outages up to then are not looked at.
    if (!marketEvent)
    {
      return;
    }
    _venueSeenNs = now;
  }
  // Requests that wait go out after all of this.
  const InTurn turn{_inTurn};
  const auto applyActive = [&](int64_t atNs, bool begins)
  {
    if (const VenueAvailability::Outage* outage = _venue->activeOutage(atNs);
        outage != nullptr && outage->takesVenueDown())
    {
      const VenueAvailability::Outage active = *outage;
      applyOutagePolicy(active, std::min(now, active.endNs), begins);
    }
  };
  if (!std::exchange(_venueFollowed, true))
  {
    applyActive(*_venueSeenNs, /*begins=*/true);
  }
  if (now > *_venueSeenNs)
  {
    const auto transitions = _venue->transitions(*_venueSeenNs, now);
    _venueSeenNs = now;
    for (const VenueAvailability::Transition& change : transitions)
    {
      if (!change.outage.takesVenueDown())
      {
        continue;
      }
      if (change.starts && _venue->isUp(change.atNs - 1))
      {
        deliverAcks(change.atNs);
        expireOrders(change.atNs);
      }
      applyOutagePolicy(change.outage, std::min(now, change.outage.endNs), change.starts);
    }
  }
  applyActive(now, /*begins=*/false);
}

void SimulatedExecutor::applyOutagePolicy(const VenueAvailability::Outage& outage,
                                          int64_t untilNs, bool begins)
{
  const bool cancelsAll = outage.policy == OnOutage::CANCEL_ALL && begins;
  const bool expires = outage.policy == OnOutage::EXPIRE_GTC_AFTER && outage.gtcTtlNs > 0;
  if (!cancelsAll && !expires)
  {
    return;
  }
  std::vector<Order> dropped;
  const auto collect = [&](const Order& order)
  {
    const int64_t createdNs = lrvxNsToUnixNs(order.createdAt.time_since_epoch().count());
    if (cancelsAll || untilNs - createdNs >= outage.gtcTtlNs)
    {
      dropped.push_back(order);
    }
  };
  std::ranges::for_each(_pending_orders, collect);
  std::ranges::for_each(_conditional_orders, collect);
  finishOrders(dropped, OrderEventStatus::CANCELED);
}

bool SimulatedExecutor::feedAllowed(bool (VenueAvailability::*gate)(int64_t))
{
  _marketSeen = true;
  if (!_venue)
  {
    return true;
  }
  followVenue(/*marketEvent=*/true);
  const int64_t now = _clock.nowNs().raw();
  if ((_venue->*gate)(now))
  {
    return true;
  }
  // The feed is out but the venue is not: it goes on answering requests.
  if (_venue->isUp(now))
  {
    settle();
  }
  return false;
}

void SimulatedExecutor::onBookUpdate(SymbolId symbol, const std::pmr::vector<BookLevel>& bids,
                                     const std::pmr::vector<BookLevel>& asks)
{
  if (!feedAllowed(&VenueAvailability::bookUpdatesAllowed))
  {
    return;
  }
  MarketState& state = getMarketState(symbol);

  state.hasBid = !bids.empty();
  state.hasAsk = !asks.empty();
  if (state.hasBid)
  {
    state.bestBidRaw = bids[0].price.raw();
    state.bestBidQtyRaw = bids[0].quantity.raw();
  }
  if (state.hasAsk)
  {
    state.bestAskRaw = asks[0].price.raw();
    state.bestAskQtyRaw = asks[0].quantity.raw();
  }

  // Snapshot the visible ladder. Takers eat it, so it is replaced wholesale on
  // every update: what an order consumed is restored by the next book event,
  // which is the venue reporting the level again.
  {
    DepthLadder& ladder = _ladders[symbol];
    ladder.bids.clear();
    ladder.asks.clear();
    ladder.bids.reserve(bids.size());
    ladder.asks.reserve(asks.size());
    for (const auto& lvl : bids)
    {
      if (lvl.quantity.raw() > 0)
      {
        ladder.bids.emplace_back(lvl.price.raw(), lvl.quantity.raw());
      }
    }
    for (const auto& lvl : asks)
    {
      if (lvl.quantity.raw() > 0)
      {
        ladder.asks.emplace_back(lvl.price.raw(), lvl.quantity.raw());
      }
    }
  }

  if (_queueTracker.enabled())
  {
    // First update every level present in the snapshot.
    for (const auto& lvl : bids)
    {
      _queueTracker.onLevelUpdate(symbol, Side::BUY, lvl.price, lvl.quantity);
    }
    for (const auto& lvl : asks)
    {
      _queueTracker.onLevelUpdate(symbol, Side::SELL, lvl.price, lvl.quantity);
    }
    // Then zero-out any tracked level that disappeared from the snapshot.
    // Book providers usually drop empty levels rather than reporting qty=0;
    // without this pass, our queue tracker would keep stale `level.totalQty`
    // values for those levels and LevelEmpty would never fire.
    std::vector<Price> trackedBids;
    _queueTracker.trackedPrices(symbol, Side::BUY, trackedBids);
    for (const Price& p : trackedBids)
    {
      bool present = false;
      for (const auto& lvl : bids)
      {
        if (lvl.price.raw() == p.raw())
        {
          present = true;
          break;
        }
      }
      if (!present)
      {
        _queueTracker.onLevelUpdate(symbol, Side::BUY, p, Quantity::fromRaw(0));
      }
    }
    std::vector<Price> trackedAsks;
    _queueTracker.trackedPrices(symbol, Side::SELL, trackedAsks);
    for (const Price& p : trackedAsks)
    {
      bool present = false;
      for (const auto& lvl : asks)
      {
        if (lvl.price.raw() == p.raw())
        {
          present = true;
          break;
        }
      }
      if (!present)
      {
        _queueTracker.onLevelUpdate(symbol, Side::SELL, p, Quantity::fromRaw(0));
      }
    }
    maybeEmitQueuePositionChanges();
  }
  maybeEmitMarketPositionChanges();

  settle();
  processPendingOrders(symbol);
  processConditionalOrders(symbol);
}

void SimulatedExecutor::onTopOfBook(SymbolId symbol, const std::pmr::vector<BookLevel>& bids,
                                    const std::pmr::vector<BookLevel>& asks)
{
  if (!feedAllowed(&VenueAvailability::bookUpdatesAllowed))
  {
    return;
  }
  MarketState& state = getMarketState(symbol);

  state.hasBid = !bids.empty();
  state.hasAsk = !asks.empty();
  if (state.hasBid)
  {
    state.bestBidRaw = bids[0].price.raw();
    state.bestBidQtyRaw = bids[0].quantity.raw();
  }
  if (state.hasAsk)
  {
    state.bestAskRaw = asks[0].price.raw();
    state.bestAskQtyRaw = asks[0].quantity.raw();
  }

  // Levels more aggressive than the touch are gone, the touch level takes
  // the reported size, deeper ones are not the frame's to update.
  {
    DepthLadder& ladder = _ladders[symbol];
    auto reconcile = [](std::vector<std::pair<int64_t, int64_t>>& levels, bool has,
                        int64_t touchRaw, int64_t touchQtyRaw, bool isBid)
    {
      if (!has)
      {
        levels.clear();
        return;
      }
      size_t gone = 0;
      while (gone < levels.size() && (isBid ? levels[gone].first > touchRaw
                                            : levels[gone].first < touchRaw))
      {
        ++gone;
      }
      if (gone > 0)
      {
        levels.erase(levels.begin(), levels.begin() + static_cast<std::ptrdiff_t>(gone));
      }
      if (!levels.empty() && levels.front().first == touchRaw)
      {
        levels.front().second = touchQtyRaw;
        if (touchQtyRaw == 0)
        {
          levels.erase(levels.begin());
        }
      }
      else if (touchQtyRaw > 0)
      {
        levels.insert(levels.begin(), {touchRaw, touchQtyRaw});
      }
    };
    reconcile(ladder.bids, state.hasBid, state.bestBidRaw, state.bestBidQtyRaw,
              /*isBid=*/true);
    reconcile(ladder.asks, state.hasAsk, state.bestAskRaw, state.bestAskQtyRaw,
              /*isBid=*/false);
  }

  if (_queueTracker.enabled())
  {
    // Same assertion against the tracked queue levels.
    auto sweep = [&](Side side, bool has, int64_t touchRaw, int64_t touchQtyRaw)
    {
      std::vector<Price> tracked;
      _queueTracker.trackedPrices(symbol, side, tracked);
      for (const Price& p : tracked)
      {
        const bool emptied = !has || (side == Side::BUY ? p.raw() > touchRaw
                                                        : p.raw() < touchRaw);
        if (emptied)
        {
          _queueTracker.onLevelUpdate(symbol, side, p, Quantity::fromRaw(0));
        }
      }
      if (has)
      {
        _queueTracker.onLevelUpdate(symbol, side, Price::fromRaw(touchRaw),
                                    Quantity::fromRaw(touchQtyRaw));
      }
    };
    sweep(Side::BUY, state.hasBid, state.bestBidRaw, state.bestBidQtyRaw);
    sweep(Side::SELL, state.hasAsk, state.bestAskRaw, state.bestAskQtyRaw);
    maybeEmitQueuePositionChanges();
  }
  maybeEmitMarketPositionChanges();

  settle();
  processPendingOrders(symbol);
  processConditionalOrders(symbol);
}

void SimulatedExecutor::onTrade(SymbolId symbol, Price price, bool isBuy)
{
  onTrade(symbol, price, Quantity::fromRaw(0), isBuy);
}

void SimulatedExecutor::onTrade(SymbolId symbol, Price price, Quantity qty, bool isBuy)
{
  if (!feedAllowed(&VenueAvailability::tradesAllowed))
  {
    return;
  }
  MarketState& state = getMarketState(symbol);
  state.lastTradeRaw = price.raw();
  state.hasTrade = true;

  // The print meets the book as the acks due by now have left it.
  settle();

  if (_queueTracker.enabled() && qty.raw() > 0)
  {
    fillFromQueue(symbol, price, qty, isBuy ? Side::BUY : Side::SELL);
    _queueTracker.compact();
  }

  maybeEmitQueuePositionChanges();
  maybeEmitMarketPositionChanges();

  processPendingOrders(symbol);
  processConditionalOrders(symbol);
  updateTrailingStops(symbol, price);
}

void SimulatedExecutor::fillFromQueue(SymbolId symbol, Price price, Quantity qty, Side aggressor)
{
  std::vector<std::pair<OrderId, Quantity>> traded;
  _queueTracker.onTrade(symbol, price, qty, aggressor, traded);
  for (const auto& [orderId, fillQty] : traded)
  {
    // Re-resolve on every iteration: a fill callback can submit, cancel or
    // clear orders, which moves the pending-order storage under us. An order
    // it moved to another price is no longer at this one.
    Order* order = findPendingOrder(orderId);
    if (order != nullptr && order->price == price && order->side != aggressor)
    {
      // Our order rested and an aggressive opposite trade walked into it.
      executeFill(*order, price, fillQty, /*isMaker=*/true);
    }
  }
}

void SimulatedExecutor::onBar(SymbolId symbol, Price price)
{
  if (!feedAllowed(&VenueAvailability::isUp))
  {
    return;
  }
  stepBarPrice(symbol, price);
}

void SimulatedExecutor::onBar(SymbolId symbol, Price high, Price low, Price close)
{
  if (!feedAllowed(&VenueAvailability::isUp))
  {
    return;
  }
  // low first (a long's protective stop is tested before its target), then the
  // opposite extreme, then settle at close. Each step runs the full matching
  // pass so wick-triggered stops/TPs fill.
  stepBarPrice(symbol, low);
  stepBarPrice(symbol, high);
  stepBarPrice(symbol, close);
}

void SimulatedExecutor::onBar(SymbolId symbol, Price open, Price high, Price low,
                              Price close)
{
  if (!feedAllowed(&VenueAvailability::isUp))
  {
    return;
  }
  // The open is in the market state before the held orders are released, so an
  // order the previous bar's callback produced trades at this open -- the
  // first price that exists after the strategy could have decided to send it.
  setBarMarketState(symbol, open);
  settle();
  releaseHeldOrders(symbol);
  stepBarPrice(symbol, open);
  stepBarPrice(symbol, low);
  stepBarPrice(symbol, high);
  stepBarPrice(symbol, close);
}

void SimulatedExecutor::releaseHeldOrders(SymbolId symbol)
{
  if (_heldBarOrders.empty() || _barCallbackDepth > 0)
  {
    return;
  }
  // Submitting runs order-event callbacks. Outside a bar callback they add
  // nothing to the list, but they can cancel or replace an order that is still
  // in it.
  for (;;)
  {
    const auto next = std::ranges::find(_heldBarOrders, symbol, &Order::symbol);
    if (next == _heldBarOrders.end())
    {
      return;
    }
    const Order order = std::move(*next);
    _heldBarOrders.erase(next);
    // Full submit path: the order reaches the venue now, so rate limits,
    // reduce-only and self-trade prevention are all evaluated against the
    // state at the open rather than the state the strategy saw.
    submitOrder(order);
  }
}

void SimulatedExecutor::setBarMarketState(SymbolId symbol, Price price)
{
  // A bar reports no depth. Dropping the ladder keeps a stale book from being
  // walked at prices this bar has already left behind: on bar data every size
  // trades at the step price, which is the only thing the bar says.
  _ladders.erase(symbol);

  MarketState& state = getMarketState(symbol);
  const int64_t priceRaw = price.raw();
  state.bestBidRaw = priceRaw;
  state.bestAskRaw = priceRaw;
  state.lastTradeRaw = priceRaw;
  state.hasBid = true;
  state.hasAsk = true;
  state.hasTrade = true;
}

void SimulatedExecutor::driveQueueFromBarStep(SymbolId symbol, Price stepPrice)
{
  if (!_queueTracker.enabled() || _pending_orders.empty())
  {
    return;
  }
  const int64_t stepRaw = stepPrice.raw();

  // One synthetic print per level, not per order: two of our orders resting at
  // the same price are behind the same queue, and printing twice would trade
  // that queue twice. The print is sized to reach the order standing furthest
  // back, so the model still decides how much of it each order gets.
  struct LevelPrint
  {
    Side side{};
    int64_t priceRaw{0};
    int64_t qtyRaw{0};
  };
  std::vector<LevelPrint> prints;

  for (const auto& order : _pending_orders)
  {
    if (order.symbol != symbol || !fillsAsLimit(order.type))
    {
      continue;
    }
    // Strictly through, not merely touched: for the bar to print past the
    // level, everything resting there had to trade. A bar that only reaches
    // the price says nothing about whether our turn in the queue came up.
    const bool tradedThrough = (order.side == Side::BUY) ? (stepRaw < order.price.raw())
                                                         : (stepRaw > order.price.raw());
    if (!tradedThrough)
    {
      continue;
    }
    const int64_t remainingRaw = exposedRaw(order);
    if (remainingRaw <= 0)
    {
      continue;
    }
    const auto snap = _queueTracker.snapshot(order.id);
    if (!snap)
    {
      continue;
    }
    const int64_t reachRaw = snap->ahead.raw() + remainingRaw;

    LevelPrint* existing = nullptr;
    for (auto& lp : prints)
    {
      if (lp.side == order.side && lp.priceRaw == order.price.raw())
      {
        existing = &lp;
        break;
      }
    }
    if (existing == nullptr)
    {
      prints.push_back(LevelPrint{order.side, order.price.raw(), reachRaw});
    }
    else if (reachRaw > existing->qtyRaw)
    {
      existing->qtyRaw = reachRaw;
    }
  }

  for (const LevelPrint& lp : prints)
  {
    // Our resting bid is taken out by a seller, our resting offer by a buyer.
    const Side aggressor = (lp.side == Side::BUY) ? Side::SELL : Side::BUY;
    fillFromQueue(symbol, Price::fromRaw(lp.priceRaw), Quantity::fromRaw(lp.qtyRaw), aggressor);
  }

  if (!prints.empty())
  {
    _queueTracker.compact();
    maybeEmitQueuePositionChanges();
  }
}

void SimulatedExecutor::stepBarPrice(SymbolId symbol, Price price)
{
  setBarMarketState(symbol, price);
  settle();
  // Bar data carries no trade stream, so without this the queue tracker never
  // hears a print and every resting limit sits untouched for the whole run.
  driveQueueFromBarStep(symbol, price);
  processPendingOrders(symbol);
  processConditionalOrders(symbol);
  updateTrailingStops(symbol, price);
}

SimulatedExecutor::MarketState& SimulatedExecutor::getMarketState(SymbolId symbol)
{
  if (symbol < kMaxSymbols) [[likely]]
  {
    return _marketStatesFlat[symbol];
  }

  for (auto& [id, state] : _marketStatesOverflow)
  {
    if (id == symbol)
    {
      return state;
    }
  }
  _marketStatesOverflow.emplace_back(symbol, MarketState{});
  return _marketStatesOverflow.back().second;
}

Price SimulatedExecutor::bestBidPrice(SymbolId symbol) const
{
  if (symbol < kMaxSymbols)
  {
    const auto& s = _marketStatesFlat[symbol];
    return s.hasBid ? Price::fromRaw(s.bestBidRaw) : Price::fromRaw(0);
  }
  for (const auto& [id, s] : _marketStatesOverflow)
  {
    if (id == symbol)
    {
      return s.hasBid ? Price::fromRaw(s.bestBidRaw) : Price::fromRaw(0);
    }
  }
  return Price::fromRaw(0);
}

Price SimulatedExecutor::bestAskPrice(SymbolId symbol) const
{
  if (symbol < kMaxSymbols)
  {
    const auto& s = _marketStatesFlat[symbol];
    return s.hasAsk ? Price::fromRaw(s.bestAskRaw) : Price::fromRaw(0);
  }
  for (const auto& [id, s] : _marketStatesOverflow)
  {
    if (id == symbol)
    {
      return s.hasAsk ? Price::fromRaw(s.bestAskRaw) : Price::fromRaw(0);
    }
  }
  return Price::fromRaw(0);
}

Price SimulatedExecutor::bookMidPrice(SymbolId symbol) const
{
  const Price bid = bestBidPrice(symbol);
  const Price ask = bestAskPrice(symbol);
  if (bid.raw() <= 0 || ask.raw() <= 0)
  {
    return Price::fromRaw(0);
  }
  return Price::fromRaw((bid.raw() + ask.raw()) / 2);
}

Order* SimulatedExecutor::findPendingOrder(OrderId orderId)
{
  for (auto& order : _pending_orders)
  {
    if (order.id == orderId)
    {
      return &order;
    }
  }
  return nullptr;
}

Order* SimulatedExecutor::findConditionalOrder(OrderId orderId)
{
  for (auto& order : _conditional_orders)
  {
    if (order.id == orderId)
    {
      return &order;
    }
  }
  return nullptr;
}

const Order* SimulatedExecutor::findOrder(OrderId orderId) const
{
  for (const auto* book : {&_heldBarOrders, &_pending_orders, &_conditional_orders})
  {
    for (const Order& order : *book)
    {
      if (order.id == orderId)
      {
        return &order;
      }
    }
  }
  return nullptr;
}

std::optional<Order> SimulatedExecutor::orderAsRequested(OrderId orderId) const
{
  const Order* live = findOrder(orderId);
  const Order* latest = live;
  if (latest == nullptr)
  {
    for (const Order* order : _betweenBooks)
    {
      if (order->id == orderId)
      {
        latest = order;
      }
    }
    for (const PendingSubmission& pending : _pendingSubmissions)
    {
      if (pending.order.id == orderId)
      {
        latest = &pending.order;
      }
    }
    for (const BufferedRequest& request : _outageBuffer)
    {
      if (request.action == BufferedAction::SUBMIT && request.order.id == orderId)
      {
        latest = &request.order;
      }
    }
  }
  // A replacement alone does not make an id known: the order it was meant for
  // may be gone, and then the venue refuses it.
  if (latest == nullptr)
  {
    return std::nullopt;
  }
  Quantity filled = latest->filledQuantity;
  // The replacement whose ack comes last is the one that stays.
  std::pair<int64_t, uint64_t> lastAck{std::numeric_limits<int64_t>::min(), 0};
  for (const PendingReplace& pending : _pendingReplaces)
  {
    if (pending.newOrder.id == orderId && std::pair{pending.ackAtNs, pending.seq} >= lastAck)
    {
      lastAck = {pending.ackAtNs, pending.seq};
      latest = &pending.newOrder;
      filled = pending.filledSince;
    }
  }
  for (const BufferedRequest& request : _outageBuffer)
  {
    if (request.action == BufferedAction::REPLACE && request.order.id == orderId)
    {
      latest = &request.order;
      filled = request.filledSince;
    }
  }
  Order order = *latest;
  order.filledQuantity = filled;
  if (latest == live && order.type == OrderType::TRAILING_STOP)
  {
    // The trigger moves as the order trails; the order keeps what was asked.
    for (const auto& [id, trailing] : _trailing_states)
    {
      if (id == orderId)
      {
        order.triggerPrice = trailing.currentTrigger;
      }
    }
  }
  return order;
}

void SimulatedExecutor::countFillForRequests(OrderId orderId, Quantity fill)
{
  for (PendingReplace& pending : _pendingReplaces)
  {
    if (pending.orderId == orderId)
    {
      pending.filledSince += fill;
    }
  }
  for (BufferedRequest& request : _outageBuffer)
  {
    if (request.action == BufferedAction::REPLACE && request.oldOrderId == orderId)
    {
      request.filledSince += fill;
    }
  }
}

SimulatedExecutor::DepthLadder* SimulatedExecutor::findLadder(SymbolId symbol)
{
  auto it = _ladders.find(symbol);
  return it == _ladders.end() ? nullptr : &it->second;
}

SimulatedExecutor::LadderWalk SimulatedExecutor::consumeLadder(SymbolId symbol, Side side,
                                                               int64_t qtyRaw,
                                                               int64_t limitPriceRaw)
{
  LadderWalk walk;
  DepthLadder* ladder = findLadder(symbol);
  if (ladder == nullptr)
  {
    return walk;
  }
  auto& levels = (side == Side::BUY) ? ladder->asks : ladder->bids;
  if (levels.empty())
  {
    return walk;
  }
  walk.walked = true;

  int64_t left = qtyRaw;
  size_t emptied = 0;
  for (auto& [priceRaw, levelQtyRaw] : levels)
  {
    if (left <= 0)
    {
      break;
    }
    // A limit order stops where its own price stops; a market order (limit 0)
    // keeps walking down the ladder.
    if (limitPriceRaw != 0)
    {
      const bool eligible = (side == Side::BUY) ? (priceRaw <= limitPriceRaw)
                                                : (priceRaw >= limitPriceRaw);
      if (!eligible)
      {
        break;
      }
    }
    const int64_t take = std::min(left, levelQtyRaw);
    if (take > 0)
    {
      // Notional through the fixed-point helpers, not doubles: a raw price
      // times a raw quantity is a 1e16-scaled product that only the widened
      // Quantity * Price -> Volume path carries without wrapping.
      walk.notional = walk.notional + (Quantity::fromRaw(take) * Price::fromRaw(priceRaw));
      walk.takenRaw += take;
      walk.worstPriceRaw = priceRaw;
      ++walk.levels;
      left -= take;
      levelQtyRaw -= take;
    }
    if (levelQtyRaw == 0)
    {
      ++emptied;
    }
  }

  if (emptied > 0)
  {
    levels.erase(levels.begin(), levels.begin() + static_cast<std::ptrdiff_t>(emptied));
  }

  // Republish the touch the walk left behind. The market state and the ladder
  // have to agree, or the next order's crossing check would be answered by a
  // level that is no longer there.
  MarketState& state = getMarketState(symbol);
  const bool empty = levels.empty();
  if (side == Side::BUY)
  {
    state.hasAsk = !empty;
    state.bestAskRaw = empty ? 0 : levels.front().first;
    state.bestAskQtyRaw = empty ? 0 : levels.front().second;
  }
  else
  {
    state.hasBid = !empty;
    state.bestBidRaw = empty ? 0 : levels.front().first;
    state.bestBidQtyRaw = empty ? 0 : levels.front().second;
  }
  return walk;
}

bool SimulatedExecutor::tryFillOrder(Order& order, bool resting, int64_t triggerBoundRaw)
{
  const MarketState& state = getMarketState(order.symbol);
  int64_t fillPriceRaw = 0;
  int64_t levelQtyRaw = 0;
  bool canFill = false;

  if (fillsAsMarket(order.type))
  {
    if (order.side == Side::BUY && state.hasAsk)
    {
      fillPriceRaw = state.bestAskRaw;
      levelQtyRaw = state.bestAskQtyRaw;
      canFill = true;
    }
    else if (order.side == Side::SELL && state.hasBid)
    {
      fillPriceRaw = state.bestBidRaw;
      levelQtyRaw = state.bestBidQtyRaw;
      canFill = true;
    }
    else if (state.hasTrade)
    {
      fillPriceRaw = state.lastTradeRaw;
      canFill = true;
    }
  }
  else
  {
    const int64_t orderPriceRaw = order.price.raw();
    if (order.side == Side::BUY && state.hasAsk && orderPriceRaw >= state.bestAskRaw)
    {
      fillPriceRaw = state.bestAskRaw;
      levelQtyRaw = state.bestAskQtyRaw;
      canFill = true;
    }
    else if (order.side == Side::SELL && state.hasBid && orderPriceRaw <= state.bestBidRaw)
    {
      fillPriceRaw = state.bestBidRaw;
      levelQtyRaw = state.bestBidQtyRaw;
      canFill = true;
    }
  }

  if (!canFill)
  {
    return false;
  }

  // At rest only the visible slice of an iceberg trades; on arrival the whole
  // order does.
  const Quantity remainingQty = Quantity::fromRaw(
      resting ? exposedRaw(order) : order.quantity.raw() - order.filledQuantity.raw());
  if (remainingQty.raw() <= 0)
  {
    return false;
  }

  // A limit order that was not marketable when it arrived is sitting in the
  // book. Whoever crossed it had to trade through its price to get where the
  // touch now is, so it trades at the price it posted and it provided the
  // liquidity. The gap between its price and the far touch is not a price
  // improvement the resting side collects -- no venue hands that out, and on
  // coarse data the gap is the whole bar.
  bool isMaker = false;
  if (resting && !fillsAsMarket(order.type))
  {
    fillPriceRaw = order.price.raw();
    isMaker = true;
  }

  // A stop-limit armed at a price past its own limit cannot trade there: it
  // rests instead, which is what a venue does with a stop-limit triggered on a
  // gap. Decided before the walk, so a refused fill does not eat depth on its
  // way out.
  if (triggerBoundRaw != 0 && !fillsAsMarket(order.type))
  {
    const bool beyondLimit =
        (order.side == Side::BUY && triggerBoundRaw > order.price.raw()) ||
        (order.side == Side::SELL && triggerBoundRaw < order.price.raw());
    if (beyondLimit)
    {
      return false;
    }
  }

  // A taker walks the visible ladder instead of printing its whole size at the
  // touch, and what it ate is gone for the next order in this same step. The
  // fill is reported once, at the volume-weighted price of the walk.
  //
  // Size the ladder cannot cover is priced at the deepest level the walk
  // reached -- for the whole order, not just the excess. Past that level the
  // feed said nothing, and averaging the unknown remainder in at the touch is
  // the one answer that is certainly wrong: it makes size free, which is the
  // bug this replaces. The order still fills in full, so a thin book slows
  // nothing down; it just stops being cheap.
  bool averaged = false;
  if (!isMaker)
  {
    const int64_t limitRaw = fillsAsMarket(order.type) ? 0 : order.price.raw();
    const LadderWalk walk =
        consumeLadder(order.symbol, order.side, remainingQty.raw(), limitRaw);
    if (walk.walked && walk.takenRaw > 0)
    {
      averaged = walk.takenRaw >= remainingQty.raw() && walk.levels > 1;
      fillPriceRaw = (walk.takenRaw >= remainingQty.raw())
                         ? (walk.notional / Quantity::fromRaw(walk.takenRaw)).raw()
                         : walk.worstPriceRaw;
    }
  }

  // A conditional order may not print better than the price that armed it. On
  // bar data the trigger is tested against a synthetic bid = ask = extreme, so
  // without this bound a take-profit sell at 105 books the bar's 110 high -- a
  // price the order had no claim on, since it only existed once the bar was
  // over. The bound is one-sided: a stop armed at 95 on a bar that traded to
  // 90 still pays 90, because that is the adverse side and the order really
  // was in the market for it.
  if (triggerBoundRaw != 0)
  {
    fillPriceRaw = (order.side == Side::BUY) ? std::max(fillPriceRaw, triggerBoundRaw)
                                             : std::min(fillPriceRaw, triggerBoundRaw);
  }

  // Apply slippage only to market-style fills (limit makers trade at posted price).
  // A price the model moved off the tick is snapped back onto it against the
  // order's owner, since a single level only trades on the tick. An average
  // over several levels is not a traded price and stays as it is.
  if (fillsAsMarket(order.type))
  {
    const int64_t slippedRaw = applySlippage(fillPriceRaw, order.side, order.symbol,
                                             remainingQty, levelQtyRaw);
    fillPriceRaw = (slippedRaw != fillPriceRaw && !averaged)
                       ? snapAgainstOwner(slippedRaw, orderTickRaw(order.symbol), order.side)
                       : slippedRaw;
  }
  executeFill(order, Price::fromRaw(fillPriceRaw), remainingQty, isMaker);
  return true;
}

void SimulatedExecutor::processPendingOrders(SymbolId symbol)
{
  // A fill callback is a strategy callback: it can submit, cancel, replace or
  // clear orders, and every one of those reshapes _pending_orders. Collect the
  // candidates up front and resolve each one by id so no reference or index
  // has to survive a callback. A callback can also bring the next market
  // event, so the list is this call's own while it runs.
  std::vector<OrderId> ids = std::exchange(_fillScanIds, {});
  ids.clear();
  for (const auto& order : _pending_orders)
  {
    if (order.symbol != symbol)
    {
      continue;
    }
    // Orders the queue tracker holds are its business: it fills them from
    // prints once their queue is gone. The test is registration, not the
    // model being on -- a limit the tracker never took (an order submitted
    // before the model was configured) has no queue to wait behind, and
    // skipping it on the model alone left it resting for the whole run.
    if (fillsAsLimit(order.type) && _queueTracker.enabled() &&
        _queueTracker.snapshot(order.id).has_value())
    {
      continue;
    }
    ids.push_back(order.id);
  }

  // The orders keep their sequence, so the next one is found at the place of
  // the last or after it.
  size_t place = 0;
  const auto find = [&](OrderId id) -> Order*
  {
    const size_t count = _pending_orders.size();
    for (size_t step = 0; step < count; ++step)
    {
      const size_t at = (place + step) % count;
      if (_pending_orders[at].id == id)
      {
        place = at;
        return &_pending_orders[at];
      }
    }
    return nullptr;
  };
  for (const OrderId id : ids)
  {
    // An iceberg shows its next slice as soon as one is gone, and the price
    // that took the first one takes that too.
    for (Order* order = find(id);
         order != nullptr && exposedRaw(*order) > 0 && tryFillOrder(*order, /*resting=*/true);)
    {
      order = find(id);
    }
  }
  _fillScanIds = std::move(ids);
}

int64_t SimulatedExecutor::exposedRaw(const Order& order) const
{
  return order.quantity.raw() - order.filledQuantity.raw() - icebergHiddenRemainingRaw(order.id);
}

void SimulatedExecutor::maybeRefreshIceberg(const Order& order)
{
  const auto it = _iceberg.find(order.id);
  if (it == _iceberg.end() || it->second.hiddenRaw <= 0 || exposedRaw(order) > 0)
  {
    return;
  }
  auto& st = it->second;
  const int64_t now = _clock.nowNs().raw();
  if (st.refreshDueNs == 0)
  {
    st.refreshDueNs = now + st.refreshLatencyNs;
  }
  if (now < st.refreshDueNs)
  {
    return;
  }
  int64_t slice = std::min<int64_t>(st.visibleRaw, st.hiddenRaw);
  // Size randomisation: jitter the visible-slice size by a
  // uniform fraction in [-pct, +pct] of st.visibleRaw, then clamp to
  // [1, hiddenRaw]. Mean is preserved so a long sample sequence
  // averages back to st.visibleRaw.
  if (_icebergSizeRandomisationPct > 0.0)
  {
    std::uniform_real_distribution<double> u(-_icebergSizeRandomisationPct,
                                             _icebergSizeRandomisationPct);
    const double frac = u(_icebergJitterRng);
    slice = std::clamp<int64_t>(
        static_cast<int64_t>(static_cast<double>(st.visibleRaw) * (1.0 + frac)), 1, st.hiddenRaw);
  }
  st.hiddenRaw -= slice;
  st.refreshDueNs = 0;
  // Priority mode. Back (the default) queues the refreshed tranche behind
  // whatever is still resting at the level, the way most crypto venues treat a
  // refreshed slice. Retain keeps the queue position the consumed tranche held.
  // Either way the tranche has to go back into the tracker: the consumed entry
  // was already removed when it filled, and an order with no entry never
  // trades again.
  if (_queueTracker.enabled())
  {
    _queueTracker.refreshOrder(
        order.symbol, order.side, order.price, order.id,
        Quantity::fromRaw(slice),
        _icebergPriorityMode == IcebergPriorityMode::Back);
  }
}

void SimulatedExecutor::setIcebergPriorityModeByName(const std::string& name)
{
  std::string lower;
  lower.reserve(name.size());
  for (char c : name)
  {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "retain")
  {
    _icebergPriorityMode = IcebergPriorityMode::Retain;
  }
  else if (lower == "back")
  {
    _icebergPriorityMode = IcebergPriorityMode::Back;
  }
}

void SimulatedExecutor::executeFill(Order& order, Price price, Quantity qty, bool isMaker)
{
  // An order never trades more than it has left. The queue tracker holds its
  // own copy of that remainder, and anything that shrinks the order after
  // registration has to shrink both; this clamp keeps a mismatch from turning
  // into size the strategy never had.
  const int64_t remainingRaw = order.quantity.raw() - order.filledQuantity.raw();
  const int64_t fillRaw = std::min(qty.raw(), remainingRaw);
  if (fillRaw <= 0)
  {
    return;
  }
  const Quantity fillQty = Quantity::fromRaw(fillRaw);

  const UnixNanos now = _clock.nowNs();

  _fills.push_back({.orderId = order.id,
                    .symbol = order.symbol,
                    .side = order.side,
                    .price = price,
                    .quantity = fillQty,
                    .timestampNs = now,
                    .isMaker = isMaker});

  // Update simulator-side net position for reduce_only enforcement.
  const int64_t signedRaw = (order.side == Side::BUY) ? fillRaw : -fillRaw;
  _netPositionRaw[order.symbol] += signedRaw;

  order.filledQuantity = Quantity::fromRaw(order.filledQuantity.raw() + fillRaw);
  countFillForRequests(order.id, fillQty);

  OrderEvent ev;
  ev.order = order;
  ev.fillQty = fillQty;
  ev.fillPrice = price;
  ev.isMaker = isMaker;
  ev.exchangeTsNs = now;
  ev.status = fillRaw == remainingRaw ? OrderEventStatus::FILLED : OrderEventStatus::PARTIALLY_FILLED;
  if (auto snap = _queueTracker.snapshot(order.id))
  {
    ev.queueAhead = snap->ahead;
    ev.queueTotal = snap->total;
  }
  auto& ts = timestampsFor(order.id);
  if (!ts.firstFillAtNs)
  {
    ts.firstFillAtNs = now;
  }
  ts.lastFillAtNs = now;
  ev.timestamps = ts;

  // Past this point `order` may no longer be there to read: the callback and
  // the handlers below re-enter the executor, and a submit or a cancel from a
  // strategy moves the pending-order storage. Everything that follows works
  // off this snapshot, which is complete because the order is fully mutated
  // above.
  const Order filled = order;

  if (ev.status == OrderEventStatus::PARTIALLY_FILLED)
  {
    maybeRefreshIceberg(order);
    if (_callback)
    {
      _callback(ev);
    }
    // Bracket child-arm mode "on_partial_fill" arms / resizes
    // children on every partial entry fill; OnFullFill mode
    // returns early in the handler.
    onBracketFillEvent(filled);
    return;
  }

  // The order is off the venue when its last fill is reported, and the
  // requests that came too late for it are answered right after.
  detach(filled.id);
  std::vector<PendingCancel> lateCancels;
  std::erase_if(_pendingCancels, [&](const PendingCancel& cancel)
                { return cancel.orderId == filled.id && (lateCancels.push_back(cancel), true); });
  std::vector<PendingReplace> lateReplaces;
  std::erase_if(_pendingReplaces, [&](const PendingReplace& replace)
                { return replace.orderId == filled.id && (lateReplaces.push_back(replace), true); });
  forgetTimestamps(filled.id);
  if (_callback)
  {
    _callback(ev);
    OrderEvent late;
    late.order = filled;
    late.exchangeTsNs = now;
    late.timestamps = ev.timestamps;
    late.status = OrderEventStatus::REJECTED;
    late.rejectReason = "late_cancel_after_fill";
    for (size_t i = 0; i < lateCancels.size(); ++i)
    {
      _callback(late);
    }
    late.status = OrderEventStatus::REPLACE_REJECTED;
    late.rejectReason = "late_replace_after_fill";
    for (const PendingReplace& replace : lateReplaces)
    {
      late.newOrder = replace.newOrder;
      _callback(late);
    }
  }
  _linkedCancel = true;
  _compositeLogic.onOrderFilled(filled);
  _linkedCancel = false;
  onBracketFillEvent(filled);
}

void SimulatedExecutor::emitEvent(OrderEventStatus status, const Order& order)
{
  if (!_callback)
  {
    forgetTimestamps(order.id);
    return;
  }
  const UnixNanos nowT = _clock.nowNs();
  auto& ts = timestampsFor(order.id);
  switch (status)
  {
    case OrderEventStatus::SUBMITTED:
      ts.submittedAtNs = nowT;
      break;
    case OrderEventStatus::ACCEPTED:
      ts.acceptedAtNs = nowT;
      break;
    case OrderEventStatus::CANCELED:
      ts.canceledAtNs = nowT;
      break;
    case OrderEventStatus::REJECTED:
    case OrderEventStatus::REJECTED_RATE_LIMIT:
      ts.rejectedAtNs = nowT;
      break;
    case OrderEventStatus::TRIGGERED:
      ts.triggeredAtNs = nowT;
      break;
    case OrderEventStatus::EXPIRED:
      ts.expiredAtNs = nowT;
      break;
    default:
      break;
  }
  OrderEvent ev;
  ev.status = status;
  ev.order = order;
  ev.exchangeTsNs = nowT;
  ev.timestamps = ts;
  if (status == OrderEventStatus::SUBMITTED || status == OrderEventStatus::ACCEPTED ||
      status == OrderEventStatus::TRIGGERED)
  {
    const BetweenBooks between{_betweenBooks, ev.order};
    _callback(ev);
    return;
  }
  // The last event of an order carries its timestamps away; an order the
  // callback submits under the same id starts with its own.
  if (status == OrderEventStatus::CANCELED || status == OrderEventStatus::EXPIRED ||
      (status == OrderEventStatus::REJECTED_RATE_LIMIT && findLiveOrder(order.id) == nullptr))
  {
    forgetTimestamps(order.id);
  }
  _callback(ev);
}

void SimulatedExecutor::maybeEmitQueuePositionChanges()
{
  if (!_queueTracker.enabled() || !_callback || _queuePosMinFraction >= 1.0)
  {
    return;
  }
  _queueTracker.snapshotAll(_queueSnapshotBuffer);
  std::vector<OrderEvent> events;
  for (const auto& snap : _queueSnapshotBuffer)
  {
    auto it = _lastEmittedQueueAheadRaw.find(snap.orderId);
    const int64_t lastRaw = (it == _lastEmittedQueueAheadRaw.end())
                                ? snap.aheadAtArrival.raw()
                                : it->second;
    const int64_t deltaRaw =
        (snap.ahead.raw() > lastRaw) ? (snap.ahead.raw() - lastRaw) : (lastRaw - snap.ahead.raw());
    const int64_t denomRaw = (snap.aheadAtArrival.raw() > 0) ? snap.aheadAtArrival.raw() : 1;
    if (_queuePosMinFraction > 0.0 &&
        static_cast<double>(deltaRaw) <
            _queuePosMinFraction * static_cast<double>(denomRaw))
    {
      continue;
    }
    const Order* ord = findPendingOrder(snap.orderId);
    if (!ord)
    {
      continue;
    }
    _lastEmittedQueueAheadRaw[snap.orderId] = snap.ahead.raw();
    OrderEvent& ev = events.emplace_back();
    ev.status = OrderEventStatus::QUEUE_POSITION_UPDATED;
    ev.order = *ord;
    ev.queueAhead = snap.ahead;
    ev.queueTotal = snap.total;
  }
  deliverPositions(events);
}

void SimulatedExecutor::deliverPositions(std::vector<OrderEvent>& events)
{
  for (OrderEvent& ev : events)
  {
    // An event before this one may have taken the order off the book.
    if (_callback && findPendingOrder(ev.order.id) != nullptr)
    {
      ev.exchangeTsNs = _clock.nowNs();
      ev.timestamps = timestampsFor(ev.order.id);
      _callback(ev);
    }
  }
}

MarketPosition SimulatedExecutor::computeMarketPosition(
    const Order& order, const MarketState& state, Quantity /*ourRemaining*/,
    Quantity nonOurLevelQty) const
{
  const int64_t p = order.price.raw();
  const bool isBuy = (order.side == Side::BUY);
  const bool hasBid = state.hasBid;
  const bool hasAsk = state.hasAsk;
  const int64_t bid = state.bestBidRaw;
  const int64_t ask = state.bestAskRaw;
  // nonOurLevelQty is the queue tracker's view of "others' quantity at this
  // order's price level". Meaningful only when the queue tracker is enabled
  // and our order is registered with it. Otherwise it is zero and cannot
  // distinguish "no others at level" from "no tracker info".
  const bool queueInfo = _queueTracker.enabled();

  if (isBuy)
  {
    if (hasAsk && p >= ask)
    {
      return MarketPosition::Crossed;
    }
    // No bid level on the book: we are the only resting buy at our
    // price (or a worse one). If the queue tracker confirms no
    // others share our exact level, we are LevelEmpty.
    if (!hasBid)
    {
      if (queueInfo && nonOurLevelQty.raw() == 0)
      {
        return MarketPosition::LevelEmpty;
      }
      if (hasAsk && p < ask)
      {
        return MarketPosition::MidSpread;
      }
      return MarketPosition::Unknown;
    }
    if (p == bid)
    {
      if (queueInfo && nonOurLevelQty.raw() == 0)
      {
        return MarketPosition::LevelEmpty;
      }
      return MarketPosition::Best;
    }
    if (p < bid)
    {
      return MarketPosition::BehindBest;
    }
    // p > bid and p < ask → mid-spread (our order is bid-side but
    // above the current best bid yet below best ask — improving the
    // book without crossing).
    if (hasAsk && p < ask)
    {
      return MarketPosition::MidSpread;
    }
    return MarketPosition::Unknown;
  }
  // SELL side.
  if (hasBid && p <= bid)
  {
    return MarketPosition::Crossed;
  }
  if (!hasAsk)
  {
    if (queueInfo && nonOurLevelQty.raw() == 0)
    {
      return MarketPosition::LevelEmpty;
    }
    if (hasBid && p > bid)
    {
      return MarketPosition::MidSpread;
    }
    return MarketPosition::Unknown;
  }
  if (p == ask)
  {
    if (queueInfo && nonOurLevelQty.raw() == 0)
    {
      return MarketPosition::LevelEmpty;
    }
    return MarketPosition::Best;
  }
  if (p > ask)
  {
    return MarketPosition::BehindBest;
  }
  if (hasBid && p > bid)
  {
    return MarketPosition::MidSpread;
  }
  return MarketPosition::Unknown;
}

int32_t SimulatedExecutor::computeDistanceToBestTicks(
    const Order& order, const MarketState& state) const
{
  // One raw price unit per "tick" is the safe fallback if the engine
  // has no symbol tick-size handy. Strategies that care about this
  // value typically know their own tick size.
  const int64_t p = order.price.raw();
  if (order.side == Side::BUY)
  {
    if (!state.hasBid)
    {
      return 0;
    }
    return static_cast<int32_t>(state.bestBidRaw - p);  // positive = behind
  }
  if (!state.hasAsk)
  {
    return 0;
  }
  return static_cast<int32_t>(p - state.bestAskRaw);
}

void SimulatedExecutor::maybeEmitMarketPositionChanges()
{
  if (!_callback || _pending_orders.empty())
  {
    return;
  }
  std::vector<OrderEvent> events;
  for (const Order& o : _pending_orders)
  {
    if (!fillsAsLimit(o.type))
    {
      continue;
    }
    const MarketState& state = getMarketState(o.symbol);
    Quantity queueTotal{0};
    if (auto snap = _queueTracker.snapshot(o.id))
    {
      queueTotal = snap->total;
    }
    const MarketPosition pos =
        computeMarketPosition(o, state, Quantity::fromRaw(exposedRaw(o)), queueTotal);

    auto it = _lastEmittedMarketPosition.find(o.id);
    if (it != _lastEmittedMarketPosition.end() && it->second == pos)
    {
      continue;
    }
    _lastEmittedMarketPosition[o.id] = pos;

    OrderEvent& ev = events.emplace_back();
    ev.status = OrderEventStatus::MARKET_POSITION_CHANGED;
    ev.order = o;
    ev.marketPosition = pos;
    ev.distanceToBestTicks = computeDistanceToBestTicks(o, state);
  }
  deliverPositions(events);
}

OrderTimestamps& SimulatedExecutor::timestampsFor(OrderId id)
{
  return _orderTimestamps[id];
}

void SimulatedExecutor::forgetTimestamps(OrderId id)
{
  _orderTimestamps.erase(id);
}

void SimulatedExecutor::emitTrailingUpdate(const Order& order, Price newTrigger)
{
  if (_callback)
  {
    OrderEvent ev;
    ev.status = OrderEventStatus::TRAILING_UPDATED;
    ev.order = order;
    ev.newTrailingPrice = newTrigger;
    ev.exchangeTsNs = _clock.nowNs();
    _callback(ev);
  }
}

bool SimulatedExecutor::isConditionalOrder(OrderType type) const
{
  return type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT ||
         type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TAKE_PROFIT_LIMIT ||
         type == OrderType::TRAILING_STOP;
}

bool SimulatedExecutor::checkStopTrigger(const Order& order, const MarketState& state) const
{
  if (!state.hasTrade)
  {
    return false;
  }

  const int64_t triggerRaw = order.triggerPrice.raw();
  const int64_t priceRaw = state.lastTradeRaw;

  if (order.side == Side::SELL)
  {
    return priceRaw <= triggerRaw;
  }
  else
  {
    return priceRaw >= triggerRaw;
  }
}

bool SimulatedExecutor::checkTakeProfitTrigger(const Order& order, const MarketState& state) const
{
  if (!state.hasTrade)
  {
    return false;
  }

  const int64_t triggerRaw = order.triggerPrice.raw();
  const int64_t priceRaw = state.lastTradeRaw;

  if (order.side == Side::SELL)
  {
    return priceRaw >= triggerRaw;
  }
  else
  {
    return priceRaw <= triggerRaw;
  }
}

bool SimulatedExecutor::checkTrailingStopTrigger(const Order& order, const TrailingState& trailing,
                                                 const MarketState& state) const
{
  if (!state.hasTrade)
  {
    return false;
  }

  const int64_t priceRaw = state.lastTradeRaw;
  const int64_t triggerRaw = trailing.currentTrigger.raw();

  if (order.side == Side::SELL)
  {
    return priceRaw <= triggerRaw;
  }
  else
  {
    return priceRaw >= triggerRaw;
  }
}

void SimulatedExecutor::updateTrailingStops(SymbolId symbol, Price currentPrice)
{
  const int64_t priceRaw = currentPrice.raw();
  std::vector<std::pair<Order, Price>> moved;
  for (auto& [orderId, trailing] : _trailing_states)
  {
    const Order* order = findConditionalOrder(orderId);
    if (order == nullptr || order->symbol != symbol)
    {
      continue;
    }
    int64_t offsetRaw = 0;
    if (order->trailingOffset.raw() > 0)
    {
      offsetRaw = order->trailingOffset.raw();
    }
    else if (order->trailingCallbackRate > 0)
    {
      offsetRaw = (priceRaw * order->trailingCallbackRate) / 10000;
    }
    const bool sells = order->side == Side::SELL;
    const Price candidate = Price::fromRaw(snapAgainstOwner(
        sells ? priceRaw - offsetRaw : priceRaw + offsetRaw, orderTickRaw(symbol), order->side));
    if (sells ? candidate > trailing.currentTrigger : candidate < trailing.currentTrigger)
    {
      trailing.currentTrigger = candidate;
      moved.emplace_back(*order, candidate);
    }
  }
  for (const auto& [order, trigger] : moved)
  {
    // An event before this one may have cancelled the order.
    if (findConditionalOrder(order.id) != nullptr)
    {
      emitTrailingUpdate(order, trigger);
    }
  }
}

bool SimulatedExecutor::isTriggered(const Order& order)
{
  const MarketState& state = getMarketState(order.symbol);
  switch (order.type)
  {
    case OrderType::STOP_MARKET:
    case OrderType::STOP_LIMIT:
      return checkStopTrigger(order, state);
    case OrderType::TAKE_PROFIT_MARKET:
    case OrderType::TAKE_PROFIT_LIMIT:
      return checkTakeProfitTrigger(order, state);
    case OrderType::TRAILING_STOP:
    {
      const TrailingState* trailing = findTrailing(order.id);
      return trailing != nullptr && checkTrailingStopTrigger(order, *trailing, state);
    }
    default:
      return false;
  }
}

const TrailingState* SimulatedExecutor::findTrailing(OrderId orderId) const
{
  for (const auto& [id, trailing] : _trailing_states)
  {
    if (id == orderId)
    {
      return &trailing;
    }
  }
  return nullptr;
}

void SimulatedExecutor::triggerConditionalOrder(Order order)
{
  emitEvent(OrderEventStatus::TRIGGERED, order);
  if (takeEndedLeg(order.id))
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    releaseHeldRequests();
    return;
  }

  // The price that armed the order bounds how good its fill may be. A trailing
  // stop carries its moving trigger in the trailing state, which the caller
  // has already copied onto the order by the time it fires; an order with no
  // trigger price at all carries no bound.
  const int64_t triggerBoundRaw = order.triggerPrice.raw();

  // A triggered conditional order enters the book now, so it is the aggressor
  // if it crosses.
  if (!tryFillOrder(order, /*resting=*/false, triggerBoundRaw))
  {
    restOrder(order);
  }
  releaseHeldRequests();
}

void SimulatedExecutor::processConditionalOrders(SymbolId symbol)
{
  std::vector<OrderId> triggered;
  for (const Order& order : _conditional_orders)
  {
    if (order.symbol == symbol && isTriggered(order))
    {
      triggered.push_back(order.id);
    }
  }
  for (const OrderId id : triggered)
  {
    // The events of the one before may have cancelled or moved it.
    const Order* order = findConditionalOrder(id);
    if (order == nullptr || !isTriggered(*order))
    {
      continue;
    }
    Order fired = *order;
    if (const TrailingState* trailing = findTrailing(id);
        trailing != nullptr && !trailing->currentTrigger.isZero())
    {
      // The trailing trigger lives in the trailing state, not on the
      // order. Copy it across so the TRIGGERED event reports the price
      // that armed the order and the fill is bounded by it like any
      // other stop's. A trailing stop configured with neither an offset
      // nor a callback rate has no trigger to copy, and whatever the
      // caller put on the order is left alone.
      fired.triggerPrice = trailing->currentTrigger;
    }
    detach(id);
    triggerConditionalOrder(std::move(fired));
  }
}

int64_t SimulatedExecutor::netPositionRaw(SymbolId symbol) const
{
  auto it = _netPositionRaw.find(symbol);
  return it == _netPositionRaw.end() ? 0 : it->second;
}

}  // namespace lrvx
