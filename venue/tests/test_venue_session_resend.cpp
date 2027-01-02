/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Getting old reports again: how much of it a client may ask for, what happens
 * to the live reports meanwhile, when a client is given up as one that does
 * not read, and what a client is told whose numbers this run never gave. And
 * the account snapshot that replaces them, taken from a venue that goes on.
 */
#include "support/session_venue.h"

#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/session_verbs.h"
#include "lrvx-venue/tcp_gateway.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t kAccount = 7;
constexpr size_t kKept = DeliveryConfig{}.resendLogCapacity;
constexpr int kSmallBuffer = 4096;

static_assert(DeliveryConfig{}.queueCapacity == 256 && kKept == 1024 &&
                  DeliveryConfig{}.replayCapacity == 8192,
              "these tests are about the defaults");

uint64_t slowConsumers(const Perimeter& venue)
{
  return venue.counters.slowConsumerDisconnects.load();
}

template <class Transport>
class FixResend : public ::testing::Test
{
 public:
  using Peer = FixPeer<typename Transport::Connection>;

  // A client that has logged on once and gone, `fills` reports later. Its next
  // Logon is answered with number fills + 2, and report `id` has number id + 1.
  void openWithHistory(Perimeter& venue, uint64_t fills)
  {
    port = venue.template openFix<Transport>({kAccount});
    ASSERT_TRUE(client.connectTo(port));
    client.logonWithReset();
    ASSERT_EQ(client.read().seq(), 1u);
    client.close();
    ASSERT_TRUE(waitFor([&]
                        { return !isConnected(venue.registry, kAccount); }));
    venue.fill(kAccount, 1, fills);
  }

  int port{0};
  Peer client;
};
TYPED_TEST_SUITE(FixResend, EveryTransport, TransportName);

// The replay of reports `first`..`last` in one piece, as [front, back] of `all`.
void expectWholeReplay(const std::vector<FixMessage>& all, uint64_t first, uint64_t last)
{
  std::vector<FixMessage> replay;
  for (const FixMessage& m : all)
  {
    if (m.possDup() && m.type() == "8")
    {
      replay.push_back(m);
    }
  }
  EXPECT_EQ(ordersOf(replay), range(first, last));
  EXPECT_EQ(numbersOf(replay), range(first + 1, last + 1));
}

// ---- the whole log at once ----

TYPED_TEST(FixResend, TheWholeLogIsResentWithTheDefaultQueue)
{
  constexpr uint64_t kFills = kKept + 76;
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kFills));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  EXPECT_EQ(client.read().seq(), kFills + 2);

  client.resendRequest(2);
  const FixMessage trimmed = client.read();
  EXPECT_EQ(trimmed.type(), "4");
  EXPECT_EQ(trimmed.seq(), 2u);
  EXPECT_EQ(trimmed.number(36), kFills - kKept + 2);
  expectWholeReplay(client.read(kKept), kFills - kKept + 1, kFills);
  const FixMessage reply = client.read();
  EXPECT_EQ(reply.type(), "4");
  EXPECT_EQ(reply.seq(), kFills + 2);
  EXPECT_EQ(client.readAll().size(), 1u);
  EXPECT_EQ(slowConsumers(venue), 0u);
}

TYPED_TEST(FixResend, LiveReportsComeBehindAReplayAndInOrder)
{
  constexpr OrderId kLive = 5000;
  constexpr size_t kLiveFills = 100;
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kKept));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  client.read();

  std::thread live([&]
                   {
                     for (size_t i = 0; i < kLiveFills; ++i)
                     {
                       venue.fill(kAccount, kLive + i);
                       std::this_thread::sleep_for(std::chrono::microseconds(20));
                     } });
  client.resendRequest(2);
  std::vector<FixMessage> all;
  std::vector<FixMessage> fresh;
  FixMessage m;
  while (fresh.size() < kLiveFills && client.read(m) == Got::Message)
  {
    all.push_back(m);
    if (!m.possDup())
    {
      fresh.push_back(m);
    }
  }
  live.join();
  for (const FixMessage& more : client.readAll())
  {
    all.push_back(more);
  }

  EXPECT_EQ(ordersOf(fresh), range(kLive, kLive + kLiveFills - 1));
  EXPECT_EQ(numbersOf(fresh), range(kKept + 3, kKept + 2 + kLiveFills));

  const auto isReplay = [](const FixMessage& x)
  { return x.possDup(); };
  const auto first = std::find_if(all.begin(), all.end(), isReplay);
  const auto last = std::find_if(all.rbegin(), all.rend(), isReplay).base();
  ASSERT_NE(first, all.end()) << "nothing was resent";
  EXPECT_TRUE(std::all_of(first, last, isReplay)) << "a live report is in the middle of the replay";
  uint64_t next = 2;
  for (auto it = first; it != last; ++it)
  {
    EXPECT_EQ(it->seq(), next);
    next = it->type() == "4" ? it->number(36) : it->seq() + 1;
  }
  EXPECT_GE(next, kKept + 3);
  EXPECT_EQ(slowConsumers(venue), 0u);
}

// What a client asked for before it was given up still arrives: a socket that
// is shut down can have hundreds of requests in its receive buffer.
class GivenUp : public ::testing::Test
{
 public:
  GivenUp()
  {
    writer = registry.attach(
        kAccount,
        [this](const OutboundEvent&, uint64_t seq, int64_t, std::vector<uint8_t>& out)
        {
          ++encoded;
          out.assign(1, static_cast<uint8_t>(seq));
          return true;
        },
        [](const uint8_t*, size_t)
        { return true; }, [] {});
    registry.route(fillOf(kAccount, 1));
    registry.route(fillOf(kAccount, 2));
    encoded = 0;
  }

  bool replay()
  {
    return registry.replay(writer, 1, 0,
                           [this](const std::vector<SessionRegistry::Logged>& events, uint64_t)
                           {
                             built += events.size();
                             return Frames{{1}};
                           });
  }

  GatewayCounters counters;
  SessionRegistry registry{DeliveryConfig{}, &counters};
  std::shared_ptr<SessionWriter> writer;
  size_t encoded{0};
  size_t built{0};
};

TEST_F(GivenUp, ItsResendRequestsCostNothing)
{
  using Result = SessionRegistry::ResendResult;
  EXPECT_TRUE(registry.live(kAccount));
  EXPECT_TRUE(replay());
  EXPECT_EQ(registry.resendFrom(kAccount, 1), Result::Served);
  EXPECT_EQ(built, 2u);
  EXPECT_EQ(encoded, 2u);
  EXPECT_EQ(counters.resendServed.load(), 2u);

  writer->kill();
  EXPECT_FALSE(registry.live(kAccount));
  for (int i = 0; i < 200; ++i)
  {
    EXPECT_FALSE(replay());
    EXPECT_EQ(registry.resendFrom(kAccount, 1), Result::NoSession);
  }
  EXPECT_EQ(built, 2u);
  EXPECT_EQ(encoded, 2u);
  EXPECT_EQ(counters.resendServed.load(), 2u);
}

TEST_F(GivenUp, ItsSnapshotRequestsDoNotReachTheEngine)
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
  const SessionVerbHandler verbs = makeSbeSessionVerbs(engine);
  std::vector<uint8_t> request;
  SbeOrderEntryCodec::encodeSnapshotRequest(request);
  const auto ask = [&]
  { return verbs(request.data(), request.size(), kAccount, registry); };

  EXPECT_TRUE(ask());
  EXPECT_EQ(engine.asked, 1);
  writer->kill();
  EXPECT_TRUE(ask()) << "a session verb all the same, not an order";
  EXPECT_EQ(engine.asked, 1);
}

