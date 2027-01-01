/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * FIX 4.4 session layer with recovery, on top of the FixCodec framing and the
 * SessionRegistry event log:
 *
 *  - Logon (35=A): HeartBtInt (108) adoption, ResetSeqNumFlag (141=Y) resets
 *    both sequence directions to 1 (the registry stream is cleared). Without
 *    141, the client's 34 is checked against the expected inbound seq: above
 *    -> our ResendRequest (35=2) after the Logon reply; below -> Logout with
 *    text and disconnect.
 *  - Liveness: outbound Heartbeat every HeartBtInt on the gateway's idle
 *    tick; no inbound traffic for 1.2 * HeartBtInt -> TestRequest (35=1); no
 *    answer for another 1.2 intervals -> disconnect (COD sweeps normally).
 *  - Their ResendRequest (35=2): application messages replay from the
 *    registry event log with PossDupFlag (43=Y) and OrigSendingTime (122);
 *    admin seq ranges collapse into SequenceReset-GapFill (35=4, 123=Y). A
 *    range older than the retained log is gap-filled up to the first
 *    available seq -- the client sees the trimmed part as an explicit hole;
 *    full state reconciliation is the SBE snapshot path. Served resends bump
 *    GatewayCounters::resendServed (same counter as the SBE path).
 *  - Our inbound gap: NO reorder buffer -- we send 35=2 and DROP every
 *    message above the hole (repeating the request at most once per
 *    HeartBtInt); the counterparty replays with PossDup, and a PossDup whose
 *    34 was already seen is silently dropped. Buffering out-of-order
 *    application traffic would let a gapped session run orders out of
 *    admission order; dropping is valid because the peer must resend anyway.
 *    Their 35=2 is served even from above the hole.
 *  - Unknown MsgType: an in-sequence message whose 35 is outside the known
 *    set (admin 0/1/2/4/5/A, application D/F/G/i/Z) is answered with a
 *    session Reject (35=3: 45=RefSeqNum, 372=RefMsgType, 58=text) instead of
 *    being silently consumed. Application messages still flow through the
 *    normal decoder path -- a decode failure there answers with an
 *    exec-report reject, not 35=3.
 *  - MassQuote (35=i) / QuoteCancel (35=Z): a maker's whole ladder on
 *    one symbol, decoded to the SAME QuoteLadder command a non-FIX caller
 *    would build (see lrvx-venue/fix_codec.h and lrvx-venue/messages.h).
 *    Answered immediately with QuoteStatusReport (35=AI, 297 QuoteStatus)
 *    before the frame falls through to the ordinary admission/submit
 *    pipeline -- accepted (297=0) for anything this venue can turn into a
 *    ladder, rejected (297=5, 58=reason) for one it cannot (too many levels,
 *    levels not ordered bid-descending / ask-ascending, missing Account/
 *    QuoteID). An engine-side refusal of a ladder that got past that
 *    (QuoteNotPermitted) answers through the same report shape, from
 *    FixCodec::encode's own QuoteNotPermitted case, over the ordinary event
 *    path -- see docs/venue/fix-quoting.md.
 *  - Logon may carry the custom tag 20003 (CancelOnDisconnect=Y/N): wire
 *    negotiation of the session's cancel-on-disconnect (see
 *    docs/venue/perimeter.md, next to the 20001/20002 last-look tags). The
 *    gateway wires the negotiated value into the live session via
 *    setCodListener.
 *
 * State split: the outbound side (seq counter + event log) lives in
 * SessionRegistry::AccountStream; the inbound expectation lives in
 * FixSessionHost::AccountState. Both survive a disconnect.
 *
 * Across a CLEAN STOP of the venue the sequence counters survive in a file
 * beside the journal (FixSessionSidecar): a Logon without 141=Y that continues
 * the old numbers works. The event log is deliberately not kept: a resend that
 * reaches into the range before the stop is answered with
 * SequenceReset-GapFill -- the honest signal for history the venue no longer
 * holds; full state reconciliation is the snapshot path.
 *
 * After a CRASH there are no counters. Any that were written before it are
 * older than the journal, and a venue that trusted them would ask the client to
 * repeat messages the journal has already executed. So the first Logon has to
 * begin at 1, with 141=Y or with 34=1; one that continues the old numbers is
 * answered with a Logout naming the reason. Reports the client has not been
 * sent follow the Logon. See docs/venue/perimeter.md.
 *
 * Transport: FixConnection is transport-independent -- Tcp/Tls carry one FIX
 * message per length-prefixed frame (the framing is added by the writer's
 * WriteFn), Ws carries one FIX message per WebSocket Text frame (the framing
 * is added at enqueue time via setWireWrap, matching the gateway's
 * frame-at-encode model).
 *
 * The gateway attaches a FIX connection to the registry held: nothing goes out
 * before the answer to the Logon.
 */
#pragma once

#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_field_parse.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/symbol_scales.h"

#include "lrvx/util/crc32.h"

