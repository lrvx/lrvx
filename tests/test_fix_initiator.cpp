/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The FIX initiator's session rules, driven from a scripted counterparty in
 * memory: no sockets, no venue module, so the rules are pinned where they are
 * decided rather than where they happen to show through. Only FixTcpSession,
 * which owns a socket, talks to a listener on the loopback. The paired test
 * against the venue's real acceptor lives in
 * venue/tests/test_venue_fix_initiator.cpp.
 */
#include "lrvx/connector/fix/fix_client_codec.h"
#include "lrvx/connector/fix/fix_executor.h"
#include "lrvx/connector/fix/fix_initiator.h"
#include "lrvx/connector/fix/fix_tcp_client.h"
#include "lrvx/connector/fix/fix_wire.h"
#include "lrvx/execution/order_router.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;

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

constexpr int64_t kSec = 1'000'000'000LL;

// A counterparty that exists only as a sequence number and an encoder. It is
// deliberately dumber than FixConnection: it lets a test send exactly the bytes
// it wants to send, including the ones a correct acceptor never would.
struct Peer
{
  uint64_t seq{1};
  std::string sender{"VENUE"};
  std::string target{"CLIENT"};

  std::string admin(const std::string& type,
                    const std::vector<std::pair<int, std::string>>& fields = {},
                    uint64_t seqOverride = 0, bool possDup = false)
  {
    const uint64_t s = seqOverride != 0 ? seqOverride : seq++;
    return fix::encodeAdmin(type, s, sender, target, fix::sendingTime(0), fields, possDup);
  }

  // A raw message of an arbitrary type, so a test can send a MsgType no
  // acceptor should be sending.
  std::string raw(const std::string& type, uint64_t seqOverride = 0)
  {
    const uint64_t s = seqOverride != 0 ? seqOverride : seq++;
    return fix::encodeAdmin(type, s, sender, target, fix::sendingTime(0));
  }

  std::string execReport(uint64_t orderId, const char* execType, const char* price,
                         uint64_t seqOverride = 0, bool possDup = false)
  {
    const uint64_t s = seqOverride != 0 ? seqOverride : seq++;
    std::string b = "35=8";
    b += fix::kSoh;
    fix::appendHeader(b, s, sender, target, fix::sendingTime(0), possDup,
                      possDup ? fix::sendingTime(0) : std::string{});
    auto add = [&b](int t, const std::string& v)
    { b += std::to_string(t) + "=" + v + fix::kSoh; };
    add(37, std::to_string(orderId));
    add(11, std::to_string(orderId));
    add(55, "1");
    add(54, "1");
    add(150, execType);
    add(39, "0");
    add(44, price);
    add(151, "5");
    return fix::frame(b);
  }
};

// The initiator under test plus a record of everything it wrote.
struct Harness
{
  fix::FixInitiator initiator;
  std::vector<std::string> sent;
  std::vector<std::string> unsent;  // refused by the transport
  std::vector<fix::InboundReport> reports;
  int failWrites{0};  // refuse this many of the next writes

  explicit Harness(fix::FixInitiatorConfig cfg = defaults()) : initiator(cfg)
  {
    initiator.setSend(
        [this](const std::string& m)
        {
          if (failWrites > 0)
          {
            --failWrites;
            unsent.push_back(m);
            return false;
          }
          sent.push_back(m);
          return true;
        });
    initiator.setReportHandler([this](const fix::InboundReport& r)
                               { reports.push_back(r); });
  }

  static fix::FixInitiatorConfig defaults()
  {
    fix::FixInitiatorConfig c;
    c.senderCompId = "CLIENT";
    c.targetCompId = "VENUE";
    c.heartBtIntSec = 10;
    return c;
  }

  // The last message of `type` the initiator wrote, as parsed fields.
  bool last(const std::string& type, fix::Fields& out) const
  {
    for (auto it = sent.rbegin(); it != sent.rend(); ++it)
    {
      fix::Fields f = fix::parseFields(*it);
      if (f[35] == type)
      {
        out = f;
        return true;
      }
    }
    return false;
  }

  size_t count(const std::string& type) const
  {
    size_t n = 0;
    for (const std::string& m : sent)
    {
      if (fix::parseFields(m)[35] == type)
      {
        ++n;
      }
    }
    return n;
  }

  // Log on against a compliant peer, so each test starts from a live session.
  void logon(Peer& p, int64_t nowNs = 0)
  {
    initiator.connect(nowNs);
    initiator.onFrame(p.admin("A", {{108, "10"}, {141, "Y"}}), nowNs);
  }
};

fix::NewOrderRequest order(uint64_t id, const char* price, const char* quantity)
{
  fix::NewOrderRequest o;
  o.clOrdId = id;
  o.symbol = 1;
  o.side = Side::BUY;
  o.type = OrderType::LIMIT;
  int64_t raw = 0;
  CHECK(decwire::parse(price, raw));
  o.price = Price::fromRaw(raw);
  CHECK(decwire::parse(quantity, raw));
  o.quantity = Quantity::fromRaw(raw);
  return o;
}

// (1) The outbound Logon carries what FIX 4.4 requires of one, and the reply's
// HeartBtInt wins over what we proposed.
void test_logon_fields_and_heartbeat_adoption()
{
  std::printf("test_logon_fields_and_heartbeat_adoption\n");
  Harness h;
  Peer p;
  CHECK(h.initiator.connect(0));

  fix::Fields f;
  CHECK(h.last("A", f));
  CHECK(f[8] == "FIX.4.4");
  CHECK(f[34] == "1");
  CHECK(f[49] == "CLIENT" && f[56] == "VENUE");
  CHECK(f.count(52) != 0);
  CHECK(f[98] == "0");
  CHECK(f[108] == "10");
  CHECK(f[141] == "Y");  // a fresh space by default
  CHECK(fix::checksumValid(h.sent.back()));
  CHECK(!h.initiator.loggedOn());

  // The acceptor answers with 1, not the 10 we asked for. Its number governs.
  h.initiator.onFrame(p.admin("A", {{108, "1"}, {141, "Y"}}), 0);
  CHECK(h.initiator.loggedOn());
  CHECK(h.initiator.negotiatedHeartBtIntSec() == 1);
  CHECK(h.initiator.seqState().expectedIn == 2);
  CHECK(h.initiator.seqState().nextOut == 2);

  // The cancel-on-disconnect tag rides on the Logon when the session asks for
  // it, and stays off the wire when it does not.
  fix::FixInitiatorConfig codCfg = Harness::defaults();
  codCfg.cancelOnDisconnect = true;
  Harness cod{codCfg};
  cod.initiator.connect(0);
  CHECK(cod.last("A", f) && f[20003] == "Y");
}

// (2) Liveness in both directions.
void test_heartbeat_and_testrequest()
{
  std::printf("test_heartbeat_and_testrequest\n");
  fix::FixInitiatorConfig cfg = Harness::defaults();
  cfg.heartBtIntSec = 1;
  Harness h{cfg};
  Peer p;
  h.logon(p);
  CHECK(h.initiator.negotiatedHeartBtIntSec() == 10);  // the peer's 108 in logon()

  // Their TestRequest comes back as a Heartbeat echoing 112, which is the only
  // answer that proves WHICH probe we answered.
  h.initiator.onFrame(p.admin("1", {{112, "probe-7"}}), 0);
  fix::Fields f;
  CHECK(h.last("0", f));
  CHECK(f[112] == "probe-7");

  // Outbound silence past HeartBtInt emits our own Heartbeat.
  const size_t before = h.count("0");
  CHECK(h.initiator.onTick(11 * kSec));
  CHECK(h.count("0") == before + 1);

  // Inbound silence past 1.2 intervals probes, and an unanswered probe ends
  // the session rather than leaving a half-open peer holding orders.
  CHECK(h.initiator.onTick(30 * kSec));
  CHECK(h.count("1") == 1);
  CHECK(!h.initiator.onTick(60 * kSec));
}

// (3) An in-sequence message we do not speak is answered, and the answer
// distinguishes "the session layer could not process this" from "the
// application declines this".
void test_reject_unknown_type()
{
  std::printf("test_reject_unknown_type\n");
  Harness h;
  Peer p;
  h.logon(p);

  h.initiator.onFrame(p.raw("ZZ"), 0);  // not a FIX 4.4 type at all
  fix::Fields f;
  CHECK(h.last("3", f));
  CHECK(f[45] == "2");  // RefSeqNum: the message we are rejecting
  CHECK(f[372] == "ZZ");
  CHECK(f[373] == "11");  // SessionRejectReason = Invalid MsgType
  CHECK(f.count(58) != 0);
  CHECK(h.count("j") == 0);

  // A real FIX 4.4 application type a client session does not implement. The
  // session is fine; we decline the message, and 35=j says exactly that.
  h.initiator.onFrame(p.raw("AE"), 0);  // TradeCaptureReport
  CHECK(h.last("j", f));
  CHECK(f[372] == "AE");
  CHECK(f[380] == "3");  // BusinessRejectReason = Unsupported Message Type
  CHECK(h.count("3") == 1);

  // Both were consumed in sequence: the expectation advanced past them rather
  // than opening a phantom gap.
  CHECK(h.initiator.seqState().expectedIn == 4);
  CHECK(h.count("2") == 0);
}

// (4) Our inbound gap: request a resend, refuse everything above the hole, and
// apply the replay exactly once.
void test_inbound_gap_holds_back_until_closed()
{
  std::printf("test_inbound_gap_holds_back_until_closed\n");
  Harness h;
  Peer p;
  h.logon(p);
  CHECK(h.initiator.seqState().expectedIn == 2);

  // Seq 2 never arrives. Seq 3 does.
  h.initiator.onFrame(p.execReport(7, "0", "100.25", /*seq*/ 3), 0);
  CHECK(h.reports.empty());  // NOT applied: it sits above the hole
  fix::Fields f;
  CHECK(h.last("2", f));
  CHECK(f[7] == "2" && f[16] == "0");
  CHECK(h.initiator.seqState().expectedIn == 2);

  // A second message above the hole does not earn a second ResendRequest
  // inside one HeartBtInt, and is still not applied.
  h.initiator.onFrame(p.execReport(8, "0", "101", /*seq*/ 4), 0);
  CHECK(h.count("2") == 1);
  CHECK(h.reports.empty());

  // The replay closes it, and the held-back messages follow in order.
  h.initiator.onFrame(p.execReport(6, "0", "99.5", /*seq*/ 2, /*possDup*/ true), 0);
  CHECK(h.reports.size() == 1);
  h.initiator.onFrame(p.execReport(7, "0", "100.25", /*seq*/ 3, /*possDup*/ true), 0);
  h.initiator.onFrame(p.execReport(8, "0", "101", /*seq*/ 4, /*possDup*/ true), 0);
  CHECK(h.reports.size() == 3);
  CHECK(h.initiator.seqState().expectedIn == 5);

  const auto* first = std::get_if<fix::ExecutionReport>(&h.reports[0]);
  CHECK(first != nullptr && first->orderId == 6);
  std::string s;
  decwire::append(s, first->price.raw());
  CHECK(s == "99.5");

  // A PossDup whose 34 we already consumed is dropped, not applied twice.
  h.initiator.onFrame(p.execReport(6, "0", "99.5", /*seq*/ 2, /*possDup*/ true), 0);
  CHECK(h.reports.size() == 3);

  // An inbound GapFill advances the expectation over seqs that carry nothing.
  h.initiator.onFrame(p.admin("4", {{123, "Y"}, {36, "9"}}, /*seq*/ 5, /*possDup*/ true), 0);
  CHECK(h.initiator.seqState().expectedIn == 9);
}

// (5) Their ResendRequest: our application messages replay with 43=Y and 122 at
// their original 34, and the seqs the log does not hold gap-fill.
void test_serve_their_resend()
{
  std::printf("test_serve_their_resend\n");
  Harness h;
  Peer p;
  h.logon(p);

  CHECK(h.initiator.submit(order(1, "100.25", "5"), 1 * kSec));  // seq 2
  // An idle Heartbeat at seq 3. The tick lands inside the liveness grace
  // window on purpose, so this is the only admin message in the range and the
  // hole the GapFill covers is exactly one seq wide.
  CHECK(h.initiator.onTick(11 * kSec));
  CHECK(h.count("0") == 1);
  CHECK(h.count("1") == 0);
  CHECK(h.initiator.submit(order(2, "101.5", "5"), 11 * kSec));  // seq 4
  const size_t beforeResend = h.sent.size();

  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), 11 * kSec);

  // Strict replay order: the order at 2, a GapFill over the Heartbeat at 3,
  // the order at 4.
  CHECK(h.sent.size() == beforeResend + 3);
  fix::Fields f1 = fix::parseFields(h.sent[beforeResend]);
  CHECK(f1[35] == "D" && f1[34] == "2" && f1[43] == "Y");
  CHECK(f1.count(122) != 0);
  CHECK(f1[11] == "1");
  CHECK(f1[44] == "100.25");  // re-encoded and still exact
  CHECK(fix::checksumValid(h.sent[beforeResend]));

  fix::Fields f2 = fix::parseFields(h.sent[beforeResend + 1]);
  CHECK(f2[35] == "4" && f2[34] == "3" && f2[123] == "Y" && f2[36] == "4" && f2[43] == "Y");

  fix::Fields f3 = fix::parseFields(h.sent[beforeResend + 2]);
  CHECK(f3[35] == "D" && f3[34] == "4" && f3[43] == "Y" && f3[11] == "2");

  // A replay consumes no new outbound sequence number: after it, the next
  // message we originate still carries 5.
  CHECK(h.initiator.seqState().nextOut == 5);

  // A range past anything we ever sent replays nothing rather than inventing
  // messages to fill it.
  const size_t afterFirst = h.sent.size();
  h.initiator.onFrame(p.admin("2", {{7, "99"}, {16, "0"}}), 11 * kSec);
  CHECK(h.sent.size() == afterFirst);
}

// (6) Logout, both directions, with the reason where a human can read it.
void test_logout_both_directions()
{
  std::printf("test_logout_both_directions\n");
  {
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.logout("shutting down", 0));
    fix::Fields f;
    CHECK(h.last("5", f));
    CHECK(f[58] == "shutting down");
    CHECK(h.initiator.logout("again", 0));  // idempotent: one Logout per session
    CHECK(h.count("5") == 1);
  }
  {
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.onFrame(p.admin("5", {{58, "venue closing"}}), 0) ==
          fix::FixInitiator::Verdict::Disconnect);
    CHECK(h.count("5") == 1);  // confirmed before hanging up
  }
  {
    // A Logon that is answered with a Logout instead: the session is over and
    // we do not sit waiting for a reply that is not coming.
    Harness h;
    Peer p;
    h.initiator.connect(0);
    CHECK(h.initiator.onFrame(p.admin("5", {{58, "not authorised"}}), 0) ==
          fix::FixInitiator::Verdict::Disconnect);
    CHECK(!h.initiator.loggedOn());
  }
  {
    // No Logon reply at all inside the timeout.
    Harness h;
    h.initiator.connect(0);
    CHECK(h.initiator.onTick(5 * kSec));
    CHECK(!h.initiator.onTick(11 * kSec));
  }
}

// (6b) loggedOn() must go false the moment the session is lost, for every
// way it can be lost -- not just the connect()-time reset. A consumer that
// judges reachability by loggedOn() otherwise keeps sending into a session
// that setSessionDown() already knows is gone. One scenario per path; all
// four end up inside setSessionDown(), which is where the flag is cleared.
void test_logged_on_false_after_session_loss()
{
  std::printf("test_logged_on_false_after_session_loss\n");
  {
    // EOF: the transport saw the peer close the TCP connection with no FIX
    // Logout of its own. FixInitiator has no socket to watch, so whatever
    // detects the close reports it the only way it can -- the same logout()
    // a write failure or an operator stop would call.
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.loggedOn());
    CHECK(h.initiator.logout("read EOF", 0));
    CHECK(!h.initiator.loggedOn());
    CHECK(h.initiator.sessionDown().reason == fix::SessionDownReason::Lost);
    CHECK(h.initiator.sessionDown().text == "read EOF");
  }
  {
    // Write error: a failed send() on the transport, reported the same way.
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.loggedOn());
    CHECK(h.initiator.logout("write failed", 0));
    CHECK(!h.initiator.loggedOn());
    CHECK(h.initiator.sessionDown().reason == fix::SessionDownReason::Lost);
    CHECK(h.initiator.sessionDown().text == "write failed");
  }
  {
    // HeartbeatMissed: our own TestRequest goes unanswered past the second
    // 1.2x grace window. Same nowNs values as test_heartbeat_and_testrequest.
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.loggedOn());
    CHECK(h.initiator.onTick(30 * kSec));   // inbound silence: TestRequest goes out
    CHECK(!h.initiator.onTick(60 * kSec));  // TestRequest unanswered: session ends
    CHECK(!h.initiator.loggedOn());
    CHECK(h.initiator.sessionDown().reason == fix::SessionDownReason::HeartbeatMissed);
  }
  {
    // Logout: the counterparty ends the session on its own initiative.
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.loggedOn());
    CHECK(h.initiator.onFrame(p.admin("5", {{58, "venue closing"}}), 0) ==
          fix::FixInitiator::Verdict::Disconnect);
    CHECK(!h.initiator.loggedOn());
    CHECK(h.initiator.sessionDown().reason == fix::SessionDownReason::Lost);
    CHECK(h.initiator.sessionDown().text == "venue closing");
  }
}

// (7) A sequence number below what we expect is a corrupted session, and a
// message with no 34 at all is not a FIX 4.4 message.
void test_sequence_violations_end_the_session()
{
  std::printf("test_sequence_violations_end_the_session\n");
  {
    Harness h;
    Peer p;
    h.logon(p);
    CHECK(h.initiator.onFrame(p.execReport(1, "0", "100", /*seq*/ 1), 0) ==
          fix::FixInitiator::Verdict::Disconnect);
    fix::Fields f;
    CHECK(h.last("5", f));
    CHECK(f[58].find("too low") != std::string::npos);
    CHECK(h.reports.empty());
  }
  {
    Harness h;
    Peer p;
    h.logon(p);
    std::string b = "35=0";
    b += fix::kSoh;
    b += "49=VENUE";
    b += fix::kSoh;
    b += "56=CLIENT";
    b += fix::kSoh;
    CHECK(h.initiator.onFrame(fix::frame(b), 0) == fix::FixInitiator::Verdict::Disconnect);
    fix::Fields f;
    CHECK(h.last("5", f));
    CHECK(f[58].find("34") != std::string::npos);
  }
  {
    // A bad checksum is dropped without an answer: its 34 cannot be trusted
    // either, so replying would be replying to a number we made up.
    Harness h;
    Peer p;
    h.logon(p);
    std::string msg = p.execReport(1, "0", "100", /*seq*/ 2);
    msg[msg.size() - 2] = msg[msg.size() - 2] == '0' ? '1' : '0';
    const size_t before = h.sent.size();
    CHECK(h.initiator.onFrame(msg, 0) == fix::FixInitiator::Verdict::Handled);
    CHECK(h.sent.size() == before);
    CHECK(h.reports.empty());
    CHECK(h.initiator.seqState().expectedIn == 2);  // the hole stays open
  }
}

// (8) The four inbound message types decode into the right alternative, with
// the fields a client acts on.
void test_inbound_report_types()
{
  std::printf("test_inbound_report_types\n");
  Harness h;
  Peer p;
  h.logon(p);

  h.initiator.onFrame(p.execReport(3, "F", "100.25"), 0);
  CHECK(h.reports.size() == 1);
  const auto* e = std::get_if<fix::ExecutionReport>(&h.reports.back());
  CHECK(e != nullptr && e->execType == fix::ExecType::Trade);
  CHECK(e != nullptr && e->price.raw() == Price::fromDouble(100.25).raw());

  h.initiator.onFrame(p.admin("9", {{37, "3"}, {11, "3"}, {41, "3"}, {39, "8"}, {434, "1"}, {102, "1"}, {58, "UnknownOrder"}}),
                      0);
  const auto* c = std::get_if<fix::CancelReject>(&h.reports.back());
  CHECK(c != nullptr && c->origClOrdId == 3 && c->responseTo == 1 && c->reason == 1);
  CHECK(c != nullptr && c->text == "UnknownOrder");

  h.initiator.onFrame(p.admin("3", {{45, "9"}, {371, "44"}, {372, "D"}, {373, "5"}, {58, "value is incorrect"}}),
                      0);
  const auto* s = std::get_if<fix::SessionReject>(&h.reports.back());
  CHECK(s != nullptr && s->refSeqNum == 9 && s->refTagId == 44 && s->refMsgType == "D");
  CHECK(s != nullptr && s->reason == 5 && s->text == "value is incorrect");

  h.initiator.onFrame(p.admin("j", {{45, "10"}, {372, "G"}, {380, "3"}, {58, "no replace here"}}),
                      0);
  const auto* b = std::get_if<fix::BusinessReject>(&h.reports.back());
  CHECK(b != nullptr && b->refSeqNum == 10 && b->refMsgType == "G" && b->reason == 3);
  CHECK(h.reports.size() == 4);
}

// (9) The sequence sidecar: it round-trips, and every way of damaging it reads
// as absent rather than as a wrong sequence space.
void test_sidecar_round_trip_and_damage()
{
  std::printf("test_sidecar_round_trip_and_damage\n");
  const std::string path = "/tmp/lrvx_test_fix_initiator_seq_" + std::to_string(::getpid());
  ::unlink(path.c_str());

  fix::FixSeqState out;
  CHECK(!fix::FixInitiatorSidecar::load(path, out));  // absent
  CHECK(out.nextOut == 1 && out.expectedIn == 1);     // and nothing was applied

  const fix::FixSeqState s{4242, 777};
  CHECK(fix::FixInitiatorSidecar::write(path, s));
  CHECK(fix::FixInitiatorSidecar::load(path, out));
  CHECK(out.nextOut == 4242 && out.expectedIn == 777);

  auto readAll = [&path]
  {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };
  auto writeAll = [&path](const std::string& body)
  {
    std::ofstream o(path, std::ios::binary | std::ios::trunc);
    o.write(body.data(), static_cast<std::streamsize>(body.size()));
  };
  const std::string good = readAll();

  // Truncated at every length: a crash mid-write cannot produce a file that
  // loads as a plausible-looking sequence space.
  for (size_t n = 0; n < good.size(); ++n)
  {
    writeAll(good.substr(0, n));
    fix::FixSeqState torn{9, 9};
    CHECK(!fix::FixInitiatorSidecar::load(path, torn));
    CHECK(torn.nextOut == 9 && torn.expectedIn == 9);
  }

  // A single flipped byte anywhere fails the CRC.
  for (size_t i = 0; i < good.size(); ++i)
  {
    std::string bad = good;
    bad[i] = static_cast<char>(bad[i] ^ 0x5A);
    writeAll(bad);
    fix::FixSeqState corrupt{9, 9};
    CHECK(!fix::FixInitiatorSidecar::load(path, corrupt));
  }

  // Zero counters are not a valid FIX 4.4 sequence space even with a good CRC.
  CHECK(fix::FixInitiatorSidecar::write(path, fix::FixSeqState{0, 1}));
  fix::FixSeqState zero{9, 9};
  CHECK(!fix::FixInitiatorSidecar::load(path, zero));

  // Restoring turns the ResetSeqNumFlag off: the point of carrying the
  // counters is to continue the space, not to restart it.
  writeAll(good);
  Harness h;
  fix::FixSeqState restored;
  CHECK(fix::FixInitiatorSidecar::load(path, restored));
  h.initiator.restore(restored);
  h.initiator.connect(0);
  fix::Fields f;
  CHECK(h.last("A", f));
  CHECK(f[34] == "4242");
  CHECK(f.count(141) == 0);
  CHECK(h.initiator.seqState().expectedIn == 777);

  ::unlink(path.c_str());
}

