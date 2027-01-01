/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_info_client.h"
#include "lrvx-connectors/hyperliquid/hl_info_types_account.h"
#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/hyperliquid/hl_ws_types.h"
#include "lrvx-connectors/hyperliquid/hyperliquid_order_ledger.h"

#include <lrvx/execution/bus/order_execution_bus.h>
#include <lrvx/execution/order_tracker.h>
#include <lrvx/log/abstract_logger.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace lrvx
{

// The last fill the stream passed on, so a restarted process can resume there.
// Trade ids are hashes, not a sequence, so every trade id seen at timeMs is
// kept. After a lost window with no later fill (onFillsLost) it is the
// millisecond after the window, with no trade ids.
struct HyperliquidFillWatermark
{
  int64_t timeMs{0};
  std::vector<uint64_t> tidsAtTime;
};

struct HyperliquidUserStreamConfig
{
  // The master account, subaccount or vault. Never the API wallet that signs
  // for it: the venue reports nothing under an agent's address.
  std::string user;

  // Where to resume; the first start() closes the gap from it. Unset: the
  // newest of the account's recent fills becomes the watermark (time 0 when
  // there are none), none is passed on, and the owner reconciles positions
  // from the clearinghouse state.
  std::optional<HyperliquidFillWatermark> resumeFrom;

  // The perp dex for the clearinghouse state; "" is the first perp dex.
  std::string dex;

  // Feeds beyond orderUpdates, userFills and userEvents, each subscribed when
  // on.
  bool clearinghouseState{true};
  bool spotState{true};
  bool ledgerUpdates{true};
  bool twap{true};

  // Venue messages and info answers wait in one queue (at most maxQueued, at
  // least 1) for the stream's thread. A delivering thread waits up to
  // queueFullWait for room, holding back the socket; then see onOverflow.
  // While the websocket client is stopping the message is queued past the
  // bound instead, since WsClient::stop() waits for the delivery.
  size_t maxQueued{65'536};
  std::chrono::milliseconds queueFullWait{std::chrono::seconds{10}};

  // Delay before each retry of a failed info request; a request is given up
  // after 1 + retryDelays.size() failed attempts. Zero retries at once. A
  // connection error (hl::isConnectionError) while the stream's websocket is
  // not connected does not count as an attempt; the request is resent when
  // the connection opens. Delays run on a timer thread; when it cannot be
  // created the retry is sent at once and a warning is logged.
  std::vector<std::chrono::milliseconds> retryDelays{std::chrono::milliseconds{500},
                                                     std::chrono::milliseconds{1000},
                                                     std::chrono::milliseconds{2000}};

  // How long a live fill, and those after it, wait to be passed on when an
  // order was modified before its oid was heard: a fill under a new oid may
  // then be of either order. An order update or an answer that names the oid
  // ends the wait; after it the fill goes to the earlier order.
  std::chrono::milliseconds fillOwnerWait{std::chrono::seconds{2}};
};

// Reports that are not events of an order this process sent. Every handler is
// optional. They are called one at a time, never concurrently with each other
// or with a publish on the order bus.
struct HyperliquidUserStreamHandlers
{
  // A fill that resolves to no order in the ledger: another process, a manual
  // order, a liquidation, or a TWAP slice. The owner books it as a position
  // change; this is the only handler through which such fills should move the
  // position.
  std::function<void(const hl::UserFill&)> onForeignFill;
  // A TWAP slice with its TWAP id. The same fill also reaches onForeignFill;
  // this one is for TWAP bookkeeping and must not move the position again.
  std::function<void(const hl::TwapSliceFill&)> onTwapFill;
  std::function<void(const hl::TwapHistoryEntry&)> onTwapUpdate;
  std::function<void(const hl::WsUserFunding&)> onFunding;
  std::function<void(const hl::WsLiquidation&)> onLiquidation;
  std::function<void(const hl::ClearinghouseState&)> onClearinghouseState;
  std::function<void(const hl::SpotClearinghouseState&)> onSpotState;
  std::function<void(const hl::LedgerUpdate&)> onLedgerUpdate;
  // Fills in [fromMs, toMs] may never have been passed on: the venue's
  // history (the most recent 10000 fills) no longer reached the watermark, the
  // request kept failing or did not decode, or a fill of a ledger order did
  // not fit the fixed point. The owner reconciles from the clearinghouse
  // state.
  //
  // For a gap, fromMs is the watermark's time and toMs the time of the first
  // fill passed on after it, or the local clock when the gap was given up. For
  // a fill that does not fit, both are its time and it is not passed on.
  //
  // No fill older than toMs is passed on afterwards. Unseen fills at toMs
  // still pass when a fill ended the window; otherwise the watermark moves to
  // toMs + 1.
  std::function<void(int64_t fromMs, int64_t toMs, std::string_view reason)> onFillsLost;
  // The queue stayed full for queueFullWait. The waiting message and every
  // message delivered after it until the queue ran empty were dropped
  // (`dropped` in all), so the owner reconciles orders and positions with the
  // venue. Called once per overflow, after the messages queued before it, and
  // logged as an error. Dropped fills are refetched from the watermark as
  // after a reconnect. Before there is a watermark the recent-fills request is
  // resent, and live fills dropped meanwhile are reported only by this call.
  std::function<void(size_t dropped)> onOverflow;
};

// The account's private stream from Hyperliquid, turned into the engine's
// order events.
//
// Subscribes to orderUpdates, userFills (aggregateByTime off, since
// aggregation merges partial fills under one trade id) and userEvents for the
// configured user, plus the optional feeds. Fills come from userFills only:
// userEvents repeats them without a snapshot flag, so its fills are ignored.
//
// Use one stream per account per websocket client. orderUpdates and userEvents
// do not name the user, so the client refuses them for a second user on the
// same connection. Two streams of the same account on one client both receive
// every message and would publish fills twice.
//
// Order events go on the order bus for orders the ledger resolves
// (HyperliquidOrderLedger::find); fills of other orders go to onForeignFill.
// The executor publishes status events for the same orders, so each status is
// claimed first (HyperliquidOrderLedger::claimStatus) and each report is
// handled under the order's turn. A turn held past the ledger's wait is logged
// and the report handled without it. Before an order's first event the stream
// claims SUBMITTED and publishes it when granted, so exactly one SUBMITTED
// leads. A modify's replacement gets none.
//
// Each orderUpdates message binds all its oids to their cloids before any
// update is handled, updates that report an end first and the older oid before
// the newer. A modify arrives as one message (new oid open or ended, old oid
// canceled, same cloid), often before the modify's answer; this order binds the
// new oid to the pending replacement, which commits the replace. The stream then publishes the old order's
// REPLACED (HyperliquidOrderLedger::takeReplace) before anything else of the
// message, with the replacement in the tracker by then. A fill of the
// replacement that comes before its orderUpdates commits the replace too, when
// the old order has its oid. When it has none, the fill may be of either: it and
// the live fills after it wait for the oid, at most fillOwnerWait.
//
// Events per report:
//  - a fill: the ledger's increment (onStreamFill) as PARTIALLY_FILLED, or
//    FILLED when it completes the order and the claim is granted. isMaker is
//    the fill's crossed flag negated. The tracker is told as well
//    (HyperliquidOrderLedger::trackFills), also of a fill that comes after the
//    order's end. A fill that adds nothing still moves the watermark; one that
//    does not fit the fixed point goes to onFillsLost.
//  - "open": ACCEPTED for a resting order, nothing for a trigger order (the
//    executor publishes PENDING_TRIGGER).
//  - "triggered": TRIGGERED.
//  - no ACCEPTED or TRIGGERED when the same message reports the order's end
//    (an IOC that fills at once) or the tracker already holds it as ended.
//  - "canceled", "*Canceled", "scheduledCancel", "internalCancel" and a
//    userEvents nonUserCancel: CANCELED, with the status in rejectReason.
//    "rejected" and "*Rejected": REJECTED. On a granted claim the tracker is
//    told and the ledger entry completed. A nonUserCancel that resolves to no
//    order is dropped; its order update reports it.
//  - "filled": no event (the fills carry it); the ledger entry is completed.
//  - the end of an order whose modify the executor could not settle
//    (HyperliquidOrderLedger::leaveReplaceOpen): REPLACE_REJECTED ahead of it.
//  - a replaced order: only its REPLACED, though the venue reports it
//    canceled. Its late fills are still its own.
//  - any other status is logged and publishes nothing.
//
// Fills are passed on in time order and never twice:
//  - the watermark is the time of the last fill passed on and every trade id
//    seen at that time. Older fills, and fills at that time with a seen trade
//    id, are dropped;
//  - start() does not wait for a snapshot: a subscription another holder
//    keeps alive on the same client is not resent and gets none. With a
//    watermark it closes the gap at once. Without one it fetches the recent
//    fills and their newest becomes the watermark, passing none on. Live and
//    snapshot fills are held back until then. When every attempt fails
//    (logged as an error) the stream begins anyway: a snapshot that came
//    meanwhile sets the watermark, otherwise the first fill passed on does,
//    and onFillsLost is not called;
//  - after that, each userFills snapshot marks a resubscription and closes
//    the gap: userFillsByTime from the watermark's time, page by page, each
//    page starting at the previous page's last fill, until a page holds fewer
//    than 2000 fills or reaches the snapshot's oldest fill. A full page whose
//    fills all share its start time cannot be followed; the next page starts
//    1 ms later and onFillsLost names the window. Fetched, snapshot and
//    held-back live fills are then passed on in time order. A snapshot during
//    a gap close restarts it from the current watermark;
//  - when the watermark has trade ids and the first page does not start with
//    one of them at the watermark's time, the history no longer reaches it:
//    onFillsLost names the window and the fetched fills are still passed on.
//    When every attempt fails, onFillsLost names the window and the stream
//    carries on from the snapshot;
//  - a userFills message that does not decode is a gap of its own, closed the
//    same way with no snapshot to stop at. Before there is a watermark it is
//    only logged as an error.
//
// The other feeds (ledger updates, TWAP, fundings) also replay recent entries
// on every subscription; the owner tells repeats apart by hash or time and id.
//
// Threading: handlers and publishes run on the websocket's delivery thread,
// the info transport's thread, or the stream's retry timer thread, serialised
// through the queue: the thread that finds it idle drains it. A handler may
// destroy the stream on any of these threads. start() queues the session's
// first request, so the request, and retries of an immediate failure, can run
// on the calling thread. The stream's own thread never waits for queue room.
class HyperliquidUserStream
{
 public:
  HyperliquidUserStream(std::shared_ptr<hl::WsClient> ws, std::shared_ptr<hl::InfoClient> info,
                        std::shared_ptr<HyperliquidOrderLedger> ledger, OrderTracker* tracker,
                        OrderExecutionBus* orderBus, std::shared_ptr<ILogger> logger,
                        HyperliquidUserStreamConfig config,
                        HyperliquidUserStreamHandlers handlers = {});
  ~HyperliquidUserStream();

  HyperliquidUserStream(const HyperliquidUserStream&) = delete;
  HyperliquidUserStream& operator=(const HyperliquidUserStream&) = delete;

  // Subscribes. The websocket client is started and stopped by its owner;
  // subscriptions made before it opens are sent when it does.
  //
  // After stop(), even from inside a handler that called stop(), it starts a
  // new session and keeps the watermark; nothing of the stopped session runs
  // after stop().
  //
  // Returns false when the websocket client refused a subscription (another
  // user's stream holds orderUpdates or userEvents on it, or a channel carries
  // another data type): the refusal is logged, this call's subscriptions are
  // withdrawn and the session is stopped. True otherwise, including when
  // already started or when a handler stopped it before start() returned.
  bool start();
  // Unsubscribes and drops anything held back; later info answers publish
  // nothing. Returns once no handler of this stream runs. From inside a
  // handler it requests the stop and returns at once.
  void stop();

  // The last fill passed on, to persist for a restart. Safe to call from any
  // thread while the stream runs.
  HyperliquidFillWatermark watermark() const;

  // True while a gap is being closed, or the first answer that sets the
  // watermark is awaited.
  bool catchingUp() const;

  struct Impl;

 private:
  std::shared_ptr<Impl> _impl;
};

}  // namespace lrvx
