/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a connection leaves behind when it ends: with cancel-on-disconnect, none
 * of the orders and quotes that came over it, and everything else.
 */
#include "support/command_tape.h"
#include "support/session_peers.h"
#include "support/session_venue.h"
#include "support/venue_client.h"

#include "lrvx-venue/session.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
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

constexpr uint64_t ACCOUNT = kClientAccount;
constexpr uint64_t SECOND_ACCOUNT = 8;
constexpr uint64_t STRANGER = 9;
const Endpoint CANCELS{.cancelOnDisconnect = true};
constexpr Millis AT_ONCE{2000};

bool isOver(Perimeter& venue, uint64_t account = ACCOUNT)
{
  return waitFor([&]
                 { return !isConnected(venue.registry, account); }, AT_ONCE);
}

// ---- what a session makes of a command -------------------------------------

// A session whose decoder has always just decoded `cmd`.
GatewaySession sessionWith(InboundCommand cmd)
{
  GatewaySession s(ACCOUNT, [cmd](const uint8_t*, size_t)
                   { return std::optional<InboundCommand>(cmd); }, SessionRateLimit::off().policy());
  s.authenticate(true);
  return s;
}

std::optional<InboundCommand> handled(GatewaySession& s)
{
  const uint8_t byte = 0;
  SessionReject refusal{};
  return s.handle(&byte, 1, 1000, refusal);
}

template <class Command>
Command from(uint32_t session)
{
  Command c;
  c.symbol = kJournalSymbol;
  c.session = session;
  return c;
}

template <class Command>
void expectStamped()
{
  for (const uint32_t onTheWire : {0u, 77u, kEverySession})
  {
    GatewaySession s = sessionWith(from<Command>(onTheWire));
    for (const bool on : {true, false, true})
    {
      s.setCancelOnDisconnect(on);
      const auto cmd = handled(s);
      ASSERT_TRUE(cmd.has_value());
      EXPECT_EQ(std::get<Command>(*cmd).session, on ? s.sessionId() : 0u) << onTheWire;
    }
  }
}

TEST(VenueSessionNumbers, AnOrderCarriesTheConnectionWhileItsOrdersAreToBeCancelled)
{
  expectStamped<NewOrder>();
}

TEST(VenueSessionNumbers, AQuoteCarriesTheConnectionWhileItsOrdersAreToBeCancelled)
{
  expectStamped<Quote>();
}

TEST(VenueSessionNumbers, ALadderCarriesTheConnectionWhileItsOrdersAreToBeCancelled)
{
  expectStamped<QuoteLadder>();
}

// Or one client could end the session of another, or of everybody.
TEST(VenueSessionNumbers, AClientCannotNameAConnectionInItsMassCancel)
{
  for (const uint32_t onTheWire : {0u, 77u, kEverySession})
  {
    GatewaySession s = sessionWith(from<MassCancel>(onTheWire));
    for (const bool on : {true, false})
    {
      s.setCancelOnDisconnect(on);
      const auto cmd = handled(s);
      ASSERT_TRUE(cmd.has_value());
      EXPECT_EQ(std::get<MassCancel>(*cmd).session, 0u);
      EXPECT_EQ(std::get<MassCancel>(*cmd).accountId, ACCOUNT);
    }
  }
}

// Or one client could make the orders of another outlive its connection.
TEST(VenueSessionNumbers, AClientCannotLetGoOfTheOrdersOfAConnection)
{
  for (const uint32_t onTheWire : {0u, 77u, kEverySession})
  {
    GatewaySession s = sessionWith(from<ReleaseSession>(onTheWire));
    for (const bool on : {true, false})
    {
      s.setCancelOnDisconnect(on);
      const auto cmd = handled(s);
      ASSERT_TRUE(cmd.has_value());
      EXPECT_EQ(std::get<ReleaseSession>(*cmd).session, 0u);
    }
  }
}

TEST(VenueSessionNumbers, EveryConnectionHasItsOwn)
{
  constexpr int kThreads = 4;
  constexpr int kEach = 2000;
  std::vector<std::vector<uint32_t>> numbers(kThreads);
  std::vector<std::thread> threads;
  for (std::vector<uint32_t>& mine : numbers)
  {
    threads.emplace_back([&mine]
                         {
                           for (int i = 0; i < kEach; ++i)
                           {
                             mine.push_back(sessionWith(NewOrder{}).sessionId());
                           } });
  }
  for (std::thread& t : threads)
  {
    t.join();
  }
  std::set<uint32_t> all;
  for (const std::vector<uint32_t>& mine : numbers)
  {
    all.insert(mine.begin(), mine.end());
  }
  EXPECT_EQ(all.size(), size_t{kThreads * kEach});
  EXPECT_EQ(all.count(0), 0u);
  EXPECT_EQ(all.count(kEverySession), 0u);
}

