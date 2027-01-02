/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Replaying a window of journal history.
 *
 * The thing under test is not "does it produce events" -- it is whether the
 * events it produces are the venue's own. A replay that diverges and then
 * converges would still print a plausible-looking fill, and a plausible fill
 * is exactly what a disputed one looks like. So every check here compares the
 * replay against a live engine fed the same commands: same digest over the
 * whole stream, same events inside the window.
 *
 * A venue that holds money refuses, charges and pays because of its wiring: the
 * ledger, the fees, the market maker protection. None of that is in the journal,
 * so the replay is given it, and refuses a history it cannot be right about.
 */
#include "lrvx-venue/journal.h"
#include "lrvx-venue/journal_window.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "support/tmp_path.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::tmpPath;

namespace
{

constexpr SymbolId SYM = 1;
constexpr uint64_t kSubject = 7;  // the account under investigation
constexpr uint64_t kOther = 8;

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

NewOrder limit(OrderId id, Side s, double p, double q, uint64_t acct)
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

constexpr int64_t kWindowFrom = 1500;
constexpr int64_t kWindowTo = 2500;

// The episode both the live run and the replay are fed. Timestamps are chosen
// so the disputed trade sits strictly inside the window and there is traffic
// on either side of it.
struct Script
{
  std::vector<std::pair<int64_t, InboundCommand>> cmds;
};

Script script()
{
  Script s;
  int64_t ts = 1000;
  // Before the window: another pair trades, and the subject rests an order.
  s.cmds.emplace_back(ts += 10, InboundCommand{limit(1, Side::SELL, 100, 1, kOther)});
  s.cmds.emplace_back(ts += 10, InboundCommand{limit(2, Side::BUY, 100, 1, kOther)});
  s.cmds.emplace_back(ts += 10, InboundCommand{limit(3, Side::SELL, 101, 2, kSubject)});
  // Inside the window: the disputed fill, plus traffic that is not the
  // subject's.
  s.cmds.emplace_back(ts = 2000, InboundCommand{limit(4, Side::BUY, 101, 2, kOther)});
  s.cmds.emplace_back(ts = 2100, InboundCommand{limit(5, Side::SELL, 99, 1, kOther)});
  s.cmds.emplace_back(ts = 2200, InboundCommand{limit(6, Side::BUY, 99, 1, kOther)});
  // Exactly on the upper edge. The window is inclusive at both ends, and an
  // edge with nothing on it cannot tell an inclusive bound from an exclusive
  // one -- which is how the first version of this test missed it.
  s.cmds.emplace_back(ts = kWindowTo, InboundCommand{limit(8, Side::SELL, 103, 1, kSubject)});
  // After the window.
  s.cmds.emplace_back(ts = 3000, InboundCommand{limit(7, Side::SELL, 102, 1, kSubject)});
  return s;
}

// A live run: the same commands into an engine, digesting every event the way
// the replay does.
struct Live
{
  uint64_t digest{0};
  uint64_t events{0};
  std::vector<std::pair<int64_t, OutboundEvent>> inWindow;
};

Live runLive(const Script& s)
{
  Live live;
  int64_t cur = 0;
  MatchingEngine<MatchingBook> eng(cfg(),
                                   [&](const OutboundEvent& e)
                                   {
                                     ++live.events;
                                     live.digest = hashEvent(live.digest, e);
                                     if (cur >= kWindowFrom && cur <= kWindowTo)
                                     {
                                       live.inWindow.emplace_back(cur, e);
                                     }
                                   });
  for (const auto& [ts, cmd] : s.cmds)
  {
    cur = ts;
    eng.submit(cmd, ts);
  }
  return live;
}

std::string writeSegment(const Script& s)
{
  const std::string path = tmpPath("window-seg");
  Journal j(path, Journal::Sync::Off);
  for (const auto& [ts, cmd] : s.cmds)
  {
    j.append(cmd, ts);
  }
  return path;
}

}  // namespace

// The digest is the claim. Equal digests mean the replay took the same path
// the venue took; without that the windowed extract is just a story.
TEST(JournalWindow, ReplayReproducesTheLiveRunsWholeStream)
{
  const Script s = script();
  const Live live = runLive(s);
  const std::string seg = writeSegment(s);

  const WindowResult r =
      replayWindow(cfg(), /*snapshot=*/"", {seg}, WindowQuery{kWindowFrom, kWindowTo, /*account=*/0});

  EXPECT_EQ(r.recordsReplayed, s.cmds.size());
  EXPECT_EQ(r.eventsTotal, live.events);
  EXPECT_EQ(r.streamDigest, live.digest)
      << "the replay diverged from the run that wrote the journal";
  std::remove(seg.c_str());
}

