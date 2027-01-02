/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Market-data snapshot + recovery, end to end over real sockets: a late joiner
 * detects the gap, fetches a snapshot through MdRecoveryClient (the consumer
 * round-trip: request -> classified reply -> GapDetector reset) and converges
 * on the reference book; a publisher restart surfaces as an epoch change and
 * the consumer re-snapshots instead of stalling; the resend ring replays a
 * tail; sendto failures are counted, never blocking.
 */
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/md_recovery.h"
#include "lrvx-venue/metrics.h"
#include "lrvx-venue/resend_buffer.h"
#include "lrvx-venue/udp_multicast.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{
int g_failures = 0;
int g_checks = 0;
void check(bool ok, const char* e, int line)
{
  ++g_checks;
  if (!ok)
  {
    ++g_failures;
    std::printf("  FAIL line %d: %s\n", line, e);
  }
}
#define CHECK(x) check((x), #x, __LINE__)

constexpr SymbolId SYM = 1;
Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(50.0);
  c.maxPrice = px(150.0);
  return c;
}

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct = 1)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct;
  return o;
}

// Minimal MD consumer book: per-order state driven by the public feed, folded
// to (side, price) -> aggregate qty for comparisons.
struct ConsumerBook
{
  struct O
  {
    Side side{};
    Price price{};
    Quantity qty{};
  };
  std::unordered_map<OrderId, O> orders;

  void clear() { orders.clear(); }

  void apply(const MdMessage& m)
  {
    switch (m.type)
    {
      case MdType::AddOrder:
        orders[m.id] = O{m.side, m.price, m.qty};
        break;
      case MdType::Executed:
      {
        auto it = orders.find(m.id);
        if (it != orders.end())
        {
          it->second.qty = m.qty;
          if (m.qty.raw() == 0)
          {
            orders.erase(it);
          }
        }
        break;
      }
      case MdType::Cancel:
        orders.erase(m.id);
        break;
      case MdType::Replace:
        orders[m.id] = O{m.side, m.price, m.qty};
        break;
      case MdType::Trade:
      case MdType::Triggered:
      case MdType::TradingStatus:
      case MdType::DerivativesUpdate:
        break;  // no direct depth impact (depth moves via Executed)
    }
  }

  std::map<std::pair<int, int64_t>, int64_t> levels() const
  {
    std::map<std::pair<int, int64_t>, int64_t> lv;
    for (const auto& [id, o] : orders)
    {
      if (o.qty.raw() > 0)
      {
        lv[{static_cast<int>(o.side), o.price.raw()}] += o.qty.raw();
      }
    }
    return lv;
  }
};

bool sameBook(const ConsumerBook& a, const ConsumerBook& b) { return a.levels() == b.levels(); }

// All recovery round-trips below go through MdRecoveryClient -- the test IS
// the documentation of the consumer protocol the client packages.
MdRecoveryClient client(int port)
{
  return MdRecoveryClient("127.0.0.1", static_cast<uint16_t>(port));
}

// Probe whether same-host multicast works (CI containers often block it);
// fall back to loopback unicast exactly like the existing UDP MD test.
bool probeMulticast()
{
  const char* group = "239.7.7.9";
  const char* iface = "127.0.0.1";
  UdpMdSubscriber sub;
  if (!sub.join(group, 0, true, iface))
  {
    return false;
  }
  // A ceiling, not a measurement: this socket carries data already
  // published synchronously (in-process, before recv is ever called), so a
  // packet that will arrive at all is already queued by the kernel when we
  // ask for it -- the timeout only matters for the negative case ("nothing
  // more is coming"), which every recv() below pays in full when it fires.
  // Doubled from the original 200ms is enough margin for ordinary
  // scheduling jitter on a shared runner without doubling the whole
  // suite's wall time on every green run.
  sub.setTimeout(400);
  UdpMdPublisher pub;
  if (!pub.open(group, static_cast<uint16_t>(sub.port()), true, iface))
  {
    return false;
  }
  pub.publish(MdMessage{MdType::Trade, 1, SYM, 1, Side::BUY, px(100), qty(1), 0, 1});
  MdMessage m;
  return sub.recv(m);
}

bool g_multicast = false;

bool setupUdp(UdpMdPublisher& pub, UdpMdSubscriber& sub, const char* group)
{
  const char* iface = "127.0.0.1";
  if (!sub.join(group, 0, g_multicast, iface))
  {
    return false;
  }
  // See probeMulticast()'s comment: doubled from the original 300ms, not
  // pushed further -- several tests below drain a socket to exhaustion
  // (while (sub.recv(m)) {}), which pays this timeout in full exactly once,
  // by design, on every run whether loaded or not.
  sub.setTimeout(600);
  return pub.open(g_multicast ? group : "127.0.0.1", static_cast<uint16_t>(sub.port()),
                  g_multicast, iface);
}