// A report that fires while the resend is being put together.
TEST(Resend, AReportThatFiresMeanwhileComesBehindIt)
{
  SessionRegistry registry;
  std::vector<uint8_t> written;  // one byte per frame, its number
  const auto writer = registry.attach(
      kAccount,
      [](const OutboundEvent&, uint64_t seq, int64_t, std::vector<uint8_t>& out)
      {
        out.assign(1, static_cast<uint8_t>(seq));
        return true;
      },
      [&](const uint8_t* p, size_t)
      {
        written.push_back(*p);
        return true;
      },
      [] {});
  registry.route(fillOf(kAccount, 1));
  registry.route(fillOf(kAccount, 2));
  EXPECT_TRUE(registry.replay(writer, 1, 0,
                              [&](const std::vector<SessionRegistry::Logged>& events, uint64_t to)
                              {
                                EXPECT_EQ(events.size(), 2u);
                                EXPECT_EQ(to, 2u);
                                registry.route(fillOf(kAccount, 3));
                                return Frames{{101}, {102}};
                              }));
  registry.route(fillOf(kAccount, 4));
  registry.detach(writer);
  writer->stop();
  EXPECT_EQ(written, (std::vector<uint8_t>{1, 2, 101, 102, 3, 4}));
}

TYPED_TEST(FixResend, ARefusalIsRepeatedInTheWordsItWasFirstSentWith)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, 0));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  EXPECT_EQ(client.read().seq(), 2u);
  OrderRejected refusal;
  refusal.id = 5;
  refusal.symbol = kJournalSymbol;
  refusal.reason = RejectReason::RateLimited;
  refusal.account = kAccount;
  venue.registry.send(kAccount, OutboundEvent{refusal}, "wait 250 ms");
  EXPECT_EQ(client.read()[58], "wait 250 ms");
  client.resendRequest(3);
  const FixMessage again = client.read();
  EXPECT_EQ(again.seq(), 3u);
  EXPECT_TRUE(again.possDup());
  EXPECT_EQ(again[58], "wait 250 ms");
}

TYPED_TEST(FixResend, ARepeatedReportSaysWhenItWasFirstSent)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, 0));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  EXPECT_EQ(client.read().seq(), 2u);
  venue.fill(kAccount, 1);
  const FixMessage first = client.read();
  std::this_thread::sleep_for(Millis(20));
  client.resendRequest(3);
  const FixMessage again = client.read();
  EXPECT_EQ(again.seq(), 3u);
  EXPECT_EQ(again[122], first[52]);
  EXPECT_NE(again[52], first[52]);
}

TYPED_TEST(FixResend, ARequestFromZeroIsOneFromTheFirstNumber)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, 3));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  EXPECT_EQ(client.read().seq(), 5u);
  client.resendRequest(0);
  expectGapFill(client.read(), 1, 2);
  expectRepeatedFills(client.read(3), 2, {1, 2, 3});
  expectGapFill(client.read(), 5, 6);
}

TYPED_TEST(FixResend, ARequestBeyondTheLastNumberIsAnsweredUpToTheLastNumber)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, 3));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  EXPECT_EQ(client.read().seq(), 5u);
  client.resendRequest(3, 1000);
  expectRepeatedFills(client.read(2), 3, {2, 3});
  expectGapFill(client.read(), 5, 6);
  venue.fill(kAccount, 4);
  expectNewFills(client.read(1), 6, {4});
}

TYPED_TEST(FixResend, ARequestForNothingHoldsNothingUp)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, 0));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  EXPECT_EQ(client.read().seq(), 2u);
  client.resendRequest(3);  // the number of the next message
  client.resendRequest(2, 1);
  client.resendRequest(1000);
  expectNothingMore(client, 3);
  venue.fill(kAccount, 1);
  expectNewFills(client.read(1), 4, {1});
}

// The queue of a client that has a replay to read still takes as many live
// reports as before.
TYPED_TEST(FixResend, AReplayLeavesTheQueueToTheLiveReports)
{
  constexpr uint64_t kFills = 800;  // what follows must not push any out of the log
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kFills));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port, kSmallBuffer));
  client.logon();
  client.read();
  client.resendRequest(2);
  std::vector<FixMessage> replay = {client.read()};  // it has begun
  venue.fill(kAccount, 5000, 5199);

  for (const FixMessage& m : client.read(kFills - 1))
  {
    replay.push_back(m);
  }
  expectWholeReplay(replay, 1, kFills);
  client.read();  // the number of the Logon reply, filled over
  const std::vector<FixMessage> live = client.read(200);
  EXPECT_EQ(ordersOf(live), range(5000, 5199));
  EXPECT_EQ(numbersOf(live), range(kFills + 3, kFills + 202));
  EXPECT_EQ(slowConsumers(venue), 0u);
}

// ---- how much may be outstanding ----

TYPED_TEST(FixResend, ReplaysUpToTheCapacityWaitForAClientThatIsSlow)
{
  constexpr uint64_t kFills = 1000;
  constexpr int kRequests = 8;
  static_assert(kRequests * (kFills + 1) <= DeliveryConfig{}.replayCapacity);
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kFills));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port, kSmallBuffer));
  client.logon();
  client.read();
  const uint64_t before = venue.counters.resendServed.load();
  for (int i = 0; i < kRequests; ++i)
  {
    client.resendRequest(2, kFills + 1);
  }
  ASSERT_TRUE(waitFor([&]
                      { return venue.counters.resendServed.load() == before + kRequests; }));
  for (int i = 0; i < kRequests && !this->HasFailure(); ++i)
  {
    expectWholeReplay(client.read(kFills), 1, kFills);
  }
  EXPECT_EQ(slowConsumers(venue), 0u);
}

TYPED_TEST(FixResend, AClientThatReadsMayAskForAnySizeAgainAndAgain)
{
  constexpr uint64_t kFills = 300;
  DeliveryConfig delivery;
  delivery.replayCapacity = 1;
  Perimeter venue(delivery);
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kFills));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port));
  client.logon();
  client.read();
  for (int i = 0; i < 30 && !this->HasFailure(); ++i)
  {
    SCOPED_TRACE("request " + std::to_string(i));
    client.resendRequest(2, kFills + 1);
    expectWholeReplay(client.read(kFills), 1, kFills);
  }
  EXPECT_EQ(slowConsumers(venue), 0u);
}

TYPED_TEST(FixResend, AskingAgainAndAgainWithoutReadingEndsTheConnection)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kKept));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port, kSmallBuffer));
  client.logon();
  for (int i = 0; i < 200 && slowConsumers(venue) == 0 && client.resendRequest(2); ++i)
  {
    std::this_thread::sleep_for(Millis(1));
  }
  EXPECT_TRUE(waitFor([&]
                      { return slowConsumers(venue) == 1; }));
  EXPECT_TRUE(waitFor([&]
                      { return !isConnected(venue.registry, kAccount); }));
}

TYPED_TEST(FixResend, LiveReportsBehindAReplayNobodyReadsEndTheConnection)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, kKept));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port, kSmallBuffer));
  client.logon();
  client.read();
  client.resendRequest(2);
  EXPECT_EQ(client.read().seq(), 2u);
  for (OrderId id = 5000; id <= 200'000 && slowConsumers(venue) == 0; ++id)
  {
    venue.fill(kAccount, id);
  }
  EXPECT_EQ(slowConsumers(venue), 1u);
  EXPECT_TRUE(waitFor([&]
                      { return !isConnected(venue.registry, kAccount); }));
}

