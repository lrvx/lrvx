/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * FIX MassQuote (35=i) / QuoteCancel (35=Z) / QuoteStatusReport (35=AI) --
 * The FIX perimeter gained a decoder for a maker's whole ladder on one
 * symbol, decoding to the SAME QuoteLadder command a non-FIX caller builds
 * directly (see lrvx-venue/messages.h, lrvx-venue/engine/quote_mmp.inl,
 * docs/venue/fix-quoting.md).
 *
 * Three kinds of test:
 *  - codec: decode()/encode() in isolation, no engine and no socket -- every
 *    refusal FixCodec::decode makes for MassQuote/QuoteCancel, and the
 *    QuoteNotPermitted -> QuoteStatusReport encode case.
 *  - differential (the literal claim in the task): a MassQuote decoded to a
 *    QuoteLadder and the SAME QuoteLadder built directly must produce the
 *    identical engine event stream, event for event -- the same technique
 *    test_venue_quote_ladder.cpp uses for the ladder-vs-Quotes claim. The
 *    mutation this exists to catch is a decode loop that drops a level.
 *  - session: MassQuote/QuoteCancel/QuoteStatusReport and the quotes-only
 *    admission profile over a real TCP socket, the FixConnection/GatewaySession/
 *    TcpGateway pipeline end to end.
 *
 * And the ids a ladder rests under: they follow from the account and the
 * symbol, so anybody can work them out, and no other account may use them.
 */
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx-venue/session.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/tcp_gateway.h"
#include "lrvx/util/transport.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr SymbolId SYM = 1;
constexpr uint64_t ACCT = 7;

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

std::string field(int tag, const std::string& v)
{
  return std::to_string(tag) + "=" + v + std::string(1, FixCodec::SOH);
}

// A raw MassQuote (35=i) BODY (no header/checksum -- FixCodec::decode is
// lenient about an absent CheckSum for exactly this kind of test): `levels`
// two-sided entries stepping away from a 100.00 mid one tick per level, bid
// descending / ask ascending (the order the decoder requires), sizes that
// differ per level so a level read from the wrong slot is visible.
std::string massQuoteMsg(uint64_t account, uint64_t quoteId, SymbolId symbol, int levels,
                         bool invertBid = false, bool invertAsk = false,
                         bool secondSymbolMismatch = false)
{
  std::string b = field(35, "i");
  b += field(1, std::to_string(account));
  b += field(117, std::to_string(quoteId));
  for (int i = 0; i < levels; ++i)
  {
    b += field(299, std::to_string(1000 + i));
    const SymbolId s = (secondSymbolMismatch && i == 1) ? symbol + 1 : symbol;
    b += field(55, std::to_string(s));
    double bidV = invertBid ? (99.99 - 0.01 * (levels - 1 - i)) : (99.99 - 0.01 * i);
    double askV = invertAsk ? (100.01 + 0.01 * (levels - 1 - i)) : (100.01 + 0.01 * i);
    char bid[32];
    char ask[32];
    std::snprintf(bid, sizeof bid, "%.2f", bidV);
    std::snprintf(ask, sizeof ask, "%.2f", askV);
    b += field(132, bid);
    b += field(133, ask);
    b += field(134, std::to_string(1 + i));
    b += field(135, std::to_string(2 + i));
  }
  return b;
}

std::string quoteCancelMsg(uint64_t account, SymbolId symbol)
{
  std::string b = field(35, "Z");
  b += field(1, std::to_string(account));
  b += field(55, std::to_string(symbol));
  b += field(298, "4");  // QuoteCancelType: all
  return b;
}

// The QuoteLadder a MassQuote(ACCT, quoteId, SYM, levels) decodes to, built
// directly -- the reference side of the differential tests below.
QuoteLadder expectedLadder(uint64_t account, uint64_t quoteId, SymbolId symbol, uint8_t levels)
{
  QuoteLadder l;
  l.accountId = account;
  l.clientOrderId = quoteId;
  l.symbol = symbol;
  l.levels = levels;
  l.bidIdBase = FixCodec::quoteLadderIdBase(account, symbol);
  l.askIdBase = l.bidIdBase + kQuoteLadderLevels;
  for (uint8_t i = 0; i < levels; ++i)
  {
    l.level[i].bidPrice = px(99.99 - 0.01 * i);
    l.level[i].bidQty = qty(1.0 + i);
    l.level[i].askPrice = px(100.01 + 0.01 * i);
    l.level[i].askQty = qty(2.0 + i);
  }
  return l;
}

// ---- codec: decode() ----

TEST(FixMassQuote, DecodesToTheDirectlyBuiltQuoteLadder)
{
  const auto cmd = FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 555, SYM, 5));
  ASSERT_TRUE(cmd.has_value());
  const auto* l = std::get_if<QuoteLadder>(&*cmd);
  ASSERT_NE(l, nullptr);

  const QuoteLadder want = expectedLadder(ACCT, 555, SYM, 5);
  EXPECT_EQ(l->accountId, want.accountId);
  EXPECT_EQ(l->clientOrderId, want.clientOrderId);
  EXPECT_EQ(l->symbol, want.symbol);
  EXPECT_EQ(l->levels, want.levels);
  EXPECT_EQ(l->bidIdBase, want.bidIdBase);
  EXPECT_EQ(l->askIdBase, want.askIdBase);
  for (uint8_t i = 0; i < 5; ++i)
  {
    EXPECT_EQ(l->level[i].bidPrice.raw(), want.level[i].bidPrice.raw()) << "level " << (int)i;
    EXPECT_EQ(l->level[i].askPrice.raw(), want.level[i].askPrice.raw()) << "level " << (int)i;
    EXPECT_EQ(l->level[i].bidQty.raw(), want.level[i].bidQty.raw()) << "level " << (int)i;
    EXPECT_EQ(l->level[i].askQty.raw(), want.level[i].askQty.raw()) << "level " << (int)i;
  }
}

TEST(FixMassQuote, MissingAccountRejected)
{
  std::string b = field(35, "i");
  b += field(117, "1");
  b += field(299, "1000");
  b += field(55, std::to_string(SYM));
  b += field(132, "99.99");
  b += field(133, "100.01");
  b += field(134, "1");
  b += field(135, "1");
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, b).has_value());
}

TEST(FixMassQuote, MissingQuoteIdRejected)
{
  std::string b = field(35, "i");
  b += field(1, std::to_string(ACCT));
  b += field(299, "1000");
  b += field(55, std::to_string(SYM));
  b += field(132, "99.99");
  b += field(133, "100.01");
  b += field(134, "1");
  b += field(135, "1");
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, b).has_value());
}

TEST(FixMassQuote, MoreThanKQuoteLadderLevelsRejected)
{
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 1, SYM, kQuoteLadderLevels + 1)).has_value());
}

TEST(FixMassQuote, ExactlyKQuoteLadderLevelsAccepted)
{
  EXPECT_TRUE(FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 1, SYM, kQuoteLadderLevels)).has_value());
}

