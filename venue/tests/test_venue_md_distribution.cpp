/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Unicast market-data distribution over real loopback sockets: a subscriber
 * that joins mid-stream converges on the book of a consumer that watched from
 * the first message; a subscriber that stops reading is dropped by the bounded
 * queue while a healthy one alongside it keeps up and the publisher never
 * waits; a gap is filled from the resend ring, or answered with the explicit
 * "you need a snapshot" when it has been trimmed; a publisher restart surfaces
 * as an epoch change; the FIX encoding runs the request/snapshot/incremental/
 * reject round trip; and both encodings run on one server at the same time.
 */
#include "lrvx-venue/fix_md_codec.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/md_distribution.h"
#include "lrvx-venue/metrics.h"
#include "lrvx-venue/sbe_md_codec.h"

#include "lrvx/util/transport.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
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
constexpr SymbolId OTHER = 2;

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

// Per-order consumer book driven by the public feed, folded to
// (side, price) -> aggregate for comparisons. Same shape as the multicast
// consumer in test_venue_md_recovery.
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
        break;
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

int dialLoopback(int port, int recvTimeoutMs, int recvBufBytes = 0)
{
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
  {
    return -1;
  }
  if (recvBufBytes > 0)
  {
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &recvBufBytes, sizeof recvBufBytes);
  }
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0)
  {
    ::close(fd);
    return -1;
  }
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  timeval tv{recvTimeoutMs / 1000, (recvTimeoutMs % 1000) * 1000};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  return fd;
}

// Binary-encoding subscriber: the same SBE templates the multicast consumer
// decodes, carried in the same length-prefixed frames.
struct SbeClient
{
  int fd{-1};

  bool open(int port, int recvTimeoutMs = 700, int recvBufBytes = 0)
  {
    fd = dialLoopback(port, recvTimeoutMs, recvBufBytes);
    return fd >= 0;
  }

  void close()
  {
    if (fd >= 0)
    {
      ::close(fd);
      fd = -1;
    }
  }
  ~SbeClient() { close(); }

  bool subscribe(SymbolId s, uint64_t fromSeq = 0, bool snapshotOnly = false)
  {
    std::vector<uint8_t> b;
    SbeMdCodec::encode(MdSubscribeRequest{s, fromSeq, snapshotOnly}, b);
    return net::writeFrame(fd, b.data(), b.size());
  }

  bool unsubscribe(SymbolId s)
  {
    std::vector<uint8_t> b;
    SbeMdCodec::encode(MdUnsubscribeRequest{s}, b);
    return net::writeFrame(fd, b.data(), b.size());
  }

  bool resend(SymbolId s, uint64_t fromSeq)
  {
    std::vector<uint8_t> b;
    SbeMdCodec::encode(MdResendRequest{s, fromSeq}, b);
    return net::writeFrame(fd, b.data(), b.size());
  }

  // Next non-empty frame (an empty frame is the server's heartbeat).
  bool next(std::vector<uint8_t>& f)
  {
    while (net::readFrame(fd, f))
    {
      if (!f.empty())
      {
        return true;
      }
    }
    return false;
  }

  SbeMdCodec::Tmpl tmpl(const std::vector<uint8_t>& f) const
  {
    return static_cast<SbeMdCodec::Tmpl>(SbeMdCodec::templateId(f.data(), f.size()));
  }
};

// Read one whole SBE snapshot (Begin, body, End) into `book`; returns the
// SnapshotBegin. `expectRequired` demands the explicit "you need a snapshot"
// message in front of it.
// Instrument state a snapshot carried alongside the book (absent when the
// publisher has published none).
struct SnapshotState
{
  bool hasStatus{false};
  MdMessage status{};
  bool hasDerivatives{false};
  MdMessage derivatives{};
  size_t beforeFirstOrder{0};  // state frames seen ahead of the book body
};

bool readSnapshot(SbeClient& c, ConsumerBook& book, MdSnapshotBegin& begin,
                  bool expectRequired = false, SnapshotState* state = nullptr)
{
  std::vector<uint8_t> f;
  if (expectRequired)
  {
    if (!c.next(f) || c.tmpl(f) != SbeMdCodec::Tmpl::SnapshotRequired)
    {
      return false;
    }
  }
  if (!c.next(f) || c.tmpl(f) != SbeMdCodec::Tmpl::SnapshotBegin ||
      !SbeMdCodec::decode(f.data(), f.size(), begin))
  {
    return false;
  }
  book.clear();
  size_t got = 0;
  while (c.next(f))
  {
    if (c.tmpl(f) == SbeMdCodec::Tmpl::SnapshotEnd)
    {
      MdSnapshotEnd end{};
      return SbeMdCodec::decode(f.data(), f.size(), end) && end.lastSeq == begin.lastSeq &&
             got == begin.orderCount;
    }
    MdMessage m;
    if (!SbeMdCodec::decode(f.data(), f.size(), m))
    {
      return false;
    }
    // The instrument's current state travels in the body too, ahead of the
    // orders; it is not part of orderCount.
    if (m.type == MdType::TradingStatus || m.type == MdType::DerivativesUpdate)
    {
      if (state != nullptr)
      {
        if (m.type == MdType::TradingStatus)
        {
          state->hasStatus = true;
          state->status = m;
        }
        else
        {
          state->hasDerivatives = true;
          state->derivatives = m;
        }
        state->beforeFirstOrder += got == 0 ? 1 : 0;
      }
      continue;
    }
    book.apply(m);
    ++got;
  }
  return false;
}

// ---- FIX subscriber ----

struct FixClient
{
  int fd{-1};
  uint64_t outSeq{1};
  std::vector<uint8_t> in;

  bool open(int port, int recvTimeoutMs = 700)
  {
    fd = dialLoopback(port, recvTimeoutMs);
    return fd >= 0;
  }

  void close()
  {
    if (fd >= 0)
    {
      ::close(fd);
      fd = -1;
    }
  }
  ~FixClient() { close(); }

  bool send(const std::string& body)
  {
    const std::string msg = FixCodec::frame(body);
    return net::writeAll(fd, reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
  }

  std::string header(const char* msgType)
  {
    std::string b;
    FixMdCodec::add(b, 35, msgType);
    FixMdCodec::add(b, 34, std::to_string(outSeq++));
    FixMdCodec::add(b, 49, "CLIENT");
    FixMdCodec::add(b, 56, "VENUE");
    FixMdCodec::add(b, 52, FixMdCodec::nowStamp());
    return b;
  }

  bool logon()
  {
    std::string b = header("A");
    FixMdCodec::add(b, 98, "0");
    FixMdCodec::add(b, 108, "30");
    return send(b);
  }

  // MarketDataRequest. subType: "0" snapshot, "1" snapshot+updates, "2" unsubscribe.
  bool request(const std::string& reqId, const char* subType, const std::vector<SymbolId>& syms,
               const std::vector<const char*>& entryTypes = {"0", "1", "2"},
               const char* depth = "0")
  {
    std::string b = header("V");
    FixMdCodec::add(b, 262, reqId);
    FixMdCodec::add(b, 263, subType);
    if (depth != nullptr)
    {
      FixMdCodec::add(b, 264, depth);
    }
    FixMdCodec::add(b, 267, std::to_string(entryTypes.size()));
    for (const char* e : entryTypes)
    {
      FixMdCodec::add(b, 269, e);
    }
    FixMdCodec::add(b, 146, std::to_string(syms.size()));
    for (SymbolId s : syms)
    {
      FixMdCodec::add(b, 55, std::to_string(s));
    }
    return send(b);
  }

  // Next complete FIX message, or empty on timeout.
  std::string next()
  {
    while (true)
    {
      size_t len = 0;
      if (!in.empty())
      {
        const int st = FixMdCodec::messageLength(in.data(), in.size(), len);
        if (st < 0)
        {
          return {};
        }
        if (st == 1)
        {
          std::string msg(reinterpret_cast<const char*>(in.data()), len);
          in.erase(in.begin(), in.begin() + static_cast<long>(len));
          return msg;
        }
      }
      uint8_t chunk[4096];
      const ssize_t r = ::recv(fd, chunk, sizeof chunk, 0);
      if (r <= 0)
      {
        return {};
      }
      in.insert(in.end(), chunk, chunk + r);
    }
  }

  // Next message whose MsgType is `type`, skipping heartbeats. Empty on timeout.
  std::string nextOf(const char* type)
  {
    for (int i = 0; i < 64; ++i)
    {
      const std::string m = next();
      if (m.empty())
      {
        return {};
      }
      if (FixMdCodec::first(FixMdCodec::parseOrdered(m), 35) == type)
      {
        return m;
      }
    }
    return {};
  }
};

bool hasField(const std::string& msg, const std::string& field)
{
  const std::string needle = std::string(1, FixCodec::SOH) + field + FixCodec::SOH;
  return msg.find(needle) != std::string::npos;
}

MdDistributionConfig testConfig()
{
  MdDistributionConfig c;
  c.readTimeoutMs = 40;
  c.idleTimeoutMs = 60000;  // the liveness policy has its own case
  c.heartbeatMs = 60000;
  return c;
}

// A subscriber that joins after the market has been trading sees an atomic
// snapshot and then the increments that follow it, and converges on the book
// of a consumer that watched from the very first message. The subscribe is
// deliberately raced against live traffic: orders are submitted while the
// snapshot is being taken.
void test_subscribe_midstream()
{
  std::printf("test_subscribe_midstream\n");
  MdCounters counters;
  ConsumerBook refBook;
  MdDistributionServer dist(SymbolScales{}, &counters, testConfig());

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          {
                             refBook.apply(m);
                             dist.publish(m); },
                                                          px(0.01), SYM);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  // Phase A: nobody is listening yet.
  for (int i = 1; i <= 5; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
    eng.submit(limit(static_cast<OrderId>(5 + i), Side::BUY, 100 - i, i));
  }
  eng.submit(limit(11, Side::BUY, 101, 0.5, 2));  // partial fill against id 1
  const uint64_t beforeJoin = md.seq();
  CHECK(beforeJoin >= 11);

