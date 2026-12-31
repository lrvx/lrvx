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
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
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

TYPED_TEST(ReportsBeforeLogon, WithoutAnEncoderForRefusalsTheyGoOutWithoutTheText)
{
  SessionRegistry registry;
  typename TestFixture::Gateway gw(fixDecoder());
  gw.setAccounts({kAccount});
  int encoded = 0;
  gw.setDelivery(&registry, [&, enc = fixEncoder()](const OutboundEvent& e, uint64_t seq,
                                                    int64_t ts, std::vector<uint8_t>& out)
                 { ++encoded; return enc(e, seq, ts, out); });
  gw.setRejectEncoder({});
  EXPECT_NO_THROW(registry.send(
      kAccount, OutboundEvent{OrderRejected{3, kJournalSymbol, RejectReason::RateLimited, kAccount}},
      "try again in 10 ms"));
  EXPECT_EQ(encoded, 1);
  EXPECT_EQ(registry.lastSeq(kAccount), 1u);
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

TEST(ExpectedAccounts, AnEncoderForRefusalsInPlaceIsNotReplaced)
{
  int live = 0;
  int announced = 0;
  int calls = 0;
  const auto counting = [](int& n)
  {
    return [&n](const OutboundEvent&, std::string_view, uint64_t, int64_t, std::vector<uint8_t>& out)
    {
      ++n;
      out.assign(1, 0);
      return true;
    };
  };
  SessionRegistry registry;
  const auto writer = registry.attach(
      kAccount, countingEncoder(calls), [](const uint8_t*, size_t)
      { return true; }, [] {}, {}, counting(live));
  registry.expect({kAccount}, countingEncoder(calls), counting(announced));
  registry.send(kAccount, fillOf(kAccount, 1), "a refusal with text");
  EXPECT_EQ(live, 1);
  EXPECT_EQ(announced, 0);
  EXPECT_EQ(calls, 0);
  registry.detach(kAccount, writer);
  writer->stop();
}

// The next connection may speak another protocol than the one before.
TEST(ExpectedAccounts, AnEncoderForRefusalsLeavesWithItsConnection)
{
  int withText = 0;
  int plain = 0;
  const auto counting = [&](const OutboundEvent&, std::string_view, uint64_t, int64_t,
                            std::vector<uint8_t>& out)
  {
    ++withText;
    out.assign(1, 0);
    return true;
  };
  const auto write = [](const uint8_t*, size_t)
  { return true; };
  SessionRegistry registry;
  const auto first =
      registry.attach(kAccount, countingEncoder(plain), write, [] {}, {}, counting);
  registry.detach(kAccount, first);
  first->stop();
  const auto second = registry.attach(kAccount, countingEncoder(plain), write, [] {});
  registry.send(kAccount, fillOf(kAccount, 1), "a refusal with text");
  EXPECT_EQ(withText, 0);
  EXPECT_EQ(plain, 1);
  registry.detach(kAccount, second);
  second->stop();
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

TYPED_TEST(ReportsBeforeLogon, AReportThatFollowedALogonIsNotSentAgainAtTheNextReset)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  venue.fill(kAccount, 1, 3);
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(3), 2, {1, 2, 3});
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNothingMore(client, 2);
}

TYPED_TEST(ReportsBeforeLogon, AResetSendsWhatAResendOfAPartLeftOut)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  client.read();
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  venue.fill(kAccount, 1, 4);
  ASSERT_TRUE(client.connectTo(port));
  client.logon();
  expectReply(client.read(), 6);
  client.resendRequest(3, 4);
  expectRepeatedFills(client.read(2), 3, {2, 3});
  expectNothingMore(client, 7);
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNewFills(client.read(2), 2, {1, 4});
  expectNothingMore(client, 4);
}

