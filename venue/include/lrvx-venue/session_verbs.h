/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * SBE session-layer verbs, served at the gateway BEFORE the frame reaches the
 * order-entry decoder (they are session state, never matched or journaled):
 *
 *  - ResendRequest{fromSeq}: replay exec reports with seq >= fromSeq from the
 *    account's resend log (SessionRegistry). A fromSeq older than the retained
 *    log answers with SnapshotRequired{lastSeq} -- an explicit signal, never a
 *    silent hole.
 *  - AccountSnapshotRequest: reconnect reconciliation from
 *    MatchingEngine::snapshotAccount -- open orders as a series of Accepted
 *    frames (restingOnBook=0 for pending stops), terminated by
 *    SnapshotEnd{position, lastSeq}. Snapshot frames are session-layer:
 *    unsequenced (seq 0) and deliberately NOT in the resend log (a resend
 *    replays what was originally sequenced; replaying a point-in-time
 *    snapshot there would be stale and meaningless). SnapshotEnd carries the
 *    stream's lastSeq so the client resumes gap detection from the exact
 *    point (registry lastSeq is untouched by the snapshot itself).
 *  - SetSessionConfig{codEnabled}: wire negotiation of per-session
 *    cancel-on-disconnect. Fire-and-forget with an observable effect (a later
 *    disconnect sweeps or keeps the orders); no reply frame. Decoded by
 *    makeSbeSessionConfigVerb, applied by the gateway to the live session.
 *
 * The first two are limited in number per account (sbeRequestLimit). One above
 * the limit is answered with Rejected{RateLimited}, which is unsequenced and
 * names no order.
 */
#pragma once

