/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A journal and its shard when the disk refuses: a write that fails leaves no
 * trace in the file, a command that was not written is not applied and not
 * reported, and a shard that has failed takes no checkpoint.
 */

#include "lrvx/util/file_io.h"
#include "support/failing_files.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifndef _WIN32
#include <pthread.h>
#endif

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

using Sync = Journal::Sync;
using Tail = Journal::Tail;
using OpenMode = Journal::OpenMode;

std::vector<InboundCommand> recordKinds() { return {order(77), timeTick(), ladder(7000)}; }

}  // namespace

// ---- the journal -------------------------------------------------------------

class VenueJournalRefusedWrite : public ::testing::TestWithParam<std::tuple<Sync, OpenMode>>
{
};

INSTANTIATE_TEST_SUITE_P(EveryMode, VenueJournalRefusedWrite,
                         ::testing::Combine(everySync(), ::testing::Values(OpenMode::Truncate,
                                                                           OpenMode::Append)),
                         [](const auto& info)
                         {
                           return std::string(nameOf(std::get<0>(info.param))) +
                                  (std::get<1>(info.param) == OpenMode::Truncate ? "New" : "Continued");
                         });

// One journal all the way through, refused at every length of every kind of
// record, with a record that fits after each refusal.
TEST_P(VenueJournalRefusedWrite, LeavesTheFileAsItWasAndTheNextOneGoesThrough)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  const auto [sync, mode] = GetParam();
  JournalDir dir("refused");
  if (mode == OpenMode::Append)
  {
    Journal earlier(dir.path("log"));
    earlier.append(order(1), 1);
  }
  Journal j(dir.path("log"), sync, mode);
  // macOS does not hold the first write to a file opened for appending to the
  // limit, so there is always one before it is set.
  j.append(ladder(100), 2);
  std::vector<int64_t> stamps = mode == OpenMode::Append ? std::vector<int64_t>{1, 2}
                                                         : std::vector<int64_t>{2};
  int64_t ts = 2;
  for (const InboundCommand& cmd : recordKinds())
  {
    for (size_t fits = 0; fits < recordSize(cmd); ++fits)
    {
      SCOPED_TRACE(std::to_string(fits) + " of " + std::to_string(recordSize(cmd)) + " bytes fit");
      const std::string before = dir.read("log");
      bool threw = false;
      bool threwAgain = false;
      {
        const FileSizeCap full(before.size() + fits);
        try
        {
          j.append(cmd, 1'000'000);
        }
        catch (const std::runtime_error&)
        {
          threw = true;
        }
        try
        {
          j.append(cmd, 1'000'001);
        }
        catch (const std::runtime_error&)
        {
          threwAgain = true;
        }
      }
      ASSERT_TRUE(threw);
      ASSERT_TRUE(threwAgain);
      ASSERT_EQ(dir.read("log"), before) << "part of a refused record stayed in the file";
      ASSERT_NO_THROW(j.append(cmd, ++ts));
      stamps.push_back(ts);
    }
  }
  const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
  EXPECT_EQ(r.tail, Tail::Intact);
  std::vector<int64_t> read;
  for (const auto& [t, cmd] : r.records)
  {
    read.push_back(t);
  }
  EXPECT_EQ(read, stamps);
}

TEST(VenueJournalRefused, WriteAfterMovingToAnotherFileLeavesThatOneAsItWas)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  for (const OpenMode mode : {OpenMode::Truncate, OpenMode::Append})
  {
    JournalDir dir("refused_next");
    {
      Journal earlier(dir.path("next"));
      earlier.append(order(1), 1);
      earlier.append(order(2), 2);
    }
    Journal j(dir.path("log"));
    for (int64_t ts = 1; ts < 6; ++ts)
    {
      j.append(order(9), ts);
    }
    j.reopen(dir.path("next"), mode);
    j.append(timeTick(), 3);
    const std::string before = dir.read("next");
    {
      const FileSizeCap full(before.size() + 20);
      EXPECT_THROW(j.append(order(3), 4), std::runtime_error);
    }
    ASSERT_EQ(dir.read("next"), before);
    j.append(order(4), 5);
    const Journal::LoadReport r = Journal::loadReported(dir.path("next"));
    EXPECT_EQ(r.tail, Tail::Intact);
    EXPECT_EQ(r.records.size(), mode == OpenMode::Append ? 4u : 2u);
  }
}