// (10) The router's order sink over a session: submit, cancel and replace go
// out as D / F / G, and a cancel for something that is not working names no
// order rather than inventing one.
void test_routable_executor()
{
  std::printf("test_routable_executor\n");
  Harness h;
  Peer p;
  h.logon(p);

  fix::FixRoutableExecutor exec{h.initiator, /*accountId*/ 42};
  exec.setClock([]
                { return int64_t{0}; });
  h.initiator.setReportHandler(
      [&h, &exec](const fix::InboundReport& r)
      {
        h.reports.push_back(r);
        exec.onReport(r);
      });

  OrderRouter<4> router;
  router.registerExecutor(0, &exec);
  CHECK(router.route(1, Side::BUY, Price::fromDouble(100.25),
                     Quantity::fromDouble(5), 77) == RoutingError::Success);

  fix::Fields f;
  CHECK(h.last("D", f));
  CHECK(f[11] == "77");
  CHECK(f[1] == "42");
  CHECK(f[55] == "1");
  CHECK(f[54] == "1");
  CHECK(f[44] == "100.25");
  CHECK(f[38] == "5");
  CHECK(f[40] == "2");
  CHECK(exec.liveOrderCount() == 1);

  exec.replace(77, Price::fromDouble(99.5).raw(), Quantity::fromDouble(3).raw());
  CHECK(h.last("G", f));
  CHECK(f[41] == "77" && f[44] == "99.5" && f[38] == "3");
  const std::string replacedAs = f[11];

  exec.cancel(77);
  CHECK(h.last("F", f));
  CHECK(f[41] == replacedAs && f[55] == "1");

  // A terminal report retires the order, and a later cancel for it writes
  // nothing: a 35=F naming an order the venue closed earns a 35=9 and
  // nothing else.
  h.initiator.onFrame(p.admin("8", {{37, "77"}, {11, "77"}, {55, "1"}, {150, "4"}, {39, "4"}}), 0);
  CHECK(exec.liveOrderCount() == 0);
  const size_t before = h.count("F");
  exec.cancel(77);
  CHECK(h.count("F") == before);

  // A market order carries no 44 -- a limit price of zero would be a different
  // order, not a missing field.
  CHECK(router.route(1, Side::SELL, Price{}, Quantity::fromDouble(2), 78) ==
        RoutingError::Success);
  CHECK(h.last("D", f));
  CHECK(f[40] == "1");
  CHECK(f.count(44) == 0);
}

// (11) The decimal contract, in both directions and at the edges.
void test_decimal_exactness()
{
  std::printf("test_decimal_exactness\n");
  const char* values[] = {"100.25", "0.00000001", "1", "99.5", "0.1",
                          "12345678.87654321", "50000", "0.5"};
  for (const char* v : values)
  {
    int64_t raw = 0;
    CHECK(decwire::parse(v, raw));
    fix::NewOrderRequest o;
    o.clOrdId = 1;
    o.symbol = 1;
    o.side = Side::BUY;
    o.price = Price::fromRaw(raw);
    o.quantity = Quantity::fromRaw(raw);
    fix::Fields f = fix::parseFields(fix::ClientCodec::encode(o));
    CHECK(f[44] == v);
    CHECK(f[38] == v);

    // And back through the inbound path at the same value.
    Peer p;
    Harness h;
    h.logon(p);
    h.initiator.onFrame(p.execReport(1, "0", v), 0);
    const auto* e = std::get_if<fix::ExecutionReport>(&h.reports.back());
    CHECK(e != nullptr && e->price.raw() == raw);
    std::string back;
    decwire::append(back, e->price.raw());
    CHECK(back == v);
  }
}

}  // namespace

TEST(FixInitiator, SessionRules)
{
  test_logon_fields_and_heartbeat_adoption();
  test_heartbeat_and_testrequest();
  test_reject_unknown_type();
  test_inbound_gap_holds_back_until_closed();
  test_serve_their_resend();
  test_logout_both_directions();
  test_logged_on_false_after_session_loss();
  test_sequence_violations_end_the_session();
  test_inbound_report_types();
  test_sidecar_round_trip_and_damage();
  test_routable_executor();
  test_decimal_exactness();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

namespace
{
using fix::SessionDownReason;
using Verdict = fix::FixInitiator::Verdict;

constexpr int64_t kMs = 1'000'000LL;

fix::FixInitiatorConfig continuingConfig()
{
  fix::FixInitiatorConfig c = Harness::defaults();
  c.resetSeqNumOnLogon = false;
  return c;
}

// Logon without 141=Y in either direction: both sequence spaces go on.
void logonContinuing(Harness& h, Peer& p, int64_t nowNs)
{
  h.initiator.connect(nowNs);
  h.initiator.onFrame(p.admin("A", {{98, "0"}, {108, "10"}}), nowNs);
}

fix::CancelRequest cancelOf(uint64_t orig, uint64_t id)
{
  fix::CancelRequest c;
  c.origClOrdId = orig;
  c.clOrdId = id;
  c.symbol = 1;
  c.side = Side::BUY;
  c.quantity = Quantity::fromDouble(5);
  return c;
}

fix::CancelReplaceRequest replaceOf(uint64_t orig, uint64_t id)
{
  fix::CancelReplaceRequest r;
  r.origClOrdId = orig;
  r.clOrdId = id;
  r.symbol = 1;
  r.side = Side::BUY;
  r.price = Price::fromDouble(99.5);
  r.quantity = Quantity::fromDouble(3);
  return r;
}

// The three application messages a client sends, by name.
struct Request
{
  const char* name;
  const char* msgType;
  bool (*send)(fix::FixInitiator&, uint64_t id, int64_t nowNs);
};

const Request kRequests[] = {
    {"submit", "D", [](fix::FixInitiator& i, uint64_t id, int64_t now)
     { return i.submit(order(id, "100", "5"), now); }},
    {"cancel", "F", [](fix::FixInitiator& i, uint64_t id, int64_t now)
     { return i.cancel(cancelOf(1, id), now); }},
    {"replace", "G", [](fix::FixInitiator& i, uint64_t id, int64_t now)
     { return i.replace(replaceOf(1, id), now); }},
};

// The receiving side of a FIX 4.4 sequence space: applies a message only in
// order, drops everything above a hole and moves over GapFills. What it applied
// is what a correct counterparty believes it was sent.
struct Receiver
{
  uint64_t expected{1};
  std::vector<fix::Fields> applied;  // application messages only
  bool violated{false};              // a number below the expected one without 43=Y

  void feed(const std::string& msg)
  {
    fix::Fields f = fix::parseFields(msg);
    const uint64_t seq = fix::msgSeqNum(msg);
    if (seq < expected)
    {
      violated = violated || f[43] != "Y";
      return;
    }
    if (seq > expected)
    {
      return;
    }
    if (f[35] == "4")
    {
      expected = std::max(expected + 1, fix::tagValueU64(msg, 36));
      return;
    }
    ++expected;
    if (f[35] == "D" || f[35] == "F" || f[35] == "G")
    {
      applied.push_back(f);
    }
  }

  void feedFrom(const std::vector<std::string>& sent, size_t from)
  {
    for (size_t i = from; i < sent.size(); ++i)
    {
      feed(sent[i]);
    }
  }
};

bool everSent(const Harness& h, const std::string& clOrdId)
{
  return std::any_of(h.sent.begin(), h.sent.end(), [&clOrdId](const std::string& m)
                     { return fix::parseFields(m)[11] == clOrdId; });
}

size_t countSince(const Harness& h, size_t from, const std::string& type)
{
  size_t n = 0;
  for (size_t i = from; i < h.sent.size(); ++i)
  {
    n += fix::parseFields(h.sent[i])[35] == type ? 1u : 0u;
  }
  return n;
}

uint64_t execOrderId(const fix::InboundReport& r)
{
  const auto* e = std::get_if<fix::ExecutionReport>(&r);
  return e != nullptr ? e->orderId : 0;
}

}  // namespace

// ---- a message reported as not sent -----------------------------------------

TEST(FixInitiatorUnsent, FailedWriteIsGapFilledAfterAReconnectThatContinues)
{
  for (const Request& req : kRequests)
  {
    SCOPED_TRACE(req.name);
    Harness h{continuingConfig()};
    Peer p;
    const int64_t t0 = 1000 * kSec;
    logonContinuing(h, p, t0);
    ASSERT_TRUE(h.initiator.loggedOn());

    ASSERT_TRUE(h.initiator.submit(order(1, "100.25", "5"), t0 + 1 * kSec));  // 34=2
    const std::string before = h.sent.back();
    h.failWrites = 1;
    EXPECT_FALSE(req.send(h.initiator, 50, t0 + 2 * kSec));  // 34=3, never left
    ASSERT_EQ(h.unsent.size(), 1u);
    EXPECT_EQ(fix::parseFields(h.unsent[0])[35], req.msgType);
    EXPECT_EQ(fix::msgSeqNum(h.unsent[0]), 3u);

    // One failed write does not close the session, and its number stays used.
    EXPECT_TRUE(h.initiator.loggedOn());
    EXPECT_TRUE(h.initiator.onTick(t0 + 2 * kSec));
    EXPECT_EQ(h.initiator.seqState().nextOut, 4u);
    ASSERT_TRUE(h.initiator.submit(order(2, "101.5", "5"), t0 + 3 * kSec));  // 34=4
    const std::string after = h.sent.back();
    EXPECT_EQ(fix::msgSeqNum(after), 4u);

    h.initiator.disconnected("connection closed", t0 + 4 * kSec);

    const int64_t t1 = t0 + 60 * kSec;
    const size_t from = h.sent.size();
    logonContinuing(h, p, t1);
    ASSERT_TRUE(h.initiator.loggedOn());
    fix::Fields logon;
    ASSERT_TRUE(h.last("A", logon));
    EXPECT_EQ(logon[34], "5");
    EXPECT_NE(logon[141], "Y");

    // The counterparty has the first Logon only and asks for the rest.
    h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), t1);
    Receiver venue;
    venue.expected = 2;
    venue.feedFrom(h.sent, from);
    EXPECT_FALSE(venue.violated);
    EXPECT_EQ(venue.expected, 6u);
    ASSERT_EQ(venue.applied.size(), 2u);
    const std::string* originals[] = {&before, &after};
    for (size_t i = 0; i < 2; ++i)
    {
      fix::Fields orig = fix::parseFields(*originals[i]);
      fix::Fields& f = venue.applied[i];
      EXPECT_EQ(f[35], "D");
      EXPECT_EQ(f[34], orig[34]);
      EXPECT_EQ(f[43], "Y");
      EXPECT_EQ(f[122], orig[52]);
      EXPECT_EQ(f[11], orig[11]);
      EXPECT_EQ(f[44], orig[44]);
    }

    // The unsent number itself: a GapFill over it and nothing else.
    size_t fills = 0;
    for (size_t i = from; i < h.sent.size(); ++i)
    {
      fix::Fields f = fix::parseFields(h.sent[i]);
      if (f[34] == "3")
      {
        ++fills;
        EXPECT_EQ(f[35], "4");
        EXPECT_EQ(f[123], "Y");
        EXPECT_EQ(f[36], "4");
        EXPECT_EQ(f[43], "Y");
      }
    }
    EXPECT_EQ(fills, 1u);
    EXPECT_FALSE(everSent(h, "50"));

    // The session goes on, and the next order takes the next number.
    ASSERT_TRUE(h.initiator.submit(order(3, "102", "5"), t1 + 1 * kSec));
    fix::Fields next = fix::parseFields(h.sent.back());
    EXPECT_EQ(next[34], "6");
    EXPECT_EQ(next[11], "3");
    EXPECT_EQ(next.count(43), 0u);
    venue.feed(h.sent.back());
    EXPECT_EQ(venue.applied.size(), 3u);
  }
}

TEST(FixInitiatorUnsent, FailedWriteIsGapFilledOnTheSameConnection)
{
  for (const Request& req : kRequests)
  {
    SCOPED_TRACE(req.name);
    Harness h;
    Peer p;
    h.logon(p);
    // The first and the last message fail, and two in a row fail in between.
    h.failWrites = 1;
    EXPECT_FALSE(req.send(h.initiator, 50, 1 * kSec));                // 34=2
    ASSERT_TRUE(h.initiator.submit(order(1, "100", "5"), 1 * kSec));  // 34=3
    h.failWrites = 2;
    EXPECT_FALSE(req.send(h.initiator, 51, 1 * kSec));            // 34=4
    EXPECT_FALSE(req.send(h.initiator, 52, 1 * kSec));            // 34=5
    ASSERT_TRUE(h.initiator.replace(replaceOf(1, 2), 2 * kSec));  // 34=6
    ASSERT_TRUE(h.initiator.cancel(cancelOf(1, 3), 2 * kSec));    // 34=7
    h.failWrites = 1;
    EXPECT_FALSE(req.send(h.initiator, 53, 2 * kSec));  // 34=8

    const size_t from = h.sent.size();
    h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), 2 * kSec);
    Receiver venue;
    venue.expected = 2;
    venue.feedFrom(h.sent, from);
    EXPECT_FALSE(venue.violated);
    EXPECT_EQ(venue.expected, 9u);
    ASSERT_EQ(venue.applied.size(), 3u);
    EXPECT_EQ(venue.applied[0][11], "1");
    EXPECT_EQ(venue.applied[0][34], "3");
    EXPECT_EQ(venue.applied[1][11], "2");
    EXPECT_EQ(venue.applied[1][34], "6");
    EXPECT_EQ(venue.applied[2][11], "3");
    EXPECT_EQ(venue.applied[2][34], "7");
    for (fix::Fields& f : venue.applied)
    {
      EXPECT_EQ(f[43], "Y");
      EXPECT_EQ(f.count(122), 1u);
    }
    for (const char* id : {"50", "51", "52", "53"})
    {
      EXPECT_FALSE(everSent(h, id)) << id;
    }
    EXPECT_TRUE(h.initiator.loggedOn());
    ASSERT_TRUE(h.initiator.submit(order(4, "100", "5"), 3 * kSec));
    EXPECT_EQ(fix::msgSeqNum(h.sent.back()), 9u);
  }
}

TEST(FixInitiatorUnsent, ARequestForTheUnsentNumberAloneGetsOneGapFill)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.submit(order(1, "100", "5"), 0));  // 34=2
  h.failWrites = 1;
  ASSERT_FALSE(h.initiator.submit(order(50, "100", "5"), 0));  // 34=3
  ASSERT_TRUE(h.initiator.submit(order(2, "100", "5"), 0));    // 34=4

  const size_t from = h.sent.size();
  h.initiator.onFrame(p.admin("2", {{7, "3"}, {16, "3"}}), 0);
  ASSERT_EQ(h.sent.size(), from + 1);
  fix::Fields f = fix::parseFields(h.sent.back());
  EXPECT_EQ(f[35], "4");
  EXPECT_EQ(f[34], "3");
  EXPECT_EQ(f[123], "Y");
  EXPECT_EQ(f[36], "4");
}

// The retained log holds the last resendLogCapacity messages that were sent. An
// unsent one is not history and must not push a sent one out.
TEST(FixInitiatorUnsent, UnsentMessagesTakeNoRoomInTheResendLog)
{
  fix::FixInitiatorConfig cfg = Harness::defaults();
  cfg.resendLogCapacity = 2;
  Harness h{cfg};
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.submit(order(1, "100", "5"), 0));  // 34=2
  ASSERT_TRUE(h.initiator.submit(order(2, "100", "5"), 0));  // 34=3
  h.failWrites = 3;
  for (uint64_t id = 50; id < 53; ++id)
  {
    ASSERT_FALSE(h.initiator.submit(order(id, "100", "5"), 0));
  }
  const size_t from = h.sent.size();
  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), 0);
  Receiver venue;
  venue.expected = 2;
  venue.feedFrom(h.sent, from);
  ASSERT_EQ(venue.applied.size(), 2u);
  EXPECT_EQ(venue.applied[0][11], "1");
  EXPECT_EQ(venue.applied[1][11], "2");
  EXPECT_EQ(venue.expected, 7u);
}

// A replay that could not be written does not turn a sent order into an unsent
// one: the next request gets it.
TEST(FixInitiatorUnsent, AFailedReplayKeepsTheSentMessage)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.submit(order(1, "100", "5"), 0));  // 34=2
  h.failWrites = 1;
  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "2"}}), 0);
  EXPECT_EQ(h.failWrites, 0);

  const size_t from = h.sent.size();
  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "2"}}), 0);
  Receiver venue;
  venue.expected = 2;
  venue.feedFrom(h.sent, from);
  ASSERT_EQ(venue.applied.size(), 1u);
  EXPECT_EQ(venue.applied[0][11], "1");
  EXPECT_EQ(venue.applied[0][43], "Y");
}

TEST(FixInitiatorUnsent, NothingGoesOutBeforeTheLogonReply)
{
  Harness h;
  ASSERT_TRUE(h.initiator.connect(0));
  for (const Request& req : kRequests)
  {
    EXPECT_FALSE(req.send(h.initiator, 50, 0)) << req.name;
  }
  EXPECT_EQ(h.sent.size(), 1u);  // the Logon
  EXPECT_EQ(h.initiator.seqState().nextOut, 2u);
}

TEST(FixInitiatorUnsent, ALogonThatDidNotLeaveIsNotWaitedFor)
{
  Harness h;
  h.failWrites = 1;
  EXPECT_FALSE(h.initiator.connect(0));
  EXPECT_FALSE(h.initiator.loggedOn());
  EXPECT_FALSE(h.initiator.onTick(0));
  EXPECT_FALSE(h.initiator.logout("end of day", 0));  // nothing to log out of
  EXPECT_TRUE(h.sent.empty());
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Refused);
  EXPECT_NE(h.initiator.sessionDown().text, "end of day");
}

TEST(FixInitiatorUnsent, ALogoutThatDidNotLeaveAnswersFalse)
{
  Harness h;
  Peer p;
  h.logon(p);
  h.failWrites = 1;
  EXPECT_FALSE(h.initiator.logout("end of day", 0));
  EXPECT_EQ(h.count("5"), 0u);
  EXPECT_FALSE(h.initiator.loggedOn());
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");
}

// The observer is where a caller saves the counters. It learns of a number
// before the message with that number is written, so a process that dies in
// between does not use the number again, and it learns of an unsent one too.
TEST(FixInitiatorUnsent, TheObserverKnowsANumberBeforeItIsWritten)
{
  for (const Request& req : kRequests)
  {
    SCOPED_TRACE(req.name);
    fix::FixInitiator initiator{Harness::defaults()};
    Peer p;
    fix::FixSeqState observed;
    uint64_t written = 0;
    bool fail = false;
    initiator.setSeqObserver([&observed](const fix::FixSeqState& s)
                             { observed = s; });
    initiator.setSend(
        [&](const std::string& m)
        {
          written = fix::msgSeqNum(m);
          EXPECT_EQ(observed.nextOut, written + 1);
          return !fail;
        });
    initiator.connect(0);
    initiator.onFrame(p.admin("A", {{108, "10"}, {141, "Y"}}), 0);
    EXPECT_TRUE(req.send(initiator, 1, 0));
    EXPECT_EQ(written, 2u);
    fail = true;
    EXPECT_FALSE(req.send(initiator, 2, 0));
    EXPECT_EQ(written, 3u);
    EXPECT_EQ(observed.nextOut, 4u);
    EXPECT_EQ(initiator.seqState().nextOut, 4u);
  }
}

// Several threads submit while the connection goes. Nothing is written to a
// session that is down, and every answer still holds after a reconnect: an order
// answered true is replayed once, one answered false never.
TEST(FixInitiatorUnsent, AnswersHoldWhenTheConnectionGoesDuringSubmits)
{
  constexpr int kThreads = 4;
  const fix::NewOrderRequest sample = order(1, "100", "5");
  fix::FixInitiatorConfig cfg = continuingConfig();
  cfg.resendLogCapacity = 1'000'000;
  for (int round = 0; round < 50; ++round)
  {
    SCOPED_TRACE(round);
    fix::FixInitiator initiator{cfg};
    Peer p;
    std::vector<std::string> sent;
    std::atomic<int> orders{0};
    std::atomic<int> writtenWhileDown{0};
    std::atomic<bool> stop{false};
    bool replaying = false;  // set once the submitting threads have ended
    initiator.setSend(
        [&](const std::string& m)
        {
          bool ok = true;
          if (fix::parseFields(m)[35] == "D" && !replaying)
          {
            ok = orders.fetch_add(1) % 3 != 2;  // every third write fails
            std::this_thread::yield();
            writtenWhileDown.fetch_add(initiator.loggedOn() ? 0 : 1);
          }
          if (ok)
          {
            sent.push_back(m);
          }
          return ok;
        });
    initiator.connect(0);
    initiator.onFrame(p.admin("A", {{98, "0"}, {108, "10"}}), 0);
    ASSERT_TRUE(initiator.loggedOn());

    std::vector<uint64_t> accepted[kThreads];
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
      threads.emplace_back(
          [&, t]
          {
            fix::NewOrderRequest o = sample;
            for (o.clOrdId = static_cast<uint64_t>(t + 1) * 1'000'000; !stop.load(); ++o.clOrdId)
            {
              if (initiator.submit(o, 0))
              {
                accepted[t].push_back(o.clOrdId);
              }
            }
          });
    }
    while (orders.load() < 20)
    {
      std::this_thread::yield();
    }
    initiator.disconnected("connection closed", 1 * kSec);
    stop.store(true);
    for (std::thread& t : threads)
    {
      t.join();
    }
    EXPECT_EQ(writtenWhileDown.load(), 0);

    std::vector<uint64_t> expected;
    for (const std::vector<uint64_t>& ids : accepted)
    {
      expected.insert(expected.end(), ids.begin(), ids.end());
    }
    const size_t from = sent.size();
    replaying = true;
    initiator.connect(60 * kSec);
    initiator.onFrame(p.admin("A", {{98, "0"}, {108, "10"}}), 60 * kSec);
    initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), 60 * kSec);
    Receiver venue;
    venue.expected = 2;
    venue.feedFrom(sent, from);
    std::vector<uint64_t> replayed;
    for (fix::Fields& f : venue.applied)
    {
      replayed.push_back(std::stoull(f[11]));
    }
    std::sort(expected.begin(), expected.end());
    std::sort(replayed.begin(), replayed.end());
    ASSERT_EQ(replayed, expected);
    ASSERT_EQ(venue.expected, initiator.seqState().nextOut);
  }
}

// ---- a ResendRequest from above our own hole ---------------------------------

TEST(FixInitiatorDoubleGap, ResendRequestAboveAHoleIsServedAndNotConsumed)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.submit(order(1, "100.25", "5"), 0));  // 34=2

  // The report at 34=2 is lost; the first thing to arrive is their request.
  const size_t from = h.sent.size();
  EXPECT_EQ(h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}, /*seq*/ 3), 0),
            Verdict::Handled);
  Receiver venue;
  venue.expected = 2;
  venue.feedFrom(h.sent, from);
  ASSERT_EQ(venue.applied.size(), 1u);
  EXPECT_EQ(venue.applied[0][11], "1");
  EXPECT_EQ(venue.applied[0][34], "2");
  EXPECT_EQ(venue.applied[0][43], "Y");
  EXPECT_EQ(h.initiator.seqState().expectedIn, 2u);

  // The hole is ours to close as well.
  EXPECT_EQ(countSince(h, from, "2"), 1u);
  fix::Fields ask;
  ASSERT_TRUE(h.last("2", ask));
  EXPECT_EQ(ask[7], "2");
  EXPECT_EQ(ask[16], "0");

  // Asked again while the hole is open, served again. Our own request is not
  // repeated inside one HeartBtInt.
  const size_t again = h.sent.size();
  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "2"}}, /*seq*/ 4), 1 * kSec);
  Receiver second;
  second.expected = 2;
  second.feedFrom(h.sent, again);
  EXPECT_EQ(second.applied.size(), 1u);
  EXPECT_EQ(countSince(h, again, "2"), 0u);
  EXPECT_EQ(h.initiator.seqState().expectedIn, 2u);

  // Their replay: the report, then a GapFill over the two requests.
  h.initiator.onFrame(p.execReport(1, "0", "100.25", /*seq*/ 2, /*possDup*/ true), 1 * kSec);
  EXPECT_EQ(h.initiator.seqState().expectedIn, 3u);
  h.initiator.onFrame(p.admin("4", {{123, "Y"}, {36, "5"}}, /*seq*/ 3, /*possDup*/ true), 1 * kSec);
  EXPECT_EQ(h.initiator.seqState().expectedIn, 5u);
  h.initiator.onFrame(p.execReport(2, "0", "100.25", /*seq*/ 5), 1 * kSec);
  ASSERT_EQ(h.reports.size(), 2u);
  EXPECT_EQ(execOrderId(h.reports[0]), 1u);
  EXPECT_EQ(execOrderId(h.reports[1]), 2u);
}

