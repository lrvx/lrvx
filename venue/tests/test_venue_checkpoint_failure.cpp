/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A checkpoint that cannot be made: the next segment cannot be opened, the
 * snapshot cannot be made durable, the hook throws. It costs a checkpoint, not
 * the shard and not a command. Only the segment it leaves has to be durable.
 */

#include "support/failing_files.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

using Sync = Journal::Sync;

enum class Obstacle
{
  Directory,      // something else has the segment's name
  NoDescriptors,  // nothing can be opened
  FullDisk,       // the segment is created and cannot be written
};

class VenueBlockedCheckpoint : public ::testing::TestWithParam<std::tuple<Obstacle, Sync>>
{
};

INSTANTIATE_TEST_SUITE_P(
    EveryObstacleAndMode, VenueBlockedCheckpoint,
    ::testing::Combine(::testing::Values(Obstacle::Directory, Obstacle::NoDescriptors,
                                         Obstacle::FullDisk),
                       everySync()),
    [](const auto& info)
    {
      const Obstacle o = std::get<0>(info.param);
      return std::string(o == Obstacle::Directory       ? "Directory"
                         : o == Obstacle::NoDescriptors ? "NoDescriptors"
                                                        : "FullDisk") +
             nameOf(std::get<1>(info.param));
    });

namespace
{

// checkpointNow() with the obstacle in its way, and out of it again after.
bool checkpointAgainst(Obstacle obstacle, const JournalDir& dir, ShardOn<HookedBook>& shard,
                       Hooks& hooks, OrderId id)
{
  if (obstacle == Obstacle::Directory)
  {
    const std::string segment = dir.path(JournalDir::segmentName(dir.nextTs()));
    std::filesystem::create_directory(segment);
    const bool made = shard->checkpointNow();
    std::filesystem::remove_all(segment);
    return made;
  }
  if (obstacle == Obstacle::NoDescriptors)
  {
    const NoMoreDescriptors none;
    return shard->checkpointNow();
  }
  // The disk has to fill up between the record the checkpoint comes on and the
  // segment it opens. An order that expires on that record leaves the book
  // there.
  NewOrder expiring = restingOrder(id);
  expiring.tif = TimeInForce::GTD;
  expiring.expiryNs = SeqNanos::fromRaw(dir.nextTs() + JournalDir::kTick);
  EXPECT_TRUE(shard.send(InboundCommand{expiring}));
  EXPECT_EQ(shard.reports.accepted.erase(id), 1u);
  auto full = std::make_shared<std::unique_ptr<FileSizeCap>>();
  hooks.onCancel = [full]
  {
    if (*full == nullptr)
    {
      *full = std::make_unique<FileSizeCap>(0);
    }
  };
  const bool made = shard->checkpointNow();
  EXPECT_NE(*full, nullptr) << "the test did not fill the disk";
  full->reset();
  hooks.onCancel = nullptr;
  return made;
}

}  // namespace

