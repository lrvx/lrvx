/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/rest_json.h"
#include "lrvx-venue/sbe_order_entry_codec.h"

#include <gtest/gtest.h>

#include <simdjson.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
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

std::string fixJoin(std::initializer_list<std::pair<int, std::string>> fields)
{
  std::string s;
  for (const auto& [t, v] : fields)
  {
    s += std::to_string(t) + "=" + v + FixCodec::SOH;
  }
  return s;
}

void test_sbe_oe_roundtrip()
{
  std::printf("test_sbe_oe_roundtrip\n");
  NewOrder o;
  o.id = 42;
  o.symbol = SYM;
  o.side = Side::SELL;
  o.type = OrderType::STOP_LIMIT;
  o.price = px(101.25);
  o.quantity = qty(9);
  o.tif = TimeInForce::IOC;
  o.postOnly = true;
  o.stp = STPMode::CancelBoth;
  o.visibleQuantity = qty(2);
  o.triggerPrice = px(105.5);
  o.trailingOffset = px(0.5);
  o.accountId = 77;
  o.clientOrderId = 12345;
  o.reduceOnly = true;
  o.lastLook = true;
  o.peg = PegRef::Mid;
  o.expiryNs = SeqNanos::fromRaw(1'700'000'000'000);
  o.ocoGroup = 99;
  o.pegOffsetRaw = -250;

  std::vector<uint8_t> buf;
  SbeOrderEntryCodec::encode(InboundCommand{o}, buf);
  auto back = SbeOrderEntryCodec::decode(buf.data(), buf.size());
  CHECK(back.has_value());
  const auto* n = std::get_if<NewOrder>(&*back);
  CHECK(n != nullptr);
  CHECK(n->id == 42 && n->symbol == SYM && n->side == Side::SELL);
  CHECK(n->type == OrderType::STOP_LIMIT && n->tif == TimeInForce::IOC && n->postOnly);
  CHECK(n->stp == STPMode::CancelBoth);
  CHECK(n->price == px(101.25) && n->quantity == qty(9) && n->visibleQuantity == qty(2));
  CHECK(n->triggerPrice == px(105.5) && n->trailingOffset == px(0.5));
  CHECK(n->accountId == 77 && n->clientOrderId == 12345);
  // Derivatives / MM / advanced-order fields survive the wire round-trip.
  CHECK(n->reduceOnly && n->lastLook && n->peg == PegRef::Mid);
  CHECK(n->expiryNs.raw() == 1'700'000'000'000 && n->ocoGroup == 99 && n->pegOffsetRaw == -250);

  SbeOrderEntryCodec::encode(InboundCommand{CancelOrder{42, SYM, {}, 77}}, buf);
  auto bc = SbeOrderEntryCodec::decode(buf.data(), buf.size());
  CHECK(bc && std::get_if<CancelOrder>(&*bc) && std::get<CancelOrder>(*bc).id == 42);

  SbeOrderEntryCodec::encode(InboundCommand{ModifyOrder{42, SYM, {}, px(102), qty(4), 77}}, buf);
  auto bm = SbeOrderEntryCodec::decode(buf.data(), buf.size());
  CHECK(bm && std::get_if<ModifyOrder>(&*bm));
  CHECK(std::get<ModifyOrder>(*bm).newPrice == px(102) && std::get<ModifyOrder>(*bm).newQty == qty(4));
}