TEST(FixInitiatorDoubleGap, OneMessageLostEachWayHealsAfterAReconnect)
{
  Harness h{continuingConfig()};
  Peer p;
  logonContinuing(h, p, 0);
  ASSERT_TRUE(h.initiator.submit(order(1, "100.25", "5"), 0));  // 34=2, lost on the way
  // Their report at 34=2 is lost as well.
  h.initiator.disconnected("connection closed", 1 * kSec);

  const int64_t t1 = 60 * kSec;
  const size_t from = h.sent.size();
  h.initiator.connect(t1);  // 34=3
  h.initiator.onFrame(p.admin("A", {{98, "0"}, {108, "10"}}, /*seq*/ 3), t1);
  EXPECT_TRUE(h.initiator.loggedOn());
  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}, /*seq*/ 4), t1);
  EXPECT_EQ(h.initiator.seqState().expectedIn, 2u);

  Receiver venue;
  venue.expected = 2;
  venue.feedFrom(h.sent, from);
  ASSERT_EQ(venue.applied.size(), 1u);
  EXPECT_EQ(venue.applied[0][11], "1");
  EXPECT_FALSE(venue.violated);

  // They answer ours: the lost report and a GapFill over their admin messages.
  EXPECT_EQ(countSince(h, from, "2"), 1u);
  h.initiator.onFrame(p.execReport(9, "0", "100", /*seq*/ 2, /*possDup*/ true), t1);
  h.initiator.onFrame(p.admin("4", {{123, "Y"}, {36, "5"}}, /*seq*/ 3, /*possDup*/ true), t1);
  ASSERT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(execOrderId(h.reports[0]), 9u);
  EXPECT_EQ(h.initiator.seqState().expectedIn, 5u);

  // Both directions are whole: a new order is applied at once, a new report too.
  const size_t tail = h.sent.size();
  ASSERT_TRUE(h.initiator.submit(order(2, "100", "5"), t1));
  venue.feedFrom(h.sent, tail);
  ASSERT_EQ(venue.applied.size(), 2u);
  EXPECT_EQ(venue.applied[1][11], "2");
  EXPECT_EQ(venue.expected, h.initiator.seqState().nextOut);
  h.initiator.onFrame(p.execReport(2, "0", "100", /*seq*/ 5), t1);
  EXPECT_EQ(h.reports.size(), 2u);
  EXPECT_TRUE(h.initiator.onTick(t1 + 1 * kSec));
}

// ---- the transport is gone ---------------------------------------------------

TEST(FixInitiatorDisconnected, ReasonSaysWhetherTheSessionWasUp)
{
  {
    SCOPED_TRACE("before the Logon reply");
    Harness h;
    ASSERT_TRUE(h.initiator.connect(0));
    h.initiator.disconnected("connection closed", 7 * kSec);
    EXPECT_FALSE(h.initiator.loggedOn());
    EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Refused);
    EXPECT_EQ(h.initiator.sessionDown().text, "connection closed");
    EXPECT_EQ(h.initiator.sessionDown().sinceNs, 7 * kSec);
  }
  {
    SCOPED_TRACE("after the Logon reply");
    Harness h;
    Peer p;
    h.logon(p);
    ASSERT_TRUE(h.initiator.loggedOn());
    h.initiator.disconnected("connection closed", 7 * kSec);
    EXPECT_FALSE(h.initiator.loggedOn());
    EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
    EXPECT_EQ(h.initiator.sessionDown().text, "connection closed");
    EXPECT_EQ(h.initiator.sessionDown().sinceNs, 7 * kSec);

    const size_t before = h.sent.size();
    EXPECT_FALSE(h.initiator.submit(order(1, "100", "5"), 7 * kSec));
    EXPECT_EQ(h.sent.size(), before);
  }
  {
    SCOPED_TRACE("a second connection that never got its reply");
    Harness h;
    Peer p;
    h.logon(p);
    h.initiator.disconnected("first", 1 * kSec);
    h.initiator.connect(2 * kSec);
    EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Connecting);
    h.initiator.disconnected("second", 3 * kSec);
    EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Refused);
    EXPECT_EQ(h.initiator.sessionDown().text, "second");
  }
}

TEST(FixInitiatorDisconnected, AnEarlierReasonStands)
{
  auto expectKept = [](Harness& h, SessionDownReason reason, const std::string& text)
  {
    const fix::SessionDown was = h.initiator.sessionDown();
    ASSERT_EQ(was.reason, reason);
    ASSERT_EQ(was.text, text);
    h.initiator.disconnected("connection closed", 500 * kSec);
    EXPECT_EQ(h.initiator.sessionDown().reason, reason);
    EXPECT_EQ(h.initiator.sessionDown().text, text);
    EXPECT_EQ(h.initiator.sessionDown().sinceNs, was.sinceNs);
    EXPECT_FALSE(h.initiator.loggedOn());
  };
  {
    SCOPED_TRACE("Logon rejected");
    Harness h;
    Peer p;
    h.initiator.connect(0);
    ASSERT_EQ(h.initiator.onFrame(p.admin("5", {{58, "not authorised"}}), 0), Verdict::Disconnect);
    expectKept(h, SessionDownReason::LogonRejected, "not authorised");
  }
  {
    SCOPED_TRACE("our Logout");
    Harness h;
    Peer p;
    h.logon(p);
    h.initiator.logout("end of day", 1 * kSec);
    expectKept(h, SessionDownReason::Lost, "end of day");
  }
  {
    SCOPED_TRACE("their Logout");
    Harness h;
    Peer p;
    h.logon(p);
    ASSERT_EQ(h.initiator.onFrame(p.admin("5", {{58, "venue closing"}}), 0), Verdict::Disconnect);
    expectKept(h, SessionDownReason::Lost, "venue closing");
  }
  {
    SCOPED_TRACE("TestRequest unanswered");
    Harness h;
    Peer p;
    h.logon(p);
    ASSERT_TRUE(h.initiator.onTick(30 * kSec));
    ASSERT_FALSE(h.initiator.onTick(60 * kSec));
    expectKept(h, SessionDownReason::HeartbeatMissed, h.initiator.sessionDown().text);
  }
  {
    SCOPED_TRACE("no Logon reply in time");
    Harness h;
    h.initiator.connect(0);
    ASSERT_FALSE(h.initiator.onTick(11 * kSec));
    expectKept(h, SessionDownReason::Refused, h.initiator.sessionDown().text);
  }
}

namespace
{
// One listening socket on the loopback and the connection it accepted.
struct Acceptor
{
  net::Handle listener{net::kInvalid};
  net::Handle conn{net::kInvalid};
  net::FrameReader reader;
  uint16_t port{0};
  Peer peer;

  Acceptor()
  {
    listener = net::openSocket(net::Kind::Tcp);
    if (net::bindTo(listener, "127.0.0.1", 0) && net::listenOn(listener, 1))
    {
      port = net::boundPort(listener);
    }
  }
  ~Acceptor()
  {
    hangUp();
    net::closeSocket(listener);
  }
  Acceptor(const Acceptor&) = delete;
  Acceptor& operator=(const Acceptor&) = delete;

  // Accept and read the client's Logon. Reading it matters: closing a socket
  // with unread bytes resets it, and a reset can lose what was sent before it.
  bool takeLogon()
  {
    conn = net::acceptOne(listener);
    return net::valid(conn) && net::setReceiveTimeout(conn, 5000) &&
           fix::parseFields(readOne())[35] == "A";
  }
  std::string readOne()
  {
    std::vector<uint8_t> frame;
    if (reader.read(conn, frame) != net::FrameReader::Status::Frame)
    {
      return {};
    }
    return {frame.begin(), frame.end()};
  }
  bool write(const std::string& m)
  {
    return net::writeFrame(conn, reinterpret_cast<const uint8_t*>(m.data()), m.size());
  }
  void hangUp()
  {
    if (net::valid(conn))
    {
      net::closeSocket(conn);
      conn = net::kInvalid;
    }
  }
};

struct TcpHarness
{
  Acceptor acceptor;
  fix::FixInitiator initiator{Harness::defaults()};
  fix::FixTcpClient tcp;
  fix::FixTcpSession session{initiator, tcp};
  std::vector<fix::InboundReport> reports;

  TcpHarness()
  {
    initiator.setReportHandler([this](const fix::InboundReport& r)
                               { reports.push_back(r); });
  }

  bool open(int64_t nowNs)
  {
    return acceptor.port != 0 &&
           session.connect("127.0.0.1", acceptor.port, nowNs, /*recvTimeoutMs*/ 50) &&
           acceptor.takeLogon();
  }
  bool logon(int64_t nowNs)
  {
    return open(nowNs) && acceptor.write(acceptor.peer.admin("A", {{108, "10"}, {141, "Y"}})) &&
           pollUntil([this]
                     { return initiator.loggedOn(); },
                     nowNs);
  }
  template <typename Pred>
  bool pollUntil(Pred pred, int64_t nowNs)
  {
    for (int i = 0; i < 100 && !pred(); ++i)
    {
      if (!session.poll(nowNs))
      {
        break;
      }
    }
    return pred();
  }
  // Polls until poll() says the session is over; false if it never does.
  bool pollToTheEnd(int64_t nowNs)
  {
    for (int i = 0; i < 100; ++i)
    {
      if (!session.poll(nowNs))
      {
        return true;
      }
    }
    return false;
  }
};
}  // namespace

TEST(FixTcpSession, ConnectionClosedBeforeTheLogonReplyIsRefused)
{
  TcpHarness t;
  ASSERT_TRUE(t.open(1 * kSec));
  ASSERT_TRUE(t.session.poll(1 * kSec));
  EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::Connecting);
  t.acceptor.hangUp();
  ASSERT_TRUE(t.pollToTheEnd(2 * kSec));
  EXPECT_FALSE(t.initiator.loggedOn());
  EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::Refused);
  EXPECT_FALSE(t.session.poll(3 * kSec));
  EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::Refused);
}

TEST(FixTcpSession, ConnectionClosedAfterLogonIsLost)
{
  TcpHarness t;
  ASSERT_TRUE(t.logon(1 * kSec));
  // A report written right before the close still counts.
  ASSERT_TRUE(t.acceptor.write(t.acceptor.peer.execReport(7, "0", "100")));
  t.acceptor.hangUp();
  ASSERT_TRUE(t.pollToTheEnd(2 * kSec));
  EXPECT_EQ(t.reports.size(), 1u);
  EXPECT_FALSE(t.initiator.loggedOn());
  EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_FALSE(t.initiator.submit(order(1, "100", "5"), 2 * kSec));
}

// Nothing can be sent to a closed connection, so no number is spent on it.
TEST(FixTcpSession, AClosedConnectionTakesNoNumber)
{
  TcpHarness t;
  ASSERT_TRUE(t.logon(1 * kSec));
  const uint64_t nextOut = t.initiator.seqState().nextOut;
  t.acceptor.hangUp();
  ASSERT_TRUE(t.pollToTheEnd(2 * kSec));
  EXPECT_FALSE(t.session.poll(3 * kSec));
  EXPECT_EQ(t.initiator.seqState().nextOut, nextOut);
}

TEST(FixTcpSession, ClosedConnectionKeepsTheEarlierReason)
{
  {
    SCOPED_TRACE("Logon rejected");
    TcpHarness t;
    ASSERT_TRUE(t.open(1 * kSec));
    ASSERT_TRUE(t.acceptor.write(t.acceptor.peer.admin("5", {{58, "unknown CompID"}})));
    ASSERT_TRUE(t.pollToTheEnd(1 * kSec));
    t.acceptor.hangUp();
    EXPECT_FALSE(t.session.poll(2 * kSec));
    EXPECT_FALSE(t.session.poll(3 * kSec));
    EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::LogonRejected);
    EXPECT_EQ(t.initiator.sessionDown().text, "unknown CompID");
  }
  {
    SCOPED_TRACE("our Logout, never answered");
    TcpHarness t;
    ASSERT_TRUE(t.logon(1 * kSec));
    ASSERT_TRUE(t.initiator.logout("end of day", 1 * kSec));
    EXPECT_EQ(fix::parseFields(t.acceptor.readOne())[35], "5");
    t.acceptor.hangUp();
    ASSERT_TRUE(t.pollToTheEnd(2 * kSec));
    EXPECT_FALSE(t.initiator.loggedOn());
    EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::Lost);
    EXPECT_EQ(t.initiator.sessionDown().text, "end of day");
  }
  {
    SCOPED_TRACE("TestRequest unanswered");
    TcpHarness t;
    ASSERT_TRUE(t.logon(0));
    ASSERT_TRUE(t.session.poll(30 * kSec));
    ASSERT_FALSE(t.session.poll(60 * kSec));
    ASSERT_EQ(t.initiator.sessionDown().reason, SessionDownReason::HeartbeatMissed);
    // Read the Heartbeats and TestRequests out before closing, so the close is
    // a plain end of stream.
    net::setReceiveTimeout(t.acceptor.conn, 50);
    while (!t.acceptor.readOne().empty())
    {
    }
    t.acceptor.hangUp();
    EXPECT_FALSE(t.session.poll(61 * kSec));
    EXPECT_EQ(t.initiator.sessionDown().reason, SessionDownReason::HeartbeatMissed);
  }
}

// ---- after our own Logout ----------------------------------------------------

TEST(FixInitiatorLogout, NothingNewGoesOutAndTheInboundSideStillWorks)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.submit(order(1, "100", "5"), 1 * kSec));  // 34=2
  ASSERT_TRUE(h.initiator.logout("end of day", 1 * kSec));          // 34=3
  EXPECT_FALSE(h.initiator.loggedOn());
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");

  const size_t before = h.sent.size();
  for (const Request& req : kRequests)
  {
    EXPECT_FALSE(req.send(h.initiator, 50, 1 * kSec)) << req.name;
  }
  EXPECT_EQ(h.sent.size(), before);
  EXPECT_EQ(h.initiator.seqState().nextOut, 4u);

  // A fill sent before they read the Logout.
  EXPECT_EQ(h.initiator.onFrame(p.execReport(1, "F", "100"), 1 * kSec), Verdict::Handled);
  ASSERT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(execOrderId(h.reports[0]), 1u);

  // Their TestRequest.
  EXPECT_EQ(h.initiator.onFrame(p.admin("1", {{112, "are you there"}}), 1 * kSec), Verdict::Handled);
  fix::Fields f;
  ASSERT_TRUE(h.last("0", f));
  EXPECT_EQ(f[112], "are you there");

  // Their ResendRequest: the order again, then a GapFill over what is not kept.
  const size_t from = h.sent.size();
  EXPECT_EQ(h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), 1 * kSec), Verdict::Handled);
  Receiver venue;
  venue.expected = 2;
  venue.feedFrom(h.sent, from);
  ASSERT_EQ(venue.applied.size(), 1u);
  EXPECT_EQ(venue.applied[0][11], "1");
  EXPECT_EQ(venue.applied[0][43], "Y");
  EXPECT_EQ(venue.expected, h.initiator.seqState().nextOut);

  // A hole: seq 5 is lost, 6 arrives, the replay brings both in order.
  const size_t asked = h.count("2");
  EXPECT_EQ(h.initiator.onFrame(p.execReport(3, "F", "100", /*seq*/ 6), 1 * kSec), Verdict::Handled);
  EXPECT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(h.count("2"), asked + 1);
  ASSERT_TRUE(h.last("2", f));
  EXPECT_EQ(f[7], "5");
  h.initiator.onFrame(p.execReport(2, "F", "100", /*seq*/ 5, /*possDup*/ true), 1 * kSec);
  h.initiator.onFrame(p.execReport(3, "F", "100", /*seq*/ 6, /*possDup*/ true), 1 * kSec);
  ASSERT_EQ(h.reports.size(), 3u);
  EXPECT_EQ(execOrderId(h.reports[1]), 2u);
  EXPECT_EQ(execOrderId(h.reports[2]), 3u);
  EXPECT_TRUE(h.initiator.onTick(2 * kSec));
  EXPECT_FALSE(h.initiator.loggedOn());

  // The answer ends the session; the reason and the text stay ours.
  EXPECT_EQ(h.initiator.onFrame(p.admin("5", {{58, "bye from the venue"}}, /*seq*/ 7), 2 * kSec),
            Verdict::Disconnect);
  EXPECT_FALSE(h.initiator.loggedOn());
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");
  EXPECT_EQ(h.count("5"), 1u);
}

TEST(FixInitiatorLogout, TheAnswerIsWaitedForNoLongerThanLogonTimeout)
{
  fix::FixInitiatorConfig cfg = Harness::defaults();
  cfg.logonTimeoutNs = 3 * kSec;
  for (const char* heartBtInt : {"10", "0"})
  {
    SCOPED_TRACE(heartBtInt);
    Harness h{cfg};
    Peer p;
    h.initiator.connect(0);
    h.initiator.onFrame(p.admin("A", {{108, heartBtInt}, {141, "Y"}}), 0);
    ASSERT_TRUE(h.initiator.loggedOn());
    // The clock starts at the Logout, not at the Logon.
    ASSERT_TRUE(h.initiator.onTick(8 * kSec));
    ASSERT_TRUE(h.initiator.logout("end of day", 8 * kSec));
    EXPECT_TRUE(h.initiator.onTick(8 * kSec + 1 * kMs));
    // Traffic in between does not extend the wait.
    h.initiator.onFrame(p.execReport(1, "F", "100"), 10 * kSec);
    EXPECT_EQ(h.reports.size(), 1u);
    EXPECT_TRUE(h.initiator.onTick(11 * kSec - 1 * kMs));
    EXPECT_FALSE(h.initiator.onTick(11 * kSec + 1 * kMs));
    EXPECT_FALSE(h.initiator.loggedOn());
    EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
    EXPECT_EQ(h.initiator.sessionDown().text, "end of day");
  }
}

// The liveness timers do not end the wait early under another name.
TEST(FixInitiatorLogout, SilenceWhileWaitingKeepsOurReason)
{
  Harness h;
  Peer p;
  h.initiator.connect(0);
  h.initiator.onFrame(p.admin("A", {{108, "1"}, {141, "Y"}}), 0);
  ASSERT_TRUE(h.initiator.logout("end of day", 0));
  int64_t now = 0;
  while (now <= 11 * kSec && h.initiator.onTick(now))
  {
    now += 100 * kMs;
  }
  EXPECT_LE(now, 10 * kSec + 100 * kMs);
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");
}

TEST(FixInitiatorLogout, ALogonReplyThatComesAfterItDoesNotOpenTheSession)
{
  Harness h;
  Peer p;
  h.initiator.connect(0);
  h.initiator.logout("changed our mind", 0);
  h.initiator.onFrame(p.admin("A", {{108, "10"}, {141, "Y"}}), 0);
  EXPECT_FALSE(h.initiator.loggedOn());
  const size_t before = h.sent.size();
  EXPECT_FALSE(h.initiator.submit(order(1, "100", "5"), 0));
  EXPECT_EQ(h.sent.size(), before);
}

// Both sides lost a message before the Logout: their ResendRequest comes from
// above our hole and is still answered at once.
TEST(FixInitiatorLogout, AResendRequestAboveAHoleIsStillServed)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.submit(order(1, "100", "5"), 1 * kSec));  // 34=2, lost on the way
  ASSERT_TRUE(h.initiator.logout("end of day", 1 * kSec));          // 34=3
  const size_t from = h.sent.size();
  // Their 34=2 is lost too, the request is 34=3.
  EXPECT_EQ(h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}, /*seq*/ 3), 1 * kSec),
            Verdict::Handled);
  std::vector<fix::Fields> replayed;
  for (size_t i = from; i < h.sent.size(); ++i)
  {
    fix::Fields f = fix::parseFields(h.sent[i]);
    if (f[35] == "D")
    {
      replayed.push_back(f);
    }
  }
  ASSERT_EQ(replayed.size(), 1u);
  EXPECT_EQ(replayed[0][34], "2");
  EXPECT_EQ(replayed[0][43], "Y");
  EXPECT_EQ(replayed[0][11], "1");
  // Our own hole is asked for and stays open.
  fix::Fields f;
  EXPECT_EQ(h.count("2"), 1u);
  ASSERT_TRUE(h.last("2", f));
  EXPECT_EQ(f[7], "2");
  EXPECT_EQ(h.initiator.seqState().expectedIn, 2u);
  EXPECT_FALSE(h.initiator.loggedOn());
}

// The answer arrives from above a hole: the report below it still has to come.
TEST(FixInitiatorLogout, AnAnswerAboveAHoleWaitsForTheLostReport)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.logout("end of day", 1 * kSec));
  // The fill at 34=2 is lost, their Logout is 34=3.
  EXPECT_EQ(h.initiator.onFrame(p.admin("5", {{58, "bye"}}, /*seq*/ 3), 1 * kSec), Verdict::Handled);
  EXPECT_EQ(h.count("2"), 1u);
  EXPECT_TRUE(h.initiator.onTick(1 * kSec));
  h.initiator.onFrame(p.execReport(1, "F", "100", /*seq*/ 2, /*possDup*/ true), 2 * kSec);
  ASSERT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(execOrderId(h.reports[0]), 1u);

  // The replay skips the Logout itself, so the deadline ends the session.
  h.initiator.onFrame(p.admin("4", {{123, "Y"}, {36, "4"}}, /*seq*/ 3, /*possDup*/ true), 2 * kSec);
  EXPECT_TRUE(h.initiator.onTick(10 * kSec));
  EXPECT_FALSE(h.initiator.onTick(12 * kSec));
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");
}

TEST(FixInitiatorLogout, ASequenceFaultAfterItKeepsOurReason)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.logout("end of day", 1 * kSec));
  EXPECT_EQ(h.initiator.onFrame(p.execReport(1, "F", "100", /*seq*/ 1), 2 * kSec),
            Verdict::Disconnect);
  EXPECT_TRUE(h.reports.empty());
  EXPECT_EQ(h.count("5"), 1u);
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");
}

// Before the Logon reply there is no session to end politely: the socket can go
// at once, and nothing the venue still sends is delivered.
TEST(FixInitiatorLogout, BeforeTheLogonReplyNoAnswerIsWaitedFor)
{
  Harness h;
  Peer p;
  h.initiator.connect(0);
  ASSERT_TRUE(h.initiator.logout("changed our mind", 1 * kSec));
  EXPECT_EQ(h.count("5"), 1u);
  EXPECT_FALSE(h.initiator.onTick(1 * kSec));
  EXPECT_EQ(h.initiator.onFrame(p.execReport(1, "F", "100"), 1 * kSec), Verdict::Disconnect);
  EXPECT_TRUE(h.reports.empty());
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Refused);
  EXPECT_EQ(h.initiator.sessionDown().text, "changed our mind");
}

// The connection can go before the answer does.
TEST(FixInitiatorLogout, NoAnswerIsWaitedForOnceTheConnectionIsGone)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.logout("end of day", 1 * kSec));
  ASSERT_TRUE(h.initiator.onTick(2 * kSec));
  h.initiator.disconnected("connection closed", 2 * kSec);
  EXPECT_FALSE(h.initiator.onTick(2 * kSec));
  EXPECT_EQ(h.initiator.onFrame(p.execReport(1, "F", "100"), 2 * kSec), Verdict::Disconnect);
  EXPECT_TRUE(h.reports.empty());
}

TEST(FixInitiatorLogout, WithNoSessionItSendsNothingAndTheReasonStands)
{
  {
    SCOPED_TRACE("never connected");
    Harness h;
    EXPECT_FALSE(h.initiator.logout("end of day", 0));
    EXPECT_TRUE(h.sent.empty());
    EXPECT_EQ(h.initiator.seqState().nextOut, 1u);
  }
  {
    SCOPED_TRACE("connection lost");
    Harness h;
    Peer p;
    h.logon(p);
    h.initiator.disconnected("connection closed", 1 * kSec);
    const uint64_t nextOut = h.initiator.seqState().nextOut;
    EXPECT_FALSE(h.initiator.logout("end of day", 2 * kSec));
    EXPECT_EQ(h.count("5"), 0u);
    EXPECT_EQ(h.initiator.seqState().nextOut, nextOut);
    EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
    EXPECT_EQ(h.initiator.sessionDown().text, "connection closed");
    EXPECT_EQ(h.initiator.sessionDown().sinceNs, 1 * kSec);
  }
}

// A session closed by logout() leaves nothing behind for the next one.
TEST(FixInitiatorLogout, TheNextConnectionStartsClean)
{
  Harness h;
  Peer p;
  h.logon(p);
  h.initiator.logout("end of day", 1 * kSec);
  ASSERT_EQ(h.initiator.onFrame(p.admin("5"), 1 * kSec), Verdict::Disconnect);
  EXPECT_EQ(h.initiator.sessionDown().text, "end of day");

  Peer p2;
  h.logon(p2, 5 * kSec);
  ASSERT_TRUE(h.initiator.loggedOn());
  EXPECT_TRUE(h.initiator.submit(order(1, "100", "5"), 5 * kSec));
  h.initiator.onFrame(p2.execReport(1, "0", "100"), 12 * kSec);
  EXPECT_TRUE(h.initiator.onTick(12 * kSec));  // past the first Logout's deadline
  EXPECT_TRUE(h.initiator.loggedOn());
  h.initiator.disconnected("connection closed", 13 * kSec);

  // A refused Logon is still a refused Logon, with their text.
  Peer p3;
  h.initiator.connect(14 * kSec);
  EXPECT_EQ(h.initiator.onFrame(p3.admin("5", {{58, "not authorised"}}), 14 * kSec),
            Verdict::Disconnect);
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::LogonRejected);
  EXPECT_EQ(h.initiator.sessionDown().text, "not authorised");
}

