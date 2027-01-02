/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/execution/abstract_execution_listener.h"
#include "lrvx/execution/order.h"
#include "lrvx/util/base/time.h"

#include <string>
#include <string_view>

namespace lrvx
{

enum class OrderEventStatus
{
  NEW,
  SUBMITTED,
  ACCEPTED,
  PARTIALLY_FILLED,
  FILLED,
  PENDING_CANCEL,
  CANCELED,
  EXPIRED,
  REJECTED,
  REPLACED,
  // Conditional order statuses
  PENDING_TRIGGER,
  TRIGGERED,
  TRAILING_UPDATED,
  // Queue position changed without any other lifecycle transition.
  // Backtest-only: surfaces movement of `queueAhead` as proportional
  // shrink / queue-consumption fills happen at the order's level.
  QUEUE_POSITION_UPDATED,
  // Market position of a resting order moved across categorical
  // states (best, behind_best, mid_spread, level_empty, crossed).
  // Backtest-only.
  MARKET_POSITION_CHANGED,
  // Replace-in-flight states. SUBMITTED fires immediately on
  // replaceOrder(); ACCEPTED fires after the ack latency; REJECTED
  // fires when the original order has already filled or cannot be
  // replaced. REPLACED stays the terminal "old gone, new alive".
  REPLACE_SUBMITTED,
  REPLACE_ACCEPTED,
  REPLACE_REJECTED,
  // Rejected pre-submission by client-side rate-limit enforcement.
  // See RateLimitPolicy + SimulatedExecutor::setRateLimitPolicy.
  REJECTED_RATE_LIMIT,
  // On-chain (DEX) lifecycle. PENDING_ONCHAIN: broadcast to the mempool,
  // not yet confirmed (probabilistic). REVERTED: the chain rejected the
  // transaction (reason in rejectReason). REPLACED_GAS: re-broadcast with
  // higher gas, superseding the pending tx. Connector-driven; backtest
  // and CEX paths never emit these.
  PENDING_ONCHAIN,
  REVERTED,
  REPLACED_GAS
};

// Categorical position of a resting limit order relative to the
// current top-of-book on its side.
enum class MarketPosition : uint8_t
{
  Unknown = 0,
  Best,        // our level is best on our side
  BehindBest,  // there is a better level on our side
  MidSpread,   // our price is strictly between best bid and best ask
  LevelEmpty,  // only our orders remain at this level
  Crossed,     // our price crosses the opposite side
};

// Per-lifecycle-stage timestamps stamped when the corresponding status
// transition fires. Zero means "not reached yet".
//
// Domain: UnixNanos on both paths. The backtest stamps them from the
// simulated wall clock; a live venue reports them in its own wall epoch.
// "Engine-time on backtests" in the old comment meant the simulated wall
// clock, not the sequencer -- the two paths were always the same domain, the
// aliases just could not say so.
struct OrderTimestamps
{
  UnixNanos submittedAtNs{};
  UnixNanos acceptedAtNs{};
  UnixNanos firstFillAtNs{};
  UnixNanos lastFillAtNs{};
  UnixNanos canceledAtNs{};
  UnixNanos rejectedAtNs{};
  UnixNanos triggeredAtNs{};
  UnixNanos expiredAtNs{};
};

// A cancel the venue refuses is reported as REJECTED on the order, with a
// reason that starts with this. The order goes on working.
inline constexpr std::string_view kCancelRejectedPrefix = "cancel rejected: ";

struct OrderEvent
{
  using Listener = IOrderExecutionListener;
  OrderEventStatus status = OrderEventStatus::NEW;
  Order order{};
  Order newOrder{};
  Quantity fillQty{0};
  std::string rejectReason;

  bool isRefusedCancel() const noexcept
  {
    return status == OrderEventStatus::REJECTED &&
           std::string_view{rejectReason}.starts_with(kCancelRejectedPrefix);
  }

  // On-chain (DEX) metadata, filled by the connector. txHash identifies
  // the broadcast transaction; confirmations counts blocks since
  // inclusion. The REVERTED reason reuses rejectReason. Empty / zero on
  // CEX and backtest events.
  std::string txHash;
  uint32_t confirmations{0};

  // For fills and trailing updates
  Price fillPrice{};
  Price newTrailingPrice{};

  // For fills of a spot pair on a live venue: what the venue has kept of the
  // coin itself as its fee, negative for a rebate paid in the coin. fillQty is
  // the size of the trade and does not count it; the position trackers take it
  // off the position. Zero where the fee is paid in another currency, or is not
  // known.
  Quantity baseFee{0};

  // A fee the venue told of after the fill it is for. Nothing has traded.
  bool isFeeAlone() const noexcept
  {
    return status == OrderEventStatus::PARTIALLY_FILLED && fillQty.isZero() && !baseFee.isZero();
  }

  // For PARTIALLY_FILLED / FILLED: true if the order rested in the
  // book and was consumed by an aggressive opposite trade (maker);
  // false if the order arrived marketable and crossed the book
  // (taker). Meaningless for non-fill statuses.
  bool isMaker{false};

  // For fills of a live venue: the order that filled had this id before, and
  // another order has it now. A replace that keeps the id puts a new order of
  // the venue under it, and the one it replaced can still report a fill. The
  // position moves by it, the order under the id has filled no more.
  bool isOfEarlierOrder{false};