void test_fix_parse()
{
  std::printf("test_fix_parse\n");
  const std::string d = fixJoin({{35, "D"}, {11, "7"}, {55, "1"}, {54, "1"}, {40, "2"}, {38, "5"}, {44, "100"}, {59, "3"}, {1, "3"}});
  auto cd = FixCodec::decode(SymbolScales{}, d);
  CHECK(cd && std::get_if<NewOrder>(&*cd));
  const auto& n = std::get<NewOrder>(*cd);
  CHECK(n.id == 7 && n.symbol == 1 && n.side == Side::BUY);
  CHECK(n.type == OrderType::LIMIT && n.tif == TimeInForce::IOC);
  CHECK(n.quantity == qty(5) && n.price == px(100) && n.accountId == 3);

  const std::string fcancel = fixJoin({{35, "F"}, {41, "7"}, {55, "1"}, {1, "3"}});
  auto cc = FixCodec::decode(SymbolScales{}, fcancel);
  CHECK(cc && std::get_if<CancelOrder>(&*cc) && std::get<CancelOrder>(*cc).id == 7);

  const std::string g = fixJoin({{35, "G"}, {41, "7"}, {55, "1"}, {44, "101"}, {38, "3"}, {1, "3"}});
  auto cg = FixCodec::decode(SymbolScales{}, g);
  CHECK(cg && std::get_if<ModifyOrder>(&*cg));
  CHECK(std::get<ModifyOrder>(*cg).newPrice == px(101) && std::get<ModifyOrder>(*cg).newQty == qty(3));

  // CheckSum (tag 10) integrity: a correct checksum is accepted, a wrong one is
  // rejected. Checksum = sum of bytes through the SOH before "10=", mod 256.
  const std::string body = fixJoin({{35, "D"}, {11, "8"}, {55, "1"}, {54, "1"}, {38, "5"}, {44, "100"}});
  unsigned sum = 0;
  for (char ch : body)
  {
    sum += static_cast<unsigned char>(ch);
  }
  char cs[8];
  std::snprintf(cs, sizeof cs, "%03u", sum % 256);
  const std::string good = body + "10=" + cs + FixCodec::SOH;
  CHECK(FixCodec::decode(SymbolScales{}, good).has_value());  // valid checksum -> accepted
  const std::string bad = body + "10=999" + FixCodec::SOH;
  CHECK(!FixCodec::decode(SymbolScales{}, bad).has_value() || std::string("999") == cs);  // wrong checksum -> rejected

  // reduce-only via ExecInst=E (DoNotIncrease) must survive -- a derivatives
  // reduce-only order that lost the flag would open a position.
  const std::string ro = fixJoin({{35, "D"}, {11, "9"}, {55, "1"}, {54, "1"}, {38, "5"}, {44, "100"}, {18, "E"}});
  auto cro = FixCodec::decode(SymbolScales{}, ro);
  CHECK(cro && std::get_if<NewOrder>(&*cro) && std::get<NewOrder>(*cro).reduceOnly);
  // Without ExecInst=E, reduceOnly stays false.
  auto cno = FixCodec::decode(SymbolScales{}, fixJoin({{35, "D"}, {11, "9"}, {55, "1"}, {54, "1"}, {38, "5"}, {44, "100"}}));
  CHECK(cno && !std::get<NewOrder>(*cno).reduceOnly);

  // Strictness: no guessed defaults, decimals straight to fixed-point.
  CHECK(!FixCodec::decode(SymbolScales{}, fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {38, "5"}, {44, "100"}})));  // no Side
  CHECK(!FixCodec::decode(SymbolScales{},
                          fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {54, "9"}, {38, "5"}, {44, "100"}})));  // bad Side
  CHECK(!FixCodec::decode(SymbolScales{},
                          fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {54, "1"}, {40, "7"}, {38, "5"}, {44, "100"}})));  // bad OrdType
  CHECK(!FixCodec::decode(SymbolScales{},
                          fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {54, "1"}, {44, "100"}})));  // no OrderQty
  CHECK(!FixCodec::decode(SymbolScales{},
                          fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {54, "1"}, {38, "5"}, {44, "1e2"}})));  // exponent price
  CHECK(!FixCodec::decode(SymbolScales{}, fixJoin(
                                              {{35, "D"}, {11, "1"}, {55, "1"}, {54, "1"}, {38, "5"}, {44, "100.123456789"}})));  // too precise
  CHECK(!FixCodec::decode(SymbolScales{}, fixJoin({{35, "F"}, {55, "1"}})));                                                      // cancel without OrigClOrdID

  // Fixed-point survives exactly through decode and back out (no double).
  auto fxd = FixCodec::decode(SymbolScales{},
                              fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {54, "1"}, {40, "2"}, {38, "5"}, {44, "100.25"}}));
  CHECK(fxd && std::get<NewOrder>(*fxd).price == px(100.25));
  const std::string er = FixCodec::encode(SymbolScales{},
                                          OutboundEvent{OrderAccepted{1, SYM, Side::BUY, px(100.25), qty(5), true}});
  CHECK(er.find("44=100.25\x01") != std::string::npos);  // exact, not 100.250000
}

