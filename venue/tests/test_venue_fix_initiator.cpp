/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The FIX initiator (lrvx/connector/fix) against the venue's own acceptor
 * (FixSessionHost + FixConnection behind a TcpGateway), both ends live in one
 * process. This is the test that matters for the pair: a client and a server
 * that each pass their own unit tests can still disagree about recovery, and a
 * session where they disagree does not fail loudly -- it applies orders and
 * fills out of order.
 *
 *  - Logon with 141=Y, an order, the ExecutionReport decoded back into typed
 *    fields, a heartbeat each way, a clean Logout;
 *  - every outbound message round-trips through the venue's decoder, and every
 *    venue report round-trips back through the client decoder, 100.25 included;
 *  - a dropped outbound message: the venue's ResendRequest gets a PossDup
 *    replay at the ORIGINAL 34 with OrigSendingTime, and GapFill over the seqs
 *    the initiator's log does not hold;
 *  - a dropped inbound message: the initiator sends its own ResendRequest,
 *    refuses to apply anything above the hole, and applies the replay exactly
 *    once;
 *  - a reconnect that continues the sequence space, with the counters carried
 *    across an initiator restart through the sidecar;
 *  - the last-look surface: 150=U with 20001/20002, and 150=H when the held
 *    fill does not stand.
 *  - one message lost each way at the same time, across a reconnect and on a
 *    live connection: each side asks above its own hole and both get theirs;
 *  - an order whose submit() answered false: the venue never has it;
 *  - a fill on its way while we log out, and the status of the last fill;
 *  - an order of the executor that is replaced and cancelled under other
 *    numbers: the executor has it until the venue has not;
 *  - instruments with scales of their own: the raws one end sends are the raws
 *    the other end gets, in both directions and in a replay;
 *  - sessionDown(): the five reasons a session is not up (Connecting,
 *    Refused, LogonRejected, Lost, HeartbeatMissed) each reproduced by its
 *    own scenario, distinct from loggedOn() and from each other.
 */
#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/fix_session.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/session_registry.h"
#include "lrvx-venue/tcp_gateway.h"
#include "lrvx/connector/fix/fix_client_codec.h"
#include "lrvx/connector/fix/fix_executor.h"
#include "lrvx/connector/fix/fix_initiator.h"
#include "lrvx/connector/fix/fix_tcp_client.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::tmpPath;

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

int64_t wallNs()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(50.0);
  c.maxPrice = px(150.0);
  return c;
}

// The venue under test, identical in shape to the acceptor suite's harness:
// engine sink -> registry -> one FIX gateway per account.
struct Venue
{
  GatewayCounters counters;
  SessionRegistry registry;
  std::mutex m;
  SymbolScales scales;
  MatchingEngine<MatchingBook> eng;
  FixSessionHost fixHost;

  explicit Venue(const SymbolConfig& instrument = cfg())
      : registry(DeliveryConfig{}, &counters),
        scales(SymbolScales{}.add(instrument)),
        eng(instrument, [this](const OutboundEvent& e)
            { registry.route(e); }),
        fixHost(scales, fixCfg())
  {
  }

  static FixSessionConfig fixCfg()
  {
    FixSessionConfig c;
    c.senderCompId = "VENUE";
    c.targetCompId = "CLIENT";
    return c;
  }

  static SessionRegistry::Encoder encoder(const SymbolScales& scales, const FixSessionConfig& fc)
  {
    return [scales, fc](const OutboundEvent& e, uint64_t seq, int64_t tsNs, std::vector<uint8_t>& out)
    {
      const std::string msg = FixCodec::encode(scales, e, seq, fc.senderCompId, fc.targetCompId,
                                               FixSession::sendingTime(tsNs));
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
        [this](const uint8_t* p, size_t n)
        { return FixCodec::decode(scales, std::string(reinterpret_cast<const char*>(p), n)); },
        account);
    gw->setDelivery(&registry, encoder(scales, fixHost.config()));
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
};

// The client under test, plus the two seams a session test needs: an outbound
// hole (a frame the wire loses) and an inbound hole (a frame that never reaches
// onFrame). Both are what packet loss looks like from inside the endpoint, and
// both are what the resend machinery exists for.
struct Client
{
  fix::FixInitiatorConfig cfg;
  fix::FixInitiator initiator;
  fix::FixTcpClient tcp;
  std::vector<fix::InboundReport> reports;
  int dropOutbound{0};  // swallow this many of the next outbound app messages
  int failOutbound{0};  // refuse this many of the next orders, as a failed write does
  int dropInbound{0};   // withhold this many of the next inbound frames
  std::vector<std::string> sent;

  explicit Client(fix::FixInitiatorConfig c = defaults()) : cfg(std::move(c)), initiator(cfg)
  {
    initiator.setSend(
        [this](const std::string& m)
        {
          if (failOutbound > 0 && lrvx::fix::parseFields(m)[35] == "D")
          {
            --failOutbound;
            return false;
          }
          sent.push_back(m);
          if (dropOutbound > 0 && lrvx::fix::parseFields(m)[35] == "D")
          {
            --dropOutbound;
            return true;  // the venue never sees it: exactly what a lost frame is
          }
          return tcp.send(m);
        });
    initiator.setReportHandler([this](const fix::InboundReport& r)
                               { reports.push_back(r); });
  }

  static fix::FixInitiatorConfig defaults()
  {
    fix::FixInitiatorConfig c;
    c.senderCompId = "CLIENT";
    c.targetCompId = "VENUE";
    c.heartBtIntSec = 1;
    return c;
  }

  bool connect(int port) { return tcp.connect("127.0.0.1", static_cast<uint16_t>(port), 50); }

  // Pump the socket until `pred` holds or the deadline passes. Returns whether
  // the predicate held; the session verdict is reported through `alive`.
  template <typename Pred>
  bool pump(Pred pred, int timeoutMs = 3000, bool* alive = nullptr)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;)
    {
      if (pred())
      {
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline)
      {
        return false;
      }
      std::string msg;
      const auto s = tcp.read(msg);
      if (s == fix::FixTcpClient::Status::Closed)
      {
        if (alive != nullptr)
        {
          *alive = false;
        }
        return pred();
      }
      if (s == fix::FixTcpClient::Status::Frame)
      {
        if (dropInbound > 0)
        {
          --dropInbound;  // the frame is gone before the session layer sees it
          continue;
        }
        if (initiator.onFrame(msg, wallNs()) == fix::FixInitiator::Verdict::Disconnect)
        {
          if (alive != nullptr)
          {
            *alive = false;
          }
          return pred();
        }
      }
      if (!initiator.onTick(wallNs()))
      {
        if (alive != nullptr)
        {
          *alive = false;
        }
        return pred();
      }
    }
  }

  bool logon(int port)
  {
    return connect(port) && initiator.connect(wallNs()) &&
           pump([this]
                { return initiator.loggedOn(); });
  }

  size_t execReports() const
  {
    size_t n = 0;
    for (const auto& r : reports)
    {
      if (std::holds_alternative<fix::ExecutionReport>(r))
      {
        ++n;
      }
    }
    return n;
  }

  const fix::ExecutionReport* execAt(size_t idx) const
  {
    size_t n = 0;
    for (const auto& r : reports)
    {
      if (const auto* e = std::get_if<fix::ExecutionReport>(&r))
      {
        if (n++ == idx)
        {
          return e;
        }
      }
    }
    return nullptr;
  }
};

fix::NewOrderRequest order(uint64_t id, Side side, const char* price, const char* quantity)
{
  fix::NewOrderRequest o;
  o.clOrdId = id;
  o.symbol = SYM;
  o.side = side;
  o.type = OrderType::LIMIT;
  int64_t raw = 0;
  CHECK(lrvx::decwire::parse(price, raw));
  o.price = Price::fromRaw(raw);
  CHECK(lrvx::decwire::parse(quantity, raw));
  o.quantity = Quantity::fromRaw(raw);
  return o;
}