#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx-venue/session.h"
#include "lrvx-venue/session_registry.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lrvx::venue
{

template <class Book, size_t IngressCap, size_t OutboundCap>
class SequencedShard;  // sequenced_shard.h

// How many resend and snapshot requests an account may send: 50 in 10 seconds,
// counted apart from its orders. There is no ban: a client that asks too often
// still needs the answer to know its own orders.
inline SessionRateLimit sbeRequestLimit() noexcept
{
  SessionRateLimit l;
  l.banAfterRejects = 0;
  return l;
}

namespace detail
{

// The requests each account has sent. By account, so that a client does not
// start from zero when it connects again.
class SbeRequestCount
{
 public:
  explicit SbeRequestCount(const SessionRateLimit& limit) : fresh_(limit.policy()) {}

  // False when this request is above the limit.
  bool take(uint64_t account, int64_t nowNs)
  {
    std::lock_guard<std::mutex> lk(m_);
    return sent_.try_emplace(account, fresh_)
        .first->second.tryConsume(lrvx::RateLimitPolicy::ActionKind::Submit, nowNs);
  }

 private:
  const lrvx::RateLimitPolicy fresh_;
  std::mutex m_;
  std::unordered_map<uint64_t, lrvx::RateLimitPolicy> sent_;
};

// False when the request was above the limit and has been refused.
inline bool admitSbeRequest(SbeRequestCount& count, uint64_t account, SessionRegistry& registry)
{
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  if (count.take(account, std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()))
  {
    return true;
  }
  OrderRejected refusal;
  refusal.reason = RejectReason::RateLimited;
  std::vector<uint8_t> rsp;
  SbeOrderEntryCodec::encode(OutboundEvent{refusal}, rsp);
  registry.enqueueRaw(account, std::move(rsp));
  return false;
}

inline bool isSbeResendRequest(const uint8_t* p, size_t n)
{
  return SbeOrderEntryCodec::templateId(p, n) ==
         static_cast<uint16_t>(SbeOrderEntryCodec::InTmpl::ResendRequest);
}

// Answers a ResendRequest from the account's log.
inline void serveSbeResend(const uint8_t* p, size_t n, uint64_t account, SessionRegistry& registry)
{
  const auto fromSeq = SbeOrderEntryCodec::decodeResendRequest(p, n);
  if (!fromSeq)
  {
    return;  // malformed verb: consumed, nothing to serve
  }
  if (registry.resendFrom(account, *fromSeq) == SessionRegistry::ResendResult::TooOld)
  {
    std::vector<uint8_t> rsp;
    SbeOrderEntryCodec::encodeSnapshotRequired(registry.lastSeq(account), rsp);
    registry.enqueueRaw(account, std::move(rsp));
  }
}

inline bool isSbeSnapshotRequest(const uint8_t* p, size_t n)
{
  return SbeOrderEntryCodec::templateId(p, n) ==
         static_cast<uint16_t>(SbeOrderEntryCodec::InTmpl::AccountSnapshotRequest);
}

// Queues the snapshot of `account` to its connection. Called where the engine
// may be read.
template <class Engine>
void sendSbeSnapshot(Engine& engine, uint64_t account, SessionRegistry& registry)
{
  if (!registry.live(account))
  {
    return;
  }
  const auto snap = engine.snapshotAccount(account);
  const SymbolId sym = engine.config().id;
  Frames frames;
  std::vector<uint8_t> frame;
  uint32_t count = 0;
  for (const auto& o : snap.openOrders)
  {
    SbeOrderEntryCodec::encode(
        OutboundEvent{OrderAccepted{o.id, sym, o.side, o.price, o.leaves, true, Quantity{}, account,
                                    0, o.cumQty}},
        frame);
    frames.push_back(frame);
    ++count;
  }
  for (const auto& st : snap.pendingStops)
  {
    // A pending stop has not triggered -- it has filled nothing.
    SbeOrderEntryCodec::encode(
        OutboundEvent{OrderAccepted{st.id, sym, st.side, st.trigger, st.quantity, false, Quantity{},
                                    account}},
        frame);
    frames.push_back(frame);
    ++count;
  }
  registry.enqueueReplay(account, std::move(frames),
                         [&](uint64_t lastSeq)
                         {
                           SbeOrderEntryCodec::SnapshotEnd se;
                           se.account = account;
                           se.positionQtyRaw = snap.positionQty;
                           se.positionEntryRaw = snap.positionEntry.raw();
                           se.openOrders = count;
                           se.lastSeq = lastSeq;
                           SbeOrderEntryCodec::encodeSnapshotEnd(se, frame);
                           return std::move(frame);
                         });
}

// The snapshot requests that wait for the matching thread, at most one per
// account. Every answer pauses matching: requests that come while one waits are
// answered together, by one more snapshot after it.
class SbeSnapshotRequests
{
 public:
  // False when a request of `account` waits already: it will see to this one.
  bool add(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m_);
    const auto [it, added] = askedAgain_.try_emplace(account, false);
    it->second = !added;
    return added;
  }

  // The waiting request is over. True when another one came meanwhile.
  bool remove(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m_);
    const auto it = askedAgain_.find(account);
    const bool again = it != askedAgain_.end() && it->second;
    askedAgain_.erase(account);
    return again;
  }

 private:
  std::mutex m_;
  std::unordered_map<uint64_t, bool> askedAgain_;
};

// One request that waits. A shard that stops drops it without an answer, and the
// account can ask again.
class WaitingSbeSnapshot
{
 public:
  WaitingSbeSnapshot(std::shared_ptr<SbeSnapshotRequests> requests, uint64_t account)
      : requests_(std::move(requests)), account_(account)
  {
  }
  WaitingSbeSnapshot(const WaitingSbeSnapshot&) = delete;
  WaitingSbeSnapshot& operator=(const WaitingSbeSnapshot&) = delete;
  ~WaitingSbeSnapshot() { over(); }

  // True when another request came while this one waited.
  bool over()
  {
    const auto requests = std::move(requests_);
    return requests && requests->remove(account_);
  }

 private:
  std::shared_ptr<SbeSnapshotRequests> requests_;
  uint64_t account_;
};

template <class Shard>
void querySbeSnapshot(Shard& shard, uint64_t account, SessionRegistry& registry,
                      const std::shared_ptr<SbeSnapshotRequests>& requests)
{
  if (!requests->add(account))
  {
    return;
  }
  auto waiting = std::make_shared<WaitingSbeSnapshot>(requests, account);
  shard.query(
      [&shard, &registry, account, requests, waiting = std::move(waiting)](const auto& engine)
      {
        const bool again = waiting->over();
        sendSbeSnapshot(engine, account, registry);
        if (again)
        {
          querySbeSnapshot(shard, account, registry, requests);
        }
      });
}