void test_sbe_oe_endtoend()
{
  std::printf("test_sbe_oe_endtoend\n");
  std::vector<uint8_t> reportTags;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   {
                                     std::vector<uint8_t> b;
                                     SbeOrderEntryCodec::encode(e, b);
                                     if (!b.empty()){ reportTags.push_back(static_cast<uint8_t>(SbeOrderEntryCodec::templateId(b.data(), b.size())));
} });

  auto submitWire = [&](const InboundCommand& c)
  {
    std::vector<uint8_t> b;
    SbeOrderEntryCodec::encode(c, b);
    auto decoded = SbeOrderEntryCodec::decode(b.data(), b.size());
    CHECK(decoded.has_value());
    eng.submit(*decoded);
  };

  NewOrder s;
  s.id = 1;
  s.symbol = SYM;
  s.side = Side::SELL;
  s.type = OrderType::LIMIT;
  s.price = px(100);
  s.quantity = qty(5);
  submitWire(InboundCommand{s});

  NewOrder b;
  b.id = 2;
  b.symbol = SYM;
  b.side = Side::BUY;
  b.type = OrderType::LIMIT;
  b.price = px(100);
  b.quantity = qty(3);
  b.accountId = 2;
  submitWire(InboundCommand{b});

  bool sawAccepted = false, sawTrade = false, sawExec = false;
  for (uint8_t t : reportTags)
  {
    sawAccepted |= (t == static_cast<uint8_t>(SbeOrderEntryCodec::OutTmpl::Accepted));
    sawTrade |= (t == static_cast<uint8_t>(SbeOrderEntryCodec::OutTmpl::Trade));
    sawExec |= (t == static_cast<uint8_t>(SbeOrderEntryCodec::OutTmpl::Executed));
  }
  CHECK(sawAccepted && sawTrade && sawExec);
}

void test_fix_execreport()
{
  std::printf("test_fix_execreport\n");
  OrderAccepted a{7, SYM, Side::BUY, px(100), qty(5), true};
  const std::string er = FixCodec::encode(SymbolScales{}, OutboundEvent{a});
  CHECK(er.rfind("8=FIX.4.4", 0) == 0);  // starts with BeginString
  CHECK(er.find("\x01"
                "35=8\x01") != std::string::npos);  // ExecutionReport
  CHECK(er.find("\x01"
                "39=0\x01") != std::string::npos);  // OrdStatus New
  CHECK(er.find("\x01"
                "10=") != std::string::npos);  // CheckSum present

  // A fill report carries the fill price (LastPx 31 + AvgPx 6) -- a client must
  // be able to see at what price it traded, not just how much.
  OrderExecuted x{};
  x.id = 7;
  x.symbol = SYM;
  x.lastQty = qty(3);
  x.leavesQty = qty(2);
  x.lastPx = px(100.5);
  const std::string fr = FixCodec::encode(SymbolScales{}, OutboundEvent{x});
  CHECK(fr.find("\x01"
                "150=F\x01") != std::string::npos);  // ExecType Trade
  CHECK(fr.find("\x01"
                "31=") != std::string::npos);  // LastPx present
  CHECK(fr.find("\x01"
                "6=") != std::string::npos);  // AvgPx present
}