// 141=Y with another number than 1: the client goes on from there.
TYPED_TEST(ReportsBeforeLogon, AResetTakesTheNumberTheClientGivesIt)
{
  Perimeter venue;
  const int port = venue.template openFix<TypeParam>({kAccount});
  typename TestFixture::Peer client;
  client.next = 50;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  expectNothingMore(client, 2);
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

TYPED_TEST(ReportsBeforeLogon, TheGapForLostReportsIsShownOnce)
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
  ASSERT_NO_FATAL_FAILURE(disconnect(venue, client, kAccount));

  client.next = 1;
  ASSERT_TRUE(client.connectTo(port));
  client.logonWithReset();
  expectReply(client.read(), 1);
  venue.fill(kAccount, 7);
  expectNewFills(client.read(1), 2, {7});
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

// ---- a connection that breaks or is replaced ----

// A connection in front of its Logon, as a gateway makes it for FIX. A frame is
// its number and the order it is about, 0 for the answer to the Logon.
class Link
{
 public:
  using Frame = std::pair<uint64_t, uint64_t>;

  explicit Link(SessionRegistry& registry, bool held = true) : registry_(registry)
  {
    writer = registry_.attach(
        kAccount,
        [](const OutboundEvent& e, uint64_t seq, int64_t, std::vector<uint8_t>& out)
        {
          out = {static_cast<uint8_t>(seq), static_cast<uint8_t>(std::get<OrderExecuted>(e).id)};
          return true;
        },
        [this](const uint8_t* p, size_t)
        {
          got_.emplace_back(p[0], p[1]);
          return true;
        },
        [] {}, {}, {}, held);
  }
  ~Link() { end(); }

  bool logOnWithReset()
  {
    return registry_.logOn(writer, true, [](uint64_t seq, int64_t)
                           { return std::vector<uint8_t>{static_cast<uint8_t>(seq), 0}; });
  }
  // From here on it takes nothing; its gateway has not noticed yet.
  void breaks() { writer->kill(); }

  // Everything that was written to it, once it is over.
  std::vector<Frame> end()
  {
    registry_.detach(writer);
    writer->stop();
    return got_;
  }

  std::shared_ptr<SessionWriter> writer;

 private:
  SessionRegistry& registry_;
  std::vector<Frame> got_;
};
using Written = std::vector<Link::Frame>;

class BrokenConnection : public ::testing::Test
{
 public:
  void fill(OrderId first, OrderId last)
  {
    for (OrderId id = first; id <= last; ++id)
    {
      registry.route(fillOf(kAccount, id));
    }
  }
  // What the next connection gets behind the answer to a Logon with reset.
  Written afterTheNextLogon()
  {
    Link next(registry);
    EXPECT_TRUE(next.logOnWithReset());
    return next.end();
  }

  SessionRegistry registry{DeliveryConfig{.resendLogCapacity = 4}};
};

TEST_F(BrokenConnection, WhatItWasNoLongerSentGoesToTheNextOne)
{
  {
    Link link(registry);
    link.logOnWithReset();
    link.breaks();
    fill(1, 2);
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}, {2, 1}, {3, 2}}));
}

TEST_F(BrokenConnection, ALogonItWasNotAnsweredLosesNoReport)
{
  {
    Link link(registry);
    fill(1, 2);
    link.breaks();
    link.logOnWithReset();
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}, {2, 1}, {3, 2}}));
}

TEST_F(BrokenConnection, ALogonItWasNotAnsweredDoesNotHideThatReportsAreGone)
{
  {
    Link link(registry);
    fill(1, 6);
    link.breaks();
    link.logOnWithReset();
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}, {3, 3}, {4, 4}, {5, 5}, {6, 6}}));
}

// Report 1 is gone before anybody was sent it. The ones that follow it out of
// the log have been sent.
TEST_F(BrokenConnection, AReportThatIsGoneIsNotForgottenOverLaterOnes)
{
  registry.expect({kAccount}, sbeEncoder());
  fill(1, 5);
  {
    Link sbe(registry, /*held*/ false);
    fill(6, 14);
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}}));
  EXPECT_EQ(registry.lastSeq(kAccount), 2u) << "the client does not see that something is missing";
}

