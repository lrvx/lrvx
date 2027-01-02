/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a journal and its shard ask fsync for, in what order, and what they do
 * with the answer. This program has an fsync of its own, which counts the
 * calls, and fails or is interrupted when a test says so. Unlike a descriptor
 * that cannot be synced, the file stays one that can be written and cut.
 */

#include "support/failing_files.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

using Sync = Journal::Sync;
using OpenMode = Journal::OpenMode;
using FileId = std::pair<dev_t, ino_t>;

struct Fsync
{
  std::mutex mx;  // snapshots are synced on a thread of their own
  int refusedWith{0};
  int interruptions{0};
  std::vector<FileId> done;
};
Fsync gFsync;

// While it lives every fsync fails.
class FsyncFails
{
 public:
  explicit FsyncFails(int why = EIO) { set(why); }
  ~FsyncFails() { set(0); }
  FsyncFails(const FsyncFails&) = delete;
  FsyncFails& operator=(const FsyncFails&) = delete;

 private:
  static void set(int why)
  {
    std::lock_guard<std::mutex> lk(gFsync.mx);
    gFsync.refusedWith = why;
  }
};

void interruptNextFsyncs(int n)
{
  std::lock_guard<std::mutex> lk(gFsync.mx);
  gFsync.interruptions = n;
}

int interruptionsLeft()
{
  std::lock_guard<std::mutex> lk(gFsync.mx);
  return gFsync.interruptions;
}

// The files synced since it was made, by what they are and not by name: a name
// can be given later.
class SyncedFiles
{
 public:
  SyncedFiles()
  {
    std::lock_guard<std::mutex> lk(gFsync.mx);
    gFsync.done.clear();
  }

  // Which sync of `path` was the first at or after the `from`-th one of all,
  // and which was the last; -1 when there was none.
  static std::ptrdiff_t firstOf(const std::string& path, std::ptrdiff_t from = 0)
  {
    const FileId id = idOf(path);
    std::lock_guard<std::mutex> lk(gFsync.mx);
    const auto at = std::find(gFsync.done.begin() + from, gFsync.done.end(), id);
    return at == gFsync.done.end() ? -1 : at - gFsync.done.begin();
  }
  static std::ptrdiff_t lastOf(const std::string& path)
  {
    const FileId id = idOf(path);
    std::lock_guard<std::mutex> lk(gFsync.mx);
    const auto at = std::find(gFsync.done.rbegin(), gFsync.done.rend(), id);
    return at == gFsync.done.rend() ? -1 : gFsync.done.rend() - at - 1;
  }

 private:
  static FileId idOf(const std::string& path)
  {
    struct stat st
    {
    };
    EXPECT_EQ(::stat(path.c_str(), &st), 0) << path;
    return {st.st_dev, st.st_ino};
  }
};

}  // namespace

extern "C" int fsync(int fd)
{
  using FsyncFn = int (*)(int);
  static FsyncFn real = reinterpret_cast<FsyncFn>(::dlsym(RTLD_NEXT, "fsync"));
  {
    std::lock_guard<std::mutex> lk(gFsync.mx);
    if (gFsync.interruptions > 0)
    {
      --gFsync.interruptions;
      errno = EINTR;
      return -1;
    }
    if (gFsync.refusedWith != 0)
    {
      errno = gFsync.refusedWith;
      return -1;
    }
    struct stat st
    {
    };
    if (::fstat(fd, &st) == 0)
    {
      gFsync.done.emplace_back(st.st_dev, st.st_ino);
    }
  }
  return real != nullptr ? real(fd) : -1;
}

// ---- the journal -------------------------------------------------------------

// The system may have dropped what it could not write, and a later fsync that
// succeeds says nothing about it.
TEST(VenueJournalFsync, ThatFailedOnceIsNotTriedAgain)
{
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("fsync_once");
    Journal j(dir.path("log"), sync);
    j.append(order(1), 1);
    {
      const FsyncFails bad;
      EXPECT_THROW(j.flush(), std::runtime_error);
    }
    const std::string before = dir.read("log");
    EXPECT_THROW(j.flush(), std::runtime_error);
    EXPECT_THROW(j.append(order(2), 2), std::runtime_error);
    EXPECT_THROW(j.reopen(dir.path("next"), OpenMode::Truncate), std::runtime_error);
    EXPECT_EQ(dir.read("log"), before);
    EXPECT_FALSE(std::filesystem::exists(dir.path("next")));
  }
}