// FIX 4.4 session framing: every outbound message carries MsgSeqNum (34),
// SenderCompID (49), TargetCompID (56) and SendingTime (52); inbound 34 is
// validated (gap/duplicate/missing -> session error). Recovery itself
// (ResendRequest 35=2 / GapFill) is intentionally NOT implemented -- see
// docs/venue/perimeter.md: session-layer recovery is the SBE path.
void test_fix_session()
{
  std::printf("test_fix_session\n");
  FixSession fs(SymbolScales{}, "VENUE", "CLIENT");
  const int64_t wallNs = 1'700'000'000'123'000'000;  // 2023-11-14 22:13:20.123 UTC

  const std::string m1 = fs.encode(
      OutboundEvent{OrderAccepted{7, SYM, Side::BUY, px(100), qty(5), true}}, wallNs);
  CHECK(m1.rfind("8=FIX.4.4", 0) == 0);
  CHECK(m1.find("\x01"
                "34=1\x01") != std::string::npos);  // MsgSeqNum
  CHECK(m1.find("\x01"
                "49=VENUE\x01") != std::string::npos);  // SenderCompID
  CHECK(m1.find("\x01"
                "56=CLIENT\x01") != std::string::npos);  // TargetCompID
  CHECK(m1.find("\x01"
                "52=20231114-22:13:20.123\x01") != std::string::npos);  // SendingTime
  // Frame integrity survives the re-frame: BodyLength + CheckSum are correct.
  {
    const size_t bodyStart = m1.find("35=");
    const size_t csPos = m1.rfind(
        "\x01"
        "10=");
    CHECK(bodyStart != std::string::npos && csPos != std::string::npos);
    unsigned sum = 0;
    for (size_t i = 0; i <= csPos; ++i)
    {
      sum += static_cast<unsigned char>(m1[i]);
    }
    CHECK(static_cast<unsigned>(std::atoi(m1.c_str() + csPos + 4)) == sum % 256);
  }
  // Seq is monotonic per message; a non-mapping event consumes no seq.
  CHECK(fs.encode(OutboundEvent{MmpTriggered{1, SYM}}, wallNs).empty());
  const std::string m2 = fs.encode(
      OutboundEvent{OrderCanceled{7, SYM, CancelReason::UserRequested}}, wallNs);
  CHECK(m2.find("\x01"
                "34=2\x01") != std::string::npos);

  // Inbound MsgSeqNum validation.
  auto inbound = [](uint64_t seq)
  {
    return fixJoin({{35, "D"}, {34, std::to_string(seq)}, {11, "1"}, {55, "1"}, {54, "1"}, {38, "5"}});
  };
  CHECK(fs.acceptInbound(inbound(1)) == FixSession::InSeq::Ok);
  CHECK(fs.acceptInbound(inbound(2)) == FixSession::InSeq::Ok);
  CHECK(fs.acceptInbound(inbound(5)) == FixSession::InSeq::Gap);        // 3,4 lost -> reject session
  CHECK(fs.expectedInboundSeq() == 3);                                  // a gap does not advance
  CHECK(fs.acceptInbound(inbound(2)) == FixSession::InSeq::Duplicate);  // replayed old message
  CHECK(fs.acceptInbound(fixJoin({{35, "D"}, {11, "1"}, {55, "1"}, {54, "1"}, {38, "5"}})) ==
        FixSession::InSeq::Missing);  // no 34: structurally invalid FIX 4.4

  // msgSeqNum must match tag 34 at a field boundary only (134= is not 34=).
  CHECK(FixCodec::msgSeqNum(fixJoin({{35, "D"}, {134, "9"}, {34, "6"}})) == 6);
  CHECK(FixCodec::msgSeqNum(fixJoin({{35, "D"}, {134, "9"}})) == 0);
}