// (1) Logon, an order, a typed ExecutionReport back, a heartbeat each way,
// a clean Logout. The whole happy path, both ends real.
void test_logon_order_report_logout()
{
  std::printf("test_logon_order_report_logout\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));
  CHECK(c.initiator.negotiatedHeartBtIntSec() == 1);  // the acceptor's number governs
  CHECK(c.initiator.seqState().expectedIn == 2);      // Logon reply at 34=1, consumed

  CHECK(c.initiator.submit(order(1, Side::SELL, "100.25", "5"), wallNs()));
  CHECK(c.pump([&c]
               { return c.execReports() >= 1; }));

  const fix::ExecutionReport* e = c.execAt(0);
  CHECK(e != nullptr);
  if (e != nullptr)
  {
    CHECK(e->orderId == 1);
    CHECK(e->clOrdId == 1);
    CHECK(e->symbol == SYM);
    CHECK(e->hasSide && e->side == Side::SELL);
    CHECK(e->execType == fix::ExecType::New);
    CHECK(e->ordStatus == "0");
    // The number that went out as 100.25 comes back as 100.25, not 100.250000
    // and not 100.24999999.
    std::string back;
    lrvx::decwire::append(back, e->price.raw());
    CHECK(back == "100.25");
    CHECK(e->price.raw() == px(100.25).raw());
    std::string leaves;
    lrvx::decwire::append(leaves, e->leavesQty.raw());
    CHECK(leaves == "5");
  }

  // The venue heartbeats on its own timer once HeartBtInt of silence passes,
  // and our onTick answers its TestRequest; the session survives the idle
  // window rather than being torn down by it.
  bool alive = true;
  c.pump([]
         { return false; }, 2500, &alive);
  CHECK(alive);
  CHECK(c.initiator.loggedOn());

  CHECK(c.initiator.logout("done", wallNs()));
  CHECK(!c.initiator.loggedOn());
  alive = true;
  c.pump([]
         { return false; }, 1500, &alive);
  CHECK(!alive);  // the venue confirms the Logout and closes
  c.tcp.close();
  gw->stop();
}

// (2) Every message the client encodes decodes on the venue side with each
// field intact -- not "the venue accepted it", but the venue's own decoder
// returning the values that went in.
void test_outbound_round_trip_through_venue_decoder()
{
  std::printf("test_outbound_round_trip_through_venue_decoder\n");

  fix::NewOrderRequest o;
  o.clOrdId = 77;
  o.accountId = 9;
  o.symbol = 3;
  o.side = Side::SELL;
  o.type = OrderType::LIMIT;
  o.price = px(100.25);
  o.quantity = qty(12.5);
  o.tif = TimeInForce::IOC;
  o.postOnly = true;
  o.reduceOnly = true;
  o.visibleQuantity = qty(2.5);
  const std::string dMsg =
      fix::ClientCodec::encodeSequenced(o, 7, "CLIENT", "VENUE", fix::sendingTime(wallNs()));
  CHECK(FixCodec::checksumValid(dMsg));  // the venue validates OUR checksum
  CHECK(FixCodec::msgSeqNum(dMsg) == 7);
  auto fields = FixCodec::parseFields(dMsg);
  CHECK(fields[44] == "100.25");  // on the wire, exactly
  CHECK(fields[38] == "12.5");
  CHECK(fields[111] == "2.5");
  CHECK(fields[49] == "CLIENT" && fields[56] == "VENUE" && fields.count(52) != 0);

  auto in = FixCodec::decode(SymbolScales{}, dMsg);
  CHECK(in.has_value());
  if (in)
  {
    const auto* n = std::get_if<NewOrder>(&*in);
    CHECK(n != nullptr);
    if (n != nullptr)
    {
      CHECK(n->id == 77 && n->clientOrderId == 77);
      CHECK(n->accountId == 9);
      CHECK(n->symbol == 3);
      CHECK(n->side == Side::SELL);
      CHECK(n->type == OrderType::LIMIT);
      CHECK(n->price.raw() == px(100.25).raw());
      CHECK(n->quantity.raw() == qty(12.5).raw());
      CHECK(n->tif == TimeInForce::IOC);
      CHECK(n->postOnly);
      CHECK(n->reduceOnly);
      CHECK(n->visibleQuantity.raw() == qty(2.5).raw());
    }
  }

  fix::NewOrderRequest stop;
  stop.clOrdId = 78;
  stop.symbol = 3;
  stop.side = Side::BUY;
  stop.type = OrderType::STOP_LIMIT;
  stop.price = px(101.5);
  stop.quantity = qty(1);
  stop.triggerPrice = px(101);
  auto stopIn = FixCodec::decode(SymbolScales{},
                                 fix::ClientCodec::encodeSequenced(stop, 8, "CLIENT", "VENUE", fix::sendingTime(wallNs())));
  CHECK(stopIn.has_value());
  if (stopIn)
  {
    const auto* n = std::get_if<NewOrder>(&*stopIn);
    CHECK(n != nullptr && n->type == OrderType::STOP_LIMIT);
    CHECK(n != nullptr && n->triggerPrice.raw() == px(101).raw());
  }

  fix::CancelRequest cxl;
  cxl.origClOrdId = 77;
  cxl.clOrdId = 100;
  cxl.symbol = 3;
  cxl.side = Side::SELL;
  cxl.accountId = 9;
  auto cin = FixCodec::decode(SymbolScales{},
                              fix::ClientCodec::encodeSequenced(cxl, 9, "CLIENT", "VENUE", fix::sendingTime(wallNs())));
  CHECK(cin.has_value());
  if (cin)
  {
    const auto* k = std::get_if<CancelOrder>(&*cin);
    CHECK(k != nullptr);
    if (k != nullptr)
    {
      CHECK(k->id == 77);  // the venue acts on OrigClOrdID, not on our new id
      CHECK(k->symbol == 3);
      CHECK(k->accountId == 9);
    }
  }

  fix::CancelReplaceRequest rep;
  rep.origClOrdId = 77;
  rep.clOrdId = 101;
  rep.symbol = 3;
  rep.side = Side::SELL;
  rep.price = px(99.75);
  rep.quantity = qty(4);
  rep.accountId = 9;
  auto rin = FixCodec::decode(SymbolScales{},
                              fix::ClientCodec::encodeSequenced(rep, 10, "CLIENT", "VENUE", fix::sendingTime(wallNs())));
  CHECK(rin.has_value());
  if (rin)
  {
    const auto* m = std::get_if<ModifyOrder>(&*rin);
    CHECK(m != nullptr);
    if (m != nullptr)
    {
      CHECK(m->id == 77);
      CHECK(m->newPrice.raw() == px(99.75).raw());
      CHECK(m->newQty.raw() == qty(4).raw());
      CHECK(m->accountId == 9);
    }
  }
}

// (3) Every report the venue encodes decodes on the client side with each
// field intact -- the last-look surface included, which is the part a generic
// FIX client would drop on the floor.
void test_inbound_round_trip_from_venue_encoder()
{
  std::printf("test_inbound_round_trip_from_venue_encoder\n");
  const std::string now52 = fix::sendingTime(wallNs());

  OrderAccepted acc;
  acc.id = 5;
  // Deliberately different from the venue's own id: 37 and 11 are different
  // fields, and a report that copies one into the other tells the client
  // nothing it did not already have. This used to be the same number, which is
  // why the difference is what the check below looks at.
  acc.clientOrderId = 77;
  acc.symbol = 2;
  acc.side = Side::BUY;
  acc.price = px(100.25);
  acc.leavesQty = qty(3);
  auto r1 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{acc}, 4, "VENUE", "CLIENT", now52));
  CHECK(r1.has_value());
  if (r1)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r1);
    CHECK(e != nullptr);
    if (e != nullptr)
    {
      CHECK(e->orderId == 5 && e->clOrdId == 77 && e->symbol == 2);
      CHECK(e->hasSide && e->side == Side::BUY);
      CHECK(e->execType == fix::ExecType::New && e->ordStatus == "0");
      CHECK(e->price.raw() == px(100.25).raw());
      CHECK(e->leavesQty.raw() == qty(3).raw());
      std::string s;
      lrvx::decwire::append(s, e->price.raw());
      CHECK(s == "100.25");
    }
  }

  OrderExecuted ex;
  ex.id = 5;
  ex.symbol = 2;
  ex.lastQty = qty(1.5);
  ex.lastPx = px(100.25);
  ex.leavesQty = qty(1.5);
  ex.complete = false;
  auto r2 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{ex}, 5, "VENUE", "CLIENT", now52));
  CHECK(r2.has_value());
  if (r2)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r2);
    CHECK(e != nullptr);
    if (e != nullptr)
    {
      CHECK(e->execType == fix::ExecType::Trade && e->ordStatus == "1");
      CHECK(e->lastQty.raw() == qty(1.5).raw());
      CHECK(e->lastPx.raw() == px(100.25).raw());
      CHECK(e->avgPx.raw() == px(100.25).raw());
      CHECK(e->leavesQty.raw() == qty(1.5).raw());
    }
  }

  OrderCanceled can;
  can.id = 5;
  auto r3 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{can}, 6, "VENUE", "CLIENT", now52));
  CHECK(r3.has_value());
  if (r3)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r3);
    CHECK(e != nullptr && e->execType == fix::ExecType::Canceled && e->ordStatus == "4");
  }

  OrderModified mod;
  mod.id = 5;
  mod.price = px(99.5);
  mod.leavesQty = qty(2);
  auto r4 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{mod}, 7, "VENUE", "CLIENT", now52));
  CHECK(r4.has_value());
  if (r4)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r4);
    CHECK(e != nullptr && e->execType == fix::ExecType::Replaced);
    CHECK(e != nullptr && e->price.raw() == px(99.5).raw());
    CHECK(e != nullptr && e->leavesQty.raw() == qty(2).raw());
  }

  OrderRejected rej;
  rej.id = 5;
  rej.reason = RejectReason::UnknownOrder;
  auto r5 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{rej}, 8, "VENUE", "CLIENT", now52));
  CHECK(r5.has_value());
  if (r5)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r5);
    CHECK(e != nullptr && e->execType == fix::ExecType::Rejected);
    CHECK(e != nullptr && e->text == std::string(toString(RejectReason::UnknownOrder)));
  }

  // 35=9, a different message from an exec report: the client has to see it as
  // one, or a refused cancel looks like an order state change.
  CancelRejected cr;
  cr.id = 5;
  cr.reason = RejectReason::UnknownOrder;
  cr.wasReplace = true;
  auto r6 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{cr}, 9, "VENUE", "CLIENT", now52));
  CHECK(r6.has_value());
  if (r6)
  {
    const auto* k = std::get_if<fix::CancelReject>(&*r6);
    CHECK(k != nullptr);
    if (k != nullptr)
    {
      CHECK(k->orderId == 5 && k->origClOrdId == 5);
      CHECK(k->responseTo == 2);  // answering a 35=G
      CHECK(k->reason == 1);      // unknown order
      CHECK(k->ordStatus == "8");
      CHECK(k->text == std::string(toString(RejectReason::UnknownOrder)));
    }
  }

  // The last-look pair. 150=U says a fill is held pending the maker's
  // confirmation and 20001/20002 identify it; 150=H says the held fill will
  // not stand. A client that read neither would treat the hold as a plain
  // working order and never learn how it resolved.
  FillHeld fh;
  fh.takerId = 11;
  fh.makerId = 12;
  fh.heldId = 99;
  fh.symbol = 2;
  fh.qty = qty(2);
  fh.price = px(100.25);
  auto r7 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{fh}, 10, "VENUE", "CLIENT", now52));
  CHECK(r7.has_value());
  if (r7)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r7);
    CHECK(e != nullptr);
    if (e != nullptr)
    {
      CHECK(e->execType == fix::ExecType::FillHeld && e->execTypeRaw == "U");
      CHECK(e->ordStatus == "0");  // still working: nothing has executed
      CHECK(e->heldId == 99 && e->makerId == 12);
      CHECK(e->orderId == 11);
      CHECK(e->lastQty.raw() == qty(2).raw());
      CHECK(e->lastPx.raw() == px(100.25).raw());
    }
  }

  FillRejected fr;
  fr.takerId = 11;
  fr.makerId = 12;
  fr.heldId = 99;
  fr.symbol = 2;
  fr.qty = qty(2);
  fr.price = px(100.25);
  auto r8 = fix::ClientCodec::decode(
      FixCodec::encode(SymbolScales{}, OutboundEvent{fr}, 11, "VENUE", "CLIENT", now52));
  CHECK(r8.has_value());
  if (r8)
  {
    const auto* e = std::get_if<fix::ExecutionReport>(&*r8);
    CHECK(e != nullptr);
    if (e != nullptr)
    {
      CHECK(e->execType == fix::ExecType::TradeCancel && e->execTypeRaw == "H");
      CHECK(e->heldId == 99 && e->makerId == 12);
      CHECK(e->text == "LastLookRejected");
    }
  }
}

