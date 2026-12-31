/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An account that has a session of its own and is also one of those a bridge
 * speaks for: who gets its reports while the bridge is connected, while it is
 * away, and when it comes back.
 */
#include "support/session_venue.h"

#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/session_registry.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t kBridge = 7;  // the account the bridge logs on with
constexpr uint64_t kExtra = 8;
constexpr uint64_t kThird = 9;
const std::vector<uint64_t> kAll{kBridge, kExtra, kThird};

template <class Transport>
class BridgeAccounts : public ::testing::Test
{
 public:
  using Peer = FixPeer<typename Transport::Connection>;

  void SetUp() override
  {
    bridgePort = venue.openFix<Transport>(kAll);
    ownPort = venue.openFix<Transport>({kExtra});
    ASSERT_TRUE(bridge.connectTo(bridgePort));
    bridge.logonWithReset();
    expectReply(bridge.read(), 1);
  }

  void disconnectBridge() { disconnect(venue, bridge, kBridge); }

  // The connection itself may succeed, the venue ends it at once.
  bool isTurnedAway(int port)
  {
    (void)own.connectTo(port);
    return own.isClosed();
  }

  Perimeter venue;
  int bridgePort{0};
  int ownPort{0};
  Peer bridge;
  Peer own;
};
TYPED_TEST_SUITE(BridgeAccounts, EveryTransport, TransportName);

// ---- while the bridge is connected ----

TYPED_TEST(BridgeAccounts, AnAccountOfAConnectedBridgeGetsNoSessionOfItsOwn)
{
  for (uint64_t i = 1; i <= 3 && !this->HasFailure(); ++i)
  {
    SCOPED_TRACE("attempt " + std::to_string(i));
    EXPECT_TRUE(this->isTurnedAway(this->ownPort));
    this->venue.fill(kExtra, i);
    expectNewFills(this->bridge.read(1), i + 1, {i});
  }
  this->venue.fill(kBridge, 4);
  this->venue.fill(kThird, 5);
  expectNewFills(this->bridge.read(2), 5, {4, 5});
}

TYPED_TEST(BridgeAccounts, NobodyElseOpensASessionForTheAccountTheBridgeLogsOnWith)
{
  const int port = this->venue.template openFix<TypeParam>({kBridge});
  EXPECT_TRUE(this->isTurnedAway(port));
  this->venue.fill(kBridge, 1);
  this->venue.fill(kExtra, 2);
  expectNewFills(this->bridge.read(2), 2, {1, 2});
}

TYPED_TEST(BridgeAccounts, ABridgeThatConnectsAgainKeepsItsAccounts)
{
  typename TestFixture::Peer again;
  again.next = this->bridge.next;
  ASSERT_TRUE(again.connectTo(this->bridgePort));
  EXPECT_TRUE(this->bridge.isClosed()) << "one connection at a time";
  again.logon();
  expectReply(again.read(), 2);
  // The older connection winds up meanwhile, and must take nothing with it.
  for (OrderId id = 1; id <= 60; ++id)
  {
    this->venue.fill(id % 2 == 0 ? kExtra : kThird, id);
    std::this_thread::sleep_for(Millis(1));
  }
  expectNewFills(again.read(60), 3, range(1, 60));
}

// ---- while it is away ----

TYPED_TEST(BridgeAccounts, ReportsOfAllItsAccountsWaitForTheBridge)
{
  ASSERT_NO_FATAL_FAILURE(this->disconnectBridge());
  this->venue.fill(kExtra, 1);
  this->venue.fill(kBridge, 2);
  this->venue.fill(kThird, 3);
  this->venue.fill(kExtra, 4);

  ASSERT_TRUE(this->bridge.connectTo(this->bridgePort));
  this->bridge.logon();
  expectReply(this->bridge.read(), 6);
  this->bridge.resendRequest(2, 5);
  expectRepeatedFills(this->bridge.read(4), 2, {1, 2, 3, 4});
  this->venue.fill(kExtra, 5);
  expectNewFills(this->bridge.read(1), 7, {5});
}