void test_rest_json()
{
  std::printf("test_rest_json\n");
  auto cd = RestJson::decode(SymbolScales{},
                             R"({"action":"new","id":7,"symbol":1,"side":"buy","ordType":"limit","qty":5,"price":100.25,"tif":"ioc","postOnly":true})");
  CHECK(cd && std::get_if<NewOrder>(&*cd));
  const auto& n = std::get<NewOrder>(*cd);
  CHECK(n.id == 7 && n.symbol == 1 && n.side == Side::BUY && n.type == OrderType::LIMIT);
  CHECK(n.quantity == qty(5) && n.price == px(100.25) && n.tif == TimeInForce::IOC && n.postOnly);
  CHECK(!n.reduceOnly);  // not requested -> false

  // reduceOnly must be honored for derivatives (else the order would open).
  auto crd = RestJson::decode(SymbolScales{},
                              R"({"action":"new","id":8,"symbol":1,"side":"sell","ordType":"limit","qty":5,"price":100,"reduceOnly":true})");
  CHECK(crd && std::get<NewOrder>(*crd).reduceOnly);

  // self-trade-prevention mode carried over REST.
  auto cst = RestJson::decode(SymbolScales{},
                              R"({"action":"new","id":9,"symbol":1,"side":"buy","ordType":"limit","qty":5,"price":100,"stp":"cancelOldest"})");
  CHECK(cst && std::get<NewOrder>(*cst).stp == STPMode::CancelOldest);

  auto cc = RestJson::decode(SymbolScales{}, R"({"action":"cancel","id":7,"symbol":1,"account":3})");
  CHECK(cc && std::get_if<CancelOrder>(&*cc) && std::get<CancelOrder>(*cc).id == 7);

  auto cm = RestJson::decode(SymbolScales{}, R"({"action":"modify","id":7,"symbol":1,"price":101,"qty":3})");
  CHECK(cm && std::get_if<ModifyOrder>(&*cm) && std::get<ModifyOrder>(*cm).newQty == qty(3));

  // Strictness: no guessed defaults, no open schema.
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"ordType":"limit","qty":5,"price":100})"));  // no side
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"side":"hold","qty":5,"price":100})"));  // bad side
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"side":"buy","ordType":"limit","price":100})"));  // no qty
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"side":"buy","ordType":"vwap","qty":5})"));  // bad type
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"id":2,"symbol":1,"side":"buy","qty":5})"));  // duplicate key
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"side":"buy","qty":5,"foo":1})"));  // unknown key
  CHECK(!RestJson::decode(SymbolScales{}, R"({"action":"cancel","id":7})"));                       // no symbol
  CHECK(!RestJson::decode(SymbolScales{}, R"({"action":"nuke","id":7,"symbol":1})"));              // bad action
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"side":"buy","qty":5,"price":1e3})"));  // exponent
  CHECK(!RestJson::decode(SymbolScales{},
                          R"({"action":"new","id":1,"symbol":1,"side":"buy","qty":5,"price":0.123456789})"));  // precision

  // Fixed-point survives the round trip exactly (no double in the path).
  auto rt = RestJson::decode(SymbolScales{},
                             R"({"action":"new","id":1,"symbol":1,"side":"buy","qty":0.00000001,"price":100.25})");
  CHECK(rt && std::get<NewOrder>(*rt).quantity.raw() == 1);
  CHECK(rt && std::get<NewOrder>(*rt).price == px(100.25));

  // A report names the order both ways: "id" is the venue's, "clOrdId" the
  // submitter's. They are written from different fields, which is only
  // visible when they differ -- a REST order that gives no clOrdId gets the
  // venue's id as one (see decode), so an end-to-end check alone cannot tell.
  {
    OrderAccepted a;
    a.id = 5000;
    a.clientOrderId = 77;
    a.symbol = 1;
    a.side = Side::BUY;
    a.price = px(100.25);
    a.leavesQty = qty(3);
    const std::string j = RestJson::encode(SymbolScales{}, OutboundEvent{a});
    CHECK(j.find("\"id\":5000") != std::string::npos);
    CHECK(j.find("\"clOrdId\":77") != std::string::npos);

    OrderAccepted anon = a;
    anon.clientOrderId = 0;
    const std::string ja = RestJson::encode(SymbolScales{}, OutboundEvent{anon});
    CHECK(ja.find("clOrdId") == std::string::npos);  // none given, none claimed
  }

  // end-to-end: JSON orders -> engine -> JSON events
  std::vector<std::string> out;
  MatchingEngine<MatchingBook> eng(cfg(), [&](const OutboundEvent& e)
                                   { out.push_back(RestJson::encode(SymbolScales{}, e)); });
  eng.submit(*RestJson::decode(SymbolScales{},
                               R"({"action":"new","id":1,"symbol":1,"side":"sell","ordType":"limit","qty":5,"price":100})"));
  eng.submit(*RestJson::decode(SymbolScales{},
                               R"({"action":"new","id":2,"symbol":1,"side":"buy","ordType":"limit","qty":3,"price":100,"account":2})"));
  bool sawTrade = false;
  for (const auto& j : out)
  {
    if (j.find("\"type\":\"trade\"") != std::string::npos)
    {
      sawTrade = true;
    }
  }
  CHECK(sawTrade);
}

}  // namespace