#include "lrvx/util/file_io.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace lrvx::venue
{

struct FixSessionConfig
{
  std::string senderCompId{"VENUE"};
  std::string targetCompId{"CLIENT"};
  uint32_t defaultHeartBtIntSec{30};       // until the Logon negotiates one
  int64_t logonTimeoutNs{10'000'000'000};  // no Logon within this -> disconnect
};

// Per-account FIX session state that OUTLIVES a connection (the inbound
// mirror of the outbound seq + log living in SessionRegistry::AccountStream):
// the expected inbound MsgSeqNum survives a disconnect so a reconnect without
// ResetSeqNumFlag resumes the same sequence space. Across a process restart
// it survives only through serialize()/restore() (FixSessionSidecar) -- see
// the file comment.
class FixSessionHost
{
 public:
  explicit FixSessionHost(SymbolScales scales, FixSessionConfig cfg = {})
      : scales_(std::move(scales)), cfg_(std::move(cfg))
  {
  }

  const FixSessionConfig& config() const noexcept { return cfg_; }
  const SymbolScales& scales() const noexcept { return scales_; }

  struct AccountState
  {
    std::mutex m;
    uint64_t expectedIn{1};
    bool established{false};  // a Logon completed since process start (or restored state)
    uint64_t logons{0};       // accepted so far; the connection of the last one owns the session
  };

  std::shared_ptr<AccountState> stateOf(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m_);
    auto it = states_.find(account);
    if (it != states_.end())
    {
      return it->second;
    }
    auto s = std::make_shared<AccountState>();
    states_.emplace(account, s);
    return s;
  }

  // ---- restart persistence (inbound side of the FIX sidecar) ----
  // Blob: [u32 count]{u64 account, u64 expectedIn}... -- one entry per
  // account that completed a Logon (only established sequence spaces are
  // worth carrying across a restart), in account order.
  //
  // Sorted, not merely collected. states_ is an unordered_map, so writing the
  // entries in traversal order makes the sidecar BYTES -- and the CRC32
  // FixSessionSidecar::write stamps over the whole payload -- a function of
  // the standard library the venue was built against rather than of the
  // session state alone. Two venues holding identical sequence spaces would
  // produce different files, so a byte-comparison against a reference
  // checkpoint, or a replica diffing its sidecar against the primary's, would
  // report a divergence that does not exist.
  void serialize(std::vector<uint8_t>& out)
  {
    std::vector<std::pair<uint64_t, uint64_t>> entries;
    {
      std::lock_guard<std::mutex> lk(m_);
      // order: sorted below, before a byte is written
      for (const auto& [account, state] : states_)
      {
        std::lock_guard<std::mutex> slk(state->m);
        if (state->established)
        {
          entries.emplace_back(account, state->expectedIn);
        }
      }
    }
    std::sort(entries.begin(), entries.end());
    const uint32_t count = static_cast<uint32_t>(entries.size());
    append(out, &count, sizeof count);
    for (const auto& [account, expectedIn] : entries)
    {
      append(out, &account, sizeof account);
      append(out, &expectedIn, sizeof expectedIn);
    }
  }

  // Restore per-account expected inbound seqs into a fresh host (before any
  // connection is accepted). Restored accounts are marked established, so a
  // Logon that continues the pre-restart sequence space (no 141=Y) passes the
  // 34 check against the restored expectedIn. Returns bytes consumed, 0 on a
  // malformed blob.
  size_t restore(const uint8_t* p, size_t n)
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
      uint64_t expectedIn = 0;
      std::memcpy(&account, b, sizeof account);
      std::memcpy(&expectedIn, b + 8, sizeof expectedIn);
      auto s = stateOf(account);
      std::lock_guard<std::mutex> lk(s->m);
      s->expectedIn = expectedIn;
      s->established = true;
    }
    return need;
  }

 private:
  static void append(std::vector<uint8_t>& out, const void* p, size_t n)
  {
    const auto* b = static_cast<const uint8_t*>(p);
    out.insert(out.end(), b, b + n);
  }

  const SymbolScales scales_;
  FixSessionConfig cfg_;
  std::mutex m_;
  std::unordered_map<uint64_t, std::shared_ptr<AccountState>> states_;
};

// Carries the session numbers (inbound expectedIn from FixSessionHost, outbound
// lastSeq from SessionRegistry) from a clean stop of the venue to the next
// start, in `<base>.fixsessions` beside the journal:
//
//   FixSessionSidecar sidecar(base, host, registry);  // outlives the shards
//   sidecar.follow(shard);                            // before start()
//   shard.start();                                    // read, deleted, applied
//   ...
//   gateway.stop(); shard.stop();                     // written; gateways first
//
// The file exists only while the venue is down after such a stop. A number is
// consumed with every message, so numbers written at any earlier moment, at a
// checkpoint for instance, are behind the journal, and a venue that starts from
// them asks for a message it has already executed. For the same reason the file
// names the last record of every journal it goes with, and is not used with any
// other. Without usable numbers a FIX session begins anew (see the file
// comment) and the other streams number above everything the previous run can
// have given (SessionRegistry::startAfter). Where they begin follows the clock,
// and `<base>.fixsessions.start` keeps it for the next start: a clock that was
// set back would give the same numbers again.
//
// Several shards behind one host and registry share one sidecar: the numbers
// are applied when the last of them has recovered and written when the last one
// has stopped.
class FixSessionSidecar
{
 public:
  static constexpr uint32_t kMagic = 0x32584946;       // "FIX2"
  static constexpr uint32_t kStartMagic = 0x31545253;  // "SRT1"
  // More reports than one account gets between two starts.
  static constexpr uint64_t kNumbersOfARun = 1'000'000'000;

