/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * How often an account may ask for a resend or a snapshot over SBE, what it is
 * told when it asks more often, and what the limit leaves alone.
 */
#include "support/session_venue.h"

#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/session_verbs.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t kClient = 1;
constexpr uint64_t kOther = 2;
constexpr uint64_t kStranger = 3;  // has never connected
constexpr int kDefaultLimit = 50;
constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kHour = 3600 * kSecond;

using Bytes = std::vector<uint8_t>;
using Frame = SbePeer::Frame;
using Out = SbePeer::Out;

Bytes resendRequest(uint64_t from)
{
  Bytes f;
  SbeOrderEntryCodec::encodeResendRequest(from, f);
  return f;
}

Bytes snapshotRequest()
{
  Bytes f;
  SbeOrderEntryCodec::encodeSnapshotRequest(f);
  return f;
}

// A resend request without the end of its number.
Bytes brokenResendRequest()
{
  Bytes f = resendRequest(1);
  f.pop_back();
  return f;
}

// So many requests, and the window does not pass during a test.
SessionRateLimit atMost(uint32_t requests)
{
  SessionRateLimit l = sbeRequestLimit();
  l.actionsPerWindow = requests;
  l.windowNs = kHour;
  return l;
}

bool isRateLimited(const Frame& f)
{
  constexpr size_t kReason = sbe::kHeaderSize + 12;  // behind the order id and the symbol
  return f.is(Out::Rejected) && f.bytes.size() > kReason &&
         f.bytes[kReason] == static_cast<uint8_t>(RejectReason::RateLimited);
}

// A refused request, not a refused order: no number and no order id.
bool isRefusedRequest(const Frame& f)
{
  return isRateLimited(f) && f.seq() == 0 && f.orderId() == 0;
}

// A connection of one account that keeps every frame it gets.
class Client
{
 public:
  Client(SessionRegistry& registry, uint64_t account) : registry_(registry), account_(account) {}
  ~Client() { disconnect(); }

  void connect()
  {
    writer_ = registry_.attach(
        account_, sbeEncoder(),
        [this](const uint8_t* p, size_t n)
        {
          stalled_.wait(true);
          std::lock_guard<std::mutex> lk(m_);
          if (Bytes(p, p + n) == kMark)
          {
            marked_ = true;
          }
          else
          {
            frames_.push_back(Frame{Bytes(p, p + n)});
          }
          return true;
        },
        [] {});
  }
  void disconnect()
  {
    readOn();
    if (writer_)
    {
      registry_.detach(writer_);
      writer_->stop();
      writer_.reset();
    }
  }
  // The venue has given the connection up, and it is not gone yet.
  void giveUp() { writer_->kill(); }
  // Nothing more can be written to the client until it reads on.
  void stall() { stalled_ = true; }
  void readOn()
  {
    stalled_ = false;
    stalled_.notify_all();
  }

  // Everything queued for the connection since the last call.
  std::vector<Frame> news()
  {
    EXPECT_TRUE(registry_.enqueueRaw(account_, kMark));
    EXPECT_TRUE(waitFor([&]
                        {
                          std::lock_guard<std::mutex> lk(m_);
                          return std::exchange(marked_, false); }));
    return written();
  }
  // The same without waiting for what is on its way.
  std::vector<Frame> written()
  {
    std::lock_guard<std::mutex> lk(m_);
    return std::exchange(frames_, {});
  }

  uint64_t account() const { return account_; }

 private:
  const Bytes kMark{'m', 'a', 'r', 'k'};

  SessionRegistry& registry_;
  uint64_t account_;
  std::mutex m_;
  std::vector<Frame> frames_;
  bool marked_{false};
  std::atomic<bool> stalled_{false};
  std::shared_ptr<SessionWriter> writer_;
};

// ---- the handler, asked directly ----

// The orders an account has from the start, reported to it as 1 to 3.
constexpr uint64_t kOrders = 3;
OrderId firstOrderOf(uint64_t account) { return account * 10; }