TYPED_TEST(FixResend, LiveReportsAClientDoesNotReadEndTheConnection)
{
  Perimeter venue;
  ASSERT_NO_FATAL_FAILURE(this->openWithHistory(venue, 0));
  auto& client = this->client;
  ASSERT_TRUE(client.connectTo(this->port, kSmallBuffer));
  client.logon();
  client.read();
  for (OrderId id = 1; id <= 200'000 && slowConsumers(venue) == 0; ++id)
  {
    venue.fill(kAccount, id);
  }
  EXPECT_EQ(slowConsumers(venue), 1u);
  EXPECT_TRUE(waitFor([&]
                      { return !isConnected(venue.registry, kAccount); }));
}

// ---- the queue of one connection ----

// A connection whose peer reads nothing until it is told to: the first frame is
// being written, whatever comes after it stays in the queue.
class StalledPeer
{
 public:
  explicit StalledPeer(const DeliveryConfig& delivery)
      : writer(
            [this](const uint8_t*, size_t)
            {
              writes.fetch_add(1);
              reads_.wait();
              return true;
            },
            [this]
            { closed.fetch_add(1); }, delivery, &counters)
  {
    EXPECT_TRUE(writer.enqueue(frame()));
    EXPECT_TRUE(waitFor([&]
                        { return writes.load() == 1; }));
  }
  ~StalledPeer() { readAll(); }

  static std::vector<uint8_t> frame() { return {0}; }

  void readAll()
  {
    if (!reading_)
    {
      reading_ = true;
      read_.set_value();
    }
    writer.stop();
  }

 private:
  std::promise<void> read_;
  std::shared_future<void> reads_{read_.get_future()};
  bool reading_{false};

 public:
  std::atomic<int> writes{0};
  std::atomic<int> closed{0};
  GatewayCounters counters;
  SessionWriter writer;
};

TEST(ConnectionQueue, TakesAsManyLiveFramesAsItsCapacityAndNoMore)
{
  DeliveryConfig delivery;
  delivery.queueCapacity = 4;
  StalledPeer peer(delivery);
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_TRUE(peer.writer.enqueue(StalledPeer::frame())) << "frame " << i;
  }
  EXPECT_FALSE(peer.writer.dead());
  EXPECT_FALSE(peer.writer.enqueue(StalledPeer::frame()));
  EXPECT_TRUE(peer.writer.dead());
  EXPECT_FALSE(peer.writer.enqueue(StalledPeer::frame()));
  EXPECT_FALSE(peer.writer.enqueueReplay({StalledPeer::frame()}));
  EXPECT_EQ(peer.closed.load(), 1);
  EXPECT_EQ(peer.counters.slowConsumerDisconnects.load(), 1u) << "one connection is counted once";
  peer.readAll();
  EXPECT_EQ(peer.writes.load(), 1) << "written to a connection that was given up";
}

TEST(ConnectionQueue, ReplaysMayFillTheReplayCapacityToTheLastFrame)
{
  DeliveryConfig delivery;
  delivery.replayCapacity = 4;
  StalledPeer peer(delivery);
  const Frames two(2, StalledPeer::frame());
  EXPECT_TRUE(peer.writer.enqueueReplay(two));
  EXPECT_TRUE(peer.writer.enqueueReplay(two));
  EXPECT_FALSE(peer.writer.dead());
  EXPECT_FALSE(peer.writer.enqueueReplay({StalledPeer::frame()}));
  EXPECT_TRUE(peer.writer.dead());
}

TEST(ConnectionQueue, AWriteThatFailsShutsTheConnectionDown)
{
  std::atomic<int> closed{0};
  SessionWriter writer([](const uint8_t*, size_t)
                       { return false; },
                       [&]
                       { closed.fetch_add(1); }, DeliveryConfig{});
  EXPECT_TRUE(writer.enqueue({0}));
  EXPECT_TRUE(waitFor([&]
                      { return closed.load() == 1; }))
      << "the reader of the connection is not told";
  EXPECT_FALSE(writer.enqueue({0}));
}

// Whoever hears "yes" counts the report as sent.
TEST(ConnectionQueue, NothingIsTakenAfterStop)
{
  std::atomic<int> written{0};
  SessionWriter writer(
      [&](const uint8_t*, size_t)
      {
        written.fetch_add(1);
        return true;
      },
      [] {}, DeliveryConfig{});
  EXPECT_TRUE(writer.enqueue({0}));
  writer.stop();
  EXPECT_EQ(written.load(), 1);
  EXPECT_FALSE(writer.enqueue({0}));
  EXPECT_FALSE(writer.enqueueReplay({{0}}));
  EXPECT_EQ(written.load(), 1);
}

// After stop() the descriptor is closed and can be somebody else's at once.
TEST(ConnectionQueue, StopWaitsForAShutdownThatIsUnderWay)
{
  std::atomic<bool> stopped{false};
  std::atomic<bool> stoppedTooSoon{false};
  std::thread stopping;
  std::unique_ptr<SessionWriter> writer;
  writer = std::make_unique<SessionWriter>(
      [](const uint8_t*, size_t)
      { return true; },
      [&]
      {
        stopping = std::thread([&]
                               {
                                 writer->stop();
                                 stopped.store(true); });
        stoppedTooSoon.store(waitFor([&]
                                     { return stopped.load(); }, Millis(200)));
      },
      DeliveryConfig{});
  writer->kill();
  ASSERT_TRUE(stopping.joinable());
  stopping.join();
  EXPECT_FALSE(stoppedTooSoon.load());
}

// ---- the same over SBE ----

class SbeResend : public ::testing::Test
{
 public:
  using Out = SbePeer::Out;

  // Report `id` has number `id`.
  void openWithHistory(uint64_t fills, int receiveBuffer = 0, const Endpoint& how = {})
  {
    const int port = venue.openSbe({kAccount}, how);
    ASSERT_TRUE(client.connectTo(port));
    ASSERT_TRUE(waitFor([&]
                        { return isConnected(venue.registry, kAccount); }));
    client.close();
    ASSERT_TRUE(waitFor([&]
                        { return !isConnected(venue.registry, kAccount); }));
    venue.fill(kAccount, 1, fills);
    ASSERT_TRUE(client.connectTo(port, receiveBuffer));
    ASSERT_TRUE(waitFor([&]
                        { return isConnected(venue.registry, kAccount); }));
  }

  void expectReports(uint64_t first, uint64_t last)
  {
    for (uint64_t n = first; n <= last && !HasFailure(); ++n)
    {
      const SbePeer::Frame f = client.read();
      EXPECT_TRUE(f.is(Out::Executed));
      EXPECT_EQ(f.seq(), n);
      EXPECT_EQ(f.orderId(), n);
    }
  }

  // The last number the venue names.
  uint64_t expectSnapshotRequired()
  {
    const SbePeer::Frame f = client.read();
    EXPECT_TRUE(f.is(Out::SnapshotRequired))
        << "template " << SbeOrderEntryCodec::templateId(f.bytes.data(), f.bytes.size());
    return sbe::getU64(f.bytes.data() + sbe::kHeaderSize);
  }

  Perimeter venue;
  SbePeer client;
};

TEST_F(SbeResend, TheWholeLogIsResentWithTheDefaultQueue)
{
  constexpr uint64_t kFills = kKept + 76;
  ASSERT_NO_FATAL_FAILURE(openWithHistory(kFills));
  client.resendRequest(kFills - kKept + 1);
  expectReports(kFills - kKept + 1, kFills);
  EXPECT_TRUE(client.isSilent());
  EXPECT_EQ(slowConsumers(venue), 0u);
}

TEST_F(SbeResend, LiveReportsComeBehindAReplayAndInOrder)
{
  constexpr uint64_t kLast = kKept + 100;
  ASSERT_NO_FATAL_FAILURE(openWithHistory(kKept));
  std::thread live([&]
                   {
                     for (uint64_t id = kKept + 1; id <= kLast; ++id)
                     {
                       venue.fill(kAccount, id);
                       std::this_thread::sleep_for(std::chrono::microseconds(20));
                     } });
  // A live report trims the log, so the first number asked for has to be one
  // that is kept to the end.
  client.resendRequest(101);
  std::vector<uint64_t> numbers;
  SbePeer::Frame f;
  while ((numbers.empty() || numbers.back() != kLast ||
          std::find(numbers.begin(), numbers.end(), 101u) == numbers.end()) &&
         client.read(f) == Got::Message)
  {
    numbers.push_back(f.seq());
  }
  live.join();
  const auto replay = std::find(numbers.begin(), numbers.end(), 101u);
  EXPECT_EQ(std::vector<uint64_t>(replay, numbers.end()), range(101, kLast));
  for (auto it = numbers.begin(); it != replay; ++it)
  {
    EXPECT_EQ(*it, kKept + 1 + static_cast<uint64_t>(it - numbers.begin()));
  }
  EXPECT_EQ(slowConsumers(venue), 0u);
}