  FixSessionSidecar(const std::string& journalBase, FixSessionHost& host, SessionRegistry& registry)
      : path_(pathFor(journalBase)), startPath_(path_ + ".start"), host_(host), registry_(registry)
  {
  }

  FixSessionSidecar(const FixSessionSidecar&) = delete;
  FixSessionSidecar& operator=(const FixSessionSidecar&) = delete;

  static std::string pathFor(const std::string& journalBase) { return journalBase + ".fixsessions"; }

  template <class Shard>
  void follow(Shard& shard)
  {
    {
      std::lock_guard<std::mutex> lk(m_);
      if (!recovered_.empty())
      {
        throw std::logic_error("FixSessionSidecar::follow: a shard it follows has already started");
      }
      ++shards_;
    }
    shard.onRecovered([this, &shard](int64_t lastTs)
                      { recovered({shard.symbol(), lastTs}, shard.historyDropped()); });
    shard.onStopped([this, &shard](int64_t lastTs)
                    { stopped({shard.symbol(), lastTs}); });
  }

  // Whether the numbers of the previous run are in force.
  bool restored() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return restored_;
  }

 private:
  // Where the journal of one shard ends: {symbol, last record ts}.
  using Mark = std::array<int64_t, 2>;

  void recovered(const Mark& mark, bool historyDropped)
  {
    std::lock_guard<std::mutex> lk(m_);
    if (recovered_.empty())
    {
      take();  // before anything is accepted: from here on the file is outdated
    }
    recovered_.push_back(mark);
    historyDropped_ = historyDropped_ || historyDropped;
    if (recovered_.size() < shards_)
    {
      return;
    }
    std::sort(recovered_.begin(), recovered_.end());
    if (unusable_.empty() && !file_.empty())
    {
      unusable_ = historyDropped_ ? "a damaged part of the journal was left out" : apply();
      restored_ = unusable_.empty();
    }
    file_.clear();
    if (restored_)
    {
      return;
    }
    int64_t newest = 0;
    for (const Mark& m : recovered_)
    {
      newest = std::max(newest, m[1]);
    }
    const std::optional<uint64_t> previous = readStart();
    const bool first = newest == 0 && unusable_.empty() && !historyDropped_ && !previous;
    const uint64_t start = first ? 0
                                 : std::max(static_cast<uint64_t>(std::max(wallClockNs(), newest)) / 1000,
                                            previous.value_or(0) + kNumbersOfARun);
    if (!writeStart(start))
    {
      std::fprintf(stderr,
                   "lrvx-venue: WARN %s cannot be written: if the clock is set back, a later run "
                   "may give the report numbers of this one again\n",
                   startPath_.c_str());
    }
    if (first)
    {
      return;
    }
    registry_.startAfter(start);
    std::fprintf(stderr,
                 "lrvx-venue: WARN session numbers start anew, %s: a FIX client has to log on "
                 "with ResetSeqNumFlag (141=Y)\n",
                 unusable_.empty() ? "the previous run did not stop cleanly"
                                   : (path_ + " is not used, " + unusable_).c_str());
  }

  void stopped(const Mark& mark)
  {
    std::lock_guard<std::mutex> lk(m_);
    // A connection that is still open consumes numbers after they are written,
    // and commands for the shard that is gone.
    connected_ = connected_ || registry_.connections() != 0;
    stopped_.push_back(mark);
    if (stopped_.size() < shards_)
    {
      return;
    }
    const char* why = connected_ ? "a client was still connected; stop the gateways first"
                      : write()  ? nullptr
                                 : "the file cannot be written";
    if (why != nullptr)
    {
      std::fprintf(stderr, "lrvx-venue: WARN session numbers are not kept in %s: %s\n",
                   path_.c_str(), why);
    }
  }

  void take()
  {
    std::error_code ec;
    if (!std::filesystem::exists(path_, ec) && !ec)
    {
      return;
    }
    file_ = read(path_);
    // Synced, or a power failure brings back numbers this run has moved past.
    if (!std::filesystem::remove(path_, ec) || !fileio::syncDirectory(directory()))
    {
      unusable_ = "it cannot be deleted";
    }
    else if (file_.empty())
    {
      unusable_ = "it cannot be read";
    }
  }

  // Empty when the numbers are in force, otherwise what is wrong with the file.
  // Body: [magic][u32 shards]{i64 symbol, i64 last record ts}..., the registry's
  // starts, the host's numbers, the registry's numbers, [crc32 of all before it].
  std::string apply()
  {
    uint32_t magic = 0;
    uint32_t shards = 0;
    size_t left = intactBody(file_);
    if (left < sizeof magic + sizeof shards)
    {
      return "it is damaged";
    }
    const uint8_t* p = file_.data();
    const auto skip = [&](size_t n)
    {
      p += n;
      left -= n;
      return n != 0;
    };
    std::memcpy(&magic, p, sizeof magic);
    if (magic != kMagic)
    {
      return "it is of another format";
    }
    skip(sizeof magic);
    std::memcpy(&shards, p, sizeof shards);
    skip(sizeof shards);
    const size_t marks = recovered_.size() * sizeof(Mark);
    if (shards != recovered_.size() || left < marks ||
        std::memcmp(p, recovered_.data(), marks) != 0)
    {
      return "the journal does not end where it did when the file was written";
    }
    skip(marks);
    if (!skip(registry_.restoreStarts(p, left)) || !skip(host_.restore(p, left)) ||
        !skip(registry_.restoreSeqs(p, left)))
    {
      return "it is damaged";
    }
    return {};
  }

  bool write()
  {
    std::vector<uint8_t> body;
    const uint32_t magic = kMagic;
    const uint32_t shards = static_cast<uint32_t>(stopped_.size());
    std::sort(stopped_.begin(), stopped_.end());
    SessionRegistry::appendBytes(body, &magic, sizeof magic);
    SessionRegistry::appendBytes(body, &shards, sizeof shards);
    SessionRegistry::appendBytes(body, stopped_.data(), stopped_.size() * sizeof(Mark));
    registry_.serializeStarts(body);
    host_.serialize(body);
    registry_.serializeSeqs(body);
    if (!save(path_, std::move(body)))
    {
      return false;
    }
    // A name lost here is a file that is not there: the next start does without.
    (void)fileio::syncDirectory(directory());
    return true;
  }

  // Where the numbers of the run before began, 0 when the file does not tell;
  // nothing when there is no file. Body: [magic][u64 start][crc32].
  std::optional<uint64_t> readStart() const
  {
    std::error_code ec;
    if (!std::filesystem::exists(startPath_, ec) && !ec)
    {
      return std::nullopt;
    }
    const std::vector<uint8_t> file = read(startPath_);
    uint32_t magic = 0;
    uint64_t start = 0;
    if (intactBody(file) != sizeof magic + sizeof start)
    {
      return 0;
    }
    std::memcpy(&magic, file.data(), sizeof magic);
    std::memcpy(&start, file.data() + sizeof magic, sizeof start);
    return magic == kStartMagic ? start : 0;
  }

  bool writeStart(uint64_t start) const
  {
    std::vector<uint8_t> body;
    const uint32_t magic = kStartMagic;
    SessionRegistry::appendBytes(body, &magic, sizeof magic);
    SessionRegistry::appendBytes(body, &start, sizeof start);
    return save(startPath_, std::move(body)) && fileio::syncDirectory(directory());
  }

  // Empty when it cannot be read.
  static std::vector<uint8_t> read(const std::string& path)
  {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    std::vector<uint8_t> file(ec ? 0 : static_cast<size_t>(size));
    std::ifstream in(path, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(file.data()), static_cast<std::streamsize>(file.size())))
    {
      file.clear();
    }
    return file;
  }

  // How much of a file save() wrote comes before its CRC32; 0 when it is damaged.
  static size_t intactBody(const std::vector<uint8_t>& file)
  {
    uint32_t crc = 0;
    if (file.size() < sizeof crc)
    {
      return 0;
    }
    const size_t body = file.size() - sizeof crc;
    std::memcpy(&crc, file.data() + body, sizeof crc);
    return lrvx::util::Crc32::compute(file.data(), body) == crc ? body : 0;
  }

  // `body` and its CRC32, whole or not at all. The caller syncs the directory.
  static bool save(const std::string& path, std::vector<uint8_t> body)
  {
    const uint32_t crc = lrvx::util::Crc32::compute(body.data(), body.size());
    SessionRegistry::appendBytes(body, &crc, sizeof crc);
    const std::string tmp = path + ".tmp";
    const fileio::Fd fd = fileio::openForWrite(tmp, fileio::OpenMode::Truncate);
    if (fd == fileio::kInvalidFd)
    {
      return false;
    }
    const bool written = fileio::writeAll(fd, body.data(), body.size()) && fileio::syncFd(fd);
    fileio::closeFd(fd);
    std::error_code ec;
    if (written)
    {
      std::filesystem::rename(tmp, path, ec);
    }
    if (!written || ec)
    {
      std::filesystem::remove(tmp, ec);
      return false;
    }
    return true;
  }

  std::string directory() const
  {
    const auto dir = std::filesystem::path(path_).parent_path();
    return dir.empty() ? std::string(".") : dir.string();
  }

  const std::string path_;
  const std::string startPath_;
  FixSessionHost& host_;
  SessionRegistry& registry_;
  mutable std::mutex m_;  // the shards of one venue may start on different threads
  size_t shards_{0};
  std::vector<Mark> recovered_;  // of each shard, at the start
  std::vector<Mark> stopped_;    // and at the stop
  std::vector<uint8_t> file_;
  std::string unusable_;  // why the file found at the start is not used
  bool historyDropped_{false};
  bool restored_{false};
  bool connected_{false};
};