struct OverAnEngine
{
  template <class... Limit>
  SessionVerbHandler verbs(const Limit&... limit)
  {
    return makeSbeSessionVerbs(venue.engine, limit...);
  }
  void settle() {}

  Perimeter venue;
};

struct OverAShard
{
  OverAShard() { venue.start(); }

  template <class... Limit>
  SessionVerbHandler verbs(const Limit&... limit)
  {
    return makeSbeSessionVerbs(venue.shard(), limit...);
  }
  void settle() { venue.shard().flush(); }

  const JournalDir dir{"request_limit"};
  ShardVenue<> venue{dir, VenueSetup{.sessions = {}, .sidecar = false}};
};

struct MatchedBy
{
  template <class T>
  static std::string GetName(int)
  {
    return std::is_same_v<T, OverAShard> ? "Shard" : "Engine";
  }
};

const std::string kNothing = "nothing";
const std::string kResend = "the resend";
const std::string kSnapshot = "a snapshot";
const std::string kSnapshotRequired = "snapshot required";
const std::string kRefusal = "a refusal";

template <class MatchedOver>
class SbeRequestLimit : public ::testing::Test
{
 public:
  SbeRequestLimit()
  {
    for (Client* c : {&client, &other})
    {
      c->connect();
      for (uint64_t i = 0; i < kOrders; ++i)
      {
        over.venue.submit(limit(firstOrderOf(c->account()) + i, Side::BUY, 90, 1, c->account()));
      }
      EXPECT_EQ(c->news().size(), kOrders);
    }
  }

  SessionRegistry& registry() { return over.venue.registry; }

  bool send(const SessionVerbHandler& verbs, const Bytes& frame, uint64_t account = kClient)
  {
    const bool handled = verbs(frame.data(), frame.size(), account, registry());
    over.settle();
    return handled;
  }

  // What the request is answered with, all of it.
  std::string ask(const SessionVerbHandler& verbs, const Bytes& request, Client& from)
  {
    EXPECT_TRUE(send(verbs, request, from.account()));
    return nameOf(from.news(), from.account());
  }
  std::string ask(const SessionVerbHandler& verbs, const Bytes& request)
  {
    return ask(verbs, request, client);
  }

  static std::string nameOf(const std::vector<Frame>& all, uint64_t account)
  {
    if (all.empty())
    {
      return kNothing;
    }
    if (all.size() == 1 && isRefusedRequest(all[0]))
    {
      return kRefusal;
    }
    if (all.size() == 1 && all[0].is(Out::SnapshotRequired))
    {
      return kSnapshotRequired;
    }
    if (all.size() == kOrders && areTheOrders(all, account, 1))
    {
      return kResend;
    }
    if (all.size() == kOrders + 1 && areTheOrders(all, account, 0))
    {
      const Bytes& last = all.back().bytes;
      const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(last.data(), last.size());
      if (end && end->account == account && end->openOrders == kOrders && end->lastSeq == kOrders)
      {
        return kSnapshot;
      }
    }
    std::string other = "templates";
    for (const Frame& f : all)
    {
      other += " " + std::to_string(SbeOrderEntryCodec::templateId(f.bytes.data(), f.bytes.size()));
    }
    return other;
  }

  // Numbered from `first` on, or not at all.
  static bool areTheOrders(const std::vector<Frame>& all, uint64_t account, uint64_t first)
  {
    for (uint64_t i = 0; i < kOrders; ++i)
    {
      if (!all[i].is(Out::Accepted) || all[i].orderId() != firstOrderOf(account) + i ||
          all[i].seq() != (first == 0 ? 0 : first + i))
      {
        return false;
      }
    }
    return true;
  }

  MatchedOver over;
  Client client{registry(), kClient};
  Client other{registry(), kOther};
};
using EngineAndShard = ::testing::Types<OverAnEngine, OverAShard>;
TYPED_TEST_SUITE(SbeRequestLimit, EngineAndShard, MatchedBy);

