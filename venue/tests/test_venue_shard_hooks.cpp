/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a shard tells whoever keeps files next to its journal: onRecovered once
 * in start(), onStopped once at the end of a clean stop(), each with the
 * timestamp of the last record in the journal. The two being equal is how such
 * a file knows that it belongs to the journal it is found with.
 */
#include "support/failing_files.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

struct Calls
{
  std::vector<int64_t> recovered;
  std::vector<int64_t> stopped;
};

using Told = std::vector<int64_t>;

template <class ShardT>
void listen(ShardT& shard, Calls& calls)
{
  shard->onRecovered([&](int64_t ts)
                     { calls.recovered.push_back(ts); });
  shard->onStopped([&](int64_t ts)
                   { calls.stopped.push_back(ts); });
}

class ShardHooks : public ::testing::TestWithParam<bool>
{
 protected:
  static constexpr Journal::Sync kSync = Journal::Sync::Off;
  bool ownThreads() const { return GetParam(); }

  JournalDir dir{"shard_hooks"};
};

}  // namespace

TEST_P(ShardHooks, AnEmptyJournalHasNoLastTimestamp)
{
  Calls calls;
  ShardOn<> shard(dir, kSync, ownThreads());
  listen(shard, calls);
  shard->start();
  EXPECT_EQ(calls.recovered, Told{0});
  EXPECT_EQ(calls.stopped, Told{});
  shard->stop();
  EXPECT_EQ(calls.recovered, Told{0});
  EXPECT_EQ(calls.stopped, Told{0});
}

TEST_P(ShardHooks, AStopAndTheStartThatFollowsNameTheLastRecord)
{
  int64_t last = 0;
  for (OrderId run = 0; run < 3; ++run)
  {
    Calls calls;
    ShardOn<> shard(dir, kSync, ownThreads());
    listen(shard, calls);
    shard->start();
    EXPECT_EQ(calls.recovered, Told{last}) << "run " << run;
    for (OrderId id = 1; id <= 4; ++id)
    {
      ASSERT_TRUE(shard.send(order(10 * run + id)));
    }
    shard->stop();
    last = dir.commandsIn("shard").back().first;
    EXPECT_EQ(calls.stopped, Told{last}) << "run " << run;
  }
}

TEST_P(ShardHooks, ARunWithoutCommandsKeepsTheTimestamp)
{
  Calls first;
  {
    ShardOn<> shard(dir, kSync, ownThreads());
    listen(shard, first);
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    shard->stop();
  }
  ASSERT_EQ(first.stopped.size(), 1u);
  for (int run = 0; run < 2; ++run)
  {
    Calls calls;
    ShardOn<> shard(dir, kSync, ownThreads());
    listen(shard, calls);
    shard->start();
    shard->stop();
    EXPECT_EQ(calls.recovered, first.stopped);
    EXPECT_EQ(calls.stopped, first.stopped);
  }
}

// The live segment is empty then, and the last record is in the one before it.
TEST_P(ShardHooks, ACheckpointRightBeforeTheStopDoesNotHideTheLastRecord)
{
  Calls first;
  {
    ShardOn<> shard(dir, kSync, ownThreads());
    listen(shard, first);
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    ASSERT_TRUE(shard->checkpointNow());
    ASSERT_TRUE(shard.send(order(2)));
    ASSERT_TRUE(shard->checkpointNow());
    shard->stop();
  }
  int64_t last = 0;
  for (const auto& [name, bytes] : dir.files())
  {
    if (name.rfind("shard.snapshot", 0) != 0 && !bytes.empty())
    {
      last = std::max(last, dir.commandsIn(name).back().first);
    }
  }
  ASSERT_GT(last, 0);
  EXPECT_EQ(first.stopped, Told{last});

  Calls second;
  ShardOn<> shard(dir, kSync, ownThreads());
  listen(shard, second);
  shard->start();
  EXPECT_EQ(second.recovered, first.stopped);
}

