/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A cancel or a replace that the session refuses is answered as a refused
 * request, not as an order that is dead: the order it names goes on.
 */
#include "support/command_tape.h"
#include "support/session_peers.h"
#include "support/session_venue.h"
#include "support/venue_client.h"

#include "lrvx-venue/sbe.h"
#include "lrvx-venue/session.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t ACCOUNT = kClientAccount;
constexpr uint64_t STRANGER = 9;

// Room for two orders or cancels, or for one replace, which counts twice.
SessionRateLimit twoActions(uint32_t banAfterRejects)
{
  SessionRateLimit limit;
  limit.actionsPerWindow = 2;
  limit.windowNs = 60'000'000'000LL;
  limit.banAfterRejects = banAfterRejects;
  limit.banNs = 180'000'000'000LL;
  return limit;
}

// ---- the report a refusal becomes ------------------------------------------

enum class Refused
{
  BeforeTheLogon,
  ForAForeignAccount,
  OverTheRateLimit,
};

constexpr Refused WAYS[] = {Refused::BeforeTheLogon, Refused::ForAForeignAccount,
                            Refused::OverTheRateLimit};

RejectReason reasonOf(Refused how)
{
  return how == Refused::OverTheRateLimit ? RejectReason::RateLimited
                                          : RejectReason::Unauthenticated;
}

std::string nameOf(Refused how)
{
  return how == Refused::BeforeTheLogon       ? "before the logon"
         : how == Refused::ForAForeignAccount ? "for a foreign account"
                                              : "over the rate limit";
}

// How the session of ACCOUNT answers `cmd`, which it refuses.
template <class Command>
OutboundEvent answerTo(Command cmd, Refused how)
{
  cmd.accountId = how == Refused::ForAForeignAccount ? STRANGER : 0;
  GatewaySession s(ACCOUNT, [cmd](const uint8_t*, size_t)
                   { return std::optional<InboundCommand>(cmd); }, twoActions(0).policy());
  s.authenticate(how != Refused::BeforeTheLogon);

  const uint8_t byte = 0;
  SessionReject why{};
  RejectEcho echo;
  int admitted = 0;
  while (admitted < 3 && s.handle(&byte, 1, 1000, why, &echo).has_value())
  {
    ++admitted;
  }
  EXPECT_LT(admitted, 3) << "never refused";
  EXPECT_EQ(admitted > 0, how == Refused::OverTheRateLimit);
  return refusalOf(echo, why, ACCOUNT);
}

template <class Command>
void expectRefusedRequest(const Command& cmd, CancelRejected expected)
{
  for (const Refused how : WAYS)
  {
    SCOPED_TRACE(nameOf(how));
    const OutboundEvent answer = answerTo(cmd, how);
    const auto* got = std::get_if<CancelRejected>(&answer);
    ASSERT_NE(got, nullptr);
    EXPECT_EQ(got->id, expected.id);
    EXPECT_EQ(got->symbol, 3u);
    EXPECT_EQ(got->reason, reasonOf(how));
    EXPECT_EQ(got->account, ACCOUNT);
    EXPECT_EQ(got->wasReplace, expected.wasReplace);
    EXPECT_EQ(got->clientOrderId, expected.clientOrderId);
    EXPECT_EQ(got->origClientOrderId, expected.origClientOrderId);
  }
}

template <class Command>
void expectRefusedOrder(const Command& cmd, OrderId id, uint64_t name)
{
  for (const Refused how : WAYS)
  {
    SCOPED_TRACE(nameOf(how));
    const OutboundEvent answer = answerTo(cmd, how);
    const auto* got = std::get_if<OrderRejected>(&answer);
    ASSERT_NE(got, nullptr);
    EXPECT_EQ(got->id, id);
    EXPECT_EQ(got->symbol, 3u);
    EXPECT_EQ(got->reason, reasonOf(how));
    EXPECT_EQ(got->account, ACCOUNT);
    EXPECT_EQ(got->clientOrderId, name);
  }
}

CancelOrder cancelOf(OrderId id, OrderRef idIs, uint64_t requestName = 0)
{
  CancelOrder c;
  c.id = id;
  c.symbol = 3;
  c.idIs = idIs;
  c.clientOrderId = requestName;
  return c;
}

ModifyOrder replaceOf(OrderId id, OrderRef idIs, uint64_t newName)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = 3;
  m.newPrice = Price::fromDouble(91);
  m.newQty = Quantity::fromDouble(2);
  m.newClientOrderId = newName;
  m.idIs = idIs;
  return m;
}

CancelRejected refused(OrderId id, bool wasReplace, uint64_t name, uint64_t nameOfTheOrder)
{
  CancelRejected r;
  r.id = id;
  r.wasReplace = wasReplace;
  r.clientOrderId = name;
  r.origClientOrderId = nameOfTheOrder;
  return r;
}