TYPED_TEST(SbeRequestLimit, FiftyRequestsOfBothKindsAreAnsweredAndTheNextIsRefused)
{
  const SessionVerbHandler verbs = this->over.verbs();
  for (int i = 0; i < kDefaultLimit; ++i)
  {
    SCOPED_TRACE("request " + std::to_string(i));
    const bool resend = i % 2 == 0;
    ASSERT_EQ(this->ask(verbs, resend ? resendRequest(1) : snapshotRequest()),
              resend ? kResend : kSnapshot);
  }
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kRefusal);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);
}

TYPED_TEST(SbeRequestLimit, ARefusalIsOneFrameAndLeavesNoTrace)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(1));
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  const uint64_t served = this->over.venue.counters.resendServed.load();
  // The second one would be told to take a snapshot.
  for (const Bytes& request : {resendRequest(1), resendRequest(100), snapshotRequest()})
  {
    EXPECT_EQ(this->ask(verbs, request), kRefusal);
  }
  EXPECT_EQ(this->over.venue.counters.resendServed.load(), served);
  EXPECT_EQ(this->registry().lastSeq(kClient), kOrders);
  EXPECT_EQ(this->registry().logSlice(kClient, 1).size(), kOrders);

  this->registry().route(fillOf(kClient, 9));
  const std::vector<Frame> report = this->client.news();
  ASSERT_EQ(report.size(), 1u);
  EXPECT_EQ(report[0].seq(), kOrders + 1);
}

// However many were refused meanwhile. A ban would outlast the test.
TYPED_TEST(SbeRequestLimit, OneMoreIsAnsweredWhenTheWindowHasPassed)
{
  SessionRateLimit limit = sbeRequestLimit();
  limit.actionsPerWindow = 1;
  limit.windowNs = kSecond / 20;
  const SessionVerbHandler verbs = this->over.verbs(limit);
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  EXPECT_TRUE(waitFor([&]
                      { return this->ask(verbs, resendRequest(1)) == kResend; }));
}

TYPED_TEST(SbeRequestLimit, OneAccountAtItsLimitDoesNotHoldBackAnother)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(2));
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kSnapshot);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);

  EXPECT_EQ(this->ask(verbs, snapshotRequest(), this->other), kSnapshot);
  EXPECT_EQ(this->ask(verbs, resendRequest(1), this->other), kResend);
  EXPECT_EQ(this->ask(verbs, resendRequest(1), this->other), kRefusal);
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kRefusal);
}

TYPED_TEST(SbeRequestLimit, ConnectingAgainDoesNotStartTheCountAnew)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(2));
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  this->client.disconnect();
  this->client.connect();
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kSnapshot);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);
  this->client.disconnect();
  this->client.connect();
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kRefusal);
}

TYPED_TEST(SbeRequestLimit, NothingIsRefusedWhenItIsOff)
{
  const SessionVerbHandler verbs = this->over.verbs(SessionRateLimit::off());
  for (int i = 0; i < 2 * kDefaultLimit; ++i)
  {
    SCOPED_TRACE("round " + std::to_string(i));
    ASSERT_EQ(this->ask(verbs, resendRequest(1)), kResend);
    ASSERT_EQ(this->ask(verbs, snapshotRequest()), kSnapshot);
  }
}

TYPED_TEST(SbeRequestLimit, ABanIsKeptWhenTheLimitHasOne)
{
  SessionRateLimit limit = sbeRequestLimit();
  limit.actionsPerWindow = 1;
  limit.windowNs = kSecond / 50;
  limit.banAfterRejects = 1;
  limit.banNs = kHour;
  const SessionVerbHandler verbs = this->over.verbs(limit);
  ASSERT_TRUE(waitFor([&]
                      { return this->ask(verbs, resendRequest(1)) == kRefusal; }));
  std::this_thread::sleep_for(std::chrono::nanoseconds(2 * limit.windowNs));
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kRefusal);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);
}