// ---- the end of a connection ------------------------------------------------

template <class Client>
class VenueDisconnect : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueDisconnect, EveryClient, ClientName);

template <class Client>
void expectCancelsAfter(const Ending<Client>& ending)
{
  SCOPED_TRACE(ending.how);
  Perimeter venue;
  const int port = Client::open(venue, {ACCOUNT}, ending.endpoint);
  Client client;
  Client other;
  ASSERT_TRUE(client.enter(port));
  client.order(1, 3);
  client.quotes(ACCOUNT, 1);
  client.order(2, 3);
  ASSERT_TRUE(heard(venue, 3));
  ending.end(venue, port, client, other);
  heard(venue, 5, ending.takes + AT_ONCE);
  venue.stop();
  EXPECT_EQ(venue.tape.lines(),
            (Lines{"A: order 1 on 3", "A: quotes on 1", "A: order 2 on 3", "end of A on 1",
                   "end of A on 3"}));
}

TYPED_TEST(VenueDisconnect, HoweverAConnectionEndsItsOrdersAreCancelled)
{
  std::vector<std::thread> venues;
  for (const Ending<TypeParam>& ending : endings<TypeParam>())
  {
    venues.emplace_back([ending]
                        { expectCancelsAfter(ending); });
  }
  for (std::thread& t : venues)
  {
    t.join();
  }
}

TYPED_TEST(VenueDisconnect, EveryInstrumentIsCancelledOnceAndInOrder)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1, 9);
  client.order(2, 3);
  client.quotes(ACCOUNT, 70'000);
  client.order(3, 9);
  client.order(4, 4'000'000'000);
  client.order(5, 1000);
  client.quotes(ACCOUNT, 3);
  ASSERT_TRUE(heard(venue, 7));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(),
            (Lines{"A: order 1 on 9", "A: order 2 on 3", "A: quotes on 70000", "A: order 3 on 9",
                   "A: order 4 on 4000000000", "A: order 5 on 1000", "A: quotes on 3",
                   "end of A on 3", "end of A on 9", "end of A on 1000", "end of A on 70000",
                   "end of A on 4000000000"}));
}

// The connection cannot know what is left on an instrument: a report may be on
// its way.
TYPED_TEST(VenueDisconnect, AnInstrumentIsCancelledAlsoWhenNothingSeemsLeftOnIt)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1);
  client.cancel(1);
  ASSERT_TRUE(heard(venue, 2));
  ASSERT_FALSE(venue.rests(1));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: order 1 on 1", "cancel 1 on 1", "end of A on 1"}));
}

TYPED_TEST(VenueDisconnect, AConnectionThatPlacedNothingCancelsNothing)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.cancel(1, 3);
  client.replace(2, 4);
  ASSERT_TRUE(heard(venue, 2));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"cancel 1 on 3", "replace 2 on 4"}));
}

TYPED_TEST(VenueDisconnect, WithoutCancelOnDisconnectNothingIsCancelled)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, {.cancelOnDisconnect = false});
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1);
  client.quotes(ACCOUNT);
  ASSERT_TRUE(heard(venue, 2));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"-: order 1 on 1", "-: quotes on 1"}));
  EXPECT_TRUE(venue.rests(1));
}

TYPED_TEST(VenueDisconnect, QuotesAreTakenOffTheBookLikeOrders)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.quotes(ACCOUNT);
  client.order(1);
  ASSERT_TRUE(heard(venue, 2));
  venue.submit(limit(50, Side::BUY, 80, 1, STRANGER));
  ASSERT_EQ(venue.openOrders(ACCOUNT), 3u);
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.openOrders(ACCOUNT), 0u);
  EXPECT_TRUE(venue.rests(50));
}