TEST_P(VenueBlockedCheckpoint, LeavesTheShardOnItsSegment)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      [param = GetParam()]
      {
        const auto [obstacle, sync] = param;
        JournalDir dir("blocked");
        JournalDir otherDir("blocked_other");
        CheckpointLane lane;
        auto hooks = std::make_shared<Hooks>();
        ShardOn<HookedBook> shard(dir, sync, false, keepEverything(), HookedBook{hooks});
        ShardOn<> other(otherDir, sync);
        shard->setCheckpointLane(&lane);
        other->setCheckpointLane(&lane);
        shard->start();
        other->start();
        ASSERT_TRUE(shard.send(order(1)));
        ASSERT_TRUE(shard.send(ladder(1000)));

        for (OrderId round = 0; round < 3; ++round)
        {
          SCOPED_TRACE("attempt " + std::to_string(round));
          const int64_t boundary =
              dir.nextTs() + (obstacle == Obstacle::FullDisk ? JournalDir::kTick : 0);
          const CapturedStderr err;
          const bool made = checkpointAgainst(obstacle, dir, shard, *hooks, 400 + round);
          const std::string said = CapturedStderr::take();
          ASSERT_FALSE(made);
          ASSERT_EQ(shard->checkpointPublishFailures(), round + 1);
          ASSERT_EQ(shard->checkpointsTaken(), 0u);
          ASSERT_FALSE(shard->failed());
          if (obstacle != Obstacle::FullDisk)  // under it the warning itself is refused
          {
            EXPECT_TRUE(aLineHas(said, {"WARN", std::to_string(boundary)})) << said;
          }
          ASSERT_EQ(dir.files().size(), 1u) << "a checkpoint that was not made left files";

          ASSERT_FALSE(lane.busy()) << "the lane is held for ever";
          ASSERT_TRUE(other.send(order(1 + round)));
          ASSERT_TRUE(other->checkpointNow());

          ASSERT_TRUE(shard.send(order(10 + round)));
          ASSERT_EQ(shard.reports.accepted.count(10 + round), 1u);
        }

        // A crash at this point: everything is in the one file there is.
        {
          JournalDir crashed("blocked_crash");
          crashed.put(dir.files());
          ShardOn<> restarted(crashed, sync);
          restarted->start();
          ASSERT_EQ(restarted.state(), shard.state());
          ASSERT_NO_FATAL_FAILURE(expectHasAllReportedBy(restarted, shard));
        }

        const std::string segment = JournalDir::segmentName(dir.nextTs());
        ASSERT_TRUE(shard->checkpointNow()) << "the way is free and still no checkpoint";
        ASSERT_EQ(shard->checkpointsTaken(), 1u);
        ASSERT_TRUE(shard.send(order(20)));
        ASSERT_EQ(dir.commandsIn(segment).size(), 1u);
        shard->stop();
        ASSERT_FALSE(shard->failed());
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, segment, shard));
      });
}

class VenueBlockedAutomaticCheckpoint : public ::testing::TestWithParam<Sync>
{
};
INSTANTIATE_TEST_SUITE_P(EveryMode, VenueBlockedAutomaticCheckpoint, everySync(), syncName);

// Nobody asked for this one by name: the segment grew past its limit. The
// reason it was wanted is still there, so the next sweep asks again.
TEST_P(VenueBlockedAutomaticCheckpoint, IsAskedForAgainAfterAsManyRecordsMore)
{
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("blocked_sweep");
        CheckpointConfig every3 = keepEverything();
        every3.maxSegmentRecords = 3;
        ShardOn<> shard(dir, sync, false, every3);
        shard->start();
        for (OrderId id = 1; id <= 3; ++id)
        {
          ASSERT_TRUE(shard.send(order(id)));
        }
        const std::string blocked = dir.path(JournalDir::segmentName(dir.nextTs()));
        std::filesystem::create_directory(blocked);
        ASSERT_TRUE(shard->sweepOnce());
        shard->flush();
        std::filesystem::remove_all(blocked);
        ASSERT_FALSE(shard->failed());
        ASSERT_EQ(shard->checkpointPublishFailures(), 1u);

        // Not by the next sweep: a full disk would pause matching for a
        // snapshot at every one.
        OrderId id = 4;
        for (; shard->journaled() < shard->effectiveMaxSegmentRecords(); ++id)
        {
          EXPECT_FALSE(shard->sweepOnce()) << "order " << id;
          ASSERT_TRUE(shard.send(order(id)));
        }
        ASSERT_EQ(id, 7u);
        ASSERT_TRUE(shard->sweepOnce());
        shard->flush();
        ASSERT_TRUE(shard.send(order(id)));
        shard->stop();
        ASSERT_EQ(shard->checkpointsTaken(), 1u);
        ShardOn<> again(dir, sync);
        again->start();
        EXPECT_EQ(again.state(), shard.state());
        EXPECT_GT(again->recoveredFromSnapshotRecords(), 0u);
      });
}

