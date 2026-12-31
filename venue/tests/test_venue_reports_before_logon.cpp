/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Reports about an account nobody is logged on for: between the start of the
 * venue and the first Logon, between two connections, and between a connect
 * and its Logon. They are numbered and kept, and the client gets every one of
 * them or sees that some are missing.
 */
#include "support/session_venue.h"

#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/session_registry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t kAccount = 7;
constexpr uint64_t kOther = 8;

template <class Transport>
class ReportsBeforeLogon : public ::testing::Test
{
 public:
  using Gateway = typename Transport::Gateway;
  using Peer = FixPeer<typename Transport::Connection>;
};
TYPED_TEST_SUITE(ReportsBeforeLogon, EveryTransport, TransportName);

// ---- what a gateway tells the registry ----

TYPED_TEST(ReportsBeforeLogon, AGatewayAnnouncesItsAccountsInWhateverOrderItIsSetUp)
{
  std::array<int, 3> order{0, 1, 2};
  do
  {
    SCOPED_TRACE(::testing::PrintToString(order));
    int encoded = 0;
    int withText = 0;
    SessionRegistry registry;
    typename TestFixture::Gateway gw(fixDecoder());
    const std::array<std::function<void()>, 3> settings{
        [&]
        { gw.setDelivery(&registry, [&, enc = fixEncoder()](const OutboundEvent& e, uint64_t seq,
                                                            int64_t ts, std::vector<uint8_t>& out)
                         { ++encoded; return enc(e, seq, ts, out); }); },
        [&]
        { gw.setAccounts({kAccount, kOther}); },
        [&]
        { gw.setRejectEncoder([&, enc = fixRejectEncoder()](const OutboundEvent& e,
                                                            std::string_view text, uint64_t seq,
                                                            int64_t ts, std::vector<uint8_t>& out)
                              { ++withText; return enc(e, text, seq, ts, out); }); }};
    for (const int i : order)
    {
      settings[static_cast<size_t>(i)]();
    }

    registry.route(fillOf(kAccount, 1));
    registry.route(fillOf(kOther, 2));
    EXPECT_EQ(registry.lastSeq(kAccount), 2u);
    EXPECT_EQ(registry.lastSeq(kOther), 2u) << "the accounts of one session share its numbers";
    EXPECT_EQ(registry.logSlice(kAccount, 1).size(), 2u);
    EXPECT_EQ(encoded, 2);

    registry.send(kOther, OutboundEvent{OrderRejected{3, kJournalSymbol, RejectReason::RateLimited, kOther}},
                  "try again in 10 ms");
    EXPECT_EQ(registry.lastSeq(kAccount), 3u);
    EXPECT_EQ(withText, 1) << "a refusal with text went through the plain encoder";
  } while (!this->HasFailure() && std::next_permutation(order.begin(), order.end()));
}

TYPED_TEST(ReportsBeforeLogon, AGatewayWithoutARegistryAnswersThroughItsResponder)
{
  typename TestFixture::Gateway gw(fixDecoder());
  gw.setAccounts({kAccount, kOther});
  gw.setRejectEncoder(fixRejectEncoder());
  gw.setRateLimit(SessionRateLimit::off());
  std::vector<uint64_t> accounts;
  const int port = gw.start(0, [&](const InboundCommand& c, const auto& respond, int64_t)
                            {
                              const NewOrder& o = std::get<NewOrder>(c);
                              accounts.push_back(o.accountId);
                              std::vector<uint8_t> out;
                              fixEncoder()(fillOf(o.accountId, o.id), accounts.size(), 0, out);
                              respond(out.data(), out.size()); });
  ASSERT_GT(port, 0);
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.order(1, Side::BUY, "99", "1", kOther);
  client.order(2, Side::BUY, "99", "1", kAccount);
  expectNewFills(client.read(2), 1, {1, 2});
  gw.stop();
  EXPECT_EQ(accounts, (std::vector<uint64_t>{kOther, kAccount}));
}