  // For QUEUE_POSITION_UPDATED, PARTIALLY_FILLED, FILLED events on
  // backtest limit orders: volume ahead and total volume at the
  // order's level at the time the event was emitted. Zero on live
  // events and on non-limit orders.
  Quantity queueAhead{0};
  Quantity queueTotal{0};

  // For MARKET_POSITION_CHANGED and every event on a resting limit
  // order: categorical position relative to top-of-book and signed
  // distance in ticks from best on our side. Positive = behind best,
  // negative = ahead of best (mid-spread / crossed).
  MarketPosition marketPosition{MarketPosition::Unknown};
  int32_t distanceToBestTicks{0};

  // Snapshot of per-lifecycle-stage timestamps for the order at the
  // moment this event was emitted. The slot corresponding to the
  // current status is the freshest; earlier stages carry their
  // historical timestamps. Unreached stages read zero.
  OrderTimestamps timestamps{};

  uint64_t tickSequence{0};  // internal, set by bus

  MonoNanos recvNs{};
  // Bus-publish stamp, like every publish stamp in the engine. One bybit path
  // used to store the venue's createTime here -- a wall epoch in a steady
  // field, read by nobody; it now stamps mono like its sibling paths, and the
  // venue's own clock lives where it belongs, in exchangeTsNs.
  MonoNanos publishNs{};
  UnixNanos exchangeTsNs{};

  void dispatchTo(IOrderExecutionListener& listener) const
  {
    switch (status)
    {
      case OrderEventStatus::NEW:
        break;
      case OrderEventStatus::SUBMITTED:
        listener.onOrderSubmitted(order);
        break;
      case OrderEventStatus::ACCEPTED:
        listener.onOrderAccepted(order);
        break;
      case OrderEventStatus::PARTIALLY_FILLED:
        listener.onOrderPartiallyFilled(order, fillQty, fillPrice);
        break;
      case OrderEventStatus::FILLED:
        listener.onOrderFilled(order, fillQty, fillPrice);
        break;
      case OrderEventStatus::PENDING_CANCEL:
        listener.onOrderPendingCancel(order);
        break;
      case OrderEventStatus::CANCELED:
        listener.onOrderCanceled(order);
        break;
      case OrderEventStatus::EXPIRED:
        listener.onOrderExpired(order);
        break;
      case OrderEventStatus::REJECTED:
        listener.onOrderRejected(order, rejectReason);
        break;
      case OrderEventStatus::REPLACED:
        listener.onOrderReplaced(order, newOrder);
        break;
      case OrderEventStatus::PENDING_TRIGGER:
        listener.onOrderPendingTrigger(order);
        break;
      case OrderEventStatus::TRIGGERED:
        listener.onOrderTriggered(order);
        break;
      case OrderEventStatus::TRAILING_UPDATED:
        listener.onTrailingStopUpdated(order, newTrailingPrice);
        break;
      case OrderEventStatus::QUEUE_POSITION_UPDATED:
        listener.onOrderQueuePositionChange(order, queueAhead, queueTotal);
        break;
      case OrderEventStatus::MARKET_POSITION_CHANGED:
        listener.onOrderMarketPositionChange(
            order, static_cast<uint8_t>(marketPosition), distanceToBestTicks);
        break;
      case OrderEventStatus::REPLACE_SUBMITTED:
        listener.onOrderReplaceSubmitted(order, newOrder);
        break;
      case OrderEventStatus::REPLACE_ACCEPTED:
        listener.onOrderReplaceAccepted(order, newOrder);
        break;
      case OrderEventStatus::REPLACE_REJECTED:
        listener.onOrderReplaceRejected(order, newOrder, rejectReason);
        break;
      case OrderEventStatus::REJECTED_RATE_LIMIT:
        listener.onOrderRejected(order, rejectReason);
        break;
      case OrderEventStatus::PENDING_ONCHAIN:
        listener.onOrderPendingOnchain(order, txHash);
        break;
      case OrderEventStatus::REVERTED:
        listener.onOrderReverted(order, rejectReason);
        break;
      case OrderEventStatus::REPLACED_GAS:
        listener.onOrderGasReplaced(order, newOrder);
        break;
    }

    // The raw fan-out, after the typed dispatch, exactly as
    // IOrderExecutionListener::onOrderEvent documents itself. Until now no
    // dispatch path called it: the typed callbacks hand over the Order and the
    // fill payload and never the event, so everything that lives only on the
    // event -- recvNs, publishNs, exchangeTsNs, queue position, maker/taker,
    // the on-chain fields -- was unreachable from any bus subscriber, and
    // OrderJourneyTracer (whose only hook this is) was fed by hand from
    // BacktestRunner and got nothing at all in live. The default is a no-op,
    // so a listener that overrides only typed callbacks is unaffected.
    listener.onOrderEvent(*this);
  }
};

// Lives here rather than in event_dispatcher.h: an EventBus names the
// dispatcher as a dependent type, so the specialization only has to be
// visible where a bus for THIS event is instantiated, and whoever has that
// bus already has this header.
template <typename T>
struct EventDispatcher;

template <>
struct EventDispatcher<OrderEvent>
{
  template <typename Sub>
  static void dispatch(const OrderEvent& ev, Sub& listener)
  {
    ev.dispatchTo(listener);
  }
};

}  // namespace lrvx