// (4) A lost outbound message. The venue detects the hole, sends 35=2, and the
// initiator replays the lost order with 43=Y and 122 at its ORIGINAL 34,
// gap-filling the seqs its log does not hold. The venue then applies the order.
void test_outbound_gap_served_with_possdup_replay()
{
  std::printf("test_outbound_gap_served_with_possdup_replay\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));

  c.dropOutbound = 1;
  CHECK(c.initiator.submit(order(1, Side::SELL, "100.25", "5"), wallNs()));  // lost on the wire

  // Nothing above the hole has reached the venue yet, so it has no reason to
  // suspect one. The next thing it sees is our idle Heartbeat, whose 34 sits a
  // step past what it expects -- that is what opens the gap, and it also leaves
  // the initiator's resend log with a seq it does not hold, because admin
  // traffic is sequenced and not logged.
  CHECK(c.pump(
      [&c]
      {
        for (const std::string& m : c.sent)
        {
          if (lrvx::fix::parseFields(m)[35] == "0")
          {
            return true;
          }
        }
        return false;
      },
      4000));

  // The venue answers the hole with 35=2 and the initiator replays. The order
  // being accepted is the proof the replay closed the gap: until it does, the
  // venue drops everything above the hole.
  CHECK(c.pump([&c]
               { return c.execReports() >= 1; }, 5000));
  const fix::ExecutionReport* first = c.execAt(0);
  CHECK(first != nullptr && first->orderId == 1);
  CHECK(first != nullptr && first->price.raw() == px(100.25).raw());

  // What actually went back on the wire: the replayed 35=D at its ORIGINAL 34
  // with PossDupFlag and OrigSendingTime, and a SequenceReset-GapFill over the
  // Heartbeat seq the log does not hold.
  bool sawPossDupOrder = false;
  bool sawGapFill = false;
  for (const std::string& m : c.sent)
  {
    auto f = lrvx::fix::parseFields(m);
    if (f[35] == "D" && f[43] == "Y")
    {
      sawPossDupOrder = true;
      CHECK(f.count(122) != 0);
      CHECK(f[11] == "1");
      CHECK(f[44] == "100.25");  // re-encoded, and still exactly 100.25
      CHECK(f[34] == "2");       // the original seq, not a fresh one
    }
    if (f[35] == "4" && f[123] == "Y")
    {
      sawGapFill = true;
      CHECK(f[43] == "Y");
      CHECK(f[34] == "3");  // the Heartbeat's seq
      CHECK(f[36] == "4");
    }
  }
  CHECK(sawPossDupOrder);
  CHECK(sawGapFill);

  // And the session is usable afterwards: the sequence space is whole again.
  CHECK(c.initiator.submit(order(2, Side::SELL, "101.5", "5"), wallNs()));
  CHECK(c.pump([&c]
               { return c.execReports() >= 2; }, 4000));
  const fix::ExecutionReport* second = c.execAt(1);
  CHECK(second != nullptr && second->orderId == 2);

  c.tcp.close();
  gw->stop();
}

// (5) A lost inbound message. The initiator sends its own 35=2, refuses to
// apply anything above the hole, and applies the venue's PossDup replay
// exactly once -- in order, and without duplicating the report it already had.
void test_inbound_gap_requests_resend_and_applies_once()
{
  std::printf("test_inbound_gap_requests_resend_and_applies_once\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));

  c.dropInbound = 1;  // the next frame the venue sends never reaches the session
  CHECK(c.initiator.submit(order(1, Side::SELL, "100.25", "5"), wallNs()));
  CHECK(c.initiator.submit(order(2, Side::SELL, "101.5", "5"), wallNs()));

  CHECK(c.pump([&c]
               { return c.execReports() >= 2; }, 5000));
  CHECK(c.execReports() == 2);

  // Exactly once each, and in sequence order: the report above the hole was
  // dropped on arrival and only applied after the replay closed the gap.
  const fix::ExecutionReport* first = c.execAt(0);
  const fix::ExecutionReport* second = c.execAt(1);
  CHECK(first != nullptr && first->orderId == 1);
  CHECK(second != nullptr && second->orderId == 2);

  bool sawResendRequest = false;
  for (const std::string& m : c.sent)
  {
    auto f = lrvx::fix::parseFields(m);
    if (f[35] == "2")
    {
      sawResendRequest = true;
      CHECK(f.count(7) != 0 && f[16] == "0");
    }
  }
  CHECK(sawResendRequest);

  c.tcp.close();
  gw->stop();
}

// (6) Disconnect and reconnect without 141=Y, continuing the sequence space --
// and the counters carried across a restart of the initiator object through
// the sidecar, the way a process restart would carry them.
void test_reconnect_continues_sequence_through_sidecar()
{
  std::printf("test_reconnect_continues_sequence_through_sidecar\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  const std::string path = tmpPath("fix_initiator", ".seq");
  ::unlink(path.c_str());
  fix::FixSeqState saved;

  {
    Client c;
    c.initiator.setSeqObserver([&saved](const fix::FixSeqState& s)
                               { saved = s; });
    CHECK(c.logon(port));
    CHECK(c.initiator.submit(order(1, Side::SELL, "100.25", "5"), wallNs()));
    CHECK(c.pump([&c]
                 { return c.execReports() >= 1; }));
    CHECK(fix::FixInitiatorSidecar::write(path, c.initiator.seqState()));
    c.tcp.close();  // a hard disconnect, no Logout
  }

  fix::FixSeqState restored;
  CHECK(fix::FixInitiatorSidecar::load(path, restored));
  CHECK(restored.nextOut == saved.nextOut && restored.expectedIn == saved.expectedIn);
  CHECK(restored.nextOut > 2);

  // A fresh initiator, as a restarted process would build it: restore the
  // counters, log on WITHOUT 141=Y, and keep trading in the same space.
  Client c2;
  c2.initiator.restore(restored);
  CHECK(c2.connect(port));
  CHECK(c2.initiator.connect(wallNs()));
  CHECK(c2.pump([&c2]
                { return c2.initiator.loggedOn(); }));
  CHECK(c2.initiator.submit(order(2, Side::SELL, "101.25", "5"), wallNs()));
  CHECK(c2.pump([&c2]
                { return c2.execReports() >= 1; }));
  const fix::ExecutionReport* e = c2.execAt(0);
  CHECK(e != nullptr && e->orderId == 2);

  // No 141=Y went out on the second Logon: the point of the sidecar is that
  // the space continues rather than restarting.
  bool sawReset = false;
  for (const std::string& m : c2.sent)
  {
    auto f = lrvx::fix::parseFields(m);
    if (f[35] == "A" && f[141] == "Y")
    {
      sawReset = true;
    }
  }
  CHECK(!sawReset);

  c2.tcp.close();
  gw->stop();
  ::unlink(path.c_str());
}

// (7) A resting order is cancelled and replaced through the session, and the
// venue's answers decode as the right message types on the client side.
void test_cancel_and_replace_round_trip()
{
  std::printf("test_cancel_and_replace_round_trip\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));
  CHECK(c.initiator.submit(order(1, Side::SELL, "100.25", "5"), wallNs()));
  CHECK(c.pump([&c]
               { return c.execReports() >= 1; }));

  fix::CancelReplaceRequest rep;
  rep.origClOrdId = 1;
  rep.clOrdId = 1;
  rep.symbol = SYM;
  rep.side = Side::SELL;
  rep.price = px(101.75);
  rep.quantity = qty(4);
  CHECK(c.initiator.replace(rep, wallNs()));
  CHECK(c.pump([&c]
               { return c.execReports() >= 2; }));
  const fix::ExecutionReport* mod = c.execAt(1);
  CHECK(mod != nullptr && mod->execType == fix::ExecType::Replaced);
  CHECK(mod != nullptr && mod->price.raw() == px(101.75).raw());

  fix::CancelRequest cxl;
  cxl.origClOrdId = 1;
  cxl.clOrdId = 1;
  cxl.symbol = SYM;
  cxl.side = Side::SELL;
  CHECK(c.initiator.cancel(cxl, wallNs()));
  CHECK(c.pump([&c]
               { return c.execReports() >= 3; }));
  const fix::ExecutionReport* can = c.execAt(2);
  CHECK(can != nullptr && can->execType == fix::ExecType::Canceled);

  // A cancel for an order the venue never had comes back as 35=9, not as an
  // exec report: the client must see the difference.
  fix::CancelRequest ghost;
  ghost.origClOrdId = 4242;
  ghost.clOrdId = 4242;
  ghost.symbol = SYM;
  ghost.side = Side::SELL;
  CHECK(c.initiator.cancel(ghost, wallNs()));
  CHECK(c.pump(
      [&c]
      {
        for (const auto& r : c.reports)
        {
          if (std::holds_alternative<fix::CancelReject>(r))
          {
            return true;
          }
        }
        return false;
      }));

  c.tcp.close();
  gw->stop();
}

// (8) Submit-to-bytes latency, p50 and p99, measured across the whole path the
// caller pays for: encode, sequence, frame, write.
void test_submit_to_wire_latency()
{
  std::printf("test_submit_to_wire_latency\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));
  // Short receive timeout: the drain below must not pay a full idle window on
  // every pass, or the wait shows up as latency the initiator never spent.
  const timeval fastDrain{0, 1000};
  ::setsockopt(c.tcp.fd(), SOL_SOCKET, SO_RCVTIMEO, &fastDrain, sizeof fastDrain);

  constexpr int kWarmup = 500;
  constexpr int kRuns = 5000;
  auto percentiles = [](std::vector<int64_t>& s, const char* label)
  {
    std::sort(s.begin(), s.end());
    const int64_t p50 = s[s.size() / 2];
    const int64_t p99 = s[s.size() * 99 / 100];
    std::printf("  %s: p50 %lld ns, p99 %lld ns (n=%zu)\n", label, static_cast<long long>(p50),
                static_cast<long long>(p99), s.size());
    return p50;
  };

  std::vector<int64_t> wire;
  wire.reserve(kRuns);
  for (int i = 0; i < kWarmup + kRuns; ++i)
  {
    fix::NewOrderRequest o = order(static_cast<uint64_t>(1000 + i), Side::SELL, "100.25", "1");
    const auto t0 = std::chrono::steady_clock::now();
    c.initiator.submit(o, wallNs());
    const auto t1 = std::chrono::steady_clock::now();
    if (i >= kWarmup)
    {
      wire.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
    if ((i % 256) == 0)
    {
      // Drain, so a full socket buffer does not show up as codec cost. The read
      // is non-blocking here: a blocking drain would add its own timeout to
      // every window and swamp the measurement it exists to protect.
      std::string msg;
      while (c.tcp.read(msg) == fix::FixTcpClient::Status::Frame)
      {
      }
    }
  }
  CHECK(percentiles(wire, "submit -> bytes handed to the socket") > 0);
  c.tcp.close();
  gw->stop();

  // The same call with the write taken out, which separates what the session
  // and codec cost from what the kernel costs. Useful because only the first
  // number is the initiator's to improve.
  fix::FixInitiator solo{Client::defaults()};
  size_t sunk = 0;
  solo.setSend(
      [&sunk](const std::string& m)
      {
        sunk += m.size();
        return true;
      });
  solo.connect(wallNs());
  solo.onFrame(fix::encodeAdmin("A", 1, "VENUE", "CLIENT", fix::sendingTime(wallNs()),
                                {{108, "1"}, {141, "Y"}}),
               wallNs());
  CHECK(solo.loggedOn());
  std::vector<int64_t> encodeOnly;
  encodeOnly.reserve(kRuns);
  for (int i = 0; i < kWarmup + kRuns; ++i)
  {
    fix::NewOrderRequest o = order(static_cast<uint64_t>(1000 + i), Side::SELL, "100.25", "1");
    const auto t0 = std::chrono::steady_clock::now();
    solo.submit(o, wallNs());
    const auto t1 = std::chrono::steady_clock::now();
    if (i >= kWarmup)
    {
      encodeOnly.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
  }
  CHECK(percentiles(encodeOnly, "submit -> encoded and sequenced, no write") > 0);
  CHECK(sunk > 0);
}

// (9) sessionDown() right after connect(), before any reply: the ordinary
// transient state on the way up, not a fault.
void test_session_down_reports_connecting_before_logon_reply()
{
  std::printf("test_session_down_reports_connecting_before_logon_reply\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.connect(port));
  CHECK(c.initiator.connect(wallNs()));
  const auto down = c.initiator.sessionDown();
  CHECK(down.reason == fix::SessionDownReason::Connecting);
  CHECK(!c.initiator.loggedOn());

  c.tcp.close();
  gw->stop();
}

// (10) Nothing is listening on the port: the Logon can never reach the wire.
// This is what an operator means by "the socket is unreachable" -- and it is
// not the same fault as an acceptor that replies with an explicit rejection:
// this one clears on its own once the network heals, a rejection does not.
void test_session_down_reports_refused_when_socket_is_unreachable()
{
  std::printf("test_session_down_reports_refused_when_socket_is_unreachable\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);
  gw->stop();  // free the port; nothing accepts on it from here on

  Client c;
  CHECK(!c.connect(port));
  CHECK(!c.initiator.connect(wallNs()));
  const auto down = c.initiator.sessionDown();
  CHECK(down.reason == fix::SessionDownReason::Refused);
}

// (11) The venue's own reject path (MsgSeqNum too low on Logon) reproduced
// over the wire: a stale session reconnects without restoring the sequence
// counters the acceptor still expects, so the reply is an explicit Logout
// naming the reason, not a Logon reply.
void test_session_down_reports_logon_rejected_with_reason()
{
  std::printf("test_session_down_reports_logon_rejected_with_reason\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));
  c.tcp.close();  // hard disconnect, no Logout: the venue keeps its session state

  fix::FixInitiatorConfig cfg2 = Client::defaults();
  cfg2.resetSeqNumOnLogon = false;  // reconnect without restoring the venue's expected seq
  Client c2(cfg2);
  CHECK(c2.connect(port));
  CHECK(c2.initiator.connect(wallNs()));
  bool alive = true;
  CHECK(c2.pump(
      [&c2]
      { return c2.initiator.sessionDown().reason == fix::SessionDownReason::LogonRejected; },
      3000, &alive));
  const auto down = c2.initiator.sessionDown();
  CHECK(down.reason == fix::SessionDownReason::LogonRejected);
  CHECK(down.text.find("MsgSeqNum too low") != std::string::npos);
  CHECK(!alive);
  CHECK(!c2.initiator.loggedOn());

  gw->stop();
}

// (12) A session that was up and is deliberately closed: Lost, not one of the
// never-got-up reasons, and the text is the reason the caller gave.
void test_session_down_reports_lost_after_logout()
{
  std::printf("test_session_down_reports_lost_after_logout\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));
  CHECK(c.initiator.logout("operator requested", wallNs()));
  const auto down = c.initiator.sessionDown();
  CHECK(down.reason == fix::SessionDownReason::Lost);
  CHECK(down.text == "operator requested");
  CHECK(!c.initiator.loggedOn());

  c.tcp.close();
  gw->stop();
}

// (13) Silence from the counterparty past 1.2 * HeartBtInt twice over: our
// own TestRequest goes unanswered and the session ends. Driven entirely by
// the timestamps handed to onTick(), not by real elapsed time -- the test
// never sleeps through the two grace windows it needs.
void test_session_down_reports_heartbeat_missed()
{
  std::printf("test_session_down_reports_heartbeat_missed\n");
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  CHECK(port > 0);

  Client c;
  CHECK(c.logon(port));
  const int64_t hbNs =
      static_cast<int64_t>(c.initiator.negotiatedHeartBtIntSec()) * 1'000'000'000LL;
  int64_t now = wallNs();

  // We stop reading the socket from here on, so nothing the venue sends moves
  // the initiator's inbound clock -- exactly what missed heartbeats look like
  // from inside the endpoint.
  CHECK(c.initiator.onTick(now));   // well within HeartBtInt
  now += hbNs + hbNs / 5;           // 1.2 * HeartBtInt of inbound silence
  CHECK(c.initiator.onTick(now));   // our TestRequest goes out
  now += hbNs + hbNs / 5;           // TestRequest unanswered for another 1.2x
  CHECK(!c.initiator.onTick(now));  // session declared dead

  const auto down = c.initiator.sessionDown();
  CHECK(down.reason == fix::SessionDownReason::HeartbeatMissed);
  CHECK(!c.initiator.loggedOn());

  c.tcp.close();
  gw->stop();
}

}  // namespace

TEST(FixInitiator, AgainstVenueAcceptor)
{
  test_logon_order_report_logout();
  test_outbound_round_trip_through_venue_decoder();
  test_inbound_round_trip_from_venue_encoder();
  test_outbound_gap_served_with_possdup_replay();
  test_inbound_gap_requests_resend_and_applies_once();
  test_reconnect_continues_sequence_through_sidecar();
  test_cancel_and_replace_round_trip();
  test_submit_to_wire_latency();
  test_session_down_reports_connecting_before_logon_reply();
  test_session_down_reports_refused_when_socket_is_unreachable();
  test_session_down_reports_logon_rejected_with_reason();
  test_session_down_reports_lost_after_logout();
  test_session_down_reports_heartbeat_missed();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

namespace
{
// Numbers (11) of the reports of one kind, in the order they were delivered.
std::vector<uint64_t> reported(const Client& c, fix::ExecType type)
{
  std::vector<uint64_t> ids;
  for (const auto& r : c.reports)
  {
    if (const auto* e = std::get_if<fix::ExecutionReport>(&r); e != nullptr && e->execType == type)
    {
      ids.push_back(e->clOrdId);
    }
  }
  return ids;
}

// An order of another account, straight into the engine.
void submitAs(Venue& v, uint64_t account, const fix::NewOrderRequest& o)
{
  auto cmd = FixCodec::decode(SymbolScales{}, fix::ClientCodec::encode(o));
  ASSERT_TRUE(cmd.has_value());
  auto* n = std::get_if<NewOrder>(&*cmd);
  ASSERT_NE(n, nullptr);
  n->accountId = account;
  v.submit(*cmd);
}

// Reads frames past the session until one with this MsgType comes, and loses it.
bool loseInbound(Client& c, const std::string& msgType)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline)
  {
    std::string msg;
    const auto s = c.tcp.read(msg);
    if (s == fix::FixTcpClient::Status::Closed)
    {
      return false;
    }
    if (s == fix::FixTcpClient::Status::Frame)
    {
      if (lrvx::fix::parseFields(msg)[35] == msgType)
      {
        return true;
      }
      c.initiator.onFrame(msg, wallNs());
    }
  }
  return false;
}

// The connection broke: reconnect without 141=Y and carry on with the counters.
bool reconnectContinuing(Client& c, int port)
{
  c.tcp.close();
  c.initiator.disconnected("connection closed", wallNs());
  c.initiator.restore(c.initiator.seqState());
  return c.logon(port);
}
}  // namespace

// One message lost each way by the same break. Both sides open the new session
// with a hole and ask for a resend above it.
TEST(FixInitiatorAgainstVenue, OneMessageLostEachWayHealsAfterAReconnect)
{
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  Client c;
  ASSERT_TRUE(c.logon(port));
  ASSERT_TRUE(c.initiator.submit(order(1, Side::SELL, "100", "5"), wallNs()));
  ASSERT_TRUE(c.pump([&c]
                     { return c.execReports() >= 1; }));

  c.dropOutbound = 1;
  ASSERT_TRUE(c.initiator.submit(order(2, Side::SELL, "101", "5"), wallNs()));
  submitAs(v, 2, order(77, Side::BUY, "100", "5"));  // fills order 1
  ASSERT_TRUE(loseInbound(c, "8"));
  ASSERT_EQ(c.execReports(), 1u);

  const size_t from = c.sent.size();
  ASSERT_TRUE(reconnectContinuing(c, port));
  bool alive = true;
  EXPECT_TRUE(c.pump(
      [&c]
      {
        return !reported(c, fix::ExecType::Trade).empty() &&
               reported(c, fix::ExecType::New).size() >= 2;
      },
      6000, &alive));
  EXPECT_TRUE(alive);
  EXPECT_EQ(reported(c, fix::ExecType::Trade), (std::vector<uint64_t>{1}));
  EXPECT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 2}));

  // Both holes were real: we asked for ours and answered theirs.
  size_t asked = 0;
  size_t replayed = 0;
  for (size_t i = from; i < c.sent.size(); ++i)
  {
    auto f = lrvx::fix::parseFields(c.sent[i]);
    asked += f[35] == "2" ? 1u : 0u;
    replayed += f[35] == "D" && f[11] == "2" && f[43] == "Y" ? 1u : 0u;
  }
  EXPECT_EQ(asked, 1u);
  EXPECT_GE(replayed, 1u);

  // The session is whole in both directions.
  ASSERT_TRUE(c.initiator.submit(order(3, Side::SELL, "102", "5"), wallNs()));
  EXPECT_TRUE(c.pump([&c]
                     { return reported(c, fix::ExecType::New).size() >= 3; },
                     4000, &alive));
  EXPECT_TRUE(alive);
  EXPECT_TRUE(c.initiator.loggedOn());
  EXPECT_EQ(reported(c, fix::ExecType::Trade), (std::vector<uint64_t>{1}));
  EXPECT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 2, 3}));

  c.tcp.close();
  gw->stop();
}

// The same two losses with the connection still up.
TEST(FixInitiatorAgainstVenue, OneMessageLostEachWayHealsOnALiveConnection)
{
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  Client c;
  ASSERT_TRUE(c.logon(port));
  ASSERT_TRUE(c.initiator.submit(order(1, Side::SELL, "100", "5"), wallNs()));
  ASSERT_TRUE(loseInbound(c, "8"));
  c.dropOutbound = 1;
  ASSERT_TRUE(c.initiator.submit(order(2, Side::SELL, "101", "5"), wallNs()));
  // Above their hole: the request it earns is itself above ours.
  ASSERT_TRUE(c.initiator.submit(order(3, Side::SELL, "102", "5"), wallNs()));

  bool alive = true;
  EXPECT_TRUE(c.pump([&c]
                     { return reported(c, fix::ExecType::New).size() >= 3; },
                     6000, &alive));
  EXPECT_TRUE(alive);
  EXPECT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 2, 3}));

  ASSERT_TRUE(c.initiator.submit(order(4, Side::SELL, "103", "5"), wallNs()));
  EXPECT_TRUE(c.pump([&c]
                     { return reported(c, fix::ExecType::New).size() >= 4; },
                     4000, &alive));
  EXPECT_TRUE(alive);
  EXPECT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 2, 3, 4}));

  c.tcp.close();
  gw->stop();
}