TEST(VenueJournalFsync, ThatFailedAtTheBarrierEndsTheJournal)
{
  JournalDir dir("fsync_barrier");
  Journal j(dir.path("log"), Sync::Group);
  j.append(order(1), 1);
  {
    const FsyncFails bad;
    EXPECT_THROW(j.sync(), std::runtime_error);
  }
  const std::string before = dir.read("log");
  EXPECT_THROW(j.append(order(2), 2), std::runtime_error);
  EXPECT_THROW(j.sync(), std::runtime_error);
  EXPECT_EQ(j.syncs(), 0u);
  EXPECT_EQ(dir.read("log"), before);
}

TEST(VenueJournalFsync, ThatFailedForARecordTakesTheRecordOutAgain)
{
  JournalDir dir("fsync_record");
  Journal j(dir.path("log"), Sync::Full);
  j.append(order(1), 1);
  const std::string before = dir.read("log");
  {
    const FsyncFails bad;
    EXPECT_THROW(j.append(order(2), 2), std::runtime_error);
  }
  EXPECT_EQ(dir.read("log"), before) << "a refused record is in the history";
  EXPECT_THROW(j.append(order(3), 3), std::runtime_error);
  EXPECT_EQ(dir.read("log"), before);
}

TEST(VenueJournalFsync, ThatFailedForACutIsReported)
{
  JournalDir dir("fsync_cut");
  Journal j(dir.path("log"));
  j.append(order(1), 1);
  const uint64_t one = j.bytes();
  j.append(order(2), 2);
  {
    const FsyncFails bad;
    EXPECT_THROW(j.cutTo(one), std::runtime_error);
  }
  const SyncedFiles synced;
  EXPECT_NO_THROW(j.cutTo(one));
  EXPECT_GE(synced.firstOf(dir.path("log")), 0);
}

TEST(VenueJournalFsync, ThatASignalInterruptsIsRepeated)
{
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("fsync_signal");
    Journal j(dir.path("log"), sync);
    const SyncedFiles synced;
    interruptNextFsyncs(3);
    EXPECT_NO_THROW(j.append(order(1), 1));
    EXPECT_NO_THROW(j.sync());
    EXPECT_NO_THROW(j.flush());
    EXPECT_EQ(interruptionsLeft(), 0);
    EXPECT_GE(synced.firstOf(dir.path("log")), 0) << "it was given up, not repeated";
    interruptNextFsyncs(1);
    EXPECT_NO_THROW(j.reopen(dir.path("next"), OpenMode::Truncate));
    EXPECT_NO_THROW(j.append(order(2), 2));
    interruptNextFsyncs(0);
  }
}

// ---- the shard ---------------------------------------------------------------

class VenueShardInterruptedFsync : public ::testing::TestWithParam<Sync>
{
};
INSTANTIATE_TEST_SUITE_P(EveryMode, VenueShardInterruptedFsync, everySync(), syncName);

TEST_P(VenueShardInterruptedFsync, DoesNotStopTheShard)
{
  withTimeLimit(
      [sync = GetParam()]
      {
        JournalDir dir("shard_signal");
        ShardOn<> shard(dir, sync);
        shard->start();
        for (OrderId id = 1; id <= 5; ++id)
        {
          interruptNextFsyncs(2);
          ASSERT_TRUE(shard.send(order(id)));
          ASSERT_FALSE(shard->failed());
        }
        interruptNextFsyncs(2);
        const std::string segment = JournalDir::segmentName(dir.nextTs());
        EXPECT_TRUE(shard->checkpointNow());
        interruptNextFsyncs(2);
        ASSERT_TRUE(shard.send(order(6)));
        shard->stop();
        interruptNextFsyncs(0);
        EXPECT_FALSE(shard->failed());
        EXPECT_EQ(shard.reports.accepted, (std::set<OrderId>{1, 2, 3, 4, 5, 6}));
        ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, sync, segment, shard));
      });
}

