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
 * the shard and not a command.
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
          ASSERT_FALSE(shard->sweepOnce()) << "order " << id;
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

// Whether the shard goes on or fails when the segment it is leaving cannot be
// synced is its own choice. What it accepted before that is not to be lost, and
// nobody is to be left waiting.
TEST(VenueCheckpoint, WithTheOldSegmentUnsyncableLosesNothing)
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
          (void)shard->checkpointNow();
          bad.giveBack();
          shard->stop();
          EXPECT_FALSE(lane.busy());
          ShardOn<> again(dir, sync);
          again->start();
          ASSERT_NO_FATAL_FAILURE(expectHasAllReportedBy(again, shard));
        });
  }
}