// The second session has a Logout of its own, with its own text and deadline.
TEST(FixInitiatorLogout, TheNextSessionCanBeLoggedOutToo)
{
  Harness h;
  Peer p;
  h.logon(p);
  ASSERT_TRUE(h.initiator.logout("end of day", 1 * kSec));
  ASSERT_EQ(h.initiator.onFrame(p.admin("5"), 1 * kSec), Verdict::Disconnect);

  Peer p2;
  h.logon(p2, 20 * kSec);
  ASSERT_TRUE(h.initiator.loggedOn());
  ASSERT_TRUE(h.initiator.logout("maintenance", 21 * kSec));
  EXPECT_EQ(h.count("5"), 2u);
  fix::Fields f;
  ASSERT_TRUE(h.last("5", f));
  EXPECT_EQ(f[58], "maintenance");
  EXPECT_FALSE(h.initiator.loggedOn());
  EXPECT_FALSE(h.initiator.submit(order(1, "100", "5"), 21 * kSec));
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Lost);
  EXPECT_EQ(h.initiator.sessionDown().text, "maintenance");
  EXPECT_TRUE(h.initiator.onTick(30 * kSec));
  EXPECT_FALSE(h.initiator.onTick(32 * kSec));
}

// ---- HeartBtInt (108) in the reply -------------------------------------------

namespace
{
// Log on with `configured` seconds of our own; `reply108` is the raw text of 108
// in the answer, nullptr for an answer without the field.
void logonWithHeartBtInt(Harness& h, Peer& p, const char* reply108)
{
  h.initiator.connect(0);
  std::vector<std::pair<int, std::string>> fields{{98, "0"}, {141, "Y"}};
  if (reply108 != nullptr)
  {
    fields.emplace_back(108, reply108);
  }
  h.initiator.onFrame(p.admin("A", fields), 0);
}

fix::FixInitiatorConfig heartBtIntConfig(uint32_t seconds)
{
  fix::FixInitiatorConfig c = Harness::defaults();
  c.heartBtIntSec = seconds;
  return c;
}

// The timers of a session with a non-zero interval: a Heartbeat after one
// interval, a TestRequest after 1.2, the end after 1.2 more.
void expectTimersRunAt(Harness& h, int64_t intervalNs)
{
  EXPECT_TRUE(h.initiator.onTick(intervalNs - kSec));
  EXPECT_EQ(h.count("0"), 0u);
  EXPECT_TRUE(h.initiator.onTick(intervalNs + kMs));
  EXPECT_EQ(h.count("0"), 1u);
  EXPECT_EQ(h.count("1"), 0u);
  const int64_t probeAt = intervalNs + intervalNs / 5 + kMs;
  EXPECT_TRUE(h.initiator.onTick(probeAt));
  EXPECT_EQ(h.count("1"), 1u);
  EXPECT_FALSE(h.initiator.onTick(probeAt + intervalNs + intervalNs / 5 + kMs));
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::HeartbeatMissed);
}
}  // namespace

TEST(FixInitiatorHeartBtInt, ZeroMeansNoTimersAndNoEndBySilence)
{
  struct Case
  {
    const char* name;
    uint32_t configured;
    const char* reply108;
  };
  const Case cases[] = {{"configured 10, reply 0", 10, "0"},
                        {"configured 0, reply 0", 0, "0"},
                        {"configured 0, no 108 in the reply", 0, nullptr}};
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    Harness h{heartBtIntConfig(c.configured)};
    Peer p;
    logonWithHeartBtInt(h, p, c.reply108);
    ASSERT_TRUE(h.initiator.loggedOn());
    EXPECT_EQ(h.initiator.negotiatedHeartBtIntSec(), 0u);
    const size_t before = h.sent.size();
    for (int64_t t = 1; t <= 600; ++t)
    {
      ASSERT_TRUE(h.initiator.onTick(t * kSec)) << "at " << t << " s";
    }
    EXPECT_TRUE(h.initiator.onTick(86'400 * kSec));
    EXPECT_EQ(h.sent.size(), before);
    EXPECT_TRUE(h.initiator.loggedOn());

    h.initiator.onFrame(p.admin("1", {{112, "probe"}}), 86'400 * kSec);
    ASSERT_EQ(h.sent.size(), before + 1);
    fix::Fields f = fix::parseFields(h.sent.back());
    EXPECT_EQ(f[35], "0");
    EXPECT_EQ(f[112], "probe");
    EXPECT_TRUE(h.initiator.submit(order(1, "100", "5"), 86'400 * kSec));
  }
}

TEST(FixInitiatorHeartBtInt, ZeroStillLimitsTheResendRequestToOnceIn30Seconds)
{
  Harness h{heartBtIntConfig(0)};
  Peer p;
  logonWithHeartBtInt(h, p, "0");
  ASSERT_TRUE(h.initiator.loggedOn());
  const int64_t t0 = 100 * kSec;
  uint64_t seq = 3;  // 2 is lost and never replayed
  h.initiator.onFrame(p.execReport(1, "0", "100", seq++), t0);
  EXPECT_EQ(h.count("2"), 1u);
  for (int64_t s = 1; s < 30; ++s)
  {
    h.initiator.onFrame(p.execReport(1, "0", "100", seq++), t0 + s * kSec);
    h.initiator.onTick(t0 + s * kSec);
  }
  EXPECT_EQ(h.count("2"), 1u);
  h.initiator.onFrame(p.execReport(1, "0", "100", seq++), t0 + 30 * kSec + kMs);
  EXPECT_EQ(h.count("2"), 2u);
  h.initiator.onFrame(p.execReport(1, "0", "100", seq++), t0 + 59 * kSec);
  EXPECT_EQ(h.count("2"), 2u);
  EXPECT_TRUE(h.reports.empty());
}

TEST(FixInitiatorHeartBtInt, AnOpenHoleIsAskedForAgainAfterEachInterval)
{
  Harness h;
  Peer p;
  h.logon(p);        // 108=10
  uint64_t seq = 3;  // 2 is lost and never replayed
  auto requestsAfterAMessageAt = [&](int64_t now)
  {
    h.initiator.onFrame(p.execReport(1, "0", "100", seq++), now);
    return h.count("2");
  };
  EXPECT_EQ(requestsAfterAMessageAt(0), 1u);
  EXPECT_EQ(requestsAfterAMessageAt(9 * kSec), 1u);
  EXPECT_EQ(requestsAfterAMessageAt(10 * kSec + kMs), 2u);
  EXPECT_EQ(requestsAfterAMessageAt(19 * kSec), 2u);
  EXPECT_EQ(requestsAfterAMessageAt(20 * kSec + 2 * kMs), 3u);
}

TEST(FixInitiatorHeartBtInt, TheLogonReplyIsStillWaitedForWithAZeroInterval)
{
  Harness h{heartBtIntConfig(0)};
  h.initiator.connect(0);
  fix::Fields f;
  ASSERT_TRUE(h.last("A", f));
  EXPECT_EQ(f[108], "0");
  EXPECT_TRUE(h.initiator.onTick(5 * kSec));
  EXPECT_FALSE(h.initiator.onTick(11 * kSec));
  EXPECT_EQ(h.initiator.sessionDown().reason, SessionDownReason::Refused);
}

TEST(FixInitiatorHeartBtInt, TheReplyTurnsTimersOnWhenWeProposedNone)
{
  Harness h{heartBtIntConfig(0)};
  Peer p;
  logonWithHeartBtInt(h, p, "30");
  ASSERT_TRUE(h.initiator.loggedOn());
  EXPECT_EQ(h.initiator.negotiatedHeartBtIntSec(), 30u);
  expectTimersRunAt(h, 30 * kSec);
}

TEST(FixInitiatorHeartBtInt, AnAbsentOrUnusableValueKeepsTheConfiguredOne)
{
  for (const char* reply : {static_cast<const char*>(nullptr), "-5", "abc", "", "7x"})
  {
    SCOPED_TRACE(reply == nullptr ? "no 108" : reply);
    {
      Harness h{heartBtIntConfig(10)};
      Peer p;
      logonWithHeartBtInt(h, p, reply);
      ASSERT_TRUE(h.initiator.loggedOn());
      EXPECT_EQ(h.initiator.negotiatedHeartBtIntSec(), 10u);
      expectTimersRunAt(h, 10 * kSec);
    }
    {
      Harness h{heartBtIntConfig(0)};
      Peer p;
      logonWithHeartBtInt(h, p, reply);
      ASSERT_TRUE(h.initiator.loggedOn());
      EXPECT_EQ(h.initiator.negotiatedHeartBtIntSec(), 0u);
      EXPECT_TRUE(h.initiator.onTick(3600 * kSec));
      EXPECT_EQ(h.count("0") + h.count("1"), 0u);
    }
  }
}

// 18446744074 seconds in nanoseconds is 2^64 plus 0.29 s. The timers must not
// see the 0.29 s.
TEST(FixInitiatorHeartBtInt, AHugeValueMeansALongIntervalNotAShortOne)
{
  for (const char* reply : {"18446744074", "99999999999999999999999"})
  {
    SCOPED_TRACE(reply);
    Harness h{heartBtIntConfig(10)};
    Peer p;
    logonWithHeartBtInt(h, p, reply);
    ASSERT_TRUE(h.initiator.loggedOn());
    for (int64_t t = 1; t <= 600; ++t)
    {
      ASSERT_TRUE(h.initiator.onTick(t * kSec)) << "at " << t << " s";
    }
    EXPECT_EQ(h.count("0") + h.count("1"), 0u);
  }
}

// Without 108 in the reply the interval is the one we proposed on this Logon, not
// the one the previous session had agreed on.
TEST(FixInitiatorHeartBtInt, AnAgreedZeroDoesNotOutliveItsSession)
{
  Harness h{heartBtIntConfig(10)};
  Peer first;
  logonWithHeartBtInt(h, first, "0");
  ASSERT_EQ(h.initiator.negotiatedHeartBtIntSec(), 0u);
  h.initiator.disconnected("connection closed", 0);

  Peer second;
  logonWithHeartBtInt(h, second, nullptr);
  ASSERT_TRUE(h.initiator.loggedOn());
  fix::Fields logon;
  ASSERT_TRUE(h.last("A", logon));
  ASSERT_EQ(logon[108], "10");
  ASSERT_EQ(h.initiator.negotiatedHeartBtIntSec(), 10u);
  expectTimersRunAt(h, 10 * kSec);
}

// ---- order types -------------------------------------------------------------

namespace
{
struct OrdTypeCase
{
  OrderType type;
  const char* ordType;  // tag 40, nullptr when FIX 4.4 has no value for it
};

const OrdTypeCase kOrdTypes[] = {
    {OrderType::MARKET, "1"},
    {OrderType::LIMIT, "2"},
    {OrderType::ICEBERG, "2"},
    {OrderType::STOP_MARKET, "3"},
    {OrderType::STOP_LIMIT, "4"},
    {OrderType::TAKE_PROFIT_MARKET, nullptr},
    {OrderType::TAKE_PROFIT_LIMIT, nullptr},
    {OrderType::TRAILING_STOP, nullptr},
};
}  // namespace

TEST(FixOrderTypes, OnlyTypesFix44HasAreEncodedAndSent)
{
  for (const OrdTypeCase& c : kOrdTypes)
  {
    SCOPED_TRACE(static_cast<int>(c.type));
    fix::NewOrderRequest o = order(7, "110", "5");
    o.type = c.type;
    o.triggerPrice = Price::fromDouble(109);
    fix::CancelReplaceRequest r = replaceOf(1, 8);
    r.type = c.type;

    const std::string newOrder = fix::ClientCodec::encode(o);
    const std::string amend = fix::ClientCodec::encode(r);
    const std::string framed =
        fix::ClientCodec::encodeSequenced(o, 2, "CLIENT", "VENUE", fix::sendingTime(0));

    Harness h;
    Peer p;
    h.logon(p);
    const size_t before = h.sent.size();
    const bool submitted = h.initiator.submit(o, 0);
    const bool replaced = h.initiator.replace(r, 0);

    if (c.ordType == nullptr)
    {
      EXPECT_TRUE(newOrder.empty());
      EXPECT_TRUE(amend.empty());
      EXPECT_TRUE(framed.empty());
      EXPECT_FALSE(submitted);
      EXPECT_FALSE(replaced);
      EXPECT_EQ(h.sent.size(), before);
      EXPECT_TRUE(h.unsent.empty());
      EXPECT_TRUE(h.initiator.loggedOn());
      // No number was used, so there is nothing to fill later.
      EXPECT_EQ(h.initiator.seqState().nextOut, 2u);
      ASSERT_TRUE(h.initiator.submit(order(9, "100", "5"), 0));
      EXPECT_EQ(fix::msgSeqNum(h.sent.back()), 2u);
      continue;
    }
    EXPECT_EQ(fix::parseFields(newOrder)[40], c.ordType);
    EXPECT_EQ(fix::parseFields(amend)[40], c.ordType);
    EXPECT_EQ(fix::parseFields(framed)[40], c.ordType);
    EXPECT_TRUE(submitted);
    EXPECT_TRUE(replaced);
    ASSERT_EQ(h.sent.size(), before + 2);
    fix::Fields d = fix::parseFields(h.sent[before]);
    EXPECT_EQ(d[35], "D");
    EXPECT_EQ(d[40], c.ordType);
    EXPECT_EQ(d[34], "2");
    fix::Fields g = fix::parseFields(h.sent[before + 1]);
    EXPECT_EQ(g[35], "G");
    EXPECT_EQ(g[40], c.ordType);
    EXPECT_EQ(g[34], "3");
  }
}

// ---- the executor over a session ---------------------------------------------

namespace
{
using Tags = std::vector<std::pair<int, std::string>>;

struct ExecutorHarness : Harness
{
  Peer peer;
  fix::FixRoutableExecutor exec{initiator};
  std::vector<std::optional<OrderId>> about;  // what onReport() answered

  explicit ExecutorHarness(fix::FixInitiatorConfig cfg = Harness::defaults()) : Harness(cfg)
  {
    exec.setClock([]
                  { return int64_t{0}; });
    initiator.setReportHandler(
        [this](const fix::InboundReport& r)
        {
          reports.push_back(r);
          about.push_back(exec.onReport(r));
        });
    logonContinuingOrFresh(cfg);
  }

  void logonContinuingOrFresh(const fix::FixInitiatorConfig& cfg)
  {
    if (cfg.resetSeqNumOnLogon)
    {
      logon(peer);
      return;
    }
    logonContinuing(*this, peer, 0);
  }

  bool submit(OrderId id)
  {
    return exec.submit(1, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(5), id);
  }

  void report(OrderId id, const char* execType, const char* ordStatus)
  {
    // The venue's own id (37) differs from ours (11).
    initiator.onFrame(peer.admin("8", {{37, std::to_string(id + 9000)},
                                       {11, std::to_string(id)},
                                       {55, "1"},
                                       {54, "1"},
                                       {150, execType},
                                       {39, ordStatus},
                                       {32, "1"},
                                       {31, "100"}}),
                      0);
  }
};
}  // namespace

TEST(FixRoutableExecutor, AnOrderIsForgottenOnAnyReportWithAFinalStatus)
{
  struct Case
  {
    const char* execType;
    const char* ordStatus;
    bool working;
  };
  const Case cases[] = {
      {"F", "2", false},  // the last fill, reported as a trade
      {"2", "2", false},  // the same fill in FIX 4.2 words
      {"4", "4", false},
      {"8", "8", false},
      {"C", "C", false},
      {"I", "2", false},  // the answer to a status request
      {"I", "4", false},
      {"I", "8", false},
      {"0", "0", true},
      {"A", "A", true},  // pending new
      {"F", "1", true},
      {"1", "1", true},
      {"5", "0", true},
      {"5", "1", true},
      {"5", "5", true},  // replaced, in FIX 4.2 words
      {"U", "0", true},  // a fill held for the maker's decision
      {"U", "1", true},
      {"H", "0", true},  // the held fill does not stand
      {"H", "1", true},
      {"6", "6", true},  // pending cancel
      {"E", "E", true},  // pending replace
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(std::string("150=") + c.execType + " 39=" + c.ordStatus);
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    ASSERT_TRUE(h.submit(78));
    ASSERT_EQ(h.exec.liveOrderCount(), 2u);

    h.report(77, c.execType, c.ordStatus);
    ASSERT_EQ(h.reports.size(), 1u);
    EXPECT_EQ(h.exec.liveOrderCount(), c.working ? 2u : 1u);

    const size_t before = h.count("F");
    EXPECT_EQ(h.exec.cancel(77), c.working);
    EXPECT_EQ(h.count("F"), before + (c.working ? 1u : 0u));
    EXPECT_TRUE(h.exec.cancel(78));  // the other order is untouched
  }
}

// A report without 39: ExecType alone still says that the order is over.
TEST(FixRoutableExecutor, AFinalExecTypeIsEnoughWithoutAnOrdStatus)
{
  const std::pair<const char*, size_t> cases[] = {{"2", 0}, {"4", 0}, {"8", 0}, {"0", 1}, {"F", 1}};
  for (const auto& [execType, left] : cases)
  {
    SCOPED_TRACE(std::string("150=") + execType);
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    h.initiator.onFrame(h.peer.admin("8", {{37, "9077"}, {11, "77"}, {55, "1"}, {150, execType}}), 0);
    ASSERT_EQ(h.reports.size(), 1u);
    EXPECT_EQ(h.exec.liveOrderCount(), left);
  }
}

// Without 11 the report names the order by 37 alone.
TEST(FixRoutableExecutor, AFinalReportWithoutClOrdIdIsMatchedByOrderId)
{
  ExecutorHarness h;
  ASSERT_TRUE(h.submit(77));
  ASSERT_TRUE(h.submit(78));
  h.initiator.onFrame(h.peer.admin("8", {{37, "77"}, {55, "1"}, {150, "F"}, {39, "2"}}), 0);
  ASSERT_EQ(h.reports.size(), 1u);
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);
  EXPECT_FALSE(h.exec.cancel(77));
  EXPECT_TRUE(h.exec.cancel(78));
}

TEST(FixRoutableExecutor, AnOrderStaysThroughPartialFillsUntilTheLastOne)
{
  ExecutorHarness h;
  ASSERT_TRUE(h.submit(77));
  h.report(77, "0", "0");
  h.report(77, "F", "1");
  h.report(77, "U", "1");
  h.report(77, "H", "1");
  h.report(77, "F", "1");
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);
  h.report(77, "F", "2");
  EXPECT_EQ(h.exec.liveOrderCount(), 0u);
}

TEST(FixRoutableExecutor, AnswersSayWhetherTheMessageLeft)
{
  ExecutorHarness h;
  IRoutableExecutor& sink = h.exec;

  h.failWrites = 1;
  EXPECT_FALSE(sink.submit(1, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(5), 76));
  EXPECT_EQ(h.exec.liveOrderCount(), 0u);  // never sent, so nothing is working
  EXPECT_FALSE(sink.cancel(76));

  EXPECT_TRUE(sink.submit(1, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(5), 77));
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);

  // A cancel that did not leave: the order still works and can be cancelled.
  h.failWrites = 1;
  EXPECT_FALSE(sink.cancel(77));
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);
  EXPECT_TRUE(sink.cancel(77));

  // No such order: nothing is written.
  const size_t before = h.sent.size();
  EXPECT_FALSE(sink.cancel(4242));
  EXPECT_FALSE(h.exec.replace(4242, Price::fromDouble(99).raw(), Quantity::fromDouble(1).raw()));
  EXPECT_EQ(h.sent.size(), before);

  EXPECT_TRUE(h.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(1).raw()));
  EXPECT_EQ(h.sent.size(), before + 1);

  // The session is down: false three times, and the working order is kept.
  h.initiator.logout("end of day", 0);
  const size_t after = h.sent.size();
  EXPECT_FALSE(h.submit(78));
  EXPECT_FALSE(sink.cancel(77));
  EXPECT_FALSE(h.exec.replace(77, Price::fromDouble(98).raw(), Quantity::fromDouble(2).raw()));
  EXPECT_EQ(h.sent.size(), after);
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);
}

TEST(FixRoutableExecutor, AnUnsentReplaceDoesNotChangeTheQuantityOfTheNextCancel)
{
  auto replaceTo = [](ExecutorHarness& h, double qty)
  { return h.exec.replace(77, Price::fromDouble(99.5).raw(), Quantity::fromDouble(qty).raw()); };
  auto cancelledQuantity = [](ExecutorHarness& h)
  {
    EXPECT_TRUE(h.exec.cancel(77));
    fix::Fields f;
    EXPECT_TRUE(h.last("F", f));
    return f[38];
  };
  {
    SCOPED_TRACE("the only replace failed");
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    h.failWrites = 1;
    EXPECT_FALSE(replaceTo(h, 3));
    EXPECT_EQ(cancelledQuantity(h), "5");
  }
  {
    SCOPED_TRACE("a sent replace");
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    EXPECT_TRUE(replaceTo(h, 3));
    EXPECT_EQ(cancelledQuantity(h), "3");
  }
  {
    SCOPED_TRACE("a sent replace, then a failed one");
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    EXPECT_TRUE(replaceTo(h, 3));
    h.failWrites = 1;
    EXPECT_FALSE(replaceTo(h, 8));
    EXPECT_EQ(cancelledQuantity(h), "3");
  }
  {
    SCOPED_TRACE("refused while the session was down");
    ExecutorHarness h{continuingConfig()};
    ASSERT_TRUE(h.submit(77));
    h.initiator.disconnected("connection closed", 0);
    EXPECT_FALSE(replaceTo(h, 3));
    logonContinuing(h, h.peer, 1 * kSec);
    ASSERT_TRUE(h.initiator.loggedOn());
    EXPECT_EQ(cancelledQuantity(h), "5");
  }
}