TEST_F(SbeResend, AskingAgainAndAgainWithoutReadingEndsTheConnection)
{
  ASSERT_NO_FATAL_FAILURE(openWithHistory(kKept, kSmallBuffer,
                                          {.requestLimit = SessionRateLimit::off()}));
  for (int i = 0; i < 400 && slowConsumers(venue) == 0 && client.resendRequest(1); ++i)
  {
    std::this_thread::sleep_for(Millis(1));
  }
  EXPECT_TRUE(waitFor([&]
                      { return slowConsumers(venue) == 1; }));
}

TEST_F(SbeResend, AskingBeyondTheLastNumberIsAnsweredWithSnapshotRequired)
{
  ASSERT_NO_FATAL_FAILURE(openWithHistory(3));
  client.resendRequest(3);
  expectReports(3, 3);
  client.resendRequest(4);
  EXPECT_TRUE(client.isSilent()) << "the client has everything";
  client.resendRequest(5);
  EXPECT_EQ(expectSnapshotRequired(), 3u);
  client.resendRequest(1'000'000);
  EXPECT_EQ(expectSnapshotRequired(), 3u);

  using Result = SessionRegistry::ResendResult;
  EXPECT_EQ(venue.registry.resendFrom(kAccount, 4), Result::Served);
  EXPECT_EQ(venue.registry.resendFrom(kAccount, 5), Result::TooOld);
}

TEST_F(SbeResend, AStreamThatHasSentNothingIsAskedFromOne)
{
  ASSERT_NO_FATAL_FAILURE(openWithHistory(0));
  client.resendRequest(1);
  EXPECT_TRUE(client.isSilent());
  client.resendRequest(2);
  EXPECT_EQ(expectSnapshotRequired(), 0u);
}

// ---- a snapshot is a replay too ----

class SbeSnapshot : public SbeResend
{
 public:
  static constexpr uint32_t kOrders = 1000;

  void openWithOrders(int receiveBuffer = 0, const Endpoint& how = {})
  {
    const int port = venue.openSbe({kAccount}, how);
    for (OrderId id = 1; id <= kOrders; ++id)
    {
      const double off = 1.0 + 0.01 * static_cast<double>(id % 400);
      venue.submit(limit(id, id % 2 == 1 ? Side::BUY : Side::SELL,
                         id % 2 == 1 ? 100.0 - off : 100.0 + off, 1, kAccount));
    }
    ASSERT_TRUE(client.connectTo(port, receiveBuffer));
    ASSERT_TRUE(waitFor([&]
                        { return isConnected(venue.registry, kAccount); }));
  }
};

TEST_F(SbeSnapshot, AThousandOpenOrdersArriveWithTheDefaultQueue)
{
  ASSERT_NO_FATAL_FAILURE(openWithOrders());
  for (int i = 0; i < 3 && !HasFailure(); ++i)
  {
    client.snapshotRequest();
    std::set<uint64_t> orders;
    for (uint32_t n = 0; n < kOrders && !HasFailure(); ++n)
    {
      const SbePeer::Frame f = client.read();
      EXPECT_TRUE(f.is(Out::Accepted));
      EXPECT_EQ(f.seq(), 0u);
      orders.insert(f.orderId());
    }
    EXPECT_EQ(std::vector<uint64_t>(orders.begin(), orders.end()), range(1, kOrders));
    const SbePeer::Frame f = client.read();
    const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(f.bytes.data(), f.bytes.size());
    ASSERT_TRUE(end.has_value());
    EXPECT_EQ(end->openOrders, kOrders);
    EXPECT_EQ(end->lastSeq, venue.registry.lastSeq(kAccount));
  }
  EXPECT_EQ(slowConsumers(venue), 0u);
}

TEST_F(SbeSnapshot, StopOrdersThatWaitForTheirPriceArriveToo)
{
  const int port = venue.openSbe({kAccount});
  venue.submit(limit(1, Side::BUY, 99, 1, kAccount));
  InboundCommand stop = limit(2, Side::BUY, 0, 1, kAccount);
  std::get<NewOrder>(stop).type = OrderType::STOP_MARKET;
  std::get<NewOrder>(stop).triggerPrice = Price::fromDouble(105);
  venue.submit(stop);
  ASSERT_TRUE(client.connectTo(port));
  client.snapshotRequest();
  for (const uint64_t id : {1u, 2u})
  {
    const SbePeer::Frame f = client.read();
    EXPECT_TRUE(f.is(Out::Accepted));
    EXPECT_EQ(f.orderId(), id);
  }
  const SbePeer::Frame f = client.read();
  const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(f.bytes.data(), f.bytes.size());
  ASSERT_TRUE(end.has_value());
  EXPECT_EQ(end->openOrders, 2u);
}

TEST_F(SbeSnapshot, AskingAgainAndAgainWithoutReadingEndsTheConnection)
{
  ASSERT_NO_FATAL_FAILURE(openWithOrders(kSmallBuffer, {.requestLimit = SessionRateLimit::off()}));
  for (int i = 0; i < 400 && slowConsumers(venue) == 0 && client.snapshotRequest(); ++i)
  {
    std::this_thread::sleep_for(Millis(1));
  }
  EXPECT_TRUE(waitFor([&]
                      { return slowConsumers(venue) == 1; }));
}

// ---- numbers of another run ----

// A venue on the files of `dir` with an SBE endpoint for account 1 instead of
// the FIX ones.
class SbeVenue
{
 public:
  explicit SbeVenue(const JournalDir& dir, bool sidecar = true, bool ownThreads = false,
                    const SessionRateLimit& requestLimit = sbeRequestLimit())
      : venue_(dir, VenueSetup{.sessions = {}, .sidecar = sidecar, .ownThreads = ownThreads}),
        gateway_(sbeDecoder(), 1)
  {
    gateway_.setDelivery(&venue_.registry, sbeEncoder());
    gateway_.setSessionVerbs(makeSbeSessionVerbs(venue_.shard(), requestLimit));
    gateway_.setRateLimit(SessionRateLimit::off());
    venue_.start();
  }
  ~SbeVenue() { gateway_.stop(); }

  void open()
  {
    ASSERT_GT(gateway_.start(0, [this](const InboundCommand& c, const auto&, int64_t)
                             { venue_.submit(c); }),
              0);
    ASSERT_TRUE(client.connectTo(gateway_.port()));
    ASSERT_TRUE(waitFor([&]
                        { return isConnected(venue_.registry, 1); }));
  }
  void stop()
  {
    gateway_.stop();
    venue_.stop();
  }
  // A report about account 1 that comes from the book.
  void report(OrderId id) { venue_.submit(order(id)); }

  ShardVenue<>::Shard& shard() { return venue_.shard(); }
  SessionRegistry& registry() { return venue_.registry; }
  uint64_t slowConsumers() const { return venue_.counters.slowConsumerDisconnects.load(); }

  // What the client is told when it asks from `n` on.
  bool answersSnapshotRequired(uint64_t n)
  {
    client.resendRequest(n);
    return client.read().is(SbePeer::Out::SnapshotRequired);
  }

  SbePeer client;

 private:
  ShardVenue<> venue_;
  TcpGateway gateway_;
};

TEST(NumbersOfAnotherRun, AfterACrashAnSbeClientIsAlwaysToldToTakeASnapshot)
{
  const JournalDir dir("resend_crashes");
  uint64_t highest = 0;
  OrderId id = 0;
  for (int run = 0; run < 6 && !::testing::Test::HasFailure(); ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    SbeVenue venue(dir);
    venue.report(++id);
    ASSERT_NO_FATAL_FAILURE(venue.open());
    if (run > 0)
    {
      for (const uint64_t from : {highest + 1, highest, highest / 2 + 1, uint64_t{1}})
      {
        EXPECT_TRUE(venue.answersSnapshotRequired(from)) << "from " << from;
      }
    }
    // Fewer reports in each run: a number that merely goes on from this run's
    // own count would be one the client has seen.
    for (int i = 0; i < 40 - 6 * run; ++i)
    {
      venue.report(++id);
      const uint64_t n = venue.client.read().seq();
      EXPECT_GT(n, highest) << "a number of an earlier run";
      highest = std::max(highest, n);
    }
  }
}