// The acceptor alone, against messages written by hand: a ResendRequest above
// its hole is served at once and does not count as received.
TEST(FixInitiatorAgainstVenue, AcceptorServesAResendRequestAboveItsHole)
{
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  fix::FixTcpClient tcp;
  ASSERT_TRUE(tcp.connect("127.0.0.1", static_cast<uint16_t>(port), 50));
  const auto now52 = []
  { return fix::sendingTime(wallNs()); };
  const auto admin = [&](const char* type, uint64_t seq,
                         const std::vector<std::pair<int, std::string>>& fields, bool possDup = false)
  {
    return tcp.send(fix::encodeAdmin(type, seq, "CLIENT", "VENUE", now52(), fields, possDup,
                                     possDup ? now52() : std::string{}));
  };
  const auto newOrder = [&](uint64_t id, uint64_t seq, bool possDup = false)
  {
    return tcp.send(fix::ClientCodec::encodeSequenced(order(id, Side::SELL, "100", "5"), seq, "CLIENT",
                                                      "VENUE", now52(), possDup,
                                                      possDup ? now52() : std::string{}));
  };
  std::vector<fix::Fields> got;
  const auto has = [&got](auto pred)
  { return std::any_of(got.begin(), got.end(), pred); };
  const auto readUntil = [&](auto pred)
  {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!has(pred) && std::chrono::steady_clock::now() < deadline)
    {
      std::string msg;
      const auto s = tcp.read(msg);
      if (s == fix::FixTcpClient::Status::Closed)
      {
        break;
      }
      if (s == fix::FixTcpClient::Status::Frame)
      {
        got.push_back(fix::parseFields(msg));
      }
    }
    return has(pred);
  };
  const auto acceptedOrder = [](const char* id)
  {
    return [id](fix::Fields f)
    { return f[35] == "8" && f[150] == "0" && f[11] == id && f[43] != "Y"; };
  };
  const auto replayOfFirst = [](fix::Fields f)
  { return f[35] == "8" && f[11] == "1" && f[34] == "2" && f[43] == "Y" && f.count(122) != 0; };

  ASSERT_TRUE(admin("A", 1, {{98, "0"}, {108, "30"}, {141, "Y"}}));
  ASSERT_TRUE(newOrder(1, 2));
  ASSERT_TRUE(readUntil(acceptedOrder("1")));

  // Number 3 is missing; the request comes at 4.
  got.clear();
  ASSERT_TRUE(admin("2", 4, {{7, "2"}, {16, "2"}}));
  EXPECT_TRUE(readUntil(replayOfFirst));
  EXPECT_TRUE(readUntil([](fix::Fields f)
                        { return f[35] == "2" && f[7] == "3"; }));

  // Asked again, still above the hole: served again.
  got.clear();
  ASSERT_TRUE(admin("2", 5, {{7, "2"}, {16, "2"}}));
  EXPECT_TRUE(readUntil(replayOfFirst));
  // Its own request is not repeated inside one HeartBtInt.
  EXPECT_FALSE(has([](fix::Fields f)
                   { return f[35] == "2"; }));

  // The acceptor still waits for 3: it takes the replay, a GapFill over the two
  // requests, and then the next order.
  got.clear();
  ASSERT_TRUE(newOrder(2, 3, /*possDup*/ true));
  EXPECT_TRUE(readUntil(acceptedOrder("2")));
  ASSERT_TRUE(admin("4", 4, {{123, "Y"}, {36, "6"}}, /*possDup*/ true));
  ASSERT_TRUE(newOrder(3, 6));
  EXPECT_TRUE(readUntil(acceptedOrder("3")));

  tcp.close();
  gw->stop();
}