TYPED_TEST(SbeRequestLimit, OtherFramesAreLeftToTheGatewayAndNotCounted)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(2));
  std::vector<Bytes> others{{}, {1, 2, 3}, Bytes(64, 0xFF)};
  SbeOrderEntryCodec::encode(limit(99, Side::BUY, 90, 1, kClient), others.emplace_back());
  SbeOrderEntryCodec::encodeSetSessionConfig(true, others.emplace_back());
  const auto sendThemAll = [&]
  {
    for (size_t i = 0; i < others.size(); ++i)
    {
      EXPECT_FALSE(this->send(verbs, others[i])) << "frame " << i;
    }
    EXPECT_EQ(this->client.news().size(), 0u);
  };
  sendThemAll();
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kSnapshot);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);
  sendThemAll();
}

TYPED_TEST(SbeRequestLimit, ARequestNobodyWaitsForIsConsumedAndNotCounted)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(2));
  const auto sendBoth = [&](uint64_t account)
  {
    for (int i = 0; i < 3; ++i)
    {
      EXPECT_TRUE(this->send(verbs, resendRequest(1), account));
      EXPECT_TRUE(this->send(verbs, snapshotRequest(), account));
    }
  };
  sendBoth(kStranger);
  Client stranger(this->registry(), kStranger);
  stranger.connect();
  EXPECT_EQ(stranger.news().size(), 0u);
  EXPECT_EQ(this->ask(verbs, resendRequest(1), stranger), kNothing) << "it has had no reports";
  EXPECT_EQ(this->ask(verbs, resendRequest(5), stranger), kSnapshotRequired);
  EXPECT_EQ(this->ask(verbs, resendRequest(1), stranger), kRefusal);

  this->client.giveUp();
  sendBoth(kClient);
  this->client.disconnect();
  sendBoth(kClient);
  EXPECT_EQ(this->client.written().size(), 0u);
  this->client.connect();
  EXPECT_EQ(this->client.news().size(), 0u);
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kSnapshot);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kRefusal);
}

TYPED_TEST(SbeRequestLimit, EveryAnswerUnderItIsWhatItWasAndCounts)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(5));
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kResend);
  EXPECT_EQ(this->ask(verbs, resendRequest(kOrders + 1)), kNothing) << "the client has everything";
  EXPECT_EQ(this->ask(verbs, resendRequest(kOrders + 2)), kSnapshotRequired);
  EXPECT_EQ(this->ask(verbs, snapshotRequest()), kSnapshot);
  EXPECT_TRUE(this->send(verbs, resendRequest(kOrders)));
  const std::vector<Frame> last = this->client.news();
  ASSERT_EQ(last.size(), 1u);
  EXPECT_EQ(last[0].seq(), kOrders);
  EXPECT_EQ(this->ask(verbs, resendRequest(kOrders + 1)), kRefusal);
}

TYPED_TEST(SbeRequestLimit, AResendRequestThatDoesNotDecodeCountsAsOne)
{
  const SessionVerbHandler verbs = this->over.verbs(atMost(2));
  EXPECT_EQ(this->ask(verbs, brokenResendRequest()), kNothing);
  EXPECT_EQ(this->ask(verbs, brokenResendRequest()), kNothing);
  EXPECT_EQ(this->ask(verbs, brokenResendRequest()), kRefusal);
  EXPECT_EQ(this->ask(verbs, resendRequest(1)), kRefusal);
}