  SbeClient c;
  CHECK(c.open(dist.port()));
  CHECK(c.subscribe(SYM));

  // Phase B: the market keeps moving while the snapshot is being served.
  eng.submit(CancelOrder{2, SYM, {}, 1});
  eng.submit(ModifyOrder{3, SYM, {}, px(106), qty(2), 1});
  eng.submit(limit(12, Side::SELL, 107, 3));
  eng.submit(limit(13, Side::BUY, 94, 2));
  eng.submit(limit(14, Side::BUY, 103, 10, 2));  // sweeps the 101 remainder, rests at 103
  const uint64_t target = md.seq();
  CHECK(target > beforeJoin);

  ConsumerBook joined;
  MdSnapshotBegin begin{};
  CHECK(readSnapshot(c, joined, begin));
  CHECK(begin.epoch == md.epoch());
  CHECK(begin.lastSeq >= beforeJoin);

  uint64_t applied = begin.lastSeq;
  std::vector<uint8_t> f;
  while (applied < target && c.next(f))
  {
    MdMessage m;
    CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
    CHECK(m.seq == applied + 1);  // strictly in order, no hole across the handover
    CHECK(m.epoch == md.epoch());
    joined.apply(m);
    applied = m.seq;
  }
  CHECK(applied == target);
  CHECK(sameBook(joined, refBook));
  CHECK(counters.snapshotsServed.load() == 1);
  CHECK(counters.subscribers.load() == 1);

  c.close();
  dist.stop();
}

// A subscriber that stops reading fills its bounded queue and is dropped; a
// healthy subscriber alongside it keeps receiving, and the publishing thread
// never waits on either socket.
void test_slow_consumer_disconnected()
{
  std::printf("test_slow_consumer_disconnected\n");
  MdCounters counters;
  ConsumerBook refBook;
  MdDistributionConfig dcfg = testConfig();
  dcfg.queueCapacity = 512;
  dcfg.pendingCapacity = 512;
  dcfg.sendBufferBytes = 4096;  // do not let the kernel hide the backlog
  MdDistributionServer dist(SymbolScales{}, &counters, dcfg);

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          {
                             refBook.apply(m);
                             dist.publish(m); },
                                                          px(0.01), SYM, 0, /*resendCapacity*/ 1u << 16);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  SbeClient slow;
  SbeClient healthy;
  CHECK(slow.open(dist.port(), 700, /*recvBuf*/ 2048));
  CHECK(healthy.open(dist.port(), 700));
  CHECK(slow.subscribe(SYM));
  CHECK(healthy.subscribe(SYM));

  // Let both subscriptions arm before the flood.
  ConsumerBook healthyBook;
  MdSnapshotBegin begin{};
  CHECK(readSnapshot(healthy, healthyBook, begin));

  // The healthy subscriber drains continuously, exactly as a real consumer
  // would; the slow one never reads a byte.
  std::atomic<uint64_t> applied{begin.lastSeq};
  std::atomic<bool> stopReader{false};
  std::thread reader(
      [&]
      {
        std::vector<uint8_t> f;
        while (!stopReader.load(std::memory_order_relaxed))
        {
          if (!healthy.next(f))
          {
            continue;  // read timeout tick
          }
          MdMessage m;
          if (!SbeMdCodec::decode(f.data(), f.size(), m))
          {
            continue;
          }
          healthyBook.apply(m);
          applied.store(m.seq, std::memory_order_relaxed);
        }
      });

  // Publish until the queue verdict lands, timing the worst single publish:
  // the matching thread must never be parked on the wedged socket.
  uint64_t worstNs = 0;
  OrderId id = 1;
  for (int i = 0; i < 20000 && counters.slowConsumerDisconnects.load() == 0; ++i)
  {
    const double price = 90.0 + static_cast<double>(i % 20) * 0.01;
    const auto t0 = std::chrono::steady_clock::now();
    eng.submit(limit(id++, Side::BUY, price, 1));
    const uint64_t ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    worstNs = ns > worstNs ? ns : worstNs;
    if (i % 8 == 7)
    {
      // Pace the flood so the test measures the POLICY, not this machine's
      // ability to outrun a single-threaded reader: the slow subscriber is
      // slow because it never reads, not because the feed is faster than a
      // socket. The healthy reader keeps up at any rate a real one would.
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  CHECK(counters.slowConsumerDisconnects.load() >= 1);
  CHECK(worstNs < 500'000'000);  // no submit ever waited on the wedged socket

  // The healthy subscriber is untouched by its neighbour's fate and stays in
  // step with the reference consumer.
  const uint64_t target = md.seq();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (applied.load() < target && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  stopReader.store(true);
  reader.join();
  CHECK(applied.load() == target);
  CHECK(sameBook(healthyBook, refBook));

  // The dropped one is the slow one: whatever the kernel had already buffered
  // for it still reads out, and then the connection is simply gone.
  std::vector<uint8_t> f;
  bool slowClosed = false;
  for (int i = 0; i < 100000; ++i)
  {
    if (!slow.next(f))
    {
      slowClosed = true;
      break;
    }
  }
  CHECK(slowClosed);
  const auto settle = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (dist.subscriberCount() > 1 && std::chrono::steady_clock::now() < settle)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(dist.subscriberCount() == 1);

  slow.close();
  healthy.close();
  dist.stop();
}

// A gap inside the retained ring is replayed on the same connection; a gap
// older than the ring is answered with the explicit "you need a snapshot"
// followed by the book itself.
void test_resend_and_snapshot_required()
{
  std::printf("test_resend_and_snapshot_required\n");
  MdCounters counters;
  ConsumerBook refBook;
  MdDistributionServer dist(SymbolScales{}, &counters, testConfig());

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          {
                             refBook.apply(m);
                             dist.publish(m); },
                                                          px(0.01), SYM, /*epoch*/ 0, /*resendCapacity*/ 16);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  for (int i = 1; i <= 6; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
  }

  SbeClient c;
  CHECK(c.open(dist.port()));
  CHECK(c.subscribe(SYM));
  ConsumerBook book;
  MdSnapshotBegin begin{};
  CHECK(readSnapshot(c, book, begin));
  const uint64_t joinedAt = begin.lastSeq;

  // A few more increments, all comfortably inside the 16-deep ring.
  for (int i = 7; i <= 10; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i % 5 + 1, i));
  }
  const uint64_t head = md.seq();
  std::vector<uint8_t> f;
  uint64_t applied = joinedAt;
  while (applied < head && c.next(f))
  {
    MdMessage m;
    CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
    applied = m.seq;
  }
  CHECK(applied == head);

  // Ask for a tail we already have: the ring serves it, byte for byte.
  const uint64_t from = head - 2;
  CHECK(c.resend(SYM, from));
  uint64_t seen = from - 1;
  for (uint64_t k = from; k <= head; ++k)
  {
    CHECK(c.next(f));
    MdMessage m;
    CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
    CHECK(m.seq == seen + 1);
    seen = m.seq;
  }
  CHECK(seen == head);
  CHECK(counters.resendServed.load() >= 1);

  // Push the ring past seq 1, then ask for something that has been trimmed.
  for (int i = 11; i <= 40; ++i)
  {
    eng.submit(limit(static_cast<OrderId>(i), Side::BUY, 90 + i % 5, 1));
  }
  while (c.next(f))
  {
    MdMessage m;
    if (!SbeMdCodec::decode(f.data(), f.size(), m) || m.seq >= md.seq())
    {
      break;
    }
  }
  const uint64_t snapshotsBefore = counters.snapshotsServed.load();
  CHECK(c.resend(SYM, 1));
  ConsumerBook rebuilt;
  MdSnapshotBegin again{};
  CHECK(readSnapshot(c, rebuilt, again, /*expectRequired*/ true));
  CHECK(again.epoch == md.epoch());
  CHECK(counters.snapshotsServed.load() == snapshotsBefore + 1);

  // The rebuilt book plus whatever follows equals the reference.
  applied = again.lastSeq;
  const uint64_t target = md.seq();
  while (applied < target && c.next(f))
  {
    MdMessage m;
    if (!SbeMdCodec::decode(f.data(), f.size(), m))
    {
      continue;
    }
    if (m.seq <= applied)
    {
      continue;  // an in-flight duplicate from before the re-snapshot
    }
    rebuilt.apply(m);
    applied = m.seq;
  }
  CHECK(sameBook(rebuilt, refBook));

  // An unknown symbol is refused outright, with no subscription left behind.
  CHECK(c.subscribe(OTHER));
  CHECK(c.next(f));
  CHECK(c.tmpl(f) == SbeMdCodec::Tmpl::SubscribeReject);
  MdSubscribeReject rej{};
  CHECK(SbeMdCodec::decode(f.data(), f.size(), rej));
  CHECK(rej.symbol == OTHER);
  CHECK(rej.reason == MdSubscribeRejectReason::UnknownSymbol);
  CHECK(counters.subscribeRejects.load() == 1);

  c.close();
  dist.stop();
}