// An order is called and sized as the venue has it. A replace on its way counts
// for the request behind it, until the venue refuses the replace.
TEST(FixRoutableExecutor, TheNextRequestHasTheNameAndTheQuantityTheOrderHasThen)
{
  struct Scene : ExecutorHarness
  {
    std::vector<fix::Fields> asked;  // the replaces, as sent
    size_t answered{0};

    Scene() { EXPECT_TRUE(submit(77)); }

    void ask(double qty)
    {
      EXPECT_TRUE(exec.replace(77, Price::fromDouble(99.5).raw(), Quantity::fromDouble(qty).raw()));
      asked.push_back(fix::parseFields(sent.back()));
      EXPECT_EQ(asked.back()[35], "G");
    }
    void refused(Tags names, const char* responseTo = "2", const char* reason = "99")
    {
      names.insert(names.end(), {{39, "0"}, {434, responseTo}, {102, reason}});
      initiator.onFrame(peer.admin("9", names), 0);
    }
    void taken(Tags names)
    {
      names.insert(names.end(), {{55, "1"}, {150, "5"}, {39, "0"}});
      initiator.onFrame(peer.admin("8", names), 0);
    }
    // The answers to the replaces, in turn.
    void refuse(const char* reason = "99")
    {
      fix::Fields& r = asked.at(answered++);
      refused({{37, "NONE"}, {11, r[11]}, {41, r[41]}}, "2", reason);
      EXPECT_EQ(about.back(), 77u);
    }
    void take()
    {
      fix::Fields& r = asked.at(answered++);
      taken({{37, "9077"}, {11, r[11]}, {41, r[41]}});
      EXPECT_EQ(about.back(), 77u);
    }
    fix::Fields cancel()
    {
      EXPECT_TRUE(exec.cancel(77));
      return fix::parseFields(sent.back());
    }
    // A cancel sent now, which the venue refuses.
    void refuseCancel(const char* reason)
    {
      fix::Fields f = cancel();
      refused({{11, f[11]}, {41, f[41]}}, "1", reason);
      EXPECT_EQ(about.back(), 77u);
    }
  };
  struct Case
  {
    const char* what;
    std::function<void(Scene&)> play;
    const char* quantity;
    int goesBy;  // 0 = its number, else the replace with that number
  };
  const Case cases[] = {
      {"never replaced", [](Scene&) {}, "5", 0},
      {"no answer yet", [](Scene& s)
       { s.ask(3); }, "3", 1},
      {"refused", [](Scene& s)
       { s.ask(3); s.refuse(); }, "5", 0},
      {"refused, the order is unknown", [](Scene& s)
       { s.ask(3); s.refuse("1"); }, "5", 0},
      {"taken", [](Scene& s)
       { s.ask(3); s.take(); }, "3", 1},
      {"taken, then the next one refused", [](Scene& s)
       { s.ask(3); s.take(); s.ask(8); s.refuse(); }, "3", 1},
      {"refused, then the next one taken", [](Scene& s)
       { s.ask(3); s.refuse(); s.ask(8); s.take(); }, "8", 2},
      {"two on their way, no answer yet", [](Scene& s)
       { s.ask(3); s.ask(8); }, "8", 2},
      {"two on their way, both refused", [](Scene& s)
       { s.ask(3); s.ask(8); s.refuse(); s.refuse("1"); }, "5", 0},
      {"two on their way, the first refused", [](Scene& s)
       { s.ask(3); s.ask(8); s.refuse(); }, "5", 0},
      {"two on their way, the first taken", [](Scene& s)
       { s.ask(3); s.ask(8); s.take(); }, "8", 2},
      {"two on their way, both taken", [](Scene& s)
       { s.ask(3); s.ask(8); s.take(); s.take(); }, "8", 2},
      {"two on their way, the second refused", [](Scene& s)
       { s.ask(3); s.ask(8); s.take(); s.refuse(); }, "3", 1},
      {"two on their way, the first refused, the second taken", [](Scene& s)
       { s.ask(3); s.ask(8); s.refuse(); s.take(); }, "8", 2},
      {"the second answered, the first never", [](Scene& s)
       { s.ask(3); s.ask(8); s.answered = 1; s.take(); }, "8", 2},
      {"three on their way, the third never answered", [](Scene& s)
       { s.ask(3); s.ask(8); s.ask(9); s.take(); s.take(); }, "9", 3},
      {"the replace is never answered, the cancel refused for another reason", [](Scene& s)
       { s.ask(3); s.refuseCancel("99"); }, "5", 0},
      {"the replace is never answered, the cancel refused as too late", [](Scene& s)
       { s.ask(3); s.refuseCancel("0"); }, "5", 0},
      {"the replace is never answered, the cancel refused without a reason", [](Scene& s)
       {
         s.ask(3);
         fix::Fields f = s.cancel();
         s.initiator.onFrame(s.peer.admin("9", {{11, f[11]}, {41, f[41]}, {39, "0"}, {434, "1"}}), 0); }, "5", 0},
      {"the replace is never answered, the next one refused for its price", [](Scene& s)
       { s.ask(3); s.ask(8); s.answered = 1; s.refuse(); }, "5", 0},
      {"the replace is never answered, the cancel declined as a message", [](Scene& s)
       {
         s.ask(3);
         fix::Fields f = s.cancel();
         s.initiator.onFrame(s.peer.admin("j", {{45, "4"}, {372, "F"}, {379, f[11]}, {380, "3"}}), 0);
         EXPECT_EQ(s.about.back(), 77u); }, "5", 0},
      {"the replace is never answered, the refused cancel has no name but the order's", [](Scene& s)
       { s.ask(3); fix::Fields f = s.cancel(); s.refused({{11, "DESK"}, {41, f[41]}}, "1"); }, "5", 0},
      {"the second replace is never answered, the cancel refused under the venue's number", [](Scene& s)
       { s.ask(3); s.take(); s.ask(8); s.cancel(); s.refused({{37, "9077"}}, "1"); }, "3", 1},
      {"the replace is never answered, 41 of the refusal is not ours", [](Scene& s)
       { s.ask(3); fix::Fields f = s.cancel(); s.refused({{11, f[11]}, {41, "DESK"}}, "1"); }, "5", 0},
      {"two cancels, the refusal says by 41 alone which one", [](Scene& s)
       { s.cancel(); s.ask(3); fix::Fields f = s.cancel(); s.refused({{41, f[41]}}, "1"); }, "5", 0},
      {"the second taken, the first never answered, then one taken without a name", [](Scene& s)
       {
         s.ask(3);
         s.ask(8);
         s.answered = 1;
         s.take();
         s.ask(9);
         s.taken({{41, s.asked[1][11]}});
         s.refuseCancel("99"); }, "9", 3},
      {"refused under either name", [](Scene& s)
       { s.ask(3); s.refuseCancel("99"); s.refuseCancel("99"); }, "3", 1},
      {"refused under either name, then once more", [](Scene& s)
       { s.ask(3); s.refuseCancel("99"); s.refuseCancel("1"); s.refuseCancel("99"); }, "5", 0},
      {"refused under either name, pending the second time", [](Scene& s)
       { s.ask(3); s.refuseCancel("99"); s.refuseCancel("3"); }, "5", 0},
      {"the replace is taken after all", [](Scene& s)
       { s.ask(3); s.refuseCancel("99"); s.take(); }, "3", 1},
      {"the replace is refused after all", [](Scene& s)
       { s.ask(3); s.refuseCancel("99"); s.refuse(); s.refuseCancel("99"); }, "5", 0},
      {"two cancels under the name of a replace, both refused", [](Scene& s)
       {
         s.ask(3);
         fix::Fields a = s.cancel();
         fix::Fields b = s.cancel();
         s.refused({{11, a[11]}, {41, a[41]}}, "1", "1");
         s.refused({{11, b[11]}, {41, b[41]}}, "1", "1"); }, "5", 0},
      {"a cancel refused because a replace is pending", [](Scene& s)
       { s.ask(3); s.refuseCancel("3"); }, "3", 1},
      {"the venue never saw the replace", [](Scene& s)
       { s.ask(3); s.refuseCancel("1"); }, "5", 0},
      {"the venue never saw the second replace", [](Scene& s)
       { s.ask(3); s.take(); s.ask(8); s.refuseCancel("1"); }, "3", 1},
      {"neither of two is answered", [](Scene& s)
       { s.ask(3); s.ask(8); s.refuseCancel("1"); }, "3", 1},
      {"neither of two is answered, two cancels refused", [](Scene& s)
       { s.ask(3); s.ask(8); s.refuseCancel("1"); s.refuseCancel("1"); }, "5", 0},
      {"neither of two is answered, three cancels refused", [](Scene& s)
       { s.ask(3); s.ask(8); s.refuseCancel("1"); s.refuseCancel("1"); s.refuseCancel("1"); }, "8", 2},
      {"the venue never saw the first, the second names it", [](Scene& s)
       { s.ask(3); s.ask(8); s.answered = 1; s.refuse("1"); }, "5", 0},
      {"a cancel refused as unknown with a replace behind it", [](Scene& s)
       {
         s.ask(3);
         fix::Fields f = s.cancel();
         s.ask(8);
         s.refused({{11, f[11]}, {41, f[41]}}, "1", "1"); }, "5", 0},
      {"a cancel refused as unknown, no replace on its way", [](Scene& s)
       { s.ask(3); s.take(); s.refuseCancel("1"); }, "3", 1},
      {"refused once more than asked", [](Scene& s)
       { s.ask(3); s.take(); s.answered = 0; s.refuse(); }, "3", 1},
      {"another order's replace is refused", [](Scene& s)
       { EXPECT_TRUE(s.submit(78)); s.ask(3); s.refused({{11, "78"}, {41, "78"}}); }, "3", 1},
      {"a replace sent through the initiator is refused", [](Scene& s)
       { s.ask(3); s.refused({{11, "500"}, {41, "77"}}); }, "3", 1},
      {"a replace sent through the initiator is taken", [](Scene& s)
       { s.ask(3); s.taken({{11, "500"}, {41, "77"}}); }, "3", 1},
      {"taken without a name for the request", [](Scene& s)
       { s.ask(3); s.ask(8); s.taken({{41, "77"}}); s.answered = 1; s.refuse(); }, "3", 1},
      {"taken without a name for the request, a cancel refused as unknown", [](Scene& s)
       { s.ask(3); s.taken({{41, "77"}}); s.refuseCancel("1"); }, "3", 1},
      {"a cancel sent before a replace is refused after it", [](Scene& s)
       {
         fix::Fields f = s.cancel();
         s.ask(3);
         s.take();
         s.refused({{11, f[11]}, {41, "DESK"}}, "1");
         EXPECT_EQ(s.about.back(), 77u); }, "3", 1},
      {"refused without a name for the request", [](Scene& s)
       { s.ask(3); s.refused({{11, "DESK"}, {41, "77"}}); }, "5", 0},
      {"a cancel refused without a name for the request", [](Scene& s)
       { s.ask(3); s.refused({{11, "DESK"}, {41, "77"}}, "1"); }, "3", 1},
      {"refused under the venue's number alone", [](Scene& s)
       { s.ask(3); s.take(); s.ask(8); s.refused({{37, "9077"}, {11, "DESK"}, {41, "DESK"}}); }, "3", 1},
      {"refused for an order of someone else", [](Scene& s)
       {
         s.ask(3);
         s.refused({{37, "77"}, {11, "DESK"}, {41, "DESK"}});
         EXPECT_EQ(s.about.back(), std::nullopt); }, "3", 1},
      {"declined as a message", [](Scene& s)
       {
         s.ask(3);
         s.initiator.onFrame(s.peer.admin("j", {{45, "3"}, {372, "G"}, {379, s.asked[0][11]}, {380, "3"}}), 0);
         EXPECT_EQ(s.about.back(), 77u); }, "5", 0},
      {"another message declined", [](Scene& s)
       {
         s.ask(3);
         s.initiator.onFrame(s.peer.admin("j", {{45, "3"}, {372, "G"}, {379, "500"}, {380, "3"}}), 0);
         EXPECT_EQ(s.about.back(), std::nullopt); }, "3", 1},
      {"a pending replace is not taken yet", [](Scene& s)
       {
         s.ask(3);
         s.initiator.onFrame(s.peer.admin("8", {{11, s.asked[0][11]}, {41, "77"}, {55, "1"}, {150, "E"}, {39, "E"}}), 0);
         s.refuse(); }, "5", 0},
      {"filled under the new name before the answer", [](Scene& s)
       {
         s.ask(3);
         s.initiator.onFrame(s.peer.admin("8", {{11, s.asked[0][11]}, {55, "1"}, {150, "F"}, {39, "1"}}), 0);
         EXPECT_EQ(s.about.back(), 77u);
         s.take(); }, "3", 1},
      {"entered again under its number", [](Scene& s)
       { s.ask(3); EXPECT_TRUE(s.submit(77)); }, "5", 0},
      {"a replace that was not sent", [](Scene& s)
       {
         s.failWrites = 1;
         EXPECT_FALSE(s.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(9).raw())); }, "5", 0},
      {"refused, then a replace that was not sent", [](Scene& s)
       {
         s.ask(3);
         s.refuse();
         s.failWrites = 1;
         EXPECT_FALSE(s.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(9).raw())); }, "5", 0},
      {"a cancel that was not sent", [](Scene& s)
       { s.ask(3); s.failWrites = 1; EXPECT_FALSE(s.exec.cancel(77)); }, "3", 1},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    Scene s;
    c.play(s);
    fix::Fields f = s.cancel();
    EXPECT_EQ(f[35], "F");
    EXPECT_EQ(f[38], c.quantity);
    EXPECT_EQ(f[41], c.goesBy == 0 ? "77" : s.asked.at(static_cast<size_t>(c.goesBy) - 1)[11]);
  }
}

// No two requests of a session share a ClOrdID, and none has one an order has.
TEST(FixRoutableExecutor, EveryCancelAndReplaceHasANameOfItsOwn)
{
  constexpr int64_t kNow = 1'798'848'000'000'000'000;  // 2027-01-02
  struct Case
  {
    const char* what;
    std::vector<int64_t> clock;
    std::vector<uint64_t> names;
  };
  constexpr uint64_t kFirst = 1'000'000'000'000'000'000;
  const Case cases[] = {
      {"it goes on", {kNow, kNow + 7, kNow + 9}, {kNow, kNow + 7, kNow + 9}},
      {"it stands still", {kNow, kNow, kNow}, {kNow, kNow + 1, kNow + 2}},
      {"it goes back", {kNow, kNow - 1000, kNow + 1}, {kNow, kNow + 1, kNow + 2}},
      {"it counts from its own start", {0, 5, 6}, {kFirst, kFirst + 1, kFirst + 2}},
      {"it is below zero", {-1, -1, kNow}, {kFirst, kFirst + 1, kNow}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    ExecutorHarness h;
    // A second account over the same session.
    fix::FixRoutableExecutor other{h.initiator, 2};
    int64_t now = 0;
    h.exec.setClock([&now]
                    { return now; });
    other.setClock([&now]
                   { return now; });
    ASSERT_TRUE(h.submit(1));
    ASSERT_TRUE(other.submit(1, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(5), 2));
    std::vector<uint64_t> names;
    for (size_t i = 0; i < c.clock.size(); ++i)
    {
      now = c.clock[i];
      ASSERT_TRUE(i == 0   ? h.exec.cancel(1)
                  : i == 1 ? other.cancel(2)
                           : h.exec.replace(1, Price::fromDouble(99).raw(), Quantity::fromDouble(1).raw()));
      names.push_back(std::stoull(fix::parseFields(h.sent.back())[11]));
    }
    EXPECT_EQ(names, c.names);
  }
}

TEST(FixInitiatorNames, ManyThreadsGetDifferentOnes)
{
  Harness h;
  constexpr size_t kThreads = 4;
  constexpr size_t kEach = 50'000;
  std::vector<std::vector<uint64_t>> got(kThreads);
  std::atomic<size_t> ready{0};
  std::vector<std::thread> threads;
  for (std::vector<uint64_t>& mine : got)
  {
    threads.emplace_back(
        [&]
        {
          mine.reserve(kEach);
          ++ready;
          while (ready.load() != kThreads)
          {
            std::this_thread::yield();
          }
          for (size_t i = 0; i < kEach; ++i)
          {
            mine.push_back(h.initiator.newClOrdId(0));
          }
        });
  }
  for (std::thread& t : threads)
  {
    t.join();
  }
  std::set<uint64_t> names;
  for (const std::vector<uint64_t>& mine : got)
  {
    EXPECT_TRUE(std::is_sorted(mine.begin(), mine.end()));
    names.insert(mine.begin(), mine.end());
  }
  EXPECT_EQ(names.size(), kThreads * kEach);
}

// The venue does not take the message that enters the order: there is no order.
TEST(FixRoutableExecutor, AnOrderDeclinedAsAMessageIsOver)
{
  ExecutorHarness h;
  ASSERT_TRUE(h.submit(77));
  ASSERT_TRUE(h.submit(78));
  const auto cancel = [&h]
  {
    EXPECT_TRUE(h.exec.cancel(78));
    return fix::parseFields(h.sent.back())[11];
  };
  const auto declined = [&h](const char* type, const std::string& name)
  {
    h.initiator.onFrame(h.peer.admin("j", {{45, "3"}, {372, type}, {379, name}, {380, "3"}}), 0);
    return h.about.back();
  };
  EXPECT_EQ(declined("F", cancel()), 78u);
  EXPECT_EQ(declined("D", cancel()), 78u);
  EXPECT_EQ(declined("F", "78"), 78u);
  EXPECT_EQ(declined("D", "79"), std::nullopt);
  EXPECT_EQ(h.exec.liveOrderCount(), 2u);
  EXPECT_EQ(declined("D", "77"), 77u);
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);
  EXPECT_FALSE(h.exec.cancel(77));
  EXPECT_EQ(declined("D", "77"), 77u);
  EXPECT_TRUE(h.exec.cancel(78));
}

// onReport() answers with the OrderId the order was submitted under, and goes on
// doing so for a while after the order has ended.
TEST(FixRoutableExecutor, AReportOfAnEndedOrderStillNamesIt)
{
  ExecutorHarness h;
  const auto report = [&h](Tags tags, const char* type = "8")
  {
    h.initiator.onFrame(h.peer.admin(type, tags), 0);
    return h.about.back();
  };
  const auto sentName = [&h]
  { return fix::parseFields(h.sent.back())[11]; };
  ASSERT_TRUE(h.submit(1));
  EXPECT_EQ(report({{11, "1"}, {150, "0"}, {39, "0"}}), 1u);
  ASSERT_TRUE(h.exec.replace(1, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
  const std::string name = sentName();
  EXPECT_EQ(report({{11, name}, {41, "1"}, {150, "5"}, {39, "0"}}), 1u);
  ASSERT_TRUE(h.exec.cancel(1));
  const std::string cancel = sentName();

  EXPECT_EQ(report({{11, name}, {150, "F"}, {39, "2"}}), 1u);
  EXPECT_EQ(h.exec.liveOrderCount(), 0u);
  EXPECT_FALSE(h.exec.cancel(1));

  // The cancel was too late, and the fill is taken back.
  EXPECT_EQ(report({{11, cancel}, {41, name}, {434, "1"}, {102, "0"}}, "9"), 1u);
  EXPECT_EQ(report({{11, cancel}, {41, "DESK"}, {434, "1"}, {102, "0"}}, "9"), 1u);
  EXPECT_EQ(report({{372, "F"}, {379, cancel}, {380, "3"}}, "j"), 1u);
  EXPECT_EQ(report({{11, name}, {150, "H"}, {39, "0"}}), 1u);
  EXPECT_EQ(report({{11, "1"}, {150, "H"}, {39, "0"}}), 1u);
  EXPECT_EQ(report({{11, "900"}, {41, "901"}, {150, "H"}, {39, "0"}}), std::nullopt);
  EXPECT_EQ(report({{37, "5"}, {150, "H"}, {39, "0"}}), std::nullopt);
  EXPECT_EQ(report({{45, "3"}, {372, "F"}, {373, "5"}}, "3"), std::nullopt);
  EXPECT_EQ(h.exec.liveOrderCount(), 0u);

  // The number is used again: the reports of the old order do not end the new one.
  ASSERT_TRUE(h.submit(1));
  EXPECT_EQ(report({{11, cancel}, {41, name}, {150, "4"}, {39, "4"}}), 1u);
  EXPECT_EQ(h.exec.liveOrderCount(), 1u);

  // What is kept is limited.
  for (OrderId id = 10; id < 10 + 4096; ++id)
  {
    ASSERT_TRUE(h.submit(id));
    ASSERT_EQ(report({{11, std::to_string(id)}, {150, "4"}, {39, "4"}}), id);
  }
  EXPECT_EQ(report({{11, cancel}, {41, name}, {150, "4"}, {39, "4"}}), std::nullopt);
  EXPECT_EQ(report({{11, "10"}, {150, "H"}, {39, "0"}}), 10u);
}

// What was never sent has no reports.
TEST(FixRoutableExecutor, AnUnsentOrderOrRequestIsNobodys)
{
  ExecutorHarness h;
  h.failWrites = 1;
  ASSERT_FALSE(h.submit(1));
  h.report(1, "4", "4");
  EXPECT_EQ(h.about.back(), std::nullopt);

  ASSERT_TRUE(h.submit(2));
  h.failWrites = 1;
  ASSERT_FALSE(h.exec.cancel(2));
  ASSERT_TRUE(h.exec.cancel(2));
  const uint64_t sent = std::stoull(fix::parseFields(h.sent.back())[11]);
  for (const uint64_t name : {sent - 1, sent})
  {
    h.initiator.onFrame(h.peer.admin("9", {{11, std::to_string(name)}, {39, "0"}, {434, "1"}}), 0);
    EXPECT_EQ(h.about.back(), name == sent ? std::optional<OrderId>{2} : std::nullopt);
  }
}

// The first replace is still being written when the second comes, and its write
// fails. The cancel has the quantity of the last one that was sent.
TEST(FixRoutableExecutor, AnUnsentReplaceDoesNotUndoTheOneThatFollows)
{
  for (const bool secondIsSent : {true, false})
  {
    SCOPED_TRACE(secondIsSent ? "the second is sent" : "neither is sent");
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    std::atomic<int> writes{0};
    h.initiator.setSend(
        [&](const std::string& m)
        {
          if (fix::parseFields(m)[35] == "G")
          {
            if (writes.fetch_add(1) == 0)
            {
              std::this_thread::sleep_for(std::chrono::milliseconds(20));
              return false;
            }
            if (!secondIsSent)
            {
              return false;
            }
          }
          h.sent.push_back(m);
          return true;
        });
    const auto replaceWith = [&h](double quantity)
    {
      return h.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(quantity).raw());
    };
    std::thread first([&]
                      { EXPECT_FALSE(replaceWith(3)); });
    while (writes.load() == 0)
    {
      std::this_thread::yield();
    }
    EXPECT_EQ(replaceWith(8), secondIsSent);
    first.join();

    ASSERT_TRUE(h.exec.cancel(77));
    fix::Fields f;
    ASSERT_TRUE(h.last("F", f));
    EXPECT_EQ(f[38], secondIsSent ? "8" : "5");
  }
}

// The replace is still being written when the cancel comes.
TEST(FixRoutableExecutor, ACancelHasTheQuantityOfTheReplaceThatWasSentBeforeIt)
{
  ExecutorHarness h;
  ASSERT_TRUE(h.submit(77));
  std::atomic<bool> writing{false};
  h.initiator.setSend(
      [&](const std::string& m)
      {
        if (fix::parseFields(m)[35] == "G")
        {
          writing = true;
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        h.sent.push_back(m);
        return true;
      });
  std::thread replacing(
      [&h]
      {
        EXPECT_TRUE(h.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
      });
  while (!writing.load())
  {
    std::this_thread::yield();
  }
  EXPECT_TRUE(h.exec.cancel(77));
  replacing.join();
  fix::Fields f;
  ASSERT_TRUE(h.last("F", f));
  EXPECT_EQ(f[38], "3");
}

// The venue answers on the reading thread before the write has returned.
TEST(FixRoutableExecutor, AnAnswerThatComesWhileTheReplaceIsWrittenCounts)
{
  for (const bool taken : {true, false})
  {
    SCOPED_TRACE(taken ? "taken" : "refused");
    ExecutorHarness h;
    ASSERT_TRUE(h.submit(77));
    std::string last;
    h.initiator.setSend(
        [&](const std::string& wire)
        {
          last = wire;
          if (fix::parseFields(wire)[35] != "G")
          {
            return true;
          }
          if (taken)
          {
            fix::ExecutionReport yes;
            yes.clOrdId = std::stoull(fix::parseFields(wire)[11]);
            yes.origClOrdId = 77;
            yes.execType = fix::ExecType::Replaced;
            h.exec.onReport(yes);
          }
          else
          {
            fix::CancelReject no;
            no.clOrdId = std::stoull(fix::parseFields(wire)[11]);
            no.origClOrdId = 77;
            no.responseTo = 2;
            h.exec.onReport(no);
          }
          return true;
        });
    EXPECT_TRUE(h.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
    EXPECT_TRUE(h.exec.cancel(77));
    EXPECT_EQ(fix::parseFields(last)[38], taken ? "3" : "5");
  }
}

// The bytes reached the venue, the write still reported a failure.
TEST(FixRoutableExecutor, ARefusalOfAReplaceWhoseWriteFailedIsCountedOnce)
{
  ExecutorHarness h;
  ASSERT_TRUE(h.submit(77));
  std::string last;
  h.initiator.setSend(
      [&](const std::string& wire)
      {
        last = wire;
        if (fix::parseFields(wire)[35] != "G")
        {
          return true;
        }
        fix::CancelReject no;
        no.clOrdId = std::stoull(fix::parseFields(wire)[11]);
        no.origClOrdId = 77;
        no.responseTo = 2;
        h.exec.onReport(no);
        return false;
      });
  EXPECT_FALSE(h.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
  EXPECT_TRUE(h.exec.cancel(77));
  EXPECT_EQ(fix::parseFields(last)[38], "5");
}

// The last fill comes in while the replace is being written, and the write fails.
TEST(FixRoutableExecutor, AnUnsentReplaceDoesNotBringBackAFinishedOrder)
{
  ExecutorHarness h;
  ASSERT_TRUE(h.submit(77));
  h.initiator.setSend(
      [&h](const std::string&)
      {
        fix::ExecutionReport fill;
        fill.clOrdId = 77;
        fill.execType = fix::ExecType::Trade;
        fill.ordStatus = "2";
        h.exec.onReport(fill);
        return false;
      });
  EXPECT_FALSE(h.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
  EXPECT_EQ(h.exec.liveOrderCount(), 0u);
}

namespace
{
// Order 77 with cancels and replaces on their way, each called by its number: 1
// is the first one sent. Two replaces of the same quantity are never sent.
struct ResendScene : ExecutorHarness
{
  size_t before{0};

  ResendScene()
  {
    EXPECT_TRUE(submit(77));
    before = sent.size();
  }

  void replace(double quantity)
  {
    EXPECT_TRUE(exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(quantity).raw()));
  }
  void cancel() { EXPECT_TRUE(exec.cancel(77)); }

  fix::Fields request(size_t n) { return fix::parseFields(sent.at(before + n - 1)); }

  void refuse(size_t n, const char* reason = "1")
  {
    fix::Fields f = request(n);
    initiator.onFrame(peer.admin("9", {{11, f[11]}, {41, f[41]}, {39, "0"}, {434, f[35] == "G" ? "2" : "1"}, {102, reason}}), 0);
    EXPECT_EQ(about.back(), 77u);
  }
  // By a venue that does not name the request it refuses.
  void refuseUnnamed(size_t n)
  {
    fix::Fields f = request(n);
    initiator.onFrame(peer.admin("9", {{41, f[41]}, {39, "0"}, {434, f[35] == "G" ? "2" : "1"}, {102, "1"}}), 0);
    EXPECT_EQ(about.back(), 77u);
  }
  void failToReplace(double quantity)
  {
    failWrites = 1;
    EXPECT_FALSE(exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(quantity).raw()));
  }
  void decline(size_t n)
  {
    fix::Fields f = request(n);
    initiator.onFrame(peer.admin("j", {{45, "3"}, {372, f[35]}, {379, f[11]}, {380, "3"}}), 0);
    EXPECT_EQ(about.back(), 77u);
  }
  void take(size_t n) { answer(n, "5", "0"); }
  void answer(size_t n, const char* execType, const char* ordStatus)
  {
    fix::Fields f = request(n);
    initiator.onFrame(peer.admin("8", {{37, "9077"}, {11, f[11]}, {41, f[41]}, {55, "1"}, {150, execType}, {39, ordStatus}}), 0);
  }

  // Each request as type, the order as it calls it (0 = by its number, else by
  // that request) and quantity.
  std::string asked()
  {
    std::string out;
    std::map<std::string, size_t> numbers{{"77", 0}};
    for (size_t n = 1; before + n <= sent.size(); ++n)
    {
      fix::Fields f = request(n);
      EXPECT_TRUE(numbers.emplace(f[11], n).second) << f[11];
      EXPECT_TRUE(numbers.contains(f[41])) << f[41];
      out += f[35] + std::to_string(numbers[f[41]]) + ":" + f[38] + " ";
    }
    return out;
  }
};
}  // namespace

// The cancel names the order by the replace before it. The venue refused that
// one, so it refuses the cancel too, and the order works on.
TEST(FixRoutableExecutor, ACancelRefusedAlongWithTheReplaceBeforeItIsSentAgain)
{
  struct Case
  {
    const char* what;
    std::function<void(ResendScene&)> play;
    const char* asked;
  };
  const Case cases[] = {
      {"both refused", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1, "99"); EXPECT_EQ(s.asked(), "G0:3 F1:3 "); s.refuse(2); },
       "G0:3 F1:3 F0:5 "},
      {"for any reason", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1, "3"); s.refuse(2, "3"); }, "G0:3 F1:3 F0:5 "},
      {"declined as messages", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.decline(1); s.decline(2); }, "G0:3 F1:3 F0:5 "},
      {"refused without the name of the cancel", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1); s.refuseUnnamed(2); }, "G0:3 F1:3 F0:5 "},
      {"refused twice, and the next cancel is on its way", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.cancel(); s.refuse(1); s.refuse(2); s.refuse(2); }, "G0:3 F1:3 F1:3 "},
      {"two replaces refused without the name of the second", [](ResendScene& s)
       { s.replace(3); s.replace(8); s.cancel(); s.refuse(1); s.refuseUnnamed(2); s.refuseUnnamed(3); },
       "G0:3 G1:8 F2:8 F0:5 "},
      {"a replace after the cancel was refused is not sent", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2); s.failToReplace(8); s.refuse(1); }, "G0:3 F1:3 F0:5 "},
      {"a second replace passes over the same one", [](ResendScene& s)
       {
         s.replace(3);
         s.replace(8);
         s.cancel();
         s.refuse(3);
         s.replace(9);
         s.refuse(1);
         s.cancel(); },
       "G0:3 G1:8 F2:8 G1:9 F0:5 "},
      {"the cancel refused first", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2, "3"); EXPECT_EQ(s.asked(), "G0:3 F1:3 "); s.refuse(1, "99"); },
       "G0:3 F1:3 F0:5 "},
      {"the second one is refused too", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1); s.refuse(2); s.refuse(3); }, "G0:3 F1:3 F0:5 "},
      {"the first refused last of the replaces", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.refuse(2, "3"); s.refuse(1, "99"); s.refuse(3); },
       "G0:3 F1:3 G1:8 F0:5 "},
      {"a cancel behind a replace whose own one was refused", [](ResendScene& s)
       { s.replace(3); s.replace(8); s.refuse(1); s.cancel(); }, "G0:3 G1:8 F0:5 "},
      {"the second one is refused along with a later replace", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1); s.replace(8); s.refuse(2); s.refuse(3); s.refuse(4); },
       "G0:3 F1:3 G0:8 F3:8 F0:5 "},
      {"the second one is refused, then the later replace", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1); s.replace(8); s.refuse(2); s.refuse(4); s.refuse(3); },
       "G0:3 F1:3 G0:8 F3:8 F0:5 "},
      {"a later cancel has its own", [](ResendScene& s)
       {
         s.replace(3);
         s.cancel();
         s.refuse(1);
         s.refuse(2);
         s.refuse(3);
         s.replace(8);
         s.cancel();
         s.refuse(4);
         s.refuse(5); },
       "G0:3 F1:3 F0:5 G0:8 F4:8 F0:5 "},
      {"the order was replaced before", [](ResendScene& s)
       { s.replace(3); s.take(1); s.replace(8); s.cancel(); s.refuse(2); s.refuse(3); },
       "G0:3 G1:8 F2:8 F1:3 "},
      {"behind two refused replaces", [](ResendScene& s)
       { s.replace(3); s.replace(8); s.cancel(); s.refuse(1); s.refuse(2); s.refuse(3); },
       "G0:3 G1:8 F2:8 F0:5 "},
      {"between two refused replaces", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.refuse(1); s.refuse(2); s.refuse(3); },
       "G0:3 F1:3 G1:8 F0:5 "},
      {"between two refused replaces, the cancel answered last", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.refuse(1); s.refuse(3); s.refuse(2); },
       "G0:3 F1:3 G1:8 F0:5 "},
      {"between two refused replaces, with a third", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.replace(9); s.refuse(1); s.refuse(2); s.refuse(3); s.refuse(4); },
       "G0:3 F1:3 G1:8 G3:9 F0:5 "},
      {"two cancels make one", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.cancel(); s.refuse(1); s.refuse(2); EXPECT_EQ(s.asked(), "G0:3 F1:3 F1:3 "); s.refuse(3); },
       "G0:3 F1:3 F1:3 F0:5 "},
      {"two cancels refused before the replace make one", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.cancel(); s.refuse(2, "3"); s.refuse(3, "3"); s.refuse(1); },
       "G0:3 F1:3 F1:3 F0:5 "},
      {"another cancel is on its way", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1); s.cancel(); s.refuse(2); s.refuse(3); }, "G0:3 F1:3 F0:5 "},
      {"another cancel went out between the two refusals", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2); s.cancel(); s.refuse(1); }, "G0:3 F1:3 F0:5 "},
      {"an earlier cancel was never answered", [](ResendScene& s)
       { s.cancel(); s.replace(3); s.cancel(); s.refuse(2); s.refuse(3); }, "F0:5 G0:3 F2:3 F0:5 "},

      {"the replace was taken", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.take(1); s.refuse(2, "0"); }, "G0:3 F1:3 "},
      {"the replace was taken after the cancel was refused", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2, "3"); s.take(1); }, "G0:3 F1:3 "},
      {"a replace behind it was taken, so it was taken too", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.refuse(2, "3"); s.take(3); }, "G0:3 F1:3 G1:8 "},
      {"a replace that passes it over was taken, so it was not", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.cancel(); s.refuse(2); s.replace(8); s.refuse(3); s.take(4); },
       "G0:3 F1:3 F1:3 G0:8 F4:8 "},
      {"the order was replaced after the cancel was refused", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2); s.replace(8); s.take(3); }, "G0:3 F1:3 G0:8 "},
      {"the order was replaced between the two refusals", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2); s.replace(8); s.refuse(1); s.take(3); }, "G0:3 F1:3 G0:8 "},
      {"the replace was not answered", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2); }, "G0:3 F1:3 "},
      {"another replace was refused", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.take(1); s.refuse(3); s.refuse(2, "0"); }, "G0:3 F1:3 G1:8 "},
      {"another replace was refused after the cancel", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.replace(8); s.refuse(2, "3"); s.take(1); s.refuse(3); }, "G0:3 F1:3 G1:8 "},
      {"no replace before it", [](ResendScene& s)
       { s.cancel(); s.refuse(1); }, "F0:5 "},
      {"a replace behind a refused one", [](ResendScene& s)
       { s.replace(3); s.replace(8); s.refuse(1); s.refuse(2); }, "G0:3 G1:8 "},
      {"the order ended between the two refusals", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(1); s.report(77, "F", "2"); s.refuse(2); }, "G0:3 F1:3 "},
      {"the order ended before both", [](ResendScene& s)
       { s.replace(3); s.cancel(); s.refuse(2, "3"); s.report(77, "F", "2"); s.refuse(1); }, "G0:3 F1:3 "},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    ResendScene s;
    c.play(s);
    EXPECT_EQ(s.asked(), c.asked);
  }
}