#ifndef _WIN32
namespace
{
volatile std::sig_atomic_t gJournalFd = -1;
volatile std::sig_atomic_t gOtherFd = -1;

// Runs inside the write that hit the limit: from here on the journal's
// descriptor is one that can be neither written nor cut.
void loseTheFile(int) { ::dup2(gOtherFd, gJournalFd); }
}  // namespace
#endif

// Part of the record is in the file and cannot be taken out. Whatever was
// written behind it would never be read, so nothing is. Another file is not
// affected.
TEST(VenueJournalRefused, WriteThatCannotBeUndoneIsTheLastOne)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
#ifndef _WIN32
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("undo");
    Journal j(dir.path("log"), sync);
    j.append(order(1), 1);
    const std::string before = dir.read("log");
    const int fd = descriptorOf(dir.path("log"));
    ASSERT_GE(fd, 0);
    const int file = ::dup(fd);
    const int other = ::open("/dev/null", O_RDONLY);
    gJournalFd = fd;
    gOtherFd = other;
    bool threw = false;
    {
      const FileSizeCap full(before.size() + 30, &loseTheFile);
      try
      {
        j.append(order(2), 2);
      }
      catch (const std::runtime_error&)
      {
        threw = true;
      }
    }
    ::dup2(file, fd);
    ::close(file);
    ::close(other);
    EXPECT_TRUE(threw);
    const std::string stuck = dir.read("log");
    ASSERT_EQ(stuck.size(), before.size() + 30) << "the test did not leave a part of the record";
    for (int64_t ts = 3; ts < 6; ++ts)
    {
      EXPECT_THROW(j.append(order(3), ts), std::runtime_error);
    }
    EXPECT_EQ(dir.read("log"), stuck);
    ASSERT_NO_THROW(j.reopen(dir.path("next"), OpenMode::Truncate));
    EXPECT_NO_THROW(j.append(order(4), 6));
    EXPECT_EQ(dir.commandsIn("next").size(), 1u);
  }
#endif
}

// The pipe is full, so the write waits, and every signal ends the wait with
// nothing written.
TEST(VenueJournalRefused, WriteIsNotOneThatASignalInterrupts)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
#ifndef _WIN32
  int ends[2] = {-1, -1};
  ASSERT_EQ(::pipe(ends), 0);
  struct sigaction handled
  {
  };
  struct sigaction old
  {
  };
  handled.sa_handler = [](int) {};  // and no SA_RESTART
  ASSERT_EQ(::sigaction(SIGUSR1, &handled, &old), 0);
  ::fcntl(ends[1], F_SETFL, O_NONBLOCK);
  const std::string page(4096, 'x');
  while (::write(ends[1], page.data(), page.size()) > 0)
  {
  }
  while (::write(ends[1], page.data(), 1) > 0)
  {
  }
  ::fcntl(ends[1], F_SETFL, 0);

  std::atomic<bool> through{false};
  bool written = false;
  std::thread writer(
      [&]
      {
        written = fileio::writeAll(ends[1], "abc", 3);
        through = true;
      });
  for (int i = 0; i < 20 && !through; ++i)
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ::pthread_kill(writer.native_handle(), SIGUSR1);
  }
  ::fcntl(ends[0], F_SETFL, O_NONBLOCK);
  std::string read;
  std::vector<char> chunk(65536);
  for (bool last = false; !last;)
  {
    last = through;  // asked before the read, so nothing written is missed
    for (ssize_t n = 1; n > 0;)
    {
      n = ::read(ends[0], chunk.data(), chunk.size());
      read.append(chunk.data(), n > 0 ? static_cast<size_t>(n) : 0);
    }
    std::this_thread::yield();
  }
  writer.join();
  ::sigaction(SIGUSR1, &old, nullptr);
  ::close(ends[0]);
  ::close(ends[1]);
  EXPECT_TRUE(written) << "a signal was taken for a refusal";
  EXPECT_EQ(read.substr(read.find_last_of('x') + 1), "abc");