// A quote has no message of its own in the protocols here; a venue brings the
// decoder it wants.
TEST(VenueDisconnectOfAMaker, APlainQuoteIsTakenOffTheBookToo)
{
  Perimeter venue;
  const int port = venue.openSbe({ACCOUNT}, CANCELS, [](const uint8_t* p, size_t n)
                                 {
    auto cmd = SbeOrderEntryCodec::decode(p, n);
    if (cmd)
    {
      if (const auto* l = std::get_if<QuoteLadder>(&*cmd))
      {
        Quote q;
        q.accountId = l->accountId;
        q.symbol = l->symbol;
        q.bidId = l->bidIdBase;
        q.askId = l->askIdBase;
        q.bidPrice = l->level[0].bidPrice;
        q.bidQty = l->level[0].bidQty;
        q.askPrice = l->level[0].askPrice;
        q.askQty = l->level[0].askQty;
        cmd = InboundCommand{q};
      }
    }
    return cmd; });
  SbeOver<OverTcp> client;
  ASSERT_TRUE(client.enter(port));
  client.quotes(ACCOUNT);
  ASSERT_TRUE(heard(venue, 1));
  ASSERT_EQ(venue.openOrders(ACCOUNT), 2u);
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: quotes on 1", "end of A on 1"}));
  EXPECT_EQ(venue.openOrders(ACCOUNT), 0u);
}

TYPED_TEST(VenueDisconnect, ThereIsNoLimitOnHowMuchIsCancelled)
{
  constexpr OrderId kOrders = 3000;
  constexpr SymbolId kInstruments = 1500;
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  Lines expected;
  std::vector<uint8_t> message;
  for (OrderId id = 1; id <= kOrders; ++id)
  {
    const SymbolId symbol = 1 + (id * 7) % kInstruments;
    client.order(id, symbol);
    expected.push_back("A: order " + std::to_string(id) + " on " + std::to_string(symbol));
    // Every order is answered, and a client that lets too many answers wait is
    // cut off.
    if (id > 100)
    {
      ASSERT_EQ(client.connection().read(message), Got::Message);
    }
  }
  ASSERT_TRUE(heard(venue, kOrders));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  for (SymbolId symbol = 1; symbol <= kInstruments; ++symbol)
  {
    expected.push_back("end of A on " + std::to_string(symbol));
  }
  EXPECT_TRUE(venue.tape.lines() == expected);
  EXPECT_EQ(venue.openOrders(ACCOUNT), 0u);
}

// ---- and nothing else -------------------------------------------------------

TYPED_TEST(VenueDisconnect, TheConnectionThatTookOverKeepsItsOrders)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam first;
  ASSERT_TRUE(first.enter(port));
  first.order(1);
  ASSERT_TRUE(heard(venue, 1));
  TypeParam second;
  ASSERT_TRUE(second.enter(port));
  second.order(2);
  EXPECT_TRUE(waitFor([&]
                      { return venue.tape.has("end of A on 1") && venue.tape.has("B: order 2 on 1"); },
                      AT_ONCE));
  EXPECT_FALSE(venue.rests(1));
  EXPECT_TRUE(venue.rests(2));
  second.close();
  EXPECT_TRUE(heard(venue, 4, AT_ONCE));
  EXPECT_TRUE(venue.tape.has("end of B on 1"));
  EXPECT_FALSE(venue.rests(2));
}

TYPED_TEST(VenueDisconnect, OrdersAnEarlierConnectionLeftStay)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port, 0, false));
  client.order(1);
  ASSERT_TRUE(heard(venue, 1));
  client.close();
  ASSERT_TRUE(isOver(venue));
  ASSERT_TRUE(client.enter(port));
  client.order(2);
  ASSERT_TRUE(heard(venue, 2));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"-: order 1 on 1", "A: order 2 on 1", "end of A on 1"}));
  EXPECT_TRUE(venue.rests(1));
  EXPECT_FALSE(venue.rests(2));
}

TYPED_TEST(VenueDisconnect, OrdersOfEveryAccountOfTheConnectionAreCancelled)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT, SECOND_ACCOUNT}, CANCELS);
  venue.submit(limit(50, Side::BUY, 80, 1, SECOND_ACCOUNT));
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1, kJournalSymbol, ACCOUNT);
  client.order(2, kJournalSymbol, SECOND_ACCOUNT);
  ASSERT_TRUE(heard(venue, 2));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: order 1 on 1", "A: order 2 on 1", "end of A on 1"}));
  EXPECT_FALSE(venue.rests(1));
  EXPECT_FALSE(venue.rests(2));
  EXPECT_TRUE(venue.rests(50)) << "it did not come over this connection";
}