namespace
{
// A venue that knows an order by one name at a time. It acts on requests in the
// order they were sent, and its answers can be handed over in any other.
struct StrictVenue
{
  ResendScene s;
  std::string name{"77"};
  std::set<std::string> knew{"77"};
  bool ended{false};
  std::string lastCancel;  // 41
  std::string accepts;     // for each replace, y or n
  size_t replaces{0};
  size_t cancels{0};
  size_t cancelsRefused{0};  // and the caller was told
  bool goesOn{false};        // the caller replaced the order after that
  std::vector<fix::InboundReport> answers;
  std::string log;

  explicit StrictVenue(std::string accepts) : accepts(std::move(accepts)) {}

  // What was sent since the last time.
  void act(bool byCaller)
  {
    while (s.before + answers.size() < s.sent.size())
    {
      fix::Fields f = s.request(answers.size() + 1);
      const bool replace = f[35] == "G";
      const bool wanted = !replace || accepts.at(replaces++) == 'y';
      if (!replace)
      {
        EXPECT_TRUE(byCaller || !goesOn) << log;
        goesOn = false;
        ++cancels;
        lastCancel = f[41];
      }
      if (ended || f[41] != name || !wanted)
      {
        fix::CancelReject no;
        no.clOrdId = std::stoull(f[11]);
        no.origClOrdId = std::stoull(f[41]);
        no.responseTo = replace ? 2 : 1;
        no.reason = ended ? 0 : f[41] != name ? 1
                                              : 99;
        answers.emplace_back(no);
        continue;
      }
      fix::ExecutionReport yes;
      yes.clOrdId = std::stoull(f[11]);
      yes.origClOrdId = std::stoull(f[41]);
      yes.execType = replace ? fix::ExecType::Replaced : fix::ExecType::Canceled;
      yes.ordStatus = replace ? "0" : "4";
      answers.emplace_back(yes);
      ended = !replace;
      if (replace)
      {
        name = f[11];
        knew.insert(name);
      }
    }
  }

  void send(char what, double quantity)
  {
    log += what;
    if (what == 'G')
    {
      goesOn = cancels > 0 && cancelsRefused == cancels;
      s.exec.replace(77, Price::fromDouble(99).raw(), Quantity::fromDouble(quantity).raw());
    }
    else
    {
      s.exec.cancel(77);
    }
    act(/*byCaller*/ true);
  }

  void handOver(size_t n)
  {
    log += std::to_string(n + 1);
    const fix::InboundReport answer = answers.at(n);
    const auto* no = std::get_if<fix::CancelReject>(&answer);
    cancelsRefused += no != nullptr && no->responseTo == 1 ? 1 : 0;
    s.exec.onReport(answer);
    act(/*byCaller*/ false);
  }
};
}  // namespace

// Two replaces and one or two cancels, the answers handed over at every moment
// and in every order: a cancel is never lost behind a replace that failed, unless
// the caller goes on with the order once it is refused.
TEST(FixRoutableExecutor, ACancelIsNotLostInAnyOrderOfAnswers)
{
  size_t runs = 0;
  for (const std::string requests : {"GGF", "GFG", "FGG", "GGFF", "GFGF", "GFFG", "FGGF", "FGFG", "FFGG"})
  {
    for (const std::string accepts : {"nn", "ny", "yn", "yy"})
    {
      // At each step: 0 = send the next request, n = hand over the n-th answer
      // of those not handed over yet. Every list of choices is tried.
      std::vector<size_t> choices;
      for (;;)
      {
        StrictVenue v(accepts);
        std::vector<size_t> waiting;  // answers by number
        size_t seen = 0;
        size_t sent = 0;
        bool inTurn = true;
        std::vector<size_t> options;
        for (size_t step = 0;; ++step)
        {
          for (; seen < v.answers.size(); ++seen)
          {
            waiting.push_back(seen);
          }
          const size_t canSend = sent < requests.size() ? 1 : 0;
          options.push_back(canSend + waiting.size());
          if (options.back() == 0)
          {
            options.pop_back();
            break;
          }
          if (step == choices.size())
          {
            choices.push_back(0);
          }
          size_t pick = choices[step];
          if (canSend == 1 && pick == 0)
          {
            v.send(requests[sent], static_cast<double>(6 + sent));
            ++sent;
            continue;
          }
          pick -= canSend;
          inTurn = inTurn && pick == 0;
          const size_t n = waiting[pick];
          waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(pick));
          v.handOver(n);
        }
        ++runs;
        const std::string what = requests + " " + accepts + ": " + v.log;
        EXPECT_TRUE(v.ended || v.goesOn || v.knew.contains(v.lastCancel)) << what;
        EXPECT_TRUE(v.ended || !inTurn) << what;
        EXPECT_EQ(v.s.exec.liveOrderCount(), v.ended ? 0u : 1u) << what;
        // One more for each refused replace at the most.
        EXPECT_LE(v.cancels, requests.size()) << what;

        while (!choices.empty() && choices.back() + 1 == options[choices.size() - 1])
        {
          choices.pop_back();
        }
        if (choices.empty())
        {
          break;
        }
        ++choices.back();
      }
      if (HasFailure())
      {
        return;
      }
    }
  }
  EXPECT_GT(runs, 2700u);
}

// It is written like any other cancel, and its answer ends the order.
TEST(FixRoutableExecutor, TheCancelSentAgainIsOfTheSameOrder)
{
  ResendScene s;
  s.replace(3);
  s.cancel();
  s.refuse(1);
  s.refuse(2);
  fix::Fields f = s.request(3);
  EXPECT_EQ(f[55], "1");
  EXPECT_EQ(f[54], "1");
  EXPECT_EQ(s.exec.liveOrderCount(), 1u);
  s.answer(3, "4", "4");
  EXPECT_EQ(s.about.back(), 77u);
  EXPECT_EQ(s.exec.liveOrderCount(), 0u);
}

// No session for it at that moment: nothing is sent, then or later, and the
// order can be cancelled when there is one.
TEST(FixRoutableExecutor, ACancelThatCannotBeSentAgainIsLeftToTheCaller)
{
  for (const bool writeFails : {true, false})
  {
    SCOPED_TRACE(writeFails ? "the write fails" : "the session is down");
    ResendScene s;
    s.replace(3);
    s.cancel();
    s.refuse(1);
    fix::Fields f = s.request(2);
    fix::CancelReject no;
    no.clOrdId = std::stoull(f[11]);
    no.origClOrdId = std::stoull(f[41]);
    no.responseTo = 1;
    no.reason = 1;
    if (writeFails)
    {
      s.failWrites = 1;
    }
    else
    {
      s.initiator.disconnected("closed", 0);
    }
    EXPECT_EQ(s.exec.onReport(no), 77u);
    EXPECT_EQ(s.asked(), "G0:3 F1:3 ");
    EXPECT_EQ(s.exec.liveOrderCount(), 1u);

    if (!writeFails)
    {
      s.peer = Peer{};
      s.logon(s.peer);
    }
    const size_t sent = s.sent.size();
    s.exec.onReport(no);
    EXPECT_TRUE(s.submit(78));
    EXPECT_EQ(s.sent.size(), sent + 1);
    s.cancel();
    f = fix::parseFields(s.sent.back());
    EXPECT_EQ(f[35], "F");
    EXPECT_EQ(f[41], "77");
    EXPECT_EQ(f[38], "5");
  }
}

// Both refusals come while the executor is writing: the initiator is locked, so
// the cancel goes out when that send is done.
TEST(FixRoutableExecutor, RefusalsThatComeInsideASendAreActedOnAfterIt)
{
  const std::pair<const char*, std::function<void(ResendScene&)>> sends[] = {
      {"F", [](ResendScene& s)
       { s.cancel(); }},
      {"D", [](ResendScene& s)
       { s.cancel(); EXPECT_TRUE(s.submit(78)); }},
      {"G", [](ResendScene& s)
       {
         s.cancel();
         EXPECT_TRUE(s.submit(78));
         EXPECT_TRUE(s.exec.replace(78, Price::fromDouble(99).raw(), Quantity::fromDouble(4).raw())); }},
      {"G", [](ResendScene& s)
       { s.cancel(); s.replace(4); }},
  };
  for (const auto& [inside, play] : sends)
  {
    for (const bool sentOk : {true, false})
    {
      SCOPED_TRACE(std::string(inside) + (sentOk ? "" : ", and the write fails"));
      ResendScene s;
      s.replace(3);
      std::vector<fix::Fields> wrote;
      bool answered = false;
      s.initiator.setSend(
          [&](const std::string& wire)
          {
            wrote.push_back(fix::parseFields(wire));
            if (answered || wrote.back()[35] != inside)
            {
              return true;
            }
            answered = true;
            fix::CancelReject no;
            fix::Fields g = s.request(1);
            no.clOrdId = std::stoull(g[11]);
            no.origClOrdId = 77;
            no.responseTo = 2;
            s.exec.onReport(no);
            no.clOrdId = std::stoull(wrote.front()[11]);
            no.origClOrdId = std::stoull(g[11]);
            no.responseTo = 1;
            s.exec.onReport(no);
            // The bytes that were answered did leave.
            return sentOk || inside != std::string("F");
          });
      if (sentOk || inside != std::string("F"))
      {
        play(s);
      }
      else
      {
        EXPECT_FALSE(s.exec.cancel(77));
      }
      ASSERT_TRUE(answered);
      EXPECT_EQ(wrote.back()[35], "F");
      EXPECT_EQ(wrote.back()[41], "77");
      EXPECT_EQ(wrote.back()[38], "5");
      EXPECT_EQ(std::count_if(wrote.begin(), wrote.end(), [](fix::Fields& f)
                              { return f[35] == "F"; }),
                2);
    }
  }
}