TEST(FixMassQuote, BidNotDescendingRejected)
{
  EXPECT_FALSE(
      FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 1, SYM, 3, /*invertBid*/ true)).has_value());
}

TEST(FixMassQuote, AskNotAscendingRejected)
{
  EXPECT_FALSE(
      FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 1, SYM, 3, false, /*invertAsk*/ true)).has_value());
}

TEST(FixMassQuote, MixedSymbolRejected)
{
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 1, SYM, 3, false, false,
                                                             /*secondSymbolMismatch*/ true))
                   .has_value());
}

TEST(FixMassQuote, MalformedPriceRejected)
{
  std::string b = field(35, "i");
  b += field(1, std::to_string(ACCT));
  b += field(117, "1");
  b += field(299, "1000");
  b += field(55, std::to_string(SYM));
  b += field(132, "not-a-price");
  b += field(133, "100.01");
  b += field(134, "1");
  b += field(135, "1");
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, b).has_value());
}

TEST(FixMassQuote, ZeroEntriesRejected)
{
  std::string b = field(35, "i");
  b += field(1, std::to_string(ACCT));
  b += field(117, "1");
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, b).has_value());
}

// ---- codec: QuoteCancel ----

TEST(FixQuoteCancel, DecodesToZeroLevelLadderOnTheSameIdBlock)
{
  const auto massQuote = FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 42, SYM, 5));
  ASSERT_TRUE(massQuote.has_value());
  const auto* placed = std::get_if<QuoteLadder>(&*massQuote);
  ASSERT_NE(placed, nullptr);

  const auto cancel = FixCodec::decode(SymbolScales{}, quoteCancelMsg(ACCT, SYM));
  ASSERT_TRUE(cancel.has_value());
  const auto* c = std::get_if<QuoteLadder>(&*cancel);
  ASSERT_NE(c, nullptr);
  EXPECT_EQ(c->levels, 0);
  EXPECT_EQ(c->accountId, ACCT);
  EXPECT_EQ(c->symbol, SYM);
  EXPECT_EQ(c->bidIdBase, placed->bidIdBase);
  EXPECT_EQ(c->askIdBase, placed->askIdBase);
}

TEST(FixQuoteCancel, MissingSymbolRejected)
{
  std::string b = field(35, "Z");
  b += field(1, std::to_string(ACCT));
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, b).has_value());
}

TEST(FixQuoteCancel, MissingAccountRejected)
{
  std::string b = field(35, "Z");
  b += field(55, std::to_string(SYM));
  EXPECT_FALSE(FixCodec::decode(SymbolScales{}, b).has_value());
}

// ---- codec: encode() ----

TEST(FixQuoteStatusEncode, QuoteNotPermittedEncodesAsQuoteStatusReport)
{
  const OutboundEvent ev =
      OrderRejected{1000, SYM, RejectReason::QuoteNotPermitted, ACCT, 99, {}};
  const std::string msg = FixCodec::encode(SymbolScales{}, ev);
  ASSERT_FALSE(msg.empty());
  auto f = FixCodec::parseFields(msg);
  EXPECT_EQ(f[35], "AI");
  EXPECT_EQ(f[297], "5");
  EXPECT_EQ(f[117], "99");
  EXPECT_EQ(f[55], std::to_string(SYM));
  EXPECT_EQ(f.count(58), 1U);
}

TEST(FixQuoteStatusEncode, OtherOrderRejectedStaysAnExecutionReport)
{
  const OutboundEvent ev =
      OrderRejected{1000, SYM, RejectReason::RestingNotPermitted, ACCT, 99, {}};
  const std::string msg = FixCodec::encode(SymbolScales{}, ev);
  ASSERT_FALSE(msg.empty());
  auto f = FixCodec::parseFields(msg);
  EXPECT_EQ(f[35], "8");
  EXPECT_EQ(f[39], "8");
}

// ---- differential: MassQuote-decoded ladder vs. the same ladder built
// directly. Mirrors test_venue_quote_ladder.cpp's Venue/expectSameStream. ----

struct Venue
{
  std::vector<OutboundEvent> events;
  uint64_t stream{1469598103934665603ULL};
  MatchingEngine<MatchingBook> eng;
  int64_t ts{1};

  Venue()
      : eng(cfg(), [this](const OutboundEvent& e)
            {
              events.push_back(e);
              stream = hashEvent(stream, e); })
  {
  }
  Venue(const Venue&) = delete;
  Venue& operator=(const Venue&) = delete;

  void push(const InboundCommand& c) { eng.submit(c, ts); }
};

void expectSameStream(const Venue& a, const Venue& b)
{
  ASSERT_EQ(a.events.size(), b.events.size()) << "different number of events";
  for (size_t i = 0; i < a.events.size(); ++i)
  {
    uint64_t ha = 1469598103934665603ULL;
    uint64_t hb = ha;
    EXPECT_EQ(hashEvent(ha, a.events[i]), hashEvent(hb, b.events[i])) << "event " << i << " differs";
  }
  EXPECT_EQ(a.stream, b.stream);
  EXPECT_EQ(a.eng.stateHash(), b.eng.stateHash());
  EXPECT_EQ(a.eng.restingOrderCount(), b.eng.restingOrderCount());
}

TEST(FixMassQuote, EventStreamMatchesTheDirectlyBuiltQuoteLadder)
{
  const auto cmd = FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 555, SYM, 5));
  ASSERT_TRUE(cmd.has_value());

  Venue viaFix;
  viaFix.push(*cmd);

  Venue viaDirect;
  viaDirect.push(InboundCommand{expectedLadder(ACCT, 555, SYM, 5)});

  EXPECT_EQ(viaFix.eng.restingOrderCount(), 10U);
  expectSameStream(viaFix, viaDirect);
}

TEST(FixQuoteCancel, EventStreamMatchesTheDirectlyBuiltZeroLevelQuoteLadder)
{
  Venue viaFix;
  viaFix.push(*FixCodec::decode(SymbolScales{}, massQuoteMsg(ACCT, 555, SYM, 5)));
  const auto cancel = FixCodec::decode(SymbolScales{}, quoteCancelMsg(ACCT, SYM));
  ASSERT_TRUE(cancel.has_value());
  viaFix.push(*cancel);

  Venue viaDirect;
  viaDirect.push(InboundCommand{expectedLadder(ACCT, 555, SYM, 5)});
  QuoteLadder takeDown = expectedLadder(ACCT, 555, SYM, 5);
  takeDown.levels = 0;
  takeDown.clientOrderId = 0;  // a real QuoteCancel names no clOrdId of its own
  viaDirect.push(InboundCommand{takeDown});

  EXPECT_EQ(viaFix.eng.restingOrderCount(), 0U);
  expectSameStream(viaFix, viaDirect);
}

// ---- session: over a real TCP socket ----

using Fields = std::unordered_map<int, std::string>;

struct FixVenue
{
  GatewayCounters counters;
  SessionRegistry registry;
  std::mutex m;
  MatchingEngine<MatchingBook> eng;
  FixSessionHost fixHost{SymbolScales{}};

