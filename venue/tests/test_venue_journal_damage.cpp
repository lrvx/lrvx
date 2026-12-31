/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A journal that is damaged, and not only cut short by a crash: the shard does
 * not start and every file stays as it was, unless the operator chooses to go
 * on from the history before the damage. The same files read as a window say
 * so too.
 */

#include "lrvx-venue/journal_window.h"
#include "support/failing_files.h"
#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

using Sync = Journal::Sync;

static_assert(std::is_base_of_v<std::runtime_error, JournalDamageError>);
static_assert(!std::is_base_of_v<JournalFormatError, JournalDamageError>);

namespace
{

// The error start() ended with, or "" when it did not throw Error.
template <class Error, class Shard>
std::string startError(Shard& shard)
{
  try
  {
    shard->start();
  }
  catch (const Error& e)
  {
    return e.what();
  }
  catch (const std::exception& e)
  {
    ADD_FAILURE() << "start() threw something else: " << e.what();
    return "";
  }
  ADD_FAILURE() << "start() did not throw";
  return "";
}

// Three files of a venue that was checkpointed twice, and all their commands.
//   shard                  orders 1..5
//   shard.journal.<first>  orders 11..15
//   shard.journal.<second> orders 21..25
// Every file but the last ends with the tick its checkpoint came on.
struct ThreeFiles
{
  std::string first, second;  // the segments
  std::string firstSnap, secondSnap;
  FileSet files;
  TimedCommands base, one, two;  // the commands in each

  explicit ThreeFiles(const JournalDir& dir)
  {
    ShardOn<> shard(dir);
    shard->start();
    fill(shard, 1);
    firstSnap = JournalDir::snapshotName(dir.nextTs());
    first = JournalDir::segmentName(dir.nextTs());
    EXPECT_TRUE(shard->checkpointNow());
    fill(shard, 11);
    secondSnap = JournalDir::snapshotName(dir.nextTs());
    second = JournalDir::segmentName(dir.nextTs());
    EXPECT_TRUE(shard->checkpointNow());
    fill(shard, 21);
    shard->stop();
    files = dir.files();
    EXPECT_EQ(files.size(), 5u);
    base = dir.commandsIn("shard");
    one = dir.commandsIn(first);
    two = dir.commandsIn(second);
    EXPECT_EQ(base.size(), 6u);
    EXPECT_EQ(one.size(), 6u);
    EXPECT_EQ(two.size(), 5u);
  }

  FileSet without(std::initializer_list<std::string> names) const
  {
    FileSet left = files;
    for (const std::string& n : names)
    {
      left.erase(n);
    }
    return left;
  }

 private:
  static void fill(ShardOn<>& shard, OrderId from)
  {
    for (OrderId id = from; id < from + 5; ++id)
    {
      EXPECT_TRUE(shard.send(order(id)));
    }
  }
};

// The start is refused by name and touches nothing.
void expectRefused(const JournalDir& dir, const std::string& file, uint64_t record, uint64_t offset)
{
  const FileSet before = dir.files();
  const uint64_t behind = before.at(file).size() - offset;
  {
    ShardOn<> shard(dir);
    ::testing::internal::CaptureStderr();  // invalid snapshots are named there
    std::string why = startError<JournalDamageError>(shard);
    ::testing::internal::GetCapturedStderr();
    std::replace(why.begin(), why.end(), '\n', ' ');  // the message may have several lines
    EXPECT_FALSE(shard->ready());
    ASSERT_TRUE(aLineHas(why, {file, "allowDamagedHistory"}, {record, offset, behind}, {dir.base()}))
        << "not all of the file, record " << record << ", offset " << offset << ", " << behind
        << " bytes and the way on in: " << why;
  }
  ASSERT_EQ(dir.files(), before) << "a refused start changed the files";
}

// The same for a file that is not there, `later` being the segments behind it.
void expectRefusedWithout(const JournalDir& dir, const std::string& file, size_t later)
{
  const FileSet before = dir.files();
  {
    ShardOn<> shard(dir);
    const CapturedStderr err;
    std::string why = startError<JournalDamageError>(shard);
    std::replace(why.begin(), why.end(), '\n', ' ');
    EXPECT_FALSE(shard->ready());
    ASSERT_TRUE(aLineHas(why, {file, "is missing", "allowDamagedHistory"}, {}, {})) << why;
    ASSERT_EQ(aLineHas(why, {"later segment"}, {later}, {dir.base()}), later > 0) << why;
  }
  ASSERT_EQ(dir.files(), before) << "a refused start changed the files";
}

// Nothing is left to start from. Asked again, and asked to go on without what
// is damaged, the shard says the same and touches nothing.
void expectNothingToStartFrom(const JournalDir& dir)
{
  const FileSet before = dir.files();
  for (const bool allow : {false, true, false})
  {
    SCOPED_TRACE(allow ? "allowed" : "not allowed");
    {
      ShardOn<> shard(dir);
      shard->allowDamagedHistory(allow);
      const CapturedStderr err;
      const std::string why = startError<std::runtime_error>(shard);
      ASSERT_NE(why.find("pre-checkpoint journal"), std::string::npos) << why;
      ASSERT_NE(why.find("is gone"), std::string::npos) << why;
      ASSERT_FALSE(shard->ready());
    }
    FileSet after = dir.files();
    // Without any segment the shard makes the file it was named for.
    if (before.count("shard") == 0 && after.count("shard") != 0 && after["shard"].empty())
    {
      after.erase("shard");
    }
    ASSERT_EQ(after, before);
  }
}

}  // namespace