// submit() said false, so the venue never has the order: not when it asks for the
// missing number, and not after a reconnect that continues the numbering.
TEST(FixInitiatorAgainstVenue, AnOrderThatWasNotSentNeverReachesTheVenue)
{
  for (const bool reconnect : {false, true})
  {
    SCOPED_TRACE(reconnect ? "after a reconnect" : "on the same connection");
    Venue v;
    auto gw = v.gateway(1);
    const int port = gw->start(0, v.handler());
    ASSERT_GT(port, 0);

    Client c;
    ASSERT_TRUE(c.logon(port));
    ASSERT_TRUE(c.initiator.submit(order(1, Side::SELL, "100", "5"), wallNs()));
    ASSERT_TRUE(c.pump([&c]
                       { return c.execReports() >= 1; }));
    c.failOutbound = 1;
    EXPECT_FALSE(c.initiator.submit(order(2, Side::SELL, "101", "5"), wallNs()));
    EXPECT_TRUE(c.initiator.loggedOn());
    if (reconnect)
    {
      ASSERT_TRUE(reconnectContinuing(c, port));
    }
    ASSERT_TRUE(c.initiator.submit(order(3, Side::SELL, "102", "5"), wallNs()));

    bool alive = true;
    EXPECT_TRUE(c.pump([&c]
                       { return c.execReports() >= 2; },
                       6000, &alive));
    EXPECT_TRUE(alive);
    EXPECT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 3}));

    // So it is safe to send it again.
    ASSERT_TRUE(c.initiator.submit(order(2, Side::SELL, "101", "5"), wallNs()));
    EXPECT_TRUE(c.pump([&c]
                       { return c.execReports() >= 3; },
                       4000, &alive));
    EXPECT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 3, 2}));

    c.tcp.close();
    gw->stop();
  }
}