// The segment that could not be left holds three orders and a tick, and the
// next attempt is three orders away.
TEST_P(VenueBlockedAutomaticCheckpoint, IsAskedForAgainAfterAsManyBytesMore)
{
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("blocked_bytes");
        CheckpointConfig every3 = keepEverything();
        every3.maxSegmentBytes = 3 * recordSize(order(1));
        ShardOn<> shard(dir, sync, false, every3);
        shard->start();
        for (OrderId id = 1; id <= 3; ++id)
        {
          ASSERT_TRUE(shard.send(order(id)));
        }
        const std::string blocked = dir.path(JournalDir::segmentName(dir.nextTs()));
        std::filesystem::create_directory(blocked);
        ASSERT_TRUE(shard->sweepOnce());
        shard->flush();
        std::filesystem::remove_all(blocked);
        ASSERT_EQ(shard->checkpointPublishFailures(), 1u);
        for (OrderId id = 4; id <= 6; ++id)
        {
          EXPECT_FALSE(shard->sweepOnce()) << "order " << id;
          ASSERT_TRUE(shard.send(order(id)));
        }
        EXPECT_TRUE(shard->sweepOnce());
        shard->stop();
        EXPECT_EQ(shard->checkpointsTaken(), 1u);
      });
}

// The threshold a failure moved belongs to the segment it happened in.
TEST_P(VenueBlockedAutomaticCheckpoint, OnceMadeStartsTheNextSegmentOnAWholeThreshold)
{
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("blocked_threshold");
        CheckpointConfig every3 = keepEverything();
        every3.maxSegmentRecords = 3;
        every3.maxSegmentBytes = 1000;
        ShardOn<> shard(dir, sync, false, every3);
        shard->start();
        for (OrderId id = 1; id <= 3; ++id)
        {
          ASSERT_TRUE(shard.send(order(id)));
        }
        const std::string blocked = dir.path(JournalDir::segmentName(dir.nextTs()));
        std::filesystem::create_directory(blocked);
        ASSERT_TRUE(shard->sweepOnce());
        shard->flush();
        std::filesystem::remove_all(blocked);
        ASSERT_EQ(shard->checkpointPublishFailures(), 1u);
        ASSERT_GT(shard->effectiveMaxSegmentRecords(), 3u);
        ASSERT_GT(shard->effectiveMaxSegmentBytes(), 1000u);
        ASSERT_TRUE(shard->checkpointNow());
        EXPECT_EQ(shard->effectiveMaxSegmentRecords(), 3u);
        EXPECT_EQ(shard->effectiveMaxSegmentBytes(), 1000u);
        shard->stop();
      });
}

TEST(VenueCheckpoint, ThatCannotOpenItsSegmentLeavesTheShardsOwnThreadRunning)
{
  withTimeLimit(
      []
      {
        JournalDir dir("blocked_threads");
        ShardOn<> shard(dir, Sync::Off, true);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        const std::string blocked = dir.path(JournalDir::segmentName(dir.nextTs()));
        std::filesystem::create_directory(blocked);
        EXPECT_FALSE(shard->checkpointNow());
        std::filesystem::remove_all(blocked);
        EXPECT_FALSE(shard->failed());
        ASSERT_TRUE(shard.send(order(2)));
        EXPECT_TRUE(shard->checkpointNow());
        ASSERT_TRUE(shard.send(order(3)));
        shard->stop();
        EXPECT_EQ(shard.reports.accepted, (std::set<OrderId>{1, 2, 3}));
        ShardOn<> again(dir);
        again->start();
        EXPECT_EQ(again.state(), shard.state());
      });
}

// The snapshot is written and is not on the disk for certain. Published, it
// would take the place of a history that is.
TEST(VenueCheckpoint, WhoseSnapshotCannotBeSyncedIsNotPublished)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      []
      {
        JournalDir dir("snapshot_sync");
        CheckpointLane lane;
        auto hooks = std::make_shared<Hooks>();
        ShardOn<HookedBook> shard(dir, Sync::Off, false, keepEverything(), HookedBook{hooks});
        shard->setCheckpointLane(&lane);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        ASSERT_TRUE(shard.send(ladder(1000)));

        const std::string snapshot = JournalDir::snapshotName(dir.nextTs());
        const std::string staged = dir.path(snapshot + ".tmp");
        auto bad = std::make_shared<std::unique_ptr<UnsyncableFile>>();
        hooks->onWalk = [bad, staged]
        {
          if (*bad == nullptr && std::filesystem::exists(staged))
          {
            *bad = std::make_unique<UnsyncableFile>(staged);
          }
        };
        const CapturedStderr err;
        const bool made = shard->checkpointNow();
        const std::string said = CapturedStderr::take();
        hooks->onWalk = nullptr;
        ASSERT_NE(*bad, nullptr) << "the snapshot was not staged where the test looked";
        bad->reset();
        EXPECT_FALSE(made);
        EXPECT_FALSE(std::filesystem::exists(dir.path(snapshot)));
        EXPECT_EQ(shard->checkpointPublishFailures(), 1u);
        EXPECT_EQ(shard->checkpointsTaken(), 0u);
        EXPECT_TRUE(aLineHas(said, {"WARN", snapshot})) << said;
        EXPECT_FALSE(shard->failed());
        EXPECT_FALSE(lane.busy());

        ASSERT_TRUE(shard.send(order(2)));
        EXPECT_TRUE(shard->checkpointNow());
        ASSERT_TRUE(shard.send(order(3)));
        shard->stop();
        ShardOn<> again(dir);
        again->start();
        EXPECT_EQ(again.state(), shard.state());
        ASSERT_NO_FATAL_FAILURE(expectHasAllReportedBy(again, shard));
      });
}