// Late joiner: misses the start of the stream. RecoveringMdSubscriber (the
// packaged consumer protocol: gap accounting + TCP round-trip + sequencer
// fast-forward) detects the gap, fetches the snapshot (fromSeq older than the
// ring -> SnapshotRequired path), hands the body to the onSnapshot callback,
// resumes the incremental feed and converges on the reference consumer's
// book. The low-level protocol cases stay in test_resend_served -- this test
// covers the composed consumer.
void test_late_joiner_snapshot()
{
  std::printf("test_late_joiner_snapshot\n");
  MdCounters counters;
  ConsumerBook refBook;  // reference consumer: sees the stream from seq 1
  UdpMdPublisher udpPub;
  UdpMdSubscriber sub;
  CHECK(setupUdp(udpPub, sub, "239.7.8.1"));
  udpPub.setCounters(&counters);

  // Small ring so a from-genesis resend is impossible: the late joiner MUST be
  // routed through the snapshot path.
  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          {
                             refBook.apply(m);
                             udpPub.publish(m); },
                                                          px(0.01), SYM, /*epoch*/ 0, /*resendCapacity*/ 8);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  MdRecoveryServer rec(&counters);
  rec.addPublisher(md);
  CHECK(rec.start(0) > 0);

  // Phase A (missed by the late joiner): resting depth + a partial fill.
  for (int i = 1; i <= 5; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
  }
  for (int i = 1; i <= 5; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(5 + i), Side::BUY, 100 - i, i));
  }
  eng.submit(limit(11, Side::BUY, 101, 0.5, 2));  // trades 0.5 against id1
  CHECK(md.seq() > 8);                            // more than the ring retains

  // The late joiner was not listening: drop everything received so far.
  {
    MdMessage m;
    while (sub.recv(m))
    {
    }
  }

  // Attach the recovering consumer over the raw subscriber.
  RecoveringMdSubscriber::Config rc;
  rc.host = "127.0.0.1";
  rc.port = static_cast<uint16_t>(rec.port());
  RecoveringMdSubscriber rsub(sub, rc);
  ConsumerBook lateBook;
  uint64_t snapshotLastSeq = 0;
  rsub.onSnapshot([&](SymbolId sym, const MdSnapshotBegin& b, const std::vector<MdMessage>& orders)
                  {
                    CHECK(sym == SYM);
                    CHECK(b.epoch == md.epoch());
                    CHECK(b.orderCount == orders.size());
                    snapshotLastSeq = b.lastSeq;
                    lateBook.clear();
                    for (const auto& m : orders)
                    {
                      CHECK(m.type == MdType::AddOrder);
                      CHECK(m.epoch == b.epoch);
                      lateBook.apply(m);
                    } });

  // Phase B: live traffic the late joiner receives but cannot deliver until
  // the snapshot recovery has run (everything is ahead of the missing prefix).
  eng.submit(CancelOrder{2, SYM, {}, 1});
  eng.submit(ModifyOrder{3, SYM, {}, px(106), qty(2), 1});
  eng.submit(limit(12, Side::SELL, 107, 3));
  const uint64_t targetB = md.seq();

  // Position = the later of the snapshot resume point and the last delivered
  // increment (the snapshot may already cover everything published so far).
  uint64_t appliedSeq = 0;
  const auto position = [&]
  { return appliedSeq > snapshotLastSeq ? appliedSeq : snapshotLastSeq; };
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (position() < targetB && std::chrono::steady_clock::now() < deadline)
    {
      MdMessage m;
      if (!rsub.recv(m))
      {
        continue;
      }
      CHECK(m.seq == appliedSeq + 1 || appliedSeq == 0);  // strictly in order
      lateBook.apply(m);
      appliedSeq = m.seq;
    }
  }
  CHECK(rsub.gapsDetected() >= 1);        // the missing prefix surfaced as a gap
  CHECK(rsub.snapshotsRecovered() == 1);  // resolved through the snapshot path
  CHECK(snapshotLastSeq >= 8);            // the snapshot really covered the prefix
  CHECK(counters.snapshotsServed.load() == 1);
  CHECK(position() == targetB);
  CHECK(rsub.expected(SYM) == targetB + 1);
  CHECK(sameBook(lateBook, refBook));  // snapshot + resumed increments == reference

  // Phase C: the incremental feed keeps both books in step with no further
  // recovery round-trips.
  eng.submit(limit(13, Side::BUY, 94, 2));
  eng.submit(CancelOrder{6, SYM, {}, 1});
  eng.submit(limit(14, Side::BUY, 103, 10, 2));  // sweeps the 101 remainder, rests at 103
  const uint64_t target = md.seq();

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (position() < target && std::chrono::steady_clock::now() < deadline)
  {
    MdMessage m;
    if (!rsub.recv(m))
    {
      continue;
    }
    lateBook.apply(m);
    appliedSeq = m.seq;
  }
  CHECK(position() == target);
  CHECK(appliedSeq == target);            // phase C really flowed as increments
  CHECK(rsub.snapshotsRecovered() == 1);  // no extra recovery was needed
  CHECK(sameBook(lateBook, refBook));
  rec.stop();
}

// Resend ring: a gap inside the retained tail is replayed byte-for-byte; a
// fromSeq past the head is an empty replay, not a snapshot.
void test_resend_served()
{
  std::printf("test_resend_served\n");
  MdCounters counters;
  std::vector<MdMessage> sent;
  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          { sent.push_back(m); }, px(0.01), SYM);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  MdRecoveryServer rec(&counters);
  rec.addPublisher(md);
  CHECK(rec.start(0) > 0);

  for (int i = 1; i <= 10; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), i % 2 ? Side::SELL : Side::BUY,
                     i % 2 ? 100 + i : 100 - i, i));
  }
  const uint64_t last = md.seq();
  CHECK(last == sent.size());

  MdRecoveryClient::Result mid;
  CHECK(client(rec.port()).recover(SYM, 5, mid) == MdRecoveryClient::Status::Ok);
  CHECK(!mid.snapshot);
  CHECK(mid.messages.size() == last - 4);
  for (size_t i = 0; i < mid.messages.size(); ++i)
  {
    CHECK(mid.messages[i].seq == 5 + i);
    CHECK(mid.messages[i].epoch == md.epoch());
    CHECK(mid.messages[i].id == sent[4 + i].id);
    CHECK(mid.messages[i].qty == sent[4 + i].qty);
  }
  CHECK(mid.lastSeq == last && mid.epoch == md.epoch());
  CHECK(counters.resendServed.load() == 1);

  MdRecoveryClient::Result all;
  CHECK(client(rec.port()).recover(SYM, 1, all) == MdRecoveryClient::Status::Ok);
  CHECK(!all.snapshot && all.messages.size() == last);

  MdRecoveryClient::Result ahead;  // nothing published past `last` yet
  CHECK(client(rec.port()).recover(SYM, last + 1, ahead) == MdRecoveryClient::Status::Ok);
  CHECK(!ahead.snapshot && ahead.messages.empty());
  CHECK(ahead.lastSeq == last);  // empty replay keeps the consumer's position
  CHECK(counters.snapshotsServed.load() == 0);

  // A trimmed-out fromSeq flips to the snapshot path (small ring).
  MdCounters counters2;
  auto md2Holder = std::make_unique<MarketDataPublisher<>>([](const MdMessage&) {}, px(0.01), SYM, 0, /*resendCapacity*/ 4);
  auto& md2 = *md2Holder;
  MatchingEngine<MatchingBook> eng2(cfg(), [&](const OutboundEvent& e)
                                    { md2.onEvent(e, eng2.engineTimeNs()); });
  MdRecoveryServer rec2(&counters2);
  rec2.addPublisher(md2);
  CHECK(rec2.start(0) > 0);
  for (int i = 1; i <= 10; ++i)
  {
    eng2.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
  }
  MdRecoveryClient::Result old;
  CHECK(client(rec2.port()).recover(SYM, 2, old) == MdRecoveryClient::Status::Ok);
  CHECK(old.snapshot);
  CHECK(old.messages.size() == 10);  // all ten still resting
  CHECK(counters2.snapshotsServed.load() == 1 && counters2.resendServed.load() == 0);

  // A dead server is an honest ConnectError, not an exception or a hang.
  const int deadPort = rec2.port();
  rec2.stop();
  MdRecoveryClient::Result none;
  CHECK(client(deadPort).recover(SYM, 1, none) == MdRecoveryClient::Status::ConnectError);
  rec.stop();
}