// One live FIX connection. Owned by the gateway's connection loop: onFrame()
// gates every inbound message (session-layer traffic is consumed here;
// in-sequence application messages fall through to the normal decoder path),
// onTick() runs the heartbeat timers on the gateway's SO_RCVTIMEO idle tick.
// Outbound traffic goes through the SessionRegistry (seq allocation and
// enqueue are atomic on the account-stream mutex) and names this connection's
// own writer: once another connection has logged on for the account, this one
// can neither answer into its socket nor move the numbers of the session.
class FixConnection
{
 public:
  enum class Verdict : uint8_t
  {
    Handled,     // session-layer message, fully consumed
    App,         // in-sequence application message: decode + submit as usual
    Disconnect,  // session over (Logout exchanged / fatal): close the socket
  };

  // Transport framing applied to every outbound FIX message at enqueue time.
  // Default (unset) = the raw FIX bytes (Tcp/Tls: the writer's WriteFn adds
  // the length prefix). The WS gateway wraps each message in a WebSocket Text
  // frame here, because its registry carries fully-framed WS bytes.
  using WireWrap = std::function<std::vector<uint8_t>(const uint8_t*, size_t)>;
  // Wire-negotiated cancel-on-disconnect (Logon tag 20003): the gateway
  // applies the value to the live session.
  using CodListener = std::function<void(bool)>;