TEST_F(BrokenConnection, AResendItWasNotSentLosesNoReport)
{
  {
    Link link(registry);
    fill(1, 2);
    link.breaks();
    EXPECT_FALSE(registry.replay(link.writer, 1, 0,
                                 [](const std::vector<SessionRegistry::Logged>&, uint64_t)
                                 { return Frames{{0, 0}}; }));
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}, {2, 1}, {3, 2}}));
}

TEST_F(BrokenConnection, WhatAClientFetchedOverADeadConnectionIsNotGone)
{
  registry.expect({kAccount}, sbeEncoder());
  fill(1, 3);
  {
    Link sbe(registry, /*held*/ false);
    sbe.breaks();
    registry.resendFrom(kAccount, 1);
    EXPECT_EQ(sbe.end(), Written{});
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}, {2, 1}, {3, 2}, {4, 3}}));
}

TEST_F(BrokenConnection, WhatAClientFetchedOverAnotherProtocolIsNotSentAgain)
{
  registry.expect({kAccount}, sbeEncoder());
  fill(1, 3);
  {
    Link sbe(registry, /*held*/ false);
    EXPECT_EQ(registry.resendFrom(kAccount, 2), SessionRegistry::ResendResult::Served);
    EXPECT_EQ(sbe.end(), (Written{{2, 2}, {3, 3}}));
  }
  EXPECT_EQ(afterTheNextLogon(), (Written{{1, 0}, {2, 1}}));
}

std::string fromClient(const std::string& type, uint64_t number, const FixFields& fields = {})
{
  return FixCodec::encodeAdmin(type, number, "CLIENT", "VENUE",
                               FixSession::sendingTime(wallClockNs()), fields);
}

// The venue still reads what an older connection sent when the newer one is
// already there. The clock is the test's.
class ConnectionsOfOneClient : public ::testing::Test
{
 public:
  using Verdict = FixConnection::Verdict;

  struct End
  {
    explicit End(ConnectionsOfOneClient& t)
        : registry(t.registry),
          writer(registry.attach(
              kAccount, fixEncoder(),
              [this](const uint8_t* p, size_t n)
              {
                FixMessage m;
                m.fields = FixCodec::parseFields(std::string(p, p + n));
                got.push_back(m);
                return true;
              },
              [] {}, {}, {}, true)),
          fix(t.host, registry, kAccount, writer, 0)
    {
    }
    ~End() { end(); }
    std::vector<FixMessage> end()
    {
      registry.detach(writer);
      writer->stop();
      return got;
    }
    Verdict receives(const std::string& message, int64_t nowNs = 0)
    {
      return fix.onFrame(message, nowNs);
    }

    SessionRegistry& registry;
    std::vector<FixMessage> got;
    std::shared_ptr<SessionWriter> writer;
    FixConnection fix;
  };

  SessionRegistry registry;
  FixSessionHost host;
};