#endif
}

// A pipe cannot be cut.
TEST(VenueJournalRefused, CutIsReported)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  JournalDir dir("refused_cut");
  Journal j(dir.path("log"));
  j.append(order(1), 1);
  const uint64_t one = j.bytes();
  j.append(order(2), 2);
  {
    const UnsyncableFile bad(dir.path("log"));
    EXPECT_THROW(j.cutTo(one), std::runtime_error);
  }
  EXPECT_EQ(dir.commandsIn("log").size(), 2u);
  ASSERT_NO_THROW(j.cutTo(one));
  EXPECT_EQ(dir.commandsIn("log").size(), 1u);
}

TEST(VenueJournalUnsynced, RecordIsARefusedOne)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  JournalDir dir("unsynced_full");
  Journal j(dir.path("log"), Sync::Full);
  j.append(order(1), 1);
  const std::string before = dir.read("log");
  UnsyncableFile bad(dir.path("log"));
  EXPECT_THROW(j.append(order(2), 2), std::runtime_error);
  bad.giveBack();
  // A pipe cannot be cut either, so this journal is over.
  EXPECT_THROW(j.append(order(3), 3), std::runtime_error);
  EXPECT_EQ(dir.read("log"), before);
}

TEST(VenueJournalUnsynced, BatchIsReportedByTheBarrier)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  JournalDir dir("unsynced_group");
  Journal j(dir.path("log"), Sync::Group);
  j.append(order(1), 1);
  ASSERT_NO_THROW(j.sync());
  const uint64_t barriers = j.syncs();
  const UnsyncableFile bad(dir.path("log"));
  ASSERT_NO_THROW(j.append(order(2), 2));
  EXPECT_THROW(j.sync(), std::runtime_error);
  EXPECT_THROW(j.sync(), std::runtime_error) << "the batch is no more durable the second time";
  EXPECT_EQ(j.syncs(), barriers) << "a barrier that failed is counted as taken";
}

TEST(VenueJournalUnsynced, FlushThrowsInEveryMode)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("unsynced_flush");
    Journal j(dir.path("log"), sync);
    j.append(order(1), 1);
    ASSERT_NO_THROW(j.flush());
    const UnsyncableFile bad(dir.path("log"));
    EXPECT_THROW(j.flush(), std::runtime_error);
  }
}

// The directory and the missing parent refuse the open, the full disk refuses
// the first block of a file that was just created.
TEST(VenueJournalReopen, ThatFailsLeavesTheJournalOnItsFile)
{
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("reopen");
    std::filesystem::create_directory(dir.path("directory"));
    Journal j(dir.path("log"), sync);
    j.append(order(1), 1);
    j.append(ladder(100), 2);
    for (const OpenMode mode : {OpenMode::Truncate, OpenMode::Append})
    {
      EXPECT_THROW(j.reopen(dir.path("directory"), mode), std::runtime_error);
      EXPECT_THROW(j.reopen(dir.path("missing") + "/log", mode), std::runtime_error);
    }
    ASSERT_NO_THROW(j.append(order(3), 3));
    EXPECT_EQ(j.count(), 3u) << "the counters are the file's, and the file is the same";
    EXPECT_EQ(j.bytes(), dir.read("log").size());
#ifndef _WIN32
    const int open = openDescriptors();
    bool threw = false;
    {
      const FileSizeCap full(0);
      try
      {
        j.reopen(dir.path("next"), OpenMode::Truncate);
      }
      catch (const std::runtime_error&)
      {
        threw = true;
      }
    }
    EXPECT_TRUE(threw);
    EXPECT_FALSE(std::filesystem::exists(dir.path("next"))) << "half a file was left";
    EXPECT_EQ(openDescriptors(), open) << "and so was its descriptor";
#endif
    ASSERT_NO_THROW(j.append(order(4), 4));
    ASSERT_NO_THROW(j.reopen(dir.path("next"), OpenMode::Truncate));
    ASSERT_NO_THROW(j.append(order(5), 5));

    const Journal::LoadReport old = Journal::loadReported(dir.path("log"));
    EXPECT_EQ(old.tail, Tail::Intact);
    EXPECT_EQ(old.records.size(), 4u);
    EXPECT_EQ(dir.commandsIn("next").size(), 1u);
  }
}