// The file can be cut here, so the order that was refused is not in it.
TEST(VenueShardFsync, ThatFailedForACommandLeavesItOutOfTheHistory)
{
  for (const int why : {EIO, ENOSPC})
  {
    withTimeLimit(
        [why]
        {
          JournalDir dir("shard_refused");
          ShardOn<> shard(dir, Sync::Full);
          shard->start();
          ASSERT_TRUE(shard.send(order(1)));
          const std::string before = dir.read("shard");
          {
            const FsyncFails bad(why);
            shard.send(order(50));
          }
          EXPECT_TRUE(shard->failed());
          EXPECT_EQ(shard.reports.accepted, std::set<OrderId>{1});
          EXPECT_EQ(dir.read("shard"), before);
          shard->stop();
          ASSERT_NO_FATAL_FAILURE(expectRestartsSoundly(dir, Sync::Full, "shard", shard, 50));
        });
  }
}

// ---- names that have to last ---------------------------------------------------

// A file nobody can find after a power cut is as good as none, whatever was
// synced into it.
TEST(VenueShardFsync, CoversTheNameOfTheJournalAStartMakes)
{
  JournalDir dir("name_start");
  {
    const SyncedFiles synced;
    ShardOn<> shard(dir);
    shard->start();
    EXPECT_GE(synced.firstOf(dir.path("")), 0) << "a new venue";
    ASSERT_TRUE(shard.send(order(1)));
    ASSERT_TRUE(shard->checkpointNow());
    shard->stop();
  }
  // A venue restored from a snapshot and nothing else.
  FileSet left = dir.files();
  std::string segment;
  for (const auto& [name, bytes] : dir.files())
  {
    if (name.find(".snapshot.") == std::string::npos)
    {
      segment = name;
      left.erase(name);
    }
  }
  ASSERT_EQ(left.size(), 1u);
  dir.put(left);
  const SyncedFiles synced;
  ShardOn<> shard(dir);
  ASSERT_FALSE(std::filesystem::exists(dir.path(segment)));
  shard->start();
  ASSERT_TRUE(std::filesystem::exists(dir.path(segment)));
  EXPECT_GE(synced.firstOf(dir.path("")), 0) << "a venue restored from its snapshot";
}

TEST(VenueShardFsync, CoversTheNameOfANewSegmentBeforeAnyoneIsToldOfIt)
{
  JournalDir dir("name_segment");
  ShardOn<> shard(dir);
  bool before = false;
  shard->onCheckpoint([&](int64_t)
                      { before = SyncedFiles::firstOf(dir.path("")) >= 0; });
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  const SyncedFiles synced;
  EXPECT_TRUE(shard->checkpointNow());
  EXPECT_TRUE(before);
  shard->stop();
}

// The damage is cut out of the file when its copy is on the disk, under its
// name, and the later files are out of the way. A power cut before that finds
// the damage where it was.
TEST(VenueShardFsync, CoversWhatIsPutAsideBeforeTheDamageIsCutOut)
{
  JournalDir dir("name_aside");
  std::string segment;
  {
    ShardOn<> shard(dir);
    shard->start();
    ASSERT_TRUE(shard.send(order(1)));
    ASSERT_TRUE(shard.send(order(2)));
    ASSERT_TRUE(shard.send(order(3)));
    segment = JournalDir::segmentName(dir.nextTs());
    ASSERT_TRUE(shard->checkpointNow());
    ASSERT_TRUE(shard.send(order(4)));
    shard->stop();
  }
  const uint64_t second = recordSize(order(1));
  dir.put({{"shard", flipped(dir.read("shard"), second + 20)}, {segment, dir.read(segment)}});

  ShardOn<> shard(dir);
  shard->allowDamagedHistory(true);
  const SyncedFiles synced;
  std::string err;
  ASSERT_TRUE(startsWith(shard, err));
  ASSERT_EQ(dir.read("shard").size(), second);
  const std::ptrdiff_t copy = synced.firstOf(dir.path("shard.damaged"));
  ASSERT_GE(copy, 0) << "the copy may not be on the disk";
  const std::ptrdiff_t names = synced.firstOf(dir.path(""), copy);
  ASSERT_GE(names, 0) << "its name may not be";
  EXPECT_GT(synced.lastOf(dir.path("shard")), names) << "the cut came first, or was not synced";
}

#else

TEST(VenueJournalFsync, IsReplacedOnPosixOnly)
{
  GTEST_SKIP() << "file failures are made with POSIX calls";
}

#endif