// Publisher restart: the surviving RecoveringMdSubscriber sees the epoch
// change, drops its stale book through the onSnapshot callback (fromSeq=0
// snapshot recovery) and keeps consuming -- never a silent stall where every
// message of the restarted feed counts as a duplicate.
void test_publisher_restart_epoch()
{
  std::printf("test_publisher_restart_epoch\n");
  MdCounters counters;
  UdpMdPublisher udpPub;
  UdpMdSubscriber sub;
  CHECK(setupUdp(udpPub, sub, "239.7.8.2"));
  MdRecoveryServer rec(&counters);
  CHECK(rec.start(0) > 0);

  ConsumerBook consumer;
  ConsumerBook ref2;  // reference for the second publisher lifetime

  RecoveringMdSubscriber::Config rc;
  rc.host = "127.0.0.1";
  rc.port = static_cast<uint16_t>(rec.port());
  RecoveringMdSubscriber rsub(sub, rc);
  uint64_t snapshotEpoch = 0;
  rsub.onSnapshot([&](SymbolId sym, const MdSnapshotBegin& b, const std::vector<MdMessage>& orders)
                  {
                    CHECK(sym == SYM);
                    snapshotEpoch = b.epoch;
                    consumer.clear();  // the pre-restart book is void
                    for (const auto& m : orders)
                    {
                      consumer.apply(m);
                    } });

  auto md1 = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                     { udpPub.publish(m); }, px(0.01), SYM);
  rec.addPublisher(*md1);
  const uint64_t epoch1 = md1->epoch();
  {
    MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                     { md1->onEvent(e, eng.engineTimeNs()); });
    eng.submit(limit(1, Side::SELL, 101, 1));
    eng.submit(limit(2, Side::BUY, 99, 2));
    const uint64_t t1 = md1->seq();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    uint64_t applied = 0;
    while (applied < t1 && std::chrono::steady_clock::now() < deadline)
    {
      MdMessage m;
      if (rsub.recv(m))
      {
        consumer.apply(m);
        applied = m.seq;
      }
    }
    CHECK(applied == t1);
    CHECK(rsub.epochChanges() == 0);  // first lifetime: nothing to recover
  }

  // Restart: a fresh publisher for the same symbol -- new epoch, seq back to 1.
  auto md2 = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                     {
                                                       ref2.apply(m);
                                                       udpPub.publish(m); },
                                                     px(0.01), SYM);
  rec.addPublisher(*md2);  // replaces the source for SYM
  md1.reset();
  CHECK(md2->epoch() != epoch1);
  MatchingEngine<MatchingBook> eng2(cfg(), [&](const OutboundEvent& e)
                                    { md2->onEvent(e, eng2.engineTimeNs()); });
  eng2.submit(limit(1, Side::SELL, 105, 3));  // ids restart too: a different book
  eng2.submit(limit(2, Side::BUY, 95, 4));
  eng2.submit(limit(3, Side::SELL, 106, 1));
  const uint64_t t2 = md2->seq();

  // The wrapper handles the whole restart protocol inside recv(): epoch
  // change -> snapshot recovery -> fast-forward -> continue the new stream.
  // The snapshot may already cover everything published in the new lifetime,
  // so the position is the later of the resume point and delivered seqs.
  uint64_t applied = 0;
  uint64_t snapLastSeq = 0;
  rsub.onSnapshot([&](SymbolId sym, const MdSnapshotBegin& b, const std::vector<MdMessage>& orders)
                  {
                    CHECK(sym == SYM);
                    snapshotEpoch = b.epoch;
                    snapLastSeq = b.lastSeq;
                    consumer.clear();  // the pre-restart book is void
                    for (const auto& m : orders)
                    {
                      consumer.apply(m);
                    } });
  const auto position = [&]
  { return applied > snapLastSeq ? applied : snapLastSeq; };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (position() < t2 && std::chrono::steady_clock::now() < deadline)
  {
    MdMessage m;
    if (!rsub.recv(m))
    {
      continue;
    }
    CHECK(m.epoch == md2->epoch());  // stale-epoch datagrams never surface
    consumer.apply(m);
    applied = m.seq;
  }
  CHECK(rsub.epochChanges() == 1);
  CHECK(rsub.snapshotsRecovered() >= 1);
  CHECK(snapshotEpoch == md2->epoch());
  CHECK(position() == t2);  // the feed kept flowing after the restart
  CHECK(rsub.expected(SYM) == t2 + 1);
  CHECK(sameBook(consumer, ref2));
  CHECK(counters.snapshotsServed.load() >= 1);
  rec.stop();
}