TEST_F(ConnectionsOfOneClient, AReplacedOneCannotLogOnAnyMore)
{
  End older(*this);
  End newer(*this);
  EXPECT_EQ(newer.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  EXPECT_EQ(older.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Disconnect);
  EXPECT_FALSE(older.fix.loggedOn());
  EXPECT_EQ(newer.receives(fromClient("1", 2, {{112, "still here"}})), Verdict::Handled);
  EXPECT_EQ(older.end().size(), 0u);
  const std::vector<FixMessage> got = newer.end();
  ASSERT_EQ(got.size(), 2u) << ::testing::PrintToString(got);
  expectReply(got[0], 1);
  EXPECT_EQ(got[1][112], "still here");
}

TEST_F(ConnectionsOfOneClient, AReplacedOneIsNotAnsweredThroughTheNewerOne)
{
  End older(*this);
  EXPECT_EQ(older.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  End newer(*this);  // connected, not logged on
  older.receives(fromClient("1", 2, {{112, "from the older"}}));
  older.receives(fromClient("2", 3, {{7, "1"}, {16, "0"}}));
  EXPECT_EQ(registry.lastSeq(kAccount), 1u);
  EXPECT_EQ(newer.end().size(), 0u);
}

TEST_F(ConnectionsOfOneClient, WhatIsLeftInTheBuffersOfAReplacedOneIsNotTaken)
{
  End older(*this);
  EXPECT_EQ(older.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  End newer(*this);
  EXPECT_EQ(newer.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  const std::string order =
      fromClient("D", 2, {{11, "5"}, {55, "1"}, {54, "1"}, {40, "2"}, {44, "99"}, {38, "1"}});
  EXPECT_EQ(older.receives(order), Verdict::Disconnect);
  EXPECT_EQ(newer.receives(order), Verdict::App) << "its number was used up";
}

TEST_F(ConnectionsOfOneClient, AGapItsLogonShowsIsAskedForAtOnce)
{
  {
    End first(*this);
    EXPECT_EQ(first.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  }
  End second(*this);
  EXPECT_EQ(second.receives(fromClient("A", 5)), Verdict::Handled);
  const std::vector<FixMessage> got = second.end();
  ASSERT_EQ(got.size(), 2u) << ::testing::PrintToString(got);
  expectReply(got[0], 2);
  EXPECT_EQ(got[1].type(), "2");
  EXPECT_EQ(got[1][7], "2");
  EXPECT_EQ(got[1][16], "0");
}

// The client that has read the answer relies on the setting.
TEST_F(ConnectionsOfOneClient, CancelOnDisconnectIsInForceBeforeTheLogonIsAnswered)
{
  End end(*this);
  std::vector<uint64_t> numberWhenSet;
  end.fix.setCodListener([&](bool on)
                         {
                           EXPECT_TRUE(on);
                           numberWhenSet.push_back(registry.lastSeq(kAccount)); });
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}, {20003, "Y"}})), Verdict::Handled);
  EXPECT_EQ(numberWhenSet, (std::vector<uint64_t>{0}));
  expectReply(end.end().front(), 1);
}

TEST_F(ConnectionsOfOneClient, AHeartbeatIsDueOneIntervalAfterTheAnswerToTheLogon)
{
  constexpr int64_t kSecond = 1'000'000'000;
  End end(*this);
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}, {108, "10"}}), 8 * kSecond),
            Verdict::Handled);
  EXPECT_TRUE(end.fix.onTick(17 * kSecond));
  EXPECT_EQ(registry.lastSeq(kAccount), 1u);
  EXPECT_TRUE(end.fix.onTick(18 * kSecond));
  EXPECT_EQ(registry.lastSeq(kAccount), 2u);
  EXPECT_EQ(end.end().back().type(), "0");
}

// The reply names the interval that is in force.
TEST_F(ConnectionsOfOneClient, AnIntervalTheVenueCannotKeepIsReplaced)
{
  constexpr int64_t kSecond = 1'000'000'000;
  const std::vector<std::pair<std::string, std::string>> cases{
      {"0", "30"},
      {"-5", "30"},
      {"soon", "30"},
      {"9223372037", "2147483647"},  // the first whose nanoseconds do not fit
      {"99999999999999999999", "2147483647"}};
  for (const auto& [asked, given] : cases)
  {
    SCOPED_TRACE("108=" + asked);
    End end(*this);
    EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}, {108, asked}}), kSecond),
              Verdict::Handled);
    EXPECT_TRUE(end.fix.onTick(2 * kSecond));
    const std::vector<FixMessage> got = end.end();
    ASSERT_EQ(got.size(), 1u) << ::testing::PrintToString(got);
    expectReply(got[0], 1);
    EXPECT_EQ(got[0][108], given);
  }
}

TEST_F(ConnectionsOfOneClient, AConnectionHasSoMuchTimeForItsLogon)
{
  const int64_t limit = FixSessionConfig{}.logonTimeoutNs;
  End silent(*this);
  EXPECT_TRUE(silent.fix.onTick(limit - 1));
  EXPECT_FALSE(silent.fix.onTick(limit));
  EXPECT_EQ(silent.end().size(), 0u);
}