TYPED_TEST(ReportsBeforeLogon, AGatewayDoesNotAnnounceAccountZero)
{
  SessionRegistry registry;
  typename TestFixture::Gateway trusted(fixDecoder());
  trusted.setDelivery(&registry, fixEncoder());
  trusted.setRejectEncoder(fixRejectEncoder());
  registry.send(0, fillOf(0, 1));
  EXPECT_EQ(registry.lastSeq(0), 0u);

  typename TestFixture::Gateway bridge(fixDecoder());
  bridge.setDelivery(&registry, fixEncoder());
  bridge.setAccounts({kAccount, 0});
  registry.send(0, fillOf(0, 2));
  EXPECT_EQ(registry.lastSeq(0), 0u);
  registry.send(kAccount, fillOf(kAccount, 3));
  EXPECT_EQ(registry.lastSeq(kAccount), 1u);
}

SessionRegistry::Encoder countingEncoder(int& calls)
{
  return [&calls](const OutboundEvent&, uint64_t, int64_t, std::vector<uint8_t>& out)
  {
    ++calls;
    out.assign(1, 0);
    return true;
  };
}

TEST(ExpectedAccounts, AnEncoderInPlaceIsNotReplaced)
{
  int first = 0;
  int second = 0;
  SessionRegistry registry;
  registry.expect({kAccount}, countingEncoder(first), {});
  registry.expect({kAccount}, countingEncoder(second), {});
  registry.route(fillOf(kAccount, 1));
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 0);
}

TEST(ExpectedAccounts, ALiveConnectionKeepsItsEncoder)
{
  int live = 0;
  int announced = 0;
  SessionRegistry registry;
  const auto writer = registry.attach(
      kAccount, countingEncoder(live), [](const uint8_t*, size_t)
      { return true; }, [] {});
  registry.expect({kAccount}, countingEncoder(announced), {});
  registry.route(fillOf(kAccount, 1));
  EXPECT_EQ(live, 1);
  EXPECT_EQ(announced, 0);
  registry.detach(kAccount, writer);
  writer->stop();
}

TEST(ExpectedAccounts, AnSbeClientRecoversWhatFiredBeforeItConnected)
{
  Perimeter venue;
  const int port = venue.openSbe({kAccount});
  venue.fill(kAccount, 1, 3);

  SbePeer client;
  ASSERT_TRUE(client.connectTo(port));
  client.resendRequest(1);
  for (uint64_t i = 1; i <= 3; ++i)
  {
    const SbePeer::Frame f = client.read();
    EXPECT_EQ(f.seq(), i);
    EXPECT_EQ(f.orderId(), i);
  }
  venue.fill(kAccount, 4);
  EXPECT_EQ(client.read().seq(), 4u);
}

// ---- a Logon that starts the numbers again ----

TYPED_TEST(ReportsBeforeLogon, ALogonWithResetIsFollowedByEveryKeptReportAsANewOne)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 3);
  std::this_thread::sleep_for(Millis(5));

  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  const std::string asked = FixSession::sendingTime(wallClockNs());
  client.logonWithReset();
  const FixMessage reply = client.read();
  expectReply(reply, 1);
  EXPECT_EQ(reply[141], "Y");
  const std::vector<FixMessage> kept = client.read(3);
  expectNewFills(kept, 2, {1, 2, 3});
  for (const FixMessage& m : kept)
  {
    EXPECT_GE(m[52], asked) << "52 is when the event fired, not when it was sent";
  }
  expectNothingMore(client, 5);
}

TYPED_TEST(ReportsBeforeLogon, AFirstLogonNumberedOneIsFollowedByEveryKeptReport)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 3);

  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  expectReply(client.read(), 1);
  expectNewFills(client.read(3), 2, {1, 2, 3});
  expectNothingMore(client, 5);
}

TYPED_TEST(ReportsBeforeLogon, ReportsOfEveryAccountOfABridgeWaitForItsLogon)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount, kOther, 9});
  venue.fill(kOther, 1);
  venue.fill(9, 2);
  venue.fill(kAccount, 3);

  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(3), 2, {1, 2, 3});
}

TYPED_TEST(ReportsBeforeLogon, AReportSentAsANewOneCanBeAskedForAgain)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 3);

  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read(4);
  client.resendRequest(2, 3);
  expectRepeatedFills(client.read(2), 2, {1, 2});
  expectNothingMore(client, 5);
}

TYPED_TEST(ReportsBeforeLogon, AResetDropsWhatTheClientHasAndSendsWhatItHasNot)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  venue.fill(kAccount, 1, 2);
  expectNewFills(client.read(2), 2, {1, 2});
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  venue.fill(kAccount, 3, 4);
  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(2), 2, {3, 4});
  expectNothingMore(client, 4);
}

