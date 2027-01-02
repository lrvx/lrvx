/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Exec-report delivery: account -> session routing with per-session bounded
 * outbound queues.
 *
 * The per-frame Responder in the gateways answers only the connection that
 * carried the command; an asynchronous event (a maker fill from a foreign
 * aggressor, a stop trigger, a GTD expiry, a liquidation cancel, a FillHeld)
 * has no request context and previously had no path to its owner's session.
 * SessionRegistry closes that hole:
 *
 *   engine sink -> registry.route(event) -> AccountStream (per account)
 *     -> seq stamp + event log + encode -> SessionWriter (per connection)
 *       -> bounded queue -> writer thread -> socket
 *
 * Threading contract: the matching thread NEVER blocks on a client socket.
 * route() encodes and enqueues under the account-stream mutex; the socket
 * write happens on the session's writer thread. A full queue is a slow
 * consumer: the connection is shut down (the reader loop then exits and
 * detaches), the frames are dropped, and GatewayCounters::
 * slowConsumerDisconnects is bumped. The client recovers the gap via
 * ResendRequest after reconnecting.
 *
 * The AccountStream OUTLIVES connections: the outbound sequence number and the
 * bounded resend log persist across a disconnect, so an event that fires while
 * the account is offline is logged and served on reconnect (session-layer
 * recovery). It starts when a gateway announces the account (expect(), called
 * from the gateway's own setters), or at the first attach for an account nobody
 * announced: an event that fires before the client has logged on is numbered
 * and kept like any other.
 *
 * The resend log stores (seq, OutboundEvent, first-send timestamp), NOT
 * encoded frames: frames are (re)encoded per the session's protocol at send
 * and at resend time. SBE encoding is deterministic, so an SBE resend is
 * byte-identical to the original transmission; FIX REQUIRES re-encoding on
 * resend (PossDupFlag 43=Y and OrigSendingTime 122 change BodyLength and
 * CheckSum, so a byte replay was never viable there).
 */
#pragma once

#include "lrvx-venue/messages.h"
#include "lrvx-venue/metrics.h"
#include "lrvx/util/concurrency/thread_body.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace lrvx::venue
{

// Wall-clock nanoseconds: the timestamp logged with each outbound event (FIX
// SendingTime 52 at first send, OrigSendingTime 122 on a PossDup resend).
inline int64_t wallClockNs() noexcept
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

class SessionRegistry;

// Gateway hook for session-layer verbs (resend / snapshot): return true when
// the raw inbound frame was a session verb and was fully handled. The SBE
// implementation lives in session_verbs.h.
using SessionVerbHandler = std::function<bool(const uint8_t* frame, size_t n, uint64_t account,
                                              SessionRegistry& registry)>;

// Wire-negotiated per-session configuration (today: cancel-on-disconnect).
// A gateway hook decodes an inbound frame into an update, or nullopt when the
// frame is not a session-config verb; the gateway applies the update to the
// live session. Fire-and-forget by design: the update takes effect
// immediately and has no reply of its own (its effect is observable -- a
// disconnect sweeps or keeps the orders). The SBE decoder lives in
// session_verbs.h (makeSbeSessionConfigVerb).
struct SessionConfigUpdate
{
  bool cancelOnDisconnect{false};
};
using SessionConfigHandler =
    std::function<std::optional<SessionConfigUpdate>(const uint8_t* frame, size_t n)>;

struct DeliveryConfig
{
  size_t queueCapacity{256};       // per-connection outbound frames before slow-consumer disconnect
  size_t resendLogCapacity{1024};  // per-account retained events for ResendRequest
  // Frames of resends and snapshots that may wait for one connection, beside
  // queueCapacity: they were asked for, and a whole resend log is longer than
  // the queue. Never refuses a reply when no earlier one is still waiting.
  size_t replayCapacity{8192};
};

using Frames = std::vector<std::vector<uint8_t>>;

// Per-connection outbound writer: a bounded queue drained by a dedicated
// thread. Producers (matching thread, session reader thread) never block on
// the socket; overflow closes the connection.
class SessionWriter
{
 public:
  using WriteFn = std::function<bool(const uint8_t*, size_t)>;
  using CloseFn = std::function<void()>;

  SessionWriter(WriteFn write, CloseFn close, const DeliveryConfig& cfg,
                GatewayCounters* counters = nullptr)
      : write_(std::move(write)),
        close_(std::move(close)),
        capacity_(cfg.queueCapacity),
        replayCapacity_(cfg.replayCapacity),
        counters_(counters)
  {
    thread_ = makeThread(
        "venue.session.writer",
        [this]
        {
          run();
          std::lock_guard<std::mutex> lk(m_);
          finished();
        },
        [this]
        {
          std::lock_guard<std::mutex> lk(m_);
          shutDown();
          finished();
        });
  }
  ~SessionWriter() { stop(); }

  SessionWriter(const SessionWriter&) = delete;
  SessionWriter& operator=(const SessionWriter&) = delete;

  // Producer side. Never blocks. Returns false if the writer is dead (the
  // frame was dropped). Overflow marks the writer dead, shuts the socket down
  // (the reader loop exits and tears the session down) and bumps the
  // slow-consumer counter exactly once.
  bool enqueue(std::vector<uint8_t> frame)
  {
    return push([&]
                {
                  if (q_.size() - replayQueued_ >= capacity_)
                  {
                    return false;
                  }
                  q_.push_back({std::move(frame), false});
                  return true; });
  }

  // The frames of one resend or snapshot, queued together and counted apart
  // from the live ones. A client that keeps asking and never reads runs into
  // replayCapacity instead.
  bool enqueueReplay(Frames frames)
  {
    return push([&]
                {
                  if (replayQueued_ != 0 && replayQueued_ + frames.size() > replayCapacity_)
                  {
                    return false;
                  }
                  for (auto& f : frames)
                  {
                    q_.push_back({std::move(f), true});
                  }
                  replayQueued_ += frames.size();
                  return true; });
  }

  bool dead() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return dead_;
  }

  // Force-kill: mark dead and shut the connection down (used to displace an
  // older connection of the same account). The connection's own reader thread
  // still owns detach() + stop(), and may be through with both: then this does
  // nothing, the descriptor can already be another client's. For the same
  // reason the callback runs under the lock.
  void kill()
  {
    {
      std::lock_guard<std::mutex> lk(m_);
      if (dead_ || !close_)
      {
        return;
      }
      shutDown();
    }
    cv_.notify_one();
  }

  // Give what is queued up to `drain` to leave, then join the writer thread. A
  // peer that is not reading has its connection shut down at that point, so
  // the caller is never held longer. Called by the owning connection on
  // teardown; idempotent. Neither callback is called once this has returned.
  void stop(std::chrono::milliseconds drain = std::chrono::seconds(1))
  {
    {
      std::unique_lock<std::mutex> lk(m_);
      stopping_ = true;
      cv_.notify_one();
      if (!finishedCv_.wait_for(lk, drain, [this]
                                { return finished_; }))
      {
        shutDown();
      }
    }
    if (thread_.joinable())
    {
      thread_.join();
    }
    std::lock_guard<std::mutex> lk(m_);
    close_ = {};
  }

 private:
  struct Queued
  {
    std::vector<uint8_t> frame;
    bool replay;
  };

  // m_ held.
  void shutDown()
  {
    dead_ = true;
    if (close_)
    {
      close_();
    }
  }

  // The writer thread's last word. m_ held.
  void finished()
  {
    finished_ = true;
    finishedCv_.notify_all();
  }

  // `add` queues under the lock, or returns false when there is no room.
  template <class Add>
  bool push(Add&& add)
  {
    bool queued = false;
    {
      std::lock_guard<std::mutex> lk(m_);
      if (dead_ || stopping_)
      {
        return false;
      }
      queued = add();
      if (!queued)
      {
        if (counters_ != nullptr)
        {
          counters_->slowConsumerDisconnects.fetch_add(1, std::memory_order_relaxed);
        }
        shutDown();
      }
    }
    cv_.notify_one();
    return queued;
  }

  void run()
  {
    std::unique_lock<std::mutex> lk(m_);
    while (true)
    {
      cv_.wait(lk, [this]
               { return stopping_ || dead_ || !q_.empty(); });
      if (dead_)
      {
        q_.clear();
        return;
      }
      if (q_.empty())
      {
        if (stopping_)
        {
          return;  // drained
        }
        continue;
      }
      const Queued f = std::move(q_.front());
      q_.pop_front();
      if (f.replay)
      {
        --replayQueued_;
      }
      lk.unlock();
      const bool ok = write_(f.frame.data(), f.frame.size());
      lk.lock();
      if (!ok)
      {
        q_.clear();
        shutDown();  // peer gone mid-write: make sure the reader unblocks too
        return;
      }
    }
  }

  WriteFn write_;
  CloseFn close_;
  size_t capacity_;
  size_t replayCapacity_;
  GatewayCounters* counters_;
  mutable std::mutex m_;
  std::condition_variable cv_;
  std::condition_variable finishedCv_;
  std::deque<Queued> q_;
  size_t replayQueued_{0};  // how many of q_ are replay
  bool dead_{false};
  bool stopping_{false};
  bool finished_{false};
  std::thread thread_;
};

class SessionRegistry
{
 public:
  // Serialize an event for this account's protocol, stamped with the
  // per-session outbound sequence number; `tsNs` is the wall-clock send time
  // (FIX SendingTime; SBE ignores it). Return false when the event has no wire
  // form for this protocol (nothing is sent or logged).
  using Encoder =
      std::function<bool(const OutboundEvent&, uint64_t seq, int64_t tsNs, std::vector<uint8_t>&)>;
  // The same job as Encoder, for an event that travels with TEXT the event
  // itself has no room for -- how long a rate limit still has to run, how long
  // a ban has left. OrderRejected is the engine's message about an order, and
  // why a SESSION refused a frame is not a property of any order; growing it
  // a text field would put session state inside every exec report the engine
  // ever emits. So the text rides beside the event, and only a protocol with
  // somewhere to put it (FIX Text 58) is asked for it.
  //
  // Optional: without one, a refusal with text falls back to the plain Encoder
  // and the client gets the reason without the wait, exactly as before.
  using RejectEncoder = std::function<bool(const OutboundEvent&, std::string_view text,
                                           uint64_t seq, int64_t tsNs, std::vector<uint8_t>&)>;
  // One retained outbound event: assigned seq, first-send wall-clock time, the
  // protocol-agnostic event itself (re-encoded on resend) and the text it was
  // first sent with, so a resend says the same thing the original did.
  struct Logged
  {
    uint64_t seq;
    int64_t tsNs;
    OutboundEvent event;
    std::string text;
    bool sent;  // handed to a connection, live or as a resend
  };

  explicit SessionRegistry(DeliveryConfig cfg = {}, GatewayCounters* counters = nullptr)
      : cfg_(cfg), counters_(counters)
  {
  }

  // Say, before anybody has connected, which accounts are served and how their
  // events are encoded. An event is numbered and kept only for a stream that
  // knows its encoder; without this, everything that happens to an account
  // between a restart and its first connection is lost without a trace, a fill
  // included. The gateways call it from their setters.
  //
  // `accounts` as for attach(): the first is the identity, the others are read
  // from its stream, and stay so while the connection that speaks for them is
  // away. An encoder already in place is kept.
  void expect(const std::vector<uint64_t>& accounts, const Encoder& encoder,
              const RejectEncoder& rejectEncoder = {})
  {
    if (accounts.empty() || (accounts.size() == 1 && accounts.front() == 0))
    {
      return;
    }
    const uint64_t identity = accounts.front();
    std::lock_guard<std::mutex> lk(m_);
    for (const uint64_t a : accounts)
    {
      if (a == 0 || a == identity)
      {
        continue;
      }
      declared_[a] = identity;
      if (!connected(a))
      {
        alias_.emplace(a, identity);
      }
    }
    AccountStream& s = *ownStream(identity);
    std::lock_guard<std::mutex> slk(s.m);
    if (!s.encoder)
    {
      s.encoder = encoder;
    }
    if (!s.rejectEncoder)
    {
      s.rejectEncoder = rejectEncoder;
    }
  }

  // Bind a live connection to `account`. A concurrent older connection for the
  // same account is displaced (its socket is shut down; its own reader loop
  // detaches it). The returned writer is owned by the caller (the connection
  // thread), which must detach() and stop() it on teardown.
  //
  // Null when the reports of `account` go to a stream that carries other
  // accounts as well: a connected session of another identity speaks for it, or
  // it is itself the identity of a session of several. This connection would
  // get somebody else's. The caller closes it.
  std::shared_ptr<SessionWriter> attach(uint64_t account, Encoder encoder,
                                        SessionWriter::WriteFn write, SessionWriter::CloseFn close,
                                        RejectEncoder rejectEncoder = {}, bool held = false)
  {
    return attach(std::vector<uint64_t>{account}, std::move(encoder), std::move(write),
                  std::move(close), std::move(rejectEncoder), held);
  }

  // Bind a connection that speaks for SEVERAL accounts -- the ordinary shape
  // of a client bridge carrying many customers down one socket. They share ONE
  // stream, keyed by the first account; the rest are aliases onto it. An
  // account of the set that has a connection of its own loses it. Null as
  // above, when the stream carries an account that is not in the set.
  //
  // One stream, not one per account sharing a writer, for two reasons. Each
  // stream stamps its own sequence number, so N streams on one socket would
  // interleave N sequence spaces the client cannot reassemble or resend
  // against. And an event that names two of the session's accounts -- a trade
  // between two of the bridge's own customers -- would be encoded and
  // delivered once per account, so the client would see it twice.
  //
  // `held`: events are numbered and kept but not sent until logOn(), for a
  // protocol whose first message has to be the answer to a Logon.
  std::shared_ptr<SessionWriter> attach(const std::vector<uint64_t>& accounts, Encoder encoder,
                                        SessionWriter::WriteFn write, SessionWriter::CloseFn close,
                                        RejectEncoder rejectEncoder = {}, bool held = false)
  {
    const uint64_t identity = accounts.empty() ? 0 : accounts.front();
    auto writer =
        std::make_shared<SessionWriter>(std::move(write), std::move(close), cfg_, counters_);
    std::vector<std::shared_ptr<SessionWriter>> displaced;
    {
      std::lock_guard<std::mutex> lk(m_);
      const auto spokenFor = alias_.find(identity);
      if ((spokenFor != alias_.end() && connected(spokenFor->second)) ||
          !leaveOnly(identity, accounts))
      {
        return nullptr;
      }
      alias_.erase(identity);
      Binding b{ownStream(identity), identity, {}};
      for (const uint64_t a : accounts)
      {
        if (a == 0 || a == identity)
        {
          continue;
        }
        if (auto own = streams_.find(a); own != streams_.end())
        {
          std::lock_guard<std::mutex> slk(own->second->m);
          displaced.push_back(release(*own->second));
        }
        alias_[a] = identity;
        b.extras.push_back(a);
      }
      {
        AccountStream& s = *b.stream;
        std::lock_guard<std::mutex> slk(s.m);
        displaced.push_back(release(s));
        s.writer = writer;
        s.encoder = std::move(encoder);
        s.rejectEncoder = std::move(rejectEncoder);
        s.held = held;
      }
      bound_.emplace(writer.get(), std::move(b));
    }
    // One live connection per account: shut the older ones down. The reader
    // thread of each unblocks, detaches (a no-op now) and joins its own writer.
    for (const auto& d : displaced)
    {
      if (d)
      {
        d->kill();
      }
    }
    return writer;
  }

  // Unbind `writer`, whatever account it was attached for. After detach
  // returns, no further events reach this connection (synchronized on the
  // stream mutex); the seq counter and resend log stay for the next attach.
  void detach(uint64_t /*account*/, const std::shared_ptr<SessionWriter>& writer)
  {
    detach(writer);
  }
  void detach(const std::vector<uint64_t>& /*accounts*/,
              const std::shared_ptr<SessionWriter>& writer)
  {
    detach(writer);
  }

  void detach(const std::shared_ptr<SessionWriter>& writer)
  {
    std::lock_guard<std::mutex> lk(m_);
    const auto it = bound_.find(writer.get());
    if (it == bound_.end())
    {
      return;
    }
    const Binding b = std::move(it->second);
    bound_.erase(it);
    {
      std::lock_guard<std::mutex> slk(b.stream->m);
      if (b.stream->writer == writer)
      {
        release(*b.stream);
      }
      else if (b.stream->writer)
      {
        return;  // displaced: the accounts belong to the newer connection
      }
    }
    // The borrowed accounts stay with the stream: what happens to them is kept
    // there until the session is back, unless one of them opens a session of its
    // own. An account announced for another session goes back to that one.
    for (const uint64_t a : b.extras)
    {
      if (const auto al = alias_.find(a); al != alias_.end() && al->second == b.identity)
      {
        restoreAlias(a);
      }
    }
    if (!alias_.contains(b.identity))  // or a session that speaks for it displaced this one
    {
      restoreAlias(b.identity);
    }
  }

  // Route one outbound event to the account(s) it belongs to. Called from the
  // matching thread; never blocks on a socket.
  void route(const OutboundEvent& e)
  {
    uint64_t targets[2] = {0, 0};
    int n = 0;
    accountsOf(e, targets, n);
    std::shared_ptr<AccountStream> first;
    for (int i = 0; i < n; ++i)
    {
      if (targets[i] == 0)
      {
        continue;  // unrouteable (unbound/trusted-transport account)
      }
      auto stream = streamOf(targets[i]);
      // A self-trade and a trade between two accounts of ONE session are the
      // same thing seen from the socket: one report stream, so one copy. The
      // comparison is on the stream rather than the account id, because a
      // session that speaks for several accounts has one of the first and
      // several of the second.
      if (!stream || stream == first)
      {
        continue;
      }
      deliver(*stream, e);
      first = std::move(stream);
    }
  }

  // Deliver an event to one specific account (session-level rejects). `text`
  // is what the reason cannot say on its own -- see RejectEncoder.
  void send(uint64_t account, const OutboundEvent& e, std::string_view text = {})
  {
    if (const auto stream = streamOf(account))
    {
      deliver(*stream, e, text);
    }
  }

  // The accounts an outbound event belongs to, written into `out` (n is 0, 1
  // or 2; `Trade`, `FillHeld` and `FillRejected` name both sides). Account 0
  // means unrouteable.
  //
  // Public because route() is not the only caller that needs the answer: a
  // deployment that fans events out itself, or one asking which sessions an
  // event concerns, previously had to re-derive this mapping and then drift
  // from it as events gained accounts.
  static void accountsOf(const OutboundEvent& e, uint64_t out[2], int& n)
  {
    // TradingStatusChanged, DerivativesUpdated: nobody's in particular.
    static_assert(std::variant_size_v<OutboundEvent> == 17,
                  "a new event: say here whose it is, or its owner never hears of it");
    n = 0;
    if (const auto* a = std::get_if<OrderAccepted>(&e))
    {
      out[n++] = a->account;
    }
    else if (const auto* r = std::get_if<OrderRejected>(&e))
    {
      out[n++] = r->account;
    }
    else if (const auto* r = std::get_if<CancelRejected>(&e))
    {
      out[n++] = r->account;
    }
    else if (const auto* t = std::get_if<Trade>(&e))
    {
      out[n++] = t->makerAccount;
      out[n++] = t->takerAccount;
    }
    else if (const auto* x = std::get_if<OrderExecuted>(&e))
    {
      out[n++] = x->account;
    }
    else if (const auto* c = std::get_if<OrderCanceled>(&e))
    {
      out[n++] = c->account;
    }
    else if (const auto* m = std::get_if<OrderModified>(&e))
    {
      out[n++] = m->account;
    }
    else if (const auto* g = std::get_if<OrderTriggered>(&e))
    {
      out[n++] = g->account;
    }
    else if (const auto* fh = std::get_if<FillHeld>(&e))
    {
      out[n++] = fh->makerAccount;
      out[n++] = fh->takerAccount;
    }
    else if (const auto* fr = std::get_if<FillRejected>(&e))
    {
      out[n++] = fr->takerAccount;
      out[n++] = fr->makerAccount;
    }
    else if (const auto* mp = std::get_if<MmpTriggered>(&e))
    {
      out[n++] = mp->accountId;
    }
    else if (const auto* f = std::get_if<FeeCharged>(&e))
    {
      out[n++] = f->account;
    }
    else if (const auto* l = std::get_if<Liquidation>(&e))
    {
      out[n++] = l->account;
    }
    else if (const auto* b = std::get_if<BalanceUpdate>(&e))
    {
      out[n++] = b->account;
    }
    else if (const auto* p = std::get_if<PositionAdjusted>(&e))
    {
      out[n++] = p->account;
    }
  }

  enum class ResendResult : uint8_t
  {
    Served,     // frames (possibly zero: fromSeq == lastSeq + 1) queued to the live writer
    TooOld,     // fromSeq is not of this log -> client needs a snapshot
    NoSession,  // account unknown or no live connection
  };

  // Session-layer recovery: replay logged events with seq >= fromSeq into the
  // account's live writer, re-encoded with their ORIGINAL seqs through the
  // session's encoder. SBE encoding is deterministic, so the replayed frames
  // are byte-identical to the original transmissions.
  //
  // TooOld covers both ends: an event trimmed out of the log, and a number
  // above the next one, which only an earlier run of the venue can have given.
  ResendResult resendFrom(uint64_t account, uint64_t fromSeq)
  {
    auto stream = streamOf(account);
    if (!stream)
    {
      return ResendResult::NoSession;
    }
    std::lock_guard<std::mutex> lk(stream->m);
    AccountStream& s = *stream;
    if (!live(s) || !s.encoder)
    {
      return ResendResult::NoSession;
    }
    if (fromSeq > s.lastSeq + 1 ||
        (fromSeq <= s.lastSeq && (s.log.empty() || fromSeq < s.log.front().seq)))
    {
      return ResendResult::TooOld;
    }
    countResend();
    Frames frames;
    for (const Logged& logged : s.log)
    {
      std::vector<uint8_t> frame;
      if (logged.seq >= fromSeq &&
          encodeInto(s, logged.event, logged.text, logged.seq, logged.tsNs, frame))
      {
        frames.push_back(std::move(frame));
      }
    }
    if (!frames.empty() && s.writer->enqueueReplay(std::move(frames)))
    {
      markSent(s, fromSeq, s.lastSeq);
    }
    return ResendResult::Served;
  }

  // Copy of the retained log entries with fromSeq <= seq <= toSeq (toSeq 0 =
  // no upper bound).
  std::vector<Logged> logSlice(uint64_t account, uint64_t fromSeq, uint64_t toSeq = 0)
  {
    auto stream = streamOf(account);
    if (!stream)
    {
      return {};
    }
    std::lock_guard<std::mutex> lk(stream->m);
    return slice(*stream, fromSeq, toSeq == 0 ? stream->lastSeq : toSeq);
  }

  // ---- for a protocol that numbers its session-layer messages (FIX) ----
  // These act for one connection, not for an account: once another connection
  // has taken the account over they return false and touch nothing, so a
  // displaced one cannot write into the socket of its successor.

  using SequencedBuild = std::function<std::vector<uint8_t>(uint64_t seq, int64_t tsNs)>;

  // Allocate the next outbound seq and enqueue the frame `build` produces for
  // it, atomically with respect to routed events (same stream mutex, so the
  // wire order matches the seq order). For session-layer messages that consume
  // a seq but are NOT replayable from the event log -- FIX admin traffic
  // (Heartbeat/TestRequest/ResendRequest/Logout); a later resend covers their
  // seqs with GapFill.
  bool sendSequencedRaw(const std::shared_ptr<SessionWriter>& writer, const SequencedBuild& build)
  {
    return withStream(writer, [&](AccountStream& s)
                      {
                        ++s.lastSeq;
                        return s.writer->enqueue(build(s.lastSeq, wallClockNs())); });
  }

  // The answer to an accepted Logon, and the end of the hold attach() put on
  // the connection. Normally it takes the next number; events numbered before
  // it show up at the client as a gap, which it asks to be resent.
  //
  // `restart`: the numbers begin at 1 (ResetSeqNumFlag 141=Y, or a client new
  // to this run). Events already sent belong to the old numbers and are
  // dropped. The ones no client has been sent follow the answer as new
  // messages, 2, 3, ...; if some of those are gone, number 2 stays unused, so
  // the client sees a gap instead of nothing.
  bool logOn(const std::shared_ptr<SessionWriter>& writer, bool restart,
             const SequencedBuild& build)
  {
    return withStream(writer, [&](AccountStream& s)
                      {
                        const int64_t now = wallClockNs();
                        const uint64_t seq = restart ? 1 : s.lastSeq + 1;
                        s.lastSeq = seq;
                        if (restart)
                        {
                          std::erase_if(s.log, [](const Logged& l)
                                        { return l.sent; });
                          if (s.lostUnsent)
                          {
                            ++s.lastSeq;
                          }
                          for (Logged& l : s.log)
                          {
                            l.seq = ++s.lastSeq;
                            l.tsNs = now;
                          }
                        }
                        Frames frames;
                        frames.push_back(build(seq, now));
                        if (sendHeld(s, std::move(frames), seq))
                        {
                          s.lostUnsent = false;
                        }
                        return true; });
  }

  // The logged events a resend covers -> the frames that answer it. `to` is the
  // last number asked for; numbers up to it that are not among the events were
  // trimmed or never logged, and a FIX resend covers them with
  // SequenceReset-GapFill.
  using ReplayBuild = std::function<Frames(const std::vector<Logged>& events, uint64_t to)>;

  // Resend fromSeq..toSeq (0 = everything so far). `build` runs outside the
  // stream lock: encoding a whole log takes milliseconds and the thread that
  // publishes reports would wait for it. Events that fire meanwhile are held
  // and go out in one piece with the resend, behind it. False when there is
  // nothing in the range, or the connection has been given up: its requests
  // that had already arrived are still read, and must not cost a resend each.
  bool replay(const std::shared_ptr<SessionWriter>& writer, uint64_t fromSeq, uint64_t toSeq,
              const ReplayBuild& build)
  {
    std::vector<Logged> events;
    uint64_t last = 0;
    if (!withStream(writer, [&](AccountStream& s)
                    {
                      if (!live(s))
                      {
                        return false;
                      }
                      last = s.lastSeq;
                      toSeq = toSeq == 0 ? last : std::min(toSeq, last);
                      if (fromSeq > toSeq)
                      {
                        return false;
                      }
                      events = slice(s, fromSeq, toSeq);
                      s.held = true;
                      return true; }))
    {
      return false;
    }
    countResend();
    Frames frames = build(events, toSeq);
    return withStream(writer, [&](AccountStream& s)
                      {
                        if (!sendHeld(s, std::move(frames), last))
                        {
                          return false;
                        }
                        markSent(s, fromSeq, toSeq);
                        return true; });
  }

  // Whether the account has a connection that can still be written to. Ask
  // before building a long reply.
  bool live(uint64_t account)
  {
    auto stream = streamOf(account);
    if (!stream)
    {
      return false;
    }
    std::lock_guard<std::mutex> lk(stream->m);
    return live(*stream);
  }

  // Last assigned outbound seq for the account (0 if none).
  uint64_t lastSeq(uint64_t account)
  {
    auto stream = streamOf(account);
    if (!stream)
    {
      return 0;
    }
    std::lock_guard<std::mutex> lk(stream->m);
    return stream->lastSeq;
  }

  // Queue a pre-framed session-layer message (SnapshotRequired) to the
  // account's live writer. Not sequenced, not logged.
  bool enqueueRaw(uint64_t account, std::vector<uint8_t> frame)
  {
    auto stream = streamOf(account);
    if (!stream)
    {
      return false;
    }
    std::lock_guard<std::mutex> lk(stream->m);
    return stream->writer && stream->writer->enqueue(std::move(frame));
  }

  // The same for the frames of one long reply (a snapshot), which counts
  // against replayCapacity like a resend.
  bool enqueueReplay(uint64_t account, Frames frames)
  {
    auto stream = streamOf(account);
    if (!stream)
    {
      return false;
    }
    std::lock_guard<std::mutex> lk(stream->m);
    return stream->writer && stream->writer->enqueueReplay(std::move(frames));
  }

  // Connections attached and not yet detached, displaced ones included.
  size_t connections()
  {
    std::lock_guard<std::mutex> lk(m_);
    return bound_.size();
  }

  // The numbers of every stream, present and future, begin above `base`. For a
  // run that cannot continue the numbers of the previous one: a client that
  // asks to go on from an old number is then told so (TooOld), where numbers
  // that began at 1 again would sooner or later reach the old one and pass off
  // an unrelated event as the next. A FIX session is not affected, its numbers
  // begin at 1 with the Logon.
  //
  // Events numbered since the start move along. A stream with a connection
  // keeps its numbers.
  void startAfter(uint64_t base)
  {
    std::lock_guard<std::mutex> lk(m_);
    base_ = base;
    // order: every stream is moved on its own, none looks at another
    for (const auto& entry : streams_)
    {
      std::lock_guard<std::mutex> slk(entry.second->m);
      moveStart(*entry.second, base);
    }
  }

  // ---- outbound-seq persistence (FIX session sidecar) ----
  // The outbound side of a FIX session (per-account lastSeq) survives a clean
  // stop of the venue in the session sidecar (see FixSessionSidecar in
  // fix_session.h). Only the COUNTER is persisted -- the resend log is not:
  // a post-restart resend that reaches into the pre-restart range is answered
  // with SequenceReset-GapFill (the honest signal for history the venue no
  // longer holds; full state reconciliation is the snapshot path).
  // Blob: [u32 count]{u64 account, u64 lastSeq}..., in account order.
  //
  // Sorted for the same reason FixSessionHost::serialize is, and into the same
  // file: streams_ is an unordered_map, so an unsorted write would make the
  // sidecar bytes -- and the CRC32 over the whole payload -- depend on the
  // standard library rather than on the sequence state being persisted.
  void serializeSeqs(std::vector<uint8_t>& out)
  {
    std::vector<std::pair<uint64_t, uint64_t>> entries;
    {
      std::lock_guard<std::mutex> lk(m_);
      // order: sorted below, before a byte is written
      for (const auto& [account, stream] : streams_)
      {
        std::lock_guard<std::mutex> slk(stream->m);
        if (stream->lastSeq > 0)
        {
          entries.emplace_back(account, stream->lastSeq);
        }
      }
    }
    std::sort(entries.begin(), entries.end());
    const uint32_t count = static_cast<uint32_t>(entries.size());
    appendBytes(out, &count, sizeof count);
    for (const auto& [account, lastSeq] : entries)
    {
      appendBytes(out, &account, sizeof account);
      appendBytes(out, &lastSeq, sizeof lastSeq);
    }
  }

  // Restore per-account outbound seq counters (called before any session
  // attaches; events numbered since the start move behind the restored number).
  // Returns bytes consumed, or 0 on a malformed blob (nothing partially applied
  // before the error is detected).
  size_t restoreSeqs(const uint8_t* p, size_t n)
  {
    uint32_t count = 0;
    if (n < sizeof count)
    {
      return 0;
    }
    std::memcpy(&count, p, sizeof count);
    const size_t need = sizeof count + static_cast<size_t>(count) * 16;
    if (n < need)
    {
      return 0;
    }
    const uint8_t* b = p + sizeof count;
    for (uint32_t i = 0; i < count; ++i, b += 16)
    {
      uint64_t account = 0;
      uint64_t lastSeq = 0;
      std::memcpy(&account, b, sizeof account);
      std::memcpy(&lastSeq, b + 8, sizeof lastSeq);
      std::lock_guard<std::mutex> lk(m_);
      AccountStream& s = *ownStream(account);
      std::lock_guard<std::mutex> slk(s.m);
      moveStart(s, lastSeq);
    }
    return need;
  }

  // What the counters do not say, for the same file: where the numbers of
  // streams without an entry begin (startAfter), and whose events no client has
  // been sent -- the log is not kept, so the next run owes them a gap.
  // Blob: [u64 base][u32 count]{u64 account}..., in account order.
  void serializeStarts(std::vector<uint8_t>& out)
  {
    std::vector<uint64_t> unsent;
    uint64_t base = 0;
    {
      std::lock_guard<std::mutex> lk(m_);
      base = base_;
      // order: sorted below, before a byte is written
      for (const auto& [account, stream] : streams_)
      {
        std::lock_guard<std::mutex> slk(stream->m);
        if (stream->lostUnsent || std::ranges::any_of(stream->log, [](const Logged& l)
                                                      { return !l.sent; }))
        {
          unsent.push_back(account);
        }
      }
    }
    std::sort(unsent.begin(), unsent.end());
    const uint32_t count = static_cast<uint32_t>(unsent.size());
    appendBytes(out, &base, sizeof base);
    appendBytes(out, &count, sizeof count);
    appendBytes(out, unsent.data(), unsent.size() * sizeof(uint64_t));
  }

  // Before restoreSeqs(): this one moves every stream. Returns as it does.
  size_t restoreStarts(const uint8_t* p, size_t n)
  {
    uint64_t base = 0;
    uint32_t count = 0;
    constexpr size_t kHead = sizeof base + sizeof count;
    if (n < kHead)
    {
      return 0;
    }
    std::memcpy(&base, p, sizeof base);
    std::memcpy(&count, p + sizeof base, sizeof count);
    const size_t need = kHead + static_cast<size_t>(count) * sizeof(uint64_t);
    if (n < need)
    {
      return 0;
    }
    startAfter(base);
    for (uint32_t i = 0; i < count; ++i)
    {
      uint64_t account = 0;
      std::memcpy(&account, p + kHead + i * sizeof account, sizeof account);
      std::lock_guard<std::mutex> lk(m_);
      AccountStream& s = *ownStream(account);
      std::lock_guard<std::mutex> slk(s.m);
      s.lostUnsent = true;
    }
    return need;
  }

  static void appendBytes(std::vector<uint8_t>& out, const void* p, size_t n)
  {
    const auto* b = static_cast<const uint8_t*>(p);
    out.insert(out.end(), b, b + n);
  }

 private:
  struct AccountStream
  {
    std::mutex m;
    uint64_t start{0};  // the number this run began after
    uint64_t lastSeq{0};
    std::deque<Logged> log;                 // seq-ascending, events (not frames): re-encoded on resend
    Encoder encoder;                        // sticky across disconnects: offline events keep being logged
    RejectEncoder rejectEncoder;            // optional: only a protocol with a text field wants one
    std::shared_ptr<SessionWriter> writer;  // null while the account is offline
    bool held{false};                       // number and keep events, send none
    bool lostUnsent{false};                 // an event left the log before any client was sent it
  };

  struct Binding
  {
    std::shared_ptr<AccountStream> stream;
    uint64_t identity;
    std::vector<uint64_t> extras;  // the other accounts the connection speaks for
  };

  // Lock order: m_, then the mutex of a stream. Never two streams at once.

  std::shared_ptr<AccountStream> streamOf(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m_);
    if (auto a = alias_.find(account); a != alias_.end())
    {
      account = a->second;  // an account another session speaks for
    }
    const auto it = streams_.find(account);
    return it != streams_.end() ? it->second : nullptr;
  }

  // The stream of `account` itself, not of a session that speaks for it.
  // m_ held.
  const std::shared_ptr<AccountStream>& ownStream(uint64_t account)
  {
    auto& s = streams_[account];
    if (!s)
    {
      s = std::make_shared<AccountStream>();
      s->start = base_;
      s->lastSeq = base_;
    }
    return s;
  }

  // Whether `account` has a connection of its own. m_ held.
  bool connected(uint64_t account)
  {
    const auto it = streams_.find(account);
    if (it == streams_.end())
    {
      return false;
    }
    std::lock_guard<std::mutex> lk(it->second->m);
    return it->second->writer != nullptr;
  }

  // m_ held.
  void restoreAlias(uint64_t account)
  {
    if (const auto d = declared_.find(account); d != declared_.end())
    {
      alias_[account] = d->second;
    }
  }

  // Before a connection for `accounts` takes the stream of `identity`: no other
  // account may be read from it. False when one is, because a connection speaks
  // for it now or because it is announced. m_ held.
  bool leaveOnly(uint64_t identity, const std::vector<uint64_t>& accounts)
  {
    const auto foreign = [&](const auto& entry)
    {
      return entry.second == identity &&
             std::find(accounts.begin(), accounts.end(), entry.first) == accounts.end();
    };
    // order: whether there is one at all, not which
    if (std::any_of(declared_.begin(), declared_.end(), foreign) ||
        (connected(identity) && std::any_of(alias_.begin(), alias_.end(), foreign)))
    {
      return false;
    }
    // order: each entry is judged on its own
    std::erase_if(alias_, foreign);
    return true;
  }

  // s.m held.
  static bool live(const AccountStream& s) { return s.writer && !s.writer->dead(); }

  // Takes the connection off the stream. s.m held.
  static std::shared_ptr<SessionWriter> release(AccountStream& s)
  {
    s.held = false;
    return std::move(s.writer);
  }

  // Runs `f` on the stream `writer` is attached to, under its lock. False when
  // another connection has taken the stream over.
  template <class F>
  bool withStream(const std::shared_ptr<SessionWriter>& writer, F&& f)
  {
    std::shared_ptr<AccountStream> stream;
    {
      std::lock_guard<std::mutex> lk(m_);
      const auto it = bound_.find(writer.get());
      if (it == bound_.end())
      {
        return false;
      }
      stream = it->second.stream;
    }
    std::lock_guard<std::mutex> lk(stream->m);
    return stream->writer == writer && f(*stream);
  }

  // Ends a hold: `frames`, then the events above `after` that have not been
  // sent, in one piece. s.m held.
  static bool sendHeld(AccountStream& s, Frames frames, uint64_t after)
  {
    for (const Logged& l : s.log)
    {
      std::vector<uint8_t> frame;
      if (l.seq > after && !l.sent && encodeInto(s, l.event, l.text, l.seq, l.tsNs, frame))
      {
        frames.push_back(std::move(frame));
      }
    }
    s.held = false;
    if (!s.writer->enqueueReplay(std::move(frames)))
    {
      return false;
    }
    markSent(s, after + 1, s.lastSeq);
    return true;
  }

  // s.m held.
  static void markSent(AccountStream& s, uint64_t from, uint64_t to)
  {
    for (Logged& l : s.log)
    {
      l.sent = l.sent || (l.seq >= from && l.seq <= to);
    }
  }

  static std::vector<Logged> slice(const AccountStream& s, uint64_t from, uint64_t to)
  {
    std::vector<Logged> out;
    for (const Logged& l : s.log)
    {
      if (l.seq >= from && l.seq <= to)
      {
        out.push_back(l);
      }
    }
    return out;
  }

  // s.m held.
  static void moveStart(AccountStream& s, uint64_t start)
  {
    if (s.writer)
    {
      return;
    }
    const uint64_t by = start - s.start;  // may wrap, and back
    s.start = start;
    s.lastSeq += by;
    for (Logged& l : s.log)
    {
      l.seq += by;
    }
  }

  // Before the first frame of the resend is queued: the writer thread delivers
  // as it goes, and a requester can have read the whole replay before a count
  // taken afterwards was visible.
  void countResend()
  {
    if (counters_ != nullptr)
    {
      counters_->resendServed.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // One place that decides which encoder an event goes through, so live
  // delivery and a resend of the same event can never disagree.
  static bool encodeInto(AccountStream& stream, const OutboundEvent& e, std::string_view text,
                         uint64_t seq, int64_t tsNs, std::vector<uint8_t>& frame)
  {
    if (!text.empty() && stream.rejectEncoder)
    {
      return stream.rejectEncoder(e, text, seq, tsNs, frame);
    }
    return stream.encoder && stream.encoder(e, seq, tsNs, frame);
  }

  void deliver(AccountStream& s, const OutboundEvent& e, std::string_view text = {})
  {
    std::lock_guard<std::mutex> lk(s.m);
    if (!s.encoder)
    {
      return;  // never announced nor attached: no protocol to serialize with
    }
    std::vector<uint8_t> frame;
    const uint64_t seq = s.lastSeq + 1;
    const int64_t tsNs = wallClockNs();
    if (!encodeInto(s, e, text, seq, tsNs, frame))
    {
      return;  // no wire form for this event on this protocol
    }
    s.lastSeq = seq;
    const bool sent = s.writer && !s.held && s.writer->enqueue(std::move(frame));
    s.log.push_back(Logged{seq, tsNs, e, std::string(text), sent});
    while (s.log.size() > cfg_.resendLogCapacity)
    {
      s.lostUnsent = s.lostUnsent || !s.log.front().sent;
      s.log.pop_front();
    }
  }

  DeliveryConfig cfg_;
  GatewayCounters* counters_;
  std::mutex m_;
  std::unordered_map<uint64_t, std::shared_ptr<AccountStream>> streams_;
  // account -> the identity whose stream carries it, for the extra accounts of
  // a session that speaks for many. Empty for every single-account session.
  std::unordered_map<uint64_t, uint64_t> alias_;
  // The same as announced by expect(): what alias_ goes back to when a
  // connection that had it otherwise is gone.
  std::unordered_map<uint64_t, uint64_t> declared_;
  std::unordered_map<const SessionWriter*, Binding> bound_;
  uint64_t base_{0};  // see startAfter
};

}  // namespace lrvx::venue