// Refusals by the session take numbers and leave no record in the journal, so
// the journal does not tell how far the numbers got.
TEST(NumbersOfAnotherRun, NumbersThatLeftNoRecordAreNotGivenAgain)
{
  const JournalDir dir("resend_refusals");
  {
    SbeVenue venue(dir);
    venue.report(1);
  }
  uint64_t highest = 0;
  for (int run = 0; run < 4 && !::testing::Test::HasFailure(); ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    SbeVenue venue(dir);
    ASSERT_NO_FATAL_FAILURE(venue.open());
    if (run > 0)
    {
      EXPECT_TRUE(venue.answersSnapshotRequired(highest + 1));
    }
    for (int i = 0; i < 40 - 10 * run; ++i)
    {
      venue.client.send(limit(9, Side::BUY, 90, 1, 55));
      const SbePeer::Frame refusal = venue.client.read();
      EXPECT_TRUE(refusal.is(SbePeer::Out::Rejected));
      EXPECT_GT(refusal.seq(), highest) << "a number of an earlier run";
      highest = std::max(highest, refusal.seq());
    }
  }
}

TEST(NumbersOfAnotherRun, AfterACleanStopAnSbeClientGoesOn)
{
  const JournalDir dir("resend_clean");
  uint64_t last = 0;
  {
    SbeVenue venue(dir);
    ASSERT_NO_FATAL_FAILURE(venue.open());
    for (OrderId id = 1; id <= 5; ++id)
    {
      venue.report(id);
      last = venue.client.read().seq();
    }
    EXPECT_EQ(last, 5u);
    venue.stop();
  }
  SbeVenue venue(dir);
  venue.report(6);
  ASSERT_NO_FATAL_FAILURE(venue.open());
  venue.client.resendRequest(last + 1);
  EXPECT_EQ(venue.client.read().seq(), last + 1);
  venue.report(7);
  EXPECT_EQ(venue.client.read().seq(), last + 2);
  EXPECT_TRUE(venue.answersSnapshotRequired(last));
}

TEST(NumbersOfAnotherRun, OnAnEmptyJournalTheFirstNumberIsOne)
{
  const JournalDir dir("resend_first");
  SbeVenue venue(dir);
  ASSERT_NO_FATAL_FAILURE(venue.open());
  venue.report(1);
  EXPECT_EQ(venue.client.read().seq(), 1u);
}

TEST(NumbersOfAnotherRun, WithoutASidecarTheFirstNumberIsOne)
{
  const JournalDir dir("resend_no_sidecar");
  for (OrderId id = 1; id <= 3; ++id)
  {
    SbeVenue venue(dir, /*sidecar*/ false);
    ASSERT_NO_FATAL_FAILURE(venue.open());
    venue.report(id);
    EXPECT_EQ(venue.client.read().seq(), 1u);
  }
}

// JSON carries no number, the stream behind it counts all the same.
TEST(NumbersOfAnotherRun, TheFirstJsonReportIsNumberOne)
{
  SessionRegistry registry;
  std::vector<uint64_t> numbers;
  std::string sent;
  const auto writer = registry.attach(
      kAccount,
      [&](const OutboundEvent& e, uint64_t seq, int64_t, std::vector<uint8_t>& out)
      {
        numbers.push_back(seq);
        sent = RestJson::encode(SymbolScales{}, e);
        out.assign(sent.begin(), sent.end());
        return !sent.empty();
      },
      [](const uint8_t*, size_t)
      { return true; }, [] {});
  registry.route(fillOf(kAccount, 1));
  registry.route(fillOf(kAccount, 2));
  EXPECT_EQ(numbers, range(1, 2));
  EXPECT_FALSE(sent.empty());
  registry.detach(kAccount, writer);
}

// ---- a snapshot of a venue that goes on trading ----

// Runs a step over and over on a thread of its own until it goes out of scope.
class Meanwhile
{
 public:
  explicit Meanwhile(std::function<void()> step)
      : thread_([this, step = std::move(step)]
                {
                  while (!over_.load())
                  {
                    step();
                  } })
  {
  }
  ~Meanwhile()
  {
    over_ = true;
    thread_.join();
  }

 private:
  std::atomic<bool> over_{false};
  std::thread thread_;
};

InboundCommand cancelOf(OrderId id, uint64_t account)
{
  CancelOrder c;
  c.id = id;
  c.symbol = kJournalSymbol;
  c.accountId = account;
  return InboundCommand{c};
}

// What a client has read up to the end of a snapshot.
struct SnapshotRead
{
  std::vector<uint64_t> orders;    // in the snapshot, sorted
  std::vector<uint64_t> accepted;  // orders in the reports that came before its end
  uint64_t lastReport{0};          // the highest number among those reports
  std::optional<SbeOrderEntryCodec::SnapshotEnd> end;

  // Adds to what was read before.
  void readOn(SbePeer& client)
  {
    orders.clear();
    end.reset();
    SbePeer::Frame f;
    while (!end && client.read(f) == Got::Message)
    {
      end = SbeOrderEntryCodec::decodeSnapshotEnd(f.bytes.data(), f.bytes.size());
      if (end)
      {
        break;
      }
      if (f.seq() == 0)
      {
        orders.push_back(f.orderId());
        continue;
      }
      EXPECT_EQ(f.seq(), lastReport + 1) << "a report is missing or out of its order";
      lastReport = f.seq();
      if (f.is(SbePeer::Out::Accepted))
      {
        accepted.push_back(f.orderId());
      }
    }
    std::sort(orders.begin(), orders.end());
  }
};

constexpr uint64_t kClient = 1;  // the account of SbeVenue's endpoint
constexpr Millis kAskFor{2000};
constexpr int kAskTimes = 2000;

TEST(SnapshotOfABusyVenue, HasEveryOrderAnAccountHolds)
{
  constexpr OrderId kOrders = 100;
  const JournalDir dir("snapshot_busy");
  SbeVenue venue(dir, /*sidecar*/ false, /*ownThreads*/ true, SessionRateLimit::off());
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    const double off = 1.0 + 0.01 * static_cast<double>(id);
    venue.shard().submit(id % 2 == 1 ? limit(id, Side::BUY, 100 - off, 1, kClient)
                                     : limit(id, Side::SELL, 100 + off, 1, kClient));
  }
  venue.shard().flush();
  ASSERT_NO_FATAL_FAILURE(venue.open());

  // Two others trade between the client's orders, and put orders among them
  // that are taken away again.
  OrderId next = 1000;
  std::atomic<uint64_t> trades{0};
  const auto countTrades = [&](const MatchingEngine<MatchingBook>& engine)
  { trades = engine.tradesGenerated(); };
  const Meanwhile trading(
      [&]
      {
        auto& shard = venue.shard();
        const OrderId first = next;
        next += 34;
        for (OrderId i = 0; i < 16; ++i)
        {
          const double off = 1.0 + 0.01 * static_cast<double>((first + i * 7) % 110);
          shard.submit(limit(first + 2 + 2 * i, Side::BUY, 100 - off, 1, 2));
          shard.submit(limit(first + 3 + 2 * i, Side::SELL, 100 + off, 1, 3));
        }
        shard.submit(limit(first, Side::SELL, 100, 2, 2));
        shard.submit(limit(first + 1, Side::BUY, 100, 2, 3));
        for (OrderId i = 0; i < 16; ++i)
        {
          shard.submit(cancelOf(first + 2 + 2 * i, 2));
          shard.submit(cancelOf(first + 3 + 2 * i, 3));
        }
      });

  const auto until = std::chrono::steady_clock::now() + kAskFor;
  SnapshotRead read;
  int taken = 0;
  while (taken < kAskTimes && std::chrono::steady_clock::now() < until && !::testing::Test::HasFailure())
  {
    SCOPED_TRACE("snapshot " + std::to_string(taken));
    ASSERT_TRUE(venue.client.snapshotRequest());
    read.readOn(venue.client);
    ASSERT_TRUE(read.end.has_value()) << "the snapshot has no end";
    EXPECT_EQ(read.orders, range(1, kOrders));
    EXPECT_EQ(read.end->openOrders, kOrders);
    EXPECT_EQ(read.end->positionQtyRaw, 0);
    EXPECT_EQ(read.end->account, kClient);
    ++taken;
  }
  EXPECT_GT(taken, 0);
  EXPECT_TRUE(venue.shard().query(countTrades));
  EXPECT_TRUE(waitFor([&]
                      { return trades.load() > 0; }))
      << "nobody traded meanwhile";
  EXPECT_FALSE(venue.shard().failed());
}

