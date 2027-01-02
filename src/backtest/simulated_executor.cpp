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
#include <unordered_set>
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

bool isPostOnly(const Order& order)
{
  return order.timeInForce == TimeInForce::POST_ONLY || order.flags.postOnly;
}

// An order of a market type can only take. Returns the reason to refuse one
// that asks not to, or nullptr.
const char* postOnlyMarketReason(const Order& order)
{
  return order.flags.postOnly && fillsAsMarket(order.type) ? "post_only_market" : nullptr;
}

// Past every price of one side of a book.
int64_t deepestRaw(Side side)
{
  return side == Side::BUY ? std::numeric_limits<int64_t>::min()
                           : std::numeric_limits<int64_t>::max();
}

// Whether the deadline of a good-till-date order is at `atNs` or earlier.
bool ranOut(const Order& order, int64_t atNs)
{
  return order.timeInForce == TimeInForce::GTD && order.expiresAfter.has_value() &&
         order.expiresAfter->time_since_epoch().count() <= atNs;
}

// A stop-limit armed at a price past its own limit cannot trade there: it
// waits at the limit, which is what a venue does with a stop-limit triggered
// on a gap.
bool armedPastItsLimit(const Order& order, int64_t triggerBoundRaw)
{
  return triggerBoundRaw != 0 && (order.side == Side::BUY ? triggerBoundRaw > order.price.raw()
                                                          : triggerBoundRaw < order.price.raw());
}

// Whether a taker of `side` with the limit `limitRaw` trades at `priceRaw`.
bool isWithin(Side side, int64_t priceRaw, int64_t limitRaw)
{
  return side == Side::BUY ? priceRaw <= limitRaw : priceRaw >= limitRaw;
}

int64_t addSaturating(int64_t a, int64_t b)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  return a > kMax - b ? kMax : a + b;
}

// Adds what an order of `side` took at a price. `taken` goes from the best
// price to the deepest.
void noteTaken(std::vector<std::pair<int64_t, int64_t>>& taken, Side side, int64_t priceRaw,
               int64_t qtyRaw)
{
  const auto better = [side](const auto& level, int64_t price)
  { return side == Side::BUY ? level.first < price : level.first > price; };
  const auto at = std::lower_bound(taken.begin(), taken.end(), priceRaw, better);
  if (at != taken.end() && at->first == priceRaw)
  {
    at->second += qtyRaw;
  }
  else
  {
    taken.emplace(at, priceRaw, qtyRaw);
  }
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
  dropCancelsAbout(order.id);
  const std::vector<PendingReplace> late = takeReplacesAbout(order.id);
  OrderEvent ev = eventOf(OrderEventStatus::REJECTED, order);
  ev.rejectReason = reason;
  dropId(ev.order.id);
  tell(ev);
  for (const PendingReplace& replace : late)
  {
    refuseLate(replace, ev);
  }
}

void SimulatedExecutor::emitRefused(OrderEventStatus status, const Order& order,
                                    const char* reason)
{
  if (!_callback)
  {
    return;
  }
  OrderEvent ev;
  ev.status = status;
  ev.order = order;
  ev.exchangeTsNs = _clock.nowNs();
  ev.order.createdAt = fromUnixNs(ev.exchangeTsNs);
  ev.rejectReason = reason;
  ev.timestamps.rejectedAtNs = ev.exchangeTsNs;
  tell(ev);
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
  tell(ev);
}

void SimulatedExecutor::emitAhead(OrderEventStatus status, const PendingReplace& coming,
                                  const Order& newOrder)
{
  if (!_callback)
  {
    return;
  }
  OrderEvent ev;
  ev.status = status;
  ev.order = coming.newOrder;
  ev.newOrder = newOrder;
  ev.exchangeTsNs = _clock.nowNs();
  if (const HeldId* origin = _heldIds.find(originOf(coming)))
  {
    ev.timestamps = origin->timestamps;
  }
  tell(ev);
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
  if (const HeldId* known = _heldIds.find(order.id))
  {
    ev.timestamps = known->timestamps;
  }
  tell(ev);
}

void SimulatedExecutor::refuseLate(const PendingReplace& late, OrderEvent end)
{
  end.status = OrderEventStatus::REPLACE_REJECTED;
  end.newOrder = late.newOrder;
  end.rejectReason = kRejectUnknownOrder;
  end.exchangeTsNs = _clock.nowNs();
  tell(end);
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
  _awaitsBar.clear();
  _walkedSymbol.reset();
  _barCallbackDepth = 0;
  _nextEventDepth = 0;
  _fills.clear();
  _liquidationFills.clear();
  _runClosing = 0;
  _trailing_states.clear();
  _netPositionRaw.clear();
  _ladders.clear();
  _leftovers.clear();
  _marketStatesFlat.fill(MarketState{});
  _marketStatesOverflow.clear();
  _waitingRecords = {};
  _bookLosses.clear();
  _wentDownNs = std::numeric_limits<int64_t>::min();
  _pendingCancels.clear();
  _pendingReplaces.clear();
  _pendingSubmissions.clear();
  _firstDueNs = std::numeric_limits<int64_t>::max();
  _outageBuffer.clear();
  _whileHeld.clear();
  _cancelTargets.clear();
  _venueSeenNs.reset();
  _venueFollowed = false;
  _marketSeen = false;
  ++_run;
  _inTurn = false;
  _betweenBooks.clear();
  _acceptedReplaces.clear();
  if (_venue)
  {
    _venue->resetObservation();
  }
  // _requestSeq goes on: a loop whose callback this is may still hold numbers
  // from before.
  _endedLegs.clear();
  for (std::optional<Order>* leg : _unsent)
  {
    leg->reset();
  }
  _heldIds.clear();
  _lastEmittedMarketPosition.clear();
  _positionsStale = false;
  _brackets.clear();
  _legToBracket.clear();
  _activeBrackets.clear();
  _iceberg.clear();
  _queueTracker.clear();
  _compositeLogic = CompositeOrderLogic{0};
  _compositeLogic.setExecutor(this);
  _cancelAckRng.seed(_cancelAckSeed);
  _submitAckDist.restart();
  _cancelAckDist.restart();
  _replaceAckDist.restart();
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
  _submitAckDist.restart();
}

void SimulatedExecutor::setCancelAckLatencyDistribution(const LatencyDistribution& dist)
{
  _cancelAckDist = dist;
  _cancelAckDist.restart();
}

void SimulatedExecutor::setReplaceAckLatencyDistribution(const LatencyDistribution& dist)
{
  _replaceAckDist = dist;
  _replaceAckDist.restart();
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

double SimulatedExecutor::shownRaw(SymbolId symbol, Side taker)
{
  double shown = 0.0;
  if (const DepthLadder* ladder = findLadder(symbol))
  {
    for (const auto& [priceRaw, qtyRaw] :
         taker == Side::BUY ? ladder->asks.levels : ladder->bids.levels)
    {
      shown += static_cast<double>(qtyRaw);
    }
  }
  return shown;
}

int64_t SimulatedExecutor::applySlippage(int64_t priceRaw, Side side, SymbolId symbol,
                                         Quantity qty, double shownRaw) const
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
      // No visible depth (bars and trades show none): the model has no
      // denominator, so it cannot say anything about impact.
      if (shownRaw > 0.0)
      {
        const double ratio = static_cast<double>(qty.raw()) / shownRaw;
        offsetRaw = static_cast<int64_t>(
            std::llround(static_cast<double>(priceRaw) * prof.impactCoeff * ratio));
      }
      break;
    }
    case SlippageModel::NONE:
      break;
  }

  if (side == Side::BUY)
  {
    return priceRaw + offsetRaw;
  }
  // Nobody pays less than one tick for a sale.
  const int64_t lowestRaw = std::max<int64_t>(orderTickRaw(symbol), 1);
  return std::max(priceRaw - offsetRaw, std::min(priceRaw, lowestRaw));
}

void SimulatedExecutor::submitOrder(const Order& order)
{
  inRun([&]
        { submit(order, /*holdsId=*/false); });
}

void SimulatedExecutor::submit(Order order, bool holdsId)
{
  if (_barCallbackDepth > 0)
  {
    if (!holdsId && !(isFree(order.id) && takeId(order.id)))
    {
      emitRefused(OrderEventStatus::REJECTED, order, kRejectDuplicateOrderId);
      return;
    }
    // The strategy is inside a bar callback, so every price of that bar --
    // open, high, low and close -- is already in the market state. Matching
    // here would hand the order a price it only exists to react to. Hold it;
    // a later bar releases it through this same path.
    order.createdAt = fromUnixNs(_clock.nowNs());
    _heldBarOrders.push_back(order);
    return;
  }

  if (_venue != nullptr || !_outageBuffer.empty() || !_waitingRecords.empty())
  {
    // Older requests go out first, and a callback of theirs can already
    // cancel or replace this order.
    holdsId = holdsId || (isFree(order.id) && takeId(order.id));
    const auto sendOlder = [&]
    {
      prepareRequest();
      releaseHeldRequests();
    };
    if (!holdsId)
    {
      // The id may be free by the time the older ones are out.
      standInLine({.action = BufferedAction::SUBMIT,
                   .order = order,
                   .of = {.id = order.id},
                   .seq = nextHeldSeq()});
      return;
    }
    const std::optional<Order> after = whileUnsent(order, sendOlder);
    if (!after)
    {
      return;
    }
    order = *after;
  }
  order.createdAt = fromUnixNs(_clock.nowNs());
  const size_t ahead = holdsId ? countAhead(order.id) : _outageBuffer.size();
  if (!closesTheRun(order.id) &&
      ((_inTurn && ahead > 0) || mustWait(BufferedAction::SUBMIT, {.id = order.id}, ahead)))
  {
    // An id that is taken now may be free by the time the order goes out: the
    // cancel of the order that has it can be waiting in front of this one.
    holdsId = holdsId || (isFree(order.id) && takeId(order.id));
    if (!holdsId && goesOn(order.id))
    {
      emitRefused(OrderEventStatus::REJECTED, order, kRejectDuplicateOrderId);
      return;
    }
    BufferedRequest request{.action = BufferedAction::SUBMIT, .order = order, .holdsId = holdsId};
    request.of = {.id = order.id, .order = holdsId ? _heldIds.at(order.id).order : 0};
    request.seq =
        ahead < _outageBuffer.size() ? _outageBuffer[ahead].seq - 1 : nextHeldSeq();
    _outageBuffer.insert(_outageBuffer.begin() + static_cast<std::ptrdiff_t>(ahead),
                         std::move(request));
    return;
  }
  sendSubmit(std::move(order), holdsId);
}

size_t SimulatedExecutor::countAhead(OrderId id)
{
  if (_outageBuffer.empty())
  {
    return 0;
  }
  const auto own = std::ranges::find(_outageBuffer, _heldIds.at(id).order,
                                     [](const BufferedRequest& held)
                                     { return held.of.order; });
  const auto place = own == _outageBuffer.end() ? own : heldAs(own->seq).begin();
  return static_cast<size_t>(place - _outageBuffer.begin());
}

bool SimulatedExecutor::goesOn(OrderId id) const
{
  const HeldId* taken = _heldIds.find(id);
  const auto endsIt = [&](const BufferedRequest& held)
  {
    return held.action != BufferedAction::SUBMIT && taken != nullptr &&
           held.of.order == taken->order;
  };
  return std::ranges::find(_betweenBooks, id, &Order::id) != _betweenBooks.end() &&
         std::ranges::find(_endedLegs, id) == _endedLegs.end() &&
         std::ranges::none_of(_outageBuffer, endsIt);
}

void SimulatedExecutor::prepareRequest()
{
  catchUp();
  followVenue(/*marketEvent=*/false, _clock.nowNs().raw());
}

bool SimulatedExecutor::isNoneAhead() const
{
  return _venue == nullptr && _outageBuffer.empty() && _waitingRecords.empty();
}

void SimulatedExecutor::hold(BufferedRequest&& request)
{
  request.seq = nextHeldSeq();
  request.without = request.of;
  request.of = namedAfter(_outageBuffer.size(), request.of.id, request.without);
  if (isNoneAhead())
  {
    _outageBuffer.push_back(std::move(request));
    return;
  }
  standInLine(std::move(request));
}

void SimulatedExecutor::standInLine(BufferedRequest request)
{
  const uint64_t seq = request.seq;
  request.inHand = true;
  _outageBuffer.push_back(std::move(request));
  whileInHand(seq, [&]
              { prepareRequest(); });
  const auto it = heldAs(seq).begin();
  const bool isHeld = it != _outageBuffer.end() && it->seq == seq;
  if (isHeld && it->action == BufferedAction::SUBMIT)
  {
    if (goesOn(it->of.id))
    {
      const BufferedRequest refused = std::move(*it);
      _outageBuffer.erase(it);
      refuseBehind(seq, refused.order.id);
      emitRefused(OrderEventStatus::REJECTED, refused.order, kRejectDuplicateOrderId);
    }
    else if (isFree(it->of.id, seq) && takeId(it->of.id))
    {
      it->holdsId = true;
      HeldId& taken = _heldIds[it->of.id];
      taken.asked = seq;
      it->of.order = taken.order;
      settleBehind(seq, it->order.id, [&](const Target&)
                   { return it->of; });
    }
  }
  else if (isHeld)
  {
    releaseUnsent(static_cast<size_t>(it - _outageBuffer.begin()));
  }
  if (_inTurn)
  {
    releaseInTurn(seq);
    return;
  }
  releaseHeldRequests();
}

SimulatedExecutor::Target SimulatedExecutor::namedNow(OrderId id) const
{
  if (const HeldId* taken = _heldIds.find(id); taken != nullptr && taken->order != 0)
  {
    return {.id = id, .order = taken->order, .asked = taken->asked};
  }
  const PendingReplace* coming = findComing(id);
  return coming != nullptr
             ? Target{.id = id, .comesWith = coming->seq, .asked = coming->asked}
             : Target{.id = id};
}

SimulatedExecutor::Target SimulatedExecutor::namedAfter(size_t before, OrderId id,
                                                        const Target& without) const
{
  Target named = without;
  for (size_t i = 0; i < before; ++i)
  {
    const BufferedRequest& held = _outageBuffer[i];
    // An order can get the id ahead of an older request that asks for it.
    if (held.action == BufferedAction::CANCEL || held.order.id != id ||
        held.seq < without.asked)
    {
      continue;
    }
    if (held.holdsId)
    {
      named = held.of;
      continue;
    }
    // One that asks for the id its order has already does not give it away.
    const bool keepsId = (named.order != 0 && named.order == held.of.order) ||
                         (named.comesWith != 0 && named.comesWith == held.of.comesWith);
    named = keepsId ? named : Target{.id = id, .comesWith = held.seq};
  }
  return named;
}

uint64_t SimulatedExecutor::orderBehind(Target of) const
{
  while (of.comesWith != 0)
  {
    if (const BufferedRequest* held = findHeld(of.comesWith))
    {
      of = held->of;
      continue;
    }
    const PendingReplace* coming = findReplace(of.comesWith);
    const HeldId* origin = coming != nullptr ? _heldIds.find(originOf(*coming)) : nullptr;
    return origin != nullptr ? origin->order : 0;
  }
  return of.order;
}

bool SimulatedExecutor::isThere(const Target& of) const
{
  const HeldId* taken = of.order != 0 ? _heldIds.find(of.id) : nullptr;
  return taken != nullptr && taken->order == of.order;
}

const SimulatedExecutor::BufferedRequest* SimulatedExecutor::findHeld(uint64_t seq) const
{
  const auto it = std::ranges::lower_bound(_outageBuffer, seq, {}, &BufferedRequest::seq);
  return it != _outageBuffer.end() && it->seq == seq ? &*it : nullptr;
}

void SimulatedExecutor::settleBehind(uint64_t seq, OrderId id, const auto& order)
{
  for (BufferedRequest& held : _outageBuffer)
  {
    if (held.of.comesWith == seq)
    {
      held.of = order(held.without);
    }
    else if (held.without.asked < seq && seq < held.seq && held.of.id == id &&
             findHeld(held.of.comesWith) != nullptr)
    {
      held.without = order(held.without);
      held.without.asked = seq;
    }
  }
}

void SimulatedExecutor::refuseBehind(uint64_t seq, OrderId id)
{
  for (size_t i = 0; i < _outageBuffer.size(); ++i)
  {
    BufferedRequest& held = _outageBuffer[i];
    if (held.of.comesWith != seq)
    {
      continue;
    }
    if (held.cancelAll)
    {
      // It is not about another order that has the id.
      held.of.comesWith = 0;
      continue;
    }
    held.of = namedAfter(i, id, held.without);
  }
}

void SimulatedExecutor::settleBehindChange(uint64_t seq, OrderId id, const Target& of)
{
  if (_outageBuffer.empty())
  {
    return;
  }
  if (id == of.id || !isTaken(id))
  {
    settleBehind(seq, id, [&](const Target&)
                 { return of; });
    return;
  }
  refuseBehind(seq, id);
}

bool SimulatedExecutor::isUnsent(const Target& of)
{
  return findUnsent(of.id) != nullptr && isThere(of);
}