// ---- a client whose messages were lost on the way ----

// A message that arrived damaged has not arrived: the next one shows the gap.
TEST_F(ConnectionsOfOneClient, ADamagedMessageIsNotRead)
{
  End end(*this);
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  const FixFields order{{11, "5"}, {55, "1"}, {54, "1"}, {40, "2"}, {44, "99"}, {38, "1"}};
  const std::string whole = fromClient("D", 2, order);
  std::string damaged = whole;
  const size_t price = damaged.find(
      "\x01"
      "44=99");
  ASSERT_NE(price, std::string::npos);
  damaged[price + 4] = '8';
  EXPECT_EQ(end.receives(damaged), Verdict::Handled);
  EXPECT_EQ(registry.lastSeq(kAccount), 1u) << "it was answered";
  EXPECT_EQ(end.receives(fromClient("0", 3)), Verdict::Handled);
  EXPECT_EQ(end.receives(whole), Verdict::App);
  const std::vector<FixMessage> got = end.end();
  ASSERT_EQ(got.size(), 2u) << ::testing::PrintToString(got);
  EXPECT_EQ(got[1].type(), "2");
  EXPECT_EQ(got[1][7], "2");
}

// Nothing can be said about a message without a usable number, a repeated one
// (43=Y) included, so the session ends and says why.
TEST_F(ConnectionsOfOneClient, AMessageWithoutANumberEndsTheSession)
{
  for (const FixFields& fields : {FixFields{}, FixFields{{43, "Y"}}})
  {
    End end(*this);
    EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
    EXPECT_EQ(end.receives(fromClient("0", 0, fields)), Verdict::Disconnect);
    const std::vector<FixMessage> got = end.end();
    ASSERT_EQ(got.size(), 2u) << ::testing::PrintToString(got);
    EXPECT_EQ(got[1].type(), "5");
    EXPECT_NE(got[1][58].find("(34)"), std::string::npos) << got[1][58];
  }
}

TEST_F(ConnectionsOfOneClient, ATestRequestBehindAGapIsAnswered)
{
  End end(*this);
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  EXPECT_EQ(end.receives(fromClient("1", 3, {{112, "are you there"}})), Verdict::Handled);
  const std::vector<FixMessage> got = end.end();
  ASSERT_EQ(got.size(), 3u) << ::testing::PrintToString(got);
  EXPECT_EQ(got[1].type(), "2");
  EXPECT_EQ(got[1][7], "2");
  EXPECT_EQ(got[2].type(), "0");
  EXPECT_EQ(got[2][112], "are you there");
}

// What is missing may be an order: a GapFill that comes after it says nothing
// about it.
TEST_F(ConnectionsOfOneClient, AGapFillBehindAGapSkipsNothing)
{
  End end(*this);
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  EXPECT_EQ(end.receives(fromClient("4", 3, {{123, "Y"}, {36, "9"}})), Verdict::Handled);
  EXPECT_EQ(end.receives(fromClient(
                "D", 2, {{11, "5"}, {55, "1"}, {54, "1"}, {40, "2"}, {44, "99"}, {38, "1"}})),
            Verdict::App);
  const std::vector<FixMessage> got = end.end();
  ASSERT_EQ(got.size(), 2u) << ::testing::PrintToString(got);
  EXPECT_EQ(got[1].type(), "2");
  EXPECT_EQ(got[1][7], "2");
}

TEST_F(ConnectionsOfOneClient, AnOpenGapIsAskedForOncePerInterval)
{
  constexpr int64_t kSecond = 1'000'000'000;
  End end(*this);
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}, {108, "10"}}), kSecond),
            Verdict::Handled);
  uint64_t number = 3;
  const auto asksAt = [&](int64_t nowNs)
  {
    const uint64_t before = registry.lastSeq(kAccount);
    EXPECT_EQ(end.receives(fromClient("0", number++), nowNs), Verdict::Handled);
    return registry.lastSeq(kAccount) - before;
  };
  EXPECT_EQ(asksAt(2 * kSecond), 1u);
  EXPECT_EQ(asksAt(2 * kSecond), 0u);
  EXPECT_EQ(asksAt(12 * kSecond - 1), 0u);
  EXPECT_EQ(asksAt(12 * kSecond), 1u);
  EXPECT_EQ(asksAt(13 * kSecond), 0u);
  const std::vector<FixMessage> got = end.end();
  ASSERT_EQ(got.size(), 3u) << ::testing::PrintToString(got);
  for (const FixMessage& m : {got[1], got[2]})
  {
    EXPECT_EQ(m.type(), "2");
    EXPECT_EQ(m[7], "2");
  }
}