TYPED_TEST(ReportsBeforeLogon, AResetDropsWhatTheClientGotThroughAResend)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read();
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  venue.fill(kAccount, 1, 2);
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  expectReply(client.read(), 4);
  client.resendRequest(2, 3);
  expectRepeatedFills(client.read(2), 2, {1, 2});
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNothingMore(client, 2);
}

TYPED_TEST(ReportsBeforeLogon, AResetSendsWhatTheClientSawMissingAndNeverAskedFor)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read();
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  venue.fill(kAccount, 1, 2);
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  expectReply(client.read(), 4);
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(2), 2, {1, 2});
  expectNothingMore(client, 4);
}

TYPED_TEST(ReportsBeforeLogon, AFillBetweenACrashAndTheLogonReachesTheClient)
{
  const JournalDir dir("before_logon_crash");
  VenueSetup setup;
  setup.sessions = {{1}, {2}};
  typename TestFixture::Peer client;
  {
    ShardVenue<TypeParam> venue(dir, setup);
    venue.start();
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    client.order(1, Side::BUY, "100", "10");
    EXPECT_EQ(ordersOf(client.read(2)).back(), 1u);
  }

  ShardVenue<TypeParam> venue(dir, setup);
  venue.start();
  venue.submit(limit(2, Side::SELL, 100, 4, 2));
  client.next = 1;
  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logonWithReset();
  expectReply(client.read(), 1);
  const FixMessage fill = client.read();
  expectNewFills({fill}, 2, {1});
  EXPECT_EQ(std::stod(fill[32]), 4.0);
  expectNothingMore(client, 3);
}

// ---- a client that continues its numbers ----

TYPED_TEST(ReportsBeforeLogon, AfterACleanRestartReportsContinueTheNumbersAndAreResent)
{
  const JournalDir dir("before_logon_clean");
  VenueSetup setup;
  setup.sessions = {{1}, {2}};
  typename TestFixture::Peer client;
  {
    ShardVenue<TypeParam> venue(dir, setup);
    venue.start();
    ASSERT_TRUE(client.connectTo(venue.port()));
    client.logonWithReset();
    client.order(1, Side::BUY, "100", "10");
    EXPECT_EQ(numbersOf(client.read(2)), range(1, 2));
    client.close();
    venue.stop();
  }

  ShardVenue<TypeParam> venue(dir, setup);
  venue.start();
  ASSERT_TRUE(venue.sidecar->restored());
  venue.submit(limit(2, Side::SELL, 100, 4, 2));
  venue.submit(limit(3, Side::SELL, 100, 5, 2));

  ASSERT_TRUE(client.connectTo(venue.port()));
  client.logon();
  expectReply(client.read(), 5);
  client.resendRequest(3);
  const std::vector<FixMessage> missed = client.read(3);
  expectRepeatedFills({missed.begin(), missed.end() - 1}, 3, {1, 1});
  EXPECT_EQ(std::stod(missed[0][32]), 4.0);
  EXPECT_EQ(std::stod(missed[1][32]), 5.0);
  expectGapFill(missed[2], 5, 6);
  expectNothingMore(client, 6);
}

// ---- a refused Logon ----

TYPED_TEST(ReportsBeforeLogon, ALogonRefusedForWantOfASessionIsAnsweredWithNumberOne)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 5);
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    typename TestFixture::Peer client;
    client.next = 50;
    ASSERT_TRUE(client.connectTo(port));
    client.logon();
    const FixMessage refusal = client.read();
    EXPECT_EQ(refusal.type(), "5");
    EXPECT_EQ(refusal.seq(), 1u);
    EXPECT_NE(refusal[58].find("141=Y"), std::string::npos) << refusal[58];
    EXPECT_TRUE(client.isClosed());
  }
}

TYPED_TEST(ReportsBeforeLogon, AFirstMessageThatIsNoLogonIsAnsweredWithNumberOne)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 5);
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(port));
    client.order(9, Side::BUY, "100", "1");
    const FixMessage refusal = client.read();
    EXPECT_EQ(refusal.type(), "5");
    EXPECT_EQ(refusal.seq(), 1u);
    EXPECT_TRUE(client.isClosed());
  }
  EXPECT_EQ(venue.engine.book().find(9), nullptr);
}