// A restarted publisher mints a new epoch and starts over at seq=1. The
// subscriber must SEE that -- not have the restarted stream filtered out as
// stale by a delivery position left over from the previous lifetime -- and
// re-snapshot.
void test_publisher_restart_epoch()
{
  std::printf("test_publisher_restart_epoch\n");
  MdCounters counters;
  MdDistributionServer dist(SymbolScales{}, &counters, testConfig());
  CHECK(dist.start(0) > 0);

  ConsumerBook refBook;
  auto sink = [&](const MdMessage& m)
  {
    refBook.apply(m);
    dist.publish(m);
  };

  auto firstHolder = std::make_unique<MarketDataPublisher<>>(sink, px(0.01), SYM, /*epoch*/ 1111);
  auto& first = *firstHolder;
  MatchingEngine<MatchingBook> eng1(cfg(), [&](const OutboundEvent& e)
                                    { first.onEvent(e, eng1.engineTimeNs()); });
  dist.addPublisher(first);
  for (int i = 1; i <= 8; ++i)
  {
    eng1.submit(limit(static_cast<OrderId>(i), Side::SELL, 100 + i, i));
  }

  SbeClient c;
  CHECK(c.open(dist.port()));
  CHECK(c.subscribe(SYM));
  ConsumerBook book;
  MdSnapshotBegin begin{};
  CHECK(readSnapshot(c, book, begin));
  CHECK(begin.epoch == 1111);

  std::vector<uint8_t> f;
  uint64_t applied = begin.lastSeq;
  const uint64_t head = first.seq();
  while (applied < head && c.next(f))
  {
    MdMessage m;
    CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
    applied = m.seq;
  }

  // Restart: a fresh publisher for the same symbol, new epoch, seq back to 1.
  refBook.clear();
  auto secondHolder = std::make_unique<MarketDataPublisher<>>(sink, px(0.01), SYM, /*epoch*/ 2222);
  auto& second = *secondHolder;
  MatchingEngine<MatchingBook> eng2(cfg(), [&](const OutboundEvent& e)
                                    { second.onEvent(e, eng2.engineTimeNs()); });
  dist.addPublisher(second);
  eng2.submit(limit(101, Side::BUY, 95, 4));

  CHECK(c.next(f));
  MdMessage m;
  CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
  CHECK(m.epoch == 2222);  // the restarted stream is delivered, not swallowed
  CHECK(m.seq == 1);       // even though the old position was well past it

  // Seeing the epoch change, the consumer re-snapshots.
  CHECK(c.subscribe(SYM));
  ConsumerBook rebuilt;
  MdSnapshotBegin after{};
  CHECK(readSnapshot(c, rebuilt, after));
  CHECK(after.epoch == 2222);
  CHECK(after.lastSeq >= 1);

  eng2.submit(limit(102, Side::SELL, 120, 2));
  applied = after.lastSeq;
  const uint64_t target = second.seq();
  while (applied < target && c.next(f))
  {
    MdMessage inc;
    if (!SbeMdCodec::decode(f.data(), f.size(), inc) || inc.seq <= applied)
    {
      continue;
    }
    rebuilt.apply(inc);
    applied = inc.seq;
  }
  CHECK(applied == target);
  CHECK(sameBook(rebuilt, refBook));

  c.close();
  dist.stop();
}

// FIX round trip: Logon, MarketDataRequest, full refresh, incrementals,
// unsubscribe, and a reject for a symbol the venue does not publish. Prices
// and sizes print exactly, as they do on the order-entry side.
void test_fix_market_data()
{
  std::printf("test_fix_market_data\n");
  MdCounters counters;
  MdDistributionServer dist(SymbolScales{}, &counters, testConfig());

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          { dist.publish(m); }, px(0.01), SYM);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  eng.submit(limit(1, Side::SELL, 100.25, 1.5));
  eng.submit(limit(2, Side::BUY, 99.75, 2));

  FixClient c;
  CHECK(c.open(dist.port()));
  CHECK(c.logon());
  const std::string logon = c.nextOf("A");
  CHECK(!logon.empty());
  CHECK(hasField(logon, "49=VENUE"));
  CHECK(hasField(logon, "56=CLIENT"));

  // 263=1: snapshot plus updates.
  CHECK(c.request("REQ-1", "1", {SYM}));
  const std::string refresh = c.nextOf("W");
  CHECK(!refresh.empty());
  CHECK(hasField(refresh, "262=REQ-1"));
  CHECK(hasField(refresh, "55=1"));
  CHECK(hasField(refresh, "268=2"));
  CHECK(hasField(refresh, "269=1"));       // the resting offer
  CHECK(hasField(refresh, "270=100.25"));  // exact decimal, never 100.250000
  CHECK(hasField(refresh, "271=1.5"));
  CHECK(hasField(refresh, "269=0"));  // the resting bid
  CHECK(hasField(refresh, "270=99.75"));
  CHECK(hasField(refresh, "278=1"));  // order-level entry ids

  // A new resting order arrives as an incremental with MDUpdateAction New.
  eng.submit(limit(3, Side::SELL, 101.5, 4.25));
  const std::string add = c.nextOf("X");
  CHECK(!add.empty());
  CHECK(hasField(add, "262=REQ-1"));
  CHECK(hasField(add, "268=1"));
  CHECK(hasField(add, "279=0"));  // New
  CHECK(hasField(add, "269=1"));  // Offer
  CHECK(hasField(add, "55=1"));
  CHECK(hasField(add, "270=101.5"));
  CHECK(hasField(add, "271=4.25"));
  CHECK(hasField(add, "278=3"));

  // A cancel arrives as MDUpdateAction Delete.
  eng.submit(CancelOrder{3, SYM, {}, 1});
  const std::string del = c.nextOf("X");
  CHECK(!del.empty());
  CHECK(hasField(del, "279=2"));  // Delete
  CHECK(hasField(del, "278=3"));

  // A trade prints as an MDEntryType Trade entry.
  eng.submit(limit(4, Side::BUY, 100.25, 0.5, 2));
  bool sawTrade = false;
  for (int i = 0; i < 8 && !sawTrade; ++i)
  {
    const std::string x = c.nextOf("X");
    if (x.empty())
    {
      break;
    }
    sawTrade = hasField(x, "269=2") && hasField(x, "270=100.25");
  }
  CHECK(sawTrade);

  // 263=2 unsubscribes: the stream stops.
  CHECK(c.request("REQ-1", "2", {SYM}));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  while (!c.next().empty())
  {
  }
  eng.submit(limit(5, Side::BUY, 98, 1));
  eng.submit(limit(6, Side::BUY, 97, 1));
  CHECK(c.nextOf("X").empty());  // nothing further arrives

  // A symbol the venue does not publish is rejected, with a reason.
  CHECK(c.request("REQ-2", "1", {OTHER}));
  const std::string reject = c.nextOf("Y");
  CHECK(!reject.empty());
  CHECK(hasField(reject, "262=REQ-2"));
  CHECK(hasField(reject, "281=0"));  // unknown symbol

  // An unsupported request type is rejected before it reaches the feed.
  CHECK(c.request("REQ-3", "9", {SYM}));
  const std::string bad = c.nextOf("Y");
  CHECK(!bad.empty());
  CHECK(hasField(bad, "281=4"));  // unsupported SubscriptionRequestType

  // Partial depth is not something the feed can honestly serve.
  CHECK(c.request("REQ-4", "1", {SYM}, {"0", "1"}, "5"));
  const std::string depth = c.nextOf("Y");
  CHECK(!depth.empty());
  CHECK(hasField(depth, "281=5"));

  c.close();
  dist.stop();
}

// One server, one port, two encodings at the same time: the first byte of the
// connection picks the encoder and the distribution logic is the same for both.
void test_both_encodings_one_server()
{
  std::printf("test_both_encodings_one_server\n");
  MdCounters counters;
  MdDistributionServer dist(SymbolScales{}, &counters, testConfig());

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          { dist.publish(m); }, px(0.01), SYM);
  auto& md = *mdHolder;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  eng.submit(limit(1, Side::SELL, 105, 3));

  SbeClient binary;
  FixClient text;
  CHECK(binary.open(dist.port()));
  CHECK(text.open(dist.port()));
  CHECK(binary.subscribe(SYM));
  CHECK(text.logon());
  CHECK(!text.nextOf("A").empty());
  CHECK(text.request("BOTH", "1", {SYM}));

  ConsumerBook book;
  MdSnapshotBegin begin{};
  CHECK(readSnapshot(binary, book, begin));
  CHECK(begin.orderCount == 1);
  const std::string refresh = text.nextOf("W");
  CHECK(!refresh.empty());
  CHECK(hasField(refresh, "268=1"));
  CHECK(hasField(refresh, "270=105"));

  CHECK(counters.subscribers.load() == 2);

  // The same increment reaches both, each in its own encoding.
  eng.submit(limit(2, Side::BUY, 95.5, 7));
  std::vector<uint8_t> f;
  CHECK(binary.next(f));
  MdMessage m;
  CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
  CHECK(m.type == MdType::AddOrder);
  CHECK(m.id == 2);
  CHECK(m.price.raw() == px(95.5).raw());

  const std::string inc = text.nextOf("X");
  CHECK(!inc.empty());
  CHECK(hasField(inc, "278=2"));
  CHECK(hasField(inc, "270=95.5"));
  CHECK(hasField(inc, "271=7"));

  binary.close();
  text.close();
  dist.stop();
}

// A subscriber that goes silent is not kept forever: the liveness policy is
// the gateways' -- no inbound traffic within the idle window, connection gone.
void test_idle_subscriber_dropped()
{
  std::printf("test_idle_subscriber_dropped\n");
  MdCounters counters;
  MdDistributionConfig dcfg = testConfig();
  dcfg.idleTimeoutMs = 200;
  dcfg.heartbeatMs = 60000;
  MdDistributionServer dist(SymbolScales{}, &counters, dcfg);

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          { dist.publish(m); }, px(0.01), SYM);
  auto& md = *mdHolder;
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  SbeClient c;
  CHECK(c.open(dist.port(), 1500));
  CHECK(c.subscribe(SYM));
  ConsumerBook book;
  MdSnapshotBegin begin{};
  CHECK(readSnapshot(c, book, begin));

  std::vector<uint8_t> f;
  CHECK(!c.next(f));  // the server closed: read returns EOF, not a frame
  CHECK(counters.idleDisconnects.load() >= 1);
  CHECK(dist.subscriberCount() == 0);

  c.close();
  dist.stop();
}

