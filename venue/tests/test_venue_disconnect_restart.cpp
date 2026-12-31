/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * No connection outlives the venue, so a venue that starts again cancels the
 * orders that were tied to one, before anything else, and keeps the others.
 */
#include "support/command_tape.h"
#include "support/engine_desk.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

constexpr uint64_t ANNA = 7;
constexpr uint64_t BORIS = 8;
constexpr uint64_t CLARA = 9;
constexpr uint32_t FIRST = 5;  // connections of the run before
constexpr uint32_t SECOND = 6;

const std::string CANCELS_THEM = "end of every connection on 1";

Lines sorted(Lines lines)
{
  std::sort(lines.begin(), lines.end());
  return lines;
}

struct ReportLines : IEngineEventListener
{
  Lines lines;
  void onEngineEvent(const EngineEventMsg& e) override
  {
    if (const std::string line = lineOf(e.event); !line.empty())
    {
      lines.push_back(line);
    }
  }
};

// One run of a shard, from its start. It crashes when it goes out of scope
// without a stop().
class VenueRun
{
 public:
  VenueRun(const JournalDir& dir, Journal::Sync sync, bool ownThreads)
      : shard(dir, sync, ownThreads, keepEverything(), {}, deskConfig())
  {
    shard->subscribeOutbound(&told_);
    shard->start();
  }
  VenueRun(const VenueRun&) = delete;
  VenueRun& operator=(const VenueRun&) = delete;

  void submit(const InboundCommand& cmd) { ASSERT_GE(shard->submit(cmd), 0); }

  // What has been reported since the last call, once everything submitted is
  // through.
  Lines told()
  {
    shard->flush();
    return std::exchange(told_.lines, {});
  }

 private:
  ReportLines told_;  // before the shard, which holds a pointer to it

 public:
  ShardOn<> shard;
};

using HowItRuns = std::tuple<bool /*stopped cleanly*/, bool /*own threads*/, Journal::Sync>;

class RestartWithOrdersOfConnections : public ::testing::TestWithParam<HowItRuns>
{
 protected:
  VenueRun started() { return startedOn(dir); }
  VenueRun startedOn(const JournalDir& files)
  {
    return VenueRun(files, std::get<2>(GetParam()), std::get<1>(GetParam()));
  }

  // Runs the shard until these have been applied, and ends it.
  void past(std::initializer_list<InboundCommand> commands)
  {
    VenueRun before = started();
    for (const InboundCommand& c : commands)
    {
      ASSERT_NO_FATAL_FAILURE(before.submit(c));
    }
    before.told();
    end(before);
    known_ = journaled(dir).size();
  }

  // With a clean stop, or by leaving it to crash.
  void end(VenueRun& r)
  {
    if (std::get<0>(GetParam()))
    {
      r.shard->stop();
      EXPECT_FALSE(r.shard->failed());
    }
  }

  // What the journal holds beyond what past() left.
  Lines added() const
  {
    const Lines all = journaled(dir);
    return {all.begin() + static_cast<std::ptrdiff_t>(std::min(known_, all.size())), all.end()};
  }

  JournalDir dir{"disconnect_restart"};

 private:
  size_t known_{0};
};

INSTANTIATE_TEST_SUITE_P(
    Venue, RestartWithOrdersOfConnections,
    ::testing::Combine(::testing::Bool(), ::testing::Bool(),
                       ::testing::Values(Journal::Sync::Off, Journal::Sync::Group)),
    [](const auto& info)
    {
      return std::string(std::get<0>(info.param) ? "Stop" : "Crash") +
             (std::get<1>(info.param) ? "OwnThreads" : "Stepped") + nameOf(std::get<2>(info.param));
    });

TEST_P(RestartWithOrdersOfConnections, TheyAreGoneBeforeTheFirstNewCommand)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), limitOrder(2, Side::BUY, 98, 3, ANNA, 0),
        limitOrder(3, Side::BUY, 97, 1, BORIS, SECOND)});

  VenueRun after = started();
  // It would trade with all three.
  after.submit(limitOrder(20, Side::SELL, 97, 6, CLARA, 0));

  const Lines told = after.told();
  ASSERT_GE(told.size(), 2u) << ::testing::PrintToString(told);
  EXPECT_EQ(sorted({told.begin(), told.begin() + 2}),
            (Lines{canceled(1, ANNA, 2), canceled(3, BORIS, 1)}));
  EXPECT_EQ(sorted({told.begin() + 2, told.end()}),
            (Lines{accepted(20, CLARA, 3, 97, 3), executed(2, ANNA, 3, 0, 3),
                   executed(20, CLARA, 3, 3, 3)}));
  EXPECT_EQ(added(), (Lines{CANCELS_THEM, "-: order 20 on 1"}));
}