TEST(SbeRequestsAboveTheLimit, DoNotReachTheEngine)
{
  struct Engine
  {
    MatchingEngine<MatchingBook> real{journalConfig(), [](const OutboundEvent&) {}};
    int asked{0};
    auto snapshotAccount(uint64_t account)
    {
      ++asked;
      return real.snapshotAccount(account);
    }
    const SymbolConfig& config() const { return real.config(); }
  } engine;
  SessionRegistry registry;
  Client client(registry, kClient);
  client.connect();
  const SessionVerbHandler verbs = makeSbeSessionVerbs(engine, atMost(3));
  const Bytes request = snapshotRequest();
  for (int i = 0; i < 10; ++i)
  {
    EXPECT_TRUE(verbs(request.data(), request.size(), kClient, registry));
  }
  EXPECT_EQ(engine.asked, 3);
  EXPECT_EQ(client.news().size(), 10u);
}

// What two gateways over one registry do with the handler they are given.
TEST(SbeRequestsAboveTheLimit, AreCountedTogetherByTheCopiesOfAHandler)
{
  MatchingEngine<MatchingBook> engine(journalConfig(), [](const OutboundEvent&) {});
  SessionRegistry registry;
  Client client(registry, kClient);
  client.connect();
  const SessionVerbHandler first = makeSbeSessionVerbs(engine, atMost(3));
  const SessionVerbHandler second = first;
  const SessionVerbHandler another = makeSbeSessionVerbs(engine, atMost(3));
  const Bytes request = snapshotRequest();
  const auto refused = [&](const SessionVerbHandler& verbs)
  {
    EXPECT_TRUE(verbs(request.data(), request.size(), kClient, registry));
    const std::vector<Frame> news = client.news();
    return news.size() == 1 && isRefusedRequest(news.front());
  };
  EXPECT_FALSE(refused(first));
  EXPECT_FALSE(refused(second));
  EXPECT_FALSE(refused(first));
  EXPECT_TRUE(refused(second));
  EXPECT_TRUE(refused(first));
  EXPECT_FALSE(refused(another));
}

// The frames of a resend may be all that the connection has room for.
TEST(SbeRequestsAboveTheLimit, AreRefusedBehindALongResend)
{
  constexpr OrderId kFills = 4;
  DeliveryConfig delivery;
  delivery.replayCapacity = kFills - 1;
  GatewayCounters counters;
  SessionRegistry registry(delivery, &counters);
  MatchingEngine<MatchingBook> engine(journalConfig(), [](const OutboundEvent&) {});
  Client client(registry, kClient);
  client.connect();
  for (OrderId id = 1; id <= kFills; ++id)
  {
    registry.route(fillOf(kClient, id));
  }
  EXPECT_EQ(client.news().size(), kFills);
  const SessionVerbHandler verbs = makeSbeSessionVerbs(engine, atMost(1));
  const Bytes request = resendRequest(1);
  client.stall();
  for (int i = 0; i < 2; ++i)
  {
    EXPECT_TRUE(verbs(request.data(), request.size(), kClient, registry));
    ASSERT_TRUE(registry.live(kClient)) << "given up after request " << i;
  }
  client.readOn();
  const std::vector<Frame> all = client.news();
  ASSERT_EQ(all.size(), kFills + 1);
  EXPECT_EQ(all[kFills - 1].seq(), kFills);
  EXPECT_TRUE(isRefusedRequest(all.back()));
  EXPECT_EQ(counters.slowConsumerDisconnects.load(), 0u);
}

TEST(SbeRequestsAboveTheLimit, EndTheConnectionOfAClientThatDoesNotReadTheRefusals)
{
  constexpr int kQueue = 4;
  DeliveryConfig delivery;
  delivery.queueCapacity = kQueue;
  GatewayCounters counters;
  SessionRegistry registry(delivery, &counters);
  MatchingEngine<MatchingBook> engine(journalConfig(), [](const OutboundEvent&) {});
  Client client(registry, kClient);
  client.connect();
  const SessionVerbHandler verbs = makeSbeSessionVerbs(engine, atMost(1));
  const Bytes request = resendRequest(1);
  const auto ask = [&]
  { EXPECT_TRUE(verbs(request.data(), request.size(), kClient, registry)); };
  client.stall();
  ask();  // answered, with nothing
  for (int i = 0; i < kQueue; ++i)
  {
    ask();
  }
  EXPECT_TRUE(registry.live(kClient));
  // One more may be in the write that does not end, the next has no room.
  ask();
  ask();
  EXPECT_FALSE(registry.live(kClient));
  ask();
  EXPECT_EQ(counters.slowConsumerDisconnects.load(), 1u);
}