// Trading status and the derivatives layer travel over the unicast channel
// like any other message -- live, and inside the snapshot a late joiner gets.
// A subscriber that connects into a halted instrument must be told it is
// halted; one holding a perp must get a mark to value it with.
void test_status_and_derivatives_over_unicast()
{
  std::printf("test_status_and_derivatives_over_unicast\n");
  MdDistributionServer dist(SymbolScales{}, nullptr, testConfig());

  auto mdHolder = std::make_unique<MarketDataPublisher<>>([&](const MdMessage& m)
                                                          { dist.publish(m); }, px(0.01), SYM);
  auto& md = *mdHolder;
  SymbolConfig c = cfg();
  c.fundingIntervalNs = DurationNs{8'000'000'000LL};
  MatchingEngine<MatchingBook> eng(c, [&](const OutboundEvent& e)
                                   { md.onEvent(e, eng.engineTimeNs()); });
  dist.addPublisher(md);
  CHECK(dist.start(0) > 0);

  eng.submit(limit(1, Side::SELL, 100, 5), 1'000);
  eng.submit(InboundCommand{SetMark{SYM, {}, px(100)}}, 2'000);
  eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 3'000);

  // Late joiner: the snapshot leads with the state, then the book.
  SbeClient joiner;
  CHECK(joiner.open(dist.port()));
  CHECK(joiner.subscribe(SYM));
  ConsumerBook book;
  MdSnapshotBegin begin{};
  SnapshotState state;
  CHECK(readSnapshot(joiner, book, begin, /*expectRequired*/ false, &state));
  CHECK(state.hasStatus);
  CHECK(state.status.status == TradingStatus::Halted);
  CHECK(state.status.engineTsNs == 3'000);
  CHECK(state.hasDerivatives);
  CHECK(state.derivatives.price == px(100));
  CHECK(state.derivatives.nextFundingNs == 8'000'000'000LL);
  CHECK(state.beforeFirstOrder == 2);  // both ahead of the book body
  CHECK(begin.orderCount == 1);

  // Live: the resume and a new mark reach the same subscriber as increments.
  eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Resume}}, 4'000);
  eng.submit(InboundCommand{SetMark{SYM, {}, px(101)}}, 5'000);

  bool sawResume = false;
  bool sawMark = false;
  std::vector<uint8_t> f;
  while ((!sawResume || !sawMark) && joiner.next(f))
  {
    MdMessage m;
    CHECK(SbeMdCodec::decode(f.data(), f.size(), m));
    CHECK(m.engineTsNs != 0 && m.sendTsNs != 0);
    if (m.type == MdType::TradingStatus && m.status == TradingStatus::Trading)
    {
      sawResume = true;
    }
    if (m.type == MdType::DerivativesUpdate && m.price == px(101))
    {
      sawMark = true;
    }
  }
  CHECK(sawResume);
  CHECK(sawMark);

  joiner.close();
  dist.stop();
}

}  // namespace

TEST(MdDistribution, EngineSuite)
{
  test_status_and_derivatives_over_unicast();
  test_subscribe_midstream();
  test_slow_consumer_disconnected();
  test_resend_and_snapshot_required();
  test_publisher_restart_epoch();
  test_fix_market_data();
  test_both_encodings_one_server();
  test_idle_subscriber_dropped();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

// ---- where a subscription starts, and what a second request does to it ----

namespace
{
// One instrument, one publisher and the server in front of it.
struct LiveFeed
{
  MdCounters counters;
  ConsumerBook reference;  // a consumer that watched from the first message
  MdDistributionServer dist{SymbolScales{}, &counters, testConfig()};
  std::unique_ptr<MarketDataPublisher<>> md;
  std::unique_ptr<MatchingEngine<MatchingBook>> eng;
  OrderId nextId{1};

  explicit LiveFeed(uint64_t epoch = 1111)
  {
    restart(epoch);
    dist.start(0);
  }

  // The server reads from the publisher until it stops.
  ~LiveFeed() { dist.stop(); }

  // A fresh engine and a fresh publisher: a new epoch, numbers from 1 again.
  void restart(uint64_t epoch)
  {
    eng.reset();
    reference.clear();
    auto fresh = std::make_unique<MarketDataPublisher<>>(
        [this](const MdMessage& m)
        {
          reference.apply(m);
          dist.publish(m);
        },
        px(0.01), SYM, epoch);
    dist.addPublisher(*fresh);
    md = std::move(fresh);
    eng = std::make_unique<MatchingEngine<MatchingBook>>(
        cfg(), [this](const OutboundEvent& e)
        { md->onEvent(e, eng->engineTimeNs()); });
  }

  // One resting order is one message.
  void rest(int n)
  {
    for (int i = 0; i < n; ++i)
    {
      const OrderId id = nextId++;
      const bool sell = id % 2 != 0;
      const double off = 1 + static_cast<double>(id % 20);
      eng->submit(limit(id, sell ? Side::SELL : Side::BUY, sell ? 100 + off : 100 - off, 1));
    }
  }
};

// What a binary subscriber read: whole books, and numbered increments apart
// from them (the records of a book carry no number).
struct Received
{
  size_t books{0};
  size_t bookRequired{0};
  std::vector<MdMessage> increments;
};

// Reads until `books` books and an increment numbered `head` have arrived, or
// until the feed goes quiet.
Received readUntil(SbeClient& c, size_t books, uint64_t head)
{
  Received r;
  std::vector<uint8_t> f;
  while ((r.books < books || r.increments.empty() || r.increments.back().seq < head) && c.next(f))
  {
    if (c.tmpl(f) == SbeMdCodec::Tmpl::SnapshotRequired)
    {
      ++r.bookRequired;
    }
    else if (c.tmpl(f) == SbeMdCodec::Tmpl::SnapshotEnd)
    {
      ++r.books;
    }
    MdMessage m;
    if (SbeMdCodec::decode(f.data(), f.size(), m) && m.seq != 0)
    {
      r.increments.push_back(m);
    }
  }
  return r;
}

bool waitFor(const std::atomic<uint64_t>& counter, uint64_t value)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (counter.load() < value && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return counter.load() >= value;
}

// The answer to a number the feed has not reached: the book, said to be one,
// and the stream behind it.
void expectBookThenStream(LiveFeed& feed, SbeClient& c)
{
  const uint64_t head = feed.md->seq();
  ConsumerBook book;
  MdSnapshotBegin begin{};
  ASSERT_TRUE(readSnapshot(c, book, begin, /*expectRequired*/ true)) << "no book was sent";
  EXPECT_EQ(begin.epoch, feed.md->epoch());
  EXPECT_EQ(begin.lastSeq, head);

  feed.rest(3);
  const Received r = readUntil(c, 0, head + 3);
  ASSERT_EQ(r.increments.size(), 3u);
  for (size_t i = 0; i < r.increments.size(); ++i)
  {
    EXPECT_EQ(r.increments[i].seq, head + 1 + i);
    book.apply(r.increments[i]);
  }
  EXPECT_TRUE(sameBook(book, feed.reference));
}
}  // namespace

// A consumer that reconnects with a number kept from before a restart asks for
// one the feed will not reach for a long time. Nothing it holds is of use, so
// it gets the book.
TEST(MdSubscriptionStart, ANumberTheFeedHasNotReachedIsAnsweredWithTheBook)
{
  for (const uint64_t ahead : {uint64_t{2}, uint64_t{4990}})
  {
    SCOPED_TRACE(ahead);
    LiveFeed feed;
    feed.rest(10);
    SbeClient c;
    ASSERT_TRUE(c.open(feed.dist.port()));
    ASSERT_TRUE(c.subscribe(SYM, feed.md->seq() + ahead));
    expectBookThenStream(feed, c);
  }
}

TEST(MdSubscriptionStart, AResendFromANumberNotReachedDoesNotSilenceTheStream)
{
  LiveFeed feed;
  feed.rest(10);
  SbeClient c;
  ASSERT_TRUE(c.open(feed.dist.port()));
  ASSERT_TRUE(c.subscribe(SYM));
  ConsumerBook book;
  MdSnapshotBegin begin{};
  ASSERT_TRUE(readSnapshot(c, book, begin));
  ASSERT_TRUE(c.resend(SYM, 5000));
  expectBookThenStream(feed, c);
}

// The next number is an ordinary place to go on from: nothing was missed, so
// there is no book to send.
TEST(MdSubscriptionStart, TheNextNumberGoesOnWithoutABook)
{
  LiveFeed feed;
  feed.rest(10);
  SbeClient c;
  ASSERT_TRUE(c.open(feed.dist.port()));
  ASSERT_TRUE(c.subscribe(SYM, 11));
  ASSERT_TRUE(waitFor(feed.counters.resendServed, 1));
  feed.rest(2);
  const Received r = readUntil(c, 0, 12);
  ASSERT_EQ(r.increments.size(), 2u);
  EXPECT_EQ(r.increments[0].seq, 11u);
  EXPECT_EQ(r.increments[1].seq, 12u);
  EXPECT_EQ(r.books, 0u);
  EXPECT_EQ(feed.counters.snapshotsServed.load(), 0u);
}

// The same place, and the venue restarts before it sends anything: the first
// message of the new run has a low number and has to get through, or the
// subscriber never learns that there was a restart.
TEST(MdSubscriptionStart, ARestartBeforeTheFirstMessageIsSeen)
{
  LiveFeed feed;
  feed.rest(10);
  SbeClient c;
  ASSERT_TRUE(c.open(feed.dist.port()));
  ASSERT_TRUE(c.subscribe(SYM, 11));
  ASSERT_TRUE(waitFor(feed.counters.resendServed, 1));
  feed.restart(2222);
  feed.rest(1);
  const Received r = readUntil(c, 0, 1);
  ASSERT_FALSE(r.increments.empty()) << "the new run is not delivered";
  EXPECT_EQ(r.increments[0].epoch, 2222u);
  EXPECT_EQ(r.increments[0].seq, 1u);
}

// A book on its own is how a consumer checks the one it keeps. It must not
// cost it the stream, nor a single message of it, however the requests fall
// between the updates.
TEST(MdOneOffBook, TheLiveSubscriptionGoesOnWithoutAHole)
{
  LiveFeed feed;
  feed.rest(5);
  SbeClient c;
  ASSERT_TRUE(c.open(feed.dist.port()));
  ASSERT_TRUE(c.subscribe(SYM));
  ConsumerBook book;
  MdSnapshotBegin begin{};
  ASSERT_TRUE(readSnapshot(c, book, begin));

  constexpr size_t kBooks = 20;
  for (size_t i = 0; i < kBooks; ++i)
  {
    feed.rest(3);
    // The number changes nothing: what is asked for is the book.
    ASSERT_TRUE(c.subscribe(SYM, i % 2, /*snapshotOnly*/ true));
    feed.rest(3);
  }
  ASSERT_TRUE(waitFor(feed.counters.snapshotsServed, 1 + kBooks));
  feed.rest(1);

  const Received r = readUntil(c, kBooks, feed.md->seq());
  EXPECT_EQ(r.books, kBooks);
  uint64_t expected = begin.lastSeq + 1;
  for (const MdMessage& m : r.increments)
  {
    ASSERT_EQ(m.seq, expected) << "a message is missing, repeated or out of order";
    ++expected;
    book.apply(m);
  }
  EXPECT_EQ(expected, feed.md->seq() + 1);
  EXPECT_TRUE(sameBook(book, feed.reference));
}

// The same over FIX, where the two requests have names. The one-off request
// takes one side only; the subscription keeps its own name and both sides.
TEST(MdOneOffBook, AFixSubscriptionKeepsItsNameAndItsSides)
{
  LiveFeed feed;
  feed.eng->submit(limit(1, Side::SELL, 101, 1));
  feed.eng->submit(limit(2, Side::BUY, 99, 1));
  FixClient c;
  ASSERT_TRUE(c.open(feed.dist.port()));
  ASSERT_TRUE(c.logon());
  ASSERT_FALSE(c.nextOf("A").empty());
  ASSERT_TRUE(c.request("LIVE", "1", {SYM}));
  ASSERT_FALSE(c.nextOf("W").empty());

  ASSERT_TRUE(c.request("ONCE", "0", {SYM}, {"0"}));
  const std::string once = c.nextOf("W");
  ASSERT_FALSE(once.empty());
  EXPECT_TRUE(hasField(once, "262=ONCE"));
  EXPECT_TRUE(hasField(once, "268=1"));  // the bid alone
  EXPECT_TRUE(hasField(once, "278=2"));

  feed.eng->submit(limit(3, Side::SELL, 102, 4));
  const std::string update = c.nextOf("X");
  ASSERT_FALSE(update.empty()) << "the subscription went silent";
  EXPECT_TRUE(hasField(update, "262=LIVE"));
  EXPECT_TRUE(hasField(update, "269=1"));
  EXPECT_TRUE(hasField(update, "278=3"));
}

TEST(MdOneOffBook, AloneItLeavesNoStreamBehind)
{
  // With the number of a message that could be sent again, and of one that the
  // feed has not reached, the answer is the same.
  for (const uint64_t from : {uint64_t{0}, uint64_t{2}, uint64_t{5000}})
  {
    SCOPED_TRACE(from);
    LiveFeed feed;
    feed.rest(4);
    SbeClient c;
    ASSERT_TRUE(c.open(feed.dist.port()));
    ASSERT_TRUE(c.subscribe(SYM, from, /*snapshotOnly*/ true));
    ConsumerBook book;
    MdSnapshotBegin begin{};
    ASSERT_TRUE(readSnapshot(c, book, begin));
    EXPECT_TRUE(sameBook(book, feed.reference));
    feed.rest(2);
    std::vector<uint8_t> f;
    EXPECT_FALSE(c.next(f));
  }
}

// ---- a book taken while the feed moves, or the venue restarts ----

namespace lrvx::venue
{
// A publisher that is read through the test: what has to come right before a
// read, or right after it, is done there, on the thread that reads. Nobody has
// a ladder of one level, so that number is free for it.
template <>
class MarketDataPublisher<1>
{
  template <typename Read>
  auto watched(const Read& read) const
  {
    if (before)
    {
      before();
    }
    auto result = read();
    if (after)
    {
      after();
    }
    return result;
  }

 public:
  std::function<void()> before;
  std::function<void()> after;

  explicit MarketDataPublisher(const MarketDataPublisher<>& real) : real_(real) {}

  SymbolId symbol() const { return real_.symbol(); }
  uint64_t epoch() const { return real_.epoch(); }

  MdSnapshot snapshotAtomic() const
  {
    return watched([this]
                   { return real_.snapshotAtomic(); });
  }

  std::optional<std::vector<MdMessage>> resendFrom(uint64_t fromSeq) const
  {
    return watched([this, fromSeq]
                   { return real_.resendFrom(fromSeq); });
  }

 private:
  const MarketDataPublisher<>& real_;
};
}  // namespace lrvx::venue

namespace
{
using WatchedReads = MarketDataPublisher<1>;

// No wait below is longer, and one that takes this long fails its test.
constexpr std::chrono::seconds kLongest{10};
constexpr int kLongestMs = 10'000;

// Counted on one thread and waited for on another.
class Tally
{
 public:
  void add()
  {
    {
      std::lock_guard<std::mutex> lk(m_);
      ++n_;
    }
    cv_.notify_all();
  }

  uint64_t count() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return n_;
  }

  bool reach(uint64_t n)
  {
    std::unique_lock<std::mutex> lk(m_);
    return cv_.wait_for(lk, kLongest, [&]
                        { return over_ || n_ >= n; });
  }

  // Nobody waits here any longer.
  void over()
  {
    {
      std::lock_guard<std::mutex> lk(m_);
      over_ = true;
    }
    cv_.notify_all();
  }

 private:
  mutable std::mutex m_;
  std::condition_variable cv_;
  uint64_t n_{0};
  bool over_{false};
};

// What the server is doing, and a place to stop it at.
struct Watch
{
  Tally requests;                      // requests for a book it has read
  Tally books;                         // books it has begun to write
  std::atomic<bool> holdBooks{false};  // it stops at each of them
  Tally held;                          // stopped, until `go`
  Tally go;
  std::function<void(const MdMessage&)> update;  // called with each update it writes

  void hold()
  {
    held.add();
    EXPECT_TRUE(go.reach(1)) << "nobody let it go on";
  }
};

// The server's own encoding with a watch on it.
class WatchedEncoder final : public MdEncoder
{
 public:
  WatchedEncoder(std::unique_ptr<MdEncoder> inner, Watch& watch)
      : inner_(std::move(inner)), watch_(watch)
  {
  }

  const char* name() const noexcept override { return inner_->name(); }

  Parse parse(const uint8_t* in, size_t n, size_t& consumed, std::vector<MdRequest>& out,
              std::vector<uint8_t>& reply) override
  {
    const Parse result = inner_->parse(in, n, consumed, out, reply);
    for (const MdRequest& r : out)
    {
      if (r.kind == MdRequestKind::Subscribe)
      {
        watch_.requests.add();
      }
    }
    return result;
  }

  void snapshot(SymbolId symbol, const MdSnapshot& snap, std::vector<uint8_t>& out) override
  {
    watch_.books.add();
    if (watch_.holdBooks)
    {
      watch_.hold();
    }
    inner_->snapshot(symbol, snap, out);
  }

  void increment(const MdMessage& m, std::vector<uint8_t>& out) override
  {
    if (watch_.update)
    {
      watch_.update(m);
    }
    inner_->increment(m, out);
  }

  void snapshotRequired(SymbolId symbol, uint64_t epoch, uint64_t lastSeq,
                        std::vector<uint8_t>& out) override
  {
    inner_->snapshotRequired(symbol, epoch, lastSeq, out);
  }

  void reject(SymbolId symbol, MdRejectReason reason, std::vector<uint8_t>& out) override
  {
    inner_->reject(symbol, reason, out);
  }

  void heartbeat(std::vector<uint8_t>& out) override { inner_->heartbeat(out); }

 private:
  std::unique_ptr<MdEncoder> inner_;
  Watch& watch_;
};

// One run of the venue: an engine and a publisher with its own epoch.
struct EngineRun
{
  ConsumerBook reference;                       // a consumer that watched from the first message
  std::function<void(const MdMessage&)> ahead;  // called in the publisher, before the server is
  std::unique_ptr<MarketDataPublisher<>> md;
  std::unique_ptr<MatchingEngine<MatchingBook>> eng;
  OrderId nextId;

  EngineRun(MdDistributionServer& dist, uint64_t epoch, OrderId firstId)
      : nextId(firstId)
  {
    md = std::make_unique<MarketDataPublisher<>>(
        [this, &dist](const MdMessage& m)
        {
          if (ahead)
          {
            ahead(m);
          }
          reference.apply(m);
          dist.publish(m);
        },
        px(0.01), SYM, epoch);
    eng = std::make_unique<MatchingEngine<MatchingBook>>(
        cfg(), [this](const OutboundEvent& e)
        { md->onEvent(e, eng->engineTimeNs()); });
  }

  // One resting order is one message.
  void rest(int n)
  {
    for (; n > 0; --n, ++nextId)
    {
      const bool sell = nextId % 2 != 0;
      const double off = 1 + static_cast<double>(nextId % 20);
      eng->submit(limit(nextId, sell ? Side::SELL : Side::BUY, sell ? 100 + off : 100 - off, 1));
    }
  }
};

// A server under watch and the runs of the venue behind it. Whatever a test
// leaves stopped goes on and ends here.
struct WatchedVenue
{
  Watch watch;
  MdDistributionServer dist{SymbolScales{}, nullptr, testConfig()};
  std::vector<std::unique_ptr<EngineRun>> runs;
  std::vector<std::unique_ptr<WatchedReads>> reads;
  std::vector<std::future<void>> tasks;

  WatchedVenue()
  {
    dist.registerEncoding(
        SbeMdEncoder::kLeadByte,
        [this]() -> std::unique_ptr<MdEncoder>
        { return std::make_unique<WatchedEncoder>(std::make_unique<SbeMdEncoder>(), watch); });
    dist.registerEncoding(
        FixMdEncoder::kLeadByte,
        [this]() -> std::unique_ptr<MdEncoder>
        {
          return std::make_unique<WatchedEncoder>(std::make_unique<FixMdEncoder>(SymbolScales{}),
                                                  watch);
        });
    dist.start(0);
  }

  ~WatchedVenue()
  {
    watch.requests.over();
    watch.books.over();
    watch.held.over();
    watch.go.over();
    join();
    dist.stop();
  }

  // The server knows the publisher before it has sent anything.
  EngineRun& begin(uint64_t epoch, OrderId firstId = 1)
  {
    runs.push_back(std::make_unique<EngineRun>(dist, epoch, firstId));
    dist.addPublisher(*runs.back()->md);
    return *runs.back();
  }

  // From here on the server reads the run through the test.
  WatchedReads& watchReads(EngineRun& run)
  {
    reads.push_back(std::make_unique<WatchedReads>(*run.md));
    dist.addPublisher(*reads.back());
    return *reads.back();
  }

  std::future<void>& background(std::function<void()> task)
  {
    tasks.push_back(std::async(std::launch::async, std::move(task)));
    return tasks.back();
  }

  void join()
  {
    for (std::future<void>& t : tasks)
    {
      t.wait();
    }
    tasks.clear();
  }

  // Publishes `n` messages in the background. The first one stays in the
  // publisher, where no book can be read meanwhile, until the server has read
  // one more request. True when it is there.
  bool publishAroundARequest(EngineRun& run, int n)
  {
    const uint64_t first = run.md->seq() + 1;
    const uint64_t asked = watch.requests.count() + 1;
    const uint64_t there = watch.held.count() + 1;
    run.ahead = [this, first, asked](const MdMessage& m)
    {
      if (m.seq == first)
      {
        watch.held.add();
        EXPECT_TRUE(watch.requests.reach(asked)) << "no request came";
      }
    };
    background([r = &run, n]
               { r->rest(n); });
    return watch.held.reach(there);
  }

  // Keeps every request away from the publishers until `go`, and the
  // publishers free to publish. Whoever replaces an encoding has the server's
  // lists to himself and drops the old one before he is done: this old one
  // takes until `go` to drop. True when it has begun.
  bool holdRequests()
  {
    constexpr uint8_t kNobodys = 0x7f;  // the first byte of no client here
    dist.registerEncoding(
        kNobodys,
        [dropped = std::shared_ptr<void>(nullptr, [this](void*)
                                         { watch.hold(); })]() -> std::unique_ptr<MdEncoder>
        {
          (void)dropped;
          return nullptr;
        });
    background([this]
               { dist.registerEncoding(kNobodys, nullptr); });
    return watch.held.reach(1);
  }
};

// A thing a subscriber was sent: an update, or a whole book.
struct Sent
{
  bool isBook{false};
  MdMessage update{};
  MdSnapshotBegin begin{};
  ConsumerBook book;
};

// Everything sent so far, in the order of the bytes. It ends with the refusal
// of a symbol nobody publishes, which is queued behind the rest, so silence is
// never taken for an answer.
bool readAll(SbeClient& c, std::vector<Sent>& sent)
{
  sent.clear();
  if (!c.subscribe(OTHER))
  {
    return false;
  }
  bool inBook = false;
  std::vector<uint8_t> f;
  while (c.next(f))
  {
    const SbeMdCodec::Tmpl type = c.tmpl(f);
    if (type == SbeMdCodec::Tmpl::SubscribeReject)
    {
      return !inBook;
    }
    if (type == SbeMdCodec::Tmpl::SnapshotEnd)
    {
      inBook = false;
      continue;
    }
    if (type == SbeMdCodec::Tmpl::SnapshotBegin)
    {
      inBook = true;
      Sent book;
      book.isBook = true;
      if (!SbeMdCodec::decode(f.data(), f.size(), book.begin))
      {
        return false;
      }
      sent.push_back(book);
      continue;
    }
    MdMessage m;
    if (!SbeMdCodec::decode(f.data(), f.size(), m))
    {
      return false;
    }
    if (inBook)
    {
      sent.back().book.apply(m);
      continue;
    }
    Sent update;
    update.update = m;
    sent.push_back(update);
  }
  return false;
}

// A consumer of the stream. It begins with the first book, takes every number
// after it once and in order, and holds each further book against its own at
// the place the book stands. The runs of the venue follow each other by epoch.
struct Follower
{
  ConsumerBook book;
  uint64_t epoch{0};
  std::map<uint64_t, uint64_t> last;  // the last number of each run
  size_t books{0};

  void follow(const std::vector<Sent>& sent)
  {
    for (const Sent& s : sent)
    {
      const uint64_t run = s.isBook ? s.begin.epoch : s.update.epoch;
      const uint64_t seq = s.isBook ? s.begin.lastSeq : s.update.seq;
      if (books == 0)
      {
        ASSERT_TRUE(s.isBook) << "an update came ahead of the first book";
        ++books;
        epoch = run;
        last[run] = seq;
        book = s.book;
        continue;
      }
      if (run != epoch)
      {
        ASSERT_GT(run, epoch) << "the old run goes on after the new one";
        epoch = run;
        last[run] = 0;
        book.clear();
      }
      if (s.isBook)
      {
        ++books;
        ASSERT_EQ(seq, last[run]) << "a book is not where its number is";
        ASSERT_TRUE(sameBook(s.book, book)) << "the book of number " << seq;
        continue;
      }
      ASSERT_EQ(seq, last[run] + 1) << "an update is missing, repeated or out of order";
      last[run] = seq;
      book.apply(s.update);
    }
  }
};

// The venue restarts after a client has asked for a book and before the book
// is taken: the last messages of the old run come behind the request, and the
// book is the new run's. A client that streams asks for one book on its own, a
// new one subscribes.
void restartBeforeTheBookIsTaken(bool streams, bool newRunHasSpoken)
{
  WatchedVenue venue;
  Watch& watch = venue.watch;
  EngineRun& before = venue.begin(1111);
  before.rest(5);
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));  // the server has taken the connection
  Follower follower;
  if (streams)
  {
    ASSERT_TRUE(c.subscribe(SYM));
    ASSERT_TRUE(readAll(c, sent));
    follower.follow(sent);
  }

  EngineRun& after = venue.begin(2222, 101);
  if (newRunHasSpoken)
  {
    after.ahead = [&watch](const MdMessage& m)
    {
      if (m.seq == 1)
      {
        watch.hold();
      }
    };
    venue.background([&after]
                     { after.rest(4); });
    ASSERT_TRUE(watch.held.reach(1));
  }
  else
  {
    ASSERT_TRUE(venue.holdRequests());
  }
  const uint64_t asked = watch.requests.count() + 1;
  const uint64_t taken = watch.books.count() + 1;
  ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ streams));
  ASSERT_TRUE(watch.requests.reach(asked));
  before.rest(4);
  watch.go.add();
  venue.join();
  ASSERT_TRUE(watch.books.reach(taken));
  after.rest(2);

  ASSERT_TRUE(readAll(c, sent));
  follower.follow(sent);
  EXPECT_EQ(follower.books, streams ? 2u : 1u);
  EXPECT_EQ(follower.epoch, 2222u);
  EXPECT_EQ(follower.last[2222], after.md->seq());
  EXPECT_TRUE(sameBook(follower.book, after.reference));
  if (streams)
  {
    EXPECT_EQ(follower.last[1111], before.md->seq()) << "the end of the old run is missing";
  }
  else
  {
    EXPECT_EQ(follower.last.count(1111), 0u) << "a new subscriber was sent the old run";
  }
}
}  // namespace