TEST_P(RestartWithOrdersOfConnections, OrdersOfNoConnectionStay)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, 0), limitOrder(2, Side::BUY, 98, 3, ANNA, FIRST),
        stopOrder(3, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, 0),
        quoteOf(11, 12, 95, 1, 105, 1, BORIS, 0)});

  VenueRun after = started();
  EXPECT_EQ(after.told(), Lines{canceled(2, ANNA, 3)});
  EXPECT_TRUE(after.shard.rests(1));
  EXPECT_TRUE(after.shard.rests(11));
  EXPECT_TRUE(after.shard.rests(12));
  after.submit(cancelOf(3, ANNA));
  EXPECT_EQ(after.told(), Lines{canceled(3, ANNA, 1)});
}

TEST_P(RestartWithOrdersOfConnections, QuotesAndStopsAndHeldFillsAreCancelledToo)
{
  past({quoteOf(11, 12, 95, 1, 110, 2, BORIS, FIRST),
        ladderOf(21, 31, {{94, 1, 111, 1}, {93, 2, 112, 2}}, BORIS, SECOND),
        stopOrder(3, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, FIRST),
        lastLookOrder(4, Side::SELL, 105, 5, BORIS, FIRST),
        limitOrder(5, Side::BUY, 105, 2, CLARA, 0)});

  VenueRun after = started();
  const Lines told = after.told();
  const Lines expected{calledOff(4, 5, 2), canceled(11, BORIS, 1), canceled(12, BORIS, 2),
                       canceled(21, BORIS, 1), canceled(22, BORIS, 2), canceled(31, BORIS, 1),
                       canceled(32, BORIS, 2), canceled(3, ANNA, 1), canceled(4, BORIS, 5)};
  for (const std::string& line : expected)
  {
    EXPECT_EQ(std::count(told.begin(), told.end(), line), 1) << line;
  }
  EXPECT_EQ(after.shard->engine().openHolds(), 0u);
  EXPECT_TRUE(after.shard.rests(5)) << "the taker belongs to no connection";
  // While a fill is held, a shard with threads also journals the time.
  const Lines journaled = added();
  EXPECT_EQ(std::count(journaled.begin(), journaled.end(), CANCELS_THEM), 1);
}

TEST_P(RestartWithOrdersOfConnections, AHaltedInstrumentIsNoExceptionAndStaysHalted)
{
  AdminCmd halt;
  halt.symbol = kDeskSymbol;
  halt.action = AdminAction::Halt;
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), limitOrder(2, Side::BUY, 98, 3, ANNA, 0),
        halt});

  VenueRun after = started();
  EXPECT_EQ(after.told(), Lines{canceled(1, ANNA, 2)});
  EXPECT_TRUE(after.shard.rests(2));
  EXPECT_EQ(after.shard->engine().tradingStatus(), TradingStatus::Halted);
}

TEST_P(RestartWithOrdersOfConnections, ThoseInACheckpointAndThoseAfterItAreCancelled)
{
  {
    VenueRun before = started();
    before.submit(limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST));
    before.submit(limitOrder(2, Side::BUY, 98, 3, ANNA, 0));
    ASSERT_TRUE(before.shard->checkpointNow());
    before.submit(limitOrder(3, Side::BUY, 97, 1, BORIS, SECOND));
    before.told();
    end(before);
  }
  VenueRun after = started();
  EXPECT_EQ(sorted(after.told()), (Lines{canceled(1, ANNA, 2), canceled(3, BORIS, 1)}));
  EXPECT_TRUE(after.shard.rests(2));
  EXPECT_EQ(journaled(dir).back(), CANCELS_THEM);
}

TEST_P(RestartWithOrdersOfConnections, NothingIsLeftToCancelAtTheNextStart)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), limitOrder(2, Side::BUY, 98, 3, ANNA, 0),
        stopOrder(3, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, FIRST)});
  uint64_t state = 0;
  {
    VenueRun second = started();
    second.told();
    state = second.shard.state();
    end(second);
  }
  const FileSet files = dir.files();
  ASSERT_EQ(added(), Lines{CANCELS_THEM});

  VenueRun third = started();
  EXPECT_EQ(third.told(), Lines{});
  EXPECT_EQ(third.shard.state(), state);
  EXPECT_TRUE(third.shard.rests(2));
  end(third);
  EXPECT_EQ(dir.files(), files);
}

