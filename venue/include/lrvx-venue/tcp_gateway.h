/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/cancel_on_disconnect.h"
#include "lrvx-venue/connection_end.h"
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/metrics.h"
#include "lrvx-venue/session.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/socket_acceptor.h"
#include "lrvx/net/socket.h"
#include "lrvx/util/transport.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::venue
{

// Apply a receive timeout so a blocking read wakes up: liveness (idle peers)
// and shutdown (SocketAcceptor::stop's shutdown sweep) both depend on the
// read loop not being parked in the kernel forever.
inline void setRecvTimeoutMs(net::Handle fd, int64_t ms) noexcept
{
  if (ms <= 0)
  {
    return;
  }
  net::setReceiveTimeout(fd, static_cast<int>(ms));
}

// Whether the last read came back empty-handed because the timeout above
// elapsed, as opposed to the connection being broken. The two platforms keep
// that answer in different places -- errno on POSIX, a Winsock-only slot on
// Windows -- and reading the wrong one turns every idle tick into a dropped
// session.
inline bool wasRecvTimeout() noexcept { return net::wouldBlock(net::lastError()); }

// The same for writes: how long a peer may take nothing before a blocking write
// to it is given up on.
inline void setSendTimeoutMs(net::Handle fd, int64_t ms) noexcept
{
  if (ms <= 0)
  {
    return;
  }
  net::setSendTimeout(fd, static_cast<int>(ms));
}

// Passes on the result of a write, counting the one that ran into the timeout
// above. A connection it happens to is over: part of a frame may have left.
inline bool noteWrite(bool written, GatewayCounters* counters) noexcept
{
  if (!written && net::wouldBlock(net::lastError()) && counters != nullptr)
  {
    counters->slowConsumerDisconnects.fetch_add(1, std::memory_order_relaxed);
  }
  return written;
}

class TcpGateway
{
 public:
  using Responder = std::function<void(const uint8_t*, size_t)>;
  using Handler = DisconnectCanceller::Handler;  // (cmd, responder, recvMonoNs)

  // `account` is the account this endpoint serves. Every connection binds its
  // session to it, so a client cannot act as another account by writing a
  // different id into the payload -- one that does is refused, not silently
  // re-aimed. Run one gateway per tenant, use setAccounts for an endpoint
  // that serves several, or extend with a logon handshake for multi-tenant.
  // account == 0 is the single-tenant-trusted mode: it trusts the
  // client-supplied accountId and must only face a trusted local producer.
  explicit TcpGateway(GatewaySession::Decoder decoder, uint64_t account = 0)
      : decoder_(std::move(decoder)), account_(account), accounts_{account} {}

  // The accounts this endpoint serves, identity first. The ordinary shape of a
  // client bridge: one connection carrying the flow of many customers, each
  // with its own account at the venue. A command naming an account outside the
  // set is refused (`Unauthenticated`); reports for any account in it reach
  // this connection, and an event naming two of them arrives once.
  // Call it once: the delivery registry only adds the accounts it is told of,
  // so it goes on keeping reports for those a second call leaves out.
  void setAccounts(std::vector<uint64_t> accounts)
  {
    accounts_ = std::move(accounts);
    if (accounts_.empty())
    {
      accounts_.push_back(0);
    }
    account_ = accounts_.front();
    announce();
  }

  // Gateway-wide default for NEW sessions; each session carries its own flag,
  // which its client can change (setSessionConfigVerb, FIX Logon tag 20003).
  void setCancelOnDisconnect(bool on) noexcept { cancelOnDisconnect_.store(on); }

  // Client rate limit for NEW sessions. A setting, not one venue's published
  // profile: `SessionRateLimit::off()` turns the limiter off outright, which
  // is the right answer for a bridge whose ordinary traffic is bursty and for
  // a venue that budgets admission somewhere else. The default is the profile
  // this used to hardwire, so an existing deployment is unchanged.
  void setRateLimit(SessionRateLimit limit) { rateLimit_ = limit; }

  // Encoder for a refusal that travels with text (see
  // SessionRegistry::RejectEncoder). Without one a rate-limit refusal still
  // reaches the client, just without the wait it has to observe.
  void setRejectEncoder(SessionRegistry::RejectEncoder enc)
  {
    rejectEncoder_ = std::move(enc);
    announce();
  }

  // Delivery mode: register every connection in `registry` (keyed by the bound
  // account) and deliver exec reports through per-session bounded queues --
  // asynchronous events (maker fills, stop triggers, expiries, liquidations,
  // FillHeld) reach the session that owns them, and the matching thread never
  // blocks on a client socket. `encoder` serializes an event with its
  // per-session seq. Without a registry the gateway stays in the embedded
  // per-frame-responder mode (no async delivery, rejects silent).
  //
  // Call this and setAccounts before the shard starts: what happens to an
  // account from then until its client connects is kept for the client.
  void setDelivery(SessionRegistry* registry, SessionRegistry::Encoder encoder)
  {
    registry_ = registry;
    encoder_ = std::move(encoder);
    announce();
  }

  // Session-layer verbs (SBE resend/snapshot; see session_verbs.h). Only
  // consulted in delivery mode.
  void setSessionVerbs(SessionVerbHandler verbs) { verbs_ = std::move(verbs); }

  // Wire negotiation of per-session config (SBE SetSessionConfig -> COD; see
  // session_verbs.h makeSbeSessionConfigVerb). Fire-and-forget: the update is
  // applied to the live session, no reply frame.
  void setSessionConfigVerb(SessionConfigHandler h) { sessionCfg_ = std::move(h); }

  // FIX session layer (fix_session.h): every connection gets a FixConnection
  // that gates inbound frames (Logon, Heartbeat/TestRequest, resend both
  // ways) in front of the decoder and runs its timers on the idle tick.
  // Requires delivery mode (outbound goes through the SessionWriter queue and
  // the registry seq space); the encoder passed to setDelivery must produce
  // session-framed FIX. Frames are FIX tag=value messages carried in the
  // gateway's length-prefixed transport framing, one message per frame.
  void setFixSession(FixSessionHost* host) noexcept { fixHost_ = host; }

  void setCounters(GatewayCounters* counters) noexcept { counters_ = counters; }

  // Liveness: a session with no inbound bytes for this long is disconnected
  // (COD then fires normally), and so is one that takes none of the bytes sent
  // to it for as long. 0 disables both.
  void setIdleTimeout(std::chrono::milliseconds t) noexcept { idleTimeoutMs_.store(t.count()); }

  int start(uint16_t port, Handler handler)
  {
    handler_ = std::move(handler);
    // Contain any exception to this one connection -- connLoop is a thread body,
    // so an escape would reach std::terminate and take down the whole venue.
    // The acceptor owns the fd (closes it after the handler returns).
    return acceptor_.start(port, [this](net::Handle fd)
                           {
                             try { connLoop(fd); }
                             catch (...) {} });
  }
  void stop() { acceptor_.stop(); }
  int port() const noexcept { return acceptor_.port(); }

 private:
  // Before the first connection the registry has to know whose events to keep
  // and how they are written (SessionRegistry::expect).
  void announce()
  {
    if (registry_ != nullptr && encoder_)
    {
      registry_->expect(accounts_, encoder_, rejectEncoder_);
    }
  }

  void connLoop(net::Handle fd)
  {
    GatewaySession session(accounts_, decoder_, rateLimit_.policy());
    session.setName("tcp/" + std::to_string(account_));
    session.authenticate(true);  // transport-level auth out of scope here
    session.setCancelOnDisconnect(cancelOnDisconnect_.load());
    ConnectionEnd end(session, handler_, [fd]
                      { net::shutdownBoth(fd); });  // acceptor owns the close

    const int64_t idleMs = idleTimeoutMs_.load();
    setSendTimeoutMs(fd, idleMs);
    std::shared_ptr<SessionWriter> writer;
    if (registry_ != nullptr)
    {
      writer = registry_->attach(
          session.accounts(), encoder_,
          [this, fd](const uint8_t* p, size_t n)
          { return noteWrite(net::writeFrame(fd, p, n), counters_); },
          [fd]
          { net::shutdownBoth(fd); },
          rejectEncoder_, fixHost_ != nullptr);
      if (writer == nullptr)
      {
        return;  // another session speaks for this account
      }
      end.attached(*registry_, writer);
    }
    // In delivery mode the responder feeds the same per-session queue as the
    // routed events, so a slow consumer can never stall the caller.
    const Responder responder =
        (writer != nullptr)
            ? Responder([w = writer.get()](const uint8_t* p, size_t n)
                        { w->enqueue(std::vector<uint8_t>(p, p + n)); })
            : Responder([this, fd](const uint8_t* p, size_t n)
                        {
                          if (!noteWrite(net::writeFrame(fd, p, n), counters_))
                          {
                            net::shutdownBoth(fd);
                          } });

    // FIX mode: the connection carries a FixConnection whose timers run on
    // the same SO_RCVTIMEO tick, just at heartbeat granularity instead of the
    // idle window (FIX liveness -- TestRequest death -- replaces the plain
    // idle disconnect).
    const bool fixMode = fixHost_ != nullptr && writer != nullptr;
    std::unique_ptr<FixConnection> fix;
    if (fixMode)
    {
      fix = std::make_unique<FixConnection>(*fixHost_, *registry_, session.account(), writer,
                                            wallClockNs());
      // Logon tag 20003 (CancelOnDisconnect=Y/N) lands on this session.
      fix->setCodListener([&session](bool on)
                          { session.setCancelOnDisconnect(on); });
    }
    const int64_t tickMs = fixMode ? std::min<int64_t>(idleMs > 0 ? idleMs : 250, 250) : idleMs;
    setRecvTimeoutMs(fd, tickMs);

    // Reading through a FrameReader rather than net::readFrame: the timeout
    // below fires in the middle of a frame whenever the peer's message spans
    // two packets, and the bytes already read have to survive that wake-up or
    // the stream silently shifts under the decoder.
    net::FrameReader reader;
    std::vector<uint8_t> frame;
    while (acceptor_.running())
    {
      const net::FrameReader::Status status = reader.read(fd, frame);
      if (status != net::FrameReader::Status::Frame)
      {
        if (status == net::FrameReader::Status::Incomplete)
        {
          if (fixMode)
          {
            if (fix->onTick(wallClockNs()))
            {
              continue;  // timers serviced (heartbeat / test request), still live
            }
            // TestRequest went unanswered (or no Logon arrived): dead peer.
            if (counters_ != nullptr)
            {
              counters_->idleDisconnects.fetch_add(1, std::memory_order_relaxed);
            }
          }
          else
          {
            if (reader.bytesRead() != 0)
            {
              continue;  // mid-frame: the peer is sending, just not fast enough
            }
            if (idleMs > 0 && counters_ != nullptr)
            {
              // No inbound bytes for the whole idle window: half-open or wedged
              // peer. Close the session; COD sweeps its orders on the way out.
              counters_->idleDisconnects.fetch_add(1, std::memory_order_relaxed);
            }
          }
        }
        break;
      }
      if (fixMode)
      {
        const auto verdict =
            fix->onFrame(std::string(frame.begin(), frame.end()), wallClockNs());
        if (verdict == FixConnection::Verdict::Disconnect)
        {
          break;  // Logout exchanged / fatal session error
        }
        if (verdict == FixConnection::Verdict::Handled)
        {
          continue;  // session-layer message, fully consumed
        }
        // Verdict::App: an in-sequence application message -- fall through to
        // the decoder / admission path.
      }
      if (sessionCfg_)
      {
        if (const auto u = sessionCfg_(frame.data(), frame.size()))
        {
          // Session-config verb: applied in place, fire-and-forget (the
          // effect -- a disconnect sweeping or keeping orders -- is the ack).
          session.setCancelOnDisconnect(u->cancelOnDisconnect);
          end.configured();
          continue;
        }
      }
      if (writer != nullptr && verbs_ &&
          verbs_(frame.data(), frame.size(), session.account(), *registry_))
      {
        continue;  // session-layer verb (resend / snapshot), fully handled
      }
      SessionReject rej{};
      RejectEcho echo{};
      std::string rejectText;
      // Real monotonic nanoseconds: the rate-limit windows are wall-clock. A
      // per-connection frame counter (the old ++clock_) never advanced time, so
      // the Nth command was limited regardless of elapsed time and the ban was
      // permanent.
      const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
      auto cmd = session.handle(frame.data(), frame.size(), nowNs, rej, &echo, &rejectText);
      if (cmd)
      {
        end.placing(*cmd);
        handler_(*cmd, responder, nowNs);
      }
      else if (rej != SessionReject::None && registry_ != nullptr)
      {
        // A rejected frame answers with a sequenced exec-report reject instead
        // of the old silence, and it NAMES the frame it refused whatever the
        // reason: `echo` carries the id/symbol/clientOrderId the client chose
        // when the frame decoded, and the ClOrdID read out of the raw bytes
        // when it did not. A refusal the client cannot match to an order is
        // one it waits out and resends, and the resend comes back as a
        // duplicate ClOrdID.
        registry_->send(session.account(), refusalOf(echo, rej, session.account()), rejectText);
      }
    }
  }

  GatewaySession::Decoder decoder_;
  uint64_t account_{0};
  std::vector<uint64_t> accounts_{0};
  SessionRateLimit rateLimit_{};
  SessionRegistry::RejectEncoder rejectEncoder_;
  Handler handler_;
  SocketAcceptor acceptor_;
  std::atomic<bool> cancelOnDisconnect_{false};
  SessionRegistry* registry_{nullptr};
  SessionRegistry::Encoder encoder_;
  SessionVerbHandler verbs_;
  SessionConfigHandler sessionCfg_;
  FixSessionHost* fixHost_{nullptr};
  GatewayCounters* counters_{nullptr};
  std::atomic<int64_t> idleTimeoutMs_{30'000};
};

}  // namespace lrvx::venue