// Updates keep coming while a book is taken. Those it holds are sent ahead of
// it and the others behind it, so the consumer can compare it with its own at
// that very place, and the stream goes on.
TEST(MdOneOffBook, ItStandsInTheStreamWhereItsNumberIs)
{
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  ASSERT_TRUE(c.subscribe(SYM));
  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  Follower follower;
  follower.follow(sent);

  // How many of a burst a book holds is up to the threads: several books.
  constexpr size_t kBooks = 10;
  for (size_t i = 1; i <= kBooks; ++i)
  {
    ASSERT_TRUE(venue.publishAroundARequest(run, 11));
    ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ true));
    venue.join();
    ASSERT_TRUE(venue.watch.books.reach(1 + i));
  }
  run.rest(2);

  ASSERT_TRUE(readAll(c, sent));
  follower.follow(sent);
  EXPECT_EQ(follower.books, 1 + kBooks);
  EXPECT_EQ(follower.epoch, 1111u);
  EXPECT_EQ(follower.last[1111], run.md->seq());
  EXPECT_TRUE(sameBook(follower.book, run.reference));
}

TEST(MdOneOffBook, AloneItIsNotFollowedByWhatCameMeanwhile)
{
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  for (size_t i = 1; i <= 5; ++i)
  {
    const uint64_t before = run.md->seq();
    ASSERT_TRUE(venue.publishAroundARequest(run, 11));
    ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ true));
    venue.join();
    ASSERT_TRUE(venue.watch.books.reach(i));
    run.rest(2);

    std::vector<Sent> sent;
    ASSERT_TRUE(readAll(c, sent));
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_TRUE(sent[0].isBook);
    EXPECT_GT(sent[0].begin.lastSeq, before);
  }
}