TYPED_TEST(ReportsBeforeLogon, ARefusedLogonLosesNoReport)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 2);
  typename TestFixture::Peer client;
  client.next = 50;
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  EXPECT_EQ(client.read().type(), "5");
  EXPECT_TRUE(client.isClosed());
  venue.fill(kAccount, 3);

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  expectReply(client.read(), 1);
  expectNewFills(client.read(3), 2, {1, 2, 3});
  expectNothingMore(client, 5);
}

TYPED_TEST(ReportsBeforeLogon, ARefusedLogonOfAKnownSessionIsAnsweredWithItsNextNumber)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read();
  venue.fill(kAccount, 1, 2);
  client.read(2);
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  const FixMessage refusal = client.read();
  EXPECT_EQ(refusal.type(), "5");
  EXPECT_EQ(refusal.seq(), 4u);
  EXPECT_TRUE(client.isClosed());
}

// ---- more reports than are kept ----

TYPED_TEST(ReportsBeforeLogon, ReportsTheLogCouldNotKeepLeaveAGapTheClientSees)
{
  DeliveryConfig delivery;
  delivery.resendLogCapacity = 4;
  Perimeter venue(delivery);
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 6);

  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(4), 3, {3, 4, 5, 6});
  client.resendRequest(2, 2);
  expectGapFill(client.read(), 2, 3);
  expectNothingMore(client, 7);
}

TYPED_TEST(ReportsBeforeLogon, ALogThatDroppedOnlyWhatWasSentLeavesNoGap)
{
  DeliveryConfig delivery;
  delivery.resendLogCapacity = 4;
  Perimeter venue(delivery);
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read();
  venue.fill(kAccount, 1, 6);
  client.read(6);
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  venue.fill(kAccount, 7, 8);
  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(2), 2, {7, 8});
}

// ---- connected, not logged on ----

TYPED_TEST(ReportsBeforeLogon, NothingIsSentToANewClientBeforeItsLogonIsAnswered)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  letItConnect(venue, kAccount);
  venue.fill(kAccount, 1, 3);
  ASSERT_TRUE(client.isSilent());

  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(3), 2, {1, 2, 3});
  venue.fill(kAccount, 4);
  expectNewFills(client.read(1), 5, {4});
}

TYPED_TEST(ReportsBeforeLogon, NothingIsSentToAReturningClientBeforeItsLogonIsAnswered)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read();
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  ASSERT_TRUE(client.connectTo(port));
  letItConnect(venue, kAccount);
  venue.fill(kAccount, 1, 3);
  ASSERT_TRUE(client.isSilent());

  client.logon();
  expectReply(client.read(), 5);
  client.resendRequest(2, 4);
  expectRepeatedFills(client.read(3), 2, {1, 2, 3});
  venue.fill(kAccount, 4);
  expectNewFills(client.read(1), 6, {4});
}

// ---- reports racing a Logon ----

DeliveryConfig roomy()
{
  DeliveryConfig d;
  d.queueCapacity = 1u << 14;
  d.resendLogCapacity = 1u << 14;
  return d;
}

TYPED_TEST(ReportsBeforeLogon, ReportsRacingAFirstLogonGetOneNumberEach)
{
  constexpr OrderId kFills = 300;
  for (int round = 0; round < 15 && !this->HasFailure(); ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    Perimeter venue(roomy());
    const int port = venue.template openFix<TypeParam>({kAccount});
    typename TestFixture::Peer client;
    ASSERT_TRUE(client.connectTo(port));
    std::atomic<bool> go{false};
    std::thread events([&]
                       {
                         for (OrderId id = 1; id <= kFills; ++id)
                         {
                           if (id == 20)
                           {
                             go.store(true);
                           }
                           venue.fill(kAccount, id);
                         } });
    waitFor([&]
            { return go.load(); });
    client.logonWithReset();
    const FixMessage reply = client.read();
    const std::vector<FixMessage> fills = client.read(kFills);
    events.join();
    expectReply(reply, 1);
    expectNewFills(fills, 2, range(1, kFills));
  }
}