// The files that follow a journal ask for this in their hook.
TEST_P(ShardHooks, AStartKnowsWhetherItGaveUpHistory)
{
  int64_t first = 0;
  int64_t second = 0;
  {
    ShardOn<> shard(dir, kSync, ownThreads());
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    first = dir.nextTs();
    ASSERT_TRUE(shard->checkpointNow());
    ASSERT_TRUE(shard.send(order(2)));
    ASSERT_TRUE(shard.send(order(3)));
    second = dir.nextTs();
    ASSERT_TRUE(shard->checkpointNow());
    ASSERT_TRUE(shard.send(order(4)));
    ASSERT_TRUE(shard.send(order(5)));
    shard->stop();
  }
  const FileSet whole = dir.files();
  const std::string earlier = JournalDir::segmentName(first);
  const std::string live = JournalDir::segmentName(second);
  ASSERT_EQ(whole.count(earlier), 1u);
  ASSERT_EQ(whole.count(live), 1u);
  // Without the newest snapshot both segments are replayed.
  FileSet fromTheEarlier = whole;
  fromTheEarlier.erase(JournalDir::snapshotName(second));
  FileSet damagedSnapshot = whole;
  std::string& snapshot = damagedSnapshot.at(JournalDir::snapshotName(second));
  snapshot = flipped(snapshot, Journal::kHeaderSize + 4);

  const auto gaveUp = [&](FileSet files, const std::string& name, const std::string& bytes)
  {
    files[name] = bytes;
    if (bytes.empty())
    {
      files.erase(name);
    }
    dir.put(files);
    ShardOn<> shard(dir, kSync, ownThreads());
    shard->allowDamagedHistory(true);
    std::vector<bool> told;
    shard->onRecovered([&](int64_t)
                       { told.push_back(shard->historyDropped()); });
    CapturedStderr quiet;
    shard->start();
    return told;
  };
  const size_t inTheFirstRecord = Journal::kHeaderSize + 4;
  const std::vector<bool> yes{true};
  const std::vector<bool> no{false};
  const std::string& liveBytes = whole.at(live);
  const std::string& earlierBytes = whole.at(earlier);
  EXPECT_EQ(gaveUp(whole, live, liveBytes), no);
  EXPECT_EQ(gaveUp(fromTheEarlier, live, liveBytes), no);
  EXPECT_EQ(gaveUp(whole, live, liveBytes.substr(0, liveBytes.size() - 3)), no)
      << "the last write of a crash, which nobody was told about";
  EXPECT_EQ(gaveUp(whole, live, flipped(liveBytes, inTheFirstRecord)), yes);
  EXPECT_EQ(gaveUp(fromTheEarlier, earlier, flipped(earlierBytes, inTheFirstRecord)), yes);
  EXPECT_EQ(gaveUp(fromTheEarlier, earlier, earlierBytes.substr(0, earlierBytes.size() - 3)), yes);
  EXPECT_EQ(gaveUp(fromTheEarlier, earlier, ""), yes) << "the segment is missing";
  EXPECT_EQ(gaveUp(damagedSnapshot, live, ""), yes) << "the segment the snapshot began is missing";
}

TEST_P(ShardHooks, RecoveryIsOverAndNothingIsServedYetWhenItIsReported)
{
  uint64_t state = 0;
  {
    ShardOn<> shard(dir, kSync, ownThreads());
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    state = shard.state();
    shard->stop();
  }
  ShardOn<> shard(dir, kSync, ownThreads());
  int calls = 0;
  shard->onRecovered(
      [&](int64_t)
      {
        ++calls;
        EXPECT_FALSE(shard->ready());
        EXPECT_EQ(shard.state(), state);
        EXPECT_EQ(shard.reports.events, 0u);
      });
  shard->start();
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(shard->ready());
}

TEST_P(ShardHooks, EveryReportIsOutWhenTheStopIsReported)
{
  ShardOn<> shard(dir, kSync, ownThreads());
  uint64_t events = 0;
  size_t records = 0;
  shard->onStopped(
      [&](int64_t)
      {
        events = shard.reports.events;
        records = dir.commandsIn("shard").size();
      });
  shard->start();
  for (OrderId id = 1; id <= 50; ++id)
  {
    ASSERT_GE(shard->submit(order(id)), 0);
  }
  shard->stop();
  EXPECT_EQ(shard.reports.accepted.size(), 50u);
  EXPECT_EQ(events, shard.reports.events);
  EXPECT_EQ(records, 50u);
}

TEST_P(ShardHooks, ASecondStopIsNotReported)
{
  Calls calls;
  ShardOn<> shard(dir, kSync, ownThreads());
  listen(shard, calls);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  shard->stop();
  shard->stop();
  EXPECT_EQ(calls.stopped.size(), 1u);
}