// A fill the venue sent before it read our Logout is delivered, and the venue's
// answer leaves the reason and the text ours.
TEST(FixInitiatorAgainstVenue, AFillOnItsWayDuringOurLogoutIsDelivered)
{
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  Client c;
  ASSERT_TRUE(c.logon(port));
  ASSERT_TRUE(c.initiator.submit(order(1, Side::SELL, "100", "5"), wallNs()));
  ASSERT_TRUE(c.pump([&c]
                     { return c.execReports() >= 1; }));
  submitAs(v, 2, order(77, Side::BUY, "100", "5"));
  ASSERT_TRUE(c.initiator.logout("end of day", wallNs()));
  EXPECT_FALSE(c.initiator.loggedOn());

  bool alive = true;
  c.pump([]
         { return false; }, 5000, &alive);
  EXPECT_FALSE(alive);
  EXPECT_EQ(reported(c, fix::ExecType::Trade), (std::vector<uint64_t>{1}));
  EXPECT_EQ(c.initiator.sessionDown().reason, fix::SessionDownReason::Lost);
  EXPECT_EQ(c.initiator.sessionDown().text, "end of day");

  c.tcp.close();
  gw->stop();
}

// ExecType is Trade for every fill. Only 39 says which one was the last, and a
// client that keeps its working orders goes by it.
TEST(FixInitiatorAgainstVenue, TheLastFillCarriesTheFinalStatus)
{
  Venue v;
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);

  Client c;
  ASSERT_TRUE(c.logon(port));
  ASSERT_TRUE(c.initiator.submit(order(1, Side::SELL, "100", "5"), wallNs()));
  ASSERT_TRUE(c.pump([&c]
                     { return c.execReports() >= 1; }));

  submitAs(v, 2, order(77, Side::BUY, "100", "2"));
  submitAs(v, 2, order(78, Side::BUY, "100", "3"));
  ASSERT_TRUE(c.pump([&c]
                     { return reported(c, fix::ExecType::Trade).size() >= 2; }));
  std::vector<std::string> statuses;
  for (const auto& r : c.reports)
  {
    if (const auto* e = std::get_if<fix::ExecutionReport>(&r);
        e != nullptr && e->execType == fix::ExecType::Trade)
    {
      statuses.push_back(e->ordStatus);
    }
  }
  EXPECT_EQ(statuses, (std::vector<std::string>{"1", "2"}));

  c.tcp.close();
  gw->stop();
}

namespace
{
// Order 1, sent through the executor, over a session the initiator also uses.
struct ExecutorAtVenue
{
  Venue v;
  std::unique_ptr<TcpGateway> gw{v.gateway(1)};
  Client c;
  fix::FixRoutableExecutor exec{c.initiator};
  std::vector<std::optional<OrderId>> about;  // what the executor says of each report
  uint64_t lastProbe{1000};

  ExecutorAtVenue()
  {
    c.initiator.setReportHandler(
        [this](const fix::InboundReport& r)
        {
          c.reports.push_back(r);
          about.push_back(exec.onReport(r));
        });
    EXPECT_TRUE(c.logon(gw->start(0, v.handler())));
    EXPECT_TRUE(exec.submit(SYM, Side::SELL, px(100), qty(5), 1));
  }

  ~ExecutorAtVenue()
  {
    c.tcp.close();
    gw->stop();
  }

  // The working orders of the executor once every report so far has come: the
  // venue answers in turn, so the answer to an order sent now is the last one.
  size_t working()
  {
    const uint64_t probe = ++lastProbe;
    EXPECT_TRUE(c.initiator.submit(order(probe, Side::SELL, "140", "1"), wallNs()));
    EXPECT_TRUE(c.pump(
        [&]
        {
          const auto taken = reported(c, fix::ExecType::New);
          return !taken.empty() && taken.back() == probe;
        }));
    return exec.liveOrderCount();
  }

  // 39 of every report about order 1, by the venue's number.
  std::string statuses() const
  {
    std::string out;
    for (size_t i = 0; i < c.reports.size(); ++i)
    {
      if (const auto* e = std::get_if<fix::ExecutionReport>(&c.reports[i]); e != nullptr)
      {
        EXPECT_EQ(about.at(i) == OrderId{1}, e->orderId == 1);
        out += e->orderId == 1 ? e->ordStatus : "";
      }
    }
    return out;
  }

  // What it refused, all of it about order 1: 434 and 102.
  std::string refusals() const
  {
    std::string out;
    for (size_t i = 0; i < c.reports.size(); ++i)
    {
      if (const auto* no = std::get_if<fix::CancelReject>(&c.reports[i]); no != nullptr)
      {
        EXPECT_EQ(about.at(i), 1u);
        out += std::to_string(no->responseTo) + ":" + std::to_string(no->reason) + " ";
      }
    }
    return out;
  }
};

using Step = std::function<void(ExecutorAtVenue&)>;

Step replaceAs(uint64_t orig, uint64_t id, const char* price, const char* quantity)
{
  return [=](ExecutorAtVenue& a)
  {
    const fix::NewOrderRequest to = order(id, Side::SELL, price, quantity);
    fix::CancelReplaceRequest r;
    r.origClOrdId = orig;
    r.clOrdId = id;
    r.symbol = SYM;
    r.side = Side::SELL;
    r.price = to.price;
    r.quantity = to.quantity;
    EXPECT_TRUE(a.c.initiator.replace(r, wallNs()));
  };
}

Step cancelAs(uint64_t orig, uint64_t id)
{
  return [=](ExecutorAtVenue& a)
  {
    fix::CancelRequest r;
    r.origClOrdId = orig;
    r.clOrdId = id;
    r.symbol = SYM;
    r.side = Side::SELL;
    EXPECT_TRUE(a.c.initiator.cancel(r, wallNs()));
  };
}

Step buy(uint64_t id, const char* price, const char* quantity)
{
  return [=](ExecutorAtVenue& a)
  { submitAs(a.v, 2, order(id, Side::BUY, price, quantity)); };
}
}  // namespace