// Recovery-channel failure: attempts are bounded with doubling backoff, the
// failure is counted, recv() degrades to a timeout instead of hanging -- and
// once the resend server is back, the SAME gap (re-raised by the detector)
// recovers through the ring replay path.
void test_recovery_backoff_bounded()
{
  std::printf("test_recovery_backoff_bounded\n");
  UdpMdPublisher pub;
  UdpMdSubscriber sub;
  CHECK(setupUdp(pub, sub, "239.7.8.4"));
  // Set explicitly (independent of setupUdp()'s default) because this test
  // deliberately drives the negative case: a failed recovery degrades to a
  // clean timeout rather than a hang, and that wait is paid in full, by
  // design, every time this test runs. Tripled from the original 100ms for
  // the same scheduling-jitter margin as the other sockets in this file,
  // without turning a designed timeout into a multi-second one.
  sub.setTimeout(300);

  MdCounters counters;
  // Lossy wire: seq 2 never reaches the subscriber (it stays on the resend
  // ring) -- the manufactured gap this test recovers.
  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          {
                             if (m.seq != 2)
                             {
                               pub.publish(m);
                             } },
                                                          px(0.01), SYM, /*epoch*/ 7);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  MdRecoveryServer rec(&counters);
  rec.addPublisher(md);
  const int port = rec.start(0);
  CHECK(port > 0);
  rec.stop();  // server down: every recovery round-trip is a ConnectError

  RecoveringMdSubscriber::Config rc;
  rc.host = "127.0.0.1";
  rc.port = static_cast<uint16_t>(port);
  rc.maxAttempts = 2;
  rc.initialBackoff = std::chrono::milliseconds(5);
  // reraiseAfter=2: the still-open gap re-raises quickly once traffic flows.
  RecoveringMdSubscriber rsub(sub, rc, GapDetector::Config{2, 1024});

  eng.submit(limit(1, Side::SELL, 101, 1));  // seq 1: delivered normally
  {
    MdMessage m;
    CHECK(rsub.recv(m));
    CHECK(m.seq == 1);
  }
  eng.submit(limit(2, Side::BUY, 99, 1));    // seq 2: dropped by the lossy wire
  eng.submit(limit(3, Side::SELL, 102, 1));  // seq 3: opens the gap at 2
  // recv: gap at 2 -> recovery attempts (server down) -> bounded failure ->
  // timeout, not a hang.
  {
    MdMessage m;
    const bool got = rsub.recv(m);
    CHECK(!got);  // nothing deliverable, recovery failed, clean timeout
  }
  CHECK(rsub.gapsDetected() >= 1);
  CHECK(rsub.recoveriesFailed() == 1);
  CHECK(rsub.resendsRecovered() == 0);

  // Server returns; further traffic re-raises the gap; the ring replays 2..
  CHECK(rec.start(static_cast<uint16_t>(port)) == port);
  eng.submit(limit(4, Side::BUY, 98, 1));    // seq 4
  eng.submit(limit(5, Side::SELL, 103, 1));  // seq 5 (re-raise threshold)
  std::vector<uint64_t> seqs;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (seqs.size() < 4 && std::chrono::steady_clock::now() < deadline)
  {
    MdMessage m;
    if (rsub.recv(m))
    {
      seqs.push_back(m.seq);
    }
  }
  CHECK(seqs.size() == 4);  // 2, 3, 4, 5 -- the hole filled, strictly in order
  for (size_t i = 0; i < seqs.size(); ++i)
  {
    CHECK(seqs[i] == 2 + i);
  }
  CHECK(rsub.resendsRecovered() >= 1);
  rec.stop();
}

// MdRecoveryServer beyond loopback: an explicit bind address ("0.0.0.0")
// exposes the channel on all interfaces (hardening contract documented in
// market-data.md: TLS termination / firewall in front); the loopback client
// still reaches it, and the default remains loopback-only.
void test_recovery_server_bind_address()
{
  std::printf("test_recovery_server_bind_address\n");
  MdCounters counters;
  auto mdHolder = std::make_unique<MarketDataPublisher<>>([](const MdMessage&) {}, px(0.01), SYM);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  for (int i = 1; i <= 3; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
  }

  MdRecoveryServer rec(&counters);
  rec.addPublisher(md);
  const int port = rec.start(0, "0.0.0.0");  // all interfaces (safe in CI: connect via loopback)
  CHECK(port > 0);
  MdRecoveryClient::Result all;
  CHECK(client(port).recover(SYM, 1, all) == MdRecoveryClient::Status::Ok);
  CHECK(!all.snapshot && all.messages.size() == 3);
  rec.stop();

  // A garbage bind address fails loudly instead of silently binding loopback.
  MdRecoveryServer bad(&counters);
  bad.addPublisher(md);
  CHECK(bad.start(0, "not-an-address") == -1);
}

// sendto failures are counted as drops and never block or throw.
void test_send_drop_counted()
{
  std::printf("test_send_drop_counted\n");
  MdCounters counters;
  UdpMdPublisher pub;
  pub.setCounters(&counters);
  // Closed socket: the datagram cannot leave -- a counted drop, not a wait.
  const MdMessage m{MdType::Trade, 1, SYM, 1, Side::BUY, px(100), qty(1), 0, 1};
  CHECK(!pub.publish(m));
  CHECK(counters.sendDrops.load() == 1);

  // A healthy socket publishes without touching the counter.
  UdpMdSubscriber sub;
  CHECK(sub.join("239.7.8.3", 0, false, "127.0.0.1"));
  // See probeMulticast()'s comment: doubled from the original 300ms.
  sub.setTimeout(600);
  CHECK(pub.open("127.0.0.1", static_cast<uint16_t>(sub.port()), false));
  CHECK(pub.publish(m));
  CHECK(counters.sendDrops.load() == 1);
  MdMessage got;
  CHECK(sub.recv(got));
  CHECK(got.seq == 1 && got.epoch == 1);
}