// The client's own orders keep coming. It counts on from lastSeq, so everything
// up to that number has to have reached it, and what it has been told is in.
TEST(SnapshotOfABusyVenue, IsNeverAheadOfTheReports)
{
  constexpr uint64_t kAdded = 1500;
  constexpr uint64_t kUnread = 64;  // far from what its queue takes
  const JournalDir dir("snapshot_numbers");
  SbeVenue venue(dir, /*sidecar*/ false, /*ownThreads*/ true, SessionRateLimit::off());
  ASSERT_NO_FATAL_FAILURE(venue.open());

  std::atomic<uint64_t> seen{0};
  OrderId next = 1;
  const Meanwhile adding(
      [&]
      {
        if (next > kAdded || next > seen.load() + kUnread)
        {
          std::this_thread::yield();
          return;
        }
        venue.shard().submit(
            limit(next, Side::BUY, 99 - 0.01 * static_cast<double>(next % 300), 1, kClient));
        ++next;
      });

  const auto until = std::chrono::steady_clock::now() + kAskFor;
  SnapshotRead read;
  while (read.accepted.size() < kAdded && std::chrono::steady_clock::now() < until &&
         !::testing::Test::HasFailure())
  {
    ASSERT_TRUE(venue.client.snapshotRequest());
    read.readOn(venue.client);
    ASSERT_TRUE(read.end.has_value()) << "the snapshot has no end";
    EXPECT_LE(read.end->lastSeq, read.lastReport) << "names a report the client has not had";
    EXPECT_EQ(read.end->openOrders, read.orders.size());
    EXPECT_EQ(read.orders, range(1, read.orders.size())) << "not a state between two orders";
    EXPECT_GE(read.orders.size(), read.accepted.size()) << "lacks an order that was reported";
    seen = read.lastReport;
  }
  EXPECT_GT(read.accepted.size(), 0u);
  EXPECT_EQ(venue.slowConsumers(), 0u);
}

// An engine whose account is reported on while it is read.
struct ReportsWhileRead
{
  auto snapshotAccount(uint64_t account) const
  {
    registry.route(fillOf(account, 2));
    return engine.snapshotAccount(account);
  }
  const SymbolConfig& config() const { return engine.config(); }

  SessionRegistry& registry;
  MatchingEngine<MatchingBook> engine{journalConfig(), [](const OutboundEvent&) {}};
};

// ---- who may be asked ----

// The frames one request is answered with.
template <class Ask>
Frames answerTo(SessionRegistry& registry, Ask&& ask)
{
  Frames sent;
  const auto writer = registry.attach(
      kClient, sbeEncoder(),
      [&sent](const uint8_t* p, size_t n)
      {
        sent.emplace_back(p, p + n);
        return true;
      },
      [] {});
  ask();
  registry.detach(writer);
  writer->stop();
  return sent;
}

std::vector<uint8_t> snapshotRequest()
{
  std::vector<uint8_t> f;
  SbeOrderEntryCodec::encodeSnapshotRequest(f);
  return f;
}

// A report that comes while the engine is read goes out ahead of the snapshot,
// and the client counts on from it.
TEST(SnapshotOfABusyVenue, CountsTheReportsThatCameWhileItWasTaken)
{
  SessionRegistry registry;
  const ReportsWhileRead engine{registry};
  const Frames sent = answerTo(registry, [&]
                               {
                                 registry.route(fillOf(kClient, 1));
                                 venue::detail::sendSbeSnapshot(engine, kClient, registry); });
  ASSERT_EQ(sent.size(), 3u);
  EXPECT_EQ(SbeOrderEntryCodec::seqOf(sent[1].data(), sent[1].size()), 2u);
  const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(sent[2].data(), sent[2].size());
  ASSERT_TRUE(end.has_value());
  EXPECT_EQ(end->lastSeq, 2u);
}

// The number given to the last frame of a replay is that of the report ahead of
// it in the stream, whatever is reported meanwhile.
TEST(SnapshotOfABusyVenue, EndsWithTheNumberOfTheReportAheadOfIt)
{
  constexpr int kReplays = 300;
  constexpr uint64_t kUnread = 64;
  SessionRegistry registry;
  std::atomic<uint64_t> routed{0};
  std::atomic<uint64_t> read{0};
  uint64_t ahead = 0;  // the writer's until it has stopped
  int ends = 0;
  int wrong = 0;
  const auto writer = registry.attach(
      kClient, sbeEncoder(),
      [&](const uint8_t* p, size_t n)
      {
        if (const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(p, n))
        {
          ++ends;
          wrong += end->lastSeq == ahead ? 0 : 1;
        }
        else
        {
          ahead = SbeOrderEntryCodec::seqOf(p, n);
          read = ahead;
        }
        return true;
      },
      [] {});
  {
    const Meanwhile reporting(
        [&]
        {
          if (routed.load() >= read.load() + kUnread)
          {
            std::this_thread::yield();
            return;
          }
          registry.route(fillOf(kClient, 1));
          ++routed;
        });
    for (int i = 0; i < kReplays; ++i)
    {
      const uint64_t before = read.load();
      ASSERT_TRUE(waitFor([&]
                          { return read.load() > before; }));
      ASSERT_TRUE(registry.enqueueReplay(
          kClient, Frames{},
          [](uint64_t lastSeq)
          {
            for (int n = 0; n < 20; ++n)
            {
              std::this_thread::yield();  // a chance for the others to get in between
            }
            SbeOrderEntryCodec::SnapshotEnd end;
            end.account = kClient;
            end.lastSeq = lastSeq;
            std::vector<uint8_t> frame;
            SbeOrderEntryCodec::encodeSnapshotEnd(end, frame);
            return frame;
          }));
    }
  }
  registry.detach(writer);
  writer->stop();
  EXPECT_EQ(ends, kReplays);
  EXPECT_EQ(wrong, 0);
}