bool SimulatedExecutor::mustWait(BufferedAction action, const Target& of, size_t before)
{
  const bool isSubmit = action == BufferedAction::SUBMIT;
  if (_venue && (isSubmit || !isUnsent(of)))
  {
    const int64_t now = _clock.nowNs().raw();
    // A replace is a cancel and a submit in one request.
    if ((!isSubmit && !_venue->cancelsAllowed(now)) ||
        (action != BufferedAction::CANCEL && !_venue->submitsAllowed(now)))
    {
      return true;
    }
  }
  // A submit waits for the id, the others for the order.
  const auto isIt = [&](const Order* order)
  { return order->id == of.id && (isSubmit || isThere(of)); };
  // The venue has accepted a replace, and this one comes after it.
  const auto comesNext = [&](const PendingReplace* accepted)
  {
    return accepted->seq == of.comesWith ||
           (action == BufferedAction::REPLACE && isThere(of) && accepted->orderId == of.id);
  };
  if (std::ranges::any_of(_betweenBooks, isIt) ||
      std::ranges::any_of(_acceptedReplaces, comesNext))
  {
    return true;
  }
  if (before == 0)
  {
    return false;
  }
  const uint64_t order = isSubmit ? 0 : orderBehind(of);
  const auto isInFrontOfIt = [&](const BufferedRequest& held)
  {
    if (isSubmit)
    {
      return held.of.id == of.id ||
             (held.action == BufferedAction::REPLACE && held.order.id == of.id);
    }
    return (of.comesWith != 0 && held.seq == of.comesWith) ||
           (order != 0 && orderBehind(held.of) == order);
  };
  // While only submits are refused, an order can be cancelled although a
  // replace of it waits.
  const bool cancelsLive = action == BufferedAction::CANCEL && isThere(of);
  for (size_t i = 0; i < before; ++i)
  {
    const BufferedRequest& held = _outageBuffer[i];
    if (isInFrontOfIt(held) && !(cancelsLive && held.action == BufferedAction::REPLACE))
    {
      return true;
    }
  }
  return false;
}

bool SimulatedExecutor::mustWait(const BufferedRequest& request, size_t before)
{
  return request.inHand || mustWait(request.action, request.of, before);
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
  const InTurn turn{*this};
  size_t i = 0;
  while (i < _outageBuffer.size())
  {
    if (mustWait(_outageBuffer[i], i))
    {
      ++i;
      continue;
    }
    sendHeld(i);
  }
}

void SimulatedExecutor::releaseUnsent(size_t from)
{
  for (size_t i = from; i < _outageBuffer.size();)
  {
    const BufferedRequest& held = _outageBuffer[i];
    if (held.action == BufferedAction::SUBMIT || !isUnsent(held.of) || mustWait(held, i))
    {
      ++i;
      continue;
    }
    sendHeld(i);
  }
}

void SimulatedExecutor::releaseInTurn(uint64_t seq)
{
  size_t i = 0;
  while (i < _outageBuffer.size() && _outageBuffer[i].seq == seq)
  {
    if (mustWait(_outageBuffer[i], i))
    {
      ++i;
      continue;
    }
    sendHeld(i);
  }
}

void SimulatedExecutor::sendHeld(size_t i)
{
  const auto take = [&]
  {
    // The ones behind it stay in the buffer, where a fill caused by this one
    // is counted for them.
    BufferedRequest request = std::move(_outageBuffer[i]);
    _outageBuffer.erase(_outageBuffer.begin() + static_cast<std::ptrdiff_t>(i));
    return request;
  };
  BufferedRequest request = take();
  if (request.action == BufferedAction::SUBMIT)
  {
    sendSubmit(request.order, request.holdsId, request.holdsId ? nullptr : &request);
    return;
  }
  if (!request.cancelAll && !isThere(request.of))
  {
    request.of.order = 0;
  }
  if (request.action == BufferedAction::REPLACE)
  {
    sendReplace(request.of, request.order, request.seq, request.sentOnBarNs,
                request.filledBefore);
    return;
  }
  if (!request.cancelAll)
  {
    sendCancel(request.of);
    return;
  }
  std::vector<Target> together{request.of};
  while (i < _outageBuffer.size() && _outageBuffer[i].seq == request.seq &&
         !mustWait(_outageBuffer[i], i))
  {
    together.push_back(take().of);
  }
  std::erase_if(together, [&](const Target& of)
                { return !isThere(of); });
  sendCancelAll(together, request.wayNs ? *request.wayNs : wayOfCancelAll(together, request.seq));
}

void SimulatedExecutor::sendSubmit(Order order, bool holdsId, const BufferedRequest* held)
{
  if (holdsId && takeEndedLeg(order.id))
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    return;
  }
  order.createdAt = fromUnixNs(_clock.nowNs());

  if (_hasRateLimit && !closesTheRun(order.id) &&
      !_rateLimit.tryConsume(RateLimitPolicy::ActionKind::Submit,
                             _clock.nowNs().raw()))
  {
    if (holdsId)
    {
      dropId(order.id);
    }
    if (held != nullptr)
    {
      refuseBehind(held->seq, held->order.id);
    }
    emitRefused(OrderEventStatus::REJECTED_RATE_LIMIT, order, "");
    return;
  }

  if (!holdsId && !takeId(order.id))
  {
    if (held != nullptr)
    {
      refuseBehind(held->seq, held->order.id);
    }
    emitRefused(OrderEventStatus::REJECTED, order, kRejectDuplicateOrderId);
    return;
  }
  if (held != nullptr)
  {
    _heldIds[order.id].asked = held->seq;
    settleBehind(held->seq, held->order.id, [&](const Target&)
                 { return namedNow(order.id); });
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
  if (const char* why = postOnlyMarketReason(order))
  {
    emitRejected(order, why);
    return;
  }

  // This runs before self-trade prevention, as the guide describes. An order
  // the engine is going to reject on its own terms must not get to cancel or
  // shrink something already resting on the way out.
  if (!cutToPosition(order))
  {
    emitRejected(order, "reduce_only");
    return;
  }

  if (const char* why = inHand(order, [&]
                               { return preventSelfTrade(order); }))
  {
    emitRejected(order, why);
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

  emitInHand(OrderEventStatus::SUBMITTED, order);

  // How long this order takes to reach the matching engine: the wire delay
  // the latency model draws, plus whatever the venue's ack model adds. Both
  // are sampled once, here, so a model and an ack profile compose instead of
  // overriding each other.
  //
  // The branch is on the sampled total, not on whether a model is attached:
  // a model that draws zero must reproduce the instant baseline to the
  // nanosecond, and the synchronous path is the only thing that fills inside
  // this call.
  const int64_t deferNs =
      closesTheRun(order.id) ? 0 : sampleOrderLatency() + sampleAck(_submitAckDist);
  if (deferNs > 0 || _nextEventDepth > 0)
  {
    // Async path: ACCEPTED defers until the deadline. The order is held
    // aside; finishSubmission runs when it arrives. Inside a next-event
    // window a zero deadline takes this path too, so the order meets the
    // next event and not the state that is already here.
    _pendingSubmissions.push_back({.ackAtNs = _clock.nowNs().raw() + deferNs,
                                   .seq = ++_requestSeq,
                                   .order = order,
                                   .forNextEvent = deferNs <= 0});
    _firstDueNs = std::min(_firstDueNs, _pendingSubmissions.back().ackAtNs);
  }
  else
  {
    finishSubmission(order, std::nullopt);
  }
  releaseHeldRequests();
}

void SimulatedExecutor::finishSubmission(Order& order, std::optional<int64_t> ackAtNs)
{
  emitInHand(OrderEventStatus::ACCEPTED, order);
  placeOrder(order, ackAtNs ? Arrival::ACKNOWLEDGED : Arrival::SUBMITTED,
             ackAtNs.value_or(_clock.nowNs().raw()), isConditionalOrder(order.type));
  releaseHeldRequests();
}

void SimulatedExecutor::placeOrder(Order order, Arrival arrival, int64_t arrivedNs,
                                   bool waitsForTrigger)
{
  if (takeEndedLeg(order.id) || (!_legToBracket.empty() && !cutToBracket(order)))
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
    if (!cutToPosition(order))
    {
      refuse(order, arrival, "reduce_only");
      return;
    }
    if (order.type == OrderType::TRAILING_STOP)
    {
      _trailing_states.emplace_back(order.id, startTrailing(order));
    }
    _conditional_orders.push_back(order);
    noteExpiry(order);
    emitEvent(OrderEventStatus::PENDING_TRIGGER, order);
    return;
  }
  enterBook(order, arrival);
}

void SimulatedExecutor::refuse(const Order& order, Arrival arrival, const char* reason)
{
  if (arrival == Arrival::REPLACED)
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    return;
  }
  _iceberg.erase(order.id);
  emitRejected(order, reason);
}

int64_t SimulatedExecutor::tradableRaw(const Order& order) const
{
  const int64_t leftRaw = order.quantity.raw() - order.filledQuantity.raw();
  if (!order.flags.reduceOnly)
  {
    return leftRaw;
  }
  const int64_t netRaw = netPositionRaw(order.symbol);
  return std::min(leftRaw, std::max<int64_t>(0, order.side == Side::SELL ? netRaw : -netRaw));
}

int64_t SimulatedExecutor::tradableAtOnceRaw(const Order& order) const
{
  const auto iceberg = _iceberg.find(order.id);
  const bool showsOneSlice = iceberg != _iceberg.end() && iceberg->second.refreshLatencyNs > 0;
  return showsOneSlice ? std::min(tradableRaw(order), exposedRaw(order)) : tradableRaw(order);
}

bool SimulatedExecutor::cutToPosition(Order& order)
{
  if (!order.flags.reduceOnly)
  {
    return true;
  }
  const int64_t mayRaw = tradableRaw(order);
  if (mayRaw <= 0)
  {
    return false;
  }
  shrink(order, order.quantity.raw() - order.filledQuantity.raw() - mayRaw);
  return true;
}

void SimulatedExecutor::shrink(Order& order, int64_t byRaw)
{
  // The hidden part of an iceberg goes first.
  if (const auto iceberg = _iceberg.find(order.id); iceberg != _iceberg.end())
  {
    iceberg->second.hiddenRaw = std::max<int64_t>(0, iceberg->second.hiddenRaw - byRaw);
  }
  order.quantity = Quantity::fromRaw(order.quantity.raw() - byRaw);
}

void SimulatedExecutor::enterBook(Order& order, Arrival arrival, int64_t triggerBoundRaw)
{
  if (!cutToPosition(order))
  {
    refuse(order, arrival, "reduce_only");
    return;
  }
  const bool limited = fillsAsLimit(order.type);

  // POST_ONLY: reject any limit that would cross the book (taker semantics
  // are not allowed for post-only). Real exchanges reject these on submit;
  // the simulator must do the same so backtests don't silently fill them
  // as makers via the queue tracker on subsequent ticks.
  if (limited && isPostOnly(order) && crossesBook(order, triggerBoundRaw))
  {
    refuse(order, arrival, arrival == Arrival::SUBMITTED ? "" : "late_post_only_crossed");
    return;
  }

  // FOK: must fully fill or reject. The simulator only tracks top-of-
  // book qty, so multi-level walking is approximated.
  //   AnyPrice    — accept if TOB crosses the order's limit and TOB
  //                 qty >= order qty. Deeper walks are a follow-up.
  //   SinglePrice — accept only if TOB price exactly matches the
  //                 order's limit AND TOB qty >= order qty; otherwise
  //                 reject with "fok_unfillable".
  if (limited && order.timeInForce == TimeInForce::FOK)
  {
    const MarketState& state = getMarketState(order.symbol);
    const bool buys = order.side == Side::BUY;
    const bool canCross = crossesBook(order, triggerBoundRaw);
    const bool exactLevel =
        order.price.raw() == (buys ? state.bestAskRaw : state.bestBidRaw);
    const bool sizeOk = (buys ? state.bestAskQtyRaw : state.bestBidQtyRaw) >=
                        order.quantity.raw() - order.filledQuantity.raw();
    if (!canCross || !sizeOk || (_fokMode == FokMode::SinglePrice && !exactLevel))
    {
      refuse(order, arrival,
             _fokMode == FokMode::SinglePrice && canCross && !exactLevel ? "fok_unfillable"
                                                                         : "fok_not_fillable");
      return;
    }
  }

  // The order is arriving, not resting: if it crosses, it is the aggressor and
  // it pays the touch.
  if (tryFillOrder(order, triggerBoundRaw))
  {
    return;
  }
  // IOC: cancel what did not trade instead of resting it.
  if (limited && order.timeInForce == TimeInForce::IOC)
  {
    finishOrder(order, OrderEventStatus::CANCELED);
    return;
  }
  restOrder(order);
  if (limited && !isPostOnly(order) && !armedPastItsLimit(order, triggerBoundRaw))
  {
    noteLeftover(order);
  }
}

TrailingState SimulatedExecutor::startTrailing(const Order& order)
{
  // Without a trade the stop starts from the price it would fill at. Without
  // that price either, the first trade starts it. So it does when the order has
  // no distance yet: a leg of a bracket gets one by a replace.
  const MarketState& state = getMarketState(order.symbol);
  const bool sells = order.side == Side::SELL;
  const bool hasDistance = order.trailingOffset.raw() > 0 || order.trailingCallbackRate > 0;
  TrailingState trailing;
  if (hasDistance && (state.hasTrade || (sells ? state.hasBid : state.hasAsk)))
  {
    const int64_t touchRaw = sells ? state.bestBidRaw : state.bestAskRaw;
    trailing.activationPrice = Price::fromRaw(state.hasTrade ? state.lastTradeRaw : touchRaw);
    trailing.currentTrigger = trailingTrigger(order, trailing.activationPrice);
    trailing.isStarted = true;
  }
  return trailing;
}

Price SimulatedExecutor::trailingTrigger(const Order& order, Price market) const
{
  const int64_t distanceRaw =
      order.trailingOffset.raw() > 0
          ? order.trailingOffset.raw()
          : mulDivI64(market.raw(), order.trailingCallbackRate, 10000);
  return Price::fromRaw(snapAgainstOwner(
      order.side == Side::SELL ? market.raw() - distanceRaw : market.raw() + distanceRaw,
      orderTickRaw(order.symbol), order.side));
}

void SimulatedExecutor::joinQueue(const Order& order)
{
  // A limit joins the queue at its level. An order the tracker never heard of
  // would wait behind nothing.
  if (fillsAsLimit(order.type) && _queueTracker.enabled())
  {
    _queueTracker.addOrder(order.symbol, order.side, order.price, order.id,
                           Quantity::fromRaw(exposedRaw(order)),
                           marketVolume(order.symbol, order.side, order.price));
  }
  _positionsStale = true;
}

void SimulatedExecutor::restOrder(const Order& order)
{
  joinQueue(order);
  _pending_orders.push_back(order);
  noteExpiry(order);
}

bool SimulatedExecutor::restsAsItStands(const Order& order)
{
  return fillsAsLimit(order.type) && !order.flags.reduceOnly &&
         order.timeInForce != TimeInForce::IOC && order.timeInForce != TimeInForce::FOK &&
         !crossesBook(order, 0) && !findLadder(order.symbol);
}

bool SimulatedExecutor::crossesBook(const Order& order, int64_t triggerBoundRaw)
{
  const bool buys = order.side == Side::BUY;
  if (armedPastItsLimit(order, triggerBoundRaw))
  {
    return false;
  }
  const MarketState& state = getMarketState(order.symbol);
  return buys ? state.hasAsk && order.price.raw() >= state.bestAskRaw
              : state.hasBid && order.price.raw() <= state.bestBidRaw;
}

const char* SimulatedExecutor::preventSelfTrade(Order& order)
{
  if (_stpMode == STPMode::None || order.price.isZero())
  {
    return nullptr;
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
        !better(order.price, existing.price) && !awaitsBar(existing.id) &&
        sameStpScope(existing.accountId, order.accountId))
    {
      crossed.emplace_back(existing.price, existing.id);
    }
  }
  if (crossed.empty())
  {
    return nullptr;
  }
  // It would trade with the best price first.
  std::ranges::stable_sort(crossed, [&](const auto& a, const auto& b)
                           { return better(a.first, b.first); });

  if (_stpMode == STPMode::CancelNewest)
  {
    return "stp_cancel_newest";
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
        shrink(*existing, newRaw);
        _queueTracker.resizeOrder(id, Quantity::fromRaw(exposedRaw(*existing)));
        return "stp_decrement_newest";
      }
      finishOrder(*existing, OrderEventStatus::CANCELED);
      if (newRaw == restingRaw)
      {
        return "stp_decrement_newest";
      }
      order.quantity = Quantity::fromRaw(newRaw - restingRaw);
      continue;
    }
    finishOrder(*existing, OrderEventStatus::CANCELED);
    if (_stpMode == STPMode::CancelBoth)
    {
      return "stp_cancel_both";
    }
  }
  return nullptr;
}

void SimulatedExecutor::cancelOrder(OrderId orderId)
{
  inRun([&]
        { requestCancel(orderId); });
}

void SimulatedExecutor::requestCancel(OrderId orderId)
{
  const Target of = namedNow(orderId);
  if (isNoneAhead() && !mustWait(BufferedAction::CANCEL, of, 0))
  {
    sendCancel(of);
    return;
  }
  hold({.action = BufferedAction::CANCEL, .of = of});
}

void SimulatedExecutor::cancelUnsent(OrderId orderId)
{
  // An order submitted and pulled inside the same bar callback never reached
  // the venue. Drop it where it waits, or the next bar's open would release
  // an order the strategy has already cancelled.
  const Order cancelled = *findUnsent(orderId);
  dropUnsent(orderId);
  finishOrder(cancelled, OrderEventStatus::CANCELED);
}