// Nobody can sync the old file once the journal has left it.
TEST(VenueJournalReopen, IsRefusedWhileTheOldFileCannotBeSynced)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("reopen_unsynced");
    Journal j(dir.path("log"), sync);
    j.append(order(1), 1);
    const UnsyncableFile bad(dir.path("log"));
    EXPECT_THROW(j.reopen(dir.path("next"), OpenMode::Truncate), std::runtime_error);
    EXPECT_FALSE(std::filesystem::exists(dir.path("next")));
  }
}

// ---- a shard whose write is refused ------------------------------------------

class VenueShardRefusedWrite : public ::testing::TestWithParam<Sync>
{
};
INSTANTIATE_TEST_SUITE_P(EveryMode, VenueShardRefusedWrite, everySync(), syncName);

// Every length of the record that fits, in the first file and in a segment.
TEST_P(VenueShardRefusedWrite, IsNeitherAppliedNorReportedAndTheHistoryStaysWhole)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      [sync = GetParam()]
      {
        const size_t size = recordSize(order(50));
        for (const bool inSegment : {false, true})
        {
          for (size_t fits = 0; fits < size; ++fits)
          {
            SCOPED_TRACE(std::string(inSegment ? "segment" : "first file") + ", " +
                         std::to_string(fits) + " bytes fit");
            JournalDir dir("shard_refused");
            std::string live = "shard";
            ShardOn<> shard(dir, sync);
            shard->start();
            ASSERT_TRUE(shard.send(order(1)));
            ASSERT_TRUE(shard.send(ladder(1000)));
            if (inSegment)
            {
              live = JournalDir::segmentName(dir.nextTs());
              ASSERT_TRUE(shard->checkpointNow());
            }
            ASSERT_TRUE(shard.send(order(2)));
            const uint64_t events = shard.reports.events;
            const std::string bytes = dir.read(live);
            const uint64_t state = shard.state();
            {
              const FileSizeCap full(bytes.size() + fits);
              shard.send(order(50));
            }
            ASSERT_TRUE(shard->failed());
            ASSERT_EQ(shard.reports.events, events) << "something was said about the command";
            ASSERT_EQ(shard.state(), state) << "the command was applied";
            ASSERT_EQ(dir.read(live), bytes);
            ASSERT_EQ(shard->submit(order(51)), ShardOn<>::Shard::kSubmitRejected);
            if (fits % 2 == 0)
            {
              shard->stop();
            }
            ASSERT_EQ(dir.read(live), bytes);
            ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, live, shard, 50));
          }
        }
      },
      std::chrono::seconds(60));
}

// The commands were all queued before the disk filled up. The last one is
// short enough to fit, and must not follow the one that did not.
TEST_P(VenueShardRefusedWrite, StopsWhatIsQueuedBehindIt)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("shard_queued");
        ShardOn<> shard(dir, sync);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        const uint64_t room = recordSize(order(51)) + recordSize(timeTick()) + 5;
        ASSERT_LT(room, 2 * recordSize(order(51)));
        const uint64_t size = dir.read("shard").size();
        shard->submit(order(51));
        shard->submit(order(52));
        shard->submit(timeTick());
        {
          const FileSizeCap full(size + room);
          shard->flush();
        }
        EXPECT_TRUE(shard->failed());
        EXPECT_EQ(shard.reports.accepted.count(52), 0u);
        EXPECT_EQ(dir.commandsIn("shard").size(), 2u);
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, "shard", shard, 52));
      });
}