TEST(JournalWindow, TheWindowHoldsExactlyTheEventsTheLiveRunProducedInIt)
{
  const Script s = script();
  const Live live = runLive(s);
  const std::string seg = writeSegment(s);

  const WindowResult r =
      replayWindow(cfg(), "", {seg}, WindowQuery{kWindowFrom, kWindowTo, /*account=*/0});

  ASSERT_EQ(r.events.size(), live.inWindow.size());
  for (size_t i = 0; i < r.events.size(); ++i)
  {
    EXPECT_EQ(r.events[i].ts, live.inWindow[i].first);
    uint64_t a = 0;
    uint64_t b = 0;
    EXPECT_EQ(hashEvent(a, r.events[i].event), hashEvent(b, live.inWindow[i].second))
        << "event " << i << " differs from the one the live run emitted";
  }
  std::remove(seg.c_str());
}

// The filter answers "what happened to account N", so it must not hand back
// another account's business, and must not attribute a public print to
// whichever side is being asked about.
TEST(JournalWindow, TheAccountFilterReturnsOnlyThatAccountsReports)
{
  const Script s = script();
  const std::string seg = writeSegment(s);

  const WindowResult all = replayWindow(cfg(), "", {seg}, WindowQuery{kWindowFrom, kWindowTo, 0});
  const WindowResult mine =
      replayWindow(cfg(), "", {seg}, WindowQuery{kWindowFrom, kWindowTo, kSubject});

  EXPECT_EQ(mine.eventsInWindow, all.eventsInWindow) << "the filter narrows the answer, not the scan";
  EXPECT_LT(mine.events.size(), all.events.size());
  EXPECT_FALSE(mine.events.empty()) << "the subject did trade inside the window";
  for (const auto& we : mine.events)
  {
    EXPECT_EQ(accountOf(we.event), kSubject);
    EXPECT_GE(we.ts, kWindowFrom);
    EXPECT_LE(we.ts, kWindowTo);
  }

  // An event on the upper edge belongs to the window: the bound is inclusive
  // at both ends, and an operator asked for "up to t2" means up to and
  // including it.
  bool sawEdge = false;
  for (const auto& we : all.events)
  {
    sawEdge = sawEdge || we.ts == kWindowTo;
  }
  EXPECT_TRUE(sawEdge) << "nothing came back from the last instant of the window";

  // An account that never traded gets nothing back, even though the window is
  // full of other people's business. A public print names two sides and
  // belongs to neither: attributing it to whoever is asking would read as fact
  // in a dispute.
  const WindowResult stranger =
      replayWindow(cfg(), "", {seg}, WindowQuery{kWindowFrom, kWindowTo, /*account=*/4242});
  EXPECT_GT(stranger.eventsInWindow, 0u) << "the window is not empty";
  EXPECT_TRUE(stranger.events.empty()) << "but none of it is this account's";
  std::remove(seg.c_str());
}

// An event that names no single account must report none. A public trade
// print names two sides and belongs to neither; a funding or status event
// belongs to the venue. Returning any account for those would put another
// party's business into someone's dispute extract, and no filter downstream
// can undo that -- which is why this is asserted on the function rather than
// through the pipeline, where a wrong answer only shows up for one particular
// account.
TEST(JournalWindow, AnEventWithNoOwnerReportsNoAccount)
{
  Trade t;
  t.tradeId = 1;
  t.symbol = SYM;
  t.price = px(100);
  t.quantity = qty(1);
  t.makerId = 3;
  t.takerId = 4;
  t.makerAccount = kSubject;
  t.takerAccount = kOther;
  EXPECT_EQ(accountOf(OutboundEvent{t}), 0u)
      << "a print with two sides was attributed to one of them";

  OrderAccepted a;
  a.id = 1;
  a.account = kSubject;
  EXPECT_EQ(accountOf(OutboundEvent{a}), kSubject) << "an order report does have an owner";
}

// A file this build cannot read is refused by name, not read partially. An
// operator settling a dispute must never be handed a short history that looks
// complete.
TEST(JournalWindow, AForeignFormatVersionThrowsRatherThanReturningAPrefix)
{
  const Script s = script();
  const std::string seg = writeSegment(s);

  // The stamp byte follows the 8-byte timestamp of the first record. Bit 7
  // marks "versioned"; the low bits carry the version. Set a version no build
  // has.
  {
    std::FILE* f = std::fopen(seg.c_str(), "r+b");
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(std::fseek(f, 8, SEEK_SET), 0);
    const unsigned char foreign = 0x80 | 0x3f;
    ASSERT_EQ(std::fwrite(&foreign, 1, 1, f), 1u);
    std::fclose(f);
  }

  bool threw = false;
  std::string what;
  try
  {
    (void)replayWindow(cfg(), "", {seg}, WindowQuery{kWindowFrom, kWindowTo, 0});
  }
  catch (const JournalFormatError& e)
  {
    threw = true;
    what = e.what();
  }
  EXPECT_TRUE(threw) << "a foreign version must not come back as a shorter history";
  EXPECT_NE(what.find("version"), std::string::npos) << "and it must name what it found: " << what;
  std::remove(seg.c_str());
}

