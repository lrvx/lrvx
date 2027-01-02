/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Market-data feed completeness: the two timestamps, the trading-status
 * message and the derivatives layer -- on every path (live increment, resend,
 * snapshot) and in both encodings, without breaking a reader of the previous
 * schema version.
 */
#include "lrvx-venue/fix_md_codec.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/market_data.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/md_encoder.h"
#include "lrvx-venue/sbe_md_codec.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <utility>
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
constexpr AssetId QUOTE = 1;
constexpr uint64_t VENUE = 999;
constexpr int64_t SEC = 1'000'000'000LL;

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }
Amount quote(double v) { return amountOf(Volume::fromDouble(v)); }

SymbolConfig cfg()
{
  SymbolConfig c;
  c.id = SYM;
  c.tickSize = px(0.01);
  c.minPrice = px(1.0);
  c.maxPrice = px(1000.0);
  return c;
}

SymbolConfig perpCfg()
{
  SymbolConfig c = cfg();
  c.quoteAsset = QUOTE;
  c.linearPerp = true;
  c.initialMarginBps = 1000;                  // 10x
  c.fundingIntervalNs = DurationNs{8 * SEC};  // a funding calendar the feed can publish
  return c;
}

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct = 1)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::LIMIT;
  o.price = px(p);
  o.quantity = qty(q);
  o.accountId = acct;
  return o;
}

// A publisher wired to an engine, collecting everything it emits.
struct Feed
{
  std::vector<MdMessage> out;
  // The publisher is two megabytes of preallocated ring, so it lives on the
  // heap and this struct holds a reference to it. A Feed on the stack would
  // otherwise overflow a Windows thread's one-megabyte default.
  std::unique_ptr<MarketDataPublisher<>> mdHolder;
  MarketDataPublisher<>& md;
  MatchingEngine<MatchingBook> eng;

  explicit Feed(SymbolConfig c = cfg())
      : mdHolder(std::make_unique<MarketDataPublisher<>>([this](const MdMessage& m)
                                                         { out.push_back(m); }, px(0.01), SYM)),
        md(*mdHolder),
        eng(c, [this](const OutboundEvent& e)
            { md.onEvent(e, eng.engineTimeNs()); })
  {
  }

  const MdMessage* firstOf(MdType t) const
  {
    for (const MdMessage& m : out)
    {
      if (m.type == t)
      {
        return &m;
      }
    }
    return nullptr;
  }
  const MdMessage* lastOf(MdType t) const
  {
    const MdMessage* found = nullptr;
    for (const MdMessage& m : out)
    {
      if (m.type == t)
      {
        found = &m;
      }
    }
    return found;
  }
  size_t countOf(MdType t) const
  {
    size_t n = 0;
    for (const MdMessage& m : out)
    {
      n += m.type == t ? 1 : 0;
    }
    return n;
  }
};

// ---------------------------------------------------------------- timestamps

// Every message on the live path carries both times: the engine's sequencer-ts
// (exactly the ts the causing command was submitted at) and a wall clock that
// is at or after it. Neither is left at zero, on any message type.
void test_timestamps_on_every_message()
{
  std::printf("test_timestamps_on_every_message\n");
  Feed f;
  f.eng.submit(limit(1, Side::SELL, 100, 5), 1000);
  f.eng.submit(limit(2, Side::BUY, 100, 2), 2000);  // trade + executed
  f.eng.submit(CancelOrder{1, SYM, {}, 1}, 3000);
  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 4000);

  CHECK(!f.out.empty());
  int64_t prevEngine = 0;
  int64_t prevSend = 0;
  for (const MdMessage& m : f.out)
  {
    CHECK(m.engineTsNs != 0);
    CHECK(m.sendTsNs != 0);
    CHECK(m.engineTsNs >= prevEngine);  // sequencer time never goes backwards
    CHECK(m.sendTsNs >= prevSend);      // nor does the latched send clock
    prevEngine = m.engineTsNs;
    prevSend = m.sendTsNs;
  }
  // The engine ts is the submit ts, not a clock read: it is exactly what the
  // caller sequenced the command at.
  CHECK(f.out.front().engineTsNs == 1000);
  CHECK(f.out.back().engineTsNs == 4000);
  CHECK(f.lastOf(MdType::Trade) != nullptr && f.lastOf(MdType::Trade)->engineTsNs == 2000);
}

// Replaying the same command stream reproduces every engineTsNs bit for bit;
// sendTsNs is a wall-clock read and does not reproduce. That asymmetry is the
// contract: engineTs may enter a determinism digest, sendTs may not.
void test_engine_ts_replays_send_ts_does_not()
{
  std::printf("test_engine_ts_replays_send_ts_does_not\n");
  const std::vector<std::pair<int64_t, InboundCommand>> stream{
      {10, InboundCommand{limit(1, Side::SELL, 100, 5)}},
      {20, InboundCommand{limit(2, Side::BUY, 101, 5, 2)}},
      {30, InboundCommand{AdminCmd{SYM, AdminAction::Halt}}},
      {40, InboundCommand{AdminCmd{SYM, AdminAction::Resume}}},
  };

  auto run = [&]
  {
    Feed f;
    for (const auto& [ts, c] : stream)
    {
      f.eng.submit(c, ts);
    }
    return f.out;
  };

  const auto a = run();
  const auto b = run();
  CHECK(a.size() == b.size() && !a.empty());
  bool engineIdentical = true;
  bool anySendDiffers = false;
  for (size_t i = 0; i < a.size() && i < b.size(); ++i)
  {
    engineIdentical = engineIdentical && a[i].engineTsNs == b[i].engineTsNs;
    anySendDiffers = anySendDiffers || a[i].sendTsNs != b[i].sendTsNs;
  }
  CHECK(engineIdentical);
  CHECK(anySendDiffers);  // a wall clock advanced between the two runs
}