// The start cut a torn tail off, so the file is shorter than it was found.
TEST_P(VenueShardRefusedWrite, AfterATornTailWasCutLeavesTheHistoryWhole)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      [sync = GetParam()]
      {
        for (const size_t fits : {0, 1, 40, 90})
        {
          SCOPED_TRACE(std::to_string(fits) + " bytes fit");
          JournalDir dir("shard_torn");
          {
            ShardOn<> earlier(dir, sync);
            earlier->start();
            ASSERT_TRUE(earlier.send(order(1)));
            earlier->stop();
          }
          dir.write("shard", dir.read("shard") + recordBytes(dir, order(9), 9).substr(0, 60));
          ShardOn<> shard(dir, sync);
          shard->start();
          ASSERT_TRUE(shard.send(order(2)));
          const std::string bytes = dir.read("shard");
          {
            const FileSizeCap full(bytes.size() + fits);
            shard.send(order(50));
          }
          ASSERT_TRUE(shard->failed());
          ASSERT_EQ(dir.read("shard"), bytes);
          ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, "shard", shard, 50));
        }
      });
}

// ---- a shard whose fsync fails -----------------------------------------------

TEST(VenueShardUnsynced, NothingOfTheBatchIsReported)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      []
      {
        JournalDir dir("batch");
        ShardOn<> shard(dir, Sync::Group);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        const uint64_t events = shard.reports.events;
        ASSERT_GT(events, 0u);
        shard->submit(order(2));
        shard->submit(ladder(1000));
        shard->submit(order(3));
        UnsyncableFile bad(dir.path("shard"));
        shard->flush();
        EXPECT_TRUE(shard->failed());
        EXPECT_EQ(shard.reports.events, events);
        EXPECT_EQ(shard->submit(order(4)), ShardOn<>::Shard::kSubmitRejected);
        bad.giveBack();
        shard->flush();
        shard->stop();
        EXPECT_EQ(shard.reports.events, events) << "reported later instead";
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Group, "shard", shard));
      });
}

TEST(VenueShardUnsynced, NothingOfTheBatchIsReportedOnTheShardsOwnThreads)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      []
      {
        JournalDir dir("batch_threads");
        ShardOn<> shard(dir, Sync::Group, true);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        UnsyncableFile bad(dir.path("shard"));
        shard->submit(order(2));
        shard->submit(order(3));
        shard->flush();
        EXPECT_TRUE(shard->failed());
        shard->stop();
        bad.giveBack();
        EXPECT_EQ(shard.reports.accepted, std::set<OrderId>{1});
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Group, "shard", shard));
      });
}

TEST(VenueShardUnsynced, ACommandIsNeitherAppliedNorReported)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      []
      {
        JournalDir dir("full");
        ShardOn<> shard(dir, Sync::Full);
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        const uint64_t events = shard.reports.events;
        const uint64_t state = shard.state();
        UnsyncableFile bad(dir.path("shard"));
        shard.send(order(50));
        EXPECT_TRUE(shard->failed());
        EXPECT_EQ(shard.reports.events, events);
        EXPECT_EQ(shard.state(), state);
        EXPECT_EQ(shard->submit(order(51)), ShardOn<>::Shard::kSubmitRejected);
        bad.giveBack();
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Full, "shard", shard, 50));
      });
}

class VenueShardStop : public ::testing::TestWithParam<Sync>
{
};
INSTANTIATE_TEST_SUITE_P(EveryMode, VenueShardStop, everySync(), syncName);

TEST_P(VenueShardStop, WithAFailingSyncDoesNotThrowAndIsSeen)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      [sync = GetParam()]
      {
        for (const bool ownThreads : {false, true})
        {
          SCOPED_TRACE(ownThreads ? "own threads" : "stepped");
          JournalDir dir("stop");
          ShardOn<> shard(dir, sync, ownThreads);
          shard->start();
          ASSERT_TRUE(shard.send(order(1)));
          ASSERT_FALSE(shard->failed());
          const UnsyncableFile bad(dir.path("shard"));
          const CapturedStderr err;
          EXPECT_NO_THROW(shard->stop());
          const std::string said = CapturedStderr::take();
          EXPECT_TRUE(aLineHas(said, {"ERROR"})) << said;
          EXPECT_TRUE(shard->failed());
        }
      });
}