TEST(VenueRefusedRequest, ACancelByTheVenuesNumberIsAnsweredWithTheNumber)
{
  expectRefusedRequest(cancelOf(41, OrderRef::VenueId), refused(41, false, 0, 0));
}

TEST(VenueRefusedRequest, ACancelByTheOrdersNameIsAnsweredWithTheName)
{
  expectRefusedRequest(cancelOf(41, OrderRef::ClientName), refused(41, false, 0, 41));
}

TEST(VenueRefusedRequest, ACancelWithANameOfItsOwnIsAnsweredWithThatNameToo)
{
  expectRefusedRequest(cancelOf(41, OrderRef::VenueId, 55), refused(41, false, 55, 0));
  expectRefusedRequest(cancelOf(41, OrderRef::ClientName, 55), refused(41, false, 55, 41));
}

TEST(VenueRefusedRequest, AReplaceIsAnsweredWithTheNameItWouldHaveGiven)
{
  expectRefusedRequest(replaceOf(41, OrderRef::VenueId, 55), refused(41, true, 55, 0));
}

TEST(VenueRefusedRequest, AReplaceByTheOrdersNameIsAnsweredWithBothNames)
{
  expectRefusedRequest(replaceOf(41, OrderRef::ClientName, 55), refused(41, true, 55, 41));
}

TEST(VenueRefusedRequest, AReplaceThatLeavesTheNameIsStillARefusedReplace)
{
  expectRefusedRequest(replaceOf(41, OrderRef::ClientName, 0), refused(41, true, 0, 41));
}

TEST(VenueRefusedRequest, ARefusedOrderIsARejectedOrder)
{
  NewOrder o;
  o.id = 41;
  o.symbol = 3;
  o.clientOrderId = 55;
  expectRefusedOrder(o, 41, 55);
}

TEST(VenueRefusedRequest, ARefusedQuoteIsARejectedOrder)
{
  Quote q;
  q.bidId = 41;
  q.askId = 42;
  q.symbol = 3;
  q.clientOrderId = 55;
  expectRefusedOrder(q, 41, 55);
}

TEST(VenueRefusedRequest, ARefusedLadderIsARejectedOrder)
{
  QuoteLadder l;
  l.bidIdBase = 41;
  l.askIdBase = 61;
  l.symbol = 3;
  l.levels = 1;
  l.clientOrderId = 55;
  expectRefusedOrder(l, 41, 55);
}

// It names no order, so there is none the client could believe alive or dead.
TEST(VenueRefusedRequest, ARefusedMassCancelIsNotARefusedCancelOfOneOrder)
{
  for (const Refused how : WAYS)
  {
    SCOPED_TRACE(nameOf(how));
    const OutboundEvent answer = answerTo(MassCancel{0, 3}, how);
    const auto* got = std::get_if<OrderRejected>(&answer);
    ASSERT_NE(got, nullptr);
    EXPECT_EQ(got->id, 0u);
    EXPECT_EQ(got->reason, reasonOf(how));
  }
}

TEST(VenueRefusedRequest, AFrameThatDoesNotDecodeIsARejectedOrder)
{
  GatewaySession s(ACCOUNT, [](const uint8_t*, size_t)
                   { return std::optional<InboundCommand>(); }, SessionRateLimit::off().policy());
  s.authenticate(true);
  // It says 35=F, but which order it means cannot be told.
  const std::string frame = "35=F\00111=55\00141=what\001";
  SessionReject why{};
  RejectEcho echo;
  ASSERT_FALSE(s.handle(reinterpret_cast<const uint8_t*>(frame.data()), frame.size(), 1000, why,
                        &echo)
                   .has_value());
  const OutboundEvent answer = refusalOf(echo, why, ACCOUNT);
  const auto* got = std::get_if<OrderRejected>(&answer);
  ASSERT_NE(got, nullptr);
  EXPECT_EQ(got->reason, RejectReason::MalformedMessage);
  EXPECT_EQ(got->account, ACCOUNT);
  EXPECT_EQ(got->clientOrderId, 55u);
}

// ---- on the wire -----------------------------------------------------------

// The milliseconds in "<what>: retry in N ms", 0 if the text is another one.
uint64_t waitIn(const std::string& text, const std::string& what)
{
  const std::string start = what + ": retry in ";
  const std::string end = " ms";
  if (text.size() <= start.size() + end.size() || text.compare(0, start.size(), start) != 0 ||
      text.compare(text.size() - end.size(), end.size(), end) != 0)
  {
    return 0;
  }
  return std::strtoull(text.c_str() + start.size(), nullptr, 10);
}