// A snapshot states when each resting order arrived, and a resend restamps the
// send time while leaving the event's own time alone -- which is how a
// consumer tells a replayed copy from the original.
void test_snapshot_and_resend_timestamps()
{
  std::printf("test_snapshot_and_resend_timestamps\n");
  Feed f;
  f.eng.submit(limit(1, Side::SELL, 100, 5), 1'000);
  f.eng.submit(limit(2, Side::SELL, 101, 3), 2'000);

  const MdSnapshot snap = f.md.snapshotAtomic();
  CHECK(snap.orders.size() == 2);
  for (const MdMessage& m : snap.orders)
  {
    CHECK(m.engineTsNs == (m.id == 1 ? 1'000 : 2'000));  // the accept time, not "now"
    CHECK(m.sendTsNs >= f.out.back().sendTsNs);          // the snapshot went out later
  }

  const auto replay = f.md.resendFrom(1);
  CHECK(replay.has_value() && replay->size() == f.out.size());
  for (size_t i = 0; i < replay->size(); ++i)
  {
    CHECK((*replay)[i].engineTsNs == f.out[i].engineTsNs);  // the event's own time survives
    CHECK((*replay)[i].sendTsNs >= f.out[i].sendTsNs);      // this transmission is later
  }
}

// -------------------------------------------------------------- trading status

// Halt and resume reach the wire as transitions, with the state the engine is
// actually in -- not inferred from a silent feed.
void test_halt_and_resume_visible()
{
  std::printf("test_halt_and_resume_visible\n");
  Feed f;
  f.eng.submit(limit(1, Side::SELL, 100, 5), 10);
  CHECK(f.countOf(MdType::TradingStatus) == 0);  // nothing has changed yet

  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 20);
  const MdMessage* halted = f.lastOf(MdType::TradingStatus);
  CHECK(halted != nullptr);
  CHECK(halted->status == TradingStatus::Halted);
  CHECK(halted->reason == TradingStatusReason::Administrative);
  CHECK(halted->untilNs == 0);  // an operator halt has no deadline
  CHECK(halted->seq != 0 && halted->epoch == f.md.epoch());

  // Halting an already halted symbol is not a transition: no duplicate.
  const size_t afterHalt = f.countOf(MdType::TradingStatus);
  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 30);
  CHECK(f.countOf(MdType::TradingStatus) == afterHalt);

  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Resume}}, 40);
  CHECK(f.lastOf(MdType::TradingStatus)->status == TradingStatus::Trading);
  CHECK(f.lastOf(MdType::TradingStatus)->engineTsNs == 40);
}

// The timed volatility pause is its own state, carries its deadline, and its
// expiry is published too -- a subscriber never has to time it out itself.
void test_luld_pause_visible()
{
  std::printf("test_luld_pause_visible\n");
  SymbolConfig c = cfg();
  c.luldBps = 500;                   // +/- 5%
  c.luldHaltNs = DurationNs{1'000};  // short pause
  Feed f(c);
  f.eng.submit(limit(1, Side::SELL, 100, 5), 100);
  f.eng.submit(limit(2, Side::BUY, 100, 5, 2), 200);  // last price = 100 -> band [95, 105]

  NewOrder sweep = limit(3, Side::SELL, 0, 5, 2);
  sweep.type = OrderType::MARKET;
  f.eng.submit(limit(4, Side::BUY, 90, 5, 3), 300);  // a bid well below the band
  f.eng.submit(sweep, 400);                          // market sell prints 90 -> breach

  const MdMessage* pause = f.lastOf(MdType::TradingStatus);
  CHECK(pause != nullptr);
  CHECK(pause->status == TradingStatus::LuldPause);
  CHECK(pause->reason == TradingStatusReason::LuldBreach);
  CHECK(pause->untilNs == 400 + 1'000);  // the deadline in sequencer time
  CHECK(pause->engineTsNs == 400);

  // Past the deadline the engine resumes and says so.
  f.eng.submit(InboundCommand{TimeTick{SYM}}, 400 + 1'001);
  const MdMessage* back = f.lastOf(MdType::TradingStatus);
  CHECK(back->status == TradingStatus::Trading);
  CHECK(back->reason == TradingStatusReason::LuldPauseElapsed);
}

// An auction is three states, not one: accumulation, the uncross, and the
// continuous session that follows.
void test_auction_phases_visible()
{
  std::printf("test_auction_phases_visible\n");
  Feed f;
  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::BeginPreOpen}}, 10);
  CHECK(f.lastOf(MdType::TradingStatus)->status == TradingStatus::AuctionPreOpen);

  f.eng.submit(limit(1, Side::SELL, 100, 5), 20);
  f.eng.submit(limit(2, Side::BUY, 100, 5, 2), 30);  // crossed, accumulating
  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::OpenContinuous}}, 40);

  std::vector<lrvx::venue::TradingStatus> seen;
  for (const MdMessage& m : f.out)
  {
    if (m.type == MdType::TradingStatus)
    {
      seen.push_back(m.status);
    }
  }
  CHECK(seen.size() == 3);
  CHECK(seen[0] == TradingStatus::AuctionPreOpen);
  CHECK(seen[1] == TradingStatus::AuctionUncross);
  CHECK(seen[2] == TradingStatus::Trading);

  // The uncross fills are bracketed by the uncross status and the resume, so a
  // consumer can attribute them to the auction.
  size_t uncrossAt = 0, tradeAt = 0, resumeAt = 0;
  for (size_t i = 0; i < f.out.size(); ++i)
  {
    if (f.out[i].type == MdType::TradingStatus &&
        f.out[i].status == TradingStatus::AuctionUncross)
    {
      uncrossAt = i;
    }
    if (f.out[i].type == MdType::Trade)
    {
      tradeAt = i;
    }
    if (f.out[i].type == MdType::TradingStatus && f.out[i].status == TradingStatus::Trading)
    {
      resumeAt = i;
    }
  }
  CHECK(uncrossAt < tradeAt && tradeAt < resumeAt);
}

// ---------------------------------------------------------------- derivatives