// A window replayed over a pro-rata instrument.
//
// The extract is evidence, and what makes it evidence is that the replay
// resolves fills under the rule the venue actually ran. The allocation rule
// travels on the config, so replayWindow has to read it: a pro-rata segment
// replayed under price-time hands a disputing counterparty an allocation the
// venue never made -- the same three makers, different sizes, and nothing in
// the answer says which rule produced it.
//
// One level of 2 + 3 + 5 met by a buyer for 5. Pro-rata gives every maker
// half of what it showed (1.0 / 1.5 / 2.5); price-time gives the first two
// everything and the third nothing.
TEST(JournalWindow, AProRataSegmentIsReplayedUnderProRata)
{
  SymbolConfig c = cfg();
  c.matchPolicy = MatchPolicy::ProRata;

  Script s;
  s.cmds.emplace_back(2000, InboundCommand{limit(1, Side::SELL, 100, 2, kOther)});
  s.cmds.emplace_back(2010, InboundCommand{limit(2, Side::SELL, 100, 3, kOther)});
  s.cmds.emplace_back(2020, InboundCommand{limit(3, Side::SELL, 100, 5, kOther)});
  s.cmds.emplace_back(2030, InboundCommand{limit(4, Side::BUY, 100, 5, kSubject)});

  const std::string seg = writeSegment(s);
  const WindowResult r = replayWindow(c, "", {seg}, WindowQuery{kWindowFrom, kWindowTo, 0});
  std::remove(seg.c_str());

  EXPECT_EQ(r.recordsReplayed, s.cmds.size());

  std::vector<std::pair<OrderId, Quantity>> fills;
  int trades = 0;
  for (const auto& we : r.events)
  {
    if (const auto* t = std::get_if<Trade>(&we.event); t != nullptr)
    {
      ++trades;
      bool seen = false;
      for (auto& [id, q] : fills)
      {
        if (id == t->makerId)
        {
          q += t->quantity;
          seen = true;
        }
      }
      if (!seen)
      {
        fills.emplace_back(t->makerId, t->quantity);
      }
    }
  }

  ASSERT_EQ(trades, 3) << "pro-rata resolves every maker at the level, price-time stops early: "
                          "the window was replayed under the wrong allocation rule";
  ASSERT_EQ(fills.size(), 3u);
  for (const auto& [id, q] : fills)
  {
    const Quantity want = id == 1 ? qty(1.0) : (id == 2 ? qty(1.5) : qty(2.5));
    EXPECT_EQ(q, want) << "maker " << id << " was allocated a size this venue never gave it";
  }
}

namespace
{

constexpr uint64_t kSeller = 8;
constexpr uint64_t kPoor = 9;  // has no money
constexpr uint64_t kBuyer = 10;
constexpr uint64_t kVenue = 99;  // takes the fees
constexpr WindowQuery kWhole{0, std::numeric_limits<int64_t>::max(), 0};

WindowQuery wholeFor(uint64_t account)
{
  WindowQuery q = kWhole;
  q.account = account;
  return q;
}

SymbolConfig moneyConfig()
{
  SymbolConfig c = cfg();
  c.baseAsset = 0;
  c.quoteAsset = 1;
  c.lastLookWindowNs = DurationNs{1'000'000};
  return c;
}

// What is not in the journal: the ledger, the fees with a rebate for the maker,
// and a limit on what the seller may have taken from it.
WindowSetup<> wiring(Ledger& ledger)
{
  return [&ledger](MatchingEngine<MatchingBook>& engine)
  {
    engine.setLedger(&ledger, kVenue);
    FeeSchedule fees;
    fees.addTier(0.0, -1.0, 5.0);
    engine.setFeeSchedule(fees);
    engine.setMmp(kSeller, qty(6), DurationNs{1'000'000});
  };
}

Deposit deposit(uint64_t account, AssetId asset, int64_t raw)
{
  Deposit d;
  d.accountId = account;
  d.asset = asset;
  d.amountRaw = raw;
  d.symbol = SYM;
  return d;
}

Withdraw withdraw(uint64_t account, AssetId asset, int64_t raw)
{
  Withdraw w;
  w.accountId = account;
  w.asset = asset;
  w.amountRaw = raw;
  w.symbol = SYM;
  return w;
}

int64_t dollars(double v) { return Volume::fromDouble(v).raw(); }

template <class T, class Events>
std::vector<T> allOf(const Events& events)
{
  std::vector<T> found;
  for (const WindowEvent& e : events)
  {
    if (const T* x = std::get_if<T>(&e.event))
    {
      found.push_back(*x);
    }
  }
  return found;
}

// An engine and the journal it writes, as a venue has them.
class LiveVenue
{
 public:
  explicit LiveVenue(const std::string& name, const SymbolConfig& config,
                     const WindowSetup<>& setup = {})
      : name_(name),
        engine(config, [this](const OutboundEvent& e)
               {
                 events.push_back({now_, e});
                 digest = hashEvent(digest, e); })
  {
    if (setup)
    {
      setup(engine);
    }
    openSegment();
  }
  ~LiveVenue()
  {
    journal_.reset();
    for (const std::string& file : files_)
    {
      std::remove(file.c_str());
    }
  }
  LiveVenue(const LiveVenue&) = delete;
  LiveVenue& operator=(const LiveVenue&) = delete;