TEST_P(ShardHooks, AStopWithoutAStartIsNotReported)
{
  Calls calls;
  ShardOn<> shard(dir, kSync, ownThreads());
  listen(shard, calls);
  shard->stop();
  EXPECT_EQ(calls.recovered, Told{});
  EXPECT_EQ(calls.stopped, Told{});
}

TEST_P(ShardHooks, AShardThatDidNotStartReportsNothing)
{
  {
    ShardOn<> shard(dir, kSync, ownThreads());
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    ASSERT_TRUE(shard.send(order(2)));
    shard->stop();
  }
  dir.write("shard", flipped(dir.read("shard"), Journal::kHeaderSize + 4));

  Calls calls;
  ShardOn<> shard(dir, kSync, ownThreads());
  listen(shard, calls);
  EXPECT_THROW(shard->start(), JournalDamageError);
  shard->stop();
  EXPECT_EQ(calls.recovered, Told{});
  EXPECT_EQ(calls.stopped, Told{});
}

TEST_P(ShardHooks, AFailedShardDoesNotReportAStop)
{
  auto hooks = std::make_shared<Hooks>();
  hooks->refuses = 2;
  Calls calls;
  ShardOn<HookedBook> shard(dir, kSync, ownThreads(), keepEverything(), HookedBook(hooks));
  listen(shard, calls);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  {
    CapturedStderr quiet;
    shard.send(order(2));
  }
  ASSERT_TRUE(shard->failed());
  shard->stop();
  EXPECT_EQ(calls.recovered, Told{0});
  EXPECT_EQ(calls.stopped, Told{});
}

TEST_P(ShardHooks, AStopThatCannotWriteTheJournalOutIsNotReported)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  Calls calls;
  ShardOn<> shard(dir, Journal::Sync::Group, ownThreads());
  listen(shard, calls);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  {
    UnsyncableFile broken(dir.base());
    CapturedStderr quiet;
    shard->stop();
  }
  ASSERT_TRUE(shard->failed());
  EXPECT_EQ(calls.stopped, Told{});
}

TEST_P(ShardHooks, AnExceptionFromAHookIsAWarningAndNoFailure)
{
  ShardOn<> shard(dir, kSync, ownThreads());
  shard->onRecovered([](int64_t)
                     { throw std::runtime_error("no room for the first"); });
  shard->onStopped([](int64_t)
                   { throw std::runtime_error("no room for the second"); });
  std::string err;
  ASSERT_TRUE(startsWith(shard, err));
  EXPECT_TRUE(aLineHas(err, {"WARN", "no room for the first"})) << err;
  EXPECT_TRUE(shard.send(order(1)));
  EXPECT_EQ(shard.reports.accepted.size(), 1u);
  {
    CapturedStderr captured;
    EXPECT_NO_THROW(shard->stop());
    err = captured.take();
  }
  EXPECT_TRUE(aLineHas(err, {"WARN", "no room for the second"})) << err;
  EXPECT_FALSE(shard->failed());
}

TEST_P(ShardHooks, SomethingThatIsNoExceptionTypeIsCaughtToo)
{
  ShardOn<> shard(dir, kSync, ownThreads());
  shard->onRecovered([](int64_t)
                     { throw 1; });
  shard->onStopped([](int64_t)
                   { throw 2; });
  CapturedStderr captured;
  EXPECT_NO_THROW(shard->start());
  EXPECT_TRUE(shard->ready());
  EXPECT_NO_THROW(shard->stop());
  EXPECT_FALSE(shard->failed());
  EXPECT_TRUE(aLineHas(captured.take(), {"WARN"}));
}

TEST_P(ShardHooks, TheCheckpointHookStillRunsAtACheckpoint)
{
  Calls calls;
  Told checkpoints;
  ShardOn<> shard(dir, kSync, ownThreads());
  listen(shard, calls);
  shard->onCheckpoint([&](int64_t ts)
                      { checkpoints.push_back(ts); });
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  EXPECT_EQ(checkpoints, Told{});
  const int64_t boundary = dir.nextTs();
  ASSERT_TRUE(shard->checkpointNow());
  EXPECT_EQ(checkpoints, Told{boundary});
  shard->stop();
  EXPECT_EQ(checkpoints, Told{boundary}) << "a stop is no checkpoint";
}

INSTANTIATE_TEST_SUITE_P(Threads, ShardHooks, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& p)
                         { return p.param ? "OwnThreads" : "Stepped"; });