TEST_P(RestartWithOrdersOfConnections, NothingIsLeftToCancelAfterACheckpointEither)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), limitOrder(2, Side::BUY, 98, 3, ANNA, 0)});
  uint64_t state = 0;
  {
    VenueRun second = started();
    EXPECT_EQ(second.told(), Lines{canceled(1, ANNA, 2)});
    ASSERT_TRUE(second.shard->checkpointNow());
    state = second.shard.state();
    end(second);
  }
  const FileSet files = dir.files();

  VenueRun third = started();
  EXPECT_EQ(third.told(), Lines{});
  EXPECT_EQ(third.shard.state(), state);
  end(third);
  EXPECT_EQ(dir.files(), files);
}

TEST_P(RestartWithOrdersOfConnections, WithoutThemNothingIsWritten)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, 0),
        stopOrder(2, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, 0),
        quoteOf(11, 12, 95, 1, 105, 1, BORIS, 0)});
  const FileSet files = dir.files();

  VenueRun after = started();
  EXPECT_EQ(after.told(), Lines{});
  end(after);
  EXPECT_EQ(dir.files(), files);
}

// Cancelled, filled, refused, replaced by the next quote, or ended with its
// connection: the journal is full of connections and none has an order.
TEST_P(RestartWithOrdersOfConnections, WhenTheyHaveAllEndedNothingIsWritten)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), cancelOf(1, ANNA),
        limitOrder(2, Side::BUY, 98, 3, ANNA, FIRST), limitOrder(3, Side::SELL, 98, 3, BORIS, SECOND),
        limitOrder(4, Side::BUY, 1000, 1, ANNA, FIRST),
        quoteOf(11, 12, 95, 1, 105, 1, BORIS, FIRST), quoteOf(11, 12, 95, 1, 105, 1, BORIS, 0),
        limitOrder(5, Side::BUY, 97, 1, CLARA, SECOND), MassCancel{CLARA, kDeskSymbol, SECOND},
        limitOrder(6, Side::BUY, 96, 1, ANNA, 0)});
  const FileSet files = dir.files();

  VenueRun after = started();
  EXPECT_EQ(after.told(), Lines{});
  EXPECT_TRUE(after.shard.rests(6));
  EXPECT_TRUE(after.shard.rests(11));
  end(after);
  EXPECT_EQ(dir.files(), files);
}

TEST_P(RestartWithOrdersOfConnections, AVenueThatHasNeverRunWritesNothing)
{
  VenueRun first = started();
  EXPECT_EQ(first.told(), Lines{});
  end(first);
  EXPECT_EQ(journaled(dir), Lines{});
}

// The client turned cancel-on-disconnect off: what it had sent stays, whether
// its connection ends, the venue stops or it crashes.
TEST_P(RestartWithOrdersOfConnections, OrdersTheirConnectionLetGoOfStay)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), limitOrder(2, Side::BUY, 98, 3, BORIS, SECOND),
        stopOrder(3, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, FIRST),
        quoteOf(11, 12, 95, 1, 105, 1, ANNA, FIRST), ReleaseSession{kDeskSymbol, FIRST}});

  VenueRun after = started();
  EXPECT_EQ(after.told(), Lines{canceled(2, BORIS, 3)});
  EXPECT_TRUE(after.shard.rests(1));
  EXPECT_TRUE(after.shard.rests(11));
  EXPECT_TRUE(after.shard.rests(12));
  after.submit(cancelOf(3, ANNA));
  EXPECT_EQ(after.told(), Lines{canceled(3, ANNA, 1)});
}

TEST_P(RestartWithOrdersOfConnections, WhenAllAreLetGoOfNothingIsWritten)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST),
        stopOrder(3, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, FIRST),
        ReleaseSession{kDeskSymbol, FIRST}});
  const FileSet files = dir.files();

  VenueRun after = started();
  EXPECT_EQ(after.told(), Lines{});
  EXPECT_TRUE(after.shard.rests(1));
  end(after);
  EXPECT_EQ(dir.files(), files);
}

TEST_P(RestartWithOrdersOfConnections, ACheckpointKnowsWhichWereLetGoOf)
{
  for (const bool letGoFirst : {true, false})
  {
    SCOPED_TRACE(letGoFirst ? "let go, then a checkpoint" : "a checkpoint, then let go");
    const JournalDir files{"disconnect_checkpoint"};
    {
      VenueRun before = startedOn(files);
      before.submit(limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST));
      before.submit(stopOrder(3, OrderType::STOP_LIMIT, Side::SELL, 90, 89, 1, ANNA, FIRST));
      before.submit(limitOrder(4, Side::BUY, 98, 3, BORIS, SECOND));
      if (letGoFirst)
      {
        before.submit(ReleaseSession{kDeskSymbol, FIRST});
      }
      ASSERT_TRUE(before.shard->checkpointNow());
      if (!letGoFirst)
      {
        before.submit(ReleaseSession{kDeskSymbol, FIRST});
      }
      before.told();
      end(before);
    }
    VenueRun after = startedOn(files);
    EXPECT_EQ(after.told(), Lines{canceled(4, BORIS, 3)});
    EXPECT_TRUE(after.shard.rests(1));
    after.submit(cancelOf(3, ANNA));
    EXPECT_EQ(after.told(), Lines{canceled(3, ANNA, 1)});
  }
}

