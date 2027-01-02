/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/execution/order_tracker.h"
#include "lrvx/position/abstract_position_manager.h"
#include "lrvx/position/average_cost.h"
#include "lrvx/strategy/abstract_signal_handler.h"
#include "lrvx/strategy/abstract_strategy.h"
#include "lrvx/strategy/own_orders.h"
#include "lrvx/strategy/signal.h"
#include "lrvx/strategy/symbol_context.h"
#include "lrvx/strategy/symbol_state_map.h"
#include "lrvx/util/performance/busy_backoff.h"
#include "lrvx/util/performance/force_inline.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lrvx
{

// Base class for every strategy. The Python binding reaches its user code
// through the hooks below too.
//
// OWNERSHIP OF THE PER-SYMBOL STATE
//
// A strategy subscribes to three buses -- trades, book updates, bars -- and
// each bus runs its own consumer thread per subscriber. Two events for the
// SAME symbol therefore arrive at the same instant on two different
// threads, and everything they touch is shared: the symbol's context, the
// order book inside it, the last trade price, the last update timestamp.
// Nothing used to stand between those writers.
//
// The rule now is explicit. A symbol's state belongs to whoever holds that
// symbol's lock. Every dispatch below takes the lock before it touches the
// context and keeps it until the strategy hook has returned, because the
// hook is handed a reference to that context and reads it -- releasing
// earlier would hand user code a reference another thread is free to
// rewrite underneath it.
//
// Per symbol rather than per strategy, so two symbols still dispatch in
// parallel. Reentrant, because a hook may emit an order that an executor
// fills synchronously, which re-enters this same strategy for the same
// symbol on the same thread; a plain mutex would deadlock there.
//
// What the lock does NOT cover: the `ctx()` accessors hand out a bare
// reference, so they are for use from inside a hook (where this thread
// already holds the lock) or before the engine starts. Reading a context
// from an unrelated thread while the engine runs is outside the contract.
class Strategy : public IStrategy
{
 public:
  // Identifies a single timeframe instance: a `(BarType, param)` pair.
  // For Time bars the param is interval-in-nanoseconds and for Tick bars
  // the tick count. For Volume, Renko and Range bars it is the threshold as
  // a raw fixed-point value (1e-8 units), as TimeframeId::volume/renko/range
  // give it, so a volume threshold of 300 is 300 * 1e8.
  struct BarTfKey
  {
    BarType type;
    uint64_t param;
    bool operator==(const BarTfKey& o) const noexcept
    {
      return type == o.type && param == o.param;
    }
  };
  struct BarTfKeyHash
  {
    std::size_t operator()(const BarTfKey& k) const noexcept
    {
      return std::hash<uint8_t>{}(static_cast<uint8_t>(k.type)) ^
             (std::hash<uint64_t>{}(k.param) << 1);
    }
  };

  Strategy(SubscriberId id, std::vector<SymbolId> symbols, const SymbolRegistry& registry)
      : _id(orderIdSubscriber(id)),
        _symbols(std::move(symbols)),
        _venueTicks(registry.venueTickLog())
  {
    _symbolSet.insert(_symbols.begin(), _symbols.end());
    // Read before the entries: a tick applied in between moves the revision
    // past this one and is picked up on the symbol's first event.
    const uint64_t revision = _venueTicks->revision();
    for (SymbolId sym : _symbols)
    {
      auto info = registry.getSymbolInfo(sym);
      if (!info)
      {
        throw std::invalid_argument("Symbol " + std::to_string(sym) + " not found in registry");
      }
      if (sym >= kSlots)
      {
        _subscribedOverflowSlots.try_emplace(sym);
      }
      SymbolContext& c = contextFor(sym);
      c = SymbolContext(info->tickSize);
      c.symbolId = sym;
      c.symbolName = info->symbol;
      slotFor(sym).venueTickSeen = revision;
      _symbolInfos.push_back(*info);
    }
  }

  Strategy(SubscriberId id, SymbolId symbol, const SymbolRegistry& registry)
      : Strategy(id, std::vector<SymbolId>{symbol}, registry)
  {
  }

  SubscriberId id() const override { return _id; }

  // Before the strategy is attached to a bus or a runner, and before it has
  // emitted: order ids carry the subscriber id, and the ones already issued
  // keep the old one.
  // Throws std::invalid_argument, and keeps the id it has, for an id of
  // 2^32 - 1 or more (see orderIdSubscriber).
  void setSubscriberId(SubscriberId id) { _id = orderIdSubscriber(id); }

  // Each symbol's entry, in symbols() order: what the registry held when the
  // strategy was built, with the venue tick and lot a connector has applied
  // since (SymbolRegistry::applyVenueTick / applyVenueLot) in place of the
  // ones copied then. Built from the strategy's own copy and the registry's
  // venue tick log, so the registry need not outlive the strategy, and
  // returned by value, so it may be called from any thread. BacktestRunner
  // reads the declared ticks and lots from here when it is not given a
  // registry of its own. An applied tick also reaches the symbol's book
  // (ctx().book.tickSize()), on the symbol's next event.
  std::vector<SymbolInfo> symbolInfos() const
  {
    std::vector<SymbolInfo> out = _symbolInfos;
    for (SymbolInfo& info : out)
    {
      if (const auto tick = _venueTicks->tickFor(info.id); tick && tick->raw() > 0)
      {
        info.tickSize = *tick;
        info.tickSizeKnown = true;
      }
      if (const auto lot = _venueTicks->lotFor(info.id); lot && lot->raw() > 0)
      {
        info.lotSize = *lot;
      }
    }
    return out;
  }

  // The lotSize of the symbol's entry in symbolInfos().
  Quantity sizeStep(SymbolId symbol) const override
  {
    if (const auto lot = _venueTicks->lotFor(symbol); lot && lot->raw() > 0)
    {
      return *lot;
    }
    const auto info = std::find_if(_symbolInfos.begin(), _symbolInfos.end(),
                                   [symbol](const SymbolInfo& i)
                                   { return i.id == symbol; });
    return info == _symbolInfos.end() ? Quantity{} : info->lotSize;
  }

  // The venue tick log of the registry the strategy was built from. Shared,
  // so it stays valid after that registry is gone.
  std::shared_ptr<const VenueTickLog> venueTickLog() const noexcept { return _venueTicks; }

  void setSignalHandler(ISignalHandler* handler) override { _signalHandler = handler; }
  void setOrderTracker(OrderTracker* tracker) noexcept { _orderTracker = tracker; }
  void setPositionManager(IPositionManager* pm) noexcept override { _positionManager = pm; }

  void onTrade(const TradeEvent& ev) override
  {
    SymbolId sym = ev.trade.symbol;
    if (!isSubscribed(sym))
    {
      return;
    }

    std::lock_guard<SymbolLock> owned(lockFor(sym));
    auto& c = contextFor(sym);
    followVenueTick(c, sym);
    c.lastTradePrice = ev.trade.price;
    c.lastUpdateNs = ev.trade.exchangeTsNs.raw();
    refreshPosition(c, sym);

    onSymbolTrade(c, ev);
  }

  void onBookUpdate(const BookUpdateEvent& ev) override
  {
    SymbolId sym = ev.update.symbol;
    if (!isSubscribed(sym))
    {
      return;
    }

    // A TOP_OF_BOOK frame lands in the touch fields and reaches the strategy
    // through onSymbolTouch only: the depth book ignores it (see
    // BookUpdateType), and onSymbolBook would hand the strategy the previous
    // depth frame's book at touch rate, stamped fresh.
    if (ev.update.type == BookUpdateType::TOP_OF_BOOK)
    {
      std::lock_guard<SymbolLock> owned(lockFor(sym));
      auto& c = contextFor(sym);
      followVenueTick(c, sym);
      const auto bid = ev.update.bids.empty() ? std::nullopt
                                              : std::optional<BookLevel>(ev.update.bids.front());
      const auto ask = ev.update.asks.empty() ? std::nullopt
                                              : std::optional<BookLevel>(ev.update.asks.front());
      const bool moved = !sameLevel(c.touchBid, bid) || !sameLevel(c.touchAsk, ask);
      c.touchBid = bid;
      c.touchAsk = ask;
      c.lastTouchNs = ev.update.exchangeTsNs.raw();
      if (moved)
      {
        refreshPosition(c, sym);
        onSymbolTouch(c, ev);
      }
      return;
    }

    std::lock_guard<SymbolLock> owned(lockFor(sym));
    auto& c = contextFor(sym);
    followVenueTick(c, sym);
    const auto prevBid = c.touchBid;
    const auto prevAsk = c.touchAsk;
    c.book.applyBookUpdate(ev);
    c.lastUpdateNs = ev.update.exchangeTsNs.raw();
    refreshTouchFromBook(c, ev.update.exchangeTsNs.raw());
    refreshPosition(c, sym);
    const bool moved = !sameLevel(prevBid, c.touchBid) || !sameLevel(prevAsk, c.touchAsk);

    onSymbolBook(c, ev);
    if (moved)
    {
      onSymbolTouch(c, ev);
    }
  }

  void onBar(const BarEvent& ev) override
  {
    SymbolId sym = ev.symbol;
    if (!isSubscribed(sym))
    {
      return;
    }

    std::lock_guard<SymbolLock> owned(lockFor(sym));
    auto& c = contextFor(sym);
    followVenueTick(c, sym);
    c.lastTradePrice = ev.bar.close;
    c.lastUpdateNs = ev.bar.endTime.time_since_epoch().count();
    refreshPosition(c, sym);
    countBarInPosition(c);

    // Push into the per-(symbol, timeframe) ring so multi-TF strategies
    // can recall the last N closed bars without bookkeeping by hand.
    //
    // Its own lock, not the symbol's: inserting a new (symbol, timeframe)
    // key rehashes the whole map, which moves buckets belonging to every
    // other symbol, so per-symbol granularity would not be enough. Always
    // taken while the symbol lock is held, never the other way round.
    {
      std::lock_guard<std::mutex> rings(_barRingMutex);
      auto& ring = _barRings[sym][BarTfKey{ev.barType, ev.barTypeParam}];
      if (ring.size() >= _barRingCapacity.load(std::memory_order_relaxed))
      {
        ring.pop_front();
      }
      ring.push_back(ev.bar);
    }

    onSymbolBar(c, ev);
  }

  void onPositionSet(SymbolId sym, std::optional<Price> entry) override
  {
    if (!isSubscribed(sym))
    {
      return;
    }
    std::lock_guard<SymbolLock> owned(lockFor(sym));
    auto& c = contextFor(sym);
    if (!entry)
    {
      entry = c.entryPrice;
    }
    refreshPosition(c, sym);
    if (entry && !c.position.isZero())
    {
      c.entryPrice = entry;
    }
  }

  void onOrderEvent(const OrderEvent& ev) override
  {
    if (_orderTracker == nullptr)
    {
      // Before the hooks, so that one reads the status its event has just set.
      _ownOrders.note(ev);
    }
    SymbolId sym = ev.order.symbol;
    if (!isSubscribed(sym))
    {
      return;
    }
    std::lock_guard<SymbolLock> owned(lockFor(sym));
    auto& c = contextFor(sym);
    followVenueTick(c, sym);
    // The runner hands a fill to the position manager before it reaches the
    // strategy, so the context a fill or order-update hook reads already
    // counts that fill, as position() does.
    const bool isFill = ev.status == OrderEventStatus::FILLED ||
                        ev.status == OrderEventStatus::PARTIALLY_FILLED;
    refreshPosition(c, sym, isFill ? &ev.fillPrice : nullptr);
    if (isFill)
    {
      onSymbolFill(c, ev);
    }
    else if (ev.status == OrderEventStatus::QUEUE_POSITION_UPDATED)
    {
      onSymbolQueuePositionChange(c, ev);
    }
    else if (ev.status == OrderEventStatus::MARKET_POSITION_CHANGED)
    {
      onSymbolMarketPositionChange(c, ev);
    }
    else
    {
      onSymbolOrderUpdate(c, ev);
    }
  }

 protected:
  virtual void onSymbolTrade(SymbolContext& ctx, const TradeEvent& ev) {}
  virtual void onSymbolBook(SymbolContext& ctx, const BookUpdateEvent& ev) {}
  virtual void onSymbolBar(SymbolContext& ctx, const BarEvent& ev) {}

  // The touch changed: price or size on either side, or a side appeared or
  // emptied. ev is the frame that moved it, a TOP_OF_BOOK frame or a depth
  // frame; after a depth frame this fires once onSymbolBook has returned.
  // A frame that leaves the touch as it was does not fire it.
  virtual void onSymbolTouch(SymbolContext& ctx, const BookUpdateEvent& ev) {}

  // Order-event hooks. The runner forwards every executor event for an
  // order this strategy emitted (FILLED, PARTIALLY_FILLED, CANCELED,
  // REJECTED, etc) through `onOrderEvent`, which dispatches here.
  // Override `onSymbolFill` for fill notifications (the common case)
  // and `onSymbolOrderUpdate` for everything else (cancels, rejects,
  // pending-trigger transitions, etc). Without these hooks native
  // `stop_market` is unusable — there is no other path for the
  // strategy to learn its stop fired.
  virtual void onSymbolFill(SymbolContext& ctx, const OrderEvent& ev) {}
  virtual void onSymbolOrderUpdate(SymbolContext& ctx, const OrderEvent& ev) {}

  // Resting limit order's queue position moved without any other
  // lifecycle transition. `ev.queueAhead` is the volume in front of
  // the order at its price level at this moment; `ev.queueTotal` is
  // the level's total quantity. Backtest only — live exchanges do
  // not publish queue position.
  virtual void onSymbolQueuePositionChange(SymbolContext& ctx, const OrderEvent& ev) {}

  // Resting limit order's categorical market position transitioned.
  // `ev.marketPosition` is the new state (Best, BehindBest,
  // MidSpread, LevelEmpty, Crossed); `ev.distanceToBestTicks` is
  // signed ticks from best on our side. Backtest only.
  virtual void onSymbolMarketPositionChange(SymbolContext& ctx, const OrderEvent& ev) {}

  SymbolContext& ctx(SymbolId sym) noexcept { return contextFor(sym); }
  const SymbolContext& ctx(SymbolId sym) const noexcept { return contextFor(sym); }

  SymbolContext& ctx() noexcept { return contextFor(_symbols[0]); }
  const SymbolContext& ctx() const noexcept { return contextFor(_symbols[0]); }

  SymbolId symbol() const noexcept { return _symbols[0]; }

  bool isSubscribed(SymbolId sym) const noexcept { return _symbolSet.count(sym) > 0; }

  const std::vector<SymbolId>& symbols() const noexcept { return _symbols; }

  // Position and order status queries
  Quantity position(SymbolId sym) const
  {
    return _positionManager ? _positionManager->getPosition(sym) : Quantity{};
  }

  Quantity position() const { return position(_symbols[0]); }

  // As the strategy's own order events left it, or as the attached tracker has
  // it. nullopt before the first event of the order, and once
  // OwnOrders::kFinishedKept other orders have ended after it.
  std::optional<OrderEventStatus> getOrderStatus(OrderId orderId) const
  {
    return _orderTracker ? _orderTracker->getStatus(orderId) : _ownOrders.getStatus(orderId);
  }

  std::optional<OrderState> getOrder(OrderId orderId) const
  {
    return _orderTracker ? _orderTracker->get(orderId) : _ownOrders.get(orderId);
  }

 public:
  // Multi-TF alignment helpers.
  //
  // After a `BarAggregator` of the requested timeframe has emitted at
  // least one bar for the symbol, `lastClosedBar` returns it; before
  // that it returns `std::nullopt`. The ring stores up to
  // `barRingCapacity()` bars per (symbol, tf) and evicts the oldest
  // when full. `lastNClosedBars` returns the most recent `n` in
  // chronological order (oldest first). Lowering the capacity trims every
  // ring to its newest bars at once; raising it keeps the bars held. 0 is
  // taken as 1.
  size_t barRingCapacity() const noexcept
  {
    return _barRingCapacity.load(std::memory_order_relaxed);
  }
  void setBarRingCapacity(size_t n)
  {
    const size_t capacity = std::max<size_t>(n, 1);
    // Under the ring lock, so no push in onBar sees the new capacity before
    // the rings are trimmed to it, and no read sees a ring longer than it.
    std::lock_guard<std::mutex> rings(_barRingMutex);
    _barRingCapacity.store(capacity, std::memory_order_relaxed);
    for (auto& [sym, byTf] : _barRings)
    {
      for (auto& [key, ring] : byTf)
      {
        while (ring.size() > capacity)
        {
          ring.pop_front();
        }
      }
    }
  }

  std::optional<Bar> lastClosedBar(SymbolId sym, BarType type, uint64_t param) const
  {
    std::lock_guard<std::mutex> rings(_barRingMutex);
    auto symIt = _barRings.find(sym);
    if (symIt == _barRings.end())
    {
      return std::nullopt;
    }
    auto tfIt = symIt->second.find(BarTfKey{type, param});
    if (tfIt == symIt->second.end() || tfIt->second.empty())
    {
      return std::nullopt;
    }
    return tfIt->second.back();
  }

  std::vector<Bar> lastNClosedBars(SymbolId sym, BarType type, uint64_t param, size_t n) const
  {
    std::vector<Bar> out;
    std::lock_guard<std::mutex> rings(_barRingMutex);
    auto symIt = _barRings.find(sym);
    if (symIt == _barRings.end())
    {
      return out;
    }
    auto tfIt = symIt->second.find(BarTfKey{type, param});
    if (tfIt == symIt->second.end())
    {
      return out;
    }
    const auto& ring = tfIt->second;
    size_t take = std::min(n, ring.size());
    out.reserve(take);
    for (size_t i = ring.size() - take; i < ring.size(); ++i)
    {
      out.push_back(ring[i]);
    }
    return out;
  }

  // Forgets what the strategy has seen of the market: the book, touch, last
  // trade, entry price and bar count of every symbol, and the closed bars. What
  // it has heard of its orders goes too. The subscriptions, the attached
  // managers and the order numbering stay. A BacktestRunner calls it before
  // each run, so that a second run does not start with the quotes the first one
  // ended on.
  //
  // Does not wait for a hook that is running on another thread: that hook may
  // itself be waiting for the run that begins here. Its symbol keeps its state
  // (all the subscribed symbols from 256 up, if it is one of those).
  void resetMarketState()
  {
    for (size_t sym = 0; sym < kSlots; ++sym)
    {
      SymbolSlot& slot = (*_slots)[sym];
      if (std::unique_lock<SymbolLock> held(slot.lock, std::try_to_lock); held)
      {
        resetSlot(static_cast<SymbolId>(sym), slot);
      }
    }
    if (std::unique_lock<SymbolLock> held(_overflowLock, std::try_to_lock); held)
    {
      for (auto& [sym, slot] : _subscribedOverflowSlots)
      {
        resetSlot(sym, slot);
      }
    }
    std::lock_guard<SymbolLock> others(_otherOverflowLock);
    for (auto& [sym, slot] : _otherOverflowSlots)
    {
      resetSlot(sym, slot);
    }
    _ownOrders.clear();
  }

  // Signal emission
  void emit(const Signal& signal)
  {
    if (_signalHandler)
    {
      _signalHandler->onSignal(signal);
    }
  }

  // One tick's signals handed over together, so a handler that knows how to
  // coalesce (see ISignalHandler::onSignalBatch) can turn a two-sided quote
  // or a ladder requote into a single venue request. With the default
  // handler this is exactly a loop over emit().
  void emitBatch(std::span<const Signal> signals)
  {
    if (_signalHandler)
    {
      _signalHandler->onSignalBatch(signals);
    }
  }

  OrderId emitMarketBuy(SymbolId symbol, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::marketBuy(symbol, qty, id));
    return id;
  }

  OrderId emitMarketSell(SymbolId symbol, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::marketSell(symbol, qty, id));
    return id;
  }

  OrderId emitLimitBuy(SymbolId symbol, Price price, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::limitBuy(symbol, price, qty, id));
    return id;
  }

  OrderId emitLimitSell(SymbolId symbol, Price price, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::limitSell(symbol, price, qty, id));
    return id;
  }

  void emitCancel(OrderId orderId) { emit(Signal::cancel(orderId)); }
  void emitCancelAll(SymbolId symbol) { emit(Signal::cancelAll(symbol)); }

  void emitModify(OrderId orderId, Price newPrice, Quantity newQty)
  {
    emit(Signal::modify(orderId, newPrice, newQty));
  }

  // Stop orders
  OrderId emitStopMarket(SymbolId symbol, Side side, Price triggerPrice, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::stopMarket(symbol, side, triggerPrice, qty, id));
    return id;
  }

  OrderId emitStopLimit(SymbolId symbol, Side side, Price triggerPrice, Price limitPrice,
                        Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::stopLimit(symbol, side, triggerPrice, limitPrice, qty, id));
    return id;
  }

  // Take profit orders
  OrderId emitTakeProfitMarket(SymbolId symbol, Side side, Price triggerPrice, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::takeProfitMarket(symbol, side, triggerPrice, qty, id));
    return id;
  }

  OrderId emitTakeProfitLimit(SymbolId symbol, Side side, Price triggerPrice, Price limitPrice,
                              Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::takeProfitLimit(symbol, side, triggerPrice, limitPrice, qty, id));
    return id;
  }

  // Trailing stop
  OrderId emitTrailingStop(SymbolId symbol, Side side, Price offset, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::trailingStop(symbol, side, offset, qty, id));
    return id;
  }

  OrderId emitTrailingStopPercent(SymbolId symbol, Side side, int32_t callbackBps, Quantity qty)
  {
    OrderId id = nextOrderId();
    emit(Signal::trailingStopPercent(symbol, side, callbackBps, qty, id));
    return id;
  }

  // DEX/AMM liquidity provision. Executed by the on-chain connector.
  OrderId emitProvideLiquidity(SymbolId pool, Price priceLower, Price priceUpper, Quantity liquidity)
  {
    OrderId id = nextOrderId();
    emit(Signal::provideLiquidity(pool, priceLower, priceUpper, liquidity, id));
    return id;
  }

  OrderId emitWithdrawLiquidity(SymbolId pool, Quantity liquidity)
  {
    OrderId id = nextOrderId();
    emit(Signal::withdrawLiquidity(pool, liquidity, id));
    return id;
  }

  // Close position (reduce-only market order)
  OrderId emitClosePosition(SymbolId symbol)
  {
    Quantity pos = position(symbol);
    if (pos.raw() == 0)
    {
      return 0;
    }

    OrderId id = nextOrderId();
    Side side = (pos.raw() > 0) ? Side::SELL : Side::BUY;
    Quantity absQty = Quantity::fromRaw(pos.raw() > 0 ? pos.raw() : -pos.raw());

    auto signal = Signal::marketSell(symbol, absQty, id);
    signal.side = side;
    signal.reduceOnly = true;
    emit(signal);
    return id;
  }

  // Limit orders with TimeInForce
  OrderId emitLimitBuy(SymbolId symbol, Price price, Quantity qty, TimeInForce tif)
  {
    OrderId id = nextOrderId();
    auto signal = Signal::limitBuy(symbol, price, qty, id);
    signal.timeInForce = tif;
    emit(signal);
    return id;
  }

  OrderId emitLimitSell(SymbolId symbol, Price price, Quantity qty, TimeInForce tif)
  {
    OrderId id = nextOrderId();
    auto signal = Signal::limitSell(symbol, price, qty, id);
    signal.timeInForce = tif;
    emit(signal);
    return id;
  }

 private:
  // Order ids are per strategy instance, prefixed with the subscriber id so
  // that strategies sharing a process never collide.
  //
  // A single process-wide counter meant that a second run of the same tape in
  // the same process -- a grid search, a walk-forward, any batch runner --
  // handed out different order ids and different signal ids, so two traces of
  // an identical run did not compare equal byte for byte, and the numbering
  // also moved with however the strategies happened to interleave. A fresh
  // strategy now always starts its own numbering at 1.
  //
  // The namespace is the subscriber id, which is the only identity a strategy
  // has; two strategies holding the same one share an id space, and they are
  // already broken for every bus they sit on.
  static constexpr int kOrderIdStrategyShift = 32;

  // The id, or std::invalid_argument when it has bits the shift would drop
  // (2^32 + 5 would issue the order ids of subscriber 5) or is 2^32 - 1, whose
  // block MultiModePositionTracker numbers its explicit fills from.
  static SubscriberId orderIdSubscriber(SubscriberId id)
  {
    if (id == kExplicitFillOrderIdSubscriber)
    {
      throw std::invalid_argument(
          "subscriber id " + std::to_string(id) +
          " is the block the position tracker numbers its explicit fills from; give the "
          "strategy an id below 4294967295");
    }
    if ((id >> kOrderIdStrategyShift) != 0)
    {
      throw std::invalid_argument(
          "subscriber id " + std::to_string(id) +
          " does not fit an order id: order ids are (subscriber id << 32) + n, so the id must "
          "be below 4294967296");
    }
    return id;
  }

  OrderId nextOrderId() noexcept
  {
    return (static_cast<OrderId>(_id) << kOrderIdStrategyShift) + (_nextOrderId++);
  }

  // Caller holds the symbol lock. The book was sized on the tick the registry
  // held at construction, usually the 0.01 placeholder of a symbol registered
  // before its connector started. When a connector has since applied the
  // venue's tick (SymbolRegistry::applyVenueTick), the book is rebuilt on it.
  // The connector applies it in start() before its socket opens, so the book
  // is still empty here; a book with levels in it would lose them, and the
  // venue's next snapshot refills it. One acquire load per event otherwise.
  void followVenueTick(SymbolContext& c, SymbolId sym)
  {
    const uint64_t revision = _venueTicks->revision();
    uint64_t& seen = slotFor(sym).venueTickSeen;
    if (revision == seen)
    {
      return;
    }
    seen = revision;
    takeVenueTick(c, sym);
  }

  // Out of line: it is rare, and the room for a new book would slow down every event.
  LRVX_NO_INLINE void takeVenueTick(SymbolContext& c, SymbolId sym)
  {
    const auto tick = _venueTicks->tickFor(sym);
    if (tick && tick->raw() > 0 && tick->raw() != c.book.tickSize().raw())
    {
      c.book = NLevelOrderBook<SymbolContext::kDefaultBookLevels>(*tick);
    }
  }

  // Pull the latest position and cost basis from the attached
  // IPositionManager into the per-symbol context so `ctx.position` /
  // `ctx.is_long()` / `ctx.is_flat()` / `ctx.unrealizedPnl()` reflect fills
  // the executor has dispatched. Without this hook the SymbolContext.position
  // field is dead — initialised to zero and never updated — which silently
  // produces 0-trade backtests when a strategy guards entries on
  // `ctx.is_flat()` and exits on `ctx.is_long()`.
  //
  // One question per tick. This runs on every trade, every book update and
  // every bar while the symbol lock is held, and it used to ask getPosition()
  // and getAverageEntryPrice() separately: on the shipped trackers that is
  // two acquisitions of the manager's mutex -- the one the execution thread
  // also wants -- and two passes over the symbol's lots, on the market-data
  // thread, for a pair of values that come from the same state under the same
  // lock.
  void refreshPosition(SymbolContext& c, SymbolId sym, const Price* fillPrice = nullptr) noexcept
  {
    if (_positionManager)
    {
      const PositionSnapshot snap = _positionManager->positionSnapshot(sym);
      c.position = snap.position;
      c.avgEntryPrice = snap.avgEntryPrice;
      followEntry(c, sym, snap, fillPrice);
    }
  }

  // Moves the entry price by the change in position since the last refresh.
  // `fillPrice` is the price of the fill that caused it, when the caller
  // knows one. A change that arrives without one (a seeded position, or a
  // fill that reached the manager before its event reached the strategy)
  // takes the manager's cost basis instead.
  void followEntry(SymbolContext& c, SymbolId sym, const PositionSnapshot& snap,
                   const Price* fillPrice) noexcept
  {
    SymbolSlot& slot = slotFor(sym);
    const int64_t prev = slot.followedPositionRaw;
    const int64_t now = snap.position.raw();
    if (now == prev && (now == 0 || c.entryPrice))
    {
      return;
    }
    slot.followedPositionRaw = now;
    if (now == 0)
    {
      c.entryPrice.reset();
      c.barsInPosition = 0;
      return;
    }
    const bool opened = prev == 0 || (prev > 0) != (now > 0);
    if (opened)
    {
      c.barsInPosition = 0;
      c.entryPrice = fillPrice ? std::optional<Price>(*fillPrice) : snap.avgEntryPrice;
      slot.entryRest = 0;
      return;
    }
    resizeEntry(c, slot.entryRest, Quantity::fromRaw(prev > 0 ? prev : -prev),
                Quantity::fromRaw(now > 0 ? now : -now), snap, fillPrice);
  }

  // The part of followEntry() for a position that grew or shrank. Apart from
  // it, so that a bar or a trade that leaves the position alone does not pay
  // for it.
  LRVX_NO_INLINE static void resizeEntry(SymbolContext& c, int64_t& rest, Quantity before,
                                         Quantity after, const PositionSnapshot& snap,
                                         const Price* fillPrice) noexcept
  {
    if (!c.entryPrice || (after > before && !fillPrice))
    {
      c.entryPrice = snap.avgEntryPrice;
      rest = 0;
      return;
    }
    detail::AverageCost entry{*c.entryPrice, rest};
    if (after > before)
    {
      entry.add(before, after - before, *fillPrice);
      c.entryPrice = entry.price;
    }
    else
    {
      entry.reduce(before, before - after);
    }
    rest = entry.rest;
  }

  // Caller holds the symbol lock and has refreshed the position for a bar.
  static void countBarInPosition(SymbolContext& c) noexcept
  {
    if (!c.position.isZero())
    {
      ++c.barsInPosition;
    }
  }

  // Caller holds the symbol lock and has just applied a depth frame: the
  // touch mirrors the book's new top. Both writers overwrite the touch
  // unconditionally — frames arrive in exchange order on one socket, and a
  // timestamp guard would have to special-case frames that carry no time
  // (their exchangeTsNs is 0).
  static void refreshTouchFromBook(SymbolContext& c, int64_t exchangeTsNs) noexcept
  {
    auto bid = c.book.bestBid();
    auto ask = c.book.bestAsk();
    c.touchBid = bid ? std::optional<BookLevel>(BookLevel(*bid, c.book.bidAtPrice(*bid)))
                     : std::nullopt;
    c.touchAsk = ask ? std::optional<BookLevel>(BookLevel(*ask, c.book.askAtPrice(*ask)))
                     : std::nullopt;
    c.lastTouchNs = exchangeTsNs;
  }

  static bool sameLevel(const std::optional<BookLevel>& a,
                        const std::optional<BookLevel>& b) noexcept
  {
    if (a.has_value() != b.has_value())
    {
      return false;
    }
    return !a || (a->price == b->price && a->quantity == b->quantity);
  }

  // One lock per slot of the table below, on its own cache line so that
  // locking one symbol does not bounce a neighbour's line between bus threads.
  // Symbols past the table share a single lock.
  //
  // Reentrant, because a hook can emit an order that an executor fills
  // synchronously and re-enters this strategy for the same symbol on the
  // same thread. A thread that already owns the slot skips the wait
  // entirely, so reentrancy costs one relaxed load rather than a
  // std::recursive_mutex, which is about twice a plain mutex uncontended.
  //
  // The wait is BusyBackoff, the same primitive the bus consumer loop
  // uses. Measured against a std::mutex at every contention point that
  // matters here: 1.6 ns against 5.0 uncontended, 1.8 against 7.6 with two
  // threads on one slot, and 221 against 380 with a 200 ns section and
  // three times more runnable threads than cores. A plain spin would be
  // the wrong answer for a section this long -- the lock is held across
  // the strategy hook, which is user code and may block -- but ADAPTIVE is
  // not a plain spin: it pauses 128 times, then yields, then sleeps, so a
  // waiter cedes the core instead of starving the holder it is waiting
  // for. AGGRESSIVE, which spins 2048 times before yielding, measures
  // three times worse under contention here, which is the degradation
  // rt_spin_guard.h already warns about.
  //
  // The owner is a std::thread::id rather than the address of a
  // function-local `thread_local`, which is what this used to be. The
  // address was 0.8 ns cheaper, but a `thread_local` in a header compiled
  // into a static archive gets a non-position-independent access model,
  // and linking that archive into a shared object fails outright on ELF
  // (`relocation R_X86_64_TPOFF32 against hidden symbol ... can not be
  // used when making a shared object`). The Python extension module is
  // exactly that link. Mach-O does not care, so the machine this was
  // written on could not see it. Fixing it with -ftls-model on the one
  // target that happened to fail would leave every future shared-object
  // consumer of liblrvx to rediscover it, so the thread-local is gone
  // instead.
  class SymbolLock
  {
   public:
    void lock()
    {
      const std::thread::id me = std::this_thread::get_id();
      if (_owner.load(std::memory_order_relaxed) == me)
      {
        ++_depth;
        return;
      }
      if (_held.exchange(true, std::memory_order_acquire)) [[unlikely]]
      {
        wait();
      }
      _owner.store(me, std::memory_order_relaxed);
      _depth = 1;
    }

    bool try_lock()
    {
      const std::thread::id me = std::this_thread::get_id();
      if (_owner.load(std::memory_order_relaxed) == me)
      {
        ++_depth;
        return true;
      }
      bool expected = false;
      if (!_held.compare_exchange_strong(expected, true, std::memory_order_acquire,
                                         std::memory_order_relaxed))
      {
        return false;
      }
      _owner.store(me, std::memory_order_relaxed);
      _depth = 1;
      return true;
    }

    void unlock()
    {
      if (--_depth != 0)
      {
        return;
      }
      _owner.store(std::thread::id{}, std::memory_order_relaxed);
      _held.store(false, std::memory_order_release);
    }

   private:
    LRVX_NO_INLINE void wait()
    {
      BusyBackoff backoff(BackoffMode::ADAPTIVE);
      do
      {
        backoff.pause();
      } while (_held.load(std::memory_order_relaxed) ||
               _held.exchange(true, std::memory_order_acquire));
    }

    // A non-lock-free atomic here would take a lock inside the fast path
    // that exists to avoid one, so fail the build rather than get slower
    // in silence.
    static_assert(std::atomic<std::thread::id>::is_always_lock_free,
                  "SymbolLock needs a lock-free atomic thread id");

    std::atomic<bool> _held{false};
    // A default-constructed id is "no thread", which is the free state.
    std::atomic<std::thread::id> _owner{};
    uint32_t _depth{0};
  };

  // One symbol's context: nothing until the symbol is first used, then a heap
  // block that stays where it is for the life of the strategy. A context
  // carries a full 512-level book, about 8 KB, so a strategy pays for the
  // symbols it uses and not for every id the table has room for.
  //
  // The subscribed symbols get theirs in the constructor. ctx() may also name
  // a symbol the strategy is not subscribed to, from the hooks of two symbols
  // at once, so the first use is settled by a compare-exchange.
  class ContextSlot
  {
   public:
    ContextSlot() = default;
    ContextSlot(const ContextSlot&) = delete;
    ContextSlot& operator=(const ContextSlot&) = delete;
    ~ContextSlot() { delete _ctx.load(std::memory_order_acquire); }

    SymbolContext& get()
    {
      SymbolContext* c = _ctx.load(std::memory_order_acquire);
      return c ? *c : create();
    }

    // Null until the symbol is first used.
    SymbolContext* existing() const { return _ctx.load(std::memory_order_acquire); }

   private:
    LRVX_NO_INLINE SymbolContext& create()
    {
      auto fresh = std::make_unique<SymbolContext>();
      SymbolContext* current = nullptr;
      if (_ctx.compare_exchange_strong(current, fresh.get(), std::memory_order_acq_rel,
                                       std::memory_order_acquire))
      {
        return *fresh.release();
      }
      return *current;
    }

    std::atomic<SymbolContext*> _ctx{nullptr};
  };

  // What a dispatch needs for one symbol, on one cache line: taking the lock
  // brings the rest in with it. The alignment sits on the member.
  struct SymbolSlot
  {
    alignas(64) SymbolLock lock;
    ContextSlot context;
    // The venue tick log revision the symbol's book last followed
    // (followVenueTick). Written under the lock only.
    uint64_t venueTickSeen{0};
    // The position SymbolContext::entryPrice and barsInPosition were last
    // brought up to (followEntry). Written under the lock only.
    int64_t followedPositionRaw{0};
    // What the rounding of SymbolContext::entryPrice leaves out
    // (detail::AverageCost). Written under the lock only.
    int64_t entryRest{0};
  };
  static_assert(sizeof(SymbolSlot) == 64);

  static constexpr size_t kSlots = 256;
  using SlotTable = std::array<SymbolSlot, kSlots>;

  SymbolSlot& slotFor(SymbolId sym) const
  {
    return sym < kSlots ? (*_slots)[sym] : overflowSlot(sym);
  }

  // The subscribed symbols past the table have their slots made in the
  // constructor, and that map does not change afterwards, so it is read without
  // a lock. A slot for any other symbol is made when a hook first names it, and
  // hooks of two symbols may do that at once: that map has a lock of its own,
  // held for the lookup only.
  LRVX_NO_INLINE SymbolSlot& overflowSlot(SymbolId sym) const
  {
    if (auto it = _subscribedOverflowSlots.find(sym); it != _subscribedOverflowSlots.end())
    {
      return it->second;
    }
    std::lock_guard<SymbolLock> owned(_otherOverflowLock);
    return _otherOverflowSlots[sym];
  }

 protected:
  // What the hooks of a symbol run under. A thread may take it again, so a
  // strategy whose hooks need a lock that the calling thread may hold can wait
  // for this one first, on its own terms.
  SymbolLock& lockFor(SymbolId sym) const noexcept
  {
    return sym < kSlots ? (*_slots)[sym].lock : _overflowLock;
  }

 private:
  SymbolContext& contextFor(SymbolId sym) const { return slotFor(sym).context.get(); }

  // Caller holds the lock the slot belongs to. A symbol without a context has
  // had no bars either.
  void resetSlot(SymbolId sym, SymbolSlot& slot)
  {
    if (SymbolContext* c = slot.context.existing())
    {
      c->reset();
      slot.followedPositionRaw = 0;
      std::lock_guard<std::mutex> rings(_barRingMutex);
      _barRings.erase(sym);
    }
  }

  // On the heap: a strategy has no business carrying a padded slot per symbol
  // in its own footprint.
  std::unique_ptr<SlotTable> _slots{std::make_unique<SlotTable>()};
  mutable std::unordered_map<SymbolId, SymbolSlot> _subscribedOverflowSlots;
  alignas(64) mutable SymbolLock _overflowLock;
  alignas(64) mutable SymbolLock _otherOverflowLock;
  mutable std::unordered_map<SymbolId, SymbolSlot> _otherOverflowSlots;

  std::atomic<OrderId> _nextOrderId{1};

  SubscriberId _id;
  ISignalHandler* _signalHandler{nullptr};
  OrderTracker* _orderTracker{nullptr};
  OwnOrders _ownOrders;
  IPositionManager* _positionManager{nullptr};
  std::vector<SymbolId> _symbols;
  std::vector<SymbolInfo> _symbolInfos;
  // Venue ticks applied after construction.
  std::shared_ptr<const VenueTickLog> _venueTicks;
  std::set<SymbolId> _symbolSet;

  // Per-(symbol, timeframe) ring of the most recent closed bars.
  // Capacity is the same for every (symbol, tf) slot; tune with
  // `setBarRingCapacity` when a strategy needs deeper history.
  std::atomic<size_t> _barRingCapacity{64};
  mutable std::mutex _barRingMutex;
  std::unordered_map<SymbolId,
                     std::unordered_map<BarTfKey, std::deque<Bar>, BarTfKeyHash>>
      _barRings;
};

}  // namespace lrvx