  void send(const InboundCommand& cmd)
  {
    now_ += 10;
    journal_->append(cmd, now_);
    engine.submit(cmd, now_);
  }

  void openSegment()
  {
    journal_.reset();
    segments.push_back(file("seg" + std::to_string(segments.size())));
    journal_ = std::make_unique<Journal>(segments.back(), Journal::Sync::Off);
  }

  std::string snapshot()
  {
    const std::string path = file("snapshot");
    Journal out(path, Journal::Sync::Off);
    engine.writeSnapshot(out);
    return path;
  }

  uint64_t lastHold() const
  {
    const auto held = allOf<FillHeld>(events);
    return held.empty() ? 0 : held.back().heldId;
  }

 private:
  std::string file(const std::string& what)
  {
    files_.push_back(tmpPath("window-" + name_ + "-" + what));
    return files_.back();
  }

  std::string name_;
  int64_t now_{1000};
  std::unique_ptr<Journal> journal_;
  std::vector<std::string> files_;

 public:
  MatchingEngine<MatchingBook> engine;
  std::vector<WindowEvent> events;
  uint64_t digest{0};
  std::vector<std::string> segments;
};

void fund(LiveVenue& venue)
{
  venue.send(InboundCommand{deposit(kSeller, 0, qty(20).raw())});
  venue.send(InboundCommand{deposit(kSubject, 1, dollars(1000))});
  venue.send(InboundCommand{deposit(kBuyer, 1, dollars(1000))});
}

// A buyer without money is refused, a trade is paid for, a stop triggers and a
// cancel is refused.
void tradeWithMoney(LiveVenue& venue)
{
  venue.send(InboundCommand{limit(1, Side::SELL, 100, 2, kSeller)});
  venue.send(InboundCommand{limit(2, Side::BUY, 100, 1, kPoor)});
  venue.send(InboundCommand{limit(3, Side::BUY, 100, 1, kSubject)});
  NewOrder stop = limit(4, Side::BUY, 0, 1, kSubject);
  stop.type = OrderType::STOP_MARKET;
  stop.triggerPrice = px(101);
  venue.send(InboundCommand{stop});
  venue.send(InboundCommand{limit(5, Side::SELL, 101, 2, kSeller)});
  venue.send(InboundCommand{limit(6, Side::BUY, 101, 2, kBuyer)});
  CancelOrder unknown;
  unknown.id = 77;
  unknown.symbol = SYM;
  unknown.accountId = kSubject;
  venue.send(InboundCommand{unknown});
}

// Two fills wait for their maker, who refuses the first and takes the second.
// What the seller has given by the end is over its limit.
void tradeWithLastLook(LiveVenue& venue)
{
  NewOrder maker = limit(7, Side::SELL, 102, 1, kSeller);
  maker.lastLook = true;
  venue.send(InboundCommand{maker});
  for (const bool accept : {false, true})
  {
    venue.send(InboundCommand{limit(accept ? 9 : 8, Side::BUY, 102, 1, kSubject)});
    LastLookDecision answer;
    answer.heldId = venue.lastHold();
    answer.symbol = SYM;
    answer.accept = accept;
    answer.accountId = kSeller;
    venue.send(InboundCommand{answer});
  }
  venue.send(InboundCommand{withdraw(kSubject, 1, dollars(50))});
  venue.send(InboundCommand{withdraw(kSubject, 1, dollars(100'000))});
  venue.send(InboundCommand{limit(20, Side::SELL, 103, 3, kSeller)});
  venue.send(InboundCommand{limit(21, Side::BUY, 103, 2, kBuyer)});
}

// The episode has to contain what the tests are about.
void expectTheWholeStory(const LiveVenue& venue)
{
  const auto refused = allOf<OrderRejected>(venue.events);
  ASSERT_EQ(refused.size(), 1u);
  EXPECT_EQ(refused[0].account, kPoor);
  EXPECT_EQ(allOf<OrderTriggered>(venue.events).size(), 1u);
  EXPECT_EQ(allOf<CancelRejected>(venue.events).size(), 1u);
  EXPECT_EQ(allOf<FillHeld>(venue.events).size(), 2u);
  EXPECT_EQ(allOf<FillRejected>(venue.events).size(), 1u);
  EXPECT_EQ(allOf<MmpTriggered>(venue.events).size(), 1u);
  EXPECT_EQ(allOf<BalanceUpdate>(venue.events).size(), 5u);
  bool rebate = false;
  bool charge = false;
  for (const FeeCharged& f : allOf<FeeCharged>(venue.events))
  {
    rebate = rebate || f.fee.raw() < 0;
    charge = charge || f.fee.raw() > 0;
  }
  EXPECT_TRUE(rebate);
  EXPECT_TRUE(charge);
}

void expectSameEvents(const std::vector<WindowEvent>& replayed,
                      const std::vector<WindowEvent>& live)
{
  EXPECT_EQ(replayed.size(), live.size());
  for (size_t i = 0; i < std::min(replayed.size(), live.size()); ++i)
  {
    ASSERT_EQ(replayed[i].event.index(), live[i].event.index()) << "event " << i;
    ASSERT_EQ(replayed[i].ts, live[i].ts) << "event " << i;
    ASSERT_EQ(hashEvent(0, replayed[i].event), hashEvent(0, live[i].event))
        << "event " << i << ", alternative " << live[i].event.index();
  }
}

using Balances = std::map<std::pair<uint64_t, AssetId>, std::pair<Amount, Amount>>;
Balances balancesOf(const Ledger& ledger)
{
  Balances all;
  for (const uint64_t account : {kSubject, kSeller, kPoor, kBuyer, kVenue})
  {
    for (const AssetId asset : {AssetId{0}, AssetId{1}})
    {
      all[{account, asset}] = {ledger.available(account, asset), ledger.reserved(account, asset)};
    }
  }
  return all;
}

// Every account an event names, read off its fields. The public print is
// nobody's.
std::set<uint64_t> accountsNamedBy(const OutboundEvent& e)
{
  return std::visit(
      [](const auto& x) -> std::set<uint64_t>
      {
        if constexpr (std::is_same_v<std::decay_t<decltype(x)>, Trade>)
        {
          return {};
        }
        else if constexpr (requires { x.makerAccount; x.takerAccount; })
        {
          return {x.makerAccount, x.takerAccount};
        }
        else if constexpr (requires { x.accountId; })
        {
          return {x.accountId};
        }
        else if constexpr (requires { x.account; })
        {
          return {x.account};
        }
        else
        {
          return {};
        }
      },
      e);
}

std::vector<WindowEvent> concerning(const std::vector<WindowEvent>& all, uint64_t account)
{
  std::vector<WindowEvent> some;
  for (const WindowEvent& e : all)
  {
    if (accountsNamedBy(e.event).count(account) != 0)
    {
      some.push_back(e);
    }
  }
  return some;
}

// The message of the refusal, or nothing when the history was replayed.
std::string refusalOf(const SymbolConfig& config, const std::string& snapshot,
                      const std::vector<std::string>& segments, const WindowQuery& q = kWhole)
{
  try
  {
    (void)replayWindow(config, snapshot, segments, q);
  }
  catch (const WindowWiringError& e)
  {
    return e.what();
  }
  return {};
}

void expectRefusedForItsMoney(const std::string& message)
{
  EXPECT_NE(message, "") << "replayed as if the venue had held no money";
  EXPECT_NE(message.find("money"), std::string::npos) << message;
}

}  // namespace

// ---- a venue that holds money ----

TEST(JournalWindowMoney, TheEventsAreTheOnesTheVenueProduced)
{
  Ledger money;
  LiveVenue venue("money", moneyConfig(), wiring(money));
  fund(venue);
  tradeWithMoney(venue);
  tradeWithLastLook(venue);
  ASSERT_NO_FATAL_FAILURE(expectTheWholeStory(venue));

  Ledger replayed;
  const WindowResult r =
      replayWindow(moneyConfig(), "", venue.segments, kWhole, wiring(replayed));
  expectSameEvents(r.events, venue.events);
  EXPECT_EQ(r.streamDigest, venue.digest);
  EXPECT_EQ(r.eventsTotal, venue.events.size());
  EXPECT_EQ(balancesOf(replayed), balancesOf(money));
}

TEST(JournalWindowMoney, AWindowInTheMiddleHoldsItsPartOfThem)
{
  Ledger money;
  LiveVenue venue("money-part", moneyConfig(), wiring(money));
  fund(venue);
  tradeWithMoney(venue);
  tradeWithLastLook(venue);
  const int64_t from = venue.events[venue.events.size() / 3].ts;
  const int64_t to = venue.events[2 * venue.events.size() / 3].ts;
  std::vector<WindowEvent> part;
  for (const WindowEvent& e : venue.events)
  {
    if (e.ts >= from && e.ts <= to)
    {
      part.push_back(e);
    }
  }
  ASSERT_LT(part.size(), venue.events.size());

  Ledger replayed;
  const WindowResult r = replayWindow(moneyConfig(), "", venue.segments, WindowQuery{from, to, 0},
                                      wiring(replayed));
  expectSameEvents(r.events, part);
  EXPECT_EQ(r.streamDigest, venue.digest);
}

TEST(JournalWindowMoney, TheDigestTellsWhenTheWiringWasAnother)
{
  Ledger money;
  LiveVenue venue("money-other", moneyConfig(), wiring(money));
  fund(venue);
  tradeWithMoney(venue);

  Ledger replayed;
  const WindowSetup<> withoutFees = [&](MatchingEngine<MatchingBook>& engine)
  { engine.setLedger(&replayed, kVenue); };
  const WindowResult r = replayWindow(moneyConfig(), "", venue.segments, kWhole, withoutFees);
  EXPECT_NE(r.streamDigest, venue.digest);
}

TEST(JournalWindowMoney, ASnapshotAndTheSegmentsBehindItGoOnWithTheMoney)
{
  Ledger money;
  LiveVenue venue("money-snapshot", moneyConfig(), wiring(money));
  fund(venue);
  tradeWithMoney(venue);
  // Something is reserved when the snapshot is taken.
  venue.send(InboundCommand{limit(30, Side::BUY, 90, 1, kSubject)});
  ASSERT_GT(money.reserved(kSubject, 1), 0);
  const std::string snapshot = venue.snapshot();
  const int64_t from = venue.events.back().ts + 1;
  const size_t before = venue.events.size();
  venue.openSegment();
  tradeWithLastLook(venue);
  venue.openSegment();
  venue.send(InboundCommand{limit(40, Side::BUY, 104, 1, kPoor)});
  const std::vector<WindowEvent> after(venue.events.begin() + static_cast<std::ptrdiff_t>(before),
                                       venue.events.end());

  Ledger replayed;
  const WindowResult r =
      replayWindow(moneyConfig(), snapshot, {venue.segments[1], venue.segments[2]},
                   WindowQuery{from, kWhole.toNs, 0}, wiring(replayed));
  expectSameEvents(r.events, after);
  EXPECT_EQ(balancesOf(replayed), balancesOf(money));
}

TEST(JournalWindowMoney, TheWiringIsDoneOnceAndBeforeTheFirstRecord)
{
  Ledger money;
  LiveVenue venue("money-once", moneyConfig(), wiring(money));
  fund(venue);
  const std::string snapshot = venue.snapshot();
  venue.openSegment();
  tradeWithMoney(venue);
  const uint64_t untouched =
      MatchingEngine<MatchingBook>(moneyConfig(), [](const OutboundEvent&) {}).stateHash();

  Ledger replayed;
  int calls = 0;
  const WindowSetup<> setup = [&](MatchingEngine<MatchingBook>& engine)
  {
    ++calls;
    EXPECT_EQ(engine.stateHash(), untouched) << "a record has been applied already";
    wiring(replayed)(engine);
  };
  (void)replayWindow(moneyConfig(), snapshot, {venue.segments[1]}, kWhole, setup);
  EXPECT_EQ(calls, 1);
}

// ---- money, and nobody said how the venue was wired ----

TEST(JournalWindowMoney, AHistoryWithMoneyIsRefusedWithoutTheWiring)
{
  Ledger money;
  LiveVenue venue("money-refused", moneyConfig(), wiring(money));
  fund(venue);
  tradeWithMoney(venue);
  const std::string snapshot = venue.snapshot();
  const int64_t last = venue.events.back().ts;
  venue.openSegment();
  venue.send(InboundCommand{limit(40, Side::SELL, 110, 1, kSeller)});

  expectRefusedForItsMoney(refusalOf(moneyConfig(), "", venue.segments));
  // The window and the account asked for do not matter: the state is wrong
  // from the first deposit on.
  expectRefusedForItsMoney(
      refusalOf(moneyConfig(), "", venue.segments, WindowQuery{last, kWhole.toNs, 4242}));
  // The snapshot holds the balances, the segment behind it no money at all.
  expectRefusedForItsMoney(refusalOf(moneyConfig(), snapshot, {venue.segments[1]}));
}

TEST(JournalWindowMoney, OneRecordOfAnyKindOfMoneyIsEnough)
{
  const auto balance = []
  {
    RestoreBalance r;
    r.account = kSubject;
    r.asset = 1;
    r.availableRaw = dollars(5);
    return InboundCommand{r};
  }();
  const auto reservation = []
  {
    RestoreReservation r;
    r.id = 1;
    r.account = kSubject;
    r.asset = 1;
    r.side = Side::BUY;
    r.limitPriceRaw = px(100).raw();
    r.reservedRaw = dollars(100);
    return InboundCommand{r};
  }();
  const auto position = [](Amount margin)
  {
    RestorePosition r;
    r.account = kSubject;
    r.qtyRaw = qty(1).raw();
    r.entryRaw = px(100).raw();
    r.marginRaw = margin;
    return InboundCommand{r};
  };
  ForceClosePosition close;
  close.accountId = kSubject;
  close.symbol = SYM;
  const std::string path = tmpPath("window-one-money");
  for (const InboundCommand& cmd : {InboundCommand{deposit(kSubject, 1, dollars(5))},
                                    InboundCommand{withdraw(kSubject, 1, dollars(5))},
                                    InboundCommand{close},
                                    InboundCommand{ApplyFunding{SYM, {}, 0.0001, px(100)}}})
  {
    SCOPED_TRACE("alternative " + std::to_string(cmd.index()));
    {
      Journal j(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      j.append(InboundCommand{limit(1, Side::SELL, 100, 1, kSubject)}, 1000);
      j.append(cmd, 1010);
    }
    expectRefusedForItsMoney(refusalOf(moneyConfig(), "", {path}));
  }

  // The records of a snapshot go into one of a venue without money.
  LiveVenue venue("money-none", moneyConfig());
  venue.send(InboundCommand{limit(1, Side::BUY, 100, 1, kSubject)});
  const auto whole = Journal::loadTimed(venue.snapshot());
  ASSERT_EQ(refusalOf(moneyConfig(), venue.snapshot(), venue.segments), "");
  const auto refusalWith = [&](const InboundCommand& cmd)
  {
    {
      Journal j(path, Journal::Sync::Off, Journal::OpenMode::Truncate);
      for (size_t i = 0; i < whole.size(); ++i)
      {
        if (i + 1 == whole.size())
        {
          j.append(cmd, whole[i].first);
        }
        j.append(whole[i].second, whole[i].first);
      }
    }
    return refusalOf(moneyConfig(), path, venue.segments);
  };
  for (const InboundCommand& cmd : {balance, reservation, position(5)})
  {
    SCOPED_TRACE("alternative " + std::to_string(cmd.index()));
    expectRefusedForItsMoney(refusalWith(cmd));
  }
  EXPECT_EQ(refusalWith(position(0)), "") << "a position nothing was posted for holds no money";
  std::remove(path.c_str());
}

// A venue without a ledger that was sent a deposit answered that it has none.
TEST(JournalWindowMoney, AWiringWithoutALedgerIsObeyed)
{
  LiveVenue venue("money-unbound", moneyConfig());
  venue.send(InboundCommand{deposit(kSubject, 1, dollars(5))});
  venue.send(InboundCommand{limit(1, Side::SELL, 100, 1, kSeller)});
  venue.send(InboundCommand{limit(2, Side::BUY, 100, 1, kPoor)});
  ASSERT_EQ(allOf<Trade>(venue.events).size(), 1u);

  int calls = 0;
  const WindowSetup<> none = [&](MatchingEngine<MatchingBook>&)
  { ++calls; };
  const WindowResult r = replayWindow(moneyConfig(), "", venue.segments, kWhole, none);
  EXPECT_EQ(calls, 1);
  expectSameEvents(r.events, venue.events);
  EXPECT_EQ(r.streamDigest, venue.digest);
  const auto refused = allOf<OrderRejected>(r.events);
  ASSERT_EQ(refused.size(), 1u);
  EXPECT_EQ(refused[0].reason, RejectReason::NoLedgerBound);
}

TEST(JournalWindowMoney, AVenueWithoutMoneyNeedsNoWiring)
{
  LiveVenue venue("no-money", moneyConfig());
  tradeWithMoney(venue);
  const std::string snapshot = venue.snapshot();
  const size_t before = venue.events.size();
  const int64_t from = venue.events.back().ts + 1;
  venue.openSegment();
  venue.send(InboundCommand{limit(40, Side::SELL, 110, 1, kSeller)});
  venue.send(InboundCommand{limit(41, Side::BUY, 110, 1, kPoor)});

  const WindowResult whole = replayWindow(moneyConfig(), "", venue.segments, kWhole);
  expectSameEvents(whole.events, venue.events);
  EXPECT_EQ(whole.streamDigest, venue.digest);
  const WindowResult rest = replayWindow(moneyConfig(), snapshot, {venue.segments[1]},
                                         WindowQuery{from, kWhole.toNs, 0});
  expectSameEvents(rest.events, {venue.events.begin() + static_cast<std::ptrdiff_t>(before),
                                 venue.events.end()});
}

// ---- whose event it is ----

TEST(JournalWindowAccount, GetsEveryEventThatConcernsIt)
{
  Ledger money;
  LiveVenue venue("account", moneyConfig(), wiring(money));
  fund(venue);
  tradeWithMoney(venue);
  tradeWithLastLook(venue);
  ASSERT_NO_FATAL_FAILURE(expectTheWholeStory(venue));

  for (const uint64_t account : {kSubject, kSeller, kPoor, kBuyer, uint64_t{4242}})
  {
    SCOPED_TRACE("account " + std::to_string(account));
    Ledger replayed;
    const WindowResult r =
        replayWindow(moneyConfig(), "", venue.segments, wholeFor(account), wiring(replayed));
    expectSameEvents(r.events, concerning(venue.events, account));
    EXPECT_TRUE(allOf<Trade>(r.events).empty()) << "a public print has no owner";
    EXPECT_EQ(r.events.empty(), account == 4242);
    EXPECT_EQ(r.eventsInWindow, venue.events.size());
    EXPECT_EQ(r.streamDigest, venue.digest);
  }
}

// The mark and the halt are the instrument's.
TEST(JournalWindowAccount, DoesNotGetWhatIsNobodysInParticular)
{
  SymbolConfig config = moneyConfig();
  config.linearPerp = true;
  LiveVenue venue("account-nobody", config);
  venue.send(InboundCommand{limit(1, Side::SELL, 100, 1, kSubject)});
  SetMark mark;
  mark.symbol = SYM;
  mark.mark = px(101);
  venue.send(InboundCommand{mark});
  AdminCmd halt;
  halt.symbol = SYM;
  halt.action = AdminAction::Halt;
  venue.send(InboundCommand{halt});
  ASSERT_FALSE(allOf<DerivativesUpdated>(venue.events).empty());
  ASSERT_FALSE(allOf<TradingStatusChanged>(venue.events).empty());

  for (const uint64_t account : {kSubject, kBuyer})
  {
    SCOPED_TRACE("account " + std::to_string(account));
    const WindowResult r = replayWindow(config, "", venue.segments, wholeFor(account));
    expectSameEvents(r.events, concerning(venue.events, account));
    EXPECT_EQ(r.events.empty(), account == kBuyer);
  }
}

TEST(JournalWindowAccount, GetsItsStopAndItsRefusedCancel)
{
  LiveVenue venue("account-stop", moneyConfig());
  tradeWithMoney(venue);
  ASSERT_EQ(allOf<OrderTriggered>(venue.events).size(), 1u);
  ASSERT_EQ(allOf<CancelRejected>(venue.events).size(), 1u);

  const WindowResult mine = replayWindow(moneyConfig(), "", venue.segments, wholeFor(kSubject));
  EXPECT_EQ(allOf<OrderTriggered>(mine.events).size(), 1u);
  EXPECT_EQ(allOf<CancelRejected>(mine.events).size(), 1u);
  const WindowResult other = replayWindow(moneyConfig(), "", venue.segments, wholeFor(kBuyer));
  EXPECT_FALSE(other.events.empty());
  EXPECT_TRUE(allOf<OrderTriggered>(other.events).empty());
  EXPECT_TRUE(allOf<CancelRejected>(other.events).empty());
}

TEST(JournalWindowAccount, BothSidesOfAHeldFillGetIt)
{
  LiveVenue venue("account-held", moneyConfig());
  NewOrder maker = limit(1, Side::SELL, 102, 2, kSeller);
  maker.lastLook = true;
  venue.send(InboundCommand{maker});
  venue.send(InboundCommand{limit(2, Side::BUY, 102, 1, kSubject)});
  LastLookDecision refusal;
  refusal.heldId = venue.lastHold();
  refusal.symbol = SYM;
  refusal.accountId = kSeller;
  venue.send(InboundCommand{refusal});
  ASSERT_EQ(allOf<FillRejected>(venue.events).size(), 1u);

  for (const uint64_t account : {kSeller, kSubject, kBuyer})
  {
    SCOPED_TRACE("account " + std::to_string(account));
    const WindowResult r = replayWindow(moneyConfig(), "", venue.segments, wholeFor(account));
    const size_t expected = account == kBuyer ? 0 : 1;
    EXPECT_EQ(allOf<FillHeld>(r.events).size(), expected);
    EXPECT_EQ(allOf<FillRejected>(r.events).size(), expected);
  }
}

// One event of every type, with every account it has a field for.
template <size_t I = 0>
void forEveryEventType(const std::function<void(const OutboundEvent&)>& see)
{
  if constexpr (I < std::variant_size_v<OutboundEvent>)
  {
    std::variant_alternative_t<I, OutboundEvent> x{};
    if constexpr (requires { x.makerAccount; x.takerAccount; })
    {
      x.makerAccount = kSubject;
      x.takerAccount = kOther;
    }
    else if constexpr (requires { x.accountId; })
    {
      x.accountId = kSubject;
    }
    else if constexpr (requires { x.account; })
    {
      x.account = kSubject;
    }
    see(OutboundEvent{x});
    forEveryEventType<I + 1>(see);
  }
}

TEST(JournalWindowAccount, IsNamedForEveryEventThatHasOne)
{
  size_t owned = 0;
  forEveryEventType(
      [&](const OutboundEvent& e)
      {
        const std::set<uint64_t> named = accountsNamedBy(e);
        const uint64_t expected = named.size() == 1 ? *named.begin() : 0;
        EXPECT_EQ(accountOf(e), expected) << "alternative " << e.index();
        owned += expected != 0 ? 1 : 0;
      });
  EXPECT_EQ(owned, 12u) << "all but the trade, the two of a held fill, the status and the "
                           "derivatives";
}