  explicit FixVenue()
      : registry(DeliveryConfig{}, &counters),
        eng(cfg(), [this](const OutboundEvent& e)
            { registry.route(e); }),
        fixHost(SymbolScales{}, fixCfg())
  {
  }

  static FixSessionConfig fixCfg()
  {
    FixSessionConfig c;
    c.senderCompId = "VENUE";
    c.targetCompId = "CLIENT";
    return c;
  }

  static SessionRegistry::Encoder encoder(const FixSessionConfig& fc)
  {
    return [fc](const OutboundEvent& e, uint64_t seq, int64_t tsNs, std::vector<uint8_t>& out)
    {
      const std::string msg =
          FixCodec::encode(SymbolScales{}, e, seq, fc.senderCompId, fc.targetCompId, FixSession::sendingTime(tsNs));
      if (msg.empty())
      {
        return false;
      }
      out.assign(msg.begin(), msg.end());
      return true;
    };
  }

  std::unique_ptr<TcpGateway> gateway(uint64_t account)
  {
    auto gw = std::make_unique<TcpGateway>(
        [](const uint8_t* p, size_t n)
        { return FixCodec::decode(SymbolScales{}, std::string(reinterpret_cast<const char*>(p), n)); },
        account);
    gw->setDelivery(&registry, encoder(fixHost.config()));
    gw->setFixSession(&fixHost);
    gw->setCounters(&counters);
    return gw;
  }

  TcpGateway::Handler handler()
  {
    return [this](const InboundCommand& c, const TcpGateway::Responder&, int64_t)
    { submit(c); };
  }

  void submit(const InboundCommand& c)
  {
    std::lock_guard<std::mutex> lk(m);
    eng.submit(c);
  }

  void setQuotesOnly(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m);
    AdmissionProfile p;
    p.deny = AdmissionDeny::DenyNewOrder | AdmissionDeny::DenyCancel;
    eng.setAdmissionProfile(account, p);
  }

  size_t openOrders(uint64_t account)
  {
    std::lock_guard<std::mutex> lk(m);
    return eng.snapshotAccount(account).openOrders.size();
  }
};

// wallClockNs() comes from lrvx-venue/session_registry.h -- the same clock
// the gateway/registry stamp SendingTime with.

// Scripted FIX counterparty, the same shape as test_venue_fix_session.cpp's
// FixClient (kept local: each test file in this suite owns its own copy).
struct FixClient
{
  int fd{-1};
  uint64_t seq{1};

  bool connectTo(int port, int rcvTimeoutSec = 4)
  {
    fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0)
    {
      return false;
    }
    timeval tv{rcvTimeoutSec, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return true;
  }

  void send(const std::string& m) { net::writeFrame(fd, reinterpret_cast<const uint8_t*>(m.data()), m.size()); }

  void admin(const std::string& type, const std::vector<std::pair<int, std::string>>& fields = {})
  {
    send(FixCodec::encodeAdmin(type, seq++, "CLIENT", "VENUE", FixSession::sendingTime(wallClockNs()),
                               fields));
  }

  // Send a MassQuote/QuoteCancel BODY (see massQuoteMsg/quoteCancelMsg above)
  // wrapped with the full session header this transport requires (34/49/56/
  // 52). Deliberately NOT built via FixCodec::parseFields: that collapses
  // repeats into a map (last occurrence wins), which is exactly wrong for a
  // MassQuote's repeating QuoteEntry groups -- the body's own field bytes
  // (order and repeats both) are kept verbatim, only the leading "35=..."
  // field is replaced with a properly header-sequenced one.
  void appMessage(const std::string& body)
  {
    const size_t firstSoh = body.find(FixCodec::SOH);
    const std::string type = body.substr(3, firstSoh - 3);  // after "35="
    const std::string rest = body.substr(firstSoh + 1);
    std::string b;
    auto add = [&](int t, const std::string& v)
    { b += std::to_string(t) + "=" + v + std::string(1, FixCodec::SOH); };
    add(35, type);
    add(34, std::to_string(seq++));
    add(49, "CLIENT");
    add(56, "VENUE");
    add(52, FixSession::sendingTime(wallClockNs()));
    b += rest;
    send(FixCodec::frame(b));
  }

  void order(uint64_t id, const char* side, const char* price, const char* quantity)
  {
    std::string b;
    auto add = [&](int t, const std::string& v)
    { b += std::to_string(t) + "=" + v + std::string(1, FixCodec::SOH); };
    add(35, "D");
    add(34, std::to_string(seq++));
    add(49, "CLIENT");
    add(56, "VENUE");
    add(52, FixSession::sendingTime(wallClockNs()));
    add(11, std::to_string(id));
    add(55, std::to_string(SYM));
    add(54, side);
    add(38, quantity);
    add(44, price);
    add(40, "2");
    send(FixCodec::frame(b));
  }

  void cancel(uint64_t id)
  {
    std::string b;
    auto add = [&](int t, const std::string& v)
    { b += std::to_string(t) + "=" + v + std::string(1, FixCodec::SOH); };
    add(35, "F");
    add(34, std::to_string(seq++));
    add(49, "CLIENT");
    add(56, "VENUE");
    add(52, FixSession::sendingTime(wallClockNs()));
    add(41, std::to_string(id));
    add(55, std::to_string(SYM));
    send(FixCodec::frame(b));
  }

  bool read(Fields& f)
  {
    std::vector<uint8_t> frame;
    if (!net::readFrame(fd, frame))
    {
      return false;
    }
    f = FixCodec::parseFields(std::string(frame.begin(), frame.end()));
    return true;
  }