// Both sides have lost something: neither waits for the other.
TEST_F(ConnectionsOfOneClient, AResendRequestBehindAGapIsServed)
{
  End end(*this);
  EXPECT_EQ(end.receives(fromClient("A", 1, {{141, "Y"}})), Verdict::Handled);
  EXPECT_EQ(end.receives(fromClient("2", 3, {{7, "1"}, {16, "1"}})), Verdict::Handled);
  const std::vector<FixMessage> got = end.end();
  ASSERT_EQ(got.size(), 3u) << ::testing::PrintToString(got);
  EXPECT_EQ(got[1].type(), "2");
  EXPECT_EQ(got[1][7], "2");
  expectGapFill(got[2], 1, 2);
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

TEST(SessionMessages, GoOutInTheOrderOfTheirNumbersAmongReports)
{
  constexpr uint64_t kEach = 5000;
  const auto bytesOf = [](uint64_t seq)
  {
    std::vector<uint8_t> out;
    SessionRegistry::appendBytes(out, &seq, sizeof seq);
    return out;
  };
  for (int round = 0; round < 10 && !::testing::Test::HasFailure(); ++round)
  {
    SessionRegistry registry(roomy());
    std::vector<uint64_t> written;
    const auto writer = registry.attach(
        kAccount,
        [&](const OutboundEvent&, uint64_t seq, int64_t, std::vector<uint8_t>& out)
        {
          out = bytesOf(seq);
          return true;
        },
        [&](const uint8_t* p, size_t)
        {
          uint64_t seq = 0;
          std::memcpy(&seq, p, sizeof seq);
          written.push_back(seq);
          return true;
        },
        [] {});
    std::atomic<bool> under{false};
    std::thread reports([&]
                        {
                          for (OrderId id = 1; id <= kEach; ++id)
                          {
                            registry.route(fillOf(kAccount, id));
                            under.store(true);
                          } });
    while (!under.load())
    {
      std::this_thread::yield();
    }
    for (uint64_t i = 0; i < kEach; ++i)
    {
      EXPECT_TRUE(registry.sendSequencedRaw(writer, [&](uint64_t seq, int64_t)
                                            { return bytesOf(seq); }));
    }
    reports.join();
    registry.detach(writer);
    writer->stop();
    EXPECT_EQ(written, range(1, 2 * kEach)) << "round " << round;
  }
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

// Account 0 is what a trusted producer trades without one. Its connection gets
// its answers directly.
TEST(RoutedEvents, AnEventWithoutAnAccountIsNobodys)
{
  int encoded = 0;
  int seen = 0;
  SessionRegistry registry;
  const auto writer = registry.attach(
      0, countingEncoder(encoded), [](const uint8_t*, size_t)
      { return true; }, [] {}, [&](const OutboundEvent&)
      { ++seen; });
  registry.route(fillOf(0, 1));
  EXPECT_EQ(encoded, 0);
  EXPECT_EQ(seen, 0);
  EXPECT_EQ(registry.lastSeq(0), 0u);
  registry.detach(writer);
  writer->stop();
}

TEST(RoutedEvents, EveryEventThatNamesAnAccountReachesIt)
{
  [&]<size_t... I>(std::index_sequence<I...>)
  { (expectReachesItsAccounts<I>(), ...); }(
      std::make_index_sequence<std::variant_size_v<OutboundEvent>>{});
}

}  // namespace