// ---- through a gateway ----

template <class Transport>
class SbeRequestsOverTheWire : public ::testing::Test
{
 public:
  void open(const Endpoint& how)
  {
    port = venue.openSbe<Transport>({kClient}, how);
    ASSERT_TRUE(client.connectTo(port));
  }
  void connectAgain()
  {
    client.close();
    ASSERT_TRUE(waitFor([&]
                        { return !isConnected(venue.registry, kClient); }));
    ASSERT_TRUE(client.connectTo(port));
  }

  Frame read() { return Frame{client.read().bytes}; }
  void expectAccepted(OrderId id, uint64_t seq)
  {
    const Frame f = read();
    EXPECT_TRUE(f.is(Out::Accepted));
    EXPECT_EQ(f.orderId(), id);
    EXPECT_EQ(f.seq(), seq);
  }
  void order(OrderId id) { client.send(limit(id, Side::BUY, 90, 1, kClient)); }

  // The orders are 1 to `orders`.
  void expectSnapshot(uint32_t orders)
  {
    client.snapshotRequest();
    for (OrderId id = 1; id <= orders; ++id)
    {
      expectAccepted(id, 0);
    }
    const Frame f = read();
    const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(f.bytes.data(), f.bytes.size());
    ASSERT_TRUE(end.has_value());
    EXPECT_EQ(end->openOrders, orders);
  }

  int port{0};
  Perimeter venue;
  SbePeerOver<typename Transport::Connection> client;
};
#if defined(LRVX_VENUE_TLS)
using SbeTransports = ::testing::Types<OverTcp, OverTls>;
#else
using SbeTransports = ::testing::Types<OverTcp>;
#endif
TYPED_TEST_SUITE(SbeRequestsOverTheWire, SbeTransports, TransportName);

TYPED_TEST(SbeRequestsOverTheWire, TheFiftyFirstIsRefusedAndOrdersGoOn)
{
  ASSERT_NO_FATAL_FAILURE(this->open({.rateLimit = SessionRateLimit{}}));
  auto& client = this->client;
  this->order(1);
  this->expectAccepted(1, 1);
  for (int i = 0; i < kDefaultLimit && !this->HasFailure(); ++i)
  {
    if (i % 2 == 0)
    {
      client.resendRequest(1);
      this->expectAccepted(1, 1);
    }
    else
    {
      this->expectSnapshot(1);
    }
  }
  client.resendRequest(1);
  EXPECT_TRUE(isRefusedRequest(this->read()));
  client.snapshotRequest();
  EXPECT_TRUE(isRefusedRequest(this->read()));

  // As many orders as the gateway lets through, and each is the next report.
  for (OrderId id = 2; id <= kDefaultLimit && !this->HasFailure(); ++id)
  {
    this->order(id);
    this->expectAccepted(id, id);
  }

  ASSERT_NO_FATAL_FAILURE(this->connectAgain());
  client.resendRequest(1);
  EXPECT_TRUE(isRefusedRequest(this->read()));
  this->order(100);
  this->expectAccepted(100, kDefaultLimit + 1);
}