// On, off and on again, with an order sent each time. The end of the
// connection and a restart must not differ in what they take.
TEST_P(RestartWithOrdersOfConnections, ARestartTakesWhatTheEndOfTheConnectionWould)
{
  const auto send = [](VenueRun& r)
  {
    r.submit(limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST));
    r.submit(ReleaseSession{kDeskSymbol, FIRST});
    r.submit(limitOrder(2, Side::BUY, 98, 3, ANNA, 0));
    r.submit(limitOrder(3, Side::BUY, 97, 4, ANNA, FIRST));
    r.told();
  };
  {
    VenueRun before = started();
    send(before);
    end(before);
  }
  VenueRun after = started();
  const Lines byRestart = after.told();
  EXPECT_EQ(byRestart, Lines{canceled(3, ANNA, 4)});
  EXPECT_TRUE(after.shard.rests(1));
  EXPECT_TRUE(after.shard.rests(2));

  const JournalDir other{"disconnect_no_restart"};
  VenueRun straight = startedOn(other);
  send(straight);
  straight.submit(MassCancel{ANNA, kDeskSymbol, FIRST});
  EXPECT_EQ(straight.told(), byRestart);
  EXPECT_TRUE(straight.shard.rests(1));
  EXPECT_TRUE(straight.shard.rests(2));
}

// The numbers of connections begin anew with every start.
TEST_P(RestartWithOrdersOfConnections, AnOrderOfANewConnectionWithAnOldNumberIsItsOwn)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST), limitOrder(2, Side::BUY, 98, 3, ANNA, 0)});

  VenueRun after = started();
  after.submit(limitOrder(3, Side::BUY, 97, 1, ANNA, FIRST));
  EXPECT_EQ(after.told(), (Lines{canceled(1, ANNA, 2), accepted(3, ANNA, 1, 97)}));
  EXPECT_TRUE(after.shard.rests(3));
  after.submit(MassCancel{ANNA, kDeskSymbol, FIRST});
  EXPECT_EQ(after.told(), Lines{canceled(3, ANNA, 1)});
  EXPECT_TRUE(after.shard.rests(2));
}

TEST_P(RestartWithOrdersOfConnections, TheirIdsCanBeUsedAgain)
{
  past({limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST)});

  VenueRun after = started();
  after.submit(limitOrder(1, Side::BUY, 97, 1, BORIS, 0));
  EXPECT_EQ(after.told(), (Lines{canceled(1, ANNA, 2), accepted(1, BORIS, 1, 97)}));
}

// ---- a shard that is stepped ------------------------------------------------

class SteppedRestart : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    VenueRun before(dir, Journal::Sync::Off, false);
    before.submit(limitOrder(1, Side::BUY, 99, 2, ANNA, FIRST));
    before.submit(limitOrder(2, Side::BUY, 98, 3, ANNA, 0));
    before.told();
  }

  JournalDir dir{"disconnect_restart_stepped"};
};

TEST_F(SteppedRestart, TheFirstStepCancelsThem)
{
  VenueRun after(dir, Journal::Sync::Off, false);
  after.shard->pollOnce();
  EXPECT_FALSE(after.shard.rests(1));
  EXPECT_TRUE(after.shard.rests(2));
  EXPECT_EQ(journaled(dir), (Lines{"A: order 1 on 1", "-: order 2 on 1", CANCELS_THEM}));
}

TEST_F(SteppedRestart, ACrashBeforeTheFirstStepLeavesItToTheNextStart)
{
  FileSet crashed;
  {
    VenueRun after(dir, Journal::Sync::Off, false);
    crashed = dir.files();
  }
  dir.put(crashed);

  VenueRun again(dir, Journal::Sync::Off, false);
  EXPECT_EQ(again.told(), Lines{canceled(1, ANNA, 2)});
  EXPECT_EQ(journaled(dir), (Lines{"A: order 1 on 1", "-: order 2 on 1", CANCELS_THEM}));
}

}  // namespace