  bool readType(const std::string& type, Fields& f)
  {
    while (read(f))
    {
      if (f.count(35) != 0 && f[35] == type)
      {
        return true;
      }
    }
    return false;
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
};

uint64_t u64f(Fields& f, int tag)
{
  return f.count(tag) != 0 ? std::strtoull(f[tag].c_str(), nullptr, 10) : 0;
}

TEST(FixMassQuoteSession, MassQuoteIsAckedThenPlacesTheLadder)
{
  FixVenue v;
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  c.admin("A", {{108, "30"}, {141, "Y"}});
  Fields f;
  ASSERT_TRUE(c.readType("A", f));

  c.appMessage(massQuoteMsg(ACCT, 777, SYM, 5));
  ASSERT_TRUE(c.readType("AI", f));
  EXPECT_EQ(f[297], "0");
  EXPECT_EQ(f[117], "777");
  EXPECT_EQ(f[55], std::to_string(SYM));

  // Ten legs (5 bid, 5 ask), each its own accept -- the same event stream a
  // direct QuoteLadder submission produces.
  int accepts = 0;
  for (int i = 0; i < 10; ++i)
  {
    ASSERT_TRUE(c.readType("8", f));
    if (f[150] == "0")
    {
      ++accepts;
    }
  }
  EXPECT_EQ(accepts, 10);
  EXPECT_EQ(v.openOrders(ACCT), 10U);

  c.close();
  gw->stop();
}

TEST(FixMassQuoteSession, QuoteCancelAckedThenTakesTheLadderDown)
{
  FixVenue v;
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  c.admin("A", {{108, "30"}, {141, "Y"}});
  Fields f;
  ASSERT_TRUE(c.readType("A", f));

  c.appMessage(massQuoteMsg(ACCT, 1, SYM, 5));
  ASSERT_TRUE(c.readType("AI", f));
  for (int i = 0; i < 10; ++i)
  {
    ASSERT_TRUE(c.readType("8", f));
  }
  ASSERT_EQ(v.openOrders(ACCT), 10U);

  c.appMessage(quoteCancelMsg(ACCT, SYM));
  ASSERT_TRUE(c.readType("AI", f));
  EXPECT_EQ(f[297], "0");

  int cancels = 0;
  for (int i = 0; i < 10; ++i)
  {
    ASSERT_TRUE(c.readType("8", f));
    if (f[150] == "4")
    {
      ++cancels;
    }
  }
  EXPECT_EQ(cancels, 10);
  EXPECT_EQ(v.openOrders(ACCT), 0U);

  c.close();
  gw->stop();
}

TEST(FixMassQuoteSession, TooManyLevelsRejectedWithReasonAndNeverReachesTheEngine)
{
  FixVenue v;
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  c.admin("A", {{108, "30"}, {141, "Y"}});
  Fields f;
  ASSERT_TRUE(c.readType("A", f));

  c.appMessage(massQuoteMsg(ACCT, 2, SYM, kQuoteLadderLevels + 1));
  ASSERT_TRUE(c.readType("AI", f));
  EXPECT_EQ(f[297], "5");
  EXPECT_EQ(f.count(58), 1U);
  EXPECT_EQ(v.openOrders(ACCT), 0U);

  c.close();
  gw->stop();
}

TEST(FixMassQuoteSession, QuotesOnlyProfileRefusesNewOrderButAllowsMassQuote)
{
  FixVenue v;
  v.setQuotesOnly(ACCT);
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  c.admin("A", {{108, "30"}, {141, "Y"}});
  Fields f;
  ASSERT_TRUE(c.readType("A", f));

  c.order(1, "1", "100", "5");
  ASSERT_TRUE(c.readType("8", f));
  EXPECT_EQ(f[39], "8");  // Rejected
  EXPECT_EQ(f[58], "NewOrderNotPermitted");
  EXPECT_EQ(v.openOrders(ACCT), 0U);

  c.appMessage(massQuoteMsg(ACCT, 3, SYM, 2));
  ASSERT_TRUE(c.readType("AI", f));
  EXPECT_EQ(f[297], "0");
  for (int i = 0; i < 4; ++i)
  {
    ASSERT_TRUE(c.readType("8", f));
  }
  EXPECT_EQ(v.openOrders(ACCT), 4U);

  c.close();
  gw->stop();
}

TEST(FixMassQuoteSession, QuotesOnlyProfileRefusesCancel)
{
  FixVenue v;
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  c.admin("A", {{108, "30"}, {141, "Y"}});
  Fields f;
  ASSERT_TRUE(c.readType("A", f));

  // Rest a plain order first (the profile is applied AFTER, so this order
  // itself is unaffected), then deny NewOrder/Cancel and try to cancel it.
  c.order(1, "1", "90", "5");
  ASSERT_TRUE(c.readType("8", f));
  ASSERT_EQ(v.openOrders(ACCT), 1U);

  v.setQuotesOnly(ACCT);
  c.cancel(1);
  // A refused cancel answers OrderCancelReject (35=9), not an execution
  // report -- FIX 4.4 answers a refused 35=F with a different message
  // category (see FixCodec::encode's CancelRejected case).
  ASSERT_TRUE(c.readType("9", f));
  EXPECT_EQ(f[58], "CancelNotPermitted");
  EXPECT_EQ(v.openOrders(ACCT), 1U);

  c.close();
  gw->stop();
}

// The refusal the maker actually reads. FixCodec::decode names the tag it
// refused; QuoteStatusReport's Text (58) is the only place that name reaches
// the sender, and a session that answers "malformed" leaves a maker to guess
// which of its tags is wrong from a message it cannot see the venue parse.
// Each case below is refused by the codec for a different field, so the text
// has to change with it -- a constant string passes none of them.
TEST(FixMassQuoteSession, QuoteStatusReportTextCarriesTheCodecsReason)
{
  FixVenue v;
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  c.admin("A", {{108, "30"}, {141, "Y"}});
  Fields f;
  ASSERT_TRUE(c.readType("A", f));

  struct Case
  {
    const char* what;
    std::string body;
    const char* names;
  };

  // QuoteCancel with an Account FIX types as String and this venue carries
  // as an integer; the same with an Account above the range a quoting id
  // block is derived for (docs/venue/fix-quoting.md, "The range"); a
  // MassQuote whose entry names a Symbol that is not one; and a MassQuote
  // whose ladder does not step away from the mid.
  std::string badAccount = field(35, "Z") + field(1, "ACME") + field(55, std::to_string(SYM));
  std::string outOfRange =
      field(35, "Z") + field(1, "16777216") + field(55, std::to_string(SYM));
  std::string badSymbol = field(35, "i") + field(1, std::to_string(ACCT)) + field(117, "9001") +
                          field(299, "1000") + field(55, "BTC-USD") + field(132, "99.99") +
                          field(133, "100.01") + field(134, "1") + field(135, "2");
  std::string badBidPx = field(35, "i") + field(1, std::to_string(ACCT)) + field(117, "9002") +
                         field(299, "1000") + field(55, std::to_string(SYM)) +
                         field(132, "not-a-price") + field(133, "100.01") + field(134, "1") +
                         field(135, "2");

  const Case cases[] = {
      {"35=Z Account(1) is not an integer", badAccount, "Account(1)"},
      {"35=Z Account(1) above the quoting range", outOfRange, "Account(1)"},
      {"35=i Symbol(55) is not an integer", badSymbol, "Symbol(55)"},
      {"35=i BidPx(132) is not a price", badBidPx, "BidPx(132)"},
  };

  for (const Case& t : cases)
  {
    c.appMessage(t.body);
    ASSERT_TRUE(c.readType("AI", f)) << t.what;
    EXPECT_EQ(f[297], "5") << t.what;
    ASSERT_EQ(f.count(58), 1U) << t.what;
    EXPECT_NE(f[58].find(t.names), std::string::npos)
        << t.what << ": Text (58) was \"" << f[58] << "\", which does not name " << t.names;
    EXPECT_EQ(f[58].find("malformed"), std::string::npos)
        << t.what << ": Text (58) fell back to the generic refusal: \"" << f[58] << "\"";
  }

  EXPECT_EQ(v.openOrders(ACCT), 0U);

  c.close();
  gw->stop();
}

// ---- the ids of a ladder are its account's, whether it has quoted or not ----

constexpr uint64_t OTHER = 8;
constexpr OrderId kBlock = 2 * OrderId{kQuoteLadderLevels};

OrderId blockOf(uint64_t account, SymbolId symbol = SYM)
{
  return FixCodec::quoteLadderIdBase(account, symbol);
}

NewOrder orderOf(uint64_t account, OrderId id, OrderType type = OrderType::LIMIT)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = Side::BUY;
  o.type = type;
  o.quantity = qty(1);
  o.accountId = account;
  const bool stops = type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT ||
                     type == OrderType::TAKE_PROFIT_MARKET || type == OrderType::TAKE_PROFIT_LIMIT;
  if (stops)
  {
    o.triggerPrice = px(type == OrderType::STOP_MARKET || type == OrderType::STOP_LIMIT ? 120 : 80);
  }
  if (type == OrderType::LIMIT || type == OrderType::STOP_LIMIT ||
      type == OrderType::TAKE_PROFIT_LIMIT)
  {
    o.price = px(90);
  }
  if (type == OrderType::TRAILING_STOP)
  {
    o.trailingOffset = px(5);
  }
  return o;
}