// A cancel the session refused did not reach the order.
TYPED_TEST(VenueDisconnect, AnOrderWhoseCancelWasRefusedIsStillCancelled)
{
  Perimeter venue;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1);
  ASSERT_TRUE(heard(venue, 1));
  const uint64_t reports = venue.registry.lastSeq(ACCOUNT);
  client.cancel(1, kJournalSymbol, STRANGER);
  client.replace(1, kJournalSymbol, STRANGER);
  ASSERT_TRUE(waitFor([&]
                      { return venue.registry.lastSeq(ACCOUNT) == reports + 2; }));
  ASSERT_TRUE(venue.rests(1));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: order 1 on 1", "end of A on 1"}));
  EXPECT_FALSE(venue.rests(1));
}

// ---- the setting changes ----------------------------------------------------

template <class Transport>
class VenueDisconnectSbe : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueDisconnectSbe, EveryTransport, TransportName);

TYPED_TEST(VenueDisconnectSbe, OrdersSentSinceTheSettingWasLastTurnedOnAreCancelled)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, {.cancelOnDisconnect = false});
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port));
  client.order(1);
  client.peer.cancelOnDisconnect(true);
  client.order(2);
  client.peer.cancelOnDisconnect(false);
  client.order(3);
  client.peer.cancelOnDisconnect(true);
  client.order(4);
  client.peer.cancelOnDisconnect(true);
  ASSERT_TRUE(heard(venue, 5));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"-: order 1 on 1", "A: order 2 on 1", "A lets go on 1",
                                       "-: order 3 on 1", "A: order 4 on 1", "end of A on 1"}));
  EXPECT_TRUE(venue.rests(1));
  EXPECT_TRUE(venue.rests(2)) << "the client turned the setting off after it";
  EXPECT_TRUE(venue.rests(3));
  EXPECT_FALSE(venue.rests(4));
}

// It lets go when it is told to and not when it ends, or a venue that crashed
// in between would cancel them.
TYPED_TEST(VenueDisconnectSbe, TurnedOffTheConnectionLetsGoOnEveryInstrumentAtOnce)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, CANCELS);
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port));
  client.order(1, 9);
  client.order(2, 3);
  client.order(3, 9);
  client.peer.cancelOnDisconnect(false);
  ASSERT_TRUE(heard(venue, 5));
  client.peer.cancelOnDisconnect(false);
  client.order(4, 9);
  ASSERT_TRUE(heard(venue, 6));
  const Lines before = venue.tape.lines();
  EXPECT_EQ(before, (Lines{"A: order 1 on 9", "A: order 2 on 3", "A: order 3 on 9",
                           "A lets go on 3", "A lets go on 9", "-: order 4 on 9"}));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), before);
}

TYPED_TEST(VenueDisconnectSbe, WithTheSettingOffAtTheEndNothingIsCancelled)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, CANCELS);
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port));
  client.order(1);
  client.peer.cancelOnDisconnect(false);
  client.order(2);
  ASSERT_TRUE(heard(venue, 3));
  client.close();
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(), (Lines{"A: order 1 on 1", "A lets go on 1", "-: order 2 on 1"}));
  EXPECT_TRUE(venue.rests(1));
}

template <class Transport>
class VenueDisconnectFix : public ::testing::Test
{
};
TYPED_TEST_SUITE(VenueDisconnectFix, EveryTransport, TransportName);

TYPED_TEST(VenueDisconnectFix, TheLogonDecidesAndOtherwiseTheGateway)
{
  struct Case
  {
    bool gateway;
    std::optional<bool> logon;
    bool cancels;
  };
  for (const Case& c : std::vector<Case>{{false, {}, false},
                                         {true, {}, true},
                                         {false, true, true},
                                         {true, true, true},
                                         {true, false, false},
                                         {false, false, false}})
  {
    SCOPED_TRACE(std::string("gateway ") + (c.gateway ? "on" : "off") + ", logon " +
                 (!c.logon ? "silent" : *c.logon ? "on"
                                                 : "off"));
    Perimeter venue;
    const int port =
        venue.openFix<TypeParam>({ACCOUNT}, {.cancelOnDisconnect = c.gateway});
    FixOver<TypeParam> client;
    ASSERT_TRUE(client.enter(port, 0, c.logon));
    client.order(1);
    client.quotes(ACCOUNT);
    ASSERT_TRUE(heard(venue, 2));
    client.close();
    EXPECT_TRUE(isOver(venue));
    venue.stop();
    EXPECT_EQ(venue.tape.lines(),
              c.cancels ? (Lines{"A: order 1 on 1", "A: quotes on 1", "end of A on 1"})
                        : (Lines{"-: order 1 on 1", "-: quotes on 1"}));
    EXPECT_EQ(venue.rests(1), !c.cancels);
  }
}