TYPED_TEST(ReportsBeforeLogon, ReportsRacingReconnectsGetOneNumberEach)
{
  constexpr int kReconnects = 25;
  Perimeter venue(roomy());
  const int port = venue.template openFix<TypeParam>({kAccount});
  std::atomic<bool> done{false};
  std::atomic<OrderId> last{0};
  std::thread events([&]
                     {
                       while (!done.load())
                       {
                         venue.fill(kAccount, last.fetch_add(1) + 1);
                         std::this_thread::sleep_for(std::chrono::microseconds(50));
                       } });

  typename TestFixture::Peer client;
  std::map<uint64_t, uint64_t> orderOf;  // number -> order, 0 for a session message
  const auto note = [&](const FixMessage& m)
  {
    if (m.type() == "4")
    {
      for (uint64_t n = m.seq(); n < m.number(36); ++n)
      {
        const auto it = orderOf.emplace(n, 0).first;
        EXPECT_EQ(it->second, 0u) << "number " << n << " was a report and is now filled over";
      }
      return;
    }
    const uint64_t order = m.type() == "8" ? m.orderId() : 0;
    const auto it = orderOf.emplace(m.seq(), order).first;
    EXPECT_EQ(it->second, order) << "number " << m.seq() << " has two meanings";
  };
  for (int i = 0; i <= kReconnects && !this->HasFailure(); ++i)
  {
    if (i == kReconnects)
    {
      done.store(true);
      events.join();
    }
    EXPECT_TRUE(client.connectTo(port));
    i == 0 ? client.logonWithReset() : client.logon();
    const FixMessage reply = client.read();
    EXPECT_EQ(reply.type(), "A") << reply[58];
    note(reply);
    uint64_t missing = 1;
    for (const auto& [n, order] : orderOf)
    {
      if (n != missing)
      {
        break;
      }
      ++missing;
    }
    if (missing < reply.seq())
    {
      client.resendRequest(missing, reply.seq() - 1);
    }
    for (const FixMessage& m : client.readAll())
    {
      note(m);
    }
  }
  if (events.joinable())
  {
    done.store(true);
    events.join();
  }

  std::vector<uint64_t> orders;
  uint64_t expected = 1;
  for (const auto& [n, order] : orderOf)
  {
    EXPECT_EQ(n, expected++) << "a number was never explained";
    if (order != 0)
    {
      orders.push_back(order);
    }
  }
  EXPECT_EQ(orders, range(1, last.load()));
}

// ---- which account an event belongs to ----

template <class Event>
bool nameAccounts(Event& e)
{
  bool named = false;
  if constexpr (requires { e.account; })
  {
    e.account = kAccount;
    named = true;
  }
  if constexpr (requires { e.accountId; })
  {
    e.accountId = kAccount;
    named = true;
  }
  if constexpr (requires { e.makerAccount; e.takerAccount; })
  {
    e.makerAccount = kAccount;
    e.takerAccount = kOther;
    named = true;
  }
  return named;
}

template <size_t I>
void expectReachesItsAccounts()
{
  using Event = std::variant_alternative_t<I, OutboundEvent>;
  SCOPED_TRACE("alternative " + std::to_string(I) + " of OutboundEvent");
  Event event{};
  if (!nameAccounts(event))
  {
    EXPECT_TRUE((std::is_same_v<Event, TradingStatusChanged> ||
                 std::is_same_v<Event, DerivativesUpdated>))
        << "names its account in a way this test does not know";
    return;
  }
  SessionRegistry registry;
  std::map<uint64_t, int> seen;
  std::map<uint64_t, int> encoded;
  std::vector<std::shared_ptr<SessionWriter>> writers;
  for (const uint64_t account : {kAccount, kOther})
  {
    writers.push_back(registry.attach(
        account, countingEncoder(encoded[account]), [](const uint8_t*, size_t)
        { return true; }, [] {},
        [&seen, account](const OutboundEvent&)
        { ++seen[account]; }));
  }
  registry.route(OutboundEvent{event});
  constexpr bool two = requires { event.takerAccount; };
  EXPECT_EQ(seen[kAccount], 1);
  EXPECT_EQ(encoded[kAccount], 1);
  EXPECT_EQ(seen[kOther], two ? 1 : 0);
  EXPECT_EQ(encoded[kOther], two ? 1 : 0);
  registry.detach(kAccount, writers[0]);
  registry.detach(kOther, writers[1]);
}

TEST(RoutedEvents, EveryEventThatNamesAnAccountReachesIt)
{
  [&]<size_t... I>(std::index_sequence<I...>)
  { (expectReachesItsAccounts<I>(), ...); }(
      std::make_index_sequence<std::variant_size_v<OutboundEvent>>{});
}

}  // namespace