// Recognises the two requests, holds them to the limit and hands the ones that
// pass on: a resend is served from the log, a snapshot by `snapshot(account,
// registry)`.
template <class Snapshot>
SessionVerbHandler limitedSbeVerbs(const SessionRateLimit& limit, Snapshot snapshot)
{
  auto count = std::make_shared<SbeRequestCount>(limit);
  return [count = std::move(count), snapshot = std::move(snapshot)](
             const uint8_t* p, size_t n, uint64_t account, SessionRegistry& registry) -> bool
  {
    const bool resend = isSbeResendRequest(p, n);
    if (!resend && !isSbeSnapshotRequest(p, n))
    {
      return false;
    }
    if (!registry.live(account) || !admitSbeRequest(*count, account, registry))
    {
      return true;
    }
    if (resend)
    {
      serveSbeResend(p, n, account, registry);
    }
    else
    {
      snapshot(account, registry);
    }
    return true;
  };
}

}  // namespace detail

// The SBE verb handler of a venue that matches in a SequencedShard. A snapshot
// is taken on the matching thread, between two commands (SequencedShard::query).
//
// A report still on its way from the matching thread to the registry is in the
// snapshot already, and reaches the client behind it with the next number. So
// SnapshotEnd.lastSeq is never ahead of what the snapshot shows, and a report
// above it may repeat what the snapshot has shown.
//
// One request of an account waits at a time. Those that come meanwhile get one
// answer together, taken after the last of them.
//
// The count of requests and the waiting one live in the handler, and its copies
// share them. Gateways over one registry get the same handler: with one call
// each, every gateway would count on its own. Gateways with a registry each get
// a handler each: a snapshot goes to the registry of the request that waits.
//
// The shard must outlive the gateway. The registry must live until the shard
// has stopped: a snapshot that waits for the matching thread writes to it. A
// shard that has failed or stopped answers a snapshot request with nothing.
template <class Book, size_t IngressCap, size_t OutboundCap>
SessionVerbHandler makeSbeSessionVerbs(SequencedShard<Book, IngressCap, OutboundCap>& shard,
                                       const SessionRateLimit& limit = sbeRequestLimit())
{
  return detail::limitedSbeVerbs(
      limit,
      [&shard, requests = std::make_shared<detail::SbeSnapshotRequests>()](
          uint64_t account, SessionRegistry& registry)
      { detail::querySbeSnapshot(shard, account, registry, requests); });
}

// The same over an engine (any Book instantiation) that is matched on the
// thread that reads the connection, or under a lock the caller holds around
// both. The engine must outlive the gateway.
//
// Throws std::logic_error for the engine of a SequencedShard: the matching
// thread changes it while a snapshot would read it. Pass the shard.
template <class Engine>
SessionVerbHandler makeSbeSessionVerbs(Engine& engine,
                                       const SessionRateLimit& limit = sbeRequestLimit())
{
  if constexpr (requires { engine.matchedByShard(); })
  {
    if (engine.matchedByShard())
    {
      throw std::logic_error(
          "makeSbeSessionVerbs: this engine is matched by a SequencedShard, pass the shard itself");
    }
  }
  return detail::limitedSbeVerbs(limit,
                                 [&engine](uint64_t account, SessionRegistry& registry)
                                 { detail::sendSbeSnapshot(engine, account, registry); });
}

// SBE decoder for the session-config verb (SetSessionConfig -> per-session
// cancel-on-disconnect). The gateway applies the returned update to the live
// session; there is no reply frame (fire-and-forget by design).
inline SessionConfigHandler makeSbeSessionConfigVerb()
{
  return [](const uint8_t* p, size_t n) -> std::optional<SessionConfigUpdate>
  {
    const auto cod = SbeOrderEntryCodec::decodeSetSessionConfig(p, n);
    if (!cod)
    {
      return std::nullopt;
    }
    return SessionConfigUpdate{*cod};
  };
}

}  // namespace lrvx::venue