// The orders were cancelled when nobody was there to hear of it.
TYPED_TEST(VenueDisconnectFix, TheOwnerCanAskForTheReportsWhenItIsBack)
{
  Perimeter venue;
  const int port = venue.openFix<TypeParam>({ACCOUNT}, CANCELS);
  FixOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port));
  client.order(1);
  const FixMessage accepted = client.peer.read();
  ASSERT_EQ(accepted[150], "0");
  client.close();
  ASSERT_TRUE(waitFor([&]
                      { return venue.tape.has("end of A on 1"); }, AT_ONCE));
  ASSERT_TRUE(isOver(venue));

  ASSERT_TRUE(client.peer.connectTo(port));
  client.peer.logon();
  ASSERT_EQ(client.peer.read().type(), "A");
  client.peer.resendRequest(accepted.seq() + 1);
  const FixMessage canceled = client.peer.read();
  EXPECT_EQ(canceled.type(), "8");
  EXPECT_EQ(canceled[150], "4");
  EXPECT_EQ(canceled.orderId(), 1u);
  EXPECT_EQ(canceled.seq(), accepted.seq() + 1);
}

// ---- what a client that reads still gets ------------------------------------

constexpr OrderId QUEUED = 200;

TYPED_TEST(VenueDisconnectFix, TheAnswerToALogoutFollowsEverythingBeforeIt)
{
  Perimeter venue;
  const int port = venue.openFix<TypeParam>({ACCOUNT}, CANCELS);
  FixOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port, kSmallReceiveBuffer));
  venue.fill(ACCOUNT, 1, QUEUED);
  client.peer.admin("5");
  expectNewFills(client.peer.read(QUEUED), 2, range(1, QUEUED));
  EXPECT_EQ(client.peer.read().type(), "5");
  EXPECT_TRUE(client.peer.isClosed());
}

TYPED_TEST(VenueDisconnectFix, AClientThatIsSentAwayIsToldWhy)
{
  Perimeter venue;
  const int port = venue.openFix<TypeParam>({ACCOUNT}, CANCELS);
  FixOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port, kSmallReceiveBuffer));
  venue.fill(ACCOUNT, 1, QUEUED);
  client.peer.next = 1;
  client.order(1);
  expectNewFills(client.peer.read(QUEUED), 2, range(1, QUEUED));
  const FixMessage last = client.peer.read();
  EXPECT_EQ(last.type(), "5");
  EXPECT_EQ(last[58], "MsgSeqNum too low, expected 2");
  EXPECT_TRUE(client.peer.isClosed());
}

TYPED_TEST(VenueDisconnectSbe, AClientThatStoppedSendingStillGetsItsReports)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, CANCELS);
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port, kSmallReceiveBuffer));
  client.order(1);
  ASSERT_TRUE(heard(venue, 1));
  venue.fill(ACCOUNT, 1, QUEUED);
  ASSERT_TRUE(client.connection().endSending());
  EXPECT_TRUE(client.peer.read().is(SbePeer::Out::Accepted));
  for (OrderId id = 1; id <= QUEUED && !this->HasFailure(); ++id)
  {
    const auto report = client.peer.read();
    EXPECT_TRUE(report.is(SbePeer::Out::Executed));
    EXPECT_EQ(report.orderId(), id);
  }
  EXPECT_TRUE(client.peer.isClosed());
}

// More than the sockets hold, so the venue has to go on writing after the end.
TYPED_TEST(VenueDisconnectSbe, AClientThatReadsGetsALongQueueToItsEnd)
{
  Perimeter venue;
  const int port = venue.openSbe<TypeParam>({ACCOUNT}, CANCELS);
  SbeOver<TypeParam> client;
  ASSERT_TRUE(client.enter(port));
  ASSERT_TRUE(waitFor([&]
                      { return isConnected(venue.registry, ACCOUNT); }));
  venue.flood(ACCOUNT);
  ASSERT_TRUE(client.connection().endSending());
  size_t reports = 0;
  std::vector<uint8_t> message;
  while (client.connection().read(message) == Got::Message)
  {
    ++reports;
  }
  EXPECT_EQ(reports, 160u);
}