  // `writer` is what registry.attach(..., held = true) returned for `account`.
  FixConnection(FixSessionHost& host, SessionRegistry& registry, uint64_t account,
                std::shared_ptr<SessionWriter> writer, int64_t nowNs)
      : scales_(host.scales()),
        cfg_(host.config()),
        registry_(registry),
        account_(account),
        writer_(std::move(writer)),
        state_(host.stateOf(account)),
        lastInNs_(nowNs),
        lastOutNs_(nowNs)
  {
    hbNs_ = static_cast<int64_t>(cfg_.defaultHeartBtIntSec) * 1'000'000'000LL;
  }

  void setWireWrap(WireWrap wrap) { wrap_ = std::move(wrap); }
  void setCodListener(CodListener l) { codListener_ = std::move(l); }

  Verdict onFrame(const std::string& msg, int64_t nowNs)
  {
    lastInNs_ = nowNs;
    testReqPending_ = false;  // any inbound traffic proves liveness
    if (!FixCodec::checksumValid(msg))
    {
      return Verdict::Handled;  // corrupt frame: drop; the seq gap machinery recovers the hole
    }
    auto f = FixCodec::parseFields(msg);
    const std::string type = f.count(35) != 0 ? f[35] : std::string{};
    std::lock_guard<std::mutex> lk(state_->m);
    if (logon_ == 0)
    {
      if (type != "A")
      {
        return logout("Logon required", nowNs);
      }
      return onLogon(f, nowNs);
    }
    if (logon_ != state_->logons)
    {
      // Another connection has logged on since. What is still in the buffers of
      // this one is a gap over there, and the client is asked for it.
      return Verdict::Disconnect;
    }
    const uint64_t seq = u64(f, 34);
    const bool possDup = f.count(43) != 0 && f[43] == "Y";

    if (type == "4")
    {
      // SequenceReset repairs the inbound sequence itself: handled before the
      // seq gate.
      onSequenceReset(f, seq, nowNs);
      return Verdict::Handled;
    }
    if (seq == 0)
    {
      return logout("MsgSeqNum (34) missing", nowNs);
    }
    if (seq < state_->expectedIn)
    {
      if (possDup)
      {
        return Verdict::Handled;  // already-seen PossDup replay: silent drop
      }
      return logout("MsgSeqNum too low, expected " + std::to_string(state_->expectedIn), nowNs);
    }
    if (seq > state_->expectedIn)
    {
      // Inbound gap: no reorder buffer -- request a resend and drop everything
      // above the hole (the peer replays it with PossDup); the request repeats
      // at most once per HeartBtInt. TestRequest is still answered so liveness
      // survives an open gap, and a ResendRequest is still served: the peer that
      // lost a message too would otherwise wait for us while we wait for it.
      requestResend(nowNs);
      if (type == "1")
      {
        heartbeatReply(f, nowNs);
      }
      else if (type == "2")
      {
        serveResend(f, nowNs);
      }
      return Verdict::Handled;
    }
    ++state_->expectedIn;
    gapPending_ = false;

    if (type == "0")
    {
      return Verdict::Handled;  // Heartbeat: liveness already refreshed above
    }
    if (type == "1")
    {
      heartbeatReply(f, nowNs);  // TestRequest -> Heartbeat echoing 112
      return Verdict::Handled;
    }
    if (type == "2")
    {
      serveResend(f, nowNs);
      return Verdict::Handled;
    }
    if (type == "5")
    {
      logoutSent_ = true;
      sendAdmin("5", {}, nowNs);  // confirming Logout; the loop exit runs COD
      return Verdict::Disconnect;
    }
    if (type == "A")
    {
      return Verdict::Handled;  // duplicate Logon on a live session: ignore
    }
    if (type == "i" || type == "Z")
    {
      // MassQuote / QuoteCancel: handled here, at the session layer,
      // the same way Logon/Heartbeat/Reject already are -- not because the
      // resulting command skips admission or matching (it does not:
      // Verdict::App below still hands a syntactically valid frame to the
      // ordinary decode -> admission -> submit pipeline, so rate limiting,
      // account binding and cancel-on-disconnect tracking all still apply),
      // but because the immediate QuoteStatusReport this message family
      // answers with is not an engine event and has nowhere else to come
      // from. A frame this venue cannot turn into a ladder at all (missing
      // Account/QuoteID, more than kQuoteLadderLevels entries, levels not
      // ordered bid-descending / ask-ascending -- see FixCodec::decode) is
      // refused right here and never reaches the engine; an engine-side
      // refusal of a syntactically valid ladder (QuoteNotPermitted) answers
      // through the SAME report shape, from FixCodec::encode's own
      // QuoteNotPermitted case, over the ordinary event path.
      return onMassQuoteOrCancel(f, msg, nowNs);
    }
    if (type == "D" || type == "F" || type == "G")
    {
      return Verdict::App;
    }
    // Consumed in sequence and answered -- never a silent swallow, never a
    // session kill. WHICH answer depends on what is wrong with the message,
    // and the two are not interchangeable:
    //
    //   35=3 (session Reject) says the session layer could not process this.
    //     Counterparties count these against session health and some drop the
    //     connection on a run of them.
    //   35=j (BusinessMessageReject) says the session is fine and the
    //     application will not handle this message. That is the truth about a
    //     well-formed FIX message we simply do not implement, and it leaves
    //     the session healthy.
    //
    // Sending 35=3 for a message type the counterparty is entitled to send
    // reads as our fault, not as a declined capability.
    if (isApplicationMsgType(type))
    {
      sendAdmin("j",
                {{45, std::to_string(seq)},
                 {372, type},
                 {380, "3"},  // BusinessRejectReason = Unsupported Message Type
                 {58, "message type not supported by this venue"}},
                nowNs);
      return Verdict::Handled;
    }
    sendAdmin("3",
              {{45, std::to_string(seq)},
               {372, type.empty() ? std::string("?") : type},
               {373, "11"},  // SessionRejectReason = Invalid MsgType
               {58, "invalid MsgType"}},
              nowNs);
    return Verdict::Handled;
  }