TEST(SnapshotOfAShard, IsTheOneItsEngineWouldGive)
{
  InboundCommand stop = limit(6, Side::BUY, 0, 1, kClient);
  std::get<NewOrder>(stop).type = OrderType::STOP_MARKET;
  std::get<NewOrder>(stop).triggerPrice = Price::fromDouble(105);
  SymbolConfig config = journalConfig();
  config.linearPerp = true;  // so that an account has a position
  config.baseAsset = 0;
  config.quoteAsset = 1;
  config.initialMarginBps = 1000;
  config.maintenanceMarginBps = 500;
  std::vector<InboundCommand> commands;
  for (const uint64_t account : {kClient, uint64_t{2}})
  {
    Deposit money;
    money.accountId = account;
    money.asset = 1;
    money.amountRaw = Volume::fromDouble(1'000'000).raw();
    money.symbol = kJournalSymbol;
    commands.push_back(InboundCommand{money});
  }
  commands.insert(commands.end(),
                  {limit(1, Side::BUY, 99, 5, kClient), limit(2, Side::SELL, 99, 2, 2),
                   limit(3, Side::SELL, 104, 1, kClient), limit(4, Side::BUY, 98, 1, kClient),
                   limit(5, Side::BUY, 97, 1, 2), stop, cancelOf(4, kClient)});
  const std::vector<uint8_t> request = snapshotRequest();

  const JournalDir dir("snapshot_shard");
  struct Reports : IEngineEventListener
  {
    SessionRegistry registry;
    void onEngineEvent(const EngineEventMsg& e) override { registry.route(e.event); }
  } reports;
  Ledger shardMoney;
  const auto owned = std::make_unique<SequencedShard<>>(config, dir.base(), MatchingBook{},
                                                        Journal::Sync::Off, dir.clock());
  SequencedShard<>& shard = *owned;
  shard.setOwnThreads(false);
  shard.engine().setLedger(&shardMoney, 999);
  shard.subscribeOutbound(&reports);
  const SessionVerbHandler ofTheShard = makeSbeSessionVerbs(shard);
  shard.start();

  Perimeter plain({}, config);
  Ledger plainMoney;
  plain.engine.setLedger(&plainMoney, 999);
  const SessionVerbHandler ofTheEngine = makeSbeSessionVerbs(plain.engine);

  // The numbers of an account begin with its first session.
  answerTo(reports.registry, [] {});
  answerTo(plain.registry, [] {});
  for (const InboundCommand& c : commands)
  {
    shard.submit(c);
    plain.submit(c);
  }
  shard.flush();

  const Frames expected = answerTo(
      plain.registry,
      [&]
      { EXPECT_TRUE(ofTheEngine(request.data(), request.size(), kClient, plain.registry)); });
  const Frames got = answerTo(
      reports.registry,
      [&]
      {
        EXPECT_TRUE(ofTheShard(request.data(), request.size(), kClient, reports.registry));
        shard.flush();
      });
  ASSERT_EQ(expected.size(), 4u) << "two orders, a stop and the end";
  EXPECT_EQ(got, expected);
  ASSERT_FALSE(got.empty());
  const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(got.back().data(), got.back().size());
  ASSERT_TRUE(end.has_value());
  EXPECT_EQ(end->positionQtyRaw, Quantity::fromDouble(2).raw());
  EXPECT_EQ(end->positionEntryRaw, Price::fromDouble(99).raw());
  EXPECT_GT(end->lastSeq, 0u);
  shard.stop();
}

TEST(SnapshotOfAShard, IsNotGivenByOneThatHasStopped)
{
  const JournalDir dir("snapshot_stopped");
  ShardVenue<> venue(dir, VenueSetup{.sessions = {}, .sidecar = false});
  const SessionVerbHandler verbs = makeSbeSessionVerbs(venue.shard());
  venue.start();
  venue.submit(limit(1, Side::BUY, 99, 1, kClient));
  venue.stop();
  const std::vector<uint8_t> request = snapshotRequest();
  const Frames sent = answerTo(
      venue.registry, [&]
      { EXPECT_TRUE(verbs(request.data(), request.size(), kClient, venue.registry))
            << "a session verb all the same, not an order"; });
  EXPECT_TRUE(sent.empty());
}

// The connection may be gone by the time its request is read.
TEST(SnapshotOfAShard, IsConsumedWhenNobodyIsConnected)
{
  const JournalDir dir("snapshot_nobody");
  ShardVenue<> venue(dir, VenueSetup{.sessions = {}, .sidecar = false});
  MatchingEngine<MatchingBook> alone(journalConfig(), [](const OutboundEvent&) {});
  venue.start();
  const std::vector<uint8_t> request = snapshotRequest();
  const std::pair<const char*, SessionVerbHandler> handlers[] = {
      {"of a shard", makeSbeSessionVerbs(venue.shard())},
      {"of an engine", makeSbeSessionVerbs(alone)},
  };
  for (const auto& [what, verbs] : handlers)
  {
    EXPECT_TRUE(verbs(request.data(), request.size(), kClient, venue.registry))
        << what << ": a session verb all the same, not an order";
  }
}

// The engine of a shard belongs to the thread that matches.
TEST(SnapshotOfAShard, IsNotToBeHadFromItsEngine)
{
  const JournalDir dir("snapshot_engine");
  ShardVenue<> venue(dir, VenueSetup{.sessions = {}, .sidecar = false});
  try
  {
    makeSbeSessionVerbs(venue.shard().engine());
    ADD_FAILURE() << "accepted";
  }
  catch (const std::logic_error& e)
  {
    EXPECT_NE(std::string(e.what()).find("shard"), std::string::npos) << e.what();
  }
  MatchingEngine<MatchingBook> alone(journalConfig(), [](const OutboundEvent&) {});
  EXPECT_NO_THROW(makeSbeSessionVerbs(alone));
}

// ---- a client that asks faster than it is answered ----

// A connection of one account that keeps the snapshots it gets.
class Listener
{
 public:
  Listener(SessionRegistry& registry, uint64_t account)
      : registry_(registry),
        account_(account),
        writer_(registry.attach(
            account, sbeEncoder(),
            [this](const uint8_t* p, size_t n)
            {
              take(p, n);
              return true;
            },
            [] {}))
  {
  }
  ~Listener() { close(); }

  // The orders of every snapshot so far that has its end.
  std::vector<std::vector<uint64_t>> answers() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return answers_;
  }

  // The same once everything that is queued has come.
  std::vector<std::vector<uint64_t>> allAnswers()
  {
    EXPECT_FALSE(writer_->dead()) << "given up as a slow client";
    close();
    return answers();
  }

 private:
  void take(const uint8_t* p, size_t n)
  {
    std::lock_guard<std::mutex> lk(m_);
    if (const auto end = SbeOrderEntryCodec::decodeSnapshotEnd(p, n))
    {
      EXPECT_EQ(end->account, account_);
      EXPECT_EQ(end->openOrders, orders_.size());
      answers_.push_back(std::move(orders_));
      orders_.clear();
    }
    else if (SbeOrderEntryCodec::seqOf(p, n) == 0)
    {
      orders_.push_back(sbe::getU64(p + sbe::kHeaderSize));
    }
  }
  void close()
  {
    if (!closed_)
    {
      closed_ = true;
      registry_.detach(writer_);
      writer_->stop();
    }
  }

  SessionRegistry& registry_;
  uint64_t account_;
  mutable std::mutex m_;
  std::vector<uint64_t> orders_;
  std::vector<std::vector<uint64_t>> answers_;
  bool closed_{false};
  std::shared_ptr<SessionWriter> writer_;
};

using Shard = ShardVenue<>::Shard;
using Orders = std::vector<uint64_t>;
using Answers = std::vector<Orders>;

// Keeps the matching thread between two commands until it is let go.
class Held
{
 public:
  explicit Held(Shard& shard)
  {
    EXPECT_TRUE(shard.query(
        [gate = gate_](const MatchingEngine<MatchingBook>&)
        {
          gate->entered = true;
          gate->released.wait(false);
        }));
    EXPECT_TRUE(waitFor([&]
                        { return gate_->entered.load(); }));
  }
  ~Held() { letGo(); }
  void letGo()
  {
    gate_->released = true;
    gate_->released.notify_all();
  }

 private:
  struct Gate
  {
    std::atomic<bool> entered{false};
    std::atomic<bool> released{false};
  };
  std::shared_ptr<Gate> gate_{std::make_shared<Gate>()};
};

class SnapshotRequests : public ::testing::Test
{
 public:
  static constexpr uint64_t kOther = 2;

  static VenueSetup setup()
  {
    VenueSetup s;
    s.sessions = {};
    s.sidecar = false;
    s.ownThreads = true;
    // These are not about a client that does not keep up.
    s.delivery.queueCapacity = size_t{1} << 20;
    s.delivery.replayCapacity = size_t{1} << 20;
    return s;
  }

  void ask(uint64_t account = kClient)
  {
    EXPECT_TRUE(verbs(request.data(), request.size(), account, venue.registry));
  }
  void add(OrderId id, uint64_t account = kClient)
  {
    EXPECT_GE(venue.shard().submit(
                  limit(id, Side::BUY, 99 - 0.01 * static_cast<double>(id), 1, account)),
              0);
  }