// Something else has the snapshot's name, so the file that was written cannot
// take it.
TEST(VenueCheckpoint, WhoseSnapshotCannotBeRenamedIsNotCounted)
{
  withTimeLimit(
      []
      {
        JournalDir dir("snapshot_name");
        ShardOn<> shard(dir);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        const std::string snapshot = JournalDir::snapshotName(dir.nextTs());
        std::filesystem::create_directories(dir.path(snapshot) + "/not empty");
        const CapturedStderr err;
        const bool made = shard->checkpointNow();
        const std::string said = CapturedStderr::take();
        EXPECT_FALSE(made);
        EXPECT_EQ(shard->checkpointsTaken(), 0u);
        EXPECT_EQ(shard->checkpointPublishFailures(), 1u);
        EXPECT_TRUE(aLineHas(said, {"WARN", snapshot})) << said;
        EXPECT_FALSE(std::filesystem::exists(dir.path(snapshot + ".tmp"))) << "it is left behind";
        EXPECT_FALSE(shard->failed());
        std::filesystem::remove_all(dir.path(snapshot));

        ASSERT_TRUE(shard.send(order(2)));
        const std::string segment = JournalDir::segmentName(dir.nextTs());
        ASSERT_TRUE(shard->checkpointNow());
        EXPECT_EQ(shard->checkpointsTaken(), 1u);
        shard->stop();
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Off, segment, shard));
      });
}

// The state is copied on the shard's own thread, and whatever comes out of
// that must not end it.
TEST(VenueCheckpoint, WhoseCopyOfTheStateThrowsLeavesTheShardOnItsSegment)
{
  const std::function<void()> throws[] = {[]
                                          { throw std::runtime_error("no memory for the copy"); },
                                          []
                                          { throw 7; }};
  for (const auto& thrown : throws)
  {
    for (const bool ownThreads : {false, true})
    {
      withTimeLimit(
          [thrown, ownThreads]
          {
            SCOPED_TRACE(ownThreads ? "own threads" : "stepped");
            JournalDir dir("copy_throws");
            CheckpointLane lane;
            auto hooks = std::make_shared<Hooks>();
            ShardOn<HookedBook> shard(dir, Sync::Off, ownThreads, keepEverything(),
                                      HookedBook{hooks});
            shard->setCheckpointLane(&lane);
            shard->start();
            ASSERT_TRUE(shard.send(order(1)));
            hooks->onWalk = thrown;
            const CapturedStderr err;
            const bool made = shard->checkpointNow();
            const std::string said = CapturedStderr::take();
            hooks->onWalk = nullptr;
            EXPECT_FALSE(made);
            EXPECT_EQ(shard->checkpointPublishFailures(), 1u);
            EXPECT_TRUE(aLineHas(said, {"WARN"})) << said;
            EXPECT_FALSE(shard->failed());
            EXPECT_FALSE(lane.busy());
            EXPECT_EQ(dir.files().size(), 1u);

            ASSERT_TRUE(shard.send(order(2)));
            const std::string segment = JournalDir::segmentName(dir.nextTs());
            ASSERT_TRUE(shard->checkpointNow());
            shard->stop();
            ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Off, segment, shard));
          });
      if (HasFatalFailure())
      {
        return;
      }
    }
  }
}