Order* SimulatedExecutor::findUnsent(OrderId orderId)
{
  const auto held = std::ranges::find(_heldBarOrders, orderId, &Order::id);
  if (held != _heldBarOrders.end())
  {
    return &*held;
  }
  for (std::optional<Order>* leg : _unsent)
  {
    if (*leg && (*leg)->id == orderId)
    {
      return &**leg;
    }
  }
  return nullptr;
}

void SimulatedExecutor::dropUnsent(OrderId orderId)
{
  std::erase_if(_heldBarOrders, [&](const Order& order)
                { return order.id == orderId; });
  for (std::optional<Order>* leg : _unsent)
  {
    if (*leg && (*leg)->id == orderId)
    {
      leg->reset();
    }
  }
}

std::optional<Order> SimulatedExecutor::sendAhead(const Order& first, const Order& next)
{
  return whileUnsent(next, [&]
                     { submit(first, /*holdsId=*/true); });
}

void SimulatedExecutor::cancelLinked(std::span<const OrderId> orderIds)
{
  std::vector<Order> ended;
  for (const OrderId id : orderIds)
  {
    if (const Order* live = findLiveOrder(id))
    {
      ended.push_back(*live);
      std::erase_if(_pendingSubmissions, [&](const PendingSubmission& submission)
                    { return submission.order.id == id; });
    }
    else if (const Order* unsent = findUnsent(id))
    {
      ended.push_back(*unsent);
      dropUnsent(id);
    }
    else if (isTaken(id))
    {
      _endedLegs.push_back(id);
    }
  }
  finishOrders(ended, OrderEventStatus::CANCELED);
}

void SimulatedExecutor::cancelOtherLeg(std::optional<uint64_t> pair)
{
  if (!pair)
  {
    return;
  }
  if (const std::optional<OrderId> other = _compositeLogic.endPair(*pair))
  {
    cancelLinked({&*other, 1});
  }
}

void SimulatedExecutor::cancelEveryOrder()
{
  std::vector<Order> ended;
  const auto take = [&](const Order& order)
  {
    if (_liquidationFills.contains(order.id))
    {
      return false;
    }
    ended.push_back(order);
    return true;
  };
  std::erase_if(_pending_orders, take);
  std::erase_if(_conditional_orders, take);
  std::erase_if(_heldBarOrders, take);
  std::erase_if(_pendingSubmissions, [&](const PendingSubmission& submission)
                { return take(submission.order); });
  // Held under the id of an order that was going to end first.
  std::vector<Order> withoutId;
  std::erase_if(_outageBuffer, [&](const BufferedRequest& held)
                {
                  if (held.action != BufferedAction::SUBMIT)
                  {
                    return !_liquidationFills.contains(held.of.id);
                  }
                  if (held.holdsId)
                  {
                    return take(held.order);
                  }
                  withoutId.push_back(held.order);
                  return true; });
  finishOrders(ended, OrderEventStatus::CANCELED);
  for (const Order& order : withoutId)
  {
    if (takeId(order.id))
    {
      finishOrder(order, OrderEventStatus::CANCELED);
    }
    else
    {
      emitRefused(OrderEventStatus::REJECTED, order, kRejectDuplicateOrderId);
    }
  }
}

std::vector<Order> SimulatedExecutor::limitsBefore(SymbolId symbol, Price from,
                                                   Price target) const
{
  std::vector<Order> found;
  const bool down = target < from;
  for (const Order& order : _pending_orders)
  {
    if (order.symbol != symbol || !fillsAsLimit(order.type) ||
        (order.side == Side::BUY) != down || tradableAtOnceRaw(order) <= 0 || awaitsBar(order.id))
    {
      continue;
    }
    if (down ? order.price > target && order.price <= from
             : order.price < target && order.price >= from)
    {
      found.push_back(order);
    }
  }
  std::ranges::stable_sort(found, [&](const Order& a, const Order& b)
                           { return down ? a.price > b.price : a.price < b.price; });
  return found;
}

bool SimulatedExecutor::takeEndedLeg(OrderId orderId)
{
  return std::erase(_endedLegs, orderId) > 0;
}

void SimulatedExecutor::sendCancel(const Target& of, std::optional<int64_t> wayOfAll)
{
  if (isUnsent(of))
  {
    cancelUnsent(of.id);
    return;
  }
  const bool there = of.order != 0;
  const PendingSubmission* inFlight = there ? findInFlight(of.id) : nullptr;
  const Order* live = there ? findWorkingOrder(of.id) : nullptr;
  if (live == nullptr && inFlight != nullptr)
  {
    live = &inFlight->order;
  }
  const PendingReplace* coming = of.comesWith != 0 ? findReplace(of.comesWith) : nullptr;
  if (!wayOfAll && _hasRateLimit &&
      !_rateLimit.tryConsume(RateLimitPolicy::ActionKind::Cancel,
                             _clock.nowNs().raw()))
  {
    if (live != nullptr)
    {
      emitEvent(OrderEventStatus::REJECTED_RATE_LIMIT, *live);
    }
    else if (coming != nullptr)
    {
      emitRefused(OrderEventStatus::REJECTED_RATE_LIMIT, coming->newOrder, "");
    }
    return;
  }
  if (live == nullptr && coming == nullptr)
  {
    return;
  }

  const int64_t wayNs = wayOfAll ? *wayOfAll : sampleOrderLatency();
  const int64_t ackNs = wayNs + sampleAck(_cancelAckDist);
  if (ackNs <= 0 && inFlight == nullptr && coming == nullptr)
  {
    finishOrder(*live, OrderEventStatus::CANCELED);
    return;
  }
  // The order stays where it is until the ack, so it can still fill in the
  // race window. The cancel of an order on its way to the venue reaches it
  // after the order does, and so does that of an order a replacement brings.
  PendingCancel cancel{.orderId = of.id, .ackAtNs = _clock.nowNs().raw() + ackNs};
  const auto follow = [&](const auto& first)
  {
    cancel.ackAtNs = std::max(cancel.ackAtNs, first.ackAtNs);
    cancel.forNextEvent = ackNs <= 0 && first.forNextEvent;
  };
  if (inFlight != nullptr)
  {
    follow(*inFlight);
  }
  if (coming != nullptr)
  {
    follow(*coming);
    cancel.comesWith = coming->seq;
  }
  cancel.seq = ++_requestSeq;
  _pendingCancels.push_back(cancel);
  _firstDueNs = std::min(_firstDueNs, cancel.ackAtNs);
  if (coming != nullptr)
  {
    emitAhead(OrderEventStatus::PENDING_CANCEL, *coming);
    return;
  }
  emitEvent(OrderEventStatus::PENDING_CANCEL, *live);
}

void SimulatedExecutor::cancelAllOrders(SymbolId symbol)
{
  inRun([&]
        { requestCancelAll(symbol); });
}

void SimulatedExecutor::requestCancelAll(SymbolId symbol)
{
  // The orders are the ones that are there now. A callback can submit more of
  // them before the simulator is brought up to this request.
  std::vector<Target> ready;
  std::vector<BufferedRequest> waiting;
  const bool goesFirst = isNoneAhead();
  const uint64_t seq = nextHeldSeq();
  const uint64_t lastOrder = _idSerial;
  const auto collect = [&](const Order& order, const Target& of)
  {
    if (order.symbol != symbol)
    {
      return;
    }
    if (goesFirst && !mustWait(BufferedAction::CANCEL, of, 0))
    {
      ready.push_back(of);
      return;
    }
    waiting.push_back({.action = BufferedAction::CANCEL,
                       .of = of,
                       .seq = seq,
                       .cancelAll = true,
                       .inHand = true});
  };
  const auto collectLive = [&](const Order& order)
  { collect(order, {.id = order.id, .order = _heldIds.at(order.id).order}); };
  if (!_waitingRecords.empty())
  {
    // A bar among them sends the orders held for it.
    std::ranges::for_each(_heldBarOrders, collectLive);
  }
  std::ranges::for_each(_pending_orders, collectLive);
  std::ranges::for_each(_conditional_orders, collectLive);
  std::ranges::for_each(_pendingSubmissions, collectLive, &PendingSubmission::order);
  for (const Order* order : _betweenBooks)
  {
    collectLive(*order);
  }
  for (const BufferedRequest& held : _outageBuffer)
  {
    if (held.action == BufferedAction::SUBMIT)
    {
      collect(held.order, held.holdsId ? held.of : Target{.id = held.of.id, .comesWith = held.seq});
    }
  }
  std::ranges::move(waiting, std::back_inserter(_outageBuffer));
  whileInHand(seq, [&]
              {
                catchUp();
                const int64_t wayNs = wayOfCancelAll(ready, seq);
                sendCancelAll(ready, wayNs, takeUnsent(symbol, lastOrder));
                followVenue(/*marketEvent=*/false, _clock.nowNs().raw()); });
  if (_inTurn)
  {
    releaseInTurn(seq);
    return;
  }
  releaseHeldRequests();
}

std::vector<Order> SimulatedExecutor::takeUnsent(SymbolId symbol, uint64_t lastOrder)
{
  std::vector<Order> unsent;
  std::erase_if(_heldBarOrders, [&](const Order& order)
                {
                  if (order.symbol != symbol || _heldIds.at(order.id).order > lastOrder)
                  {
                    return false;
                  }
                  unsent.push_back(order);
                  return true; });
  for (std::optional<Order>* leg : _unsent)
  {
    if (*leg && (*leg)->symbol == symbol)
    {
      unsent.push_back(**leg);
      leg->reset();
    }
  }
  return unsent;
}

int64_t SimulatedExecutor::wayOfCancelAll(const std::vector<Target>& orders, uint64_t seq)
{
  if (!_latency || orders.empty())
  {
    return 0;
  }
  const int64_t wayNs = sampleOrderLatency();
  for (BufferedRequest& held : _outageBuffer)
  {
    if (held.seq == seq)
    {
      held.wayNs = wayNs;
    }
  }
  return wayNs;
}

void SimulatedExecutor::sendCancelAll(const std::vector<Target>& orders, int64_t wayNs,
                                      std::vector<Order> cancelled)
{
  struct Targets
  {
    explicit Targets(std::vector<Target>& list) : all(list), begin(list.size()) {}
    ~Targets() { all.resize(std::min(begin, all.size())); }
    Targets(const Targets&) = delete;
    Targets& operator=(const Targets&) = delete;
    std::vector<Target>& all;
    size_t begin;
  };
  const Targets targets{_cancelTargets};
  if (wayNs > 0 || !_cancelAckDist.isInstant())
  {
    std::ranges::copy(orders, std::back_inserter(_cancelTargets));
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
    for (const Target& of : orders)
    {
      const auto it =
          std::ranges::lower_bound(working, of.id, {}, &std::pair<OrderId, const Order*>::first);
      if (it != working.end() && it->first == of.id)
      {
        cancelled.push_back(*it->second);
      }
      else
      {
        _cancelTargets.push_back(of);
      }
    }
  }
  finishOrders(cancelled, OrderEventStatus::CANCELED);
  for (size_t i = targets.begin; i < _cancelTargets.size(); ++i)
  {
    if (const Target of = _cancelTargets[i]; isThere(of))
    {
      sendCancel(of, wayNs);
    }
  }
}

void SimulatedExecutor::replaceOrder(OrderId oldOrderId, const Order& newOrder)
{
  inRun([&]
        { requestReplace(oldOrderId, newOrder); });
}

void SimulatedExecutor::replaceAsOf(OrderId oldOrderId, const Order& newOrder,
                                    Quantity filledBefore)
{
  inRun([&]
        { requestReplace(oldOrderId, newOrder, filledBefore); });
}

void SimulatedExecutor::requestReplace(OrderId oldOrderId, const Order& newOrder,
                                       Quantity filledBefore)
{
  // A replacement the venue would not take as a new order is refused and the
  // original order stays as it was.
  if (const char* why = replacementRefusal(newOrder))
  {
    prepareRequest();
    const Order* old = findOrder(oldOrderId);
    if (old == nullptr)
    {
      old = findLiveOrder(oldOrderId);
    }
    emitReplaceRejected(old != nullptr ? *old : underId(oldOrderId, newOrder), newOrder, why);
    releaseHeldRequests();
    return;
  }
  const std::optional<int64_t> sentOnBarNs =
      _barCallbackDepth > 0 ? std::optional(_clock.nowNs().raw()) : std::nullopt;
  const Target of = namedNow(oldOrderId);
  if (isNoneAhead() && !mustWait(BufferedAction::REPLACE, of, 0))
  {
    sendReplace(of, newOrder, ++_requestSeq, sentOnBarNs, filledBefore);
    return;
  }
  hold({.action = BufferedAction::REPLACE,
        .order = newOrder,
        .of = of,
        .sentOnBarNs = sentOnBarNs,
        .filledBefore = filledBefore});
}

void SimulatedExecutor::replaceUnsent(OrderId oldOrderId, const Order& newOrder, uint64_t seq)
{
  // The venue never saw the original, so there is nothing to cancel and the
  // replacement inherits its place in the hold list.
  Order* unsent = findUnsent(oldOrderId);
  if (newOrder.id != oldOrderId && isTaken(newOrder.id))
  {
    emitReplaceRejected(*unsent, newOrder, kRejectDuplicateOrderId);
    return;
  }
  const Order old = std::exchange(*unsent, newOrder);
  // From an event of the bar being walked the prices still to come are newer
  // than the replacement; anywhere else it is as old as the clock says.
  unsent->createdAt = _walkedSymbol == old.symbol ? old.createdAt : fromUnixNs(_clock.nowNs());
  renameOrder(old.id, newOrder.id, seq);
  emitReplacement(OrderEventStatus::REPLACED, old, newOrder);
}

const char* SimulatedExecutor::replacementRefusal(const Order& newOrder) const
{
  const int64_t tickRaw = orderTickRaw(newOrder.symbol);
  if (const char* why = offTickReason(newOrder, tickRaw))
  {
    return why;
  }
  // A trailing stop is placed with an offset and no trigger; a replacement
  // may name one, and it has to sit on the grid like any other trigger.
  if (newOrder.type == OrderType::TRAILING_STOP && tickRaw > 0 &&
      newOrder.triggerPrice.raw() % tickRaw != 0)
  {
    return kRejectTriggerOffTick;
  }
  if (const char* why = offLotReason(newOrder, orderLotRaw(newOrder.symbol)))
  {
    return why;
  }
  return postOnlyMarketReason(newOrder);
}

void SimulatedExecutor::sendReplace(const Target& of, const Order& newOrder, uint64_t seq,
                                    std::optional<int64_t> sentOnBarNs, Quantity filledBefore)
{
  if (isUnsent(of))
  {
    settleBehindChange(seq, newOrder.id, of);
    replaceUnsent(of.id, newOrder, seq);
    return;
  }
  // The order rests in the book, still waits on its trigger, or is on its way
  // to the venue, by itself or with a replacement. Anything else -- an id never
  // seen, an order already filled or cancelled -- is refused, so the caller
  // hears that nothing changed.
  const bool there = of.order != 0;
  const PendingSubmission* inFlight = there ? findInFlight(of.id) : nullptr;
  const Order* live = there ? findWorkingOrder(of.id) : nullptr;
  if (live == nullptr && inFlight != nullptr)
  {
    live = &inFlight->order;
  }
  const PendingReplace* coming = of.comesWith != 0 ? findReplace(of.comesWith) : nullptr;
  if (coming != nullptr)
  {
    live = &coming->newOrder;
  }
  if (live == nullptr)
  {
    refuseBehind(seq, newOrder.id);
    emitReplaceRejected(underId(of.id, newOrder), newOrder, kRejectUnknownOrder);
    return;
  }
  PendingReplace replace{.orderId = of.id,
                         .newOrder = newOrder,
                         .asked = seq,
                         .filledSince = filledBefore,
                         .sentOnBarNs = sentOnBarNs};
  if (!_whileHeld.empty())
  {
    replace.filledSince += bringUpToDate(replace.newOrder, seq, orderBehind(of));
  }
  const bool untriggered =
      coming != nullptr
          ? coming->bringsUntriggered
          : findPendingOrder(of.id) == nullptr && isConditionalOrder(live->type);
  // A stop stays a stop: its trigger bookkeeping follows its type.
  if (untriggered && newOrder.type != live->type)
  {
    refuseBehind(seq, newOrder.id);
    emitReplaceRejected(*live, replace.newOrder, kRejectReplaceChangesType);
    return;
  }

  if (_hasRateLimit &&
      !_rateLimit.tryConsume(RateLimitPolicy::ActionKind::Replace,
                             _clock.nowNs().raw()))
  {
    refuseBehind(seq, newOrder.id);
    if (coming != nullptr)
    {
      emitRefused(OrderEventStatus::REJECTED_RATE_LIMIT, *live, "");
      return;
    }
    emitEvent(OrderEventStatus::REJECTED_RATE_LIMIT, *live);
    return;
  }

  const bool becomesConditional =
      isConditionalOrder(newOrder.type) && newOrder.type != live->type;
  replace.untriggered = untriggered;
  replace.bringsUntriggered = untriggered || becomesConditional;
  const int64_t ackNs = sampleOrderLatency() + sampleAck(_replaceAckDist);
  // Inside a next-event window the change of an order in the book waits like a
  // submit does. One that waits on its trigger meets no price before that event.
  const bool waitsForEvent = _nextEventDepth > 0 && !untriggered;
  if (ackNs <= 0 && inFlight == nullptr && coming == nullptr && !waitsForEvent)
  {
    settleBehindChange(seq, newOrder.id, of);
    applyReplace(replace, /*acknowledged=*/false);
    return;
  }
  // The original stays in force until the ack, and can still fill or trigger
  // in the race window.
  replace.ackAtNs = _clock.nowNs().raw() + ackNs;
  replace.forNextEvent = ackNs <= 0 && waitsForEvent;
  const auto follow = [&](const auto& first)
  {
    replace.ackAtNs = std::max(replace.ackAtNs, first.ackAtNs);
    replace.forNextEvent = ackNs <= 0 && first.forNextEvent;
  };
  if (inFlight != nullptr)
  {
    follow(*inFlight);
  }
  if (coming != nullptr)
  {
    follow(*coming);
    replace.comesWith = coming->seq;
  }
  replace.seq = ++_requestSeq;
  _pendingReplaces.push_back(replace);
  _firstDueNs = std::min(_firstDueNs, replace.ackAtNs);
  // The order that has the id goes first, then the one that is the first to come.
  settleBehind(seq, newOrder.id, [&](const Target& without)
               {
                 const PendingReplace* earlier = findReplace(without.comesWith);
                 const bool isBeforeIt =
                     isThere(without) ||
                     (earlier != nullptr && earlier->ackAtNs <= replace.ackAtNs);
                 return isBeforeIt ? without
                                   : Target{.id = newOrder.id, .comesWith = replace.seq}; });
  if (coming != nullptr)
  {
    emitAhead(OrderEventStatus::REPLACE_SUBMITTED, *coming, replace.newOrder);
    return;
  }
  emitReplacement(OrderEventStatus::REPLACE_SUBMITTED, *live, replace.newOrder);
}