TYPED_TEST(BridgeAccounts, AnAccountOfAnAbsentBridgeHasNumbersAndReportsOfItsOwn)
{
  this->venue.fill(kExtra, 1);
  this->venue.fill(kExtra, 2);
  expectNewFills(this->bridge.read(2), 2, {1, 2});
  ASSERT_NO_FATAL_FAILURE(this->disconnectBridge());

  ASSERT_TRUE(this->own.connectTo(this->ownPort));
  this->own.logonWithReset();
  expectReply(this->own.read(), 1);
  this->venue.fill(kBridge, 3);
  this->venue.fill(kExtra, 4);
  this->venue.fill(kThird, 5);
  this->venue.fill(kExtra, 6);
  expectNewFills(this->own.read(2), 2, {4, 6});
  expectNothingMore(this->own, 4);
}

TYPED_TEST(BridgeAccounts, AnAccountGoesOnWithItsOwnNumbersAfterTheBridgeWasBack)
{
  ASSERT_NO_FATAL_FAILURE(this->disconnectBridge());
  ASSERT_TRUE(this->own.connectTo(this->ownPort));
  this->own.logonWithReset();
  expectReply(this->own.read(), 1);
  this->venue.fill(kExtra, 1);
  expectNewFills(this->own.read(1), 2, {1});

  ASSERT_TRUE(this->bridge.connectTo(this->bridgePort));
  this->bridge.logon();
  expectReply(this->bridge.read(), 2);
  EXPECT_TRUE(this->own.isClosed());
  this->venue.fill(kExtra, 2);
  expectNewFills(this->bridge.read(1), 3, {2});
  ASSERT_NO_FATAL_FAILURE(this->disconnectBridge());

  ASSERT_TRUE(this->own.connectTo(this->ownPort));
  this->own.logon();
  expectReply(this->own.read(), 3);
  this->venue.fill(kExtra, 3);
  expectNewFills(this->own.read(1), 4, {3});
}

// ---- when it comes back ----

TYPED_TEST(BridgeAccounts, ABridgeThatComesBackTakesItsAccountsAndClosesTheirSessions)
{
  ASSERT_NO_FATAL_FAILURE(this->disconnectBridge());
  ASSERT_TRUE(this->own.connectTo(this->ownPort));
  this->own.logonWithReset();
  expectReply(this->own.read(), 1);
  this->venue.fill(kExtra, 1);
  this->venue.fill(kBridge, 2);
  expectNewFills(this->own.read(1), 2, {1});

  ASSERT_TRUE(this->bridge.connectTo(this->bridgePort));
  this->bridge.logon();
  expectReply(this->bridge.read(), 3);
  this->bridge.resendRequest(2, 2);
  expectRepeatedFills(this->bridge.read(1), 2, {2});

  EXPECT_TRUE(this->own.isClosed());
  for (OrderId id = 3; id <= 40; ++id)
  {
    this->venue.fill(kExtra, id);
    std::this_thread::sleep_for(Millis(1));
  }
  expectNewFills(this->bridge.read(38), 4, range(3, 40));
  EXPECT_TRUE(this->isTurnedAway(this->ownPort));
}

// ---- over SBE ----

TEST(SbeBridgeAccounts, AnAccountBelongsToTheBridgeWhileItIsConnected)
{
  Perimeter venue;
  const int bridgePort = venue.openSbe(kAll);
  const int ownPort = venue.openSbe({kExtra});
  SbePeer bridge;
  ASSERT_TRUE(bridge.connectTo(bridgePort));
  ASSERT_TRUE(waitFor([&]
                      { return isConnected(venue.registry, kBridge); }));
  SbePeer own;
  (void)own.connectTo(ownPort);
  EXPECT_TRUE(own.isClosed());
  venue.fill(kExtra, 1);
  const SbePeer::Frame first = bridge.read();
  EXPECT_EQ(first.seq(), 1u);
  EXPECT_EQ(first.orderId(), 1u);

  bridge.close();
  ASSERT_TRUE(waitFor([&]
                      { return !isConnected(venue.registry, kBridge); }));
  venue.fill(kExtra, 2);
  venue.fill(kThird, 3);
  ASSERT_TRUE(bridge.connectTo(bridgePort));
  bridge.resendRequest(2);
  for (uint64_t n = 2; n <= 3; ++n)
  {
    const SbePeer::Frame f = bridge.read();
    EXPECT_EQ(f.seq(), n);
    EXPECT_EQ(f.orderId(), n);
  }
}