TEST(VenueCheckpoint, StandsWhenItsHookThrows)
{
  const std::function<void()> throws[] = {[]
                                          { throw std::runtime_error("no room for the sidecar"); },
                                          []
                                          { throw 7; }};
  for (const auto& hook : throws)
  {
    for (const Sync sync : {Sync::Off, Sync::Group})
    {
      withTimeLimit(
          [hook, sync]
          {
            JournalDir dir("hook");
            CheckpointLane lane;
            ShardOn<> shard(dir, sync);
            shard->setCheckpointLane(&lane);
            shard->onCheckpoint([hook](int64_t)
                                { hook(); });
            shard->start();
            ASSERT_TRUE(shard.send(order(1)));
            for (OrderId round = 1; round <= 2; ++round)
            {
              const std::string segment = JournalDir::segmentName(dir.nextTs());
              const CapturedStderr err;
              const bool made = shard->checkpointNow();
              const std::string said = CapturedStderr::take();
              ASSERT_TRUE(made);
              EXPECT_EQ(shard->checkpointsTaken(), round);
              EXPECT_TRUE(aLineHas(said, {"WARN"})) << said;
              EXPECT_FALSE(shard->failed());
              EXPECT_FALSE(lane.busy());
              ASSERT_TRUE(shard.send(order(10 + round)));
              EXPECT_EQ(shard.reports.accepted.count(10 + round), 1u);
              EXPECT_EQ(dir.commandsIn(segment).size(), 1u);
            }
            shard->stop();
            ShardOn<> again(dir, sync);
            again->start();
            EXPECT_GT(again->recoveredFromSnapshotRecords(), 0u);
            EXPECT_EQ(again.state(), shard.state());
          });
      if (HasFatalFailure())
      {
        return;
      }
    }
  }
}

// The records of the segment it is leaving are perhaps not on the disk, and a
// new segment behind them would be a history with a hole. The shard stops
// where it is.
TEST(VenueCheckpoint, WithTheOldSegmentUnsyncableStopsTheShard)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    withTimeLimit(
        [sync]
        {
          SCOPED_TRACE(nameOf(sync));
          JournalDir dir("old_segment");
          CheckpointLane lane;
          ShardOn<> shard(dir, sync);
          shard->setCheckpointLane(&lane);
          shard->start();
          ASSERT_TRUE(shard.send(order(1)));
          ASSERT_TRUE(shard.send(order(2)));
          UnsyncableFile bad(dir.path("shard"));
          EXPECT_FALSE(shard->checkpointNow());
          bad.giveBack();
          EXPECT_TRUE(shard->failed());
          EXPECT_EQ(shard->submit(order(3)), ShardOn<>::Shard::kSubmitRejected);
          EXPECT_EQ(shard->checkpointsTaken(), 0u);
          EXPECT_EQ(dir.files().size(), 1u) << "a segment or a snapshot was made";
          EXPECT_FALSE(lane.busy());
          shard->stop();
          ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, "shard", shard, 3));
        });
  }
}

// Not a failure of the checkpoint but of its shard: destroyed without stop(),
// it still applies what its queue holds, and the checkpoint is a part of that.
TEST(VenueCheckpoint, StillQueuedWhenTheShardIsDestroyedIsMade)
{
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    for (const bool ownThreads : {false, true})
    {
      withTimeLimit(
          [sync, ownThreads]
          {
            SCOPED_TRACE(nameOf(sync));
            SCOPED_TRACE(ownThreads);
            JournalDir dir("destroyed");
            CheckpointConfig afterEveryRecord = keepEverything();
            afterEveryRecord.maxSegmentRecords = 1;
            int hookCalls = 0;
            {
              ShardOn<> shard(dir, sync, ownThreads, afterEveryRecord);
              shard->onCheckpoint([&hookCalls](int64_t)
                                  { ++hookCalls; });
              shard->start();
              ASSERT_TRUE(shard.send(order(1)));
              ASSERT_TRUE(shard->sweepOnce());
            }
            EXPECT_EQ(hookCalls, 1);
            EXPECT_EQ(dir.files().size(), 3u) << "the first file, a segment and its snapshot";

            ShardOn<> again(dir, sync);
            again->start();
            EXPECT_TRUE(again.rests(1));
            EXPECT_GT(again->recoveredFromSnapshotRecords(), 0u);
            again->stop();
          });
    }
  }
}