void SimulatedExecutor::applyReplace(PendingReplace& replace, bool acknowledged)
{
  const OrderId id = replace.orderId;
  const auto find = [&]
  {
    Order* live = replace.untriggered ? findConditionalOrder(id) : findPendingOrder(id);
    // It triggered inside the window. The replacement was written for an
    // order still waiting on its trigger, so it is refused and the triggered
    // order works on as placed.
    if (const Order* fired = live == nullptr ? findPendingOrder(id) : nullptr)
    {
      emitReplaceRejected(*fired, replace.newOrder, kRejectLateReplaceAfterTrigger);
    }
    // The replacement before this one has made it an order that waits on its
    // trigger.
    else if (Order* waiting = live == nullptr ? findConditionalOrder(id) : nullptr)
    {
      if (replace.newOrder.type != waiting->type)
      {
        emitReplaceRejected(*waiting, replace.newOrder, kRejectReplaceChangesType);
        return live;
      }
      replace.untriggered = true;
      live = waiting;
    }
    return live;
  };

  Order* live = find();
  if (live == nullptr)
  {
    return;
  }
  const auto idTaken = [&]
  {
    if (replace.newOrder.id == id || !isTaken(replace.newOrder.id))
    {
      return false;
    }
    emitReplaceRejected(*live, replace.newOrder, kRejectDuplicateOrderId);
    return true;
  };
  if (idTaken())
  {
    return;
  }
  if (acknowledged)
  {
    const uint64_t order = _heldIds.at(id).order;
    {
      const Listed accepted{_acceptedReplaces, replace};
      emitReplacement(OrderEventStatus::REPLACE_ACCEPTED, *live, replace.newOrder);
    }
    // The callback may have re-entered and moved the books, or given the id to
    // another order: look again. An order that ended has answered its replaces.
    const HeldId* held = _heldIds.find(id);
    live = held != nullptr && held->order == order ? find() : nullptr;
    if (live == nullptr || idTaken())
    {
      return;
    }
    // What waited for the order it brings is about that order from here on.
    const auto settle = [&](auto& requests)
    {
      for (auto& request : requests)
      {
        if (request.comesWith == replace.seq)
        {
          request.comesWith = 0;
        }
      }
    };
    settle(_pendingCancels);
    settle(_pendingReplaces);
    for (BufferedRequest& request : _outageBuffer)
    {
      for (Target* of : {&request.of, &request.without})
      {
        *of = of->comesWith == replace.seq ? Target{.id = id, .order = order, .asked = replace.asked}
                                           : *of;
      }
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
    renameOrder(id, next.id, replace.asked);
    if (next.type == OrderType::TRAILING_STOP && !next.triggerPrice.isZero())
    {
      // Its trigger lives in the trailing state.
      for (auto& [trailingId, trailing] : _trailing_states)
      {
        if (trailingId == next.id)
        {
          trailing.currentTrigger = next.triggerPrice;
          trailing.isStarted = true;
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

  // The order keeps its place in the queue while it only gets smaller. One the
  // book reaches has no queue to keep a place in.
  const bool keepsPlace =
      !isLeftover(id) &&
      next.symbol == old.symbol && next.side == old.side && next.price == old.price &&
      next.timeInForce == old.timeInForce && next.flags.postOnly == old.flags.postOnly &&
      (next.type == old.type || (fillsAsLimit(next.type) && fillsAsLimit(old.type))) &&
      leftRaw > 0 && leftRaw <= oldLeftRaw && sliceRaw <= oldSliceRaw;
  if (keepsPlace)
  {
    const int64_t shownRaw = std::min(oldShownRaw, sliceRaw);
    renameOrder(id, next.id, replace.asked);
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
  std::optional<int64_t> sentOnBarNs = replace.sentOnBarNs;
  if (!sentOnBarNs)
  {
    const auto waiting = std::ranges::find(_awaitsBar, id, &AwaitsBar::orderId);
    if (waiting != _awaitsBar.end())
    {
      // From an event of the bar being walked the prices still to come are newer.
      sentOnBarNs = _walkedSymbol == waiting->symbol ? waiting->sentNs : _clock.nowNs().raw();
    }
  }
  detach(id);
  renameOrder(id, next.id, replace.asked);
  renewId(next.id);
  if (isIceberg)
  {
    _iceberg[next.id] = IcebergState{.hiddenRaw = leftRaw - sliceRaw,
                                     .visibleRaw = visibleRaw,
                                     .refreshLatencyNs = _icebergRefreshLatencyNs};
  }
  inHand(next, [&]
         { emitReplacement(OrderEventStatus::REPLACED, old, next); });
  if (leftRaw <= 0)
  {
    finishOrder(next, OrderEventStatus::CANCELED);
    releaseHeldRequests();
    return;
  }
  const bool waitsForTrigger = isConditionalOrder(next.type) && next.type != old.type;
  // A leg whose pair ended inside that callback ends now.
  if (sentOnBarNs && !waitsForTrigger && !std::ranges::contains(_endedLegs, next.id))
  {
    _pending_orders.push_back(next);
    noteExpiry(next);
    _awaitsBar.push_back({.orderId = next.id,
                          .symbol = next.symbol,
                          .sentNs = *sentOnBarNs,
                          .asked = _heldIds.at(next.id).since});
  }
  else
  {
    placeOrder(next, Arrival::REPLACED, acknowledged ? replace.ackAtNs : _clock.nowNs().raw(),
               waitsForTrigger);
  }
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
  _lastEmittedMarketPosition.erase(orderId);
  _iceberg.erase(orderId);
  std::erase_if(_leftovers, [&](const Leftover& rest)
                { return rest.orderId == orderId; });
  std::erase_if(_awaitsBar, [&](const AwaitsBar& waiting)
                { return waiting.orderId == orderId; });
}

bool SimulatedExecutor::awaitsBar(OrderId orderId) const
{
  return std::ranges::find(_awaitsBar, orderId, &AwaitsBar::orderId) != _awaitsBar.end();
}

size_t SimulatedExecutor::dropCancelsAbout(OrderId orderId)
{
  return _pendingCancels.empty()
             ? 0
             : std::erase_if(_pendingCancels, [&](const PendingCancel& cancel)
                             { return cancel.isAbout(orderId); });
}

std::vector<SimulatedExecutor::PendingReplace> SimulatedExecutor::takeReplacesAbout(OrderId orderId)
{
  std::vector<PendingReplace> taken;
  if (_pendingReplaces.empty() && _acceptedReplaces.empty())
  {
    return taken;
  }
  const auto take = [&](const PendingReplace& replace)
  { return replace.isAbout(orderId) && (taken.push_back(replace), true); };
  std::erase_if(_acceptedReplaces, [&](const PendingReplace* accepted)
                { return take(*accepted); });
  std::erase_if(_pendingReplaces, take);
  return taken;
}

void SimulatedExecutor::renameOrder(OrderId from, OrderId to, uint64_t asked)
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
  _heldIds.rename(from, to);
  HeldId& taken = _heldIds[to];
  taken.asked = asked;
  taken.since = ++_idSerial;
  move(_iceberg);
  move(_lastEmittedMarketPosition);
  _queueTracker.renameOrder(from, to);
  const auto rename = [&](OrderId& id)
  { id = id == from ? to : id; };
  const auto renameIn = [&](auto& requests)
  {
    for (auto& request : requests)
    {
      if (request.isAbout(from))
      {
        request.orderId = to;
      }
    }
  };
  renameIn(_pendingCancels);
  renameIn(_pendingReplaces);
  const auto renameOf = [&](Target& of)
  { of.id = of.order == taken.order ? to : of.id; };
  for (BufferedRequest& held : _outageBuffer)
  {
    renameOf(held.of);
    renameOf(held.without);
  }
  std::ranges::for_each(_cancelTargets, renameOf);
  for (auto& [id, trailing] : _trailing_states)
  {
    rename(id);
  }
  for (AwaitsBar& waiting : _awaitsBar)
  {
    rename(waiting.orderId);
  }
  _compositeLogic.renameOrder(from, to);
  move(_legToBracket);
  if (const auto leg = _legToBracket.find(to);
      leg != _legToBracket.end() && activeBracket(leg->second) != nullptr)
  {
    _brackets[leg->second.bracketId].*leg->second.leg = to;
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
  std::vector<PendingReplace> late;
  for (const Order& order : orders)
  {
    detach(order.id);
    dropCancelsAbout(order.id);
    std::ranges::move(takeReplacesAbout(order.id), std::back_inserter(late));
  }
  auto nextLate = late.cbegin();
  size_t told = 0;
  const uint64_t run = _run;
  try
  {
    while (told < orders.size())
    {
      const Order& order = orders[told++];
      leaveBracket(order.id);
      const std::optional<uint64_t> pair = _compositeLogic.leavePair(order.id);
      // An order the callback submits under the same id starts with its own
      // timestamps.
      const OrderEvent end = eventOf(status, order);
      freeId(order.id);
      tell(end);
      for (; nextLate != late.cend() && nextLate->orderId == order.id; ++nextLate)
      {
        refuseLate(*nextLate, end);
      }
      cancelOtherLeg(pair);
    }
  }
  catch (...)
  {
    if (run == _run)
    {
      for (const Order& untold : orders.subspan(told))
      {
        dropId(untold.id);
      }
    }
    throw;
  }
}

const Order* SimulatedExecutor::findWorkingOrder(OrderId orderId)
{
  const Order* resting = findPendingOrder(orderId);
  return resting != nullptr ? resting : findConditionalOrder(orderId);
}

const Order* SimulatedExecutor::findLiveOrder(OrderId orderId)
{
  if (const Order* order = findWorkingOrder(orderId))
  {
    return order;
  }
  const PendingSubmission* inFlight = findInFlight(orderId);
  return inFlight != nullptr ? &inFlight->order : nullptr;
}

bool SimulatedExecutor::isFree(OrderId id, uint64_t besides) const
{
  return !isTaken(id) &&
         std::ranges::none_of(_outageBuffer, [&](const BufferedRequest& held)
                              { return held.action == BufferedAction::SUBMIT &&
                                       held.order.id == id && held.seq != besides; });
}

bool SimulatedExecutor::isSameOrder(OrderId id, uint64_t serial) const
{
  const HeldId* held = _heldIds.find(id);
  return held != nullptr && held->since <= serial;
}

void SimulatedExecutor::giveUp(OrderId id)
{
  detach(id);
  dropCancelsAbout(id);
  takeReplacesAbout(id);
  dropId(id);
}

void SimulatedExecutor::freeId(OrderId id)
{
  _heldIds.erase(id);
  _legToBracket.erase(id);
  if (!_endedLegs.empty())
  {
    std::erase(_endedLegs, id);
  }
}

void SimulatedExecutor::dropId(OrderId id)
{
  leaveBracket(id);
  _compositeLogic.unlink(id);
  freeId(id);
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

const SimulatedExecutor::PendingReplace* SimulatedExecutor::findComing(OrderId orderId) const
{
  // The one accepted last is applied first.
  for (const PendingReplace* accepted : _acceptedReplaces | std::views::reverse)
  {
    if (accepted->newOrder.id == orderId)
    {
      return accepted;
    }
  }
  const PendingReplace* first = nullptr;
  for (const PendingReplace& replace : _pendingReplaces)
  {
    if (replace.newOrder.id == orderId &&
        (first == nullptr || replace.ackAtNs < first->ackAtNs))
    {
      first = &replace;
    }
  }
  return first;
}

const SimulatedExecutor::PendingReplace* SimulatedExecutor::findReplace(uint64_t seq) const
{
  const auto pending = std::ranges::lower_bound(_pendingReplaces, seq, {}, &PendingReplace::seq);
  if (pending != _pendingReplaces.end() && pending->seq == seq)
  {
    return &*pending;
  }
  const auto accepted = std::ranges::find(_acceptedReplaces, seq, &PendingReplace::seq);
  return accepted != _acceptedReplaces.end() ? *accepted : nullptr;
}

OrderId SimulatedExecutor::originOf(const PendingReplace& replace) const
{
  const PendingReplace* first = &replace;
  while (first != nullptr && first->comesWith != 0)
  {
    first = findReplace(first->comesWith);
  }
  return first != nullptr ? first->orderId : 0;
}

void SimulatedExecutor::carryOutDue(int64_t untilNs)
{
  deliverAcks(untilNs);
  expireOrders(untilNs);
}

int64_t SimulatedExecutor::nextDueAfter(int64_t ns) const
{
  int64_t nextNs = std::numeric_limits<int64_t>::max();
  if (_firstExpiryNs > ns)
  {
    nextNs = _firstExpiryNs;
  }
  const auto look = [&](const auto& acks)
  {
    for (const auto& ack : acks)
    {
      if (ack.ackAtNs > ns)
      {
        nextNs = std::min(nextNs, ack.ackAtNs);
      }
    }
  };
  look(_pendingSubmissions);
  look(_pendingCancels);
  look(_pendingReplaces);
  return nextNs;
}

void SimulatedExecutor::countLate(RateLimitPolicy::ActionKind action)
{
  if (_hasRateLimit)
  {
    _rateLimit.tryConsume(action, _clock.nowNs().raw());
  }
}

void SimulatedExecutor::settleNow()
{
  inRun([&]
        {
          prepareRequest();
          const int64_t now = _clock.nowNs().raw();
          if (_venue != nullptr && !_venue->isUp(now))
          {
            return;
          }
          settleWaiting(now);
          // One that came in between two events of the market meets the prices
          // that stand.
          if (_conditional_orders.empty())
          {
            return;
          }
          std::vector<SymbolId> symbols;
          for (const Order& order : _conditional_orders)
          {
            if (isTriggered(order))
            {
              symbols.push_back(order.symbol);
            }
          }
          std::ranges::for_each(symbols, [&](SymbolId symbol)
                                { processConditionalOrders(symbol); }); });
}

void SimulatedExecutor::settleWaiting(int64_t atNs)
{
  carryOutDue(atNs);
  if (!_outageBuffer.empty())
  {
    releaseHeldRequests();
    expireOrders(atNs);
  }
  if (!_iceberg.empty())
  {
    std::ranges::for_each(_pending_orders, [&](const Order& order)
                          { maybeRefreshIceberg(order, atNs); });
  }
}

int64_t SimulatedExecutor::lossOfBook(SymbolId symbol)
{
  const MarketState& state = getMarketState(symbol);
  const auto loss =
      std::ranges::upper_bound(_bookLosses, state.bookNs, {}, &BookLoss::beforeNs);
  return state.touch != TouchSource::BOOK || loss == _bookLosses.end()
             ? std::numeric_limits<int64_t>::max()
             : loss->metUntilNs;
}

int64_t SimulatedExecutor::standsUntil(SymbolId symbol, int64_t nextNs)
{
  return getMarketState(symbol).touch == TouchSource::BOOK
             ? std::min(bookLostAt(symbol), nextNs - 1)
             : std::numeric_limits<int64_t>::min();
}

void SimulatedExecutor::takeWaitingRecords()
{
  try
  {
    while (!_waitingRecords.empty())
    {
      _walksBar = false;
      WaitingRecord& first = *_waitingRecords.first;
      const int64_t atNs = first.atNs;
      const bool allowed = first.gate == nullptr || feedAllowed(first.gate, atNs);
      if (_waitingRecords.empty())
      {
        return;
      }
      if (!allowed)
      {
        _waitingRecords.dropFirst();
        continue;
      }
      first.gate = nullptr;
      if (first.book == nullptr)
      {
        _waitingRecords.dropFirst();
        first.apply(atNs);
        continue;
      }
      const SymbolId symbol = first.book->symbol;
      const size_t heldBefore = _outageBuffer.size();
      deliverAcks(standsUntil(symbol, atNs), /*beforeEvent=*/true);
      // Requests an outage has held wait for the new prices, but they go out ahead
      // of one a callback has just made.
      if (_outageBuffer.size() > heldBefore)
      {
        releaseHeldRequests();
      }
      if (!_waitingRecords.empty())
      {
        layBook(symbol, first.book->bids, first.book->asks, first.book->wholeDepth, atNs);
        _waitingRecords.dropFirst();
      }
      meetBook(symbol, atNs);
    }
  }
  catch (...)
  {
    // The books have come all the same, unless the venue hid them. The records
    // go with the calls this unwinds, so none may stay in the list.
    for (WaitingRecords left = std::exchange(_waitingRecords, {}); !left.empty(); left.dropFirst())
    {
      const WaitingRecord& record = *left.first;
      if (record.book != nullptr &&
          (record.gate == nullptr || !_venue || ((*_venue).*record.gate)(record.atNs)))
      {
        layBook(record.book->symbol, record.book->bids, record.book->asks,
                record.book->wholeDepth, record.atNs);
      }
    }
    throw;
  }
}

void SimulatedExecutor::catchUp()
{
  if (!_waitingRecords.empty() && !_walksBar &&
      _waitingRecords.first->atNs < _clock.nowNs().raw())
  {
    takeWaitingRecords();
  }
}

int64_t SimulatedExecutor::listDue(int64_t untilNs, bool beforeEvent,
                                   std::vector<std::pair<int64_t, uint64_t>>& due)
{
  int64_t restDueNs = std::numeric_limits<int64_t>::max();
  const auto place = [](const auto& ack)
  { return std::pair{ack.ackAtNs, ack.seq}; };
  const auto list = [&](const auto& ack, bool isDue)
  {
    if (isDue)
    {
      due.push_back(place(ack));
    }
    else
    {
      restDueNs = std::min(restDueNs, ack.ackAtNs);
    }
  };
  const auto isDue = [&](const auto& ack)
  { return ack.ackAtNs <= untilNs && !(beforeEvent && ack.forNextEvent); };
  const auto submissionWaits = [&](const PendingSubmission& submission)
  { return (beforeEvent && submission.forNextEvent) || waitsForBook(submission); };
  bool anySubmissionWaits = false;
  for (const PendingSubmission& submission : _pendingSubmissions)
  {
    const bool reached = submission.ackAtNs <= untilNs;
    const bool waits = reached && submissionWaits(submission);
    anySubmissionWaits = anySubmissionWaits || waits;
    list(submission, reached && !waits);
  }
  // A request does not overtake an earlier one about the same order, and waits
  // while that order is in no book or has a replace that is being accepted.
  const auto waitsBehind = [&](const auto& ack)
  {
    const PendingSubmission* inFlight = anySubmissionWaits ? findInFlight(ack.orderId) : nullptr;
    return (inFlight != nullptr && submissionWaits(*inFlight)) ||
           std::ranges::any_of(_betweenBooks, [&](const Order* order)
                               { return ack.isAbout(order->id); }) ||
           std::ranges::any_of(_acceptedReplaces, [&](const PendingReplace* accepted)
                               { return ack.isAbout(accepted->orderId); }) ||
           (!_bookLosses.empty() &&
            std::ranges::any_of(_pendingReplaces, [&](const PendingReplace& earlier)
                                { return earlier.isAbout(ack.orderId) &&
                                         place(earlier) < place(ack) && waitsForBook(earlier); }));
  };
  // And none overtakes the replacement that brings its order.
  const auto isStillComing = [&](const auto& ack)
  {
    if (ack.comesWith == 0)
    {
      return false;
    }
    const PendingReplace* coming = findReplace(ack.comesWith);
    return coming != nullptr && !std::ranges::contains(due, place(*coming));
  };
  for (const PendingReplace& replace : _pendingReplaces)
  {
    list(replace, isDue(replace) && !waitsForBook(replace) && !waitsBehind(replace) &&
                      !isStillComing(replace));
  }
  for (const PendingCancel& cancel : _pendingCancels)
  {
    list(cancel, isDue(cancel) && !waitsBehind(cancel) && !isStillComing(cancel));
  }
  return restDueNs;
}

void SimulatedExecutor::deliverAcks(int64_t untilNs, bool beforeEvent)
{
  if (untilNs < _firstDueNs)
  {
    return;
  }
  const InTurn turn{*this};
  const uint64_t seqBefore = _requestSeq;
  // A callback may get here again, and needs a list of its own.
  std::vector<std::pair<int64_t, uint64_t>> due = std::exchange(_spareDue, {});
  due.clear();
  const int64_t restDueNs = listDue(untilNs, beforeEvent, due);
  std::ranges::sort(due);
  // A request made by a callback on the way meets the next event.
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
    // One that had no book to meet when it was due arrives with the first.
    const auto arrivedNs = [&](const auto& ack, SymbolId symbol)
    {
      return ack.forNextEvent ? ack.ackAtNs : std::max(ack.ackAtNs, getMarketState(symbol).bookNs);
    };
    if (auto submission = take(_pendingSubmissions))
    {
      finishSubmission(submission->order, arrivedNs(*submission, submission->order.symbol));
    }
    else if (const auto cancel = take(_pendingCancels))
    {
      // One whose order did not come has nothing to cancel.
      if (const Order* live = cancel->comesWith == 0 ? findLiveOrder(cancel->orderId) : nullptr)
      {
        finishOrder(*live, OrderEventStatus::CANCELED);
      }
    }
    else if (auto replace = take(_pendingReplaces))
    {
      if (replace->comesWith != 0)
      {
        emitReplaceRejected(underId(replace->orderId, replace->newOrder), replace->newOrder,
                            kRejectUnknownOrder);
        continue;
      }
      replace->ackAtNs = arrivedNs(*replace, replace->newOrder.symbol);
      applyReplace(*replace, /*acknowledged=*/true);
    }
  }
  if (_requestSeq == seqBefore)
  {
    _firstDueNs = restDueNs;
  }
  _spareDue = std::move(due);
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
    // One that waits for a bar still meets the bar its time ends with.
    if (ranOut(order, awaitsBar(order.id) ? untilNs - 1 : untilNs))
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
  if (distribution.isInstant())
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
  inRun([&]
        { submitPair(params.order1, params.order2); });
}

void SimulatedExecutor::submitPair(Order first, Order second)
{
  catchUp();
  if (first.id == second.id || !isFree(first.id) || !isFree(second.id))
  {
    emitRefused(OrderEventStatus::REJECTED, first, kRejectDuplicateOrderId);
    emitRefused(OrderEventStatus::REJECTED, second, kRejectDuplicateOrderId);
    return;
  }
  takeId(first.id);
  takeId(second.id);
  _compositeLogic.registerOCO(first.id, second.id);
  // The first leg can end before the call returns, and take the second with it.
  if (const std::optional<Order> next = sendAhead(first, second))
  {
    submit(*next, /*holdsId=*/true);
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

constexpr std::array kBracketLegs{&BracketStatus::entryOrderId, &BracketStatus::tpOrderId,
                                  &BracketStatus::stopOrderId};
}  // namespace

void SimulatedExecutor::submitBracket(const BracketOrder& bracket)
{
  inRun([&]
        { openBracket(bracket); });
}

void SimulatedExecutor::openBracket(const BracketOrder& bracket)
{
  catchUp();
  BracketStatus status;
  status.bracketId = bracket.bracketId;
  status.entryOrderId = bracket.bracketId * 3 + 0;
  status.tpOrderId = bracket.bracketId * 3 + 1;
  status.stopOrderId = bracket.bracketId * 3 + 2;
  const Order entry = legToOrder(bracket.entry, status.entryOrderId, bracket.symbol,
                                 bracket.entry.quantity);

  const auto before = _activeBrackets.find(bracket.bracketId);
  bool refused = !isFree(status.entryOrderId) || !isFree(status.tpOrderId) ||
                 !isFree(status.stopOrderId);
  if (before != _activeBrackets.end())
  {
    // Its legs can have other ids by now.
    const BracketStatus& working = _brackets[bracket.bracketId];
    refused = refused ||
              std::ranges::any_of(kBracketLegs, [&](const auto leg)
                                  { return isLeg(working.*leg, {.bracketId = bracket.bracketId,
                                                                .serial = before->second.serial,
                                                                .leg = leg}); });
  }
  if (refused)
  {
    if (before == _activeBrackets.end())
    {
      status.state = BracketState::CANCELED;
      _brackets[bracket.bracketId] = status;
    }
    emitRefused(OrderEventStatus::REJECTED, entry, kRejectDuplicateOrderId);
    return;
  }

  const uint64_t serial = ++_requestSeq;
  _brackets[bracket.bracketId] = status;
  _activeBrackets[bracket.bracketId] = {.order = bracket, .serial = serial};
  for (const auto leg : kBracketLegs)
  {
    takeId(status.*leg);
    _legToBracket[status.*leg] = {.bracketId = bracket.bracketId, .serial = serial, .leg = leg};
  }
  submit(entry, /*holdsId=*/true);
}

void SimulatedExecutor::cancelBracket(uint64_t bracketId)
{
  inRun([&]
        { closeBracket(bracketId); });
}

void SimulatedExecutor::closeBracket(uint64_t bracketId)
{
  catchUp();
  const auto active = _activeBrackets.find(bracketId);
  if (active == _activeBrackets.end() || active->second.cancelled)
  {
    return;
  }
  const uint64_t serial = active->second.serial;
  if (_brackets[bracketId].state == BracketState::PENDING_ENTRY)
  {
    endBracket(bracketId, BracketState::CANCELED);
  }
  else
  {
    // The venue still has the exits, and what one of them trades before its
    // cancel arrives comes off the other.
    active->second.cancelled = true;
    _brackets[bracketId].state = BracketState::CANCELED;
  }
  for (const auto leg : kBracketLegs)
  {
    // Read anew: a callback of the cancel before may have replaced this order.
    const OrderId id = _brackets[bracketId].*leg;
    if (isLeg(id, {.bracketId = bracketId, .serial = serial, .leg = leg}) && orderAsRequested(id))
    {
      requestCancel(id);
    }
  }
  endIfOver({.bracketId = bracketId, .serial = serial});
}

BracketStatus SimulatedExecutor::endBracket(uint64_t bracketId, BracketState state)
{
  BracketStatus& bracket = _brackets[bracketId];
  if (bracket.state == BracketState::PENDING_ENTRY)
  {
    // The exits were never placed.
    freeId(bracket.tpOrderId);
    freeId(bracket.stopOrderId);
  }
  bracket.state = state;
  _activeBrackets.erase(bracketId);
  return bracket;
}

SimulatedExecutor::ActiveBracket* SimulatedExecutor::activeBracket(const BracketRole& role)
{
  const auto active = _activeBrackets.find(role.bracketId);
  return active != _activeBrackets.end() && active->second.serial == role.serial
             ? &active->second
             : nullptr;
}

bool SimulatedExecutor::isLeg(OrderId orderId, const BracketRole& role) const
{
  const auto leg = _legToBracket.find(orderId);
  return leg != _legToBracket.end() && leg->second.serial == role.serial &&
         leg->second.leg == role.leg;
}

void SimulatedExecutor::leaveBracket(OrderId orderId)
{
  if (const auto leg = _legToBracket.extract(orderId))
  {
    endIfOver(leg.mapped());
  }
}

void SimulatedExecutor::endIfOver(const BracketRole& role)
{
  const ActiveBracket* active = activeBracket(role);
  if (active == nullptr || active->fillsTold > 0)
  {
    return;
  }
  const BracketStatus& bracket = _brackets[role.bracketId];
  const auto works = [&](OrderId BracketStatus::*leg)
  {
    return isLeg(bracket.*leg, {.bracketId = role.bracketId, .serial = role.serial, .leg = leg});
  };
  if (active->cancelled ? std::ranges::none_of(kBracketLegs, works)
                        : bracket.state == BracketState::PENDING_ENTRY &&
                              !works(&BracketStatus::entryOrderId))
  {
    endBracket(role.bracketId, BracketState::CANCELED);
  }
}

BracketStatus SimulatedExecutor::bracketStatus(uint64_t bracketId) const
{
  auto it = _brackets.find(bracketId);
  return it == _brackets.end() ? BracketStatus{} : it->second;
}

void SimulatedExecutor::armBracket(const BracketRole& role)
{
  const ActiveBracket& active = *activeBracket(role);
  BracketStatus& bracket = _brackets[role.bracketId];
  bracket.state = BracketState::ENTRY_FILLED;
  bracket.entryFilled = Quantity::fromRaw(active.enteredRaw);
  // Copies: the take-profit can end the bracket before the call returns.
  const Order takeProfit = legToOrder(active.order.takeProfit, bracket.tpOrderId,
                                      active.order.symbol, bracket.entryFilled);
  const std::optional<Order> stop =
      sendAhead(takeProfit, legToOrder(active.order.stop, bracket.stopOrderId,
                                       active.order.symbol, bracket.entryFilled));
  if (!stop)
  {
    return;
  }
  if (const ActiveBracket* now = activeBracket(role); now == nullptr || now->cancelled)
  {
    finishOrder(*stop, OrderEventStatus::CANCELED);
    return;
  }
  submit(*stop, /*holdsId=*/true);
}

std::optional<SimulatedExecutor::BracketRole> SimulatedExecutor::noteBracketFill(OrderId orderId,
                                                                                 Quantity fill)
{
  const auto leg = _legToBracket.find(orderId);
  if (leg == _legToBracket.end())
  {
    return std::nullopt;
  }
  ActiveBracket* active = activeBracket(leg->second);
  if (active == nullptr)
  {
    return std::nullopt;
  }
  if (leg->second.leg == &BracketStatus::entryOrderId)
  {
    active->enteredRaw += fill.raw();
    active->openRaw += fill.raw();
  }
  else
  {
    active->openRaw -= fill.raw();
  }
  active->countTold(leg->second.leg, 1);
  return leg->second;
}

void SimulatedExecutor::followBracketFill(const BracketRole& role, const Order& filled)
{
  ActiveBracket* active = activeBracket(role);
  if (active == nullptr)
  {
    return;
  }
  active->countTold(role.leg, -1);
  BracketStatus& bracket = _brackets[role.bracketId];
  const bool complete = filled.filledQuantity >= filled.quantity;
  const auto roleOf = [&](OrderId BracketStatus::*leg)
  { return BracketRole{.bracketId = role.bracketId, .serial = role.serial, .leg = leg}; };

  if (role.leg == &BracketStatus::entryOrderId)
  {
    if (bracket.state == BracketState::PENDING_ENTRY)
    {
      if (complete || _bracketArmMode == BracketArmMode::OnPartialFill)
      {
        armBracket(role);
      }
      else
      {
        // The callback of the fill may have cancelled the rest of the entry.
        endIfOver(role);
      }
      return;
    }
    const int64_t boughtRaw = active->enteredRaw - bracket.entryFilled.raw();
    bracket.entryFilled = Quantity::fromRaw(active->enteredRaw);
    fitExit(roleOf(&BracketStatus::tpOrderId), boughtRaw);
    fitExit(roleOf(&BracketStatus::stopOrderId), boughtRaw);
    endIfOver(role);
    return;
  }

  const bool tookProfit = role.leg == &BracketStatus::tpOrderId;
  const auto other = tookProfit ? &BracketStatus::stopOrderId : &BracketStatus::tpOrderId;
  if (active->openRaw > 0 &&
      (active->cancelled || !complete || isLeg(bracket.*other, roleOf(other))))
  {
    fitExit(roleOf(other), 0);
    endIfOver(role);
    return;
  }
  const BracketStatus ended = endBracket(
      role.bracketId, tookProfit ? BracketState::TP_FILLED : BracketState::STOP_FILLED);
  std::vector<OrderId> left;
  for (const auto leg : {other, &BracketStatus::entryOrderId})
  {
    if (isLeg(ended.*leg, roleOf(leg)))
    {
      left.push_back(ended.*leg);
    }
  }
  cancelLinked(left);
}

void SimulatedExecutor::abandonBracketFill(const BracketRole& role)
{
  if (ActiveBracket* active = activeBracket(role))
  {
    active->countTold(role.leg, -1);
    endIfOver(role);
  }
}

void SimulatedExecutor::forEachReplaceOf(OrderId orderId, const auto& work)
{
  const auto visit = [&](PendingReplace& replace)
  {
    if (originOf(replace) == orderId)
    {
      work(replace.newOrder, replace.filledSince);
    }
  };
  std::ranges::for_each(_pendingReplaces, visit);
  for (PendingReplace* accepted : _acceptedReplaces)
  {
    visit(*accepted);
  }
}

void SimulatedExecutor::noteForHeldReplaces(OrderId orderId, Change change)
{
  const auto first =
      std::ranges::find(_outageBuffer, BufferedAction::REPLACE, &BufferedRequest::action);
  const HeldId* held = _heldIds.find(orderId);
  while (!_whileHeld.empty() &&
         (first == _outageBuffer.end() || _whileHeld.front().at < first->seq))
  {
    _whileHeld.pop_front();
  }
  if (first == _outageBuffer.end() || held == nullptr)
  {
    return;
  }
  change.at = _requestSeq;
  change.order = held->order;
  _whileHeld.push_back(change);
}

Quantity SimulatedExecutor::bringUpToDate(Order& order, uint64_t seq, uint64_t serial) const
{
  Quantity filled{};
  for (const Change& change : _whileHeld)
  {
    if (change.order == serial && change.at >= seq)
    {
      filled += change.fill;
      fitToBracket(order, filled, change.boughtRaw, change.openRaw);
    }
  }
  return filled;
}

void SimulatedExecutor::fitToBracket(Order& order, Quantity filled, int64_t boughtRaw,
                                     int64_t openRaw)
{
  const int64_t leftRaw = order.quantity.raw() - filled.raw();
  order.quantity = filled + Quantity::fromRaw(std::min(leftRaw + boughtRaw, openRaw));
}

void SimulatedExecutor::fitExit(const BracketRole& exit, int64_t boughtRaw)
{
  // An event of the other exit may have ended the bracket, and this exit may
  // have ended on its own.
  const ActiveBracket* active = activeBracket(exit);
  if (active == nullptr)
  {
    return;
  }
  if (active->cancelled)
  {
    boughtRaw = 0;
  }
  const int64_t openRaw = active->openRaw;
  const OrderId exitId = _brackets[exit.bracketId].*exit.leg;
  if (!isLeg(exitId, exit))
  {
    return;
  }
  const auto fit = [&](Order& order, Quantity filled)
  { fitToBracket(order, filled, boughtRaw, openRaw); };

  // What the venue does not have yet reaches it with the new size.
  if (Order* unsent = findUnsent(exitId))
  {
    fit(*unsent, Quantity{});
  }
  for (PendingSubmission& submission : _pendingSubmissions)
  {
    if (submission.order.id == exitId)
    {
      fit(submission.order, Quantity{});
    }
  }
  forEachReplaceOf(exitId, fit);
  noteForHeldReplaces(exitId, {.boughtRaw = boughtRaw, .openRaw = openRaw});
  for (Order* order : _betweenBooks)
  {
    if (order->id == exitId)
    {
      Order next = *order;
      fit(next, next.filledQuantity);
      shrink(*order, order->quantity.raw() - next.quantity.raw());
    }
  }
  for (BufferedRequest& held : _outageBuffer)
  {
    if (held.action == BufferedAction::SUBMIT && held.holdsId && held.order.id == exitId)
    {
      fit(held.order, Quantity{});
    }
  }

  const Order* resting = findPendingOrder(exitId);
  const Order* live = resting != nullptr ? resting : findConditionalOrder(exitId);
  if (live == nullptr)
  {
    return;
  }
  PendingReplace resize{.orderId = exitId, .newOrder = *live, .untriggered = resting == nullptr};
  fit(resize.newOrder, live->filledQuantity);
  if (resize.newOrder.quantity == live->quantity)
  {
    return;
  }
  resize.newOrder.quantity -= live->filledQuantity;
  if (const TrailingState* trailing = findTrailing(exitId))
  {
    resize.newOrder.triggerPrice = trailing->currentTrigger;
  }
  applyReplace(resize, /*acknowledged=*/false);
}

bool SimulatedExecutor::cutToBracket(Order& order)
{
  const auto leg = _legToBracket.find(order.id);
  if (leg == _legToBracket.end() || leg->second.leg == &BracketStatus::entryOrderId)
  {
    return true;
  }
  const ActiveBracket* active = activeBracket(leg->second);
  if (active == nullptr)
  {
    return true;
  }
  const int own = leg->second.leg == &BracketStatus::tpOrderId ? active->tpFillsTold
                                                               : active->stopFillsTold;
  if (active->fillsTold == own)
  {
    return true;
  }
  const int64_t leftRaw = order.quantity.raw() - order.filledQuantity.raw();
  shrink(order, std::max<int64_t>(0, leftRaw - active->openRaw));
  return active->openRaw > 0;
}

void SimulatedExecutor::setVenueAvailability(VenueAvailability* availability)
{
  setVenueAvailability(std::shared_ptr<VenueAvailability>(std::shared_ptr<void>{}, availability));
}

void SimulatedExecutor::setVenueAvailability(std::shared_ptr<VenueAvailability> availability)
{
  _venue = std::move(availability);
  ++_schedule;
  _venueFollowed = false;
  _venueSeenNs.reset();
  if (_marketSeen)
  {
    _venueSeenNs = _clock.nowNs().raw();
  }
}

void SimulatedExecutor::followVenue(bool marketEvent, int64_t now, ArrivingBook* arriving)
{
  if (!_venue)
  {
    return;
  }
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
  // A callback can attach another schedule or take this one off. The other one
  // is followed from its start.
  const uint64_t schedule = _schedule;
  const auto isReplaced = [&]
  { return _schedule != schedule; };
  // Requests that wait go out after all of this.
  const InTurn turn{*this};
  const auto loseBooks = [&](int64_t atNs, bool begins)
  {
    if (!_bookLosses.empty() && _bookLosses.back().beforeNs >= atNs)
    {
      return;
    }
    if (begins || _bookLosses.empty())
    {
      _bookLosses.push_back(
          {.beforeNs = atNs, .metUntilNs = begins ? atNs : std::numeric_limits<int64_t>::min()});
      return;
    }
    // It goes on, or was declared late. What was due by `metUntilNs` is long in.
    _bookLosses.back().beforeNs = atNs;
  };
  const auto keepLevels = [&]
  {
    if (arriving != nullptr)
    {
      arriving->keep();
    }
  };
  const auto applyActive = [&](int64_t atNs, bool begins)
  {
    if (const VenueAvailability::Outage* outage = _venue->activeOutage(atNs);
        outage != nullptr && outage->takesVenueDown())
    {
      const VenueAvailability::Outage active = *outage;
      loseBooks(atNs, /*begins=*/false);
      applyOutagePolicy(active, std::min(now, active.endNs), begins);
    }
  };
  if (!std::exchange(_venueFollowed, true))
  {
    keepLevels();
    applyActive(*_venueSeenNs, /*begins=*/true);
    if (isReplaced())
    {
      return followVenue(marketEvent, now, arriving);
    }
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
      keepLevels();
      if (change.starts && _venue->isUp(change.atNs - 1))
      {
        _wentDownNs = change.atNs;
        loseBooks(change.atNs, /*begins=*/true);
        carryOutDue(change.atNs);
        if (isReplaced())
        {
          return followVenue(marketEvent, now, arriving);
        }
      }
      else
      {
        loseBooks(change.atNs, /*begins=*/false);
      }
      applyOutagePolicy(change.outage, std::min(now, change.outage.endNs), change.starts);
      if (isReplaced())
      {
        return followVenue(marketEvent, now, arriving);
      }
    }
  }
  applyActive(now, /*begins=*/false);
  if (isReplaced())
  {
    followVenue(marketEvent, now, arriving);
  }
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
    const bool ends = cancelsAll || untilNs - createdNs >= outage.gtcTtlNs;
    if (ends)
    {
      dropped.push_back(order);
    }
    return ends;
  };
  std::ranges::for_each(_pending_orders, collect);
  std::ranges::for_each(_conditional_orders, collect);
  // The venue has those too that came after an outage before this one and still
  // wait for a book.
  std::erase_if(_pendingSubmissions, [&](const PendingSubmission& submission)
                { return waitsForBook(submission) && submission.ackAtNs <= _wentDownNs && collect(submission.order); });
  finishOrders(dropped, OrderEventStatus::CANCELED);
}

bool SimulatedExecutor::feedAllowed(bool (VenueAvailability::*gate)(int64_t), int64_t now,
                                    ArrivingBook* arriving)
{
  _marketSeen = true;
  if (!_venue)
  {
    return true;
  }
  followVenue(/*marketEvent=*/true, now, arriving);
  if (!_venue || ((*_venue).*gate)(now))
  {
    return true;
  }
  // The feed is out but the venue is not: it goes on answering requests.
  if (_venue->isUp(now))
  {
    settle(now);
  }
  return false;
}

void SimulatedExecutor::onBookUpdate(SymbolId symbol, const std::pmr::vector<BookLevel>& bids,
                                     const std::pmr::vector<BookLevel>& asks)
{
  applyBook(symbol, bids, asks, /*wholeDepth=*/true);
}

void SimulatedExecutor::onTopOfBook(SymbolId symbol, const std::pmr::vector<BookLevel>& bids,
                                    const std::pmr::vector<BookLevel>& asks)
{
  applyBook(symbol, bids, asks, /*wholeDepth=*/false);
}

void SimulatedExecutor::applyBook(SymbolId symbol, std::span<const BookLevel> bids,
                                  std::span<const BookLevel> asks, bool wholeDepth,
                                  bool outOfReach)
{
  inRun([&]
        {
          const int64_t now = _clock.nowNs().raw();
          if (_venue != nullptr || !_waitingRecords.empty() || now > _firstDueNs)
          {
            applyInTurn({.symbol = symbol,
                         .bids = bids,
                         .asks = asks,
                         .wholeDepth = wholeDepth,
                         .outOfReach = outOfReach},
                        now);
            return;
          }
          _marketSeen = true;
          layBook(symbol, bids, asks, wholeDepth, now);
          meetBook(symbol, now); });
}

void SimulatedExecutor::applyInTurn(ArrivingBook book, int64_t now)
{
  bool (VenueAvailability::*gate)(int64_t) = &VenueAvailability::bookUpdatesAllowed;
  if (_waitingRecords.empty())
  {
    if (!feedAllowed(gate, now, &book))
    {
      return;
    }
    if (now <= _firstDueNs)
    {
      layBook(book.symbol, book.bids, book.asks, book.wholeDepth, now);
      meetBook(book.symbol, now);
      return;
    }
    gate = nullptr;
  }
  if (!book.outOfReach && book.kept.empty())
  {
    book.kept = std::exchange(_spareLevels, {});
    book.kept.clear();
    book.keep();
  }
  WaitingRecord record{.atNs = now, .gate = gate, .book = &book};
  _waitingRecords.add(record);
  takeWaitingRecords();
  if (!book.outOfReach)
  {
    _spareLevels = std::move(book.kept);
  }
}

template <typename Apply>
void SimulatedExecutor::applyInTurn(bool (VenueAvailability::*gate)(int64_t), Apply apply)
{
  const int64_t now = _clock.nowNs().raw();
  inRun([&]
        {
          if (!_waitingRecords.empty())
          {
            WaitingRecord record{.atNs = now, .gate = gate, .apply = std::move(apply)};
            _waitingRecords.add(record);
            takeWaitingRecords();
          }
          else if (feedAllowed(gate, now))
          {
            apply(now);
          } });
}

void SimulatedExecutor::layBook(SymbolId symbol, std::span<const BookLevel> bids,
                                std::span<const BookLevel> asks, bool wholeDepth, int64_t atNs)
{
  bids = bestFirst(bids, Side::BUY, _sortedBids);
  asks = bestFirst(asks, Side::SELL, _sortedAsks);

  MarketState& state = getMarketState(symbol);
  state.touch = TouchSource::BOOK;
  state.bookNs = atNs;
  state.hasBid = !bids.empty();
  state.hasAsk = !asks.empty();
  if (state.hasBid)
  {
    state.bestBidRaw = bids.front().price.raw();
    state.bestBidQtyRaw = bids.front().quantity.raw();
  }
  if (state.hasAsk)
  {
    state.bestAskRaw = asks.front().price.raw();
    state.bestAskQtyRaw = asks.front().quantity.raw();
  }

  DepthLadder& ladder = _ladders[symbol];
  if (wholeDepth)
  {
    showDepth(ladder.bids, bids, Side::BUY);
    showDepth(ladder.asks, asks, Side::SELL);
  }
  else
  {
    bids = bids.first(std::min<size_t>(bids.size(), 1));
    asks = asks.first(std::min<size_t>(asks.size(), 1));
    showTouch(ladder.bids, bids, Side::BUY);
    showTouch(ladder.asks, asks, Side::SELL);
  }
  ladder.bids.shownBestRaw = state.hasBid ? std::optional{state.bestBidRaw} : std::nullopt;
  ladder.asks.shownBestRaw = state.hasAsk ? std::optional{state.bestAskRaw} : std::nullopt;
  measureLeftovers(symbol);
  _queueTracker.onBook(symbol, Side::BUY, bids);
  _queueTracker.onBook(symbol, Side::SELL, asks);
}

void SimulatedExecutor::meetBook(SymbolId symbol, int64_t atNs)
{
  maybeEmitQueuePositionChanges();
  maybeEmitMarketPositionChanges(symbol);

  settle(atNs);
  // The leftovers come last: they take from the ladder, and an order the book
  // has reached fills by the touch it showed.
  fillCrossed(symbol);
  fillLeftovers(symbol, Side::BUY, &Leftover::fromBookRaw);
  fillLeftovers(symbol, Side::SELL, &Leftover::fromBookRaw);
  processConditionalOrders(symbol);
}

std::span<const BookLevel> SimulatedExecutor::bestFirst(std::span<const BookLevel> levels,
                                                        Side side,
                                                        std::vector<BookLevel>& scratch)
{
  const auto better = [side](const BookLevel& a, const BookLevel& b)
  { return side == Side::BUY ? a.price > b.price : a.price < b.price; };
  if (std::ranges::is_sorted(levels, better))
  {
    return levels;
  }
  scratch.assign(levels.begin(), levels.end());
  std::ranges::sort(scratch, better);
  return scratch;
}

// Takers eat the ladder, so a book update replaces it wholesale: what an order
// consumed is back with the next one, which is the venue reporting the level
// again.
void SimulatedExecutor::showDepth(LadderSide& ladder, std::span<const BookLevel> levels, Side side)
{
  ladder.taken.clear();
  ladder.levels.resize(levels.size());
  size_t shown = 0;
  for (const BookLevel& level : levels)
  {
    ladder.levels[shown] = {level.price.raw(), level.quantity.raw()};
    shown += level.quantity.raw() > 0 ? 1 : 0;
  }
  ladder.levels.resize(shown);
  ladder.knownToRaw = levels.empty() ? deepestRaw(side) : levels.back().price.raw();
}

// Levels better than the touch are gone, the touch takes the reported size,
// deeper ones are not the frame's to update.
void SimulatedExecutor::showTouch(LadderSide& ladder, std::span<const BookLevel> levels, Side side)
{
  if (levels.empty())
  {
    showDepth(ladder, levels, side);
    return;
  }
  const int64_t touchRaw = levels.front().price.raw();
  const int64_t touchQtyRaw = levels.front().quantity.raw();
  const auto deeper = [&](const auto& level)
  { return side == Side::BUY ? level.first < touchRaw : level.first > touchRaw; };
  ladder.levels.erase(ladder.levels.begin(), std::ranges::find_if(ladder.levels, deeper));
  ladder.taken.erase(ladder.taken.begin(), std::ranges::find_if(ladder.taken, deeper));
  if (touchQtyRaw > 0)
  {
    ladder.levels.insert(ladder.levels.begin(), {touchRaw, touchQtyRaw});
  }
  if (ladder.knownToRaw == deepestRaw(side) ||
      (side == Side::BUY ? touchRaw < ladder.knownToRaw : touchRaw > ladder.knownToRaw))
  {
    ladder.knownToRaw = touchRaw;
  }
}

std::optional<Quantity> SimulatedExecutor::marketVolume(SymbolId symbol, Side side, Price price)
{
  // Where an order of ours waits already, the trades since the last book count.
  if (const auto tracked = _queueTracker.levelVolume(symbol, side, price))
  {
    return tracked;
  }
  const DepthLadder* ladder = findLadder(symbol);
  if (ladder == nullptr)
  {
    return std::nullopt;
  }
  const LadderSide& shown = side == Side::BUY ? ladder->bids : ladder->asks;
  if (side == Side::BUY ? price.raw() < shown.knownToRaw : price.raw() > shown.knownToRaw)
  {
    return std::nullopt;
  }
  const auto level =
      std::ranges::find(shown.levels, price.raw(), &std::pair<int64_t, int64_t>::first);
  return level == shown.levels.end() ? Quantity{} : Quantity::fromRaw(level->second);
}

void SimulatedExecutor::onTrade(SymbolId symbol, Price price, bool isBuy)
{
  onTrade(symbol, price, Quantity::fromRaw(0), isBuy);
}

void SimulatedExecutor::onTrade(SymbolId symbol, Price price, Quantity qty, bool isBuy)
{
  applyInTurn(&VenueAvailability::tradesAllowed, [=, this](int64_t atNs)
              { applyTrade(symbol, price, qty, isBuy, atNs); });
}

void SimulatedExecutor::applyTrade(SymbolId symbol, Price price, Quantity qty, bool isBuy,
                                   int64_t atNs)
{
  MarketState& state = getMarketState(symbol);
  state.lastTradeRaw = price.raw();
  state.hasTrade = true;
  if (state.touch <= TouchSource::TRADE)
  {
    setTouch(state, price, TouchSource::TRADE);
  }

  // The print meets the book as the acks due by now have left it.
  settle(atNs);

  if (!_pending_orders.empty())
  {
    matchTrade(symbol, price, qty, isBuy ? Side::BUY : Side::SELL);
  }

  maybeEmitQueuePositionChanges();
  maybeEmitMarketPositionChanges(symbol);
  processConditionalOrders(symbol);
  updateTrailingStops(symbol, price);
}

void SimulatedExecutor::matchTrade(SymbolId symbol, Price price, Quantity qty, Side aggressor)
{
  // Whom it trades with is settled before the first event goes out: an order a
  // callback adds comes after the print.
  std::vector<OrderId> crossed = std::exchange(_fillScanIds, {});
  collectCrossed(symbol, price, crossed);
  const Side resting = aggressor == Side::BUY ? Side::SELL : Side::BUY;
  qty = Quantity::fromRaw(offerTrade(symbol, resting, price, qty.raw()));
  std::vector<std::pair<OrderId, Quantity>> traded = std::exchange(_queueFills, {});
  traded.clear();
  _queueTracker.onTrade(symbol, price, qty, aggressor, traded);

  fillLeftovers(symbol, resting, &Leftover::fromTradeRaw);
  fillCrossed(crossed, price);
  while (!traded.empty())
  {
    // What a reduce-only order may not trade any more goes on down the queue.
    int64_t passedOnRaw = 0;
    size_t place = 0;
    for (const auto& [orderId, fillQty] : traded)
    {
      // A fill callback can submit, cancel or replace orders. One it moved to
      // another price is no longer at this one.
      Order* order = findPendingOrder(orderId, place);
      if (order != nullptr && order->price == price && order->side != aggressor)
      {
        const int64_t turnRaw = std::min(fillQty.raw(), exposedRaw(*order));
        passedOnRaw += std::max<int64_t>(0, turnRaw - tradableRaw(*order));
        executeFill(*order, price, Quantity::fromRaw(turnRaw), /*isMaker=*/true);
      }
    }
    traded.clear();
    if (passedOnRaw > 0)
    {
      _queueTracker.onTrade(symbol, price, Quantity::fromRaw(passedOnRaw), aggressor, traded);
    }
  }
  _fillScanIds = std::move(crossed);
  _queueFills = std::move(traded);
}

void SimulatedExecutor::onBar(SymbolId symbol, Price price)
{
  applyInTurn(&VenueAvailability::isUp, [=, this](int64_t atNs)
              {
                noteBar(symbol, atNs);
                stepBarPrice(symbol, price, atNs); });
}

void SimulatedExecutor::onBar(SymbolId symbol, Price high, Price low, Price close)
{
  // low first (a long's protective stop is tested before its target), then the
  // opposite extreme, then settle at close. Each step runs the full matching
  // pass so wick-triggered stops/TPs fill.
  applyInTurn(&VenueAvailability::isUp, [=, this](int64_t atNs)
              {
                noteBar(symbol, atNs);
                stepBarPrice(symbol, low, atNs);
                stepBarPrice(symbol, high, atNs);
                stepBarPrice(symbol, close, atNs); });
}

void SimulatedExecutor::onBar(SymbolId symbol, Price open, Price high, Price low,
                              Price close, std::optional<UnixNanos> openedAt)
{
  applyInTurn(&VenueAvailability::isUp, [=, this](int64_t atNs)
              { walkBar(symbol, open, high, low, close, openedAt, atNs); });
}

void SimulatedExecutor::walkBar(SymbolId symbol, Price open, Price high, Price low, Price close,
                                std::optional<UnixNanos> openedAt, int64_t endNs)
{
  if (openedAt && (openedAt->raw() <= 0 || openedAt->raw() >= endNs))
  {
    openedAt.reset();
  }
  _walksBar = true;
  const BarWalk walk{_walkedSymbol, symbol};
  MarketState& state = getMarketState(symbol);
  const std::optional<int64_t> previousBarNs = std::exchange(state.lastBarNs, endNs);
  const auto sentBeforeTheEnd = [&](int64_t sentNs)
  { return sentNs < endNs; };

  if (openedAt && state.walkedToNs && openedAt->raw() < *state.walkedToNs)
  {
    // Bars walked before cover a part of this one, and nothing says when in
    // the bar its open, low and high were.
    stepBarPrice(symbol, close, endNs);
    releaseHeldOrdersIf(symbol, sentBeforeTheEnd);
    return;
  }
  state.walkedToNs = endNs;

  // The open is in the market state before the held orders are released, so an
  // order the previous bar's callback produced trades at this open -- the
  // first price that exists after the strategy could have decided to send it.
  setBarMarketState(symbol, open);
  settle(endNs);
  // A clock that was never moved tells no bar from the next.
  const bool noTime = endNs <= 0;
  releaseHeldOrdersIf(symbol, [&](int64_t sentNs)
                      { return openedAt ? sentNs <= openedAt->raw()
                                        : noTime || sentNs < endNs || previousBarNs >= sentNs; });
  for (const Price price : {open, low, high, close})
  {
    if (_walkBar)
    {
      _walkBar(symbol, price, endNs);
      continue;
    }
    stepBarPrice(symbol, price, endNs);
  }
  if (openedAt)
  {
    releaseHeldOrdersIf(symbol, sentBeforeTheEnd);
  }
}

void SimulatedExecutor::noteBar(SymbolId symbol, int64_t endNs)
{
  _walksBar = true;
  MarketState& state = getMarketState(symbol);
  state.lastBarNs = endNs;
  state.walkedToNs = endNs;
}

void SimulatedExecutor::releaseHeldOrders(SymbolId symbol)
{
  inRun([&]
        { releaseHeldOrdersIf(symbol, [](int64_t)
                              { return true; }); });
}

template <typename Due>
void SimulatedExecutor::releaseHeldOrdersIf(SymbolId symbol, const Due& due)
{
  if ((_heldBarOrders.empty() && _awaitsBar.empty()) || _barCallbackDepth > 0)
  {
    return;
  }
  const auto goesOut = [&](const Order& order)
  {
    return order.symbol == symbol &&
           due(lrvxNsToUnixNs(order.createdAt.time_since_epoch().count()));
  };
  const auto comesIn = [&](const AwaitsBar& waiting)
  { return waiting.symbol == symbol && due(waiting.sentNs); };
  // Submitting runs order-event callbacks. Outside a bar callback they add
  // nothing to the lists, but they can cancel or replace an order that is still
  // in one of them.
  for (;;)
  {
    const auto next = std::ranges::find_if(_heldBarOrders, goesOut);
    const auto changed = std::ranges::find_if(_awaitsBar, comesIn);
    // In the order the strategy asked for them.
    if (changed != _awaitsBar.end() &&
        (next == _heldBarOrders.end() ||
         changed->asked < _heldIds.at(next->id).order))
    {
      const auto waiting = std::ranges::find(_pending_orders, changed->orderId, &Order::id);
      // Both lists have the waiting orders in one sequence.
      const bool isLast = _pending_orders.end() - waiting == _awaitsBar.end() - changed;
      _awaitsBar.erase(changed);
      if (isLast && restsAsItStands(*waiting))
      {
        joinQueue(*waiting);
        continue;
      }
      const Order order = *waiting;
      _pending_orders.erase(waiting);
      placeOrder(order, Arrival::REPLACED, _clock.nowNs().raw(), /*waitsForTrigger=*/false);
      releaseHeldRequests();
      continue;
    }
    if (next == _heldBarOrders.end())
    {
      return;
    }
    const Order order = std::move(*next);
    _heldBarOrders.erase(next);
    // Full submit path: the order reaches the venue now, so rate limits,
    // reduce-only and self-trade prevention are all evaluated against the
    // state at the open rather than the state the strategy saw.
    submit(order, /*holdsId=*/true);
  }
}

void SimulatedExecutor::setBarMarketState(SymbolId symbol, Price price)
{
  // A bar reports no depth. Dropping the ladder keeps a stale book from being
  // walked at prices this bar has already left behind: on bar data every size
  // trades at the step price, which is the only thing the bar says.
  if (DepthLadder* ladder = findLadder(symbol))
  {
    ladder->forget();
  }
  std::erase_if(_leftovers, [&](const Leftover& rest)
                { return rest.symbol == symbol; });

  MarketState& state = getMarketState(symbol);
  setTouch(state, price, TouchSource::BAR);
  state.lastTradeRaw = price.raw();
  state.hasTrade = true;
}

void SimulatedExecutor::setTouch(MarketState& state, Price price, TouchSource source)
{
  state.bestBidRaw = price.raw();
  state.bestAskRaw = price.raw();
  state.bestBidQtyRaw = 0;
  state.bestAskQtyRaw = 0;
  state.hasBid = true;
  state.hasAsk = true;
  state.touch = source;
}

void SimulatedExecutor::stepBarPrice(SymbolId symbol, Price price, int64_t atNs)
{
  setBarMarketState(symbol, price);
  settle(atNs);
  fillCrossed(symbol);
  maybeEmitQueuePositionChanges();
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

Order* SimulatedExecutor::findPendingOrder(OrderId orderId, size_t& place)
{
  const size_t count = _pending_orders.size();
  for (size_t step = 0; step < count; ++step)
  {
    const size_t at = (place + step) % count;
    if (_pending_orders[at].id == orderId)
    {
      place = at;
      return &_pending_orders[at];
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
  for (const std::optional<Order>* leg : _unsent)
  {
    if (*leg && (*leg)->id == orderId)
    {
      return &**leg;
    }
  }
  return nullptr;
}

std::optional<Order> SimulatedExecutor::orderAsRequested(OrderId orderId) const
{
  const Order* live = findOrder(orderId);
  const Order* latest = live;
  const HeldId* taken = _heldIds.find(orderId);
  Target of{.id = orderId, .order = taken != nullptr ? taken->order : 0};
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
      if (request.action == BufferedAction::SUBMIT && request.order.id == orderId &&
          (request.holdsId || !isTaken(orderId)))
      {
        latest = &request.order;
        of.comesWith = request.holdsId ? 0 : request.seq;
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
  // One that asks for this id in place of another order's says nothing about
  // this order.
  const auto keepsId = [&](const PendingReplace& replace)
  { return replace.isAbout(orderId) && replace.newOrder.id == orderId; };
  const auto leavesIt = [&](const PendingReplace& replace)
  {
    latest = &replace.newOrder;
    filled = replace.filledSince;
  };
  // The one that is being accepted comes before all that wait.
  for (const PendingReplace* accepted : _acceptedReplaces)
  {
    if (keepsId(*accepted))
    {
      leavesIt(*accepted);
    }
  }
  // The replacement whose ack comes last is the one that stays.
  std::pair<int64_t, uint64_t> lastAck{std::numeric_limits<int64_t>::min(), 0};
  for (const PendingReplace& pending : _pendingReplaces)
  {
    if (keepsId(pending) && std::pair{pending.ackAtNs, pending.seq} >= lastAck)
    {
      lastAck = {pending.ackAtNs, pending.seq};
      leavesIt(pending);
    }
  }
  Order held;
  for (const BufferedRequest& request : _outageBuffer)
  {
    if (request.action == BufferedAction::REPLACE && request.order.id == orderId &&
        request.of.order == of.order && request.of.comesWith == of.comesWith)
    {
      held = request.order;
      filled = request.filledBefore + bringUpToDate(held, request.seq, of.order);
      latest = &held;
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
  forEachReplaceOf(orderId, [&](Order&, Quantity& filledSince)
                   { filledSince += fill; });
  if (!_outageBuffer.empty())
  {
    noteForHeldReplaces(orderId, {.fill = fill});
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
  LadderSide& ladderSide = (side == Side::BUY) ? ladder->asks : ladder->bids;
  auto& levels = ladderSide.levels;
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
      noteTaken(ladderSide.taken, side, priceRaw, take);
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
  _positionsStale = true;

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

std::optional<int64_t> SimulatedExecutor::shownWithin(SymbolId symbol, Side side,
                                                      int64_t limitRaw)
{
  const DepthLadder* ladder = findLadder(symbol);
  if (ladder == nullptr)
  {
    return std::nullopt;
  }
  const LadderSide& shown = side == Side::BUY ? ladder->asks : ladder->bids;
  if (!shown.shownBestRaw || !isWithin(side, *shown.shownBestRaw, limitRaw))
  {
    return std::nullopt;
  }
  int64_t totalRaw = 0;
  for (const auto* sizes : {&shown.levels, &shown.taken})
  {
    for (const auto& [priceRaw, qtyRaw] : *sizes)
    {
      if (!isWithin(side, priceRaw, limitRaw))
      {
        break;
      }
      totalRaw = addSaturating(totalRaw, qtyRaw);
    }
  }
  return totalRaw;
}

bool SimulatedExecutor::tryFillOrder(Order& order, int64_t triggerBoundRaw)
{
  const MarketState& state = getMarketState(order.symbol);
  const bool buys = order.side == Side::BUY;
  int64_t fillPriceRaw = buys ? state.bestAskRaw : state.bestBidRaw;
  if (!fillsAsMarket(order.type))
  {
    if (!crossesBook(order, triggerBoundRaw))
    {
      return false;
    }
  }
  else if (!(buys ? state.hasAsk : state.hasBid))
  {
    if (!state.hasTrade)
    {
      return false;
    }
    fillPriceRaw = state.lastTradeRaw;
  }

  const Quantity remainingQty = Quantity::fromRaw(tradableRaw(order));
  if (remainingQty.raw() <= 0)
  {
    if (!order.flags.reduceOnly)
    {
      return false;
    }
    // The position it was to reduce went while it waited for a price.
    finishOrder(order, OrderEventStatus::CANCELED);
    return true;
  }

  // A conditional order may not print better than the price that armed it. On
  // bar data the trigger is tested against a synthetic bid = ask = extreme, so
  // without this bound a take-profit sell at 105 books the bar's 110 high -- a
  // price the order had no claim on, since it only existed once the bar was
  // over. The bound is one-sided: a stop armed at 95 on a bar that traded to
  // 90 still pays 90, because that is the adverse side and the order really
  // was in the market for it.
  const auto noBetterThanTrigger = [&](int64_t priceRaw)
  {
    if (triggerBoundRaw == 0)
    {
      return priceRaw;
    }
    return buys ? std::max(priceRaw, triggerBoundRaw) : std::min(priceRaw, triggerBoundRaw);
  };

  // A taker walks the visible ladder instead of printing its whole size at the
  // touch, and what it ate is gone for the next order in this same step. The
  // fill is reported once, at the volume-weighted price of the walk.
  //
  // A limit order takes what the book shows within its price and no more.
  //
  // A market order trades in full. Size the ladder cannot cover is priced at
  // the deepest level the walk reached -- for the whole order, not just the
  // excess. Past that level the feed said nothing, and averaging the unknown
  // remainder in at the touch is the one answer that is certainly wrong: it
  // makes size free.
  bool averaged = false;
  const int64_t limitRaw = fillsAsMarket(order.type) ? 0 : order.price.raw();
  const double shownBefore =
      fillsAsMarket(order.type) &&
              slippageFor(order.symbol).model == SlippageModel::VOLUME_IMPACT
          ? shownRaw(order.symbol, order.side)
          : 0.0;
  const LadderWalk walk = consumeLadder(order.symbol, order.side, remainingQty.raw(), limitRaw);
  const bool covered = walk.takenRaw >= remainingQty.raw();
  const Quantity taken = Quantity::fromRaw(walk.takenRaw);
  if (walk.walked && !covered && fillsAsLimit(order.type))
  {
    if (walk.takenRaw <= 0)
    {
      return false;
    }
    const Price average = Price::fromRaw(noBetterThanTrigger((walk.notional / taken).raw()));
    if (order.timeInForce == TimeInForce::IOC)
    {
      // The caller cancels the rest.
      _iceberg.erase(order.id);
      inHand(order, [&]
             { executeFill(order, average, taken, /*isMaker=*/false); });
      return false;
    }
    if (const auto iceberg = _iceberg.find(order.id); iceberg != _iceberg.end())
    {
      // It takes with its whole size. The rest shows one slice.
      const int64_t restRaw = remainingQty.raw() - walk.takenRaw;
      iceberg->second.hiddenRaw = std::max<int64_t>(0, restRaw - iceberg->second.visibleRaw);
    }
    // In the book before its fill is reported: what the callback asks of the
    // order finds it there, and what it sends comes after it.
    restOrder(order);
    noteLeftover(order);
    executeFill(_pending_orders.back(), average, taken, /*isMaker=*/false);
    return true;
  }
  if (walk.takenRaw > 0)
  {
    averaged = covered && walk.levels > 1;
    fillPriceRaw = covered ? (walk.notional / taken).raw() : walk.worstPriceRaw;
  }

  fillPriceRaw = noBetterThanTrigger(fillPriceRaw);

  // Apply slippage only to market-style fills (limit makers trade at posted price).
  // A price the model moved off the tick is snapped back onto it against the
  // order's owner, since a single level only trades on the tick. An average
  // over several levels is not a traded price and stays as it is.
  if (fillsAsMarket(order.type))
  {
    const int64_t slippedRaw = applySlippage(fillPriceRaw, order.side, order.symbol,
                                             remainingQty, shownBefore);
    fillPriceRaw = (slippedRaw != fillPriceRaw && !averaged)
                       ? snapAgainstOwner(slippedRaw, orderTickRaw(order.symbol), order.side)
                       : slippedRaw;
  }
  executeFill(order, Price::fromRaw(fillPriceRaw), remainingQty, /*isMaker=*/false);
  return true;
}

bool SimulatedExecutor::wentThrough(const Order& order, std::optional<Price> printed)
{
  if (isLeftover(order.id))
  {
    return false;
  }
  const bool buys = order.side == Side::BUY;
  const auto beyond = [&](int64_t priceRaw)
  { return buys ? priceRaw < order.price.raw() : priceRaw > order.price.raw(); };
  if (printed && beyond(printed->raw()))
  {
    return true;
  }
  const MarketState& state = getMarketState(order.symbol);
  if (!(buys ? state.hasAsk : state.hasBid))
  {
    return false;
  }
  const int64_t oppositeRaw = buys ? state.bestAskRaw : state.bestBidRaw;
  if (oppositeRaw != order.price.raw())
  {
    return beyond(oppositeRaw);
  }
  // An offer cannot rest at the price of our bid. A bar or a trade there says
  // only that the price was reached: an order with a queue in front goes on
  // waiting.
  return state.touch == TouchSource::BOOK || !_queueTracker.tracks(order.id);
}

void SimulatedExecutor::collectCrossed(SymbolId symbol, std::optional<Price> printed,
                                       std::vector<OrderId>& ids)
{
  ids.clear();
  for (const Order& order : _pending_orders)
  {
    if (order.symbol == symbol && (fillsAsMarket(order.type) || wentThrough(order, printed)) &&
        !awaitsBar(order.id))
    {
      ids.push_back(order.id);
    }
  }
}

void SimulatedExecutor::fillCrossed(const std::vector<OrderId>& ids, std::optional<Price> printed)
{
  // A fill callback is a strategy callback: it can submit, cancel, replace or
  // clear orders, so each one is looked up and judged again when its turn
  // comes.
  size_t place = 0;
  for (const OrderId id : ids)
  {
    Order* order = findPendingOrder(id, place);
    if (order != nullptr && fillsAsMarket(order->type))
    {
      tryFillOrder(*order);
      continue;
    }
    // An iceberg shows its next slice as soon as one is gone, and the price
    // that took the first one takes that too. An order submitted anew under
    // the id is not filled past what this one had left.
    int64_t leftRaw =
        order != nullptr ? order->quantity.raw() - order->filledQuantity.raw() : 0;
    while (order != nullptr && leftRaw > 0 && exposedRaw(*order) > 0 &&
           wentThrough(*order, printed))
    {
      const int64_t sliceRaw = std::min(leftRaw, exposedRaw(*order));
      leftRaw -= sliceRaw;
      // It had to trade through everything at the price of the order to get
      // where it is, so the order trades at the price it posted and it provided
      // the liquidity. The gap to the far touch is not a price improvement the
      // resting side collects -- no venue hands that out, and on coarse data
      // the gap is the whole bar.
      _queueTracker.onLevelSwept(id);
      executeFill(*order, order->price, Quantity::fromRaw(sliceRaw), /*isMaker=*/true);
      order = findPendingOrder(id, place);
    }
  }
}

void SimulatedExecutor::fillCrossed(SymbolId symbol)
{
  if (_pending_orders.empty())
  {
    return;
  }
  std::vector<OrderId> ids = std::exchange(_fillScanIds, {});
  collectCrossed(symbol, std::nullopt, ids);
  fillCrossed(ids, std::nullopt);
  _fillScanIds = std::move(ids);
}

void SimulatedExecutor::noteLeftover(const Order& order)
{
  const int64_t limitRaw = order.price.raw();
  const auto seenRaw = shownWithin(order.symbol, order.side, limitRaw);
  if (!seenRaw)
  {
    return;
  }
  const auto worse = std::ranges::find_if(
      _leftovers, [&](const Leftover& rest)
      { return rest.symbol == order.symbol && rest.side == order.side &&
               !isWithin(order.side, limitRaw, rest.priceRaw); });
  _leftovers.insert(worse, {.orderId = order.id,
                            .symbol = order.symbol,
                            .side = order.side,
                            .priceRaw = limitRaw,
                            .seenRaw = *seenRaw});
}

bool SimulatedExecutor::isLeftover(OrderId orderId) const
{
  return !_leftovers.empty() && std::ranges::contains(_leftovers, orderId, &Leftover::orderId);
}

void SimulatedExecutor::measureLeftovers(SymbolId symbol)
{
  for (auto rest = _leftovers.begin(); rest != _leftovers.end();)
  {
    if (rest->symbol != symbol)
    {
      ++rest;
      continue;
    }
    const auto shownRaw = shownWithin(symbol, rest->side, rest->priceRaw);
    if (!shownRaw)
    {
      rest = _leftovers.erase(rest);
      continue;
    }
    // Growth an earlier book still owes it is not met yet.
    const int64_t metRaw = rest->seenRaw - rest->fromBookRaw;
    rest->fromBookRaw = std::max<int64_t>(0, *shownRaw - metRaw);
    rest->seenRaw = *shownRaw;
    ++rest;
  }
}

int64_t SimulatedExecutor::offerTrade(SymbolId symbol, Side side, Price price, int64_t qtyRaw)
{
  if (_leftovers.empty() || qtyRaw <= 0)
  {
    return qtyRaw;
  }
  const auto reached = [&](const Leftover& rest)
  {
    return rest.symbol == symbol && rest.side == side &&
           isWithin(side, price.raw(), rest.priceRaw);
  };
  int64_t leftRaw = qtyRaw;
  for (Leftover& rest : _leftovers)
  {
    if (reached(rest))
    {
      rest.fromTradeRaw = addSaturating(rest.fromTradeRaw, qtyRaw);
      leftRaw -= std::min(leftRaw, tradableAtOnceRaw(*findPendingOrder(rest.orderId)));
    }
  }
  if (leftRaw > 0)
  {
    // Each of them trades all it shows, so the queue has nothing to give it.
    for (const Leftover& rest : _leftovers)
    {
      if (reached(rest))
      {
        _queueTracker.resizeOrder(rest.orderId, Quantity{});
      }
    }
  }
  return leftRaw;
}

void SimulatedExecutor::fillLeftovers(SymbolId symbol, Side side, int64_t Leftover::*dueRaw)
{
  // A fill callback can change the list, so it is searched anew for each fill.
  // An order that comes to it meanwhile has nothing due.
  const auto isDue = [&](const Leftover& rest)
  { return rest.symbol == symbol && rest.side == side && rest.*dueRaw > 0; };
  for (;;)
  {
    const auto next = std::ranges::find_if(_leftovers, isDue);
    if (next == _leftovers.end())
    {
      return;
    }
    Order& order = *findPendingOrder(next->orderId);
    int64_t& nextDueRaw = (*next).*dueRaw;
    int64_t givenRaw = std::min(nextDueRaw, exposedRaw(order));
    int64_t tradedRaw = std::min(givenRaw, tradableRaw(order));
    if (tradedRaw > 0 && dueRaw == &Leftover::fromBookRaw)
    {
      // Another order of ours may have taken a part of it before.
      tradedRaw = consumeLadder(symbol, side, tradedRaw, order.price.raw()).takenRaw;
      givenRaw = tradedRaw;
    }
    if (tradedRaw <= 0)
    {
      nextDueRaw = 0;
    }
    // What one trades is no longer there for the others.
    for (Leftover& rest : _leftovers)
    {
      if (isDue(rest))
      {
        rest.*dueRaw -= std::min(rest.*dueRaw, tradedRaw);
      }
    }
    executeFill(order, order.price, Quantity::fromRaw(givenRaw), /*isMaker=*/true);
  }
}

int64_t SimulatedExecutor::exposedRaw(const Order& order) const
{
  return order.quantity.raw() - order.filledQuantity.raw() - icebergHiddenRemainingRaw(order.id);
}

void SimulatedExecutor::maybeRefreshIceberg(const Order& order, int64_t now)
{
  const auto it = _iceberg.find(order.id);
  if (it == _iceberg.end() || it->second.hiddenRaw <= 0 || exposedRaw(order) > 0)
  {
    return;
  }
  auto& st = it->second;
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
  // A reduce-only order trades no more than the position it reduces, and the
  // venue cancels what is left of it once that is gone.
  const int64_t mayRaw = tradableRaw(order);
  const int64_t fillRaw = std::min(qty.raw(), mayRaw);
  if (fillRaw <= 0)
  {
    if (qty.raw() > 0 && mayRaw < remainingRaw)
    {
      finishOrder(order, OrderEventStatus::CANCELED);
    }
    return;
  }
  const bool nothingToReduce = fillRaw == mayRaw && fillRaw < remainingRaw;
  const Quantity fillQty = Quantity::fromRaw(fillRaw);

  const UnixNanos now = _clock.nowNs();

  _fills.push_back({.orderId = order.id,
                    .symbol = order.symbol,
                    .side = order.side,
                    .price = price,
                    .quantity = fillQty,
                    .timestampNs = now,
                    .isMaker = isMaker});
  if (const auto it = _liquidationFills.find(order.id); it != _liquidationFills.end())
  {
    it->second.quantityRaw += _fills.back().quantity.raw();
    it->second.notional += _fills.back().quantity.toDouble() * _fills.back().price.toDouble();
  }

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
  const uint64_t run = _run;
  const std::optional<BracketRole> role = noteBracketFill(filled.id, fillQty);

  if (ev.status == OrderEventStatus::PARTIALLY_FILLED)
  {
    if (nothingToReduce)
    {
      detach(filled.id);
    }
    else
    {
      _queueTracker.resizeOrder(order.id, Quantity::fromRaw(exposedRaw(order)));
      maybeRefreshIceberg(order, now.raw());
    }
    const auto report = [&]
    {
      try
      {
        tell(ev);
      }
      catch (...)
      {
        if (role)
        {
          abandonBracketFill(*role);
        }
        throw;
      }
      if (role)
      {
        followBracketFill(*role, filled);
      }
    };
    if (nothingToReduce)
    {
      Order rest = filled;
      inHand(rest, report);
      finishOrder(rest, OrderEventStatus::CANCELED);
      releaseHeldRequests();
    }
    else
    {
      report();
    }
    return;
  }

  // The order is off the venue when its last fill is reported, and the
  // requests that came too late for it are answered right after.
  detach(filled.id);
  const size_t lateCancels = dropCancelsAbout(filled.id);
  const std::vector<PendingReplace> lateReplaces = takeReplacesAbout(filled.id);
  const std::optional<uint64_t> pair = _compositeLogic.leavePair(filled.id);
  size_t eventsLeft = 1 + lateCancels + lateReplaces.size();
  if (eventsLeft > 1)
  {
    _heldIds.find(filled.id)->order = 0;
  }
  const auto send = [&](const OrderEvent& event)
  {
    if (--eventsLeft == 0)
    {
      freeId(filled.id);
    }
    tell(event);
  };
  try
  {
    send(ev);
    if (eventsLeft > 0)
    {
      OrderEvent late;
      late.order = filled;
      late.exchangeTsNs = now;
      late.timestamps = ev.timestamps;
      late.status = OrderEventStatus::REJECTED;
      late.rejectReason = "late_cancel_after_fill";
      for (size_t i = 0; i < lateCancels; ++i)
      {
        send(late);
      }
      late.status = OrderEventStatus::REPLACE_REJECTED;
      late.rejectReason = "late_replace_after_fill";
      for (const PendingReplace& replace : lateReplaces)
      {
        late.newOrder = replace.newOrder;
        send(late);
      }
    }
    cancelOtherLeg(pair);
  }
  catch (...)
  {
    if (eventsLeft > 0 && run == _run)
    {
      freeId(filled.id);
    }
    if (role)
    {
      abandonBracketFill(*role);
    }
    throw;
  }
  if (role)
  {
    followBracketFill(*role, filled);
  }
}

void SimulatedExecutor::emitEvent(OrderEventStatus status, const Order& order)
{
  if (_callback)
  {
    tell(eventOf(status, order));
  }
}

void SimulatedExecutor::emitInHand(OrderEventStatus status, Order& order)
{
  if (!_callback)
  {
    return;
  }
  const OrderEvent ev = eventOf(status, order);
  inHand(order, [&]
         { tell(ev); });
}

OrderEvent SimulatedExecutor::eventOf(OrderEventStatus status, const Order& order)
{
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
  return ev;
}

void SimulatedExecutor::maybeEmitQueuePositionChanges()
{
  if (!_queueTracker.anyMoved())
  {
    return;
  }
  _queueTracker.clearMoved();
  if (!_callback || _queuePosMinFraction >= 1.0)
  {
    return;
  }
  std::vector<OrderEvent> events = std::exchange(_positionEvents, {});
  for (const Order& order : _pending_orders)
  {
    if (const auto moved = _queueTracker.takeMoved(order.id, _queuePosMinFraction))
    {
      OrderEvent& ev = events.emplace_back();
      ev.status = OrderEventStatus::QUEUE_POSITION_UPDATED;
      ev.order = order;
      ev.queueAhead = moved->ahead;
      ev.queueTotal = moved->total;
    }
  }
  deliverPositions(std::move(events));
}

void SimulatedExecutor::deliverPositions(std::vector<OrderEvent> events)
{
  const uint64_t seen = _idSerial;
  size_t place = 0;
  for (OrderEvent& ev : events)
  {
    // An event before this one may have changed the order, taken it off the
    // book, or given its id to another one.
    const Order* resting = findPendingOrder(ev.order.id, place);
    if (resting != nullptr && isSameOrder(ev.order.id, seen))
    {
      ev.order = *resting;
      ev.exchangeTsNs = _clock.nowNs();
      ev.timestamps = timestampsFor(ev.order.id);
      tell(ev);
    }
  }
  events.clear();
  _positionEvents = std::move(events);
}

MarketPosition SimulatedExecutor::computeMarketPosition(const Order& order,
                                                        const MarketState& state) const
{
  if (state.touch == TouchSource::TRADE)
  {
    return MarketPosition::Unknown;
  }
  const bool buys = order.side == Side::BUY;
  const int64_t priceRaw = order.price.raw();
  const bool hasBest = buys ? state.hasBid : state.hasAsk;
  const int64_t bestRaw = buys ? state.bestBidRaw : state.bestAskRaw;
  const bool hasOpposite = buys ? state.hasAsk : state.hasBid;
  const int64_t oppositeRaw = buys ? state.bestAskRaw : state.bestBidRaw;

  if (hasOpposite && (buys ? priceRaw >= oppositeRaw : priceRaw <= oppositeRaw))
  {
    return MarketPosition::Crossed;
  }
  if (!hasBest || priceRaw == bestRaw)
  {
    // Alone at the price, if the queue tracker holds the order and knows the
    // level.
    const auto snap = _queueTracker.snapshot(order.id);
    if (snap && snap->known && snap->total.isZero())
    {
      return MarketPosition::LevelEmpty;
    }
  }
  if (hasBest && priceRaw == bestRaw)
  {
    return MarketPosition::Best;
  }
  if (hasBest && (buys ? priceRaw < bestRaw : priceRaw > bestRaw))
  {
    return MarketPosition::BehindBest;
  }
  return hasOpposite ? MarketPosition::MidSpread : MarketPosition::Unknown;
}

int32_t SimulatedExecutor::computeDistanceToBestTicks(const Order& order,
                                                      const MarketState& state) const
{
  const bool buys = order.side == Side::BUY;
  if (state.touch == TouchSource::TRADE || !(buys ? state.hasBid : state.hasAsk))
  {
    return 0;
  }
  int64_t behind = buys ? state.bestBidRaw - order.price.raw()
                        : order.price.raw() - state.bestAskRaw;
  // Without a tick the distance is in raw price units.
  if (const int64_t tickRaw = orderTickRaw(order.symbol); tickRaw > 0)
  {
    behind /= tickRaw;
  }
  return static_cast<int32_t>(std::clamp<int64_t>(behind, std::numeric_limits<int32_t>::min(),
                                                  std::numeric_limits<int32_t>::max()));
}

void SimulatedExecutor::maybeEmitMarketPositionChanges(SymbolId symbol)
{
  if (!_callback || _pending_orders.empty())
  {
    return;
  }
  const bool everySymbol = std::exchange(_positionsStale, false);
  std::vector<OrderEvent> events = std::exchange(_positionEvents, {});
  for (const Order& order : _pending_orders)
  {
    if (!fillsAsLimit(order.type) || (order.symbol != symbol && !everySymbol))
    {
      continue;
    }
    const MarketState& state = getMarketState(order.symbol);
    const MarketPosition position = computeMarketPosition(order, state);
    const auto [last, first] = _lastEmittedMarketPosition.try_emplace(order.id, position);
    if (std::exchange(last->second, position) == position && !first)
    {
      continue;
    }
    OrderEvent& ev = events.emplace_back();
    ev.status = OrderEventStatus::MARKET_POSITION_CHANGED;
    ev.order = order;
    ev.marketPosition = position;
    ev.distanceToBestTicks = computeDistanceToBestTicks(order, state);
  }
  deliverPositions(std::move(events));
}

OrderTimestamps& SimulatedExecutor::timestampsFor(OrderId id)
{
  return _heldIds[id].timestamps;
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
    tell(ev);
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
  if (!state.hasTrade || !trailing.isStarted)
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
  const uint64_t seen = _idSerial;
  std::vector<std::pair<OrderId, Price>> moved;
  for (auto& [orderId, trailing] : _trailing_states)
  {
    const Order* order = findConditionalOrder(orderId);
    if (order == nullptr || order->symbol != symbol)
    {
      continue;
    }
    const Price candidate = trailingTrigger(*order, currentPrice);
    if (!trailing.isStarted)
    {
      trailing = {.activationPrice = currentPrice, .currentTrigger = candidate, .isStarted = true};
      moved.emplace_back(orderId, candidate);
    }
    else if (order->side == Side::SELL ? candidate > trailing.currentTrigger
                                       : candidate < trailing.currentTrigger)
    {
      trailing.currentTrigger = candidate;
      moved.emplace_back(orderId, candidate);
    }
  }
  for (const auto& [id, trigger] : moved)
  {
    // An event before this one may have cancelled the order, given it another
    // trigger, or given its id to another order.
    const Order* order = findConditionalOrder(id);
    const TrailingState* trailing = findTrailing(id);
    if (order != nullptr && trailing != nullptr && trailing->currentTrigger == trigger &&
        isSameOrder(id, seen))
    {
      emitTrailingUpdate(*order, trigger);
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
  emitInHand(OrderEventStatus::TRIGGERED, order);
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
  enterBook(order, Arrival::TRIGGERED, order.triggerPrice.raw());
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
    if (const TrailingState* trailing = findTrailing(id); trailing != nullptr)
    {
      // The trailing trigger lives in the trailing state, not on the
      // order. Copy it across so the TRIGGERED event reports the price
      // that armed the order and the fill is bounded by it like any
      // other stop's.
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