Quote quoteOf(uint64_t account, OrderId bidId, OrderId askId)
{
  Quote q;
  q.bidId = bidId;
  q.askId = askId;
  q.symbol = SYM;
  q.bidPrice = px(90);
  q.bidQty = qty(1);
  q.askPrice = px(110);
  q.askQty = qty(1);
  q.accountId = account;
  return q;
}

QuoteLadder ladderOf(uint64_t account, OrderId bidIdBase, OrderId askIdBase)
{
  QuoteLadder l = expectedLadder(account, 0, SYM, kQuoteLadderLevels);
  l.bidIdBase = bidIdBase;
  l.askIdBase = askIdBase;
  return l;
}

struct Intrusion
{
  const char* what;
  InboundCommand command;
};

// Everything `account` can send that puts an order under an id of `block`.
std::vector<Intrusion> intrusionsInto(OrderId block, uint64_t account)
{
  constexpr OrderId kFree = 900;
  constexpr OrderId kHalf = kQuoteLadderLevels;
  return {
      {"limit", orderOf(account, block)},
      {"market", orderOf(account, block, OrderType::MARKET)},
      {"stop market", orderOf(account, block, OrderType::STOP_MARKET)},
      {"stop limit", orderOf(account, block, OrderType::STOP_LIMIT)},
      {"take profit market", orderOf(account, block, OrderType::TAKE_PROFIT_MARKET)},
      {"take profit limit", orderOf(account, block, OrderType::TAKE_PROFIT_LIMIT)},
      {"trailing stop", orderOf(account, block, OrderType::TRAILING_STOP)},
      {"quote, both ids", quoteOf(account, block, block + kHalf)},
      {"quote, the bid id", quoteOf(account, block, kFree)},
      {"quote, the ask id", quoteOf(account, kFree, block + kHalf)},
      {"ladder, both sides", ladderOf(account, block, block + kHalf)},
      {"ladder, the bids", ladderOf(account, block, kFree)},
      {"ladder, the asks", ladderOf(account, kFree, block + kHalf)},
      {"ladder, its first bid", ladderOf(account, block + kBlock - 1, kFree)},
      {"ladder, its last bid", ladderOf(account, block - (kHalf - 1), kFree)},
      {"ladder, its first ask", ladderOf(account, kFree, block + kBlock - 1)},
      {"ladder, its last ask", ladderOf(account, kFree, block - (kHalf - 1))},
  };
}

bool hasNothing(const Venue& v, uint64_t account)
{
  const auto s = v.eng.snapshotAccount(account);
  return s.openOrders.empty() && s.pendingStops.empty();
}

// What a refusal of `c` names: the id and the client's own name for it. For a
// quote or a ladder the id is the bid's, whichever side was at fault.
std::pair<OrderId, uint64_t> namesOf(const InboundCommand& c)
{
  if (const auto* q = std::get_if<Quote>(&c))
  {
    return {q->bidId, q->clientOrderId};
  }
  if (const auto* l = std::get_if<QuoteLadder>(&c))
  {
    return {l->bidIdBase, l->clientOrderId};
  }
  const auto& o = std::get<NewOrder>(c);
  return {o.id, o.clientOrderId};
}

// Refused, and for nothing but the id.
::testing::AssertionResult refusedForItsId(Venue& v, const InboundCommand& c, uint64_t account)
{
  v.events.clear();
  v.push(c);
  if (v.events.empty())
  {
    return ::testing::AssertionFailure() << "no answer";
  }
  for (const OutboundEvent& e : v.events)
  {
    const auto* r = std::get_if<OrderRejected>(&e);
    if (r == nullptr)
    {
      return ::testing::AssertionFailure() << "taken: an event of kind " << e.index();
    }
    if (r->reason != RejectReason::DuplicateOrderId)
    {
      return ::testing::AssertionFailure() << "refused with " << toString(r->reason);
    }
    if (r->account != account)
    {
      return ::testing::AssertionFailure() << "account " << r->account << " is told";
    }
    if (std::pair{r->id, r->clientOrderId} != namesOf(c))
    {
      return ::testing::AssertionFailure()
             << "the refusal names order " << r->id << ", clientOrderId " << r->clientOrderId;
    }
  }
  return ::testing::AssertionSuccess();
}

// Whether an order of `account` is taken under this id and rests.
::testing::AssertionResult restsUnder(Venue& v, OrderId id, uint64_t account)
{
  v.events.clear();
  v.push(InboundCommand{orderOf(account, id)});
  if (const auto* r = v.events.empty() ? nullptr : std::get_if<OrderRejected>(&v.events.front()))
  {
    return ::testing::AssertionFailure() << "refused with " << toString(r->reason);
  }
  if (v.eng.book().find(id) == nullptr)
  {
    return ::testing::AssertionFailure() << "not in the book";
  }
  return ::testing::AssertionSuccess();
}

// The whole ladder rests under the ids of its block, at the prices quoted.
void expectWholeLadder(const Venue& v, uint64_t account)
{
  const QuoteLadder want = expectedLadder(account, 0, SYM, kQuoteLadderLevels);
  EXPECT_EQ(v.eng.snapshotAccount(account).openOrders.size(), kBlock);
  for (uint8_t i = 0; i < kQuoteLadderLevels; ++i)
  {
    const auto bid = v.eng.book().find(want.bidIdBase + i);
    const auto ask = v.eng.book().find(want.askIdBase + i);
    ASSERT_TRUE(bid && ask) << "level " << int{i} << " is not there";
    EXPECT_EQ(bid->accountId, account);
    EXPECT_EQ(ask->accountId, account);
    EXPECT_EQ(bid->price, want.level[i].bidPrice);
    EXPECT_EQ(ask->price, want.level[i].askPrice);
  }
}

void quoteWholeLadder(Venue& v, uint64_t account)
{
  v.push(*FixCodec::decode(SymbolScales{}, massQuoteMsg(account, 0, SYM, kQuoteLadderLevels)));
}

void expectQuoteCancelTakesItDown(Venue& v, uint64_t account)
{
  v.events.clear();
  v.push(*FixCodec::decode(SymbolScales{}, quoteCancelMsg(account, SYM)));
  EXPECT_EQ(v.events.size(), kBlock);
  for (const OutboundEvent& e : v.events)
  {
    EXPECT_TRUE(std::holds_alternative<OrderCanceled>(e)) << "an event of kind " << e.index();
  }
  EXPECT_TRUE(hasNothing(v, account));
}

