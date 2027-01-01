/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What an operator ordered is part of the venue's history: a band, a limit, a
 * profile, a schedule, a corrected or a closed position. The venue that comes
 * back from its journal or from a snapshot has to answer the next commands as
 * the venue that never went down, and here it is asked to after every request
 * of the operator, on an instrument with its own scale.
 */
#include "lrvx-venue/control_api.h"
#include "lrvx-venue/control_plane.h"
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/ledger.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/sequenced_shard.h"
#include "lrvx-venue/symbol_scales.h"

#include "lrvx/book/ladder_book.h"
#include "support/tmp_path.h"
#include "support/venue_desk.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using lrvx::venue::test::describe;
using lrvx::venue::test::digestOf;
using lrvx::venue::test::tmpPath;

namespace
{

using VenueConfig = lrvx::venue::SymbolConfig;

constexpr SymbolId SYM = 7;
constexpr AssetId MONEY = 1;
constexpr uint64_t VENUE_ACCT = 999;
constexpr uint64_t OWNER = 1;   // long 5 at 100, and a stop under it
constexpr uint64_t OTHER = 2;   // short those 5
constexpr uint64_t MAKER = 3;   // has last look
constexpr uint64_t TAKER = 4;   // waits for the maker
constexpr uint64_t SMALL = 5;   // has little money
constexpr uint64_t FRIEND = 6;  // of the taker's firm
constexpr uint64_t BUSY = 8;    // sends many orders
constexpr uint64_t ACCOUNTS[] = {OWNER, OTHER, MAKER, TAKER, SMALL, FRIEND, BUSY};

constexpr int64_t PRICE_SCALE = 1'000'000;
constexpr int64_t QTY_SCALE = 10'000;
constexpr int64_t STEP_NS = 1'000'000;

Price px(double v) { return Price::fromRaw(std::llround(v * PRICE_SCALE)); }
Quantity qty(double v) { return Quantity::fromRaw(std::llround(v * QTY_SCALE)); }

VenueConfig cfg()
{
  VenueConfig c;
  c.id = SYM;
  c.priceScale = PRICE_SCALE;
  c.qtyScale = QTY_SCALE;
  c.tickSize = px(0.01);
  c.minPrice = px(1);
  c.maxPrice = px(1000);
  c.quoteAsset = MONEY;
  c.linearPerp = true;
  c.initialMarginBps = 1000;
  c.maintenanceMarginBps = 500;
  c.lastLookWindowNs = DurationNs{1000 * STEP_NS};
  return c;
}

template <class Book>
Book emptyBook()
{
  if constexpr (std::is_same_v<Book, LadderBook>)
  {
    return LadderBook{LadderBook::Config{0, px(0.01).raw(), 16000, 1 << 12}};
  }
  else
  {
    return Book{};
  }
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
  o.clientOrderId = 1000 + id;
  return o;
}

NewOrder lastLook(NewOrder o)
{
  o.lastLook = true;
  return o;
}

NewOrder notWithItsFirm(NewOrder o)
{
  o.stp = STPMode::CancelNewest;
  return o;
}

InboundCommand stop(OrderId id, Side s, double trigger, double q, uint64_t acct)
{
  NewOrder o;
  o.id = id;
  o.symbol = SYM;
  o.side = s;
  o.type = OrderType::STOP_MARKET;
  o.triggerPrice = px(trigger);
  o.quantity = qty(q);
  o.accountId = acct;
  o.clientOrderId = 1000 + id;
  return o;
}

InboundCommand amend(OrderId id, double q, uint64_t acct)
{
  ModifyOrder m;
  m.id = id;
  m.symbol = SYM;
  m.newQty = qty(q);
  m.accountId = acct;
  return m;
}

InboundCommand deposit(uint64_t acct, int64_t money)
{
  return Deposit{acct, MONEY, {}, money * kMoneyScale, SYM};
}

// The state the requests act on: positions, a mark, a fill the maker has not
// decided on, a stop, and bids for a forced close to sell into.
std::vector<InboundCommand> before()
{
  std::vector<InboundCommand> v;
  for (const uint64_t acct : ACCOUNTS)
  {
    v.push_back(deposit(acct, acct == SMALL ? 100 : 100'000));
  }
  v.push_back(limit(1, Side::SELL, 100, 5, OTHER));
  v.push_back(limit(2, Side::BUY, 100, 5, OWNER));
  v.push_back(SetMark{SYM, {}, px(100)});
  v.push_back(lastLook(limit(3, Side::SELL, 101, 4, MAKER)));
  v.push_back(limit(4, Side::BUY, 101, 2, TAKER));
  v.push_back(stop(5, Side::SELL, 98, 1, OWNER));
  v.push_back(limit(6, Side::BUY, 99, 3, OTHER));
  v.push_back(limit(7, Side::BUY, 98, 3, FRIEND));
  return v;
}

const std::vector<std::string>& requests()
{
  static const std::vector<std::string> all = {
      R"({"method":"setBand","symbol":7,"minPrice":50,"maxPrice":150})",
      R"({"method":"setRiskLimits","symbol":7,"luldBps":4000,"luldHaltNs":50000000})",
      R"({"method":"setRiskLimits","symbol":7,"maxOrderQty":20.5,"maxOrderNotional":1500})",
      R"({"method":"setRiskLimits","symbol":7,"maxOpenOrders":3})",
      R"({"method":"setRiskLimits","symbol":7,"maxPositionQty":22.5})",
      R"({"method":"setRiskLimits","symbol":7,"initialMarginBps":2000,"maintenanceMarginBps":600})",
      R"({"method":"setAccountRiskLimits","symbol":7,"account":4,"maxOrderQty":3.5,"maxOrderNotional":0})",
      R"({"method":"setAdmissionProfile","symbol":7,"account":6,"denyAmend":true})",
      R"({"method":"setTriggerRef","symbol":7,"ref":"mark"})",
      R"({"method":"setStpGroup","symbol":7,"account":4,"group":1})",
      R"({"method":"setStpGroup","symbol":7,"account":6,"group":1})",
      R"({"method":"setFundingSchedule","symbol":7,"intervalNs":28800000000000,"nextFundingNs":28800000000000})",
      R"({"method":"adjustPosition","symbol":7,"account":1,"qtyDelta":0.25,"reason":"manual","note":"late fill"})",
      R"({"method":"forceClosePosition","symbol":7,"account":1,"qty":1.5})",
  };
  return all;
}

// What is sent next. Every request above changes the answer to some of it.
std::vector<InboundCommand> after()
{
  std::vector<InboundCommand> v;
  v.push_back(LastLookDecision{1, SYM, true, {}, MAKER});
  // Past the band, over the size of one order and over its money, over the size
  // for this account.
  v.push_back(limit(20, Side::SELL, 151, 1, BUSY));
  v.push_back(limit(21, Side::BUY, 60, 21, BUSY));
  v.push_back(limit(22, Side::BUY, 97, 20, OTHER));
  v.push_back(limit(23, Side::BUY, 97, 4, TAKER));
  // Not allowed to amend, has the money for half of it, over the position cap.
  v.push_back(amend(7, 2, FRIEND));
  v.push_back(limit(24, Side::BUY, 90, 8, SMALL));
  v.push_back(limit(25, Side::BUY, 60, 20, OWNER));
  // The fourth is one too many.
  v.push_back(limit(26, Side::BUY, 80, 1, BUSY));
  v.push_back(limit(27, Side::BUY, 79, 1, BUSY));
  v.push_back(limit(28, Side::BUY, 78, 1, BUSY));
  v.push_back(limit(29, Side::BUY, 77, 1, BUSY));
  // Meets an order of its own firm.
  v.push_back(limit(30, Side::BUY, 100, 2, TAKER));
  v.push_back(notWithItsFirm(limit(31, Side::SELL, 100, 1, FRIEND)));
  // A trade under the stop, and then the mark under it.
  v.push_back(limit(32, Side::SELL, 90, 7, OTHER));
  v.push_back(SetMark{SYM, {}, px(98)});
  // Under the margin of the owner, whose position was corrected and cut.
  v.push_back(SetMark{SYM, {}, px(95.5)});
  v.push_back(ForceClosePosition{MAKER, SYM, {}, 0});
  // Trips the pause, and comes inside it.
  v.push_back(limit(33, Side::BUY, 145, 1, MAKER));
  v.push_back(limit(34, Side::BUY, 93, 1, MAKER));
  return v;
}

struct Answer
{
  std::string text;
  std::vector<uint64_t> digests;
  bool operator==(const Answer& o) const { return digests == o.digests; }
};

template <class Book>
class Venue : public IEngineEventListener
{
 public:
  explicit Venue(const std::string& name) : dir_(tmpPath("venue_opr_" + name))
  {
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    up();
  }
  ~Venue() override
  {
    down();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }
  Venue(const Venue&) = delete;
  Venue& operator=(const Venue&) = delete;

  // The process ends and another one starts on its files. The ledger and the
  // registry are as new as the process.
  void restart()
  {
    down();
    up();
  }

  Answer send(const InboundCommand& c)
  {
    now_ += STEP_NS;
    answer_ = {};
    shard_->submit(c);
    shard_->flush();
    return answer_;
  }

  std::string ask(const std::string& request)
  {
    now_ += STEP_NS;
    const std::string reply = api_->handle(request);
    shard_->flush();
    return reply;
  }

  // The time of a request that is not made.
  void pass() { now_ += STEP_NS; }

  bool checkpoint() { return shard_->checkpointNow(); }

  uint64_t journaled() const { return shard_->journaled(); }
  uint64_t recovered() const { return shard_->recoveredCommands(); }
  bool cameFromSnapshot() const { return shard_->recoveredFromSnapshotRecords() > 0; }

  // Positions, and what every account has and has set aside.
  std::string accounts() const
  {
    std::ostringstream s;
    for (const uint64_t a : ACCOUNTS)
    {
      s << a << ": " << shard_->engine().positionQty(a) << " at "
        << shard_->engine().positionEntry(a).raw() << ", "
        << static_cast<int64_t>(ledger_->available(a, MONEY)) << " + "
        << static_cast<int64_t>(ledger_->reserved(a, MONEY)) << '\n';
    }
    return s.str();
  }

  void onEngineEvent(const EngineEventMsg& e) override
  {
    answer_.text += "    " + describe(e.event) + '\n';
    answer_.digests.push_back(digestOf(e.event));
  }

 private:
  void up()
  {
    ledger_ = std::make_unique<Ledger>();
    shard_ = std::make_unique<SequencedShard<Book>>(cfg(), (dir_ / "shard").string(),
                                                    emptyBook<Book>(), Journal::Sync::Off,
                                                    [this]
                                                    { return now_; });
    shard_->setOwnThreads(false);
    shard_->engine().setLedger(ledger_.get(), VENUE_ACCT);
    ASSERT_TRUE(shard_->subscribeOutbound(this, true));
    shard_->start();
    shard_->flush();
    registry_ = std::make_unique<InstrumentRegistry>(SymbolScales{}.add(cfg()));
    ASSERT_TRUE(registry_->listInstrument(cfg()));
    api_ = std::make_unique<ControlApi>(*registry_, [this](const InboundCommand& c)
                                        { shard_->submit(c); });
  }

  void down()
  {
    api_.reset();
    registry_.reset();
    shard_->stop();
    shard_.reset();
    ledger_.reset();
  }

  std::filesystem::path dir_;
  int64_t now_{0};
  Answer answer_;
  std::unique_ptr<Ledger> ledger_;
  std::unique_ptr<SequencedShard<Book>> shard_;
  std::unique_ptr<InstrumentRegistry> registry_;
  std::unique_ptr<ControlApi> api_;
};

// How the venue that goes down left its history.
enum class Left
{
  Nothing,          // it does not go down
  JournalOnly,      //
  Snapshot,         // taken just before
  SnapshotAndTail,  // taken before the requests
};

const char* nameOf(Left left)
{
  switch (left)
  {
    case Left::JournalOnly:
      return "a journal";
    case Left::Snapshot:
      return "a snapshot";
    case Left::SnapshotAndTail:
      return "a snapshot and the journal after it";
    default:
      return "";
  }
}

struct Outcome
{
  std::vector<Answer> answers;
  std::string atTheStop;
  std::string atTheEnd;
};

constexpr size_t NONE = ~size_t{0};

// The venue goes down after `done` requests, the rest of them come after it is
// back. `without` is a request that is never made.
template <class Book>
Outcome run(Left left, size_t done, size_t without = NONE)
{
  Venue<Book> v("run");
  for (const InboundCommand& c : before())
  {
    v.send(c);
  }
  if (left == Left::SnapshotAndTail)
  {
    EXPECT_TRUE(v.checkpoint());
  }
  const auto ask = [&](size_t i)
  {
    if (i == without)
    {
      v.pass();
      return;
    }
    EXPECT_EQ(v.ask(requests()[i]), ControlApi::ok()) << requests()[i];
  };
  for (size_t i = 0; i < done; ++i)
  {
    ask(i);
  }
  if (left == Left::Snapshot)
  {
    EXPECT_TRUE(v.checkpoint());
  }
  if (left != Left::Nothing)
  {
    v.restart();
    // A snapshot that does not add up is passed over for the journal, which
    // would give the right answers for the wrong reason.
    EXPECT_EQ(v.cameFromSnapshot(), left != Left::JournalOnly);
  }
  Outcome o;
  o.atTheStop = v.accounts();
  for (size_t i = done; i < requests().size(); ++i)
  {
    ask(i);
  }
  for (const InboundCommand& c : after())
  {
    o.answers.push_back(v.send(c));
  }
  o.atTheEnd = v.accounts();
  return o;
}

template <class Book>
class VenueOperatorRestart : public ::testing::Test
{
};
using Books = ::testing::Types<MatchingBook, LadderBook>;
TYPED_TEST_SUITE(VenueOperatorRestart, Books);

}  // namespace

// Every request matters to what comes next: leave one out and some answer is
// another one. Without this the tests below could pass on requests that a
// restart loses.
TYPED_TEST(VenueOperatorRestart, EveryRequestChangesWhatTheVenueAnswersNext)
{
  const Outcome all = run<TypeParam>(Left::Nothing, 0);
  for (size_t i = 0; i < requests().size(); ++i)
  {
    EXPECT_FALSE(run<TypeParam>(Left::Nothing, 0, i).answers == all.answers) << requests()[i];
  }
}

TYPED_TEST(VenueOperatorRestart, TheVenueThatComesBackAnswersAsIfItNeverWentDown)
{
  for (size_t done = 0; done <= requests().size(); ++done)
  {
    const Outcome expected = run<TypeParam>(Left::Nothing, done);
    for (const Left left : {Left::JournalOnly, Left::Snapshot, Left::SnapshotAndTail})
    {
      SCOPED_TRACE("back from " + std::string(nameOf(left)) + " after " + std::to_string(done) +
                   " requests, the last of them " + (done == 0 ? "none" : requests()[done - 1]));
      const Outcome actual = run<TypeParam>(left, done);
      EXPECT_EQ(actual.atTheStop, expected.atTheStop);
      for (size_t i = 0; i < expected.answers.size(); ++i)
      {
        EXPECT_TRUE(actual.answers[i] == expected.answers[i])
            << "after " << describe(after()[i]) << "\n  never down:\n"
            << expected.answers[i].text << "  back:\n"
            << actual.answers[i].text;
      }
      EXPECT_EQ(actual.atTheEnd, expected.atTheEnd);
    }
  }
}

// A request the panel refuses is no part of the history.
TYPED_TEST(VenueOperatorRestart, ARefusedRequestLeavesNothingInTheJournal)
{
  Venue<TypeParam> v("refused");
  for (const InboundCommand& c : before())
  {
    v.send(c);
  }
  const uint64_t journaled = v.journaled();
  for (const char* request : {
           R"({"method":"setBand","symbol":7,"minPrice":50.0000001,"maxPrice":150})",
           R"({"method":"setRiskLimits","symbol":7,"maxPositionQty":22.50001})",
           R"({"method":"setRiskLimits","symbol":7,"maxOrderQty":-1,"maxOrderNotional":0})",
           R"({"method":"setAccountRiskLimits","symbol":7,"account":4,"maxPositionQty":0.00001})",
           R"({"method":"adjustPosition","symbol":7,"account":1,"qtyDelta":0.00001,"reason":"manual"})",
           R"({"method":"forceClosePosition","symbol":7,"account":1,"qty":-1})",
           R"({"method":"forceClosePosition","symbol":7,"account":1,"qty":1.00001})",
       })
  {
    EXPECT_EQ(v.ask(request), ControlApi::err("bad_field")) << request;
  }
  EXPECT_EQ(v.journaled(), journaled);
  const std::string accounts = v.accounts();
  v.restart();
  EXPECT_EQ(v.recovered(), journaled);
  EXPECT_EQ(v.accounts(), accounts);
}