TEST(FixInitiatorAgainstVenue, TheExecutorHasAnOrderUntilItEndsWhateverItIsCalled)
{
  struct Case
  {
    const char* name;
    std::vector<Step> steps;  // the last one ends the order
    const char* statuses;
  };
  const Step asTwo = replaceAs(1, 2, "101", "5");
  const Step execReplace = [](ExecutorAtVenue& a)
  { EXPECT_TRUE(a.exec.replace(1, px(102).raw(), qty(4).raw())); };
  const Step execCancel = [](ExecutorAtVenue& a)
  { EXPECT_TRUE(a.exec.cancel(1)); };
  const Case cases[] = {
      {"never replaced, a cancel with a number of its own", {cancelAs(1, 900)}, "04"},
      {"a cancel with a number of its own", {asTwo, cancelAs(2, 900)}, "054"},
      {"a cancel by the first number", {asTwo, cancelAs(1, 900)}, "054"},
      {"a cancel through the executor", {asTwo, execCancel}, "054"},
      {"a replace and a cancel through the executor", {asTwo, execReplace, execCancel}, "0554"},
      {"replaced twice", {asTwo, replaceAs(2, 3, "102", "5"), cancelAs(3, 900)}, "0554"},
      {"fills", {asTwo, buy(77, "101", "2"), buy(78, "101", "3")}, "0512"},
      {"a first replace that fills whole at once", {buy(77, "99", "5"), replaceAs(1, 2, "99", "5")}, "025"},
      {"a second replace that fills whole at once",
       {asTwo, buy(77, "99", "5"), replaceAs(2, 3, "99", "5")},
       "0525"},
      {"a replace that fills in part at once",
       {buy(77, "99", "2"), replaceAs(1, 2, "99", "5"), buy(78, "99", "3")},
       "0152"},
      {"a first replace to no more than is filled",
       {buy(77, "100", "2"), replaceAs(1, 2, "100", "2")},
       "014"},
      {"a second replace to no more than is filled",
       {asTwo, buy(77, "101", "2"), replaceAs(2, 3, "101", "1")},
       "0514"},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    ExecutorAtVenue a;
    EXPECT_EQ(a.working(), 1u);
    for (size_t i = 0; i < c.steps.size(); ++i)
    {
      SCOPED_TRACE("step " + std::to_string(i + 1));
      c.steps[i](a);
      EXPECT_EQ(a.working(), i + 1 < c.steps.size() ? 1u : 0u);
    }
    EXPECT_EQ(a.statuses(), c.statuses);
  }
}

// Requests that do not wait for the answers to those before them.
TEST(FixInitiatorAgainstVenue, ARequestOfTheExecutorFindsTheOrderBehindAReplaceOnItsWay)
{
  struct Case
  {
    const char* name;
    std::function<void(fix::FixRoutableExecutor&)> play;
    size_t working;
    const char* statuses;
    const char* refusals;
  };
  const auto to = [](fix::FixRoutableExecutor& e, int64_t price, int64_t quantity)
  { EXPECT_TRUE(e.replace(1, px(price).raw(), qty(quantity).raw())); };
  const auto cancel = [](fix::FixRoutableExecutor& e)
  { EXPECT_TRUE(e.cancel(1)); };
  const Case cases[] = {
      {"a cancel behind a replace",
       [&](auto& e)
       { to(e, 102, 4); cancel(e); },
       0, "054", ""},
      {"a cancel behind three replaces",
       [&](auto& e)
       { to(e, 102, 4); to(e, 103, 3); to(e, 104, 2); cancel(e); },
       0, "05554", ""},
      {"two cancels",
       [&](auto& e)
       { cancel(e); cancel(e); },
       0, "04", "1:1 "},
      {"a cancel behind a refused replace",
       [&](auto& e)
       { to(e, 160, 4); cancel(e); },
       0, "04", "2:99 1:1 "},
      {"a cancel behind two refused replaces",
       [&](auto& e)
       { to(e, 160, 4); to(e, 102, 4); cancel(e); },
       0, "04", "2:99 2:1 1:1 "},
      {"a replace behind a refused one",
       [&](auto& e)
       { to(e, 160, 4); to(e, 102, 4); },
       1, "0", "2:99 2:1 "},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    ExecutorAtVenue a;
    EXPECT_EQ(a.working(), 1u);
    c.play(a.exec);
    a.working();  // a cancel that is sent again goes out after this probe
    EXPECT_EQ(a.working(), c.working);
    EXPECT_EQ(a.statuses(), c.statuses);
    EXPECT_EQ(a.refusals(), c.refusals);
    if (c.working != 0)
    {
      // By now it is known what the order is called.
      cancel(a.exec);
      EXPECT_EQ(a.working(), 0u);
      EXPECT_EQ(a.statuses(), "04");
    }
  }
}

// ---- instruments with scales of their own ------------------------------------