  // Is this a FIX 4.4 APPLICATION message type -- something a counterparty may
  // legitimately send, that this venue does not implement? Those earn a
  // business-level reject. Anything else (garbage, a session type out of
  // place) is a session-level problem. The list lives in
  // lrvx/connector/fix/fix_wire.h, where the initiator reads it too: both ends
  // of a session have to draw the 35=3 / 35=j line in the same place.
  static bool isApplicationMsgType(const std::string& t)
  {
    return lrvx::fix::isApplicationMsgType(t);
  }

  // Timer pass on the gateway idle tick. False = liveness lost, disconnect.
  bool onTick(int64_t nowNs)
  {
    if (!loggedOn())
    {
      return nowNs - lastInNs_ < cfg_.logonTimeoutNs;
    }
    if (nowNs - lastOutNs_ >= hbNs_)
    {
      sendAdmin("0", {}, nowNs);
    }
    const int64_t grace = hbNs_ + hbNs_ / 5;  // 1.2 * HeartBtInt
    if (nowNs - lastInNs_ >= grace)
    {
      if (!testReqPending_)
      {
        testReqPending_ = true;
        testReqNs_ = nowNs;
        sendAdmin("1", {{112, std::to_string(nowNs)}}, nowNs);
      }
      else if (nowNs - testReqNs_ >= grace)
      {
        return false;  // TestRequest unanswered for another 1.2 intervals
      }
    }
    return true;
  }

  bool loggedOn() const noexcept { return logon_ != 0; }

 private:
  static uint64_t u64(std::unordered_map<int, std::string>& f, int tag)
  {
    return f.count(tag) != 0 ? std::strtoull(f[tag].c_str(), nullptr, 10) : 0;
  }