TYPED_TEST(SbeRequestsOverTheWire, AreAnsweredToAnAccountWhoseOrdersAreBanned)
{
  SessionRateLimit orders;
  orders.actionsPerWindow = 2;
  orders.windowNs = kHour;
  orders.banAfterRejects = 2;
  orders.banNs = kHour;
  ASSERT_NO_FATAL_FAILURE(this->open({.rateLimit = orders, .requestLimit = atMost(2)}));
  auto& client = this->client;
  for (OrderId id = 1; id <= 2; ++id)
  {
    this->order(id);
    this->expectAccepted(id, id);
  }
  for (OrderId id = 3; id <= 6; ++id)
  {
    this->order(id);
    const Frame f = this->read();
    EXPECT_TRUE(isRateLimited(f));
    EXPECT_EQ(f.orderId(), id);
    EXPECT_EQ(f.seq(), id);
  }
  client.resendRequest(1);
  for (uint64_t n = 1; n <= 6; ++n)
  {
    EXPECT_EQ(this->read().seq(), n);
  }
  this->expectSnapshot(2);
  client.snapshotRequest();
  EXPECT_TRUE(isRefusedRequest(this->read()));
}

// ---- the count, on a clock of its own ----

using Count = venue::detail::SbeRequestCount;
constexpr int64_t kStart = 1'000 * kSecond;

TEST(SbeRequestCount, TheWindowSlides)
{
  Count count(sbeRequestLimit());
  const auto sentAt = [](int i)
  { return kStart + i * kSecond / 10; };
  for (int i = 0; i < kDefaultLimit; ++i)
  {
    EXPECT_TRUE(count.take(kClient, sentAt(i)));
  }
  for (int i = 0; i < kDefaultLimit; ++i)
  {
    SCOPED_TRACE("request " + std::to_string(i));
    const int64_t old = sentAt(i) + 10 * kSecond;
    EXPECT_FALSE(count.take(kClient, old - 1));
    EXPECT_TRUE(count.take(kClient, old));
    EXPECT_FALSE(count.take(kClient, old)) << "two for one";
  }
}

TEST(SbeRequestCount, RefusalsDoNotPutOffTheNextAnswer)
{
  Count count(sbeRequestLimit());
  for (int i = 0; i < kDefaultLimit; ++i)
  {
    EXPECT_TRUE(count.take(kClient, kStart));
  }
  for (int64_t i = 0; i < 1000; ++i)
  {
    EXPECT_FALSE(count.take(kClient, kStart + i * kSecond / 100));
  }
  for (int i = 0; i < kDefaultLimit; ++i)
  {
    EXPECT_TRUE(count.take(kClient, kStart + 10 * kSecond));
  }
  EXPECT_FALSE(count.take(kClient, kStart + 10 * kSecond));
}

TEST(SbeRequestCount, ABanLastsAsLongAsTheLimitSays)
{
  const SessionRateLimit limit;  // 3 refusals, 180 seconds
  Count count(limit);
  for (int i = 0; i < kDefaultLimit; ++i)
  {
    EXPECT_TRUE(count.take(kClient, kStart));
  }
  for (int i = 0; i < 3; ++i)
  {
    EXPECT_FALSE(count.take(kClient, kStart));
  }
  EXPECT_FALSE(count.take(kClient, kStart + 10 * kSecond));
  EXPECT_FALSE(count.take(kClient, kStart + limit.banNs - 1));
  EXPECT_TRUE(count.take(kClient, kStart + limit.banNs));
}

// Every connection is read on a thread of its own.
TEST(SbeRequestCount, IsOneForAllThreads)
{
  constexpr uint64_t kAccounts = 2000;
  constexpr int kThreads = 4;
  Count count(sbeRequestLimit());
  std::atomic<int> passed{0};
  std::atomic<int> ready{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t)
  {
    threads.emplace_back(
        [&]
        {
          ++ready;
          while (ready.load() < kThreads)
          {
            std::this_thread::yield();
          }
          for (int i = 0; i < kDefaultLimit; ++i)
          {
            for (uint64_t account = 1; account <= kAccounts; ++account)
            {
              passed += count.take(account, kStart) ? 1 : 0;
            }
          }
        });
  }
  for (std::thread& t : threads)
  {
    t.join();
  }
  EXPECT_EQ(passed.load(), static_cast<int>(kAccounts) * kDefaultLimit);
}

}  // namespace
