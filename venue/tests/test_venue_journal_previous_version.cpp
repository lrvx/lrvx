/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The files of a venue that ran on the format version before this one. The new
 * build does not start on them, says which versions they are about, and leaves
 * them as they are for the build that can read them.
 */

#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

// The pair moves by two, so this is the number the same kind of build had.
constexpr uint8_t kPrevious = kRecordVersion - 2;

// The same records as another version would stamp them, checksums and all.
std::string stamped(std::string bytes, uint8_t version)
{
  size_t at = 0;
  while (at < bytes.size())
  {
    uint32_t len = 0;
    std::memcpy(&len, bytes.data() + at + 10, sizeof len);
    bytes[at + 8] = static_cast<char>(kVersionedMark | version);
    const size_t covered = Journal::kHeaderSize + len;
    const uint32_t crc = lrvx::util::Crc32::compute(
        reinterpret_cast<const uint8_t*>(bytes.data() + at), covered);
    std::memcpy(bytes.data() + at + covered, &crc, sizeof crc);
    at += covered + sizeof crc;
  }
  return bytes;
}

// A venue that took two checkpoints and one order after each.
void runVenue(const JournalDir& dir)
{
  ShardOn<> shard(dir);
  shard->start();
  ASSERT_TRUE(shard.send(order(1)));
  ASSERT_TRUE(shard->checkpointNow());
  ASSERT_TRUE(shard.send(order(2)));
  ASSERT_TRUE(shard->checkpointNow());
  ASSERT_TRUE(shard.send(order(3)));
  shard->stop();
}

FileSet inPreviousVersion(const FileSet& files)
{
  FileSet old;
  for (const auto& [name, bytes] : files)
  {
    old[name] = stamped(bytes, kPrevious);
  }
  return old;
}

void expectNamesBothVersions(const std::string& what)
{
  EXPECT_NE(what.find("format version " + std::to_string(kPrevious) + ";"), std::string::npos)
      << what;
  EXPECT_NE(what.find("this build reads version " + std::to_string(kRecordVersion) + " only"),
            std::string::npos)
      << what;
}

void expectStartRefused(const JournalDir& dir, bool allowDamaged)
{
  const FileSet before = dir.files();
  ShardOn<> shard(dir);
  shard->allowDamagedHistory(allowDamaged);
  try
  {
    shard->start();
    ADD_FAILURE() << "started on files of the previous version";
  }
  catch (const std::runtime_error& e)
  {
    expectNamesBothVersions(e.what());
  }
  EXPECT_FALSE(shard->ready());
  FileSet after = dir.files();
  if (before.count("shard") == 0 && after["shard"].empty())
  {
    after.erase("shard");  // the constructor makes the file it was given
  }
  EXPECT_EQ(after, before);
}

}  // namespace

// Green control: the version is all that is wrong with the files below.
TEST(VenuePreviousVersion, IsAllThatDiffers)
{
  JournalDir dir("previous_control");
  ASSERT_NO_FATAL_FAILURE(runVenue(dir));
  for (const auto& [name, bytes] : dir.files())
  {
    EXPECT_NE(stamped(bytes, kPrevious), bytes) << name;
    EXPECT_EQ(stamped(stamped(bytes, kPrevious), kRecordVersion), bytes) << name;
  }
}

TEST(VenuePreviousVersion, AJournalIsNotStartedOn)
{
  for (const bool allowDamaged : {false, true})
  {
    SCOPED_TRACE(allowDamaged);
    JournalDir dir("previous_journal");
    ASSERT_NO_FATAL_FAILURE(runVenue(dir));
    dir.put({{"shard", stamped(dir.read("shard"), kPrevious)}});
    expectStartRefused(dir, allowDamaged);
  }
}

TEST(VenuePreviousVersion, AVenueWithCheckpointsIsNotStarted)
{
  for (const bool firstFilePruned : {false, true})
  {
    for (const bool allowDamaged : {false, true})
    {
      SCOPED_TRACE(firstFilePruned);
      SCOPED_TRACE(allowDamaged);
      JournalDir dir("previous_checkpoints");
      ASSERT_NO_FATAL_FAILURE(runVenue(dir));
      FileSet old = inPreviousVersion(dir.files());
      ASSERT_EQ(old.size(), 5u) << "the first file, two segments, two snapshots";
      if (firstFilePruned)
      {
        old.erase("shard");
      }
      dir.put(old);
      expectStartRefused(dir, allowDamaged);
    }
  }
}

// The snapshots alone, moved to the new venue's directory: the way an operator
// would try to take the state along.
TEST(VenuePreviousVersion, ASnapshotIsNotAStateToStartFrom)
{
  JournalDir dir("previous_snapshot");
  ASSERT_NO_FATAL_FAILURE(runVenue(dir));
  FileSet old = inPreviousVersion(dir.files());
  std::erase_if(old, [](const auto& f)
                { return f.first.find("snapshot") == std::string::npos; });
  ASSERT_EQ(old.size(), 2u);
  dir.put(old);
  expectStartRefused(dir, false);
}