  // Waits until every request so far is answered. The second round is for the
  // snapshots that the first one asked for.
  void settle()
  {
    for (int round = 0; round < 2; ++round)
    {
      const auto ran = std::make_shared<std::atomic<bool>>(false);
      ASSERT_TRUE(venue.shard().query([ran](const MatchingEngine<MatchingBook>&)
                                      { *ran = true; }));
      ASSERT_TRUE(waitFor([&]
                          { return ran->load(); }));
    }
  }

  const JournalDir dir{"snapshot_requests"};
  ShardVenue<> venue{dir, setup()};
  // Nor about one that asks too often.
  const SessionVerbHandler verbs{makeSbeSessionVerbs(venue.shard(), SessionRateLimit::off())};
  const std::vector<uint8_t> request{snapshotRequest()};
};

TEST_F(SnapshotRequests, ThatComeWhileOneWaitsGetOneAnswerTogether)
{
  venue.start();
  add(1);
  Listener client(venue.registry, kClient);
  {
    const Held held(venue.shard());
    for (int i = 0; i < 50; ++i)
    {
      ask();
    }
    EXPECT_TRUE(client.answers().empty());
  }
  ASSERT_NO_FATAL_FAILURE(settle());
  const Answers answers = client.allAnswers();
  ASSERT_FALSE(answers.empty());
  EXPECT_EQ(answers.size(), 2u);
  EXPECT_EQ(answers.back(), (Orders{1}));
}

TEST_F(SnapshotRequests, AreAnsweredWithWhatWasThereWhenTheLastOneCame)
{
  venue.start();
  Listener client(venue.registry, kClient);
  {
    const Held held(venue.shard());
    add(1);
    ask();
    add(2);
    ask();
    add(3);
    ask();
  }
  ASSERT_NO_FATAL_FAILURE(settle());
  const Answers answers = client.allAnswers();
  ASSERT_EQ(answers.size(), 2u);
  EXPECT_GE(answers.front().size(), 1u);
  EXPECT_EQ(answers.back(), (Orders{1, 2, 3}));
}

TEST_F(SnapshotRequests, OfOneAccountAreNotThoseOfAnother)
{
  venue.start();
  add(1);
  add(2, kOther);
  Listener client(venue.registry, kClient);
  Listener other(venue.registry, kOther);
  {
    const Held held(venue.shard());
    ask();
    ask(kOther);
    ask();
  }
  ASSERT_NO_FATAL_FAILURE(settle());
  EXPECT_EQ(client.allAnswers(), (Answers{{1}, {1}}));
  EXPECT_EQ(other.allAnswers(), (Answers{{2}}));
}

TEST_F(SnapshotRequests, AreAnsweredAgainAfterAnAnswer)
{
  venue.start();
  Listener client(venue.registry, kClient);
  Answers expected;
  Orders orders;
  const auto askTimes = [&](int times)
  {
    add(orders.size() + 1);
    orders.push_back(orders.size() + 1);
    {
      const Held held(venue.shard());
      for (int i = 0; i < times; ++i)
      {
        ask();
      }
    }
    settle();
    expected.insert(expected.end(), times > 1 ? 2 : 1, orders);
  };
  for (const int times : {1, 1, 3, 1, 2, 2, 1})
  {
    ASSERT_NO_FATAL_FAILURE(askTimes(times));
  }
  EXPECT_EQ(client.allAnswers(), expected);
}

// Two threads ask at once while the account's orders come in.
TEST_F(SnapshotRequests, FromTwoThreadsEndWithTheFinalState)
{
  constexpr OrderId kOrders = 400;
  constexpr int kMost = 500;  // of each thread while the orders come
  venue.start();
  Listener client(venue.registry, kClient);
  std::atomic<bool> allIn{false};
  std::atomic<size_t> asked{0};
  std::vector<std::thread> askers;
  for (int t = 0; t < 2; ++t)
  {
    askers.emplace_back(
        [&]
        {
          for (int i = 0; i < kMost && !allIn.load(); ++i)
          {
            ask();
            ++asked;
          }
          while (!allIn.load())
          {
            std::this_thread::yield();
          }
          ask();
          ++asked;
        });
  }
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    add(id);
  }
  allIn = true;
  for (std::thread& t : askers)
  {
    t.join();
  }
  ASSERT_NO_FATAL_FAILURE(settle());
  const Answers answers = client.allAnswers();
  ASSERT_GE(answers.size(), 1u);
  EXPECT_LE(answers.size(), asked.load());
  EXPECT_EQ(answers.back(), range(1, kOrders));
  size_t before = 0;
  for (const Orders& orders : answers)
  {
    EXPECT_GE(orders.size(), before) << "older than the answer ahead of it";
    before = orders.size();
  }
}

TEST_F(SnapshotRequests, OneThatWasRefusedDoesNotSilenceTheAccount)
{
  Listener client(venue.registry, kClient);
  ask();
  ask();  // the shard takes no queries before it starts
  venue.start();
  ask();
  ASSERT_NO_FATAL_FAILURE(settle());
  EXPECT_EQ(client.allAnswers(), (Answers{{}}));
}

TEST_F(SnapshotRequests, AStopDropsTheOnesThatWait)
{
  venue.start();
  Listener client(venue.registry, kClient);
  std::thread stopping;
  {
    const Held held(venue.shard());
    ask();
    ask();
    stopping = std::thread([&]
                           { venue.stop(); });
    // The stop has begun when the shard takes no more queries.
    EXPECT_TRUE(waitFor([&]
                        { return !venue.shard().query([](const MatchingEngine<MatchingBook>&) {}); }));
    ask();
  }
  stopping.join();
  EXPECT_EQ(client.allAnswers(), Answers{});
}

// A shard cannot be started twice, so this one is a list of what it was asked.
struct ListedQueries
{
  using Engine = MatchingEngine<MatchingBook>;

  bool query(std::function<void(const Engine&)> fn)
  {
    waiting.push_back(std::move(fn));
    return true;
  }
  void run()
  {
    const auto now = std::exchange(waiting, {});
    for (const auto& fn : now)
    {
      fn(engine);
    }
  }

  Engine engine{journalConfig(), [](const OutboundEvent&) {}};
  std::vector<std::function<void(const Engine&)>> waiting;
};

TEST(SnapshotRequestsOfAShard, TakeItsThreadTwiceAtMost)
{
  SessionRegistry registry;
  ListedQueries shard;
  const auto requests = std::make_shared<venue::detail::SbeSnapshotRequests>();
  Listener client(registry, kClient);
  for (int i = 0; i < 50; ++i)
  {
    venue::detail::querySbeSnapshot(shard, kClient, registry, requests);
  }
  EXPECT_EQ(shard.waiting.size(), 1u);
  shard.run();
  EXPECT_EQ(shard.waiting.size(), 1u);
  shard.run();
  EXPECT_EQ(shard.waiting.size(), 0u);
  EXPECT_EQ(client.allAnswers().size(), 2u);
}

TEST(SnapshotRequestsOfAShard, ThatAreDroppedDoNotSilenceTheAccount)
{
  SessionRegistry registry;
  ListedQueries shard;
  const auto requests = std::make_shared<venue::detail::SbeSnapshotRequests>();
  Listener client(registry, kClient);
  const auto ask = [&]
  { venue::detail::querySbeSnapshot(shard, kClient, registry, requests); };
  for (const int times : {1, 3})
  {
    for (int i = 0; i < times; ++i)
    {
      ask();
    }
    shard.waiting.clear();
  }
  // The one a run asks for is dropped too.
  ask();
  ask();
  shard.run();
  shard.waiting.clear();
  EXPECT_TRUE(shard.waiting.empty());

  ask();
  EXPECT_EQ(shard.waiting.size(), 1u);
  shard.run();
  EXPECT_TRUE(shard.waiting.empty()) << "answers a request that was dropped";
  EXPECT_EQ(client.allAnswers().size(), 2u);
}

}  // namespace