  // state_->m held by the caller.
  Verdict onLogon(std::unordered_map<int, std::string>& f, int64_t nowNs)
  {
    if (f.count(108) != 0)
    {
      const int64_t hb =
          std::min<int64_t>(std::strtoll(f[108].c_str(), nullptr, 10), INT32_MAX);
      if (hb > 0)
      {
        hbNs_ = hb * 1'000'000'000LL;
      }
    }
    const uint64_t seq = u64(f, 34);
    const bool reset = f.count(141) != 0 && f[141] == "Y";
    if (!reset)
    {
      if (seq == 0)
      {
        return logout("MsgSeqNum (34) missing", nowNs);
      }
      if (seq < state_->expectedIn)
      {
        return logout("MsgSeqNum too low on Logon, expected " + std::to_string(state_->expectedIn),
                      nowNs);
      }
      if (seq > state_->expectedIn && !state_->established)
      {
        // The numbers of the session are gone (venue restart after a crash):
        // the counterparty still runs the old ones and continuing would corrupt
        // both directions. Require an explicit reset.
        return logout("session state lost (venue restart): Logon must set ResetSeqNumFlag (141=Y)",
                      nowNs);
      }
    }
    // Both directions begin at 1: asked for (141=Y), or a session new to this
    // run, whatever its events have been numbered so far.
    const bool restart = reset || !state_->established;
    std::vector<std::pair<int, std::string>> reply{{108, std::to_string(hbNs_ / 1'000'000'000LL)}};
    if (reset)
    {
      reply.emplace_back(141, "Y");
    }
    lastOutNs_ = nowNs;
    // Before the answer: it is what tells the client the setting is in force.
    // Custom tag 20003 (CancelOnDisconnect=Y/N): per-session COD negotiation on
    // the wire, applied on any accepted Logon, before order flow exists.
    if (f.count(20003) != 0 && codListener_)
    {
      codListener_(f[20003] == "Y");
    }
    if (!registry_.logOn(writer_, restart, admin("A", reply)))
    {
      return Verdict::Disconnect;  // a newer connection has the account
    }
    state_->established = true;
    logon_ = ++state_->logons;
    if (restart)
    {
      state_->expectedIn = (seq == 0 ? 1 : seq) + 1;
      gapPending_ = false;
    }
    else if (seq == state_->expectedIn)
    {
      ++state_->expectedIn;
    }
    else
    {
      requestResend(nowNs);  // their gap: recover it right after the Logon reply
    }
    return Verdict::Handled;
  }

  // state_->m held by the caller.
  void onSequenceReset(std::unordered_map<int, std::string>& f, uint64_t seq, int64_t nowNs)
  {
    const uint64_t newSeq = u64(f, 36);
    if (f.count(123) != 0 && f[123] == "Y")
    {
      if (seq > state_->expectedIn)
      {
        requestResend(nowNs);  // the GapFill itself sits beyond a hole
        return;
      }
      if (newSeq > state_->expectedIn)
      {
        state_->expectedIn = newSeq;
        gapPending_ = false;
      }
      return;  // stale / duplicate GapFill: ignore
    }
    // Reset mode (no 123=Y): hard sequence override. Accept it, loudly -- it
    // abandons messages without the GapFill accounting.
    std::fprintf(stderr,
                 "[fix] WARN account %llu: SequenceReset-Reset to %llu (expected %llu)\n",
                 static_cast<unsigned long long>(account_),
                 static_cast<unsigned long long>(newSeq),
                 static_cast<unsigned long long>(state_->expectedIn));
    if (newSeq != 0)
    {
      state_->expectedIn = newSeq;
      gapPending_ = false;
    }
  }

  // Their 35=2: replay [7=BeginSeqNo, 16=EndSeqNo] (16=0 -> everything).
  // Logged application events re-encode with PossDup + OrigSendingTime; seqs
  // absent from the log (admin traffic, trimmed history) collapse into
  // SequenceReset-GapFill. Replay frames carry ORIGINAL seqs.
  void serveResend(std::unordered_map<int, std::string>& f, int64_t nowNs)
  {
    const uint64_t begin = std::max<uint64_t>(u64(f, 7), 1);
    const std::string now52 = FixSession::sendingTime(nowNs);
    registry_.replay(writer_, begin, u64(f, 16),
                     [&](const std::vector<SessionRegistry::Logged>& events, uint64_t end)
                     {
                       Frames frames;
                       uint64_t cur = begin;
                       for (const auto& logged : events)
                       {
                         const std::string m = FixCodec::encode(
                             scales_, logged.event, logged.seq, cfg_.senderCompId, cfg_.targetCompId, now52,
                             /*possDup*/ true, FixSession::sendingTime(logged.tsNs), logged.text);
                         if (m.empty())
                         {
                           continue;  // no FIX form: part of the gap in front of the next one
                         }
                         if (logged.seq > cur)
                         {
                           frames.push_back(gapFill(cur, logged.seq, now52));
                         }
                         frames.push_back(toWire(m));
                         cur = logged.seq + 1;
                       }
                       if (cur <= end)
                       {
                         frames.push_back(gapFill(cur, end + 1, now52));
                       }
                       return frames; });
  }

  std::vector<uint8_t> gapFill(uint64_t seq, uint64_t newSeq, const std::string& now52) const
  {
    return toWire(FixCodec::encodeAdmin("4", seq, cfg_.senderCompId, cfg_.targetCompId, now52,
                                        {{123, "Y"}, {36, std::to_string(newSeq)}},
                                        /*possDup*/ true));
  }

  // state_->m held by the caller.
  void requestResend(int64_t nowNs)
  {
    if (gapPending_ && nowNs - lastGapReqNs_ < hbNs_)
    {
      return;  // at most one 35=2 per HeartBtInt while the hole stays open
    }
    gapPending_ = true;
    lastGapReqNs_ = nowNs;
    sendAdmin("2", {{7, std::to_string(state_->expectedIn)}, {16, "0"}}, nowNs);
  }

  // MassQuote (35=i) / QuoteCancel (35=Z), see the call site above: decode +
  // validate right here so the immediate QuoteStatusReport this message
  // family answers with can be sent, then either refuse (Handled, frame
  // never reaches the engine) or acknowledge and fall through to the
  // ordinary pipeline (App) exactly like D/F/G.
  Verdict onMassQuoteOrCancel(std::unordered_map<int, std::string>& f, const std::string& msg,
                              int64_t nowNs)
  {
    // Echoed back in the QuoteStatusReport below, so they are read with the
    // codec's own strict parse: a QuoteID of "12ABC" is a request this venue
    // refuses, and echoing 12 at it would name a ladder nobody sent.
    uint64_t quoteId = 0;
    SymbolId sym = 0;
    if (f.count(117) != 0)
    {
      fixfield::parseU64(f[117], quoteId);
    }
    if (f.count(55) != 0)
    {
      fixfield::parseU32(f[55], sym);
    }
    std::string reason;
    const auto cmd = FixCodec::decode(scales_, msg, &reason);
    if (!cmd || !std::holds_alternative<QuoteLadder>(*cmd))
    {
      // The codec's own reason, not "malformed": it names the tag the maker
      // has to fix, and this Text (58) is the only place the maker sees it.
      sendQuoteStatus(false, quoteId, sym,
                      "MassQuote/QuoteCancel rejected: " +
                          (reason.empty() ? std::string("malformed") : reason),
                      nowNs);
      return Verdict::Handled;
    }
    sendQuoteStatus(true, quoteId, sym, {}, nowNs);
    return Verdict::App;
  }

  // QuoteStatusReport (35=AI): 117 QuoteID echo (omitted when the request
  // carried none, e.g. a QuoteCancel), 55 Symbol, 297 QuoteStatus (0
  // Accepted, 5 Rejected), 58 Text on a rejection. Sent the same way
  // Logon/Heartbeat/Reject are (sendAdmin -- sequenced, not logged for
  // resend: a resend into this seq range GapFills, same as every other
  // session-layer reply).
  bool sendQuoteStatus(bool accepted, uint64_t quoteId, SymbolId symbol, const std::string& text,
                       int64_t nowNs)
  {
    std::vector<std::pair<int, std::string>> fields;
    if (quoteId != 0)
    {
      fields.emplace_back(117, std::to_string(quoteId));
    }
    fields.emplace_back(55, std::to_string(symbol));
    fields.emplace_back(297, accepted ? "0" : "5");
    if (!accepted)
    {
      fields.emplace_back(58, text);
    }
    return sendAdmin("AI", fields, nowNs);
  }

  void heartbeatReply(std::unordered_map<int, std::string>& f, int64_t nowNs)
  {
    std::vector<std::pair<int, std::string>> fields;
    if (f.count(112) != 0)
    {
      fields.emplace_back(112, f[112]);  // TestReqID echo
    }
    sendAdmin("0", fields, nowNs);
  }

  // state_->m held by the caller.
  Verdict logout(const std::string& text, int64_t nowNs)
  {
    if (!logoutSent_)
    {
      logoutSent_ = true;
      if (state_->established)
      {
        sendAdmin("5", {{58, text}}, nowNs);
      }
      else
      {
        // No session to number it in. Whatever the stream has reached, a client
        // that is about to begin at 1 has to be able to read the reason.
        writer_->enqueue(admin("5", {{58, text}})(1, wallClockNs()));
      }
    }
    return Verdict::Disconnect;
  }

  bool sendAdmin(const std::string& type, const std::vector<std::pair<int, std::string>>& fields,
                 int64_t nowNs)
  {
    lastOutNs_ = nowNs;
    return registry_.sendSequencedRaw(writer_, admin(type, fields));
  }

  SessionRegistry::SequencedBuild admin(const std::string& type,
                                        const std::vector<std::pair<int, std::string>>& fields) const
  {
    return [this, type, fields](uint64_t seq, int64_t tsNs)
    {
      return toWire(FixCodec::encodeAdmin(type, seq, cfg_.senderCompId, cfg_.targetCompId,
                                          FixSession::sendingTime(tsNs), fields));
    };
  }

  // Transport framing for a raw FIX message (see setWireWrap).
  std::vector<uint8_t> toWire(const std::string& m) const
  {
    if (wrap_)
    {
      return wrap_(reinterpret_cast<const uint8_t*>(m.data()), m.size());
    }
    return std::vector<uint8_t>(m.begin(), m.end());
  }

  SymbolScales scales_;
  FixSessionConfig cfg_;
  SessionRegistry& registry_;
  uint64_t account_;
  std::shared_ptr<SessionWriter> writer_;
  std::shared_ptr<FixSessionHost::AccountState> state_;
  WireWrap wrap_;
  CodListener codListener_;
  int64_t hbNs_;
  int64_t lastInNs_;
  int64_t lastOutNs_;
  uint64_t logon_{0};  // which Logon of the account this connection made; 0 = none yet
  bool logoutSent_{false};
  bool testReqPending_{false};
  int64_t testReqNs_{0};
  bool gapPending_{false};
  int64_t lastGapReqNs_{0};
};

}  // namespace lrvx::venue