TEST(VenueDamagedHistory, AnyDamagedByteInsideTheOnlyFileStopsTheStart)
{
  JournalDir dir("damage_base");
  {
    ShardOn<> shard(dir);
    shard->start();
    for (const InboundCommand& c : {order(1), ladder(1000), timeTick(), order(2), order(3)})
    {
      ASSERT_TRUE(shard.send(c));
    }
    shard->stop();
  }
  const std::string good = dir.read("shard");
  const TimedCommands all = dir.commandsIn("shard");
  for (size_t record = 1; record + 1 < all.size(); ++record)
  {
    const uint64_t from = offsetOf(all, record);
    for (size_t at = 0; at < recordSize(all[record].second); ++at)
    {
      SCOPED_TRACE("record " + std::to_string(record) + ", byte " + std::to_string(at));
      dir.write("shard", flipped(good, from + at));
      ASSERT_NO_FATAL_FAILURE(expectRefused(dir, "shard", record, from));
    }
  }
}

TEST(VenueDamagedHistory, DamageInAnyFileThatIsReplayedStopsTheStart)
{
  JournalDir dir("damage_any");
  const ThreeFiles run(dir);
  struct Case
  {
    const char* what;
    std::string file;
    FileSet files;
    const TimedCommands* commands;
  };
  FileSet badSnapshots = run.files;
  badSnapshots[run.firstSnap] = flipped(run.files.at(run.firstSnap), 40);
  badSnapshots[run.secondSnap] = flipped(run.files.at(run.secondSnap), 40);
  FileSet badSecond = run.files;
  badSecond[run.secondSnap] = badSnapshots[run.secondSnap];
  const std::vector<Case> cases{
      {"newest segment behind its snapshot", run.second, run.files, &run.two},
      {"older segment, its snapshot in use", run.first, badSecond, &run.one},
      {"newest segment, older snapshot in use", run.second, badSecond, &run.two},
      {"first file, no snapshot left", "shard", run.without({run.firstSnap, run.secondSnap}), &run.base},
      {"middle file, no snapshot left", run.first, run.without({run.firstSnap, run.secondSnap}), &run.one},
      {"first file, no snapshot valid", "shard", badSnapshots, &run.base},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    for (size_t record = 1; record + 1 < c.commands->size(); ++record)
    {
      const uint64_t from = offsetOf(*c.commands, record);
      FileSet files = c.files;
      files[c.file] = flipped(files[c.file], from + Journal::kHeaderSize + 3);
      dir.put(files);
      ASSERT_NO_FATAL_FAILURE(expectRefused(dir, c.file, record, from));
    }
  }
}

// A crash cuts only the file being written. Commands were accepted into the
// next one, and they stood on the ones missing here.
TEST(VenueDamagedHistory, ATornTailBeforeTheLastFileStopsTheStart)
{
  JournalDir dir("damage_torn");
  const ThreeFiles run(dir);
  const FileSet noSnapshots = run.without({run.firstSnap, run.secondSnap});
  const size_t record = run.base.size() - 1;
  const uint64_t from = offsetOf(run.base, record);

  std::vector<std::string> tails;
  for (size_t n = 1; n < recordSize(run.base.back().second); ++n)
  {
    tails.push_back(run.files.at("shard").substr(from, n));
  }
  tails.push_back(flipped(run.files.at("shard").substr(from), 20));
  tails.push_back(zeroes(5));
  tails.push_back(zeroes(500));
  for (const std::string& tail : tails)
  {
    SCOPED_TRACE(std::to_string(tail.size()) + " bytes left");
    FileSet files = noSnapshots;
    files["shard"] = run.files.at("shard").substr(0, from) + tail;
    dir.put(files);
    ASSERT_NO_FATAL_FAILURE(expectRefused(dir, "shard", record, from));
  }

  FileSet files = run.without({run.secondSnap});
  files[run.first] = run.files.at(run.first).substr(0, offsetOf(run.one, 3) + 7);
  dir.put(files);
  ASSERT_NO_FATAL_FAILURE(expectRefused(dir, run.first, 3, offsetOf(run.one, 3)));

  files[run.second] = "";
  dir.put(files);
  ASSERT_NO_FATAL_FAILURE(expectRefused(dir, run.first, 3, offsetOf(run.one, 3)));
}