// The new message types are ordinary feed messages: they cross the datagram
// transport intact, and the recovery channel's snapshot carries the CURRENT
// status and derivatives so a consumer that reconnects into a halted
// instrument is not left reading an idle book.
void test_status_and_derivatives_over_multicast_and_recovery()
{
  std::printf("test_status_and_derivatives_over_multicast_and_recovery\n");
  MdCounters counters;
  UdpMdPublisher udpPub;
  UdpMdSubscriber sub;
  CHECK(setupUdp(udpPub, sub, "239.7.8.4"));

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          { udpPub.publish(m); }, px(0.01), SYM);
  auto& md = *mdHolder;
  SymbolConfig c = cfg();
  c.fundingIntervalNs = DurationNs{8'000'000'000LL};
  MatchingEngine<MatchingBook> eng(c, [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  MdRecoveryServer rec(&counters);
  rec.addPublisher(md);
  CHECK(rec.start(0) > 0);

  eng.submit(limit(1, Side::SELL, 100, 5), 1'000);
  eng.submit(InboundCommand{SetMark{SYM, {}, px(100)}}, 2'000);
  eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 3'000);

  // Multicast: both new types arrive decoded, with both timestamps.
  bool sawStatus = false;
  bool sawDerivatives = false;
  MdMessage m;
  while (sub.recv(m))
  {
    CHECK(m.engineTsNs != 0 && m.sendTsNs != 0);
    if (m.type == MdType::TradingStatus)
    {
      sawStatus = m.status == TradingStatus::Halted && m.engineTsNs == 3'000;
    }
    if (m.type == MdType::DerivativesUpdate)
    {
      sawDerivatives = m.price == px(100) && m.nextFundingNs == 8'000'000'000LL;
    }
  }
  CHECK(sawStatus);
  CHECK(sawDerivatives);

  // Recovery channel: a late joiner (fromSeq = 0) gets the state alongside the
  // book, kept out of the order body.
  MdRecoveryClient::Result res;
  CHECK(client(rec.port()).recover(SYM, 0, res) == MdRecoveryClient::Status::Ok);
  CHECK(res.snapshot);
  CHECK(res.hasStatus && res.status.status == TradingStatus::Halted);
  CHECK(res.hasDerivatives && res.derivatives.price == px(100));
  CHECK(res.messages.size() == res.begin.orderCount);  // body is orders only

  // A RESEND is a different case: there they are sequenced increments and must
  // stay in the stream, or the replay would have a hole in it.
  MdRecoveryClient::Result replay;
  CHECK(client(rec.port()).recover(SYM, 1, replay) == MdRecoveryClient::Status::Ok);
  CHECK(!replay.snapshot);
  CHECK(replay.messages.size() == md.seq());
  CHECK(replay.lastSeq == md.seq());
  bool statusInStream = false;
  for (const MdMessage& r : replay.messages)
  {
    statusInStream = statusInStream || r.type == MdType::TradingStatus;
  }
  CHECK(statusInStream);
}

}  // namespace

TEST(MdRecovery, EngineSuite)
{
  g_multicast = probeMulticast();
  std::printf("  UDP path: %s\n", g_multicast ? "multicast" : "unicast fallback");
  test_late_joiner_snapshot();
  test_resend_served();
  test_publisher_restart_epoch();
  test_recovery_backoff_bounded();
  test_recovery_server_bind_address();
  test_send_drop_counted();
  test_status_and_derivatives_over_multicast_and_recovery();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

namespace
{
// Datagrams handed over one by one: what is queued when is up to the test, not
// to a socket.
struct ScriptedSubscriber
{
  std::deque<MdMessage> queue;

  bool recv(MdMessage& out)
  {
    if (queue.empty())
    {
      return false;
    }
    out = queue.front();
    queue.pop_front();
    return true;
  }
};

// One run of the venue: an engine and a publisher with its own epoch.
struct VenueRun
{
  ConsumerBook reference;
  std::unique_ptr<MarketDataPublisher<>> md;
  std::unique_ptr<MatchingEngine<MatchingBook>> eng;

  VenueRun(ScriptedSubscriber& wire, uint64_t epoch, uint64_t lost = 0)
  {
    md = std::make_unique<MarketDataPublisher<>>(
        [this, &wire, lost](const MdMessage& m)
        {
          reference.apply(m);
          if (m.seq != lost)
          {
            wire.queue.push_back(m);
          }
        },
        px(0.01), SYM, epoch);
    eng = std::make_unique<MatchingEngine<MatchingBook>>(
        cfg(), [this](const OutboundEvent& e)
        { md->onEvent(e, eng->engineTimeNs()); });
  }
};

struct RecoveringBook
{
  RecoveringMdSubscriberT<ScriptedSubscriber> sub;
  ConsumerBook book;
  uint64_t covered{0};  // the number the last book reached
  uint64_t books{0};
  uint64_t alreadyCovered{0};  // messages handed over after a book that counts them

  RecoveringBook(ScriptedSubscriber& wire, int port)
      : sub(wire, config(port))
  {
    sub.onSnapshot(
        [this](SymbolId, const MdSnapshotBegin& b, const std::vector<MdMessage>& orders)
        {
          ++books;
          covered = b.lastSeq;
          book.clear();
          for (const MdMessage& m : orders)
          {
            book.apply(m);
          }
        });
  }

  static RecoveringMdSubscriberT<ScriptedSubscriber>::Config config(int port)
  {
    RecoveringMdSubscriberT<ScriptedSubscriber>::Config c;
    c.port = static_cast<uint16_t>(port);
    return c;
  }

  // Everything there is to read, as a consumer reads it.
  size_t drain()
  {
    size_t n = 0;
    MdMessage m;
    while (sub.recv(m))
    {
      ++n;
      alreadyCovered += books != 0 && m.seq <= covered ? 1 : 0;
      book.apply(m);
    }
    return n;
  }
};
}  // namespace

// A number past the end of the stream is one from another run of the venue.
// "Nothing new" would leave the consumer with a book that is no longer true.
TEST(MdRecoveryPosition, ANumberTheFeedHasNotReachedIsAnsweredWithTheBook)
{
  ScriptedSubscriber wire;
  VenueRun run(wire, 1111);
  MdRecoveryServer rec;
  rec.addPublisher(*run.md);
  ASSERT_GT(rec.start(0), 0);
  for (int i = 1; i <= 10; ++i)
  {
    run.eng->submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
  }

  for (const uint64_t from : {uint64_t{12}, uint64_t{5000}})
  {
    SCOPED_TRACE(from);
    MdRecoveryClient::Result r;
    ASSERT_EQ(client(rec.port()).recover(SYM, from, r), MdRecoveryClient::Status::Ok);
    EXPECT_TRUE(r.snapshot);
    EXPECT_EQ(r.messages.size(), 10u);
    EXPECT_EQ(r.lastSeq, 10u);
    EXPECT_EQ(r.epoch, 1111u);
  }

  // The next number is not past the end: the consumer has everything.
  MdRecoveryClient::Result next;
  ASSERT_EQ(client(rec.port()).recover(SYM, 11, next), MdRecoveryClient::Status::Ok);
  EXPECT_FALSE(next.snapshot);
  EXPECT_TRUE(next.messages.empty());
  EXPECT_EQ(next.lastSeq, 10u);
  rec.stop();
}

// The venue restarts, and an order is placed and canceled before the consumer
// reads the first message of the new run. The book it recovers counts both, so
// neither may be handed over after it: the order would stay in the consumer's
// book for good, here as the best bid.
TEST(MdRecoveryRestart, NothingTheBookCountsIsHandedOverAfterIt)
{
  ScriptedSubscriber wire;
  VenueRun before(wire, 1111);
  MdRecoveryServer rec;
  rec.addPublisher(*before.md);
  ASSERT_GT(rec.start(0), 0);
  RecoveringBook consumer(wire, rec.port());
  before.eng->submit(limit(1, Side::BUY, 99, 2));
  EXPECT_EQ(consumer.drain(), 1u);
  EXPECT_TRUE(sameBook(consumer.book, before.reference));

  VenueRun after(wire, 2222);
  rec.addPublisher(*after.md);
  after.eng->submit(limit(1, Side::BUY, 105, 7));
  after.eng->submit(CancelOrder{1, SYM, {}, 1});
  after.eng->submit(limit(2, Side::BUY, 98, 1));
  consumer.drain();
  EXPECT_EQ(consumer.sub.epochChanges(), 1u);
  EXPECT_EQ(consumer.books, 1u);
  EXPECT_EQ(consumer.covered, 3u);
  EXPECT_EQ(consumer.alreadyCovered, 0u);
  EXPECT_TRUE(sameBook(consumer.book, after.reference));

  // The stream goes on from the book.
  after.eng->submit(limit(3, Side::SELL, 101, 4));
  EXPECT_EQ(consumer.drain(), 1u);
  EXPECT_EQ(consumer.sub.expected(SYM), 5u);
  EXPECT_TRUE(sameBook(consumer.book, after.reference));
  rec.stop();
}

// The same restart when the first message of the new run is lost.
TEST(MdRecoveryRestart, ALostFirstMessageMakesNoDifference)
{
  ScriptedSubscriber wire;
  VenueRun before(wire, 1111);
  MdRecoveryServer rec;
  rec.addPublisher(*before.md);
  ASSERT_GT(rec.start(0), 0);
  RecoveringBook consumer(wire, rec.port());
  before.eng->submit(limit(1, Side::BUY, 99, 2));
  consumer.drain();

  VenueRun after(wire, 2222, /*lost*/ 1);
  rec.addPublisher(*after.md);
  after.eng->submit(limit(1, Side::BUY, 105, 7));
  after.eng->submit(CancelOrder{1, SYM, {}, 1});
  after.eng->submit(limit(2, Side::BUY, 98, 1));
  consumer.drain();
  EXPECT_EQ(consumer.alreadyCovered, 0u);
  EXPECT_TRUE(sameBook(consumer.book, after.reference));
  after.eng->submit(limit(3, Side::SELL, 101, 4));
  EXPECT_EQ(consumer.drain(), 1u);
  EXPECT_TRUE(sameBook(consumer.book, after.reference));
  rec.stop();
}

// A message is lost, and the venue restarts before the consumer has asked for
// it again. The new run answers, with a replay if it has reached the number and
// with its book if it has not, and its book is what the consumer ends up with.
TEST(MdRecoveryRestart, TheAnswerToAnOldGapComesFromTheNewRun)
{
  // Number 5 is the lost one. With 4 sent it is the next one of the new run, and
  // the replay is empty.
  for (const int sent : {0, 2, 4, 8})
  {
    SCOPED_TRACE("the new run has sent " + std::to_string(sent));
    ScriptedSubscriber wire;
    VenueRun before(wire, 1111, /*lost*/ 5);
    MdRecoveryServer rec;
    rec.addPublisher(*before.md);
    ASSERT_GT(rec.start(0), 0);
    RecoveringBook consumer(wire, rec.port());
    for (OrderId id = 1; id <= 4; ++id)
    {
      before.eng->submit(limit(id, Side::BUY, 99, 1));
    }
    EXPECT_EQ(consumer.drain(), 4u);
    before.eng->submit(limit(5, Side::BUY, 98, 1));
    before.eng->submit(limit(6, Side::BUY, 97, 1));

    // The answer is there before any message of the new run.
    ScriptedSubscriber late;
    VenueRun after(late, 2222);
    rec.addPublisher(*after.md);
    for (int i = 1; i <= sent; ++i)
    {
      after.eng->submit(limit(static_cast<OrderId>(100 + i), Side::SELL, 101 + i, i));
    }
    EXPECT_EQ(consumer.drain(), 0u) << "a replay is no continuation of another run";
    EXPECT_EQ(consumer.sub.epochChanges(), 1u);
    EXPECT_EQ(consumer.sub.resendsRecovered(), 0u);
    EXPECT_EQ(consumer.books, 1u);
    EXPECT_EQ(consumer.covered, static_cast<uint64_t>(sent));
    EXPECT_TRUE(sameBook(consumer.book, after.reference));
    for (const auto& [id, order] : consumer.book.orders)
    {
      EXPECT_GT(id, 100u) << "an order of the old run";
    }

    // The stream goes on from the book, and the restart is not counted again.
    after.eng->submit(limit(200, Side::BUY, 96, 3));
    wire.queue.swap(late.queue);
    EXPECT_EQ(consumer.drain(), 1u);
    EXPECT_EQ(consumer.alreadyCovered, 0u);
    EXPECT_EQ(consumer.sub.epochChanges(), 1u);
    EXPECT_EQ(consumer.books, 1u);
    EXPECT_TRUE(sameBook(consumer.book, after.reference));
    rec.stop();
  }
}

// The server closes without a word when it has no publisher for the symbol. Asked
// for the book, that is a failure like any other: recv() gives up and returns.
TEST(MdRecoveryUnknownSymbol, TheReaderGivesUpAndRecoversOnceThePublisherIsThere)
{
  enum class Seen
  {
    Gap,
    DeepGap,
    Restart
  };
  for (const Seen seen : {Seen::Gap, Seen::DeepGap, Seen::Restart})
  {
    SCOPED_TRACE(seen == Seen::Gap ? "a gap" : seen == Seen::DeepGap ? "a deep gap"
                                                                     : "a restart");
    ScriptedSubscriber wire;
    VenueRun run(wire, 1111);
    MdRecoveryServer rec;
    ASSERT_GT(rec.start(0), 0);
    RecoveringBook consumer(wire, rec.port());
    run.eng->submit(limit(1, Side::BUY, 99, 1));
    EXPECT_EQ(consumer.drain(), 1u);

    std::unique_ptr<VenueRun> next;
    if (seen == Seen::Restart)
    {
      next = std::make_unique<VenueRun>(wire, 2222);
      next->eng->submit(limit(1, Side::BUY, 98, 1));
    }
    else
    {
      const OrderId last = seen == Seen::Gap ? 3 : 900;
      for (OrderId id = 2; id <= last; ++id)
      {
        run.eng->submit(limit(id, Side::BUY, 98, 1));
      }
      wire.queue.erase(wire.queue.begin(), wire.queue.end() - 1);  // only the last arrives
    }
    VenueRun& now = next ? *next : run;

    std::future<size_t> reading = std::async(std::launch::async, [&consumer]
                                             { return consumer.drain(); });
    const bool returned = reading.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    EXPECT_TRUE(returned) << "recv() goes on asking";
    rec.addPublisher(*now.md);  // also ends the reading that did not return
    reading.get();
    if (!returned)
    {
      continue;
    }
    EXPECT_EQ(consumer.sub.recoveriesFailed(), 1u);
    EXPECT_EQ(consumer.sub.resendsRecovered(), 0u);
    EXPECT_EQ(consumer.sub.snapshotsRecovered(), 0u);

    if (seen != Seen::Restart)
    {
      // The hole is still there, and the messages after it ask again.
      for (uint64_t i = 0; i < GapDetector::Config{}.reraiseAfter; ++i)
      {
        now.eng->submit(limit(1000 + i, Side::BUY, 97, 2));
      }
      consumer.drain();
      EXPECT_EQ(consumer.sub.recoveriesFailed(), 1u);
      EXPECT_TRUE(sameBook(consumer.book, now.reference));
    }
    rec.stop();
  }
}

// A server that is going down reads the request and closes. However long that
// lasts, the reader asks for the book maxAttempts times and no more.
TEST(MdRecoveryClosedConnection, TheReaderAsksForTheBookAsOftenAsItIsAllowedTo)
{
  for (const bool restart : {false, true})
  {
    SCOPED_TRACE(restart ? "a restart" : "a gap");
    std::atomic<int> requests{0};
    SocketAcceptor closing;
    const int port = closing.start(0, [&requests](net::Handle fd)
                                   {
                                     std::vector<uint8_t> request;
                                     requests += net::readFrame(fd, request) ? 1 : 0; });
    ASSERT_GT(port, 0);
    ScriptedSubscriber wire;
    wire.queue.push_back(MdMessage{MdType::AddOrder, 1, SYM, 1, Side::BUY, px(99), qty(1), 0, 1111});
    wire.queue.push_back(restart ? MdMessage{MdType::AddOrder, 1, SYM, 1, Side::BUY, px(98), qty(1), 0, 2222}
                                 : MdMessage{MdType::AddOrder, 3, SYM, 3, Side::BUY, px(98), qty(1), 0, 1111});
    RecoveringBook consumer(wire, port);
    std::future<size_t> reading = std::async(std::launch::async, [&consumer]
                                             { return consumer.drain(); });
    EXPECT_EQ(reading.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "recv() goes on asking";
    closing.stop();  // also ends the reading that did not return
    reading.get();
    EXPECT_EQ(consumer.sub.recoveriesFailed(), 1u);
    // After a gap the missing messages are asked for first.
    EXPECT_EQ(requests.load(), consumer.config(port).maxAttempts + (restart ? 0 : 1));
  }
}

// What was held behind a gap goes on from the end of a book of the same run. A
// book of another run ends it: the numbers only look like its own.
TEST(MdGapDetectorReset, HeldMessagesGoOnInTheirOwnRunOnly)
{
  using Numbers = std::vector<std::pair<uint64_t, uint64_t>>;  // epoch, seq
  struct Case
  {
    uint64_t epoch;
    uint64_t next;
    Numbers atOnce;
  };
  const auto message = [](uint64_t epoch, uint64_t seq)
  { return MdMessage{MdType::AddOrder, seq, SYM, seq, Side::BUY, px(99), qty(1), 0, epoch}; };
  for (const Case& t : {Case{1111, 4, {{1111, 4}, {1111, 5}}}, Case{1111, 5, {{1111, 5}}},
                        Case{2222, 4, {}}, Case{2222, 2, {}}})
  {
    SCOPED_TRACE(std::to_string(t.epoch) + " from " + std::to_string(t.next));
    GapDetector gd;
    Numbers got;
    const auto deliver = [&got](const MdMessage& m)
    { got.emplace_back(m.epoch, m.seq); };
    for (const uint64_t seq : {uint64_t{1}, uint64_t{4}, uint64_t{5}})
    {
      gd.observe(message(1111, seq), deliver);
    }
    ASSERT_EQ(got, (Numbers{{1111, 1}}));

    got.clear();
    gd.reset(SYM, t.epoch, t.next, deliver);
    EXPECT_EQ(got, t.atOnce);

    // Nor do they come later, when the run of the book reaches their numbers.
    Numbers whole;
    for (uint64_t seq = t.next; seq <= 6; ++seq)
    {
      whole.emplace_back(t.epoch, seq);
    }
    for (uint64_t seq = gd.expected(SYM); seq <= 6; ++seq)
    {
      gd.observe(message(t.epoch, seq), deliver);
    }
    EXPECT_EQ(got, whole);
  }
}

namespace
{
// The same datagrams, and the test hears of each before the consumer has it.
struct AnnouncingSubscriber : ScriptedSubscriber
{
  std::function<void(const MdMessage&)> announce;

  bool recv(MdMessage& out)
  {
    if (!ScriptedSubscriber::recv(out))
    {
      return false;
    }
    if (announce)
    {
      announce(out);
    }
    return true;
  }
};

// A publisher stopped inside its second message, where nothing can be read
// from it. It goes on when it is let go, at the latest at the end.
struct StoppedPublisher
{
  std::promise<void> inside;
  std::promise<void> go;
  bool gone{false};
  std::unique_ptr<MarketDataPublisher<>> md;
  std::unique_ptr<MatchingEngine<MatchingBook>> eng;
  std::future<void> publishing;

  explicit StoppedPublisher(uint64_t epoch)
  {
    md = std::make_unique<MarketDataPublisher<>>(
        [this, mayGo = go.get_future().share()](const MdMessage& m)
        {
          if (m.seq == 2)
          {
            inside.set_value();
            EXPECT_EQ(mayGo.wait_for(std::chrono::seconds(10)), std::future_status::ready);
          }
        },
        px(0.01), SYM, epoch);
    eng = std::make_unique<MatchingEngine<MatchingBook>>(
        cfg(), [this](const OutboundEvent& e)
        { md->onEvent(e, eng->engineTimeNs()); });
    eng->submit(limit(1, Side::BUY, 99, 2));
    publishing = std::async(std::launch::async, [this]
                            { eng->submit(limit(2, Side::BUY, 98, 1)); });
    EXPECT_EQ(inside.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
  }

  ~StoppedPublisher() { letGo(); }

  void letGo()
  {
    if (!gone)
    {
      gone = true;
      go.set_value();
    }
  }
};
}  // namespace

// The recovery server is away for a moment, so a message of another symbol is
// received while the book is still being asked for, and waits. The book takes
// the place of what was received of its own symbol and of nothing else.
TEST(MdRecoverySymbols, TheBookOfOneLeavesTheMessagesOfAnother)
{
  constexpr SymbolId kOther = 2;
  AnnouncingSubscriber wire;
  VenueRun before(wire, 1111);
  MdRecoveryServer rec;
  rec.addPublisher(*before.md);
  const int port = rec.start(0);
  ASSERT_GT(port, 0);

  RecoveringMdSubscriberT<AnnouncingSubscriber>::Config config;
  config.port = static_cast<uint16_t>(port);
  config.initialBackoff = std::chrono::milliseconds(1);
  RecoveringMdSubscriberT<AnnouncingSubscriber> sub(wire, config);
  std::vector<MdMessage> got;
  std::vector<size_t> books;  // how many messages had been handed over at each
  sub.onSnapshot([&](SymbolId, const MdSnapshotBegin&, const std::vector<MdMessage>&)
                 { books.push_back(got.size()); });
  const auto drain = [&]
  {
    MdMessage m;
    while (sub.recv(m))
    {
      got.push_back(m);
    }
  };
  before.eng->submit(limit(1, Side::BUY, 99, 2));
  drain();
  ASSERT_EQ(got.size(), 1u);
  got.clear();

  // The first message of the new run is lost, so none of them can be handed
  // over ahead of the book.
  rec.stop();
  VenueRun after(wire, 2222, /*lost*/ 1);
  rec.addPublisher(*after.md);
  after.eng->submit(limit(1, Side::BUY, 98, 1));
  after.eng->submit(limit(2, Side::BUY, 97, 1));
  wire.queue.push_back(
      MdMessage{MdType::AddOrder, 1, kOther, 900, Side::BUY, px(55), qty(3), 0, 3333});
  bool back = false;
  wire.announce = [&](const MdMessage& m)
  {
    if (m.symbol == kOther)
    {
      back = rec.start(static_cast<uint16_t>(port)) == port;
    }
  };
  drain();
  EXPECT_TRUE(back) << "the recovery server did not come back";
  EXPECT_EQ(books, std::vector<size_t>{0});
  ASSERT_EQ(got.size(), 1u) << "the message of the other symbol is gone";
  EXPECT_EQ(got[0].symbol, kOther);
  EXPECT_EQ(got[0].id, 900u);
  rec.stop();
}

// Once registering returns, the publisher that was there may be destroyed, so
// it does not return while an answer is being read from it.
TEST(MdRecoveryReplacement, ItWaitsForTheAnswerThatIsBeingRead)
{
  StoppedPublisher run(1111);
  MdRecoveryServer rec;
  rec.addPublisher(*run.md);
  ASSERT_GT(rec.start(0), 0);
  // From here to letGo() nothing may leave the test.
  MdRecoveryClient::Result answer;
  std::future<MdRecoveryClient::Status> asking = std::async(
      std::launch::async, [&]
      { return MdRecoveryClient("127.0.0.1", static_cast<uint16_t>(rec.port()),
                                std::chrono::seconds(10))
            .recover(SYM, 0, answer); });

  // The read cannot end before letGo(). Until it begins, registering returns at
  // once; the publisher is replaced by itself, so that it can be tried again.
  std::future<void> registering;
  bool waits = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!waits && std::chrono::steady_clock::now() < deadline)
  {
    registering = std::async(std::launch::async, [&]
                             { rec.addPublisher(*run.md); });
    waits = registering.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout;
    if (!waits)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  EXPECT_TRUE(waits) << "a publisher was replaced while it was being read";
  run.letGo();
  registering.wait();

  ASSERT_EQ(asking.get(), MdRecoveryClient::Status::Ok);
  EXPECT_TRUE(answer.snapshot);
  EXPECT_EQ(answer.epoch, 1111u);
  EXPECT_EQ(answer.lastSeq, 2u);
  EXPECT_EQ(answer.messages.size(), 2u);
  rec.stop();
}