TEST(MdRestartDuringABook, ANewSubscriptionIsNotSentTheOldRun)
{
  restartBeforeTheBookIsTaken(/*streams*/ false, /*newRunHasSpoken*/ true);
}

TEST(MdRestartDuringABook, OneBookOnAStreamComesAfterTheOldRun)
{
  restartBeforeTheBookIsTaken(/*streams*/ true, /*newRunHasSpoken*/ true);
}

// The book of a run that has sent nothing yet is empty and has the number 0.
// It is the new run's all the same, and the old run ends ahead of it.
TEST(MdRestartDuringABook, TheSameBeforeTheNewRunsFirstMessage)
{
  for (const bool streams : {false, true})
  {
    SCOPED_TRACE(streams ? "one book on a stream" : "a new subscription");
    restartBeforeTheBookIsTaken(streams, /*newRunHasSpoken*/ false);
  }
}

// The book is the old run's, and the new run begins while it is being sent.
TEST(MdRestartDuringABook, TheNewRunFollowsTheOldBookFromItsFirstMessage)
{
  for (const bool streams : {false, true})
  {
    SCOPED_TRACE(streams ? "one book on a stream" : "a new subscription");
    WatchedVenue venue;
    Watch& watch = venue.watch;
    EngineRun& before = venue.begin(1111);
    before.rest(5);
    SbeClient c;
    ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
    std::vector<Sent> sent;
    Follower follower;
    if (streams)
    {
      ASSERT_TRUE(c.subscribe(SYM));
      ASSERT_TRUE(readAll(c, sent));
      follower.follow(sent);
    }

    watch.holdBooks = true;
    ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ streams));
    ASSERT_TRUE(watch.held.reach(1));
    EngineRun& after = venue.begin(2222, 101);
    after.ahead = [&watch](const MdMessage&)
    { watch.held.add(); };
    venue.background([&after]
                     { after.rest(4); });
    ASSERT_TRUE(watch.held.reach(2));
    watch.go.add();
    venue.join();

    ASSERT_TRUE(readAll(c, sent));
    follower.follow(sent);
    EXPECT_EQ(follower.books, streams ? 2u : 1u);
    EXPECT_EQ(follower.last[1111], 5u);
    EXPECT_EQ(follower.last[2222], 4u);
    EXPECT_TRUE(sameBook(follower.book, after.reference));
  }
}