TEST(Gateway, EngineSuite)
{
  test_sbe_oe_roundtrip();
  test_fix_parse();
  test_sbe_oe_endtoend();
  test_fix_execreport();
  test_rest_json();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

// ---- a JSON report says what it is ----

namespace
{

std::string jsonOf(const OutboundEvent& e) { return RestJson::encode(SymbolScales{}, e); }

// The "type" of a report, empty when the text is no object or has none.
std::string typeOf(const std::string& json)
{
  simdjson::dom::parser parser;
  const simdjson::padded_string text(json);
  simdjson::dom::element doc;
  std::string_view type;
  if (parser.parse(text).get(doc) != simdjson::SUCCESS ||
      doc["type"].get(type) != simdjson::SUCCESS)
  {
    return {};
  }
  return std::string(type);
}

template <size_t... I>
std::vector<OutboundEvent> oneOfEach(std::index_sequence<I...>)
{
  return {OutboundEvent{std::in_place_index<I>}...};
}

}  // namespace

TEST(JsonReport, EveryEventNamesItsType)
{
  for (const OutboundEvent& e :
       oneOfEach(std::make_index_sequence<std::variant_size_v<OutboundEvent>>{}))
  {
    EXPECT_NE(typeOf(jsonOf(e)), "") << "event " << e.index() << " is written as " << jsonOf(e);
  }
}

TEST(JsonReport, LiquidationTellsABankruptcyFromADeleveraging)
{
  Liquidation l;
  l.account = 5;
  l.symbol = 3;
  l.qty = qty(2.5);
  l.price = px(91.25);
  l.bankrupt = true;
  EXPECT_EQ(jsonOf(l),
            R"({"type":"liquidation","account":5,"symbol":3,"qty":2.5,"price":91.25,)"
            R"("bankrupt":true,"adl":false})");
  l.bankrupt = false;
  l.adl = true;
  EXPECT_EQ(jsonOf(l),
            R"({"type":"liquidation","account":5,"symbol":3,"qty":2.5,"price":91.25,)"
            R"("bankrupt":false,"adl":true})");
}

TEST(JsonReport, AFeeIsSignedAndARebateIsNegative)
{
  FeeCharged f;
  f.id = 7001;
  f.symbol = 3;
  f.fee = Volume::fromRaw(25'000'001);
  f.account = 5;
  EXPECT_EQ(jsonOf(f),
            R"({"type":"feeCharged","id":7001,"account":5,"symbol":3,"fee":0.25000001,)"
            R"("maker":false})");
  f.fee = Volume::fromRaw(-1'500'000);
  f.maker = true;
  EXPECT_EQ(jsonOf(f),
            R"({"type":"feeCharged","id":7001,"account":5,"symbol":3,"fee":-0.015,"maker":true})");
}

TEST(JsonReport, MarketMakerProtectionNamesTheAccountItFiredFor)
{
  MmpTriggered m;
  m.accountId = 5;
  m.symbol = 3;
  EXPECT_EQ(jsonOf(m), R"({"type":"mmpTriggered","account":5,"symbol":3})");
}

TEST(JsonReport, EveryTradingStatusAndReasonHasAName)
{
  const std::pair<TradingStatus, std::string> statuses[] = {
      {TradingStatus::Trading, "trading"},
      {TradingStatus::Halted, "halted"},
      {TradingStatus::LuldPause, "luldPause"},
      {TradingStatus::AuctionPreOpen, "auctionPreOpen"},
      {TradingStatus::AuctionUncross, "auctionUncross"},
      {TradingStatus::Closed, "closed"},
      {TradingStatus::Delisted, "delisted"},
      {static_cast<TradingStatus>(200), "unknown"},
  };
  const std::pair<TradingStatusReason, std::string> reasons[] = {
      {TradingStatusReason::None, "none"},
      {TradingStatusReason::Administrative, "administrative"},
      {TradingStatusReason::LuldBreach, "luldBreach"},
      {TradingStatusReason::LuldPauseElapsed, "luldPauseElapsed"},
      {TradingStatusReason::Auction, "auction"},
      {TradingStatusReason::Session, "session"},
      {static_cast<TradingStatusReason>(200), "unknown"},
  };
  for (const auto& [status, statusName] : statuses)
  {
    for (const auto& [reason, reasonName] : reasons)
    {
      EXPECT_EQ(jsonOf(TradingStatusChanged{3, status, reason, 1'798'848'000'123'456'789}),
                R"({"type":"tradingStatus","symbol":3,"status":")" + statusName +
                    R"(","reason":")" + reasonName + R"(","until":1798848000123456789})");
    }
  }
  EXPECT_EQ(jsonOf(TradingStatusChanged{3, TradingStatus::Halted,
                                        TradingStatusReason::Administrative, 0}),
            R"({"type":"tradingStatus","symbol":3,"status":"halted","reason":"administrative",)"
            R"("until":0})");
}

TEST(JsonReport, AFundingRateIsADecimalAndCanBeNegative)
{
  DerivativesUpdated d;
  d.symbol = 3;
  d.mark = px(91.25);
  d.fundingRateRaw = fundingRateRawOf(0.0003);
  d.nextFundingNs = SeqNanos{1'798'848'000'000'000'000};
  d.openInterest = qty(12.5);
  EXPECT_EQ(jsonOf(d),
            R"({"type":"derivatives","symbol":3,"mark":91.25,"fundingRate":0.0003,)"
            R"("nextFunding":1798848000000000000,"openInterest":12.5})");
  d.fundingRateRaw = -1;
  d.nextFundingNs = SeqNanos{};
  EXPECT_EQ(jsonOf(d),
            R"({"type":"derivatives","symbol":3,"mark":91.25,"fundingRate":-0.00000001,)"
            R"("nextFunding":0,"openInterest":12.5})");
}