TEST(FixRoutableExecutor, OneSendIsFollowedByTheCancelsOfAllOrders)
{
  ExecutorHarness h;
  std::vector<fix::Fields> wrote;
  h.initiator.setSend(
      [&](const std::string& wire)
      {
        wrote.push_back(fix::parseFields(wire));
        if (wrote.back()[35] != "D" || wrote.back()[11] != "3")
        {
          return true;
        }
        const size_t before = wrote.size();
        for (size_t i = 0; i < before; ++i)
        {
          fix::Fields f = wrote[i];
          if (f[35] != "D")
          {
            fix::CancelReject no;
            no.clOrdId = std::stoull(f[11]);
            no.origClOrdId = std::stoull(f[41]);
            no.responseTo = f[35] == "G" ? 2 : 1;
            h.exec.onReport(no);
          }
        }
        return true;
      });
  for (const OrderId id : {1, 2})
  {
    EXPECT_TRUE(h.submit(id));
    EXPECT_TRUE(h.exec.replace(id, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
    EXPECT_TRUE(h.exec.cancel(id));
  }
  wrote.erase(std::remove_if(wrote.begin(), wrote.end(), [](fix::Fields& f)
                             { return f[35] == "D"; }),
              wrote.end());
  EXPECT_TRUE(h.submit(3));
  ASSERT_EQ(wrote.size(), 7u);
  EXPECT_EQ(wrote[4][35], "D");
  EXPECT_EQ(wrote[5][35] + wrote[5][41], "F1");
  EXPECT_EQ(wrote[6][35] + wrote[6][41], "F2");
}

// What happens to the order while the cancel waits for a send to be done.
TEST(FixRoutableExecutor, TheCancelSentAgainIsGivenUpWhenItHasNoUse)
{
  enum class Meanwhile
  {
    Filled,
    EnteredAgain,
    Cancelled,
    Replaced,
    NotReplaced,
  };
  for (const Meanwhile what :
       {Meanwhile::Filled, Meanwhile::EnteredAgain, Meanwhile::Cancelled, Meanwhile::Replaced,
        Meanwhile::NotReplaced})
  {
    SCOPED_TRACE(static_cast<int>(what));
    ResendScene s;
    s.replace(3);
    s.cancel();
    fix::Fields g = s.request(1);
    fix::Fields f = s.request(2);
    std::thread other;
    std::string wrote;
    s.initiator.setSend(
        [&](const std::string& wire)
        {
          wrote += fix::parseFields(wire)[35];
          if (wrote.size() > 1)
          {
            return what != Meanwhile::NotReplaced || wrote.back() != 'G';
          }
          fix::CancelReject no;
          no.clOrdId = std::stoull(g[11]);
          no.origClOrdId = 77;
          no.responseTo = 2;
          s.exec.onReport(no);
          no.clOrdId = std::stoull(f[11]);
          no.origClOrdId = std::stoull(g[11]);
          no.responseTo = 1;
          s.exec.onReport(no);
          if (what == Meanwhile::Filled || what == Meanwhile::EnteredAgain)
          {
            fix::ExecutionReport fill;
            fill.clOrdId = 77;
            fill.execType = fix::ExecType::Trade;
            fill.ordStatus = "2";
            EXPECT_EQ(s.exec.onReport(fill), 77u);
          }
          if (what == Meanwhile::EnteredAgain)
          {
            other = std::thread([&s]
                                { EXPECT_TRUE(s.submit(77)); });
            while (s.exec.liveOrderCount() < 2)
            {
              std::this_thread::yield();
            }
          }
          if (what != Meanwhile::Filled && what != Meanwhile::EnteredAgain)
          {
            uint64_t name = s.initiator.newClOrdId(0);
            other = std::thread([&s, what]
                                {
                                  const bool done = what == Meanwhile::Cancelled
                                                        ? s.exec.cancel(77)
                                                        : s.exec.replace(77, Price::fromDouble(99).raw(),
                                                                         Quantity::fromDouble(4).raw());
                                  EXPECT_EQ(done, what != Meanwhile::NotReplaced); });
            // Until the request has taken a name of its own, and is noted.
            while (s.initiator.newClOrdId(0) == ++name)
            {
              std::this_thread::yield();
            }
            s.exec.liveOrderCount();
          }
          return true;
        });
    EXPECT_TRUE(s.submit(78));
    if (other.joinable())
    {
      other.join();
    }
    const std::map<Meanwhile, std::string> expected = {{Meanwhile::Filled, "D"},
                                                       {Meanwhile::EnteredAgain, "DD"},
                                                       {Meanwhile::Cancelled, "DF"},
                                                       {Meanwhile::Replaced, "DG"},
                                                       {Meanwhile::NotReplaced, "DGF"}};
    EXPECT_EQ(wrote, expected.at(what));
  }
}

// Orders worked by several threads while another one reads the answers. Every
// replace is refused, and every cancel that names an order by one.
TEST(FixRoutableExecutor, EveryCancelReachesItsOrderWhenManyThreadsSend)
{
  constexpr OrderId kThreads = 4;
  constexpr OrderId kEach = 50;
  ExecutorHarness h;
  std::mutex m;
  std::condition_variable came;
  std::deque<fix::Fields> wire;
  bool done = false;
  h.initiator.setSend(
      [&](const std::string& w)
      {
        std::lock_guard<std::mutex> lk(m);
        wire.push_back(fix::parseFields(w));
        came.notify_one();
        return true;
      });
  std::map<std::string, int> cancels;  // by 41
  std::thread venue(
      [&]
      {
        for (;;)
        {
          fix::Fields f;
          {
            std::unique_lock<std::mutex> lk(m);
            came.wait(lk, [&]
                      { return !wire.empty() || done; });
            if (wire.empty())
            {
              return;
            }
            f = wire.front();
            wire.pop_front();
          }
          if (f[35] == "D")
          {
            continue;
          }
          if (f[35] == "F" && f[41].size() < 19)
          {
            ++cancels[f[41]];
            fix::ExecutionReport e;
            e.clOrdId = std::stoull(f[11]);
            e.origClOrdId = std::stoull(f[41]);
            e.execType = fix::ExecType::Canceled;
            e.ordStatus = "4";
            h.exec.onReport(e);
            continue;
          }
          fix::CancelReject no;
          no.clOrdId = std::stoull(f[11]);
          no.origClOrdId = std::stoull(f[41]);
          no.responseTo = f[35] == "G" ? 2 : 1;
          no.reason = 1;
          h.exec.onReport(no);
        }
      });
  std::vector<std::thread> senders;
  for (OrderId t = 0; t < kThreads; ++t)
  {
    senders.emplace_back(
        [&h, t]
        {
          for (OrderId id = 1 + t * kEach; id <= (t + 1) * kEach; ++id)
          {
            EXPECT_TRUE(h.submit(id));
            EXPECT_TRUE(h.exec.replace(id, Price::fromDouble(99).raw(), Quantity::fromDouble(3).raw()));
            EXPECT_TRUE(h.exec.cancel(id));
          }
        });
  }
  for (std::thread& t : senders)
  {
    t.join();
  }
  for (int i = 0; i < 5000 && h.exec.liveOrderCount() != 0; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(h.exec.liveOrderCount(), 0u);
  {
    std::lock_guard<std::mutex> lk(m);
    done = true;
    came.notify_one();
  }
  venue.join();
  EXPECT_EQ(cancels.size(), kThreads * kEach);
  for (const auto& [name, times] : cancels)
  {
    EXPECT_EQ(times, 1) << name;
  }
}

// The order a dead session refused is at the backup, and only there: the primary
// does not send it later, when its counterparty asks for the missing number.
TEST(FixRoutableExecutor, ARouterFailsOverAndTheRefusedOrderStaysUnsent)
{
  ExecutorHarness primary{continuingConfig()};
  ExecutorHarness backup;
  OrderRouter<4> router;
  router.registerExecutor(0, &primary.exec);
  router.registerExecutor(1, &backup.exec);
  router.setFailoverPolicy(FailoverPolicy::FailoverToBest);
  auto route = [&router](OrderId id, ExchangeId& out)
  { return router.route(1, Side::BUY, Price::fromDouble(100), Quantity::fromDouble(5), id, &out); };

  ExchangeId out = InvalidExchangeId;
  ASSERT_EQ(route(1, out), RoutingError::Success);
  ASSERT_EQ(out, 0);

  // The write fails while the session still looks healthy.
  primary.failWrites = 1;
  ASSERT_TRUE(primary.initiator.loggedOn());
  EXPECT_EQ(route(2, out), RoutingError::Success);
  EXPECT_EQ(out, 1);
  EXPECT_TRUE(everSent(backup, "2"));

  // Then the session is down altogether.
  primary.initiator.disconnected("connection closed", 0);
  EXPECT_EQ(route(3, out), RoutingError::Success);
  EXPECT_EQ(out, 1);
  EXPECT_TRUE(everSent(backup, "3"));

  const size_t from = primary.sent.size();
  logonContinuing(primary, primary.peer, 1 * kSec);
  primary.initiator.onFrame(primary.peer.admin("2", {{7, "2"}, {16, "0"}}), 1 * kSec);
  Receiver venue;
  venue.expected = 2;
  venue.feedFrom(primary.sent, from);
  ASSERT_EQ(venue.applied.size(), 1u);
  EXPECT_EQ(venue.applied[0][11], "1");
  EXPECT_EQ(venue.expected, primary.initiator.seqState().nextOut);
  EXPECT_FALSE(everSent(primary, "2"));
  EXPECT_FALSE(everSent(primary, "3"));

  // Neither session can take it.
  primary.initiator.logout("end of day", 1 * kSec);
  backup.initiator.logout("end of day", 1 * kSec);
  out = 3;
  EXPECT_EQ(route(4, out), RoutingError::NotSent);
  EXPECT_EQ(out, 3);
}

// ---- the names of an order ---------------------------------------------------

namespace
{
using Working = std::map<OrderId, std::string>;

struct NamesHarness : ExecutorHarness
{
  std::set<OrderId> submitted;

  explicit NamesHarness(std::initializer_list<OrderId> ids)
  {
    for (const OrderId id : ids)
    {
      enter(id);
    }
  }

  void send(OrderId id)
  {
    EXPECT_TRUE(submit(id));
    submitted.insert(id);
  }

  // Sent and accepted. The venue numbers it 9000 above ours.
  void enter(OrderId id)
  {
    send(id);
    report(id, "0", "0");
  }

  void execution(Tags names, const char* execType, const char* ordStatus)
  {
    names.insert(names.end(), {{55, "1"}, {150, execType}, {39, ordStatus}});
    initiator.onFrame(peer.admin("8", names), 0);
  }

  void canceled(Tags names) { execution(std::move(names), "4", "4"); }

  void replaced(const char* orig, const char* next) { execution({{11, next}, {41, orig}}, "5", "5"); }

  // The orders the executor still has, and what each is called on the wire.
  Working working()
  {
    Working out;
    for (const OrderId id : submitted)
    {
      if (!exec.cancel(id))
      {
        continue;
      }
      fix::Fields f = fix::parseFields(sent.back());
      EXPECT_EQ(f[35], "F");
      EXPECT_GT(f[11].size(), 18u);
      EXPECT_NE(f[11], f[41]);
      out[id] = f[41];
    }
    EXPECT_EQ(out.size(), exec.liveOrderCount());
    return out;
  }
};
}  // namespace

TEST(FixRoutableExecutor, AReportIsMatchedBy41Then11Then37)
{
  struct Case
  {
    const char* name;
    Tags names;
    OrderId ends;  // 0 = none of them
  };
  const Case cases[] = {
      {"11 is a request", {{11, "900"}, {41, "1"}}, 1},
      {"11 is a request with the number of another order", {{11, "2"}, {41, "1"}}, 1},
      {"11 repeats 41", {{11, "1"}, {41, "1"}}, 1},
      {"41 alone", {{41, "1"}}, 1},
      {"11 alone", {{11, "1"}}, 1},
      {"41 is unknown", {{11, "1"}, {41, "777"}}, 1},
      {"41 is not a number", {{11, "1"}, {41, "2A"}}, 1},
      {"both are unknown", {{11, "900"}, {41, "777"}}, 0},
      {"both are unknown, 37 is not", {{37, "9001"}, {11, "900"}, {41, "777"}}, 1},
      {"41 and the 37 of another order", {{37, "9002"}, {41, "1"}}, 1},
      {"11 and the 37 of another order", {{37, "9002"}, {11, "1"}}, 1},
      {"37 alone is the venue's number before it is ours", {{37, "9001"}}, 1},
      {"37 alone is our number", {{37, "1"}}, 1},
      {"37 beside an unknown 11 is not our number", {{37, "1"}, {11, "900"}}, 0},
      {"37 beside an unknown 41 is not our number", {{37, "1"}, {41, "777"}}, 0},
      {"37 beside an empty 11 is our number", {{37, "1"}, {11, ""}}, 1},
      {"11 only begins with our number", {{37, "555"}, {11, "1-DESK"}}, 0},
      {"37 beside an 11 that is not a number is not our number", {{37, "1"}, {11, "DESK"}}, 0},
      {"37 beside a 41 that is not a number is not our number", {{37, "1"}, {41, "DESK"}}, 0},
      {"the venue's 37 beside an 11 that is not a number", {{37, "9001"}, {11, "DESK"}}, 1},
      {"no name and no number", {}, 0},
  };
  const std::pair<const char*, const char*> finals[] = {{"4", "4"}, {"F", "2"}};
  for (const Case& c : cases)
  {
    for (const auto& [execType, ordStatus] : finals)
    {
      SCOPED_TRACE(std::string(c.name) + ", 150=" + execType);
      NamesHarness h({1, 2, 9001});
      h.execution(c.names, execType, ordStatus);
      Working left{{1, "1"}, {2, "2"}, {9001, "9001"}};
      left.erase(c.ends);
      EXPECT_EQ(h.working(), left);
    }
  }
}

// A report that did not come from the codec, with nothing in hasName.
TEST(FixRoutableExecutor, AReportBuiltByHandIsMatchedTheSameWay)
{
  const auto built = [](uint64_t number, uint64_t clOrdId, uint64_t origClOrdId)
  {
    fix::ExecutionReport e;
    e.orderId = number;
    e.clOrdId = clOrdId;
    e.origClOrdId = origClOrdId;
    e.execType = fix::ExecType::Canceled;
    return fix::InboundReport{e};
  };
  NamesHarness h({1, 2});
  h.exec.onReport(built(1, 900, 0));
  h.exec.onReport(built(1, 0, 900));
  EXPECT_EQ(h.working(), (Working{{1, "1"}, {2, "2"}}));
  h.exec.onReport(built(1, 0, 0));
  EXPECT_EQ(h.working(), (Working{{2, "2"}}));
}

// 0 is how an absent name reads, so an order with that number is not the order
// of every report without 41.
TEST(FixRoutableExecutor, AnOrderNumberedZeroTakesNoReportOfAnother)
{
  NamesHarness h({0, 1});
  h.canceled({{11, "1"}});
  EXPECT_EQ(h.working(), (Working{{0, "0"}}));

  h.canceled({{37, "0"}});
  EXPECT_EQ(h.about.back(), 0u);
  h.canceled({{11, "DESK"}});
  EXPECT_EQ(h.about.back(), std::nullopt);

  ASSERT_TRUE(h.submit(0));
  ASSERT_TRUE(h.exec.cancel(0));
  h.initiator.onFrame(h.peer.admin("9", {{11, "DESK"}, {41, "DESK"}, {434, "1"}, {102, "1"}}), 0);
  EXPECT_EQ(h.about.back(), std::nullopt);
}

TEST(FixRoutableExecutor, AnOrderReplacedTwiceEndsUnderItsLastNameAndFreesThemAll)
{
  const std::pair<Tags, bool> cases[] = {
      {{{11, "3"}}, true},
      {{{11, "900"}, {41, "3"}}, true},
      {{{11, "900"}, {41, "1"}}, true},
      {{{37, "9001"}, {11, "900"}}, true},
      {{{11, "2"}}, false},
      {{{11, "900"}, {41, "2"}}, false},
  };
  for (const auto& [names, ends] : cases)
  {
    SCOPED_TRACE(::testing::PrintToString(names));
    NamesHarness h({1, 4});
    h.replaced("1", "2");
    h.replaced("2", "3");
    EXPECT_EQ(h.working(), (Working{{1, "3"}, {4, "4"}}));
    h.canceled(names);
    EXPECT_EQ(h.working(), ends ? (Working{{4, "4"}}) : (Working{{1, "3"}, {4, "4"}}));
    if (!ends)
    {
      continue;
    }

    // New orders under the same numbers have nothing of the old one.
    h.send(1);
    h.canceled({{11, "3"}});
    h.canceled({{37, "9001"}, {11, "900"}});
    EXPECT_EQ(h.working(), (Working{{1, "1"}, {4, "4"}}));
    h.enter(2);
    h.enter(3);
    h.execution({{11, "3"}}, "F", "1");
    EXPECT_EQ(h.working(), (Working{{1, "1"}, {2, "2"}, {3, "3"}, {4, "4"}}));
    h.canceled({{11, "3"}});
    EXPECT_EQ(h.working(), (Working{{1, "1"}, {2, "2"}, {4, "4"}}));
    h.canceled({{11, "2"}});
    EXPECT_EQ(h.working(), (Working{{1, "1"}, {4, "4"}}));
  }
}

TEST(FixRoutableExecutor, OnlyATakenReplaceRenames)
{
  struct Case
  {
    const char* name;
    const char* msgType;
    Tags tags;
    std::string goesBy;
  };
  for (const std::string now : {"1", "2"})
  {
    const Case cases[] = {
        {"replaced", "8", {{11, "3"}, {41, now}, {150, "5"}, {39, "0"}}, "3"},
        {"replaced, 41 is our number", "8", {{11, "3"}, {41, "1"}, {150, "5"}, {39, "0"}}, "3"},
        {"replaced, no 41", "8", {{37, "9001"}, {11, "3"}, {150, "5"}, {39, "0"}}, "3"},
        {"replaced, no 11", "8", {{41, now}, {150, "5"}, {39, "0"}}, now},
        {"replaced under the same name", "8", {{11, now}, {41, now}, {150, "5"}, {39, "0"}}, now},
        {"pending replace", "8", {{11, "3"}, {41, now}, {150, "E"}, {39, "E"}}, now},
        {"pending cancel", "8", {{11, "3"}, {41, now}, {150, "6"}, {39, "6"}}, now},
        {"new", "8", {{11, "3"}, {41, now}, {150, "0"}, {39, "0"}}, now},
        {"status", "8", {{11, "3"}, {41, now}, {150, "I"}, {39, "0"}}, now},
        {"fill", "8", {{11, "3"}, {41, now}, {150, "F"}, {39, "1"}}, now},
        {"held fill", "8", {{11, "3"}, {41, now}, {150, "U"}, {39, "0"}}, now},
        {"refused replace", "9", {{11, "3"}, {41, now}, {39, "0"}, {434, "2"}}, now},
        {"refused cancel", "9", {{11, "3"}, {41, now}, {39, "0"}, {434, "1"}}, now},
        {"refused as unknown", "9", {{11, "3"}, {41, now}, {39, "8"}, {434, "2"}}, now},
    };
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(c.name) + ", 41=" + now);
      NamesHarness h({1});
      if (now != "1")
      {
        h.replaced("1", now.c_str());
      }
      h.initiator.onFrame(h.peer.admin(c.msgType, c.tags), 0);
      EXPECT_EQ(h.working(), (Working{{1, c.goesBy}}));
      if (c.goesBy != "3")
      {
        h.canceled({{11, "3"}});
        EXPECT_EQ(h.working(), (Working{{1, c.goesBy}}));
      }
      h.canceled({{11, c.goesBy}});
      EXPECT_EQ(h.working(), Working{});
    }
  }
}

// While order 2 works, 2 is that order. Whichever way it ends, the name it
// shared is still the other order's.
TEST(FixRoutableExecutor, AnOrdersNumberComesBeforeTheNameOfAnother)
{
  struct Case
  {
    const char* name;
    void (*endOfOrder2)(NamesHarness&);
  };
  const Case cases[] = {
      {"it was there before the name",
       [](NamesHarness& h)
       {
         h.enter(2);
         h.replaced("1", "2");
         EXPECT_EQ(h.working(), (Working{{1, "2"}, {2, "2"}}));
         h.execution({{11, "2"}}, "F", "2");
       }},
      {"it was replaced and kept its number",
       [](NamesHarness& h)
       {
         h.enter(2);
         h.replaced("1", "2");
         h.replaced("2", "2");
         h.execution({{11, "2"}}, "F", "2");
       }},
      {"the venue refused it",
       [](NamesHarness& h)
       {
         h.replaced("1", "2");
         h.send(2);
         h.execution({{11, "2"}}, "8", "8");
       }},
      {"it was not sent",
       [](NamesHarness& h)
       {
         h.replaced("1", "2");
         h.failWrites = 1;
         EXPECT_FALSE(h.submit(2));
       }},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.name);
    NamesHarness h({1});
    c.endOfOrder2(h);
    EXPECT_EQ(h.working(), (Working{{1, "2"}}));
    h.canceled({{11, "2"}});
    EXPECT_EQ(h.working(), Working{});
  }
}

// A replace that trades at once: its fills come under the new name before any
// report says whose name that is.
TEST(FixRoutableExecutor, AFillUnderAnUnexplainedNameIsMatchedByTheVenuesNumber)
{
  const Tags unexplained{{37, "9001"}, {11, "5"}};
  const Tags explained{{37, "9001"}, {11, "5"}, {41, "1"}};
  {
    SCOPED_TRACE("filled whole");
    NamesHarness h({1, 2});
    h.execution(unexplained, "F", "2");
    EXPECT_EQ(h.working(), (Working{{2, "2"}}));
    h.execution(explained, "5", "5");
    EXPECT_EQ(h.working(), (Working{{2, "2"}}));
  }
  {
    SCOPED_TRACE("filled in part");
    NamesHarness h({1, 2});
    h.execution(unexplained, "F", "1");
    EXPECT_EQ(h.working(), (Working{{1, "1"}, {2, "2"}}));
    h.execution(explained, "5", "5");
    EXPECT_EQ(h.working(), (Working{{1, "5"}, {2, "2"}}));
    h.execution({{11, "5"}}, "F", "2");
    EXPECT_EQ(h.working(), (Working{{2, "2"}}));
  }
  {
    SCOPED_TRACE("no report has given the order this number");
    NamesHarness h({2});
    h.send(1);
    h.execution(unexplained, "F", "2");
    EXPECT_EQ(h.working(), (Working{{1, "1"}, {2, "2"}}));
    h.execution({{37, "9001"}, {11, "1"}}, "F", "1");
    h.execution(unexplained, "F", "2");
    EXPECT_EQ(h.working(), (Working{{2, "2"}}));
  }
  {
    SCOPED_TRACE("the venue numbers the replaced order anew");
    NamesHarness h({1, 2});
    h.execution({{37, "9101"}, {11, "5"}, {41, "1"}}, "5", "5");
    h.execution({{37, "9101"}, {11, "6"}}, "F", "2");
    EXPECT_EQ(h.working(), (Working{{2, "2"}}));
  }
}

TEST(FixRoutableExecutor, AVenueNumberThatIsNotWhollyANumberMatchesNothing)
{
  const Working all{{1, "1"}, {2, "2"}, {12, "12"}};
  for (const char* number :
       {"12AB", "12CD", "12EF", "12.0", "12 ", " 12", "+12", "012X", "AB12", "", "18446744073709551628"})
  {
    SCOPED_TRACE(number);
    NamesHarness h({12});
    h.send(1);
    h.send(2);
    h.execution({{37, "12AB"}, {11, "1"}}, "0", "0");
    h.execution({{37, "12CD"}, {11, "2"}}, "0", "0");
    h.canceled({{37, number}, {11, "900"}});
    EXPECT_EQ(h.working(), all);
    h.canceled({{37, number}});
    EXPECT_EQ(h.working(), all);
    h.canceled({{37, number}, {11, "1"}});
    EXPECT_EQ(h.working(), (Working{{2, "2"}, {12, "12"}}));
  }
}

TEST(FixRoutableExecutor, AnOrderRenamedBackGoesByItsNumberAlone)
{
  NamesHarness h({1, 4});
  h.replaced("1", "2");
  h.replaced("2", "1");
  h.canceled({{11, "2"}});
  EXPECT_EQ(h.working(), (Working{{1, "1"}, {4, "4"}}));
  h.replaced("1", "2");
  EXPECT_EQ(h.working(), (Working{{1, "2"}, {4, "4"}}));
  h.replaced("2", "1");
  h.canceled({{11, "1"}});
  EXPECT_EQ(h.working(), (Working{{4, "4"}}));
}

TEST(FixRoutableExecutor, AnOrderSentAgainUnderItsNumberHasNoneOfTheOldNames)
{
  NamesHarness h({1});
  h.replaced("1", "2");
  h.send(1);
  EXPECT_EQ(h.working(), (Working{{1, "1"}}));
  h.canceled({{11, "2"}});
  h.canceled({{37, "9001"}, {11, "900"}});
  EXPECT_EQ(h.working(), (Working{{1, "1"}}));
}

TEST(FixRoutableExecutor, RequestsCarryTheCurrentNameAndOneOfTheirOwn)
{
  using Texts = std::vector<std::string>;
  const auto requests = [](const char* name)
  {
    ExecutorHarness h;
    EXPECT_TRUE(h.submit(1));
    if (name != nullptr)
    {
      h.initiator.onFrame(h.peer.admin("8", {{11, name}, {41, "1"}, {150, "5"}, {39, "0"}}), 0);
    }
    const size_t from = h.sent.size();
    EXPECT_TRUE(h.exec.cancel(1));
    EXPECT_TRUE(h.exec.replace(1, Price::fromDouble(99.5).raw(), Quantity::fromDouble(3).raw()));
    EXPECT_TRUE(h.exec.cancel(1));
    Texts out(h.sent.begin() + static_cast<std::ptrdiff_t>(from), h.sent.end());
    for (std::string& m : out)
    {
      std::replace(m.begin(), m.end(), fix::kSoh, '|');
    }
    return out;
  };
  const Texts underItsNumber{
      "8=FIX.4.4|9=97|35=F|34=3|49=CLIENT|56=VENUE|52=19700101-00:00:00.000|"
      "41=1|11=1000000000000000000|55=1|54=1|38=5|10=173|",
      "8=FIX.4.4|9=110|35=G|34=4|49=CLIENT|56=VENUE|52=19700101-00:00:00.000|"
      "41=1|11=1000000000000000001|55=1|54=1|38=3|40=2|44=99.5|10=031|",
      "8=FIX.4.4|9=115|35=F|34=5|49=CLIENT|56=VENUE|52=19700101-00:00:00.000|"
      "41=1000000000000000001|11=1000000000000000002|55=1|54=1|38=3|10=055|",
  };
  const Texts underSeven{
      "8=FIX.4.4|9=97|35=F|34=3|49=CLIENT|56=VENUE|52=19700101-00:00:00.000|"
      "41=7|11=1000000000000000000|55=1|54=1|38=5|10=179|",
      "8=FIX.4.4|9=110|35=G|34=4|49=CLIENT|56=VENUE|52=19700101-00:00:00.000|"
      "41=7|11=1000000000000000001|55=1|54=1|38=3|40=2|44=99.5|10=037|",
      "8=FIX.4.4|9=115|35=F|34=5|49=CLIENT|56=VENUE|52=19700101-00:00:00.000|"
      "41=1000000000000000001|11=1000000000000000002|55=1|54=1|38=3|10=055|",
  };
  EXPECT_EQ(requests(nullptr), underItsNumber);
  EXPECT_EQ(requests("1"), underItsNumber);
  EXPECT_EQ(requests("7"), underSeven);
}

// The replay of the first of two replaces, under the number it had and, as a
// PossResend, under one of its own.
TEST(FixRoutableExecutor, ARepeatedReplacedReportLeavesTheOrderFindable)
{
  const Tags finals[] = {
      {{37, "9001"}, {11, "3"}},
      {{11, "900"}, {41, "1"}},
      {{37, "9001"}, {11, "900"}, {41, "3"}},
  };
  const Tags first{{37, "9001"}, {11, "2"}, {41, "1"}, {150, "5"}, {39, "0"}};
  const Tags second{{37, "9001"}, {11, "3"}, {41, "2"}, {150, "5"}, {39, "0"}};
  for (const bool sameNumber : {true, false})
  {
    for (const Tags& last : finals)
    {
      SCOPED_TRACE(::testing::PrintToString(last) + (sameNumber ? ", 43=Y" : ", 97=Y"));
      NamesHarness h({1, 4});
      const uint64_t seq = h.peer.seq;
      h.initiator.onFrame(h.peer.admin("8", first), 0);
      h.initiator.onFrame(h.peer.admin("8", second), 0);
      ASSERT_EQ(h.working(), (Working{{1, "3"}, {4, "4"}}));
      if (sameNumber)
      {
        h.initiator.onFrame(h.peer.admin("8", first, seq, /*possDup*/ true), 0);
        EXPECT_EQ(h.working(), (Working{{1, "3"}, {4, "4"}}));
      }
      else
      {
        Tags resent = first;
        resent.emplace_back(97, "Y");
        h.initiator.onFrame(h.peer.admin("8", resent), 0);
        EXPECT_EQ(h.exec.liveOrderCount(), 2u);
      }
      h.canceled(last);
      EXPECT_EQ(h.working(), (Working{{4, "4"}}));

      h.send(1);
      for (const char* name : {"2", "3", "900"})
      {
        h.canceled({{37, "9001"}, {11, name}});
      }
      EXPECT_EQ(h.working(), (Working{{1, "1"}, {4, "4"}}));
    }
  }
}