// ---- the registry by itself ----

// One connection as a gateway makes it: attach, detach, stop. A gateway's
// callbacks use the socket and the connection's own state, and both are gone
// after that, so whatever calls one later is counted.
class Bound
{
 public:
  struct Late
  {
    std::atomic<int> observed{0};
    std::atomic<int> written{0};
    std::atomic<int> closed{0};
  };

  Bound(SessionRegistry& registry, std::vector<uint64_t> accounts, Late& late,
        std::function<void()> onClose = {})
      : registry_(registry), accounts_(std::move(accounts))
  {
    const auto s = state_;
    writer_ = registry_.attach(
        accounts_,
        [](const OutboundEvent&, uint64_t, int64_t, std::vector<uint8_t>& out)
        {
          out.assign(1, 0);
          return true;
        },
        [s, &late](const uint8_t*, size_t)
        {
          late.written.fetch_add(s->ended.load() ? 1 : 0);
          return true;
        },
        [s, &late, onClose = std::move(onClose)]
        {
          late.closed.fetch_add(s->ended.load() ? 1 : 0);
          if (!s->closed.exchange(true) && onClose)
          {
            onClose();
          }
        },
        [s, &late](const OutboundEvent&)
        {
          late.observed.fetch_add(s->detached.load() ? 1 : 0);
          s->observed.fetch_add(1);
        });
  }
  ~Bound() { end(); }

  bool refused() const { return writer_ == nullptr; }
  bool closed() const { return state_->closed.load(); }
  int observed() const { return state_->observed.load(); }

  void end()
  {
    if (writer_ != nullptr && !state_->detached.load())
    {
      registry_.detach(accounts_, writer_);
      state_->detached.store(true);
      writer_->stop();
      state_->ended.store(true);
    }
  }

 private:
  struct State
  {
    std::atomic<int> observed{0};
    std::atomic<bool> closed{false};
    std::atomic<bool> detached{false};
    std::atomic<bool> ended{false};
  };
  SessionRegistry& registry_;
  std::vector<uint64_t> accounts_;
  std::shared_ptr<State> state_{std::make_shared<State>()};
  std::shared_ptr<SessionWriter> writer_;
};

void expectNothingLate(const Bound::Late& late)
{
  EXPECT_EQ(late.observed.load(), 0) << "the observer was called after detach";
  EXPECT_EQ(late.written.load(), 0) << "something was written after detach and stop";
  EXPECT_EQ(late.closed.load(), 0) << "the socket was shut down after detach and stop";
}

TEST(BoundConnections, AttachOfAnAccountOfAConnectedBridgeReturnsNothing)
{
  const auto attachOne = [](SessionRegistry& registry, uint64_t account)
  {
    return registry.attach(
        account, sbeEncoder(), [](const uint8_t*, size_t)
        { return true; }, [] {});
  };
  Bound::Late late;
  SessionRegistry registry;
  Bound bridge(registry, kAll, late);
  ASSERT_FALSE(bridge.refused());
  for (const uint64_t account : {kExtra, kThird})
  {
    EXPECT_EQ(attachOne(registry, account), nullptr) << "account " << account;
    EXPECT_TRUE(Bound(registry, {account}, late).refused()) << "account " << account;
    EXPECT_FALSE(bridge.closed());
    const int before = bridge.observed();
    registry.route(fillOf(account, 1));
    EXPECT_EQ(bridge.observed(), before + 1);
  }
  bridge.end();
  for (const uint64_t account : {kExtra, kThird})
  {
    const auto writer = attachOne(registry, account);
    ASSERT_NE(writer, nullptr) << "the bridge is gone";
    registry.detach(account, writer);
    writer->stop();
  }
}