void test_mark_funding_and_open_interest_visible()
{
  std::printf("test_mark_funding_and_open_interest_visible\n");
  Ledger led;
  led.deposit(1, QUOTE, quote(10'000));
  led.deposit(2, QUOTE, quote(10'000));
  Feed f(perpCfg());
  f.eng.setLedger(&led, VENUE);

  f.eng.submit(InboundCommand{SetMark{SYM, {}, px(100)}}, 1 * SEC);
  const MdMessage* first = f.lastOf(MdType::DerivativesUpdate);
  CHECK(first != nullptr);
  CHECK(first->price == px(100));          // mark
  CHECK(first->qty == qty(0));             // no positions yet
  CHECK(first->fundingRateRaw == 0);       // no funding applied yet
  CHECK(first->nextFundingNs == 8 * SEC);  // 8s schedule, first boundary
  CHECK(first->engineTsNs == 1 * SEC);

  // Open a long/short pair: open interest is the long side, not the net.
  f.eng.submit(limit(1, Side::SELL, 100, 4, 2), 2 * SEC);
  f.eng.submit(limit(2, Side::BUY, 100, 4, 1), 3 * SEC);
  f.eng.submit(InboundCommand{SetMark{SYM, {}, px(101)}}, 4 * SEC);
  const MdMessage* withOi = f.lastOf(MdType::DerivativesUpdate);
  CHECK(withOi->price == px(101));
  CHECK(withOi->qty == qty(4));
  CHECK(f.eng.openInterest() == qty(4));

  // A funding settlement publishes the rate that was applied, as fixed point.
  f.eng.submit(InboundCommand{ApplyFunding{SYM, {}, 0.0001, px(101)}}, 9 * SEC);
  const MdMessage* funded = f.lastOf(MdType::DerivativesUpdate);
  CHECK(funded->fundingRateRaw == kFundingRateScale / 10'000);  // 1bp
  CHECK(funded->nextFundingNs == 16 * SEC);                     // next boundary of the schedule
  CHECK(funded->qty == qty(4));

  // The rate persists onto later mark updates: a consumer that joins between
  // settlements still learns what it is paying.
  f.eng.submit(InboundCommand{SetMark{SYM, {}, px(102)}}, 10 * SEC);
  CHECK(f.lastOf(MdType::DerivativesUpdate)->fundingRateRaw == kFundingRateScale / 10'000);

  // Without a configured funding interval there is no calendar to publish, and
  // the feed says 0 rather than inventing one.
  Feed spot(cfg());
  spot.eng.submit(InboundCommand{SetMark{SYM, {}, px(50)}}, 1 * SEC);
  CHECK(spot.lastOf(MdType::DerivativesUpdate)->nextFundingNs == 0);
}

// ------------------------------------------------------------- late joiner

// The snapshot is a startable state: status and derivatives come with the book.
void test_late_joiner_snapshot_carries_state()
{
  std::printf("test_late_joiner_snapshot_carries_state\n");
  Feed f(perpCfg());
  f.eng.submit(limit(1, Side::SELL, 100, 5), 1 * SEC);
  f.eng.submit(InboundCommand{SetMark{SYM, {}, px(100)}}, 2 * SEC);
  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 3 * SEC);

  const MdSnapshot snap = f.md.snapshotAtomic();
  CHECK(snap.hasStatus);
  CHECK(snap.status.status == TradingStatus::Halted);
  CHECK(snap.status.seq == 0);  // body record, like the orders
  CHECK(snap.status.engineTsNs == 3 * SEC);
  CHECK(snap.hasDerivatives);
  CHECK(snap.derivatives.price == px(100));
  CHECK(snap.orders.size() == 1);

  // And it survives the SBE snapshot encoding used by the distribution server:
  // begin, state, book, end -- with orderCount still counting orders only.
  SbeMdEncoder enc;
  std::vector<uint8_t> wire;
  enc.snapshot(SYM, snap, wire);

  std::vector<uint16_t> tmpls;
  MdSnapshotBegin begin{};
  MdMessage status{};
  MdMessage derivatives{};
  bool sawStatus = false, sawDerivatives = false;
  size_t orders = 0;
  size_t off = 0;
  while (off + 4 <= wire.size())
  {
    const uint32_t len = (static_cast<uint32_t>(wire[off]) << 24) |
                         (static_cast<uint32_t>(wire[off + 1]) << 16) |
                         (static_cast<uint32_t>(wire[off + 2]) << 8) |
                         static_cast<uint32_t>(wire[off + 3]);
    const uint8_t* p = wire.data() + off + 4;
    const uint16_t t = SbeMdCodec::templateId(p, len);
    tmpls.push_back(t);
    if (static_cast<SbeMdCodec::Tmpl>(t) == SbeMdCodec::Tmpl::SnapshotBegin)
    {
      CHECK(SbeMdCodec::decode(p, len, begin));
    }
    else if (static_cast<SbeMdCodec::Tmpl>(t) == SbeMdCodec::Tmpl::TradingStatus)
    {
      sawStatus = SbeMdCodec::decode(p, len, status);
    }
    else if (static_cast<SbeMdCodec::Tmpl>(t) == SbeMdCodec::Tmpl::DerivativesUpdate)
    {
      sawDerivatives = SbeMdCodec::decode(p, len, derivatives);
    }
    else if (static_cast<SbeMdCodec::Tmpl>(t) == SbeMdCodec::Tmpl::AddOrder)
    {
      ++orders;
    }
    off += 4 + len;
  }
  CHECK(sawStatus && status.status == TradingStatus::Halted);
  CHECK(sawDerivatives && derivatives.price == px(100));
  CHECK(begin.orderCount == 1 && orders == 1);
  // State frames sit between SnapshotBegin and the body, so the subscriber is
  // told the instrument is halted before it applies a single order.
  CHECK(tmpls.size() >= 5);
  CHECK(static_cast<SbeMdCodec::Tmpl>(tmpls[0]) == SbeMdCodec::Tmpl::SnapshotBegin);
  CHECK(static_cast<SbeMdCodec::Tmpl>(tmpls[1]) == SbeMdCodec::Tmpl::TradingStatus);
  CHECK(static_cast<SbeMdCodec::Tmpl>(tmpls[2]) == SbeMdCodec::Tmpl::DerivativesUpdate);
  CHECK(static_cast<SbeMdCodec::Tmpl>(tmpls.back()) == SbeMdCodec::Tmpl::SnapshotEnd);
}

// ------------------------------------------------------------------ encodings

void test_sbe_round_trip_new_fields()
{
  std::printf("test_sbe_round_trip_new_fields\n");
  std::vector<uint8_t> buf;

  MdMessage st{};
  st.type = MdType::TradingStatus;
  st.seq = 7;
  st.symbol = SYM;
  st.epoch = 4242;
  st.engineTsNs = 111;
  st.sendTsNs = 222;
  st.status = TradingStatus::LuldPause;
  st.reason = TradingStatusReason::LuldBreach;
  st.untilNs = 333;
  SbeMdCodec::encode(st, buf);
  MdMessage back{};
  CHECK(SbeMdCodec::decode(buf.data(), buf.size(), back));
  CHECK(back.type == MdType::TradingStatus && back.seq == 7 && back.epoch == 4242);
  CHECK(back.engineTsNs == 111 && back.sendTsNs == 222 && back.untilNs == 333);
  CHECK(back.status == TradingStatus::LuldPause);
  CHECK(back.reason == TradingStatusReason::LuldBreach);

  MdMessage dv{};
  dv.type = MdType::DerivativesUpdate;
  dv.seq = 8;
  dv.symbol = SYM;
  dv.epoch = 4242;
  dv.engineTsNs = 444;
  dv.sendTsNs = 555;
  dv.price = px(101.25);
  dv.qty = qty(12.5);
  dv.fundingRateRaw = -1234;  // a negative rate: shorts pay
  dv.nextFundingNs = 8 * SEC;
  SbeMdCodec::encode(dv, buf);
  CHECK(SbeMdCodec::decode(buf.data(), buf.size(), back));
  CHECK(back.type == MdType::DerivativesUpdate);
  CHECK(back.price == px(101.25) && back.qty == qty(12.5));
  CHECK(back.fundingRateRaw == -1234 && back.nextFundingNs == 8 * SEC);
  CHECK(back.engineTsNs == 444 && back.sendTsNs == 555);

  MdMessage tr{MdType::Trade, 9, SYM, 42, Side::SELL, px(100), qty(3), 41, 4242};
  tr.engineTsNs = 666;
  tr.sendTsNs = 777;
  SbeMdCodec::encode(tr, buf);
  CHECK(SbeMdCodec::decode(buf.data(), buf.size(), back));
  CHECK(back.engineTsNs == 666 && back.sendTsNs == 777 && back.makerId == 41);
}

// A reader built against schema version 2 knows nothing about engineTs/sendTs.
// It must still decode every field it does know out of a version-3 frame, by
// bounding itself with the header's blockLength exactly as SBE prescribes.
// This is the previous version's decoder, transcribed against its own offsets.
bool decodeAsV2(const uint8_t* p, size_t n, MdMessage& m)
{
  if (n < SbeMdCodec::kHeaderSize)
  {
    return false;
  }
  const sbe::Header h = sbe::readHeader(p);
  if (h.schemaId != SbeMdCodec::kSchemaId || n < SbeMdCodec::kHeaderSize + h.blockLength)
  {
    return false;
  }
  const uint8_t* b = p + SbeMdCodec::kHeaderSize;
  const uint16_t v2Order = 37;  // seq,sym,id,side,px,qty as version 2 knew it
  if (h.templateId == 2)        // Trade
  {
    if (h.blockLength < v2Order + 8)
    {
      return false;
    }
    m.type = MdType::Trade;
    m.makerId = sbe::getU64(b + v2Order);
    m.epoch = h.blockLength >= v2Order + 16 ? sbe::getU64(b + v2Order + 8) : 0;
  }
  else if (h.templateId >= 1 && h.templateId <= 5)  // AddOrder / Executed / Cancel / Replace
  {
    if (h.blockLength < v2Order)
    {
      return false;
    }
    m.type = static_cast<MdType>(h.templateId - 1);
    m.epoch = h.blockLength >= v2Order + 8 ? sbe::getU64(b + v2Order) : 0;
  }
  else
  {
    return false;  // version 2 has no template 14/15: it skips the frame
  }
  m.seq = sbe::getU64(b + 0);
  m.symbol = static_cast<SymbolId>(sbe::getU32(b + 8));
  m.id = sbe::getU64(b + 12);
  m.side = static_cast<Side>(b[20]);
  m.price = Price::fromRaw(sbe::getI64(b + 21));
  m.qty = Quantity::fromRaw(sbe::getI64(b + 29));
  return true;
}

void test_previous_schema_version_still_reads()
{
  std::printf("test_previous_schema_version_still_reads\n");
  Feed f;
  f.eng.submit(limit(1, Side::SELL, 100, 5), 1'000);
  f.eng.submit(limit(2, Side::BUY, 100, 2, 2), 2'000);
  f.eng.submit(InboundCommand{AdminCmd{SYM, AdminAction::Halt}}, 3'000);
  CHECK(f.countOf(MdType::TradingStatus) == 1);

  std::vector<uint8_t> buf;
  size_t decoded = 0;
  size_t skipped = 0;
  for (const MdMessage& m : f.out)
  {
    SbeMdCodec::encode(m, buf);
    MdMessage old{};
    if (!decodeAsV2(buf.data(), buf.size(), old))
    {
      ++skipped;  // a template version 2 never knew: skipped, not corrupting
      continue;
    }
    ++decoded;
    CHECK(old.seq == m.seq);
    CHECK(old.symbol == m.symbol);
    CHECK(old.price == m.price);
    CHECK(old.qty == m.qty);
    CHECK(old.epoch == m.epoch);  // the version-1 trailing field still lands
    CHECK(old.engineTsNs == 0);   // version 2 simply does not see the new ones
  }
  CHECK(decoded > 0);
  CHECK(skipped == 1);  // exactly the new TradingStatus message

  // And the reverse: this decoder accepts a frame that stops after the
  // version-2 fields (an older PUBLISHER), leaving the timestamps at zero.
  MdMessage m{MdType::AddOrder, 5, SYM, 9, Side::BUY, px(100), qty(1), 0, 77};
  SbeMdCodec::encode(m, buf);
  buf[0] = static_cast<uint8_t>(SbeMdCodec::kBlockOrderV1 & 0xFF);  // blockLength -> v1
  buf[1] = static_cast<uint8_t>(SbeMdCodec::kBlockOrderV1 >> 8);
  buf.resize(SbeMdCodec::kHeaderSize + SbeMdCodec::kBlockOrderV1);
  MdMessage back{};
  CHECK(SbeMdCodec::decode(buf.data(), buf.size(), back));
  CHECK(back.seq == 5 && back.epoch == 77 && back.qty == qty(1));
  CHECK(back.engineTsNs == 0 && back.sendTsNs == 0);
}

// The FIX encoding carries the same information in standard fields: 273
// MDEntryTime and 60 TransactTime for the engine time, 52 SendingTime for the
// send time, 35=f SecurityStatus for the halt, and standard MDEntryTypes for
// the mark and open interest.
void test_fix_carries_time_status_and_derivatives()
{
  std::printf("test_fix_carries_time_status_and_derivatives\n");
  FixMdEncoder enc{SymbolScales{}};
  std::vector<uint8_t> out;
  std::vector<MdRequest> reqs;
  std::vector<uint8_t> reply;
  size_t consumed = 0;

  auto feedIn = [&](const std::string& msg)
  {
    reqs.clear();
    reply.clear();
    consumed = 0;
    const std::string framed = FixCodec::frame(msg);
    return enc.parse(reinterpret_cast<const uint8_t*>(framed.data()), framed.size(), consumed, reqs,
                     reply);
  };

  std::string logon;
  FixMdCodec::add(logon, 35, "A");
  FixMdCodec::add(logon, 34, "1");
  FixMdCodec::add(logon, 49, "CLIENT");
  FixMdCodec::add(logon, 56, "VENUE");
  FixMdCodec::add(logon, 52, FixMdCodec::nowStamp());
  FixMdCodec::add(logon, 108, "30");
  CHECK(feedIn(logon) == MdEncoder::Parse::Ok);

  std::string req;
  FixMdCodec::add(req, 35, "V");
  FixMdCodec::add(req, 34, "2");
  FixMdCodec::add(req, 49, "CLIENT");
  FixMdCodec::add(req, 56, "VENUE");
  FixMdCodec::add(req, 52, FixMdCodec::nowStamp());
  FixMdCodec::add(req, 262, "REQ1");
  FixMdCodec::add(req, 263, "1");
  FixMdCodec::add(req, 55, std::to_string(SYM));
  CHECK(feedIn(req) == MdEncoder::Parse::Ok);
  CHECK(!reqs.empty() && reqs[0].kind == MdRequestKind::Subscribe);

  const int64_t engineTs = 1'700'000'000LL * SEC;

  MdMessage add{MdType::AddOrder, 1, SYM, 42, Side::BUY, px(100), qty(5), 0, 9};
  add.engineTsNs = engineTs;
  add.sendTsNs = engineTs + 1'000;
  out.clear();
  enc.increment(add, out);
  const std::string inc(out.begin(), out.end());
  CHECK(inc.find("\x01"
                 "273=") != std::string::npos);  // MDEntryTime
  CHECK(inc.find("\x01"
                 "60=") != std::string::npos);  // TransactTime
  CHECK(inc.find("\x01"
                 "35=X") != std::string::npos);

  MdMessage st{};
  st.type = MdType::TradingStatus;
  st.seq = 2;
  st.symbol = SYM;
  st.engineTsNs = engineTs;
  st.sendTsNs = engineTs;
  st.status = TradingStatus::Halted;
  st.reason = TradingStatusReason::Administrative;
  out.clear();
  enc.increment(st, out);
  const std::string status(out.begin(), out.end());
  CHECK(status.find("\x01"
                    "35=f") != std::string::npos);  // SecurityStatus
  CHECK(status.find("\x01"
                    "326=2") != std::string::npos);  // Trading Halt
  CHECK(status.find("\x01"
                    "60=") != std::string::npos);

  MdMessage pause = st;
  pause.status = TradingStatus::LuldPause;
  pause.reason = TradingStatusReason::LuldBreach;
  pause.untilNs = engineTs + 5 * SEC;
  out.clear();
  enc.increment(pause, out);
  const std::string paused(out.begin(), out.end());
  CHECK(paused.find("\x01"
                    "326=2") != std::string::npos);
  CHECK(paused.find("LULD") != std::string::npos);
  CHECK(paused.find("\x01"
                    "5003=") != std::string::npos);  // the pause deadline

  MdMessage dv{};
  dv.type = MdType::DerivativesUpdate;
  dv.seq = 3;
  dv.symbol = SYM;
  dv.engineTsNs = engineTs;
  dv.sendTsNs = engineTs;
  dv.price = px(101.5);
  dv.qty = qty(4);
  dv.fundingRateRaw = kFundingRateScale / 10'000;
  dv.nextFundingNs = engineTs + 8 * SEC;
  out.clear();
  enc.increment(dv, out);
  const std::string deriv(out.begin(), out.end());
  CHECK(deriv.find("\x01"
                   "269=6") != std::string::npos);  // SettlementPrice = mark
  CHECK(deriv.find("\x01"
                   "269=C") != std::string::npos);  // OpenInterest
  CHECK(deriv.find("\x01"
                   "270=101.5") != std::string::npos);
  CHECK(deriv.find("\x01"
                   "5001=0.0001") != std::string::npos);  // funding rate, exact decimal
  CHECK(deriv.find("\x01"
                   "5002=") != std::string::npos);  // next funding time

  // A snapshot leads with the status, so a FIX consumer joining a halted
  // instrument is told so before it receives the book.
  MdSnapshot snap;
  snap.epoch = 9;
  snap.lastSeq = 3;
  snap.hasStatus = true;
  snap.status = st;
  snap.hasDerivatives = true;
  snap.derivatives = dv;
  snap.orders.push_back(add);
  snap.orders.back().seq = 0;
  out.clear();
  enc.snapshot(SYM, snap, out);
  const std::string full(out.begin(), out.end());
  CHECK(full.find("\x01"
                  "35=f") < full.find("\x01"
                                      "35=W"));
  CHECK(full.find("\x01"
                  "35=W") != std::string::npos);
  CHECK(full.find("\x01"
                  "273=") != std::string::npos);  // per-entry engine time in the refresh
}

}  // namespace

TEST(MdCompleteness, EngineSuite)
{
  test_timestamps_on_every_message();
  test_engine_ts_replays_send_ts_does_not();
  test_snapshot_and_resend_timestamps();
  test_halt_and_resume_visible();
  test_luld_pause_visible();
  test_auction_phases_visible();
  test_mark_funding_and_open_interest_visible();
  test_late_joiner_snapshot_carries_state();
  test_sbe_round_trip_new_fields();
  test_previous_schema_version_still_reads();
  test_fix_carries_time_status_and_derivatives();
  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  EXPECT_EQ(g_failures, 0);
}

namespace
{
// The book as an ordinary FIX client keeps it: entries by MDEntryID, New adds
// one, Change resizes one it has, Delete removes one it has. A message that
// does not fit is counted, not repaired.
struct FixBook
{
  struct Entry
  {
    std::string side;
    std::string price;
    std::string size;
  };
  std::map<std::string, Entry> entries;
  int misfits{0};

  void read(const std::vector<uint8_t>& bytes)
  {
    size_t at = 0;
    size_t len = 0;
    while (at < bytes.size() &&
           FixMdCodec::messageLength(bytes.data() + at, bytes.size() - at, len) == 1)
    {
      apply(FixMdCodec::parseOrdered(
          std::string_view(reinterpret_cast<const char*>(bytes.data()) + at, len)));
      at += len;
    }
    EXPECT_EQ(at, bytes.size());
  }

  void apply(const std::vector<std::pair<int, std::string>>& f)
  {
    const std::string type = FixMdCodec::first(f, 35);
    if (type == "W")
    {
      entries.clear();
      // An entry runs from its 269 to its 278.
      Entry e;
      for (const auto& [tag, value] : f)
      {
        e.side = tag == 269 ? value : e.side;
        e.price = tag == 270 ? value : e.price;
        e.size = tag == 271 ? value : e.size;
        if (tag == 278)
        {
          entries[value] = e;
        }
      }
      return;
    }
    const std::string side = FixMdCodec::first(f, 269);
    if (type != "X" || (side != "0" && side != "1"))
    {
      return;  // a trade, a status or the derivatives layer
    }
    const std::string action = FixMdCodec::first(f, 279);
    const std::string id = FixMdCodec::first(f, 278);
    const bool known = entries.count(id) != 0;
    if (known == (action == "0"))
    {
      ++misfits;
      return;
    }
    if (action == "2")
    {
      entries.erase(id);
      return;
    }
    entries[id] = Entry{side, FixMdCodec::first(f, 270), FixMdCodec::first(f, 271)};
  }

  // Displayed size by side and price.
  std::map<std::pair<bool, int64_t>, int64_t> levels() const
  {
    std::map<std::pair<bool, int64_t>, int64_t> out;
    for (const auto& [id, e] : entries)
    {
      const int64_t size = Quantity::fromDouble(std::stod(e.size)).raw();
      if (size != 0)
      {
        out[{e.side == "0", Price::fromDouble(std::stod(e.price)).raw()}] += size;
      }
    }
    return out;
  }
};

// A FIX subscriber without a socket: the encoder of its session and the book
// it keeps from what the encoder writes.
struct FixSubscriber
{
  FixMdEncoder enc{SymbolScales{}};
  FixBook book;

  explicit FixSubscriber(const MarketDataPublisher<>& md)
  {
    std::string logon;
    FixMdCodec::add(logon, 35, "A");
    FixMdCodec::add(logon, 34, "1");
    FixMdCodec::add(logon, 108, "30");
    say(logon);
    std::string request;
    FixMdCodec::add(request, 35, "V");
    FixMdCodec::add(request, 34, "2");
    FixMdCodec::add(request, 262, "R");
    FixMdCodec::add(request, 263, "1");
    FixMdCodec::add(request, 55, std::to_string(SYM));
    say(request);
    std::vector<uint8_t> out;
    enc.snapshot(SYM, md.snapshotAtomic(), out);
    book.read(out);
  }

  void say(const std::string& body)
  {
    const std::string framed = FixCodec::frame(body);
    size_t consumed = 0;
    std::vector<MdRequest> requests;
    std::vector<uint8_t> reply;
    EXPECT_EQ(enc.parse(reinterpret_cast<const uint8_t*>(framed.data()), framed.size(), consumed,
                        requests, reply),
              MdEncoder::Parse::Ok);
  }

  void hear(const MdMessage& m)
  {
    std::vector<uint8_t> out;
    enc.increment(m, out);
    book.read(out);
  }
};

// An instrument whose makers have the last look, and its FIX subscribers.
struct LastLookFeed
{
  std::vector<std::unique_ptr<FixSubscriber>> clients;
  std::vector<std::pair<uint64_t, uint64_t>> held;  // hold id, maker's account
  std::unique_ptr<MarketDataPublisher<>> md;
  std::unique_ptr<MatchingEngine<MatchingBook>> eng;
  int64_t ts{SEC};

  LastLookFeed()
  {
    SymbolConfig c = cfg();
    c.lastLookWindowNs = DurationNs{1'000 * SEC};
    md = std::make_unique<MarketDataPublisher<>>(
        [this](const MdMessage& m)
        {
          for (const auto& s : clients)
          {
            s->hear(m);
          }
        },
        px(0.01), SYM);
    eng = std::make_unique<MatchingEngine<MatchingBook>>(
        c,
        [this](const OutboundEvent& e)
        {
          if (const auto* h = std::get_if<FillHeld>(&e))
          {
            held.emplace_back(h->heldId, h->makerAccount);
          }
          md->onEvent(e, eng->engineTimeNs());
        });
    join();
  }

  FixSubscriber& join()
  {
    clients.push_back(std::make_unique<FixSubscriber>(*md));
    return *clients.back();
  }

  void send(const InboundCommand& c) { eng->submit(c, ts += 1'000); }

  void quote(OrderId id, Side s, double p, double q, uint64_t acct = 1)
  {
    NewOrder o = limit(id, s, p, q, acct);
    o.lastLook = true;
    send(o);
  }

  // Trades what it can at once and leaves nothing in the book.
  void take(OrderId id, Side s, double p, double q, uint64_t acct = 2)
  {
    NewOrder o = limit(id, s, p, q, acct);
    o.tif = TimeInForce::IOC;
    send(o);
  }

  void decide(size_t i, bool accept)
  {
    LastLookDecision d;
    d.heldId = held.at(i).first;
    d.symbol = SYM;
    d.accept = accept;
    d.accountId = held.at(i).second;
    held.erase(held.begin() + static_cast<long>(i));
    send(d);
  }

  // Displayed size by side and price, as the engine has it.
  std::map<std::pair<bool, int64_t>, int64_t> levels() const
  {
    std::map<std::pair<bool, int64_t>, int64_t> out;
    eng->book().forEachOrder(
        [&](const RestingOrder& r)
        {
          if (r.leaves.raw() != 0)
          {
            out[{r.side == Side::BUY, r.price.raw()}] += r.leaves.raw();
          }
        });
    return out;
  }
};

void expectBooksAgree(const LastLookFeed& feed)
{
  for (size_t i = 0; i < feed.clients.size(); ++i)
  {
    SCOPED_TRACE("client " + std::to_string(i));
    EXPECT_EQ(feed.clients[i]->book.levels(), feed.levels());
    EXPECT_EQ(feed.clients[i]->book.misfits, 0);
  }
}
}  // namespace

// While the maker decides, a quote taken whole shows no size and a FIX client
// is told to delete it. Refused, the fill comes back to the book, so the quote
// has to come back to the client's book as a new entry: a change of an entry
// it has deleted is dropped by any client that keeps to the protocol.
TEST(MdFixBook, AQuoteComesBackAfterARefusedFill)
{
  LastLookFeed feed;
  feed.quote(10, Side::BUY, 100, 5);
  expectBooksAgree(feed);
  feed.take(20, Side::SELL, 100, 5);
  ASSERT_EQ(feed.held.size(), 1u);
  expectBooksAgree(feed);
  feed.decide(0, false);
  ASSERT_EQ(feed.levels().size(), 1u);
  expectBooksAgree(feed);

  // It is an ordinary entry again.
  feed.take(21, Side::SELL, 100, 2);
  feed.decide(0, true);
  expectBooksAgree(feed);
  feed.send(CancelOrder{10, SYM, {}, 1});
  EXPECT_TRUE(feed.levels().empty());
  expectBooksAgree(feed);
}

// A client that joins while the maker decides ends up with the same book as
// one that was there all along.
TEST(MdFixBook, AClientThatJoinsDuringAHoldGetsTheQuoteBackToo)
{
  LastLookFeed feed;
  feed.quote(10, Side::BUY, 100, 5);
  feed.take(20, Side::SELL, 100, 5);
  ASSERT_EQ(feed.held.size(), 1u);
  feed.join();
  expectBooksAgree(feed);
  feed.decide(0, false);
  ASSERT_EQ(feed.levels().size(), 1u);
  expectBooksAgree(feed);
}

// Two fills held at once and refused one by one: the quote comes back with the
// first and grows with the second.
TEST(MdFixBook, AQuoteComesBackInParts)
{
  LastLookFeed feed;
  feed.quote(10, Side::SELL, 100, 5);
  feed.take(20, Side::BUY, 100, 3);
  feed.take(21, Side::BUY, 100, 2, 3);
  ASSERT_EQ(feed.held.size(), 2u);
  expectBooksAgree(feed);
  feed.decide(0, false);
  expectBooksAgree(feed);
  feed.decide(0, false);
  ASSERT_EQ(feed.levels().size(), 1u);
  EXPECT_EQ(feed.levels().begin()->second, qty(5).raw());
  expectBooksAgree(feed);
}

// A quote deleted when its whole size was held is not deleted a second time
// when the maker takes the fill, or when the quote is canceled meanwhile.
TEST(MdFixBook, AQuoteIsDeletedOnce)
{
  for (const bool canceled : {false, true})
  {
    SCOPED_TRACE(canceled ? "canceled during the hold" : "the fill is accepted");
    LastLookFeed feed;
    feed.quote(10, Side::BUY, 100, 5);
    feed.take(20, Side::SELL, 100, 5);
    ASSERT_EQ(feed.held.size(), 1u);
    if (canceled)
    {
      feed.send(CancelOrder{10, SYM, {}, 1});
    }
    feed.decide(0, true);
    EXPECT_TRUE(feed.levels().empty());
    expectBooksAgree(feed);
  }
}

// An amend can send a resting order across the book into a hold. While it is
// held whole it shows nothing, and refused it comes back as a new entry.
TEST(MdFixBook, AnAmendedOrderComesBackAfterARefusedFill)
{
  for (const double size : {2.0, 5.0})
  {
    for (const bool accept : {false, true})
    {
      SCOPED_TRACE(std::to_string(size) + (accept ? " accepted" : " refused"));
      LastLookFeed feed;
      feed.quote(10, Side::BUY, 100, 2);
      feed.send(limit(20, Side::SELL, 101, 4, 2));
      ModifyOrder m;
      m.id = 20;
      m.symbol = SYM;
      m.newPrice = px(100);
      m.newQty = qty(size);
      m.accountId = 2;
      feed.send(m);
      ASSERT_EQ(feed.held.size(), 1u);
      expectBooksAgree(feed);
      feed.decide(0, accept);
      expectBooksAgree(feed);
    }
  }
}

namespace
{
// Any mix of quotes, takers, answers and cancels, with a client joining now
// and then: after every command every client's book is the engine's.
void randomCommands(bool amendsAndIcebergs)
{
  std::mt19937_64 rng(20270101);
  const auto pick = [&](uint64_t n)
  { return rng() % n; };
  for (int run = 0; run < 20; ++run)
  {
    LastLookFeed feed;
    OrderId id = 1;
    for (int step = 0; step < 300; ++step)
    {
      const uint64_t what = pick(amendsAndIcebergs ? 12 : 10);
      const uint64_t acct = 1 + pick(2);
      const double price = 100 + static_cast<double>(pick(3));
      const double size = 1 + static_cast<double>(pick(4));
      if (what < 6)
      {
        // Account 1 quotes with the last look, account 2 trades against it.
        NewOrder o = limit(id++, pick(2) != 0 ? Side::BUY : Side::SELL, price, size,
                           what < 3 ? 1 : 2);
        o.lastLook = what < 3;
        if (what >= 3 && pick(2) != 0)
        {
          o.tif = TimeInForce::IOC;
        }
        else if (amendsAndIcebergs && pick(3) == 0)
        {
          o.visibleQuantity = qty(1);
        }
        feed.send(o);
      }
      else if (what < 9 && !feed.held.empty())
      {
        feed.decide(pick(feed.held.size()), pick(2) != 0);
      }
      else if (what < 10)
      {
        feed.send(CancelOrder{1 + pick(id), SYM, {}, acct});
      }
      else
      {
        ModifyOrder m;
        m.id = 1 + pick(id);
        m.symbol = SYM;
        m.newPrice = px(price);
        m.newQty = qty(size);
        m.accountId = acct;
        feed.send(m);
      }
      if (step % 100 == 50)
      {
        feed.join();
      }
      expectBooksAgree(feed);
      if (testing::Test::HasFailure())
      {
        FAIL() << "run " << run << ", step " << step;
      }
    }
  }
}
}  // namespace

TEST(MdFixBook, EveryClientsBookIsTheEnginesAfterEveryCommand)
{
  randomCommands(false);
}

TEST(MdFixBook, EveryClientsBookIsTheEnginesWithAmendsAndIcebergs)
{
  randomCommands(true);
}

namespace
{
// The venue's own reports about one resting order, as the publisher gets them.
OrderAccepted accepted(OrderId id, Side side, double price, double shown)
{
  OrderAccepted e;
  e.id = id;
  e.symbol = SYM;
  e.side = side;
  e.price = px(price);
  e.leavesQty = qty(shown);
  return e;
}

FillHeld heldWhole(OrderId maker, double price, double size)
{
  FillHeld e;
  e.heldId = 1;
  e.symbol = SYM;
  e.makerId = maker;
  e.takerId = 900;
  e.price = px(price);
  e.qty = qty(size);
  return e;
}

OrderModified amended(OrderId id, double price, double leaves, double shown)
{
  OrderModified e;
  e.id = id;
  e.symbol = SYM;
  e.price = px(price);
  e.leavesQty = qty(leaves);
  e.displayLeaves = qty(shown);
  return e;
}

OrderCanceled ended(OrderId id, CancelReason reason)
{
  OrderCanceled e;
  e.id = id;
  e.symbol = SYM;
  e.reason = reason;
  return e;
}

void expectOnly(const std::vector<MdMessage>& out, MdType type, OrderId id, Side side, double price,
                double size)
{
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(static_cast<int>(out[0].type), static_cast<int>(type));
  EXPECT_EQ(out[0].id, id);
  EXPECT_TRUE(out[0].side == side);
  EXPECT_EQ(out[0].price.raw(), px(price).raw());
  EXPECT_EQ(out[0].qty.raw(), qty(size).raw());
}

using Depth = std::map<std::pair<bool, int64_t>, int64_t>;  // bid or not, price -> size

// The entries of the public book by price. The depth at the prices used here
// has to say the same, and no entry may be there with nothing to show.
Depth entries(const MarketDataPublisher<>& md)
{
  Depth sums;
  const MdSnapshot snap = md.snapshotAtomic();
  for (const MdMessage& m : snap.orders)
  {
    EXPECT_NE(m.qty.raw(), 0) << "entry " << m.id;
    sums[{m.side == Side::BUY, m.price.raw()}] += m.qty.raw();
  }
  Depth depth;
  for (const double p : {98.0, 99.0, 100.0, 101.0, 102.0})
  {
    for (const bool bid : {true, false})
    {
      const Quantity there = bid ? md.book().bidAtPrice(px(p)) : md.book().askAtPrice(px(p));
      if (!there.isZero())
      {
        depth[{bid, px(p).raw()}] = there.raw();
      }
    }
  }
  EXPECT_EQ(depth, sums);
  return sums;
}
}  // namespace

// The entry goes with the size, and the end of the order has nothing to add.
TEST(MdZeroSize, AnOrderThatEndsWhileHeldWholeIsDeletedOnce)
{
  for (const CancelReason reason : {CancelReason::UserRequested, CancelReason::Expired})
  {
    SCOPED_TRACE(reason == CancelReason::Expired ? "expired" : "canceled");
    Feed f;
    f.md.onEvent(accepted(10, Side::BUY, 100, 5), 1);
    f.out.clear();
    f.md.onEvent(heldWhole(10, 100, 5), 2);
    f.md.onEvent(ended(10, reason), 3);
    expectOnly(f.out, MdType::Executed, 10, Side::BUY, 100, 0);
    EXPECT_TRUE(entries(f.md).empty());
  }
}

TEST(MdZeroSize, AnAmendOfAnOrderHeldWholeIsSeenWhenItShowsAgain)
{
  Feed f;
  f.md.onEvent(accepted(10, Side::BUY, 100, 5), 1);
  f.md.onEvent(heldWhole(10, 100, 5), 2);
  f.out.clear();
  f.md.onEvent(amended(10, 99, 5, 0), 3);
  EXPECT_TRUE(f.out.empty());
  EXPECT_TRUE(entries(f.md).empty());

  f.md.onEvent(amended(10, 99, 5, 5), 4);
  expectOnly(f.out, MdType::AddOrder, 10, Side::BUY, 99, 5);
  EXPECT_EQ(entries(f.md), (Depth{{{true, px(99).raw()}, qty(5).raw()}}));
}

// The entry is deleted where it stood. A subscriber has nothing at the new
// price.
TEST(MdZeroSize, AnAmendThatLeavesNothingShownDeletesTheEntryAtItsOldPrice)
{
  {
    SCOPED_TRACE("the publisher alone");
    Feed f;
    f.md.onEvent(accepted(20, Side::SELL, 101, 4), 1);
    f.out.clear();
    f.md.onEvent(amended(20, 100, 4, 0), 2);
    expectOnly(f.out, MdType::Executed, 20, Side::SELL, 101, 0);
    EXPECT_TRUE(entries(f.md).empty());
  }

  // Order 20 is amended to the price of a quote with the last look, and the
  // quote holds all of it.
  SCOPED_TRACE("with an engine");
  SymbolConfig c = cfg();
  c.lastLookWindowNs = DurationNs{1'000 * SEC};
  Feed f(c);
  NewOrder maker = limit(10, Side::BUY, 100, 4);
  maker.lastLook = true;
  f.eng.submit(maker, 1'000);
  f.eng.submit(limit(20, Side::SELL, 101, 4, 2), 2'000);
  f.out.clear();
  ModifyOrder m;
  m.id = 20;
  m.symbol = SYM;
  m.newPrice = px(100);
  m.newQty = qty(4);
  m.accountId = 2;
  f.eng.submit(m, 3'000);
  std::vector<MdMessage> about;
  for (const MdMessage& seen : f.out)
  {
    if (seen.id == 20)
    {
      about.push_back(seen);
    }
  }
  expectOnly(about, MdType::Executed, 20, Side::SELL, 101, 0);
  EXPECT_TRUE(entries(f.md).empty());
}

TEST(MdZeroSize, TheEntriesAreTheDepthAndNoneIsEmpty)
{
  LastLookFeed feed;
  const auto expectTheEnginesBook = [&](const char* after)
  {
    SCOPED_TRACE(after);
    EXPECT_EQ(entries(*feed.md), feed.levels());
  };
  feed.quote(10, Side::BUY, 100, 5);
  feed.quote(11, Side::BUY, 100, 3);
  expectTheEnginesBook("two quotes");
  feed.take(20, Side::SELL, 100, 5);
  expectTheEnginesBook("the first is held whole");
  feed.take(21, Side::SELL, 100, 1);
  expectTheEnginesBook("the second is held in part");
  feed.send(limit(30, Side::SELL, 101, 4, 2));
  expectTheEnginesBook("an offer above them");
  ModifyOrder m;
  m.id = 30;
  m.symbol = SYM;
  m.newPrice = px(100);
  m.newQty = qty(2);
  m.accountId = 2;
  feed.send(m);
  ASSERT_EQ(feed.held.size(), 3u);
  EXPECT_TRUE(feed.levels().empty());
  expectTheEnginesBook("the offer is amended into the rest: everything is held");

  feed.decide(0, false);
  expectTheEnginesBook("the first fill is refused");
  feed.decide(0, false);
  expectTheEnginesBook("the second fill is refused");
  feed.decide(0, true);
  expectTheEnginesBook("the third fill is accepted");
  EXPECT_FALSE(feed.levels().empty());

  feed.take(22, Side::SELL, 100, 6);
  EXPECT_TRUE(feed.levels().empty());
  expectTheEnginesBook("both are held whole");
  feed.send(CancelOrder{10, SYM, {}, 1});
  expectTheEnginesBook("one of them is canceled");
  while (!feed.held.empty())
  {
    feed.decide(0, false);
    expectTheEnginesBook("the rest is refused");
  }
}