namespace
{
constexpr int64_t kLargest = std::numeric_limits<int64_t>::max();

// Price and quantity scales of instruments 1, 2, 3 and so on.
constexpr std::pair<int64_t, int64_t> kScalePairs[] = {
    {1'000'000'000'000, 10'000},
    {100'000'000, 100'000'000},
    {10'000, 10'000'000'000},
    {1, 1},
    {1'000'000'000'000'000, 100},
    {1'000'000'000'000'000'000, 1'000'000'000'000'000'000},
};
constexpr SymbolId kInstruments = static_cast<SymbolId>(std::size(kScalePairs));

SymbolConfig scaled(SymbolId id, int64_t priceScale, int64_t qtyScale)
{
  SymbolConfig c;
  c.id = id;
  c.priceScale = priceScale;
  c.qtyScale = qtyScale;
  c.baseAsset = static_cast<AssetId>(100 + id);
  return c;
}

// The same table as each end has it.
struct Scales
{
  SymbolScales venue;
  fix::InstrumentScales client;

  Scales()
  {
    SymbolId id = 0;
    for (const auto& [price, qty] : kScalePairs)
    {
      ++id;
      venue.add(scaled(id, price, qty));
      client[id] = {price, qty};
    }
  }
};

// Raws of every length. The first are the largest and the next the smallest,
// enough of each for every field of every instrument.
struct Raws
{
  std::mt19937_64 rng{20'270'101};
  int given{0};

  int64_t next()
  {
    ++given;
    if (given <= 120)
    {
      return given <= 60 ? kLargest : 1;
    }
    return std::max<int64_t>(1, static_cast<int64_t>((rng() >> 1) >> (rng() % 63)));
  }
  Price price() { return Price::fromRaw(next()); }
  Quantity quantity() { return Quantity::fromRaw(next()); }
};

fix::NewOrderRequest randomOrder(SymbolId symbol, uint64_t id, Raws& raws)
{
  fix::NewOrderRequest o;
  o.clOrdId = id;
  o.symbol = symbol;
  o.type = OrderType::STOP_LIMIT;
  o.price = raws.price();
  o.triggerPrice = raws.price();
  o.quantity = raws.quantity();
  o.visibleQuantity = raws.quantity();
  return o;
}

fix::CancelReplaceRequest randomReplace(SymbolId symbol, uint64_t id, Raws& raws)
{
  fix::CancelReplaceRequest r;
  r.origClOrdId = 1;
  r.clOrdId = id;
  r.symbol = symbol;
  r.price = raws.price();
  r.quantity = raws.quantity();
  return r;
}

void expectSameRaws(const fix::NewOrderRequest& sent, const std::optional<InboundCommand>& got)
{
  ASSERT_TRUE(got.has_value());
  const auto* n = std::get_if<NewOrder>(&*got);
  ASSERT_NE(n, nullptr);
  EXPECT_EQ(n->symbol, sent.symbol);
  EXPECT_EQ(n->price.raw(), sent.price.raw());
  EXPECT_EQ(n->triggerPrice.raw(), sent.triggerPrice.raw());
  EXPECT_EQ(n->quantity.raw(), sent.quantity.raw());
  EXPECT_EQ(n->visibleQuantity.raw(), sent.visibleQuantity.raw());
}

void expectSameRaws(const fix::CancelReplaceRequest& sent, const std::optional<InboundCommand>& got)
{
  ASSERT_TRUE(got.has_value());
  const auto* m = std::get_if<ModifyOrder>(&*got);
  ASSERT_NE(m, nullptr);
  EXPECT_EQ(m->symbol, sent.symbol);
  EXPECT_EQ(m->newPrice.raw(), sent.price.raw());
  EXPECT_EQ(m->newQty.raw(), sent.quantity.raw());
}

// What the client gets for an event of the venue.
fix::ExecutionReport received(const Scales& scales, const OutboundEvent& event)
{
  const auto r = fix::ClientCodec::decode(
      FixCodec::encode(scales.venue, event, 2, "VENUE", "CLIENT", fix::sendingTime(0)), scales.client);
  return std::get<fix::ExecutionReport>(r.value());
}
}  // namespace

TEST(FixInitiatorAgainstVenue, TheVenueReadsTheRawsThatTheClientSent)
{
  const Scales scales;
  fix::FixInitiatorConfig config = Client::defaults();
  config.scales = scales.client;
  config.resendLogCapacity = 1'000'000;
  fix::FixInitiator client{config};
  std::vector<std::string> sent;
  client.setSend([&sent](const std::string& m)
                 {
                   sent.push_back(m);
                   return true; });
  client.connect(0);
  const auto admin = [](const char* type, uint64_t seq, const std::vector<std::pair<int, std::string>>& fields)
  { return fix::encodeAdmin(type, seq, "VENUE", "CLIENT", fix::sendingTime(0), fields); };
  client.onFrame(admin("A", 1, {{108, "10"}, {141, "Y"}}), 0);
  ASSERT_TRUE(client.loggedOn());

  Raws raws;
  std::vector<fix::NewOrderRequest> orders;
  std::vector<fix::CancelReplaceRequest> replaces;
  const size_t first = sent.size();
  for (int i = 0; i < 500; ++i)
  {
    for (SymbolId symbol = 1; symbol <= kInstruments; ++symbol)
    {
      orders.push_back(randomOrder(symbol, sent.size() + 100, raws));
      ASSERT_TRUE(client.submit(orders.back(), 0));
      replaces.push_back(randomReplace(symbol, sent.size() + 100, raws));
      ASSERT_TRUE(client.replace(replaces.back(), 0));
    }
  }
  const auto check = [&](size_t from)
  {
    for (size_t i = 0; i < orders.size() && !testing::Test::HasFailure(); ++i)
    {
      SCOPED_TRACE(sent[from + 2 * i]);
      SCOPED_TRACE(sent[from + 2 * i + 1]);
      expectSameRaws(orders[i], FixCodec::decode(scales.venue, sent[from + 2 * i]));
      expectSameRaws(replaces[i], FixCodec::decode(scales.venue, sent[from + 2 * i + 1]));
    }
  };
  ASSERT_EQ(sent.size(), first + 2 * orders.size());
  check(first);

  const size_t replay = sent.size();
  client.onFrame(admin("2", 2, {{7, "2"}, {16, "0"}}), 0);
  ASSERT_EQ(sent.size(), replay + 2 * orders.size());
  EXPECT_EQ(fix::parseFields(sent[replay])[43], "Y");
  check(replay);
}

TEST(FixInitiatorAgainstVenue, TheClientReadsTheRawsThatTheVenueReported)
{
  const Scales scales;
  const std::vector<int> nothing;
  Raws raws;
  for (int i = 0; i < 500; ++i)
  {
    for (SymbolId symbol = 1; symbol <= kInstruments; ++symbol)
    {
      SCOPED_TRACE(symbol);
      OrderAccepted accepted;
      accepted.id = 5;
      accepted.symbol = symbol;
      accepted.price = raws.price();
      accepted.leavesQty = raws.quantity();
      const auto a = received(scales, accepted);
      EXPECT_EQ(a.price.raw(), accepted.price.raw());
      EXPECT_EQ(a.leavesQty.raw(), accepted.leavesQty.raw());
      EXPECT_EQ(a.unread, nothing);

      OrderExecuted executed;
      executed.id = 5;
      executed.symbol = symbol;
      executed.lastQty = raws.quantity();
      executed.lastPx = raws.price();
      executed.leavesQty = raws.quantity();
      const auto x = received(scales, executed);
      EXPECT_EQ(x.lastQty.raw(), executed.lastQty.raw());
      EXPECT_EQ(x.lastPx.raw(), executed.lastPx.raw());
      EXPECT_EQ(x.avgPx.raw(), executed.lastPx.raw());
      EXPECT_EQ(x.leavesQty.raw(), executed.leavesQty.raw());
      EXPECT_EQ(x.unread, nothing);

      FillHeld held;
      held.takerId = 5;
      held.symbol = symbol;
      held.qty = raws.quantity();
      held.price = raws.price();
      const auto h = received(scales, held);
      EXPECT_EQ(h.lastQty.raw(), held.qty.raw());
      EXPECT_EQ(h.lastPx.raw(), held.price.raw());
      EXPECT_EQ(h.unread, nothing);

      FillRejected busted;
      busted.takerId = 5;
      busted.symbol = symbol;
      busted.qty = raws.quantity();
      busted.price = raws.price();
      const auto b = received(scales, busted);
      EXPECT_EQ(b.lastQty.raw(), busted.qty.raw());
      EXPECT_EQ(b.lastPx.raw(), busted.price.raw());
      EXPECT_EQ(b.unread, nothing);
      ASSERT_FALSE(HasFailure());
    }
  }
}

namespace
{
// An instrument that trades at 0.0000123 with twelve digits after the point,
// and four in a quantity.
SymbolConfig cheapCoin()
{
  SymbolConfig c = scaled(SYM, 1'000'000'000'000, 10'000);
  c.tickSize = Price::fromRaw(1);
  c.minPrice = Price::fromRaw(12'340'000);
  c.maxPrice = Price::fromRaw(12'350'000);
  return c;
}

fix::FixInitiatorConfig cheapCoinClient()
{
  fix::FixInitiatorConfig c = Client::defaults();
  c.scales[SYM] = {1'000'000'000'000, 10'000};
  return c;
}

fix::NewOrderRequest rawOrder(uint64_t id, Side side, int64_t price, int64_t quantity)
{
  fix::NewOrderRequest o;
  o.clOrdId = id;
  o.symbol = SYM;
  o.side = side;
  o.price = Price::fromRaw(price);
  o.quantity = Quantity::fromRaw(quantity);
  return o;
}

const fix::ExecutionReport* lastOf(const Client& c, fix::ExecType type)
{
  const fix::ExecutionReport* found = nullptr;
  for (const auto& r : c.reports)
  {
    if (const auto* e = std::get_if<fix::ExecutionReport>(&r); e != nullptr && e->execType == type)
    {
      found = e;
    }
  }
  return found;
}
}  // namespace

// A session over a socket, with a message lost each way: what is replayed has
// the same raws too.
TEST(FixInitiatorAgainstVenue, ASessionWithAnInstrumentOfTwelveDigitsKeepsItsRaws)
{
  Venue v{cheapCoin()};
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);
  Client c{cheapCoinClient()};
  ASSERT_TRUE(c.logon(port));

  c.dropOutbound = 1;
  ASSERT_TRUE(c.initiator.submit(rawOrder(1, Side::SELL, 12'345'678, 50'001), wallNs()));
  ASSERT_TRUE(c.initiator.submit(rawOrder(2, Side::SELL, 12'345'679, 7), wallNs()));
  ASSERT_TRUE(c.pump([&c]
                     { return reported(c, fix::ExecType::New).size() >= 2; },
                     6000));
  ASSERT_EQ(reported(c, fix::ExecType::New), (std::vector<uint64_t>{1, 2}));
  EXPECT_EQ(c.execAt(0)->price.raw(), 12'345'678);
  EXPECT_EQ(c.execAt(0)->leavesQty.raw(), 50'001);
  EXPECT_EQ(c.execAt(1)->price.raw(), 12'345'679);
  EXPECT_EQ(c.execAt(1)->leavesQty.raw(), 7);

  NewOrder taker;
  taker.id = 77;
  taker.clientOrderId = 77;
  taker.symbol = SYM;
  taker.side = Side::BUY;
  taker.type = OrderType::LIMIT;
  taker.price = Price::fromRaw(12'345'678);
  taker.quantity = Quantity::fromRaw(20'003);
  taker.accountId = 2;
  v.submit(InboundCommand{taker});
  ASSERT_TRUE(loseInbound(c, "8"));
  ASSERT_TRUE(c.initiator.submit(rawOrder(3, Side::SELL, 12'345'680, 1), wallNs()));
  ASSERT_TRUE(c.pump([&c]
                     { return reported(c, fix::ExecType::New).size() >= 3; },
                     6000));
  ASSERT_EQ(reported(c, fix::ExecType::Trade), (std::vector<uint64_t>{1}));
  const fix::ExecutionReport* fill = lastOf(c, fix::ExecType::Trade);
  EXPECT_EQ(fill->lastPx.raw(), 12'345'678);
  EXPECT_EQ(fill->avgPx.raw(), 12'345'678);
  EXPECT_EQ(fill->lastQty.raw(), 20'003);
  EXPECT_EQ(fill->leavesQty.raw(), 29'998);
  EXPECT_EQ(fill->unread, std::vector<int>{});

  c.tcp.close();
  gw->stop();
}

TEST(FixInitiatorAgainstVenue, TheAnswersToAReplaceAndACancelAreAtTheScaleOfTheInstrument)
{
  Venue v{cheapCoin()};
  auto gw = v.gateway(1);
  const int port = gw->start(0, v.handler());
  ASSERT_GT(port, 0);
  Client c{cheapCoinClient()};
  ASSERT_TRUE(c.logon(port));

  ASSERT_TRUE(c.initiator.submit(rawOrder(1, Side::SELL, 12'345'678, 50'001), wallNs()));
  const fix::NewOrderRequest to = rawOrder(2, Side::SELL, 12'346'000, 40'002);
  fix::CancelReplaceRequest r;
  r.origClOrdId = 1;
  r.clOrdId = 2;
  r.symbol = SYM;
  r.side = Side::SELL;
  r.price = to.price;
  r.quantity = to.quantity;
  ASSERT_TRUE(c.initiator.replace(r, wallNs()));
  fix::CancelRequest cancel;
  cancel.origClOrdId = 2;
  cancel.clOrdId = 3;
  cancel.symbol = SYM;
  cancel.side = Side::SELL;
  ASSERT_TRUE(c.initiator.cancel(cancel, wallNs()));
  ASSERT_TRUE(c.pump([&c]
                     { return lastOf(c, fix::ExecType::Canceled) != nullptr; },
                     6000));

  const fix::ExecutionReport* replaced = lastOf(c, fix::ExecType::Replaced);
  ASSERT_NE(replaced, nullptr);
  EXPECT_EQ(replaced->price.raw(), 12'346'000);
  EXPECT_EQ(replaced->leavesQty.raw(), 40'002);
  EXPECT_EQ(replaced->unread, std::vector<int>{});
  const fix::ExecutionReport* canceled = lastOf(c, fix::ExecType::Canceled);
  EXPECT_EQ(canceled->leavesQty.raw(), 40'002);
  EXPECT_EQ(canceled->unread, std::vector<int>{});

  c.tcp.close();
  gw->stop();
}