// Once registering returns, the publisher that was there may be destroyed, so
// it does not return while a book is being read from it.
TEST(MdPublisherReplacement, ItWaitsForTheBookThatIsBeingRead)
{
  WatchedVenue venue;
  Watch& watch = venue.watch;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  run.ahead = [&watch](const MdMessage&)
  { watch.hold(); };
  venue.background([&run]
                   { run.rest(1); });
  ASSERT_TRUE(watch.held.reach(1));
  ASSERT_TRUE(c.subscribe(SYM));
  ASSERT_TRUE(watch.requests.reach(1));

  // The read cannot end before `go`. Until it begins, registering returns at
  // once; the publisher is replaced by itself, so that it can be tried again.
  bool waits = false;
  const auto deadline = std::chrono::steady_clock::now() + kLongest;
  while (!waits && std::chrono::steady_clock::now() < deadline)
  {
    const std::future<void>& call = venue.background([&venue, &run]
                                                     { venue.dist.addPublisher(*run.md); });
    waits = call.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout;
    if (!waits)
    {
      venue.tasks.pop_back();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  EXPECT_TRUE(waits) << "a publisher was replaced while it was being read";
  watch.go.add();
  venue.join();

  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  Follower follower;
  follower.follow(sent);
  EXPECT_EQ(follower.last[1111], 6u);
  EXPECT_TRUE(sameBook(follower.book, run.reference));
}

// MsgSeqNum counts what the client is sent. An update the full refresh already
// has is not sent, and takes no number.
TEST(MdFixNumbering, TheNumbersFollowTheBytesAroundARefresh)
{
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  FixClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  ASSERT_TRUE(c.logon());
  // The subscription, and then books on their own on top of it.
  constexpr size_t kRefreshes = 6;
  for (size_t i = 1; i <= kRefreshes; ++i)
  {
    ASSERT_TRUE(venue.publishAroundARequest(run, 8));
    ASSERT_TRUE(i == 1 ? c.request("LIVE", "1", {SYM})
                       : c.request("ONCE" + std::to_string(i), "0", {SYM}));
    venue.join();
    ASSERT_TRUE(venue.watch.books.reach(i));
  }
  run.rest(2);

  // The refusal of a symbol nobody publishes comes behind everything else.
  ASSERT_TRUE(c.request("END", "1", {OTHER}));
  size_t refreshes = 0;
  size_t updates = 0;
  std::string type;
  for (uint64_t number = 1; type != "Y"; ++number)
  {
    const std::string m = c.next();
    ASSERT_FALSE(m.empty()) << "the feed stopped after " << number - 1 << " messages";
    type = FixMdCodec::first(FixMdCodec::parseOrdered(m), 35);
    ASSERT_TRUE(hasField(m, "34=" + std::to_string(number)))
        << "message " << number << " is " << m;
    refreshes += type == "W" ? 1 : 0;
    updates += type == "X" ? 1 : 0;
  }
  EXPECT_EQ(refreshes, kRefreshes);
  // All of them but those of the first burst that the first refresh has.
  EXPECT_GE(updates, 8 * (kRefreshes - 1) + 2);
}

// ---- what comes between the reading of an answer and the sending of it ----

namespace
{
// Two threads tell each other where they are without any order between them, so
// a race detector sees whether the server makes one itself.
void spinUntil(const std::atomic<bool>& flag)
{
  const auto deadline = std::chrono::steady_clock::now() + kLongest;
  while (!flag.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline)
  {
    std::this_thread::yield();
  }
}
}  // namespace

// Number 6 is published before the replay is read and is part of it, number 7
// right after.
TEST(MdSubscriptionStart, WhatAReplayHoldsIsSentOnce)
{
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  WatchedReads& reads = venue.watchReads(run);
  reads.before = [&run]
  { run.rest(1); };
  reads.after = reads.before;
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  ASSERT_TRUE(c.subscribe(SYM, 4));

  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  std::vector<uint64_t> got;
  for (const Sent& s : sent)
  {
    EXPECT_FALSE(s.isBook);
    got.push_back(s.update.seq);
  }
  EXPECT_EQ(got, (std::vector<uint64_t>{4, 5, 6, 7}));
}

TEST(MdSubscriptionStart, WhatComesRightAfterTheBookIsReadIsSentBehindIt)
{
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  venue.watchReads(run).after = [&run]
  { run.rest(2); };
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  ASSERT_TRUE(c.subscribe(SYM));

  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  Follower follower;
  follower.follow(sent);
  EXPECT_EQ(follower.books, 1u);
  EXPECT_EQ(follower.last[1111], 7u);
  EXPECT_TRUE(sameBook(follower.book, run.reference));
}

TEST(MdOneOffBook, WhatComesRightAfterItIsReadStaysInTheStream)
{
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  ASSERT_TRUE(c.subscribe(SYM));
  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  Follower follower;
  follower.follow(sent);

  venue.watchReads(run).after = [&run]
  { run.rest(2); };
  ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ true));
  ASSERT_TRUE(readAll(c, sent));
  follower.follow(sent);
  EXPECT_EQ(follower.books, 2u);
  EXPECT_EQ(follower.last[1111], 7u);
  EXPECT_TRUE(sameBook(follower.book, run.reference));
}

// The server asks how much is waiting for the client after another thread has
// added to it.
TEST(MdSubscriptionStart, AnotherThreadPublishesWhileTheBookIsRead)
{
  std::atomic<bool> isRead{false};
  std::atomic<bool> published{false};
  WatchedVenue venue;
  EngineRun& run = venue.begin(1111);
  run.rest(5);
  venue.watchReads(run).after = [&]
  {
    isRead.store(true, std::memory_order_relaxed);
    spinUntil(published);
  };
  venue.background(
      [&]
      {
        spinUntil(isRead);
        run.rest(2);
        published.store(true, std::memory_order_relaxed);
      });
  SbeClient c;
  ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
  ASSERT_TRUE(c.subscribe(SYM));

  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  venue.join();
  Follower follower;
  follower.follow(sent);
  EXPECT_EQ(follower.books, 1u);
  EXPECT_EQ(follower.last[1111], 7u);
  EXPECT_TRUE(sameBook(follower.book, run.reference));
}

// The book is the new run's, and the last messages of the old one come while it
// is being read.
TEST(MdRestartDuringABook, TheOldRunEndsWhileTheNewBookIsRead)
{
  for (const bool streams : {false, true})
  {
    SCOPED_TRACE(streams ? "one book on a stream" : "a new subscription");
    WatchedVenue venue;
    EngineRun& before = venue.begin(1111);
    before.rest(5);
    SbeClient c;
    ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
    std::vector<Sent> sent;
    Follower follower;
    if (streams)
    {
      ASSERT_TRUE(c.subscribe(SYM));
      ASSERT_TRUE(readAll(c, sent));
      follower.follow(sent);
    }

    EngineRun& after = venue.begin(2222, 101);
    venue.watchReads(after).before = [&before]
    { before.rest(3); };
    ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ streams));
    ASSERT_TRUE(readAll(c, sent));
    follower.follow(sent);
    after.rest(2);
    ASSERT_TRUE(readAll(c, sent));
    follower.follow(sent);
    EXPECT_EQ(follower.books, streams ? 2u : 1u);
    EXPECT_EQ(follower.last[2222], 2u);
    EXPECT_TRUE(sameBook(follower.book, after.reference));
    if (streams)
    {
      EXPECT_EQ(follower.last[1111], 8u) << "the end of the old run is missing";
    }
    else
    {
      EXPECT_EQ(follower.last.count(1111), 0u) << "a new subscriber was sent the old run";
    }
  }
}