// Connections of the bridge and of two of its accounts come and go in any
// order, an older one may be detached long after a newer one took its place.
// Each report is seen by the one connection that is in force, and by nothing
// that has been detached.
TEST(BoundConnections, EveryReportReachesTheOneConnectionInForce)
{
  constexpr std::array<uint64_t, 3> kWho{kBridge, kExtra, kThird};
  SessionRegistry registry;
  std::mt19937 random(20240531);
  Bound::Late late;
  std::vector<std::unique_ptr<Bound>> all;
  std::array<Bound*, 3> inForce{};  // by index in kWho
  OrderId id = 0;

  for (int step = 0; step < 4000 && !::testing::Test::HasFailure(); ++step)
  {
    SCOPED_TRACE("step " + std::to_string(step));
    const size_t who = random() % kWho.size();
    if (random() % 2 == 0 && all.size() < 8)
    {
      auto c = std::make_unique<Bound>(registry, who == 0 ? kAll : std::vector<uint64_t>{kWho[who]},
                                       late);
      if (who != 0 && inForce[0] != nullptr)
      {
        EXPECT_TRUE(c->refused());
      }
      else
      {
        ASSERT_FALSE(c->refused());
        for (size_t i = 0; i < kWho.size(); ++i)
        {
          if (inForce[i] != nullptr && (i == who || who == 0))
          {
            EXPECT_TRUE(inForce[i]->closed()) << "the connection it replaces stays open";
            inForce[i] = nullptr;
          }
        }
        inForce[who] = c.get();
        all.push_back(std::move(c));
      }
    }
    else if (!all.empty())
    {
      const auto it = all.begin() + static_cast<std::ptrdiff_t>(random() % all.size());
      for (Bound*& c : inForce)
      {
        c = c == it->get() ? nullptr : c;
      }
      all.erase(it);
    }

    for (size_t i = 0; i < kWho.size(); ++i)
    {
      Bound* expected = inForce[0] != nullptr ? inForce[0] : inForce[i];
      std::vector<int> before;
      for (const auto& c : all)
      {
        before.push_back(c->observed());
      }
      registry.route(fillOf(kWho[i], ++id));
      for (size_t c = 0; c < all.size(); ++c)
      {
        EXPECT_EQ(all[c]->observed() - before[c], all[c].get() == expected ? 1 : 0)
            << "a report of account " << kWho[i] << ", connection " << c;
      }
    }
  }
  all.clear();
  expectNothingLate(late);
}

// The bridge takes over the sessions of two accounts, and one of them ends by
// itself just then.
TEST(BoundConnections, ASessionThatEndsDuringATakeoverIsNotClosedAfterwards)
{
  Bound::Late late;
  SessionRegistry registry;
  std::array<std::unique_ptr<Bound>, 2> own;
  std::atomic<bool> begun{false};
  std::atomic<bool> ended{false};
  std::thread ending;
  const auto otherEnds = [&](size_t other)
  {
    return [&, other]
    {
      if (!begun.exchange(true))
      {
        ending = std::thread([&, other]
                             {
                               own[other]->end();
                               ended.store(true); });
        // Not for ever: it may have to wait until the takeover is through.
        waitFor([&]
                { return ended.load(); }, Millis(300));
      }
    };
  };
  own[0] = std::make_unique<Bound>(registry, std::vector<uint64_t>{kExtra}, late, otherEnds(1));
  own[1] = std::make_unique<Bound>(registry, std::vector<uint64_t>{kThird}, late, otherEnds(0));
  Bound bridge(registry, kAll, late);
  EXPECT_FALSE(bridge.refused());
  ASSERT_TRUE(ending.joinable()) << "the bridge closed nobody's session";
  ending.join();
  expectNothingLate(late);
}

TEST(BoundConnections, NothingIsTouchedAfterADetachThatRacesWithReportsAndTakeovers)
{
  Bound::Late late;
  SessionRegistry registry;
  std::atomic<bool> done{false};
  std::thread events([&]
                     {
                       for (OrderId id = 1; !done.load(); ++id)
                       {
                         registry.route(fillOf(kExtra, id));
                         registry.route(fillOf(kBridge, id));
                       } });
  std::thread bridges([&]
                      {
                        while (!done.load())
                        {
                          Bound older(registry, kAll, late);
                          Bound newer(registry, kAll, late);
                          older.end();
                        } });
  for (int i = 0; i < 2000; ++i)
  {
    Bound own(registry, {kExtra}, late);
    std::this_thread::yield();
  }
  done.store(true);
  events.join();
  bridges.join();
  expectNothingLate(late);
}

}  // namespace