// ---- no checkpoint after a failure -------------------------------------------

namespace
{

CheckpointConfig afterEveryRecord()
{
  CheckpointConfig c = keepEverything();
  c.maxSegmentRecords = 1;
  return c;
}

// Queues `bad` and, behind it, the tick of a checkpoint that has been asked
// for. Group mode takes checkpoints at the end of a batch, so there the batch
// can begin with an order that is applied; in the others that order would get
// the checkpoint, and rightly.
template <class ShardT>
void queueWithACheckpointBehind(ShardT& shard, Sync sync, const InboundCommand& bad)
{
  if (sync == Sync::Group)
  {
    shard->submit(order(2));
  }
  shard->submit(bad);
  EXPECT_TRUE(shard->sweepOnce()) << "the test did not ask for a checkpoint";
}

// Asks for a checkpoint in every way there is, then looks for what one leaves.
template <class ShardT>
void expectNoCheckpoint(const JournalDir& dir, ShardT& shard)
{
  EXPECT_TRUE(shard->failed());
  EXPECT_FALSE(shard->checkpointNow());
  shard->sweepOnce();
  shard->flush();
  shard->stop();
  EXPECT_EQ(shard->checkpointsTaken(), 0u);
  EXPECT_EQ(dir.files().size(), 1u) << "a checkpoint of a failed shard left files";
  EXPECT_EQ(dir.files().count("shard"), 1u);
}

}  // namespace

class VenueFailedShard : public ::testing::TestWithParam<Sync>
{
};
INSTANTIATE_TEST_SUITE_P(EveryMode, VenueFailedShard, everySync(), syncName);

// The order is in the journal and half in the engine. A snapshot of that would
// outlive the restart that puts it right.
TEST_P(VenueFailedShard, TakesNoCheckpointWithACommandHalfApplied)
{
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("half");
        auto hooks = std::make_shared<Hooks>();
        hooks->refuses = 66;
        ShardOn<HookedBook> shard(dir, sync, false, afterEveryRecord(), HookedBook{hooks});
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        queueWithACheckpointBehind(shard, sync, order(66));
        shard->flush();
        ASSERT_NO_FATAL_FAILURE(expectNoCheckpoint(dir, shard));
        ShardOn<> again(dir, sync);
        again->start();
        EXPECT_EQ(again.state(), stateAfter(dir.commandsIn("shard")));
        EXPECT_TRUE(again.rests(1) && again.rests(66));
      });
}

TEST_P(VenueFailedShard, TakesNoCheckpointAfterARefusedWrite)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("no_ckpt_write");
        ShardOn<> shard(dir, sync, false, afterEveryRecord());
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        queueWithACheckpointBehind(shard, sync, order(50));
        // The tick would fit, and so would the segment of a checkpoint.
        const size_t ahead = sync == Sync::Group ? recordSize(order(2)) : 0;
        {
          const FileSizeCap full(dir.read("shard").size() + ahead + 30);
          shard->flush();
        }
        ASSERT_NO_FATAL_FAILURE(expectNoCheckpoint(dir, shard));
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, "shard", shard, 50));
      });
}

TEST(VenueShardUnsynced, BatchIsNotCheckpointed)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  withTimeLimit(
      []
      {
        JournalDir dir("no_ckpt_sync");
        ShardOn<> shard(dir, Sync::Group, false, afterEveryRecord());
        shard->start();
        ASSERT_TRUE(shard.send(order(1)));
        shard->submit(order(2));
        ASSERT_TRUE(shard->sweepOnce());
        UnsyncableFile bad(dir.path("shard"));
        shard->flush();
        bad.giveBack();
        ASSERT_NO_FATAL_FAILURE(expectNoCheckpoint(dir, shard));
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Group, "shard", shard));
      });
}