// The book is the old run's, and the venue restarts after it is read and before
// it is sent: the new run is behind it from its first message. A test cannot
// stop the server there, but it can tell that a message has come just then, and
// tries until one has. Every try is checked; when none of them met the moment,
// the test says that it was skipped.
TEST(MdRestartDuringABook, TheNewRunBeginsBetweenTheReadingAndTheSending)
{
  constexpr SymbolId kBusy = 3;
  bool met = true;
  for (const bool streams : {false, true})
  {
    SCOPED_TRACE(streams ? "one book on a stream" : "a new subscription");
    const auto busy = std::make_unique<MarketDataPublisher<>>([](const MdMessage&) {}, px(0.01),
                                                              kBusy, 1);
    Tally isRead;
    std::atomic<bool> goOn{false};
    std::atomic<bool> restarted{false};
    std::atomic<bool> waits{false};  // the book has been read and is not sent yet
    std::atomic<bool> letGo{false};
    uint64_t books = 0;  // begun before this try
    WatchedVenue venue;
    Watch& watch = venue.watch;
    venue.dist.addPublisher(*busy);
    // No book is written while an update of another symbol is. The restart
    // cannot end before the read has, so once it is over the book waits.
    watch.update = [&](const MdMessage& m)
    {
      if (m.symbol != kBusy)
      {
        return;
      }
      const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
      while (!restarted && std::chrono::steady_clock::now() < until)
      {
      }
      waits = restarted && watch.books.count() == books;
    };
    EngineRun* run = &venue.begin(1);
    run->rest(3);
    SbeClient c;
    ASSERT_TRUE(c.open(venue.dist.port(), kLongestMs));
    ASSERT_TRUE(c.subscribe(kBusy));
    std::vector<Sent> sent;
    ASSERT_TRUE(readAll(c, sent));
    Follower follower;
    if (streams)
    {
      ASSERT_TRUE(c.subscribe(SYM));
      ASSERT_TRUE(readAll(c, sent));
      follower.follow(sent);
    }

    bool between = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (uint64_t i = 1; !between && std::chrono::steady_clock::now() < deadline; ++i)
    {
      const uint64_t epoch = 1 + i;
      goOn = false;
      restarted = false;
      waits = false;
      letGo = false;
      between = false;
      books = watch.books.count();
      venue.watchReads(*run).after = [&]
      {
        isRead.add();
        spinUntil(goOn);
      };
      if (!streams)
      {
        follower = Follower{};
        ASSERT_TRUE(c.unsubscribe(SYM));
      }
      ASSERT_TRUE(c.subscribe(SYM, 0, /*snapshotOnly*/ streams));
      ASSERT_TRUE(isRead.reach(i));

      venue.runs.push_back(std::make_unique<EngineRun>(venue.dist, epoch, 100 * epoch));
      EngineRun& next = *venue.runs.back();
      // Its first message is ready by then, and goes as soon as the update is out.
      next.ahead = [&](const MdMessage& m)
      {
        if (m.seq == 1)
        {
          restarted = true;
          while (!letGo)
          {
          }
        }
      };
      venue.background(
          [&]
          {
            venue.dist.addPublisher(*next.md);
            next.rest(1);
            between = waits && watch.books.count() == books;
          });
      goOn = true;
      // When the moment comes is up to the threads: each try aims elsewhere.
      const auto aim = std::chrono::steady_clock::now() + std::chrono::nanoseconds(250 * (i % 32));
      while (std::chrono::steady_clock::now() < aim)
      {
      }
      venue.dist.publish(
          MdMessage{MdType::AddOrder, i, kBusy, i, Side::BUY, px(99), qty(1), 0, busy->epoch()});
      letGo = true;
      venue.join();
      next.rest(1);

      ASSERT_TRUE(readAll(c, sent));
      std::erase_if(sent, [](const Sent& s)
                    { return !s.isBook && s.update.symbol == kBusy; });
      follower.follow(sent);
      ASSERT_FALSE(HasFatalFailure());
      ASSERT_EQ(follower.epoch, epoch);
      ASSERT_EQ(follower.last[epoch], 2u);
      ASSERT_TRUE(sameBook(follower.book, next.reference));
      venue.reads.clear();
      venue.runs.erase(venue.runs.begin());
      run = &next;
    }
    met = met && between;
  }
  if (!met)
  {
    GTEST_SKIP() << "no message came at the moment this is about";
  }
}

// A refused symbol is not subscribed to. When it is published later, a book of
// it on its own stays one.
TEST(MdOneOffBook, ASymbolRefusedBeforeIsNotStreamed)
{
  constexpr SymbolId kLate = 3;
  std::unique_ptr<MarketDataPublisher<>> late;
  LiveFeed feed;
  SbeClient c;
  ASSERT_TRUE(c.open(feed.dist.port(), kLongestMs));
  ASSERT_TRUE(c.subscribe(kLate));
  std::vector<uint8_t> f;
  ASSERT_TRUE(c.next(f));
  ASSERT_EQ(c.tmpl(f), SbeMdCodec::Tmpl::SubscribeReject);

  late = std::make_unique<MarketDataPublisher<>>([&feed](const MdMessage& m)
                                                 { feed.dist.publish(m); }, px(0.01), kLate, 2222);
  feed.dist.addPublisher(*late);
  ASSERT_TRUE(c.subscribe(kLate, 0, /*snapshotOnly*/ true));
  std::vector<Sent> sent;
  ASSERT_TRUE(readAll(c, sent));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_TRUE(sent[0].isBook);

  OrderTriggered event;
  event.id = 1;
  event.symbol = kLate;
  late->onEvent(event, 1);
  ASSERT_EQ(late->seq(), 1u);
  ASSERT_TRUE(readAll(c, sent));
  EXPECT_TRUE(sent.empty()) << "a stream nobody asked for";
}

// ---- which request a FIX answer names ----

namespace
{
std::string typeOf(const std::string& msg)
{
  return FixMdCodec::first(FixMdCodec::parseOrdered(msg), 35);
}

// Everything sent so far but the Logon. It ends like the binary one.
bool readAll(FixClient& c, std::vector<std::string>& sent)
{
  sent.clear();
  if (!c.request("END", "1", {OTHER}))
  {
    return false;
  }
  while (true)
  {
    const std::string m = c.next();
    if (m.empty())
    {
      return false;
    }
    if (typeOf(m) == "Y" && hasField(m, "262=END"))
    {
      return true;
    }
    if (typeOf(m) != "A")
    {
      sent.push_back(m);
    }
  }
}

// A client that is logged on and, if it is to stream, has its first book.
void logOn(FixClient& c, LiveFeed& feed, bool streams)
{
  ASSERT_TRUE(c.open(feed.dist.port(), kLongestMs));
  ASSERT_TRUE(c.logon());
  if (streams)
  {
    ASSERT_TRUE(c.request("LIVE", "1", {SYM}));
    ASSERT_TRUE(hasField(c.nextOf("W"), "262=LIVE"));
  }
}
}  // namespace

// The one-off request takes the bids only. A subscription that comes later has
// its own name and both sides.
TEST(MdFixRequestNames, AOneOffRequestEndsWithItsBook)
{
  LiveFeed feed;
  feed.rest(4);
  FixClient c;
  ASSERT_NO_FATAL_FAILURE(logOn(c, feed, /*streams*/ false));
  std::vector<std::string> sent;
  ASSERT_TRUE(c.request("ONCE", "0", {SYM}, {"0"}));
  ASSERT_TRUE(readAll(c, sent));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_TRUE(hasField(sent[0], "262=ONCE")) << sent[0];
  EXPECT_TRUE(hasField(sent[0], "268=2")) << sent[0];

  ASSERT_TRUE(c.request("LIVE", "1", {SYM}));
  ASSERT_TRUE(readAll(c, sent));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(typeOf(sent[0]), "W");
  EXPECT_TRUE(hasField(sent[0], "262=LIVE")) << sent[0];
  EXPECT_TRUE(hasField(sent[0], "268=4")) << sent[0];
}

TEST(MdFixRequestNames, ARefusedOneOffRequestIsForgotten)
{
  constexpr SymbolId kLate = 3;
  std::unique_ptr<MarketDataPublisher<>> late;
  LiveFeed feed;
  FixClient c;
  ASSERT_NO_FATAL_FAILURE(logOn(c, feed, /*streams*/ false));
  std::vector<std::string> sent;
  ASSERT_TRUE(c.request("ONCE", "0", {kLate}, {"0"}));
  ASSERT_TRUE(readAll(c, sent));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(typeOf(sent[0]), "Y");

  late = std::make_unique<MarketDataPublisher<>>([](const MdMessage&) {}, px(0.01), kLate, 2222);
  feed.dist.addPublisher(*late);
  ASSERT_TRUE(c.request("LIVE", "1", {kLate}));
  ASSERT_TRUE(readAll(c, sent));
  ASSERT_EQ(sent.size(), 1u);
  EXPECT_EQ(typeOf(sent[0]), "W");
  EXPECT_TRUE(hasField(sent[0], "262=LIVE")) << sent[0];
}

// The trading status that comes ahead of a book answers the same request.
TEST(MdFixRequestNames, TheStatusAheadOfABookNamesItsRequest)
{
  LiveFeed feed;
  feed.rest(1);
  TradingStatusChanged halt{};
  halt.symbol = SYM;
  halt.status = TradingStatus::Halted;
  feed.md->onEvent(halt, 5);
  for (const bool streams : {false, true})
  {
    SCOPED_TRACE(streams ? "on a stream" : "alone");
    FixClient c;
    ASSERT_NO_FATAL_FAILURE(logOn(c, feed, streams));
    std::vector<std::string> sent;
    ASSERT_TRUE(c.request("ONCE", "0", {SYM}));
    ASSERT_TRUE(readAll(c, sent));
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(typeOf(sent[0]), "f");
    EXPECT_TRUE(hasField(sent[0], "324=ONCE")) << sent[0];
    EXPECT_EQ(typeOf(sent[1]), "W");
    EXPECT_TRUE(hasField(sent[1], "262=ONCE")) << sent[1];
  }
}

TEST(MdFixRequestNames, ASymbolNamedTwiceIsAnsweredOnce)
{
  constexpr SymbolId NO_BOOK = 3;  // named between the two, and refused
  LiveFeed feed;
  feed.rest(1);
  for (const bool streams : {false, true})
  {
    for (const bool once : {true, false})
    {
      SCOPED_TRACE(std::string(once ? "one book" : "a subscription") +
                   (streams ? " on a stream" : " alone"));
      FixClient c;
      ASSERT_NO_FATAL_FAILURE(logOn(c, feed, streams));
      std::vector<std::string> sent;
      for (const std::vector<SymbolId>& named :
           {std::vector<SymbolId>{SYM, SYM}, std::vector<SymbolId>{SYM, NO_BOOK, SYM}})
      {
        ASSERT_TRUE(c.request("TWICE", once ? "0" : "1", named));
        ASSERT_TRUE(readAll(c, sent));
        ASSERT_EQ(sent.size(), named.size() - 1);
        EXPECT_EQ(typeOf(sent[0]), "W");
        EXPECT_TRUE(hasField(sent[0], "262=TWICE")) << sent[0];
      }

      // Behind it there is the stream, if there is to be one.
      feed.rest(1);
      ASSERT_TRUE(readAll(c, sent));
      ASSERT_EQ(sent.size(), once && !streams ? 0u : 1u);
      if (!sent.empty())
      {
        EXPECT_EQ(typeOf(sent[0]), "X");
        EXPECT_TRUE(hasField(sent[0], once ? "262=LIVE" : "262=TWICE")) << sent[0];
      }
    }
  }
}