TEST(QuoteIdBlock, IsRefusedToAnotherAccountBeforeTheMakerQuotes)
{
  for (const Intrusion& i : intrusionsInto(blockOf(ACCT), OTHER))
  {
    SCOPED_TRACE(i.what);
    Venue v;
    EXPECT_TRUE(refusedForItsId(v, i.command, OTHER));
    EXPECT_TRUE(hasNothing(v, OTHER));
    quoteWholeLadder(v, ACCT);
    expectWholeLadder(v, ACCT);
    expectQuoteCancelTakesItDown(v, ACCT);
  }
}

TEST(QuoteIdBlock, IsRefusedToAnotherAccountWhileTheLadderStands)
{
  for (const Intrusion& i : intrusionsInto(blockOf(ACCT), OTHER))
  {
    SCOPED_TRACE(i.what);
    Venue v;
    quoteWholeLadder(v, ACCT);
    EXPECT_TRUE(refusedForItsId(v, i.command, OTHER));
    EXPECT_TRUE(hasNothing(v, OTHER));
    expectWholeLadder(v, ACCT);
    expectQuoteCancelTakesItDown(v, ACCT);
  }
}

TEST(QuoteIdBlock, IsSixteenIdsFromTheFirstToTheLast)
{
  // 0 is the account of a trusted line that names none.
  for (const uint64_t owner : {ACCT, uint64_t{0}})
  {
    SCOPED_TRACE("the block of account " + std::to_string(owner));
    Venue v;
    for (OrderId n = 0; n < kBlock; ++n)
    {
      EXPECT_TRUE(refusedForItsId(v, InboundCommand{orderOf(OTHER, blockOf(owner) + n)}, OTHER))
          << "id " << n << " of the block";
    }
    EXPECT_TRUE(restsUnder(v, blockOf(owner) - 1, OTHER));
    EXPECT_TRUE(restsUnder(v, blockOf(owner) + kBlock, OTHER));
  }
}

TEST(QuoteIdBlock, OfTheLastAccountIsTheLastOne)
{
  Venue v;
  const OrderId last = blockOf(FixCodec::kQuoteAccountLimit - 1);
  EXPECT_TRUE(refusedForItsId(v, InboundCommand{orderOf(OTHER, last)}, OTHER));
  EXPECT_TRUE(refusedForItsId(v, InboundCommand{orderOf(OTHER, last + kBlock - 1)}, OTHER));
  // Where the block of the next account would be if there were one.
  const OrderId beyond = last + (OrderId{1} << 32) * kBlock;
  EXPECT_TRUE(restsUnder(v, beyond, OTHER));
  EXPECT_TRUE(restsUnder(v, beyond + kBlock - 1, OTHER));
}

TEST(QuoteIdBlock, IsFoundOnAnInstrumentWithTheLargestNumber)
{
  constexpr SymbolId kLargest = 0xFFFFFFFFu;
  SymbolConfig c = cfg();
  c.id = kLargest;
  std::vector<OutboundEvent> events;
  MatchingEngine<MatchingBook> eng(c, [&](const OutboundEvent& e)
                                   { events.push_back(e); });
  NewOrder o = orderOf(OTHER, blockOf(ACCT, kLargest) + kBlock - 1);
  o.symbol = kLargest;
  eng.submit(InboundCommand{o}, 1);
  ASSERT_EQ(events.size(), 1u);
  const auto* r = std::get_if<OrderRejected>(&events.front());
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->reason, RejectReason::DuplicateOrderId);
  o.id += 1;  // of the next account, on the instrument numbered 0
  eng.submit(InboundCommand{o}, 2);
  EXPECT_NE(eng.book().find(o.id), nullptr);
}

TEST(QuoteIdBlock, IsOpenToItsOwnAccount)
{
  for (const Intrusion& i : intrusionsInto(blockOf(ACCT), ACCT))
  {
    SCOPED_TRACE(i.what);
    Venue v;
    v.push(i.command);
    for (const OutboundEvent& e : v.events)
    {
      EXPECT_FALSE(std::holds_alternative<OrderRejected>(e));
    }
  }
}

TEST(QuoteIdBlock, OfAnotherInstrumentIsNotRefused)
{
  for (const SymbolId symbol : {SymbolId{0}, SYM + 1, SymbolId{0xFFFFFFFF}})
  {
    for (const Intrusion& i : intrusionsInto(blockOf(ACCT, symbol), OTHER))
    {
      // A ladder longer than the block reaches into the one next to it.
      if (std::string_view(i.what).find("its ") != std::string_view::npos)
      {
        continue;
      }
      SCOPED_TRACE(std::string(i.what) + " on instrument " + std::to_string(symbol));
      Venue v;
      v.push(i.command);
      for (const OutboundEvent& e : v.events)
      {
        EXPECT_FALSE(std::holds_alternative<OrderRejected>(e));
      }
    }
  }
}