TEST(VenueDamagedHistory, AFileWhoseFirstRecordIsDamagedStopsTheStart)
{
  JournalDir dir("damage_first");
  const ThreeFiles run(dir);
  FileSet newVenue{{"shard", run.files.at("shard")}};
  struct Case
  {
    const char* what;
    FileSet files;
    std::string file;
    TimedCommands history;  // what there is without the file
  };
  const std::vector<Case> cases{
      {"segment behind its snapshot", run.files, run.second, joined(run.base, run.one)},
      {"the only file", newVenue, "shard", {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    FileSet files = c.files;
    const std::string bad = flipped(files[c.file], Journal::kHeaderSize + 3);
    files[c.file] = bad;
    dir.put(files);
    ASSERT_NO_FATAL_FAILURE(expectRefused(dir, c.file, 0, 0));
    std::string err;
    ASSERT_NO_FATAL_FAILURE(expectGoesOnFrom(dir, Sync::Off, c.history, c.file, 0, err, true));
    EXPECT_EQ(dir.read(c.file + ".damaged"), bad) << "the damaged file is not kept whole";
  }
}

// It verifies, so it is what was written, and no crash cut it short.
TEST(VenueDamagedHistory, ALastRecordOfAnImpossibleLengthIsNotCutOff)
{
  JournalDir dir("damage_length");
  const ThreeFiles run(dir);
  const FileSet newVenue{{"shard", run.files.at("shard")}};
  for (const std::string& bad : {miscountedLadder(dir, 7000, dir.nextTs()),
                                 oneByteLonger(recordBytes(dir, order(77), dir.nextTs()))})
  {
    SCOPED_TRACE(std::to_string(bad.size()) + " bytes");
    FileSet files = run.files;
    files[run.second] += bad;
    dir.put(files);
    ASSERT_NO_FATAL_FAILURE(
        expectRefused(dir, run.second, run.two.size(), run.files.at(run.second).size()));
    files = newVenue;
    files["shard"] += bad;
    dir.put(files);
    ASSERT_NO_FATAL_FAILURE(
        expectRefused(dir, "shard", run.base.size(), run.files.at("shard").size()));
  }
}

// A checkpoint makes the segment before the snapshot, so a snapshot of which
// there is no segment has lost it.
TEST(VenueDamagedHistory, AMissingSegmentStopsTheStart)
{
  JournalDir dir("damage_missing");
  const ThreeFiles run(dir);
  FileSet badSecond = run.files;
  badSecond[run.secondSnap] = flipped(badSecond[run.secondSnap], 40);
  FileSet badBoth = badSecond;
  badBoth[run.firstSnap] = flipped(badBoth[run.firstSnap], 40);
  const auto lacking = [](FileSet files, const std::string& name)
  {
    files.erase(name);
    return files;
  };
  struct Case
  {
    const char* what;
    FileSet files;
    std::string missing;
    TimedCommands history;           // up to where it is missing
    std::vector<std::string> later;  // the files after it
  };
  const TimedCommands two = joined(run.base, run.one);
  FileSet snapshots = run.without({run.first, run.second});
  snapshots["shard"] = "";
  const std::vector<Case> cases{
      {"of the newest snapshot", run.without({run.second}), run.second, two, {}},
      {"of the newest snapshot, the older files pruned", run.without({"shard", run.firstSnap, run.second}), run.second, two, {}},
      {"of the newest snapshot, only the older one left", snapshots, run.second, two, {}},
      {"of the only snapshot", run.without({run.first, run.second, run.secondSnap}), run.first, run.base, {}},
      {"of the snapshot in use", run.without({run.first, run.secondSnap}), run.first, run.base, {run.second}},
      {"of the snapshot in use, the later snapshot damaged", lacking(badSecond, run.first), run.first, run.base, {run.second, run.secondSnap}},
      {"of a damaged later snapshot", lacking(badSecond, run.second), run.second, two, {}},
      {"no snapshot valid", lacking(badBoth, run.first), run.first, run.base, {run.second, run.secondSnap}},
      {"no snapshot valid, the last segment", lacking(badBoth, run.second), run.second, two, {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    dir.put(c.files);
    ASSERT_NO_FATAL_FAILURE(expectRefusedWithout(dir, c.missing, c.later.empty() ? 0 : 1));

    std::string err;
    {
      ShardOn<> shard(dir);
      shard->allowDamagedHistory(true);
      ASSERT_TRUE(startsWith(shard, err));
      EXPECT_EQ(shard.state(), stateAfter(c.history));
      shard->stop();
    }
    EXPECT_TRUE(aLineHas(err, {"WARN", c.missing, "is missing"})) << err;
    FileSet expected = c.files;
    expected[c.missing] = "";  // made anew, for what comes next
    for (const std::string& name : c.later)
    {
      EXPECT_TRUE(aLineHas(err, {"WARN", name + ".damaged"})) << err;
      expected[name + ".damaged"] = c.files.at(name);
      expected.erase(name);
    }
    ASSERT_EQ(dir.files(), expected);
    ASSERT_NO_FATAL_FAILURE(expectGoesOnFrom(dir, Sync::Off, c.history, c.missing, 0, err));
  }
}

TEST(VenueDamagedHistory, DamageBehindAValidSnapshotIsNotInTheWay)
{
  JournalDir dir("damage_old");
  const ThreeFiles run(dir);
  const TimedCommands all = joined(joined(run.base, run.one), run.two);
  const std::vector<std::pair<const char*, std::string>> broken{
      {"damaged", flipped(run.files.at("shard"), offsetOf(run.base, 2) + 20)},
      {"cut", run.files.at("shard").substr(0, offsetOf(run.base, 2) + 9)},
      {"not a journal", std::string(500, 'x')},
  };
  for (const auto& [what, bytes] : broken)
  {
    SCOPED_TRACE(what);
    FileSet files = run.files;
    files["shard"] = bytes;
    files[run.first] = bytes;
    dir.put(files);
    std::string err;
    ASSERT_NO_FATAL_FAILURE(expectGoesOnFrom(dir, Sync::Off, all, run.second, run.two.size(), err));
    EXPECT_FALSE(aLineHas(err, {"WARN"})) << err;
    EXPECT_EQ(dir.read("shard"), bytes);
    EXPECT_EQ(dir.read(run.first), bytes);
  }
}

// Nothing says that there were commands after the snapshot: a venue is raised
// from a copy of it this way.
TEST(VenueDamagedHistory, ASnapshotOnItsOwnIsEnough)
{
  JournalDir dir("damage_alone");
  const ThreeFiles run(dir);
  const FileSet alone{{run.firstSnap, run.files.at(run.firstSnap)}};
  FileSet besideAnEmptyJournal = alone;
  besideAnEmptyJournal["shard"] = "";
  for (const FileSet& files : {alone, besideAnEmptyJournal})
  {
    dir.put(files);
    std::string err;
    ASSERT_NO_FATAL_FAILURE(expectGoesOnFrom(dir, Sync::Off, run.base, run.first, 0, err));
    EXPECT_FALSE(aLineHas(err, {"WARN"})) << err;
  }
}

// Where one generation is kept, a snapshot and its segment are all there is, so
// the snapshot alone is also what the loss of the segment leaves.
TEST(VenueDamagedHistory, ASnapshotOnItsOwnIsNotEnoughWhereOneGenerationIsKept)
{
  JournalDir dir("damage_alone_one");
  const ThreeFiles run(dir);
  const FileSet whole{{run.firstSnap, run.files.at(run.firstSnap)},
                      {run.first, run.files.at(run.first)}};
  const FileSet alone{{run.firstSnap, run.files.at(run.firstSnap)}};
  FileSet besideAnEmptyJournal = alone;
  besideAnEmptyJournal["shard"] = "";
  const auto startOn = [&](int generations, bool allowed, std::string& err, uint64_t& state)
  {
    CheckpointConfig keep;
    keep.retainGenerations = generations;
    ShardOn<> shard(dir, Sync::Off, false, keep);
    shard->allowDamagedHistory(allowed);
    if (!allowed)
    {
      err = startError<JournalDamageError>(shard);
      return !err.empty();
    }
    const bool started = startsWith(shard, err);
    state = shard.state();
    shard->stop();
    return started;
  };
  for (const int generations : {1, 0})
  {
    for (const FileSet& files : {alone, besideAnEmptyJournal})
    {
      SCOPED_TRACE(std::to_string(generations) + " kept, files " + std::to_string(files.size()));
      dir.put(files);
      std::string err;
      uint64_t state = 0;
      ASSERT_TRUE(startOn(generations, false, err, state));
      EXPECT_NE(err.find(run.first + "' is missing"), std::string::npos) << err;
      EXPECT_NE(err.find("allowDamagedHistory(true)"), std::string::npos) << err;

      ASSERT_TRUE(startOn(generations, true, err, state));
      EXPECT_TRUE(aLineHas(err, {"WARN", run.first, "is missing"})) << err;
      EXPECT_EQ(state, stateAfter(run.base));
    }
    // It was for one start: the segment is there again.
    CheckpointConfig keep;
    keep.retainGenerations = generations;
    ShardOn<> again(dir, Sync::Off, false, keep);
    std::string err;
    ASSERT_TRUE(startsWith(again, err));
    EXPECT_FALSE(aLineHas(err, {"WARN"})) << err;
    EXPECT_EQ(again.state(), stateAfter(run.base));
  }
  dir.put(whole);
  CheckpointConfig keepOne;
  keepOne.retainGenerations = 1;
  ShardOn<> sound(dir, Sync::Off, false, keepOne);
  std::string err;
  ASSERT_TRUE(startsWith(sound, err));
  EXPECT_FALSE(aLineHas(err, {"WARN"})) << err;
  EXPECT_EQ(sound.state(), stateAfter(joined(run.base, run.one)));
}

TEST(VenueDamagedHistory, ARefusedStartCanBeRepeatedOnTheRestoredFile)
{
  JournalDir dir("damage_repeat");
  const ThreeFiles run(dir);
  dir.put(run.files);
  dir.write(run.second, flipped(run.files.at(run.second), offsetOf(run.two, 1) + 20));
  uint64_t state = 0;
  {
    ShardOn<> shard(dir);
    ASSERT_THROW(shard->start(), JournalDamageError);
    ASSERT_THROW(shard->start(), JournalDamageError);
    dir.write(run.second, run.files.at(run.second));
    shard->start();
    ASSERT_TRUE(shard->ready());
    ASSERT_EQ(shard.state(), stateAfter(joined(joined(run.base, run.one), run.two)));
    ASSERT_TRUE(shard.send(order(31)));
    state = shard.state();
    shard->stop();
  }
  ShardOn<> again(dir);
  again->start();
  EXPECT_EQ(again.state(), state);
}

// All that is left is a snapshot that does not validate. The shard makes the
// file it was named for on the way in, and that empty file is not a history
// that began and had nothing in it yet -- not at the second try either.
TEST(VenueDamagedHistory, AnEmptyJournalDoesNotStandInForALostOne)
{
  JournalDir dir("damage_lost");
  const ThreeFiles run(dir);
  FileSet files = run.without({"shard", run.first, run.second, run.secondSnap});
  files[run.firstSnap] = flipped(files[run.firstSnap], files[run.firstSnap].size() / 2);
  dir.put(files);
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    ShardOn<> shard(dir);
    EXPECT_THROW(shard->start(), std::runtime_error) << "attempt " << attempt;
    EXPECT_FALSE(shard->ready());
  }
}

// What is left of the first file has not one record in it. The history began
// there, so what comes later cannot stand for it.
TEST(VenueDamagedHistory, AFirstFileWithoutARecordIsALostOne)
{
  JournalDir dir("damage_stub");
  const ThreeFiles run(dir);
  const std::string base = run.files.at("shard");
  const size_t record = recordSize(run.base.front().second);
  FileSet snapshotOnly{{run.firstSnap, flipped(run.files.at(run.firstSnap), 40)}};
  FileSet segmentsOnly = run.without({"shard", run.firstSnap, run.secondSnap});
  FileSet both = run.without({"shard"});
  both[run.firstSnap] = snapshotOnly[run.firstSnap];
  both[run.secondSnap] = flipped(both[run.secondSnap], 40);

  std::vector<std::pair<std::string, std::string>> stubs{
      {"empty", ""},
      {"first record without its checksum", base.substr(0, record - 4) + zeroes(4)},
      {"first record damaged, whole ones behind", flipped(base, Journal::kHeaderSize + 3)},
      {"zeroes", zeroes(1)},
      {"a page of zeroes", zeroes(4096)},
  };
  for (size_t n = 1; n < record; ++n)
  {
    stubs.emplace_back("cut to " + std::to_string(n) + " bytes", base.substr(0, n));
  }
  for (const auto& [with, rest] : {std::pair<const char*, FileSet>{"a bad snapshot", snapshotOnly},
                                   {"segments", segmentsOnly},
                                   {"both", both}})
  {
    SCOPED_TRACE(with);
    dir.put(rest);
    ASSERT_NO_FATAL_FAILURE(expectNothingToStartFrom(dir));
    for (const auto& [what, bytes] : stubs)
    {
      SCOPED_TRACE(what);
      FileSet files = rest;
      files["shard"] = bytes;
      dir.put(files);
      ASSERT_NO_FATAL_FAILURE(expectNothingToStartFrom(dir));
    }
  }
}

// The files can be an older copy the second time, so nothing of the first
// attempt may be left in the engine.
TEST(VenueDamagedHistory, ARefusedStartAppliesNothing)
{
  JournalDir dir("damage_applied");
  const ThreeFiles run(dir);
  const std::string bad = flipped(run.files.at(run.second), offsetOf(run.two, 1) + 20);
  FileSet behindSnapshot = run.without({"shard", run.first, run.firstSnap});
  behindSnapshot[run.second] = bad;
  FileSet fromTheStart = run.without({run.firstSnap, run.secondSnap});
  fromTheStart[run.second] = bad;
  for (const auto& [what, files] : {std::pair<const char*, FileSet>{"snapshot", behindSnapshot},
                                    {"whole files before the damage", fromTheStart}})
  {
    SCOPED_TRACE(what);
    dir.put(files);
    ShardOn<> shard(dir);
    ASSERT_NE(startError<JournalDamageError>(shard), "");
    // The segment stays, empty: the shard has it open, and Windows does not
    // delete a file that is.
    dir.put({{"shard", run.files.at("shard")}, {run.second, ""}});
    shard->start();
    EXPECT_EQ(shard.state(), stateAfter(run.base));
    EXPECT_EQ(shard->recoveredCommands(), run.base.size());
  }
}

TEST(VenueDamagedHistory, AFileTheSystemDoesNotHandOverIsLeftAlone)
{
  namespace fs = std::filesystem;
  JournalDir dir("damage_unreadable");
  const ThreeFiles run(dir);
  for (const std::string& name : {run.second, run.secondSnap})
  {
    SCOPED_TRACE(name);
    dir.put(run.files);
    fs::permissions(dir.path(name), fs::perms::owner_write);
    if (std::ifstream(dir.path(name)).good())
    {
      GTEST_SKIP() << "this user can read every file";
    }
    {
      ShardOn<> shard(dir);
      if (name == run.second)
      {
        EXPECT_NE(startError<std::runtime_error>(shard).find(name), std::string::npos);
        EXPECT_FALSE(shard->ready());
      }
      else  // the generation before it has the same history
      {
        shard->start();
        EXPECT_EQ(shard.state(), stateAfter(joined(joined(run.base, run.one), run.two)));
      }
    }
    fs::permissions(dir.path(name), fs::perms::owner_read | fs::perms::owner_write);
    EXPECT_EQ(dir.files(), run.files);
  }
}

// ---- going on from the history before the damage -----------------------------

TEST(VenueAllowDamagedHistory, StartsOnTheRecordsBeforeTheDamage)
{
  for (const Sync sync : {Sync::Off, Sync::Group, Sync::Full})
  {
    SCOPED_TRACE(nameOf(sync));
    JournalDir dir("allow_base");
    const ThreeFiles run(dir);
    for (size_t record = 1; record + 1 < run.base.size(); ++record)
    {
      SCOPED_TRACE("record " + std::to_string(record));
      const uint64_t from = offsetOf(run.base, record);
      const std::string bad = flipped(run.files.at("shard"), from + 20);
      dir.put({{"shard", bad}});
      std::string err;
      ASSERT_NO_FATAL_FAILURE(
          expectGoesOnFrom(dir, sync, firstOf(run.base, record), "shard", record, err, true));
      EXPECT_TRUE(aLineHas(err, {"WARN", "shard.damaged"})) << err;
      const FileSet after = dir.files();
      EXPECT_EQ(after.size(), 2u);
      ASSERT_EQ(after.count("shard.damaged"), 1u);
      EXPECT_EQ(after.at("shard.damaged"), bad) << "the damaged file is not kept whole";
    }
  }
}

// Commands behind a hole were applied to a state nobody can rebuild, so the
// files after the damage are put aside, not replayed.
TEST(VenueAllowDamagedHistory, FilesAfterTheDamageArePutAside)
{
  JournalDir dir("allow_later");
  const ThreeFiles run(dir);
  const FileSet noSnapshots = run.without({run.firstSnap, run.secondSnap});
  FileSet badSecond = run.files;
  badSecond[run.secondSnap] = flipped(badSecond[run.secondSnap], 40);
  const uint64_t baseAt = offsetOf(run.base, 2);
  const uint64_t oneAt = offsetOf(run.one, 3);
  struct Case
  {
    const char* what;
    FileSet files;
    std::string file;
    std::string bytes;               // what is wrong with it
    size_t kept;                     // records before that
    TimedCommands history;           // the state to start on
    std::vector<std::string> later;  // the files after it
  };
  const std::string& base = run.files.at("shard");
  const std::string& one = run.files.at(run.first);
  const std::vector<Case> cases{
      {"first file damaged", noSnapshots, "shard", flipped(base, baseAt + 20), 2, firstOf(run.base, 2), {run.first, run.second}},
      {"first file cut", noSnapshots, "shard", base.substr(0, baseAt + 20), 2, firstOf(run.base, 2), {run.first, run.second}},
      {"first file full of zeroes", noSnapshots, "shard", base.substr(0, baseAt) + zeroes(400), 2, firstOf(run.base, 2), {run.first, run.second}},
      {"middle file damaged", noSnapshots, run.first, flipped(one, oneAt + 20), 3, joined(run.base, firstOf(run.one, 3)), {run.second}},
      {"middle file damaged behind its snapshot", badSecond, run.first, flipped(one, oneAt + 20), 3, joined(run.base, firstOf(run.one, 3)), {run.second, run.secondSnap}},
      {"last file damaged", run.files, run.second, flipped(run.files.at(run.second), offsetOf(run.two, 3) + 20), 3, joined(joined(run.base, run.one), firstOf(run.two, 3)), {}},
  };
  for (const Case& c : cases)
  {
    SCOPED_TRACE(c.what);
    FileSet files = c.files;
    files[c.file] = c.bytes;
    dir.put(files);

    std::string err;
    {
      ShardOn<> shard(dir);
      shard->allowDamagedHistory(true);
      ASSERT_TRUE(startsWith(shard, err));
      EXPECT_EQ(shard.state(), stateAfter(c.history));
      FileSet expected = files;
      expected[c.file] = c.bytes.substr(0, offsetOf(c.history, c.history.size()) -
                                               offsetOf(c.history, c.history.size() - c.kept));
      expected[c.file + ".damaged"] = c.bytes;
      for (const std::string& name : c.later)
      {
        expected[name + ".damaged"] = files[name];
        expected.erase(name);
      }
      EXPECT_EQ(dir.files(), expected);
      shard->stop();
    }
    EXPECT_TRUE(aLineHas(err, {"WARN", c.file + ".damaged"})) << err;
    for (const std::string& name : c.later)
    {
      EXPECT_TRUE(aLineHas(err, {"WARN", name + ".damaged"})) << err;
    }

    const FileSet aside = dir.files();
    ASSERT_NO_FATAL_FAILURE(
        expectGoesOnFrom(dir, Sync::Off, c.history, c.file, c.kept, err));
    for (const auto& [name, bytes] : aside)
    {
      if (name != c.file)
      {
        EXPECT_EQ(dir.read(name), bytes) << name;
      }
    }
  }
}

// The damage is cut out last. With a later segment still in its place and the
// damage gone, the next start would replay a history with a hole.
TEST(VenueAllowDamagedHistory, ALaterFileThatCannotBeRenamedLeavesTheDamageInPlace)
{
  LRVX_SKIP_WITHOUT_POSIX_FILES();
  JournalDir dir("allow_rename");
  const ThreeFiles run(dir);
  // ".damaged" makes the segment's name longer than a name can be, and not the
  // first file's.
  constexpr size_t kLongestName = 255;
  const std::string suffix = run.second.substr(std::string("shard").size());
  const std::string base(kLongestName - suffix.size() - std::string(".damaged").size() + 1, 'b');
  const FileSet files{{base, flipped(run.files.at("shard"), offsetOf(run.base, 2) + 20)},
                      {base + run.first.substr(5), run.files.at(run.first)},
                      {base + suffix, run.files.at(run.second)}};
  dir.put(files);
  if (dir.files() != files)
  {
    GTEST_SKIP() << "no names of " << kLongestName << " bytes here";
  }
  using Shard = ShardOn<>::Shard;
  for (const bool allow : {true, false, true})
  {
    SCOPED_TRACE(allow ? "allowed" : "not allowed");
    const auto shard = std::make_unique<Shard>(journalConfig(), dir.path(base), MatchingBook{},
                                               Sync::Off, dir.clock(), 0, keepEverything());
    shard->allowDamagedHistory(allow);
    if (allow)
    {
      EXPECT_THROW(shard->start(), std::runtime_error);
    }
    else
    {
      EXPECT_THROW(shard->start(), JournalDamageError);
    }
    EXPECT_FALSE(shard->ready());
    ASSERT_EQ(dir.files(), files);
  }
}

TEST(VenueAllowDamagedHistory, EarlierDamagedFilesAreNotOverwritten)
{
  JournalDir dir("allow_taken");
  const ThreeFiles run(dir);
  FileSet files = run.without({run.firstSnap, run.secondSnap});
  files["shard"] = flipped(files["shard"], offsetOf(run.base, 2) + 20);
  files["shard.damaged"] = "kept from the first time";
  files["shard.damaged.1"] = "and from the second";
  files[run.first + ".damaged"] = "and this one";
  dir.put(files);
  ShardOn<> shard(dir);
  shard->allowDamagedHistory(true);
  std::string err;
  ASSERT_TRUE(startsWith(shard, err));

  FileSet expected = files;
  expected["shard"] = files["shard"].substr(0, offsetOf(run.base, 2));
  expected["shard.damaged.2"] = files["shard"];
  expected[run.first + ".damaged.1"] = files[run.first];
  expected[run.second + ".damaged"] = files[run.second];
  expected.erase(run.first);
  expected.erase(run.second);
  EXPECT_EQ(dir.files(), expected);
  EXPECT_TRUE(aLineHas(err, {"WARN", "shard.damaged.2"})) << err;
  EXPECT_TRUE(aLineHas(err, {"WARN", run.first + ".damaged.1"})) << err;
}

// Damage, going on, damage again: each time one more file is kept.
TEST(VenueAllowDamagedHistory, CanBeUsedAgain)
{
  JournalDir dir("allow_twice");
  {
    ShardOn<> shard(dir);
    shard->start();
    for (OrderId id = 1; id <= 6; ++id)
    {
      ASSERT_TRUE(shard.send(order(id)));
    }
    shard->stop();
  }
  for (const std::string name : {"shard.damaged", "shard.damaged.1", "shard.damaged.2"})
  {
    SCOPED_TRACE(name);
    const TimedCommands all = dir.commandsIn("shard");
    const size_t record = all.size() - 2;
    const std::string bad = flipped(dir.read("shard"), offsetOf(all, record) + 20);
    dir.write("shard", bad);
    std::string err;
    ASSERT_NO_FATAL_FAILURE(
        expectGoesOnFrom(dir, Sync::Off, firstOf(all, record), "shard", record, err, true));
    ASSERT_EQ(dir.read(name), bad);
  }
}

TEST(VenueAllowDamagedHistory, CheckpointsLaterLeaveTheKeptFilesAlone)
{
  JournalDir dir("allow_prune");
  const ThreeFiles run(dir);
  FileSet files = run.without({run.firstSnap, run.secondSnap});
  files["shard"] = flipped(files["shard"], offsetOf(run.base, 2) + 20);
  dir.put(files);
  CheckpointConfig keepOne;
  keepOne.retainGenerations = 1;
  uint64_t state = 0;
  {
    ShardOn<> shard(dir, Sync::Off, false, keepOne);
    shard->allowDamagedHistory(true);
    std::string err;
    ASSERT_TRUE(startsWith(shard, err));
    for (OrderId id = 301; id < 304; ++id)
    {
      ASSERT_TRUE(shard.send(order(id)));
      ASSERT_TRUE(shard->checkpointNow());
    }
    state = shard.state();
    shard->stop();
  }
  EXPECT_EQ(dir.read("shard.damaged"), files["shard"]);
  EXPECT_EQ(dir.read(run.first + ".damaged"), files[run.first]);
  EXPECT_EQ(dir.read(run.second + ".damaged"), files[run.second]);
  ShardOn<> again(dir);
  std::string err;
  ASSERT_TRUE(startsWith(again, err));
  EXPECT_EQ(again.state(), state);
  EXPECT_TRUE(again.rests(1) && again.rests(301) && again.rests(303));
  EXPECT_FALSE(again.rests(11));
}

TEST(VenueAllowDamagedHistory, IsOffUnlessAskedFor)
{
  JournalDir dir("allow_off");
  const ThreeFiles run(dir);
  FileSet files = run.files;
  files[run.second] = flipped(files[run.second], offsetOf(run.two, 1) + 20);
  dir.put(files);
  ShardOn<> shard(dir);
  shard->allowDamagedHistory(true);
  shard->allowDamagedHistory(false);
  EXPECT_NE(startError<JournalDamageError>(shard), "");
  EXPECT_FALSE(shard->ready());
  EXPECT_EQ(dir.files(), files);
}

// A foreign record is sound, and so is what follows it: another build reads
// them. Cutting the file there would throw good history away.
TEST(VenueAllowDamagedHistory, DoesNotCutAFileInAnotherFormat)
{
  JournalDir dir("allow_foreign");
  const ThreeFiles run(dir);
  const auto with = [](std::string record, size_t at, uint8_t value)
  {
    record[at] = static_cast<char>(value);
    return resigned(record);
  };
  const std::string record = recordBytes(dir, order(77), dir.nextTs());
  const std::vector<std::pair<const char*, std::string>> foreign{
      {"another version", with(record, 8, kVersionedMark | (kRecordVersion - 2))},
      {"unknown command", with(record, 9, 0xFE)},
  };
  ASSERT_EQ(Journal::expectedBodySizeForTag(0xFE), 0u);
  for (const auto& [what, bytes] : foreign)
  {
    for (const std::string& name : {std::string("shard"), run.first, run.second})
    {
      SCOPED_TRACE(std::string(what) + " in " + name);
      FileSet files = run.without({run.firstSnap, run.secondSnap});
      files[name] += bytes + record;
      dir.put(files);
      ShardOn<> shard(dir);
      shard->allowDamagedHistory(true);
      EXPECT_NE(startError<JournalFormatError>(shard), "");
      EXPECT_FALSE(shard->ready());
      ASSERT_EQ(dir.files(), files);
    }
  }
}

TEST(VenueAllowDamagedHistory, ChangesNothingOnSoundFiles)
{
  JournalDir dir("allow_sound");
  const ThreeFiles run(dir);
  const TimedCommands all = joined(joined(run.base, run.one), run.two);
  for (const FileSet& files : {run.files, run.without({run.firstSnap, run.secondSnap})})
  {
    dir.put(files);
    ShardOn<> shard(dir);
    shard->allowDamagedHistory(true);
    std::string err;
    ASSERT_TRUE(startsWith(shard, err));
    EXPECT_FALSE(aLineHas(err, {"WARN"})) << err;
    EXPECT_EQ(shard.state(), stateAfter(all));
    EXPECT_EQ(dir.files(), files);
  }
}

TEST(VenueAllowDamagedHistory, KeptFilesAreNoGenerations)
{
  JournalDir dir("allow_scan");
  dir.put({{"shard", ""},
           {"shard.damaged", ""},
           {"shard.damaged.1", ""},
           {"shard.journal.5", ""},
           {"shard.journal.6.damaged", ""},
           {"shard.journal.6.damaged.1", ""},
           {"shard.snapshot.7.damaged", ""},
           {"shard.snapshot.7.damaged.12", ""},
           {"shard.snapshot.4", ""}});
  const auto g = SequencedShard<>::scanGenerations(dir.base());
  EXPECT_EQ(g.segments, std::vector<int64_t>{5});
  EXPECT_EQ(g.snapshots, std::vector<int64_t>{4});
}

// ---- a window replayed out of the files --------------------------------------

namespace
{
WindowResult windowOf(const JournalDir& dir, const std::string& snapshot,
                      const std::vector<std::string>& segments)
{
  std::vector<std::string> paths;
  for (const std::string& s : segments)
  {
    paths.push_back(dir.path(s));
  }
  WindowQuery all;
  all.toNs = INT64_MAX;
  return replayWindow(journalConfig(), snapshot.empty() ? "" : dir.path(snapshot), paths, all);
}
}  // namespace

TEST(VenueWindowOnDamagedFiles, DamageIsAnErrorNotAShorterAnswer)
{
  JournalDir dir("window_damage");
  const ThreeFiles run(dir);
  const std::vector<std::string> names{"shard", run.first, run.second};
  const std::vector<const TimedCommands*> commands{&run.base, &run.one, &run.two};
  ASSERT_EQ(windowOf(dir, "", names).recordsReplayed, 17u);
  for (size_t i = 0; i < names.size(); ++i)
  {
    for (size_t record = 1; record + 1 < commands[i]->size(); ++record)
    {
      SCOPED_TRACE(names[i] + ", record " + std::to_string(record));
      const uint64_t at = offsetOf(*commands[i], record) + 20;
      dir.put(run.files);
      dir.write(names[i], flipped(run.files.at(names[i]), at));
      EXPECT_THROW(windowOf(dir, "", names), JournalDamageError);
    }
  }
}

TEST(VenueWindowOnDamagedFiles, OnlyTheLastSegmentMayBeCutShort)
{
  JournalDir dir("window_torn");
  const ThreeFiles run(dir);
  const std::vector<std::string> names{run.first, run.second};
  const uint64_t firstAt = offsetOf(run.one, 5);
  const uint64_t secondAt = offsetOf(run.two, 4);
  const WindowResult whole = windowOf(dir, run.firstSnap, names);
  dir.write(run.second, run.files.at(run.second).substr(0, secondAt));
  const WindowResult shorter = windowOf(dir, run.firstSnap, names);
  ASSERT_EQ(shorter.recordsReplayed + 1, whole.recordsReplayed);
  EXPECT_EQ(whole.tornTail, "");
  EXPECT_EQ(shorter.tornTail, "") << "it ends on a whole record";

  for (size_t n = 1; n < recordSize(run.one.back().second); ++n)
  {
    dir.put(run.files);
    dir.write(run.first, run.files.at(run.first).substr(0, firstAt + n));
    EXPECT_THROW(windowOf(dir, run.firstSnap, names), JournalDamageError) << n << " bytes left";
  }
  dir.put(run.files);
  dir.write(run.first, run.files.at(run.first) + zeroes(300));
  EXPECT_THROW(windowOf(dir, run.firstSnap, names), JournalDamageError) << "zeroes";

  dir.put(run.files);
  std::vector<std::string> tails{zeroes(3), zeroes(300)};
  for (size_t n = 1; n < recordSize(run.two.back().second); ++n)
  {
    tails.push_back(run.files.at(run.second).substr(secondAt, n));
  }
  for (const std::string& tail : tails)
  {
    SCOPED_TRACE(std::to_string(tail.size()) + " bytes left");
    const std::string bytes = run.files.at(run.second).substr(0, secondAt) + tail;
    dir.write(run.second, bytes);
    WindowResult got;
    ASSERT_NO_THROW(got = windowOf(dir, run.firstSnap, names));
    EXPECT_EQ(got.recordsReplayed, shorter.recordsReplayed);
    EXPECT_EQ(got.streamDigest, shorter.streamDigest);
    EXPECT_TRUE(aLineHas(got.tornTail, {run.second}, {4, secondAt, tail.size()}, {dir.base()}))
        << "not said where the last segment ends: " << got.tornTail;
    ASSERT_EQ(dir.read(run.second), bytes) << "a reader changed the file";
  }
}

TEST(VenueWindowOnDamagedFiles, ASnapshotWithoutItsLastRecordIsAnError)
{
  JournalDir dir("window_snap");
  const ThreeFiles run(dir);
  const std::string good = run.files.at(run.firstSnap);
  const TimedCommands records = dir.commandsIn(run.firstSnap);
  ASSERT_GT(records.size(), 5u);
  ASSERT_NO_THROW(windowOf(dir, run.firstSnap, {run.first, run.second}));
  for (size_t n = 0; n < records.size(); ++n)
  {
    for (const size_t more : {0, 9})
    {
      SCOPED_TRACE(std::to_string(n) + " records and " + std::to_string(more) + " bytes");
      dir.write(run.firstSnap, good.substr(0, offsetOf(records, n) + more));
      EXPECT_THROW(windowOf(dir, run.firstSnap, {run.first, run.second}), JournalDamageError);
    }
  }
}

// An empty answer for a mistyped name would read as "nothing happened".
TEST(VenueWindowOnDamagedFiles, AFileThatIsNotThereIsAnError)
{
  JournalDir dir("window_missing");
  const ThreeFiles run(dir);
  struct Case
  {
    std::string snapshot;
    std::vector<std::string> segments;
  };
  const std::vector<Case> cases{{"nothing", {run.first, run.second}},
                                {"nothing", {}},
                                {run.firstSnap, {"nothing", run.second}},
                                {run.firstSnap, {run.first, "nothing"}},
                                {"", {"nothing"}}};
  for (const Case& c : cases)
  {
    SCOPED_TRACE("snapshot '" + c.snapshot + "', segments " + std::to_string(c.segments.size()));
    std::string why;
    try
    {
      windowOf(dir, c.snapshot, c.segments);
    }
    catch (const std::runtime_error& e)
    {
      why = e.what();
    }
    EXPECT_TRUE(aLineHas(why, {dir.path("nothing"), "does not exist"})) << why;
  }
}