// ---- a handler that throws --------------------------------------------------

constexpr OrderId POISON = 66;

void throwAt(const InboundCommand& cmd)
{
  if (const auto* o = std::get_if<NewOrder>(&cmd); o != nullptr && o->id == POISON)
  {
    throw std::runtime_error("the handler has failed");
  }
}

TYPED_TEST(VenueDisconnect, AnExceptionFromTheHandlerEndsTheConnectionLikeAnythingElse)
{
  Perimeter venue;
  venue.afterCommand = throwAt;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1, 3);
  client.order(POISON, 1);
  ASSERT_TRUE(heard(venue, 2));
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_FALSE(venue.rests(POISON));
  EXPECT_EQ(venue.tape.lines(),
            (Lines{"A: order 1 on 3", "A: order 66 on 1", "end of A on 1", "end of A on 3"}));
}

TYPED_TEST(VenueDisconnect, ACancelThatThrowsDoesNotHoldBackTheOthers)
{
  Perimeter venue;
  venue.afterCommand = [](const InboundCommand& cmd)
  {
    if (std::holds_alternative<MassCancel>(cmd))
    {
      throw 1;  // not even an exception class
    }
    throwAt(cmd);
  };
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(1, 3);
  client.order(2, 5);
  client.order(POISON, 4);
  ASSERT_TRUE(heard(venue, 3));
  EXPECT_TRUE(isOver(venue));
  venue.stop();
  EXPECT_EQ(venue.tape.lines(),
            (Lines{"A: order 1 on 3", "A: order 2 on 5", "A: order 66 on 4", "end of A on 3",
                   "end of A on 4", "end of A on 5"}));
}

TYPED_TEST(VenueDisconnect, AnExceptionLeavesOtherConnectionsAlone)
{
  Perimeter venue;
  venue.afterCommand = throwAt;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  const int otherPort = TypeParam::open(venue, {SECOND_ACCOUNT}, CANCELS);
  TypeParam client;
  TypeParam other;
  ASSERT_TRUE(client.enter(port));
  ASSERT_TRUE(other.enter(otherPort));
  other.order(1);
  ASSERT_TRUE(heard(venue, 1));
  client.order(POISON);
  ASSERT_TRUE(heard(venue, 2));
  ASSERT_TRUE(isOver(venue));
  other.order(2);
  EXPECT_TRUE(waitFor([&]
                      { return venue.tape.has("A: order 2 on 1"); }));
  EXPECT_TRUE(venue.rests(1));
  EXPECT_TRUE(isConnected(venue.registry, SECOND_ACCOUNT));
}

TYPED_TEST(VenueDisconnect, AfterAnExceptionTheAccountGoesOnOverANewConnection)
{
  Perimeter venue;
  venue.afterCommand = throwAt;
  const int port = TypeParam::open(venue, {ACCOUNT}, CANCELS);
  TypeParam client;
  ASSERT_TRUE(client.enter(port));
  client.order(POISON);
  ASSERT_TRUE(heard(venue, 1));
  // Reports must not look for the connection that is gone.
  ASSERT_TRUE(isOver(venue));
  venue.fill(ACCOUNT, 1000);
  std::vector<uint8_t> message;
  while (client.connection().read(message) == Got::Message)
  {
  }

  ASSERT_TRUE(client.enter(port));
  client.order(2);
  EXPECT_TRUE(waitFor([&]
                      { return venue.tape.has("B: order 2 on 1"); }));
  EXPECT_TRUE(venue.rests(2));
  const uint64_t reports = venue.registry.lastSeq(ACCOUNT);
  venue.fill(ACCOUNT, 1001);
  EXPECT_EQ(venue.registry.lastSeq(ACCOUNT), reports + 1);
  bool told = false;
  while (!told && client.connection().read(message) == Got::Message)
  {
    if constexpr (TypeParam::kIsFix)
    {
      told = std::string(message.begin(), message.end()).find(
                 "\x01"
                 "37=1001\x01") != std::string::npos;
    }
    else
    {
      told = sbe::getU64(message.data() + sbe::kHeaderSize) == 1001;
    }
  }
  EXPECT_TRUE(told);
}

}  // namespace