TEST(QuoteIdBlock, DoesNotReachIdsThatOnlyLookLarge)
{
  Venue v;
  const std::pair<const char*, OrderId> ids[] = {
      {"one", 1},
      {"sixteen", 16},
      {"the last before any block", blockOf(0, 0) - 1},
      {"milliseconds", 1'798'848'000'123},
      {"microseconds", 1'798'848'000'123'456},
      {"nanoseconds", 1'798'848'000'123'456'789},
      {"the largest", std::numeric_limits<OrderId>::max()},
  };
  for (const auto& [what, id] : ids)
  {
    EXPECT_TRUE(restsUnder(v, id, OTHER)) << what;
  }
}

TEST(QuoteIdBlock, ARefusedQuoteLeavesTheOnesItWouldReplace)
{
  const Intrusion replacements[] = {
      {"quote, the ask id", quoteOf(OTHER, 900, blockOf(ACCT))},
      {"quote, the bid id", quoteOf(OTHER, blockOf(ACCT), 901)},
      {"ladder, the asks", ladderOf(OTHER, 900, blockOf(ACCT))},
      {"ladder, its last bid", ladderOf(OTHER, blockOf(ACCT) - (kQuoteLadderLevels - 1), 901)},
  };
  for (const Intrusion& i : replacements)
  {
    SCOPED_TRACE(i.what);
    Venue v;
    Quote standing = quoteOf(OTHER, 900, 901);
    standing.bidPrice = px(91);
    standing.askPrice = px(109);
    v.push(InboundCommand{standing});
    ASSERT_EQ(v.eng.restingOrderCount(), 2u);

    EXPECT_TRUE(refusedForItsId(v, i.command, OTHER));
    EXPECT_EQ(v.eng.restingOrderCount(), 2u);
    const auto bid = v.eng.book().find(900);
    const auto ask = v.eng.book().find(901);
    ASSERT_TRUE(bid && ask);
    EXPECT_EQ(bid->price, px(91));
    EXPECT_EQ(ask->price, px(109));
  }
}

// The name given to what was refused can be given again.
TEST(QuoteIdBlock, ARefusalDoesNotUseUpTheClientsName)
{
  constexpr uint64_t kName = 4711;
  NewOrder badOrder = orderOf(OTHER, blockOf(ACCT));
  NewOrder badStop = orderOf(OTHER, blockOf(ACCT), OrderType::STOP_MARKET);
  Quote badQuote = quoteOf(OTHER, blockOf(ACCT), 901);
  QuoteLadder badLadder = ladderOf(OTHER, blockOf(ACCT), 901);
  badOrder.clientOrderId = kName;
  badStop.clientOrderId = kName;
  badQuote.clientOrderId = kName;
  badLadder.clientOrderId = kName;
  for (const Intrusion& i : std::vector<Intrusion>{
           {"limit", badOrder}, {"stop", badStop}, {"quote", badQuote}, {"ladder", badLadder}})
  {
    SCOPED_TRACE(i.what);
    Venue v;
    EXPECT_TRUE(refusedForItsId(v, i.command, OTHER));
    NewOrder good = orderOf(OTHER, 900);
    good.clientOrderId = kName;
    v.push(InboundCommand{good});
    EXPECT_NE(v.eng.book().find(900), nullptr);
  }
}

// A file written before is read as it is.
TEST(QuoteIdBlock, ASnapshotIsRestoredWhateverIdsItHolds)
{
  Venue v;
  RestoreOrder o;
  o.id = blockOf(ACCT);
  o.accountId = OTHER;
  o.price = px(90);
  o.leaves = qty(1);
  o.side = Side::BUY;
  v.eng.applySnapshotRecord(InboundCommand{o}, 1);
  EXPECT_NE(v.eng.book().find(blockOf(ACCT)), nullptr);
}

std::string fixOrderMsg(uint64_t account, OrderId id, bool stop)
{
  std::string b = field(35, "D") + field(1, std::to_string(account)) +
                  field(11, std::to_string(id)) + field(55, std::to_string(SYM)) + field(54, "1") +
                  field(38, "1");
  return stop ? b + field(40, "3") + field(99, "120") : b + field(40, "2") + field(44, "90");
}

std::string jsonOrderMsg(uint64_t account, OrderId id, bool stop)
{
  return R"({"action":"new","id":)" + std::to_string(id) + R"(,"symbol":1,"side":"buy","qty":1,)" +
         (stop ? R"("ordType":"stop","trigger":120)" : R"("ordType":"limit","price":90)") +
         R"(,"account":)" + std::to_string(account) + "}";
}

std::optional<InboundCommand> throughSbe(const InboundCommand& c)
{
  std::vector<uint8_t> frame;
  SbeOrderEntryCodec::encode(c, frame);
  return SbeOrderEntryCodec::decode(frame.data(), frame.size());
}

TEST(QuoteIdBlock, IsRefusedThroughEveryDecoder)
{
  const OrderId id = blockOf(ACCT) + 3;
  const std::pair<const char*, std::optional<InboundCommand>> received[] = {
      {"FIX limit", FixCodec::decode(SymbolScales{}, fixOrderMsg(OTHER, id, false))},
      {"FIX stop", FixCodec::decode(SymbolScales{}, fixOrderMsg(OTHER, id, true))},
      {"JSON limit", RestJson::decode(SymbolScales{}, jsonOrderMsg(OTHER, id, false))},
      {"JSON stop", RestJson::decode(SymbolScales{}, jsonOrderMsg(OTHER, id, true))},
      {"SBE limit", throughSbe(InboundCommand{orderOf(OTHER, id)})},
      {"SBE stop", throughSbe(InboundCommand{orderOf(OTHER, id, OrderType::STOP_MARKET)})},
      {"SBE ladder", throughSbe(InboundCommand{ladderOf(OTHER, 900, id)})},
  };
  for (const auto& [what, command] : received)
  {
    SCOPED_TRACE(what);
    ASSERT_TRUE(command.has_value()) << "not decoded";
    Venue v;
    EXPECT_TRUE(refusedForItsId(v, *command, OTHER));
    quoteWholeLadder(v, ACCT);
    expectWholeLadder(v, ACCT);
  }
}

// Two connections: one takes the ids of the other's ladder first.
TEST(QuoteIdBlock, AnotherSessionCannotTakeTheMakersLevels)
{
  FixVenue v;
  auto makerGateway = v.gateway(ACCT);
  auto otherGateway = v.gateway(OTHER);
  const int makerPort = makerGateway->start(0, v.handler());
  const int otherPort = otherGateway->start(0, v.handler());
  ASSERT_GT(makerPort, 0);
  ASSERT_GT(otherPort, 0);
  FixClient maker;
  FixClient other;
  ASSERT_TRUE(maker.connectTo(makerPort));
  ASSERT_TRUE(other.connectTo(otherPort));
  Fields f;
  maker.admin("A", {{108, "30"}, {141, "Y"}});
  ASSERT_TRUE(maker.readType("A", f));
  other.admin("A", {{108, "30"}, {141, "Y"}});
  ASSERT_TRUE(other.readType("A", f));

  for (const OrderId id : {blockOf(ACCT), blockOf(ACCT) + kBlock - 1})
  {
    other.order(id, "1", "90", "1");
    ASSERT_TRUE(other.readType("8", f));
    EXPECT_EQ(f[39], "8") << "taken under an id of the maker";
    EXPECT_EQ(f[58], "DuplicateOrderId");
  }
  EXPECT_EQ(v.openOrders(OTHER), 0u);

  maker.appMessage(massQuoteMsg(ACCT, 1, SYM, kQuoteLadderLevels));
  ASSERT_TRUE(maker.readType("AI", f));
  EXPECT_EQ(f[297], "0");
  for (OrderId n = 0; n < kBlock; ++n)
  {
    ASSERT_TRUE(maker.readType("8", f));
    EXPECT_EQ(f[150], "0") << f[58];
  }
  EXPECT_EQ(v.openOrders(ACCT), kBlock);

  other.order(blockOf(ACCT), "1", "90", "1");
  ASSERT_TRUE(other.readType("8", f));
  EXPECT_EQ(f[39], "8");
  EXPECT_EQ(v.openOrders(ACCT), kBlock);

  maker.appMessage(quoteCancelMsg(ACCT, SYM));
  ASSERT_TRUE(maker.readType("AI", f));
  EXPECT_EQ(f[297], "0");
  for (OrderId n = 0; n < kBlock; ++n)
  {
    ASSERT_TRUE(maker.readType("8", f));
    EXPECT_EQ(f[150], "4");
  }
  EXPECT_EQ(v.openOrders(ACCT), 0u);

  maker.close();
  other.close();
  makerGateway->stop();
  otherGateway->stop();
}

// ---- a ladder that names no account is the session's ----

std::optional<InboundCommand> admitted(GatewaySession& session, const std::vector<uint8_t>& frame)
{
  SessionReject reason{};
  auto command = session.handle(frame.data(), frame.size(), 1, reason);
  EXPECT_EQ(reason, SessionReject::None);
  return command;
}

std::optional<InboundCommand> admitted(GatewaySession& session, const std::string& message)
{
  return admitted(session, std::vector<uint8_t>(message.begin(), message.end()));
}

GatewaySession fixSessionOf(uint64_t account)
{
  GatewaySession s(
      account,
      [](const uint8_t* p, size_t n)
      { return FixCodec::decode(SymbolScales{}, std::string(reinterpret_cast<const char*>(p), n)); },
      RateLimitPolicy{});
  s.authenticate(true);
  return s;
}

TEST(UnnamedLadder, RestsInTheBlockOfTheSessionsAccount)
{
  for (const uint64_t account : {ACCT, FixCodec::kQuoteAccountLimit - 1})
  {
    // Account (1) of the MassQuote and of the QuoteCancel.
    for (const auto& [quoted, canceled] : {std::pair<uint64_t, uint64_t>{0, 0},
                                           std::pair<uint64_t, uint64_t>{0, account},
                                           std::pair<uint64_t, uint64_t>{account, 0}})
    {
      SCOPED_TRACE("account " + std::to_string(account) + ", quoted as " + std::to_string(quoted) +
                   ", canceled as " + std::to_string(canceled));
      GatewaySession session = fixSessionOf(account);
      const auto quote = admitted(session, massQuoteMsg(quoted, 1, SYM, kQuoteLadderLevels));
      const auto cancel = admitted(session, quoteCancelMsg(canceled, SYM));
      ASSERT_TRUE(quote && cancel);
      for (const InboundCommand& c : {*quote, *cancel})
      {
        const auto& l = std::get<QuoteLadder>(c);
        EXPECT_EQ(l.accountId, account);
        EXPECT_EQ(l.bidIdBase, blockOf(account));
        EXPECT_EQ(l.askIdBase, blockOf(account) + kQuoteLadderLevels);
      }

      Venue v;
      v.push(*quote);
      ASSERT_NO_FATAL_FAILURE(expectWholeLadder(v, account));
      v.push(*cancel);
      EXPECT_TRUE(hasNothing(v, account));
    }
  }
}

// An SBE client chooses the ids itself: small ones, or the time in nanoseconds.
TEST(UnnamedLadder, KeepsIdsTheClientChose)
{
  for (const OrderId bid : {OrderId{900}, OrderId{1'798'848'000'000'000'000}})
  {
    const OrderId ask = bid + 50;
    SCOPED_TRACE("bids from " + std::to_string(bid));
    GatewaySession session(
        ACCT, [](const uint8_t* p, size_t n)
        { return SbeOrderEntryCodec::decode(p, n); },
        RateLimitPolicy{});
    session.authenticate(true);
    std::vector<uint8_t> frame;
    SbeOrderEntryCodec::encode(InboundCommand{ladderOf(0, bid, ask)}, frame);
    const auto command = admitted(session, frame);
    ASSERT_TRUE(command.has_value());
    const auto& l = std::get<QuoteLadder>(*command);
    EXPECT_EQ(l.accountId, ACCT);
    EXPECT_EQ(l.bidIdBase, bid);
    EXPECT_EQ(l.askIdBase, ask);

    Venue v;
    v.push(*command);
    for (OrderId n = 0; n < kQuoteLadderLevels; ++n)
    {
      EXPECT_NE(v.eng.book().find(bid + n), nullptr);
      EXPECT_NE(v.eng.book().find(ask + n), nullptr);
    }
  }
}

TEST(UnnamedLadder, IsRefusedToAnAccountThatHasNoBlock)
{
  for (const uint64_t account : {FixCodec::kQuoteAccountLimit, FixCodec::kQuoteAccountLimit + ACCT})
  {
    SCOPED_TRACE("account " + std::to_string(account));
    GatewaySession session = fixSessionOf(account);
    const auto command = admitted(session, massQuoteMsg(0, 1, SYM, kQuoteLadderLevels));
    ASSERT_TRUE(command.has_value());
    Venue v;
    EXPECT_TRUE(refusedForItsId(v, *command, account));
    EXPECT_TRUE(hasNothing(v, account));
  }
}

TEST(UnnamedLadder, IsQuotedAndCanceledOverAConnection)
{
  FixVenue v;
  auto gw = v.gateway(ACCT);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);
  FixClient c;
  ASSERT_TRUE(c.connectTo(port));
  Fields f;
  c.admin("A", {{108, "30"}, {141, "Y"}});
  ASSERT_TRUE(c.readType("A", f));

  const auto expectReports = [&](const char* execType)
  {
    ASSERT_TRUE(c.readType("AI", f));
    EXPECT_EQ(f[297], "0");
    std::vector<OrderId> ids;
    for (OrderId n = 0; n < kBlock; ++n)
    {
      ASSERT_TRUE(c.readType("8", f));
      EXPECT_EQ(f[150], execType) << f[58];
      ids.push_back(u64f(f, 37));
    }
    std::sort(ids.begin(), ids.end());
    for (OrderId n = 0; n < kBlock; ++n)
    {
      EXPECT_EQ(ids[n], blockOf(ACCT) + n);
    }
  };
  c.appMessage(massQuoteMsg(0, 1, SYM, kQuoteLadderLevels));
  ASSERT_NO_FATAL_FAILURE(expectReports("0"));
  EXPECT_EQ(v.openOrders(ACCT), kBlock);
  c.appMessage(quoteCancelMsg(0, SYM));
  ASSERT_NO_FATAL_FAILURE(expectReports("4"));
  EXPECT_EQ(v.openOrders(ACCT), 0u);

  c.close();
  gw->stop();
}