template <class Transport>
class VenueRefusedFixCancel : public ::testing::Test
{
 protected:
  // The client has orders 1 and 2 in the book, and has used up its limit if
  // there is one.
  void enter(const SessionRateLimit& limit)
  {
    const int port = venue.openFix<Transport>({ACCOUNT}, {.rateLimit = limit});
    ASSERT_TRUE(client.enter(port));
    ASSERT_TRUE(client.order(1));
    ASSERT_TRUE(client.order(2));
    ASSERT_EQ(client.peer.read()[150], "0");
    ASSERT_EQ(client.peer.read()[150], "0");
  }

  void expectNothingElseWasHeard()
  {
    EXPECT_TRUE(venue.rests(1));
    EXPECT_EQ(venue.tape.size(), 2u);
  }

  Perimeter venue;
  FixOver<Transport> client;
};
TYPED_TEST_SUITE(VenueRefusedFixCancel, EveryTransport, TransportName);

TYPED_TEST(VenueRefusedFixCancel, ACancelOverTheRateLimitIsACancelReject)
{
  this->enter(twoActions(0));
  ASSERT_TRUE(this->client.cancel(1));

  const FixMessage answer = this->client.peer.read();
  EXPECT_EQ(answer.type(), "9");
  EXPECT_EQ(answer[434], "1");
  EXPECT_EQ(answer[11], "501");
  EXPECT_EQ(answer[41], "1");
  EXPECT_EQ(answer[37], "1");
  EXPECT_TRUE(answer.has(39));
  EXPECT_NE(answer[39], "8");
  EXPECT_EQ(answer[102], "99");
  const uint64_t wait = waitIn(answer[58], "RateLimited");
  EXPECT_GT(wait, 0u) << answer[58];
  EXPECT_LE(wait, 60'000u) << answer[58];
  this->expectNothingElseWasHeard();
}

TYPED_TEST(VenueRefusedFixCancel, AReplaceOverTheRateLimitIsACancelRejectWithBothNames)
{
  this->enter(twoActions(0));
  ASSERT_TRUE(this->client.replace(1));  // to be called 701

  const FixMessage answer = this->client.peer.read();
  EXPECT_EQ(answer.type(), "9");
  EXPECT_EQ(answer[434], "2");
  EXPECT_EQ(answer[11], "701");
  EXPECT_EQ(answer[41], "1");
  EXPECT_TRUE(answer.has(39));
  EXPECT_NE(answer[39], "8");
  EXPECT_EQ(answer[102], "99");
  EXPECT_GT(waitIn(answer[58], "RateLimited"), 0u) << answer[58];
  this->expectNothingElseWasHeard();
}

TYPED_TEST(VenueRefusedFixCancel, ABannedClientIsToldHowLongItsCancelsAreRefused)
{
  this->enter(twoActions(1));
  ASSERT_TRUE(this->client.cancel(1));

  const FixMessage answer = this->client.peer.read();
  EXPECT_EQ(answer.type(), "9");
  EXPECT_EQ(answer[434], "1");
  EXPECT_EQ(answer[11], "501");
  EXPECT_EQ(answer[41], "1");
  EXPECT_EQ(answer[102], "99");
  const uint64_t wait = waitIn(answer[58], "RateLimitBanned");
  EXPECT_GT(wait, 60'000u) << answer[58];
  EXPECT_LE(wait, 180'000u) << answer[58];
  this->expectNothingElseWasHeard();
}

TYPED_TEST(VenueRefusedFixCancel, ACancelForAForeignAccountIsACancelReject)
{
  this->enter(SessionRateLimit::off());
  ASSERT_TRUE(this->client.cancel(1, kJournalSymbol, STRANGER));
  ASSERT_TRUE(this->client.replace(1, kJournalSymbol, STRANGER));

  const std::vector<FixMessage> answers = this->client.peer.read(2);
  ASSERT_EQ(answers.size(), 2u);
  EXPECT_EQ(answers[0][434], "1");
  EXPECT_EQ(answers[0][11], "501");
  EXPECT_EQ(answers[1][434], "2");
  EXPECT_EQ(answers[1][11], "701");
  for (const FixMessage& answer : answers)
  {
    EXPECT_EQ(answer.type(), "9");
    EXPECT_EQ(answer[41], "1");
    EXPECT_TRUE(answer.has(39));
    EXPECT_NE(answer[39], "8");
    EXPECT_EQ(answer[102], "99");
    EXPECT_EQ(answer[58], "Unauthenticated");
  }
  this->expectNothingElseWasHeard();
}

TYPED_TEST(VenueRefusedFixCancel, AnOrderBetweenThemIsStillARejectedOrder)
{
  this->enter(twoActions(0));
  ASSERT_TRUE(this->client.cancel(1));
  ASSERT_TRUE(this->client.order(3));
  ASSERT_TRUE(this->client.replace(1));

  const std::vector<FixMessage> answers = this->client.peer.read(3);
  ASSERT_EQ(answers.size(), 3u);
  EXPECT_EQ(answers[0].type(), "9");
  EXPECT_EQ(answers[1].type(), "8");
  EXPECT_EQ(answers[1][150], "8");
  EXPECT_EQ(answers[1][39], "8");
  EXPECT_EQ(answers[1][11], "3");
  EXPECT_GT(waitIn(answers[1][58], "RateLimited"), 0u) << answers[1][58];
  EXPECT_EQ(answers[2].type(), "9");
  this->expectNothingElseWasHeard();
}

struct SbeRefusal
{
  uint16_t what;
  uint64_t id;
  uint32_t symbol;
  uint8_t reason;
  uint8_t wasReplace;

  bool operator==(const SbeRefusal&) const = default;
};

void PrintTo(const SbeRefusal& r, std::ostream* out)
{
  *out << "{template " << r.what << ", order " << r.id << ", symbol " << r.symbol << ", reason "
       << int{r.reason} << ", replace " << int{r.wasReplace} << "}";
}

// Template 22 is CancelRejected: orderId, symbol, reason, wasReplace.
// Template 14 is Rejected, and begins with the same three.
template <class Frame>
SbeRefusal refusalIn(const Frame& f)
{
  const uint8_t* body = f.bytes.data() + sbe::kHeaderSize;
  const uint16_t what = SbeOrderEntryCodec::templateId(f.bytes.data(), f.bytes.size());
  return {what, sbe::getU64(body), sbe::getU32(body + 8), body[12],
          what == 22 ? body[13] : uint8_t{0}};
}

template <class Transport>
class VenueRefusedSbeCancel : public ::testing::Test
{
 protected:
  void enter(const SessionRateLimit& limit)
  {
    const int port = venue.openSbe<Transport>({ACCOUNT}, {.rateLimit = limit});
    ASSERT_TRUE(client.enter(port));
    ASSERT_TRUE(client.order(1));
    ASSERT_TRUE(client.order(2));
    ASSERT_TRUE(client.peer.read().is(SbeOrderEntryCodec::OutTmpl::Accepted));
    ASSERT_TRUE(client.peer.read().is(SbeOrderEntryCodec::OutTmpl::Accepted));
  }

  SbeRefusal answer() { return refusalIn(client.peer.read()); }

  void expectNothingElseWasHeard()
  {
    EXPECT_TRUE(venue.rests(1));
    EXPECT_EQ(venue.tape.size(), 2u);
  }

  Perimeter venue;
  SbeOver<Transport> client;
};
TYPED_TEST_SUITE(VenueRefusedSbeCancel, EveryTransport, TransportName);

TYPED_TEST(VenueRefusedSbeCancel, OverTheRateLimitEachRequestIsAnsweredAsWhatItIs)
{
  this->enter(twoActions(0));
  ASSERT_TRUE(this->client.cancel(1));
  ASSERT_TRUE(this->client.order(3));
  ASSERT_TRUE(this->client.replace(1));

  const auto limited = static_cast<uint8_t>(RejectReason::RateLimited);
  EXPECT_EQ(this->answer(), (SbeRefusal{22, 1, kJournalSymbol, limited, 0}));
  EXPECT_EQ(this->answer(), (SbeRefusal{14, 3, kJournalSymbol, limited, 0}));
  EXPECT_EQ(this->answer(), (SbeRefusal{22, 1, kJournalSymbol, limited, 1}));
  this->expectNothingElseWasHeard();
}

TYPED_TEST(VenueRefusedSbeCancel, ForAForeignAccountEachRequestIsAnsweredAsWhatItIs)
{
  this->enter(SessionRateLimit::off());
  ASSERT_TRUE(this->client.cancel(1, kJournalSymbol, STRANGER));
  ASSERT_TRUE(this->client.order(3, kJournalSymbol, STRANGER));
  ASSERT_TRUE(this->client.replace(1, kJournalSymbol, STRANGER));

  const auto foreign = static_cast<uint8_t>(RejectReason::Unauthenticated);
  EXPECT_EQ(this->answer(), (SbeRefusal{22, 1, kJournalSymbol, foreign, 0}));
  EXPECT_EQ(this->answer(), (SbeRefusal{14, 3, kJournalSymbol, foreign, 0}));
  EXPECT_EQ(this->answer(), (SbeRefusal{22, 1, kJournalSymbol, foreign, 1}));
  this->expectNothingElseWasHeard();
}

}  // namespace