// 37, 11 and 41 are read whole or not at all.
TEST(FixClientCodec, AnIdentifierThatIsNotWhollyANumberReadsAsZero)
{
  const std::pair<const char*, uint64_t> cases[] = {
      {nullptr, 0},
      {"77", 77},
      {"18446744073709551615", UINT64_MAX},
      {"18446744073709551616", 0},
      {"12AB", 0},
      {"AB12", 0},
      {"12.0", 0},
      {"12 ", 0},
      {" 12", 0},
      {"+12", 0},
      {"-12", 0},
      {"", 0},
  };
  const auto read = [](const char* type, const std::vector<std::pair<int, std::string>>& tags)
  {
    return *fix::ClientCodec::decode(
        fix::encodeAdmin(type, 2, "VENUE", "CLIENT", fix::sendingTime(0), tags));
  };
  for (const auto& [text, value] : cases)
  {
    SCOPED_TRACE(text == nullptr ? "absent" : text);
    for (const int tag : {37, 11, 41})
    {
      SCOPED_TRACE(tag);
      std::vector<std::pair<int, std::string>> tags{{150, "5"}, {39, "0"}};
      for (const int other : {37, 11, 41})
      {
        if (other != tag)
        {
          tags.emplace_back(other, std::to_string(other));
        }
        else if (text != nullptr)
        {
          tags.emplace_back(tag, text);
        }
      }
      const auto of = [&](int asked) -> uint64_t
      { return asked == tag ? value : static_cast<uint64_t>(asked); };
      const auto e = std::get<fix::ExecutionReport>(read("8", tags));
      EXPECT_EQ(e.orderId, of(37));
      EXPECT_EQ(e.clOrdId, of(11));
      EXPECT_EQ(e.origClOrdId, of(41));
      EXPECT_EQ(e.execType, fix::ExecType::Replaced);
      EXPECT_TRUE(e.hasName);
      const auto refused = std::get<fix::CancelReject>(read("9", tags));
      EXPECT_EQ(refused.orderId, of(37));
      EXPECT_EQ(refused.clOrdId, of(11));
      EXPECT_EQ(refused.origClOrdId, of(41));
    }
    for (const int tag : {11, 41})
    {
      SCOPED_TRACE(tag);
      std::vector<std::pair<int, std::string>> tags{{37, "1"}, {150, "5"}, {39, "0"}};
      if (text != nullptr)
      {
        tags.emplace_back(tag, text);
      }
      EXPECT_EQ(std::get<fix::ExecutionReport>(read("8", tags)).hasName,
                text != nullptr && *text != '\0');
    }
  }
}

// ---- decimals at the scale of the instrument ---------------------------------

namespace
{
struct Written
{
  int64_t raw;
  const char* text;
};

struct Instrument
{
  SymbolId id;
  fix::InstrumentScale scale;
  Written prices[3];
  Written quantities[2];
};

constexpr SymbolId kNotListed = 9;

const Instrument kInstruments[] = {
    {1,
     {1'000'000'000'000, 10'000},
     {{12'345'678, "0.000012345678"}, {9'000'000'000'001, "9.000000000001"}, {1'500'000'000'000, "1.5"}},
     {{123'456'789, "12345.6789"}, {10'001, "1.0001"}}},
    {2,
     {10'000, 10'000'000'000},
     {{1'234'567, "123.4567"}, {1'230'001, "123.0001"}, {1, "0.0001"}},
     {{25'000'000'001, "2.5000000001"}, {5, "0.0000000005"}}},
    {3, {1, 1}, {{7'000'000, "7000000"}, {6'999'999, "6999999"}, {1, "1"}}, {{42, "42"}, {10, "10"}}},
    {4,
     {1'000'000'000'000'000'000, 1'000'000'000'000'000'000},
     {{INT64_MAX, "9.223372036854775807"}, {1, "0.000000000000000001"}, {2'000'000'000'000'000'000, "2"}},
     {{1'000'000'000'000'000'001, "1.000000000000000001"}, {500'000'000'000'000'000, "0.5"}}},
    {5,
     {1'000'000'000'000'000, 100},
     {{1'000'000'000'000'001, "1.000000000000001"}, {999, "0.000000000000999"}, {INT64_MAX, "9223.372036854775807"}},
     {{1'050, "10.5"}, {INT64_MAX, "92233720368547758.07"}}},
    {kNotListed,
     {},
     {{10'025'000'000, "100.25"}, {1, "0.00000001"}, {INT64_MAX, "92233720368.54775807"}},
     {{500'000'000, "5"}, {250'000'001, "2.50000001"}}},
};

fix::InstrumentScales listedScales()
{
  fix::InstrumentScales out;
  for (const Instrument& i : kInstruments)
  {
    if (i.id != kNotListed)
    {
      out[i.id] = i.scale;
    }
  }
  return out;
}

fix::FixInitiatorConfig scaledConfig(fix::InstrumentScales scales = listedScales())
{
  fix::FixInitiatorConfig c = Harness::defaults();
  c.scales = std::move(scales);
  return c;
}

fix::NewOrderRequest orderFor(const Instrument& i, uint64_t id)
{
  fix::NewOrderRequest o;
  o.clOrdId = id;
  o.symbol = i.id;
  o.type = OrderType::STOP_LIMIT;
  o.price = Price::fromRaw(i.prices[0].raw);
  o.triggerPrice = Price::fromRaw(i.prices[1].raw);
  o.quantity = Quantity::fromRaw(i.quantities[0].raw);
  o.visibleQuantity = Quantity::fromRaw(i.quantities[1].raw);
  return o;
}

fix::CancelRequest cancelFor(const Instrument& i, uint64_t id)
{
  fix::CancelRequest c;
  c.origClOrdId = 1;
  c.clOrdId = id;
  c.symbol = i.id;
  c.quantity = Quantity::fromRaw(i.quantities[0].raw);
  return c;
}

fix::CancelReplaceRequest replaceFor(const Instrument& i, uint64_t id)
{
  fix::CancelReplaceRequest r;
  r.origClOrdId = 1;
  r.clOrdId = id;
  r.symbol = i.id;
  r.price = Price::fromRaw(i.prices[2].raw);
  r.quantity = Quantity::fromRaw(i.quantities[1].raw);
  return r;
}

// The message made by one of the three functions above.
void expectDecimalsOf(const Instrument& i, const std::string& msg)
{
  SCOPED_TRACE(msg);
  EXPECT_TRUE(fix::checksumValid(msg));
  fix::Fields f = fix::parseFields(msg);
  EXPECT_EQ(f[55], std::to_string(i.id));
  if (f[35] == "D")
  {
    EXPECT_EQ(f[38], i.quantities[0].text);
    EXPECT_EQ(f[111], i.quantities[1].text);
    EXPECT_EQ(f[44], i.prices[0].text);
    EXPECT_EQ(f[99], i.prices[1].text);
  }
  else if (f[35] == "F")
  {
    EXPECT_EQ(f[38], i.quantities[0].text);
    EXPECT_EQ(f.count(44), 0u);
  }
  else
  {
    EXPECT_EQ(f[35], "G");
    EXPECT_EQ(f[38], i.quantities[1].text);
    EXPECT_EQ(f[44], i.prices[2].text);
  }
}

using Tags = std::vector<std::pair<int, std::string>>;

Tags fillOf(const Instrument& i)
{
  return {{37, "70"}, {11, "7"}, {55, std::to_string(i.id)}, {150, "F"}, {39, "1"}, {32, i.quantities[0].text}, {31, i.prices[0].text}, {6, i.prices[1].text}, {151, i.quantities[1].text}, {44, i.prices[2].text}};
}

void expectRawsOf(const Instrument& i, const fix::ExecutionReport& e)
{
  SCOPED_TRACE(i.id);
  EXPECT_EQ(e.symbol, i.id);
  EXPECT_EQ(e.lastQty.raw(), i.quantities[0].raw);
  EXPECT_EQ(e.lastPx.raw(), i.prices[0].raw);
  EXPECT_EQ(e.avgPx.raw(), i.prices[1].raw);
  EXPECT_EQ(e.leavesQty.raw(), i.quantities[1].raw);
  EXPECT_EQ(e.price.raw(), i.prices[2].raw);
  EXPECT_EQ(e.unread, std::vector<int>{});
}

fix::ExecutionReport readReport(const Tags& tags, const fix::InstrumentScales& scales)
{
  const auto r = fix::ClientCodec::decode(
      fix::encodeAdmin("8", 2, "VENUE", "CLIENT", fix::sendingTime(0), tags), scales);
  return std::get<fix::ExecutionReport>(r.value());
}

constexpr int kDecimalTags[] = {32, 31, 6, 151, 44};

int64_t rawOf(const fix::ExecutionReport& e, int tag)
{
  return tag == 32    ? e.lastQty.raw()
         : tag == 31  ? e.lastPx.raw()
         : tag == 6   ? e.avgPx.raw()
         : tag == 151 ? e.leavesQty.raw()
                      : e.price.raw();
}

// Prices have four digits after the point, quantities two.
const fix::InstrumentScales kFourAndTwo = {{1, {10'000, 100}}};

const std::map<int, Written> kGoodDecimals = {
    {32, {250, "2.5"}}, {31, {1'002'500, "100.25"}}, {6, {995'000, "99.5"}}, {151, {700, "7"}}, {44, {1'010'001, "101.0001"}}};

// A fill whose decimals are kGoodDecimals but for `changed`; nullptr leaves the
// tag out.
Tags fillWith(const std::map<int, const char*>& changed)
{
  Tags tags{{37, "70"}, {11, "7"}, {41, "6"}, {55, "1"}, {54, "2"}, {150, "F"}, {39, "1"}, {58, "note"}, {20001, "31"}, {20002, "32"}};
  for (const auto& [tag, good] : kGoodDecimals)
  {
    const auto it = changed.find(tag);
    const char* text = it != changed.end() ? it->second : good.text;
    if (text != nullptr)
    {
      tags.emplace_back(tag, text);
    }
  }
  return tags;
}

// Everything in the report but the decimals in `changed`, which are zero.
void expectTheRestOfTheFill(const fix::ExecutionReport& e, const std::map<int, const char*>& changed)
{
  EXPECT_EQ(e.orderId, 70u);
  EXPECT_EQ(e.clOrdId, 7u);
  EXPECT_EQ(e.origClOrdId, 6u);
  EXPECT_TRUE(e.hasName);
  EXPECT_EQ(e.symbol, 1u);
  EXPECT_TRUE(e.hasSide);
  EXPECT_EQ(e.side, Side::SELL);
  EXPECT_EQ(e.execType, fix::ExecType::Trade);
  EXPECT_EQ(e.ordStatus, "1");
  EXPECT_EQ(e.text, "note");
  EXPECT_EQ(e.heldId, 31u);
  EXPECT_EQ(e.makerId, 32u);
  for (const auto& [tag, good] : kGoodDecimals)
  {
    EXPECT_EQ(rawOf(e, tag), changed.count(tag) != 0 ? 0 : good.raw) << tag;
  }
}

std::vector<int> sorted(std::vector<int> v)
{
  std::sort(v.begin(), v.end());
  return v;
}
}  // namespace

TEST(FixInstrumentScale, RequestsOfOneSessionArePrintedEachAtItsOwnScale)
{
  Harness h{scaledConfig()};
  Peer p;
  h.logon(p);
  uint64_t id = 100;
  for (int round = 0; round < 2; ++round)
  {
    for (const Instrument& i : kInstruments)
    {
      ASSERT_TRUE(h.initiator.submit(orderFor(i, ++id), 0));
      expectDecimalsOf(i, h.sent.back());
      ASSERT_TRUE(h.initiator.cancel(cancelFor(i, ++id), 0));
      expectDecimalsOf(i, h.sent.back());
    }
    for (const Instrument& i : kInstruments)
    {
      ASSERT_TRUE(h.initiator.replace(replaceFor(i, ++id), 0));
      expectDecimalsOf(i, h.sent.back());
    }
  }
}

TEST(FixInstrumentScale, ReportsOfOneSessionAreReadEachAtItsOwnScale)
{
  Harness h{scaledConfig()};
  Peer p;
  h.logon(p);
  for (int round = 0; round < 2; ++round)
  {
    for (const Instrument& i : kInstruments)
    {
      h.reports.clear();
      h.initiator.onFrame(p.admin("8", fillOf(i)), 0);
      ASSERT_EQ(h.reports.size(), 1u);
      expectRawsOf(i, std::get<fix::ExecutionReport>(h.reports[0]));
    }
  }
}

TEST(FixInstrumentScale, AReplayCarriesTheSameDecimals)
{
  Harness h{scaledConfig()};
  Peer p;
  h.logon(p);
  std::vector<std::pair<const Instrument*, std::string>> originals;
  uint64_t id = 100;
  for (const Instrument& i : kInstruments)
  {
    ASSERT_TRUE(h.initiator.submit(orderFor(i, ++id), 0));
    originals.emplace_back(&i, h.sent.back());
    ASSERT_TRUE(h.initiator.cancel(cancelFor(i, ++id), 0));
    originals.emplace_back(&i, h.sent.back());
    ASSERT_TRUE(h.initiator.replace(replaceFor(i, ++id), 0));
    originals.emplace_back(&i, h.sent.back());
  }
  const size_t from = h.sent.size();
  h.initiator.onFrame(p.admin("2", {{7, "2"}, {16, "0"}}), kSec);
  ASSERT_EQ(h.sent.size(), from + originals.size());
  for (size_t n = 0; n < originals.size(); ++n)
  {
    fix::Fields f = fix::parseFields(h.sent[from + n]);
    EXPECT_EQ(f[43], "Y");
    EXPECT_EQ(f[11], fix::parseFields(originals[n].second)[11]);
    expectDecimalsOf(*originals[n].first, h.sent[from + n]);
  }
}

TEST(FixInstrumentScale, TheCodecTakesTheScaleAsAnArgument)
{
  const std::string now52 = fix::sendingTime(0);
  for (const Instrument& i : kInstruments)
  {
    const auto check = [&](const auto& request)
    {
      expectDecimalsOf(i, fix::ClientCodec::encode(request, i.scale));
      expectDecimalsOf(i, fix::ClientCodec::encodeSequenced(request, 7, "CLIENT", "VENUE", now52, false, {},
                                                            i.scale));
      const std::string again =
          fix::ClientCodec::encodeSequenced(request, 7, "CLIENT", "VENUE", now52, true, now52, i.scale);
      expectDecimalsOf(i, again);
      EXPECT_EQ(fix::parseFields(again)[43], "Y");
      EXPECT_EQ(fix::parseFields(again)[122], now52);
    };
    check(orderFor(i, 11));
    check(cancelFor(i, 12));
    check(replaceFor(i, 13));
    expectRawsOf(i, readReport(fillOf(i), listedScales()));
  }
}

TEST(FixInstrumentScale, WithoutAScaleTheCodecCountsAt1e8)
{
  const Instrument& plain = kInstruments[std::size(kInstruments) - 1];
  ASSERT_EQ(plain.id, kNotListed);
  const std::string now52 = fix::sendingTime(0);
  const auto check = [&](const auto& request)
  {
    const std::string bare = fix::ClientCodec::encode(request);
    expectDecimalsOf(plain, bare);
    EXPECT_EQ(bare, fix::ClientCodec::encode(request, {100'000'000, 100'000'000}));
    const std::string framed = fix::ClientCodec::encodeSequenced(request, 7, "CLIENT", "VENUE", now52);
    expectDecimalsOf(plain, framed);
    EXPECT_EQ(framed, fix::ClientCodec::encodeSequenced(request, 7, "CLIENT", "VENUE", now52, false, {},
                                                        {100'000'000, 100'000'000}));
  };
  check(orderFor(plain, 11));
  check(cancelFor(plain, 12));
  check(replaceFor(plain, 13));
  const auto r = fix::ClientCodec::decode(
      fix::encodeAdmin("8", 2, "VENUE", "CLIENT", now52, fillOf(plain)));
  ASSERT_TRUE(r.has_value());
  expectRawsOf(plain, std::get<fix::ExecutionReport>(*r));
}

TEST(FixInstrumentScale, ADecimalThatCannotBeReadIsNamedInUnread)
{
  for (const int tag : kDecimalTags)
  {
    for (const char* text : {"1.00001", "0.000012345678", "-1", "-0.5", "+1", "", "abc", "1e3", "1,5", "1.5x", " 1",
                             "1 ", "1.2.3", "nan", ".", "-", "0x10", "92233720368547758.08",
                             "922337203685477580700", "99999999999999999999999999"})
    {
      SCOPED_TRACE(std::to_string(tag) + "=" + text);
      const std::map<int, const char*> changed{{tag, text}};
      const fix::ExecutionReport e = readReport(fillWith(changed), kFourAndTwo);
      EXPECT_EQ(e.unread, std::vector<int>{tag});
      expectTheRestOfTheFill(e, changed);
    }
  }
}

TEST(FixInstrumentScale, TheDigitsOfAPriceAndOfAQuantityAreLimitedSeparately)
{
  const std::map<int, const char*> changed{{32, "1.001"}, {31, "1.001"}, {6, "1.001"}, {151, "1.001"}, {44, "1.001"}};
  const fix::ExecutionReport e = readReport(fillWith(changed), kFourAndTwo);
  EXPECT_EQ(sorted(e.unread), (std::vector<int>{32, 151}));
  EXPECT_EQ(e.lastQty.raw(), 0);
  EXPECT_EQ(e.leavesQty.raw(), 0);
  EXPECT_EQ(e.lastPx.raw(), 10'010);
  EXPECT_EQ(e.avgPx.raw(), 10'010);
  EXPECT_EQ(e.price.raw(), 10'010);

  // The same text is a price or not by the instrument it is the price of.
  const Tags fill{{55, "1"}, {150, "F"}, {31, "0.000012345678"}};
  EXPECT_EQ(readReport(fill, {}).unread, std::vector<int>{31});
  EXPECT_EQ(readReport(fill, {}).lastPx.raw(), 0);
  EXPECT_EQ(readReport(fill, listedScales()).unread, std::vector<int>{});
  EXPECT_EQ(readReport(fill, listedScales()).lastPx.raw(), 12'345'678);
}

TEST(FixInstrumentScale, OnlyWhatCameAndCouldNotBeReadIsNamed)
{
  const std::map<int, const char*> allBad{{32, "x"}, {31, "x"}, {6, "x"}, {151, "x"}, {44, "x"}};
  const fix::ExecutionReport bad = readReport(fillWith(allBad), kFourAndTwo);
  EXPECT_EQ(sorted(bad.unread), (std::vector<int>{6, 31, 32, 44, 151}));
  expectTheRestOfTheFill(bad, allBad);

  const std::map<int, const char*> none{{32, nullptr}, {31, nullptr}, {6, nullptr}, {151, nullptr}, {44, nullptr}};
  const fix::ExecutionReport absent = readReport(fillWith(none), kFourAndTwo);
  EXPECT_EQ(absent.unread, std::vector<int>{});
  expectTheRestOfTheFill(absent, none);

  for (const int tag : kDecimalTags)
  {
    for (const char* text : {static_cast<const char*>(nullptr), "0", "0.0", "0.00000000000000000000000", "000"})
    {
      SCOPED_TRACE(std::to_string(tag) + "=" + (text == nullptr ? "(absent)" : text));
      const std::map<int, const char*> changed{{tag, text}};
      const fix::ExecutionReport e = readReport(fillWith(changed), kFourAndTwo);
      EXPECT_EQ(e.unread, std::vector<int>{});
      expectTheRestOfTheFill(e, changed);
    }
    // Zeros past the last digit of the scale say nothing new.
    const fix::ExecutionReport e = readReport(fillWith({{tag, "1.50000000000000000000000"}}), kFourAndTwo);
    EXPECT_EQ(e.unread, std::vector<int>{});
    EXPECT_EQ(rawOf(e, tag), tag == 32 || tag == 151 ? 150 : 15'000);
  }
}

TEST(FixInstrumentScale, AReportThatDoesNotNameItsInstrumentIsNotCountedAt1e8)
{
  const Tags cancel{{37, "7"}, {11, "51"}, {150, "4"}, {39, "4"}, {32, "0"}, {151, "4.5"}, {44, "1.25"}};
  const fix::ExecutionReport e = readReport(cancel, kFourAndTwo);
  EXPECT_EQ(e.execType, fix::ExecType::Canceled);
  EXPECT_EQ(sorted(e.unread), (std::vector<int>{44, 151}));
  EXPECT_EQ(e.leavesQty.raw(), 0);
  EXPECT_EQ(e.price.raw(), 0);

  const fix::ExecutionReport standard = readReport(cancel, {});
  EXPECT_EQ(standard.unread, std::vector<int>{});
  EXPECT_EQ(standard.leavesQty.raw(), 450'000'000);
  EXPECT_EQ(standard.price.raw(), 125'000'000);
}

// 4294967297 is 1 in 32 bits. Instrument 0 and 1 have scales here, so a number
// read at either of them would be wrong without a sign of it.
TEST(FixInstrumentScale, ASymbolThatIsNotAnInstrumentNumberIsNoInstrument)
{
  const fix::InstrumentScales scales{{0, {100, 100}}, {1, {1'000, 1'000}}};
  for (const char* symbol : {"BTCUSD", "1BTC", "1 ", " 1", "-1", "+1", "1.0", "", "4294967296", "4294967297",
                             "18446744073709551617"})
  {
    SCOPED_TRACE(symbol);
    const Tags fill{{37, "7"}, {11, "51"}, {55, symbol}, {150, "F"}, {39, "1"}, {32, "0.5"}, {31, "1.25"}, {151, "0"}};
    const fix::ExecutionReport e = readReport(fill, scales);
    EXPECT_EQ(e.symbol, 0u);
    EXPECT_EQ(e.execType, fix::ExecType::Trade);
    EXPECT_EQ(sorted(e.unread), (std::vector<int>{31, 32}));
    EXPECT_EQ(e.lastQty.raw(), 0);
    EXPECT_EQ(e.lastPx.raw(), 0);

    const fix::ExecutionReport standard = readReport(fill, {});
    EXPECT_EQ(standard.symbol, 0u);
    EXPECT_EQ(standard.unread, std::vector<int>{});
    EXPECT_EQ(standard.lastQty.raw(), 50'000'000);
    EXPECT_EQ(standard.lastPx.raw(), 125'000'000);
  }

  for (const auto& [symbol, id, qty] : std::vector<std::tuple<const char*, SymbolId, int64_t>>{
           {"0", 0, 50}, {"1", 1, 500}, {"01", 1, 500}, {"4294967295", 4294967295u, 50'000'000}})
  {
    SCOPED_TRACE(symbol);
    const fix::ExecutionReport e =
        readReport({{37, "7"}, {11, "51"}, {55, symbol}, {150, "F"}, {39, "1"}, {32, "0.5"}, {151, "0"}}, scales);
    EXPECT_EQ(e.symbol, id);
    EXPECT_EQ(e.unread, std::vector<int>{});
    EXPECT_EQ(e.lastQty.raw(), qty);
  }
}

TEST(FixInstrumentScale, AReportWithAnUnreadDecimalIsDeliveredLikeAnyOther)
{
  Harness h{scaledConfig(kFourAndTwo)};
  Peer p;
  h.logon(p);
  const std::map<int, const char*> changed{{31, "1.00001"}, {151, "-7"}};
  h.initiator.onFrame(p.admin("8", fillWith(changed)), 0);
  h.initiator.onFrame(p.admin("8", fillWith({})), 0);
  ASSERT_EQ(h.reports.size(), 2u);
  EXPECT_EQ(h.initiator.seqState().expectedIn, 4u);
  EXPECT_TRUE(h.initiator.loggedOn());
  EXPECT_EQ(h.count("3") + h.count("j"), 0u);

  const auto& first = std::get<fix::ExecutionReport>(h.reports[0]);
  EXPECT_EQ(sorted(first.unread), (std::vector<int>{31, 151}));
  expectTheRestOfTheFill(first, changed);
  const auto& second = std::get<fix::ExecutionReport>(h.reports[1]);
  EXPECT_EQ(second.unread, std::vector<int>{});
  expectTheRestOfTheFill(second, {});
}

TEST(FixInstrumentScale, AScaleThatIsNotAPowerOfTenIsRefusedWithTheInstrumentNamed)
{
  constexpr SymbolId kBad = 4711;
  for (const int64_t scale : {int64_t{0}, int64_t{-1}, int64_t{-10}, int64_t{-100'000'000}, INT64_MIN, int64_t{2},
                              int64_t{3}, int64_t{20}, int64_t{250}, int64_t{100'000'001}, INT64_MAX})
  {
    for (const fix::InstrumentScale& bad :
         {fix::InstrumentScale{scale, 100}, fix::InstrumentScale{100, scale}, fix::InstrumentScale{scale, scale}})
    {
      SCOPED_TRACE(std::to_string(bad.price) + " and " + std::to_string(bad.qty));
      try
      {
        fix::FixInitiator i{scaledConfig({{8203, {1'000, 10}}, {kBad, bad}, {8204, {}}})};
        ADD_FAILURE() << "taken";
      }
      catch (const std::invalid_argument& e)
      {
        EXPECT_NE(std::string(e.what()).find("4711"), std::string::npos) << e.what();
        EXPECT_EQ(std::string(e.what()).find("820"), std::string::npos) << e.what();
      }
    }
  }
}

TEST(FixInstrumentScale, EveryPowerOfTenIsAScale)
{
  int64_t scale = 1;
  for (int digits = 0; digits <= 18; ++digits)
  {
    SCOPED_TRACE(scale);
    EXPECT_NO_THROW(fix::FixInitiator{scaledConfig({{1, {scale, 1}}, {2, {1, scale}}})});
    if (digits < 18)
    {
      scale *= 10;
    }
  }
  EXPECT_EQ(scale, 1'000'000'000'000'000'000);
  EXPECT_NO_THROW(fix::FixInitiator{scaledConfig({})});
}