// A bridge speaks for several customers, and a trusted line names the account
// itself: the ladder is the account's in both.
TEST(QuoteIdBlock, ALadderIsTakenOverABridgeAndOverATrustedLine)
{
  for (const bool bridge : {true, false})
  {
    SCOPED_TRACE(bridge ? "bridge" : "trusted line");
    FixVenue v;
    auto gw = v.gateway(bridge ? ACCT : 0);
    if (bridge)
    {
      gw->setAccounts({ACCT, OTHER});
    }
    const int port = gw->start(0, v.handler());
    ASSERT_GT(port, 0);
    FixClient c;
    ASSERT_TRUE(c.connectTo(port));
    Fields f;
    c.admin("A", {{108, "30"}, {141, "Y"}});
    ASSERT_TRUE(c.readType("A", f));
    c.appMessage(massQuoteMsg(OTHER, 1, SYM, kQuoteLadderLevels));
    // The answer to the second says that the first has been through the engine.
    c.appMessage(massQuoteMsg(ACCT, 2, SYM, kQuoteLadderLevels));
    c.appMessage(massQuoteMsg(ACCT, 3, SYM, kQuoteLadderLevels + 1));
    while (c.readType("AI", f) && f[117] != "3")
    {
      EXPECT_EQ(f[297], "0");
    }
    EXPECT_EQ(f[117], "3");
    EXPECT_EQ(v.openOrders(OTHER), kBlock);
    EXPECT_EQ(v.openOrders(ACCT), kBlock);
    c.close();
    gw->stop();
  }
}

}  // namespace
