/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A crash in the middle of an append leaves the end of the journal cut short,
 * or full of zeroes. A shard started on such a file drops that tail and goes
 * on, and nothing it accepts afterwards is lost behind it.
 */

#include "support/journal_files.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;
using namespace lrvx::venue::test;

namespace
{

using Sync = Journal::Sync;
using Tail = Journal::Tail;

// The three kinds of record that differ in shape: an ordinary command, the
// shortest one there is, and the one whose length varies.
struct Kind
{
  const char* name;
  InboundCommand cmd;
};
std::vector<Kind> recordKinds()
{
  return {{"order", order(77)}, {"time tick", timeTick()}, {"ladder", ladder(7000)}};
}

// Every length up to several records, then whole pages.
std::vector<size_t> zeroTails()
{
  std::vector<size_t> n;
  for (size_t i = 1; i <= 700; ++i)
  {
    n.push_back(i);
  }
  n.insert(n.end(), {4096, 65536, 1u << 20});
  return n;
}

}  // namespace

// ---- reading -----------------------------------------------------------------

TEST(VenueJournalRead, ZeroesBehindTheRecordsAreATornTailOfAnyLength)
{
  JournalDir dir("zero_tail");
  const std::string intact = recordBytes(dir, order(1), 10) + recordBytes(dir, ladder(100), 20) +
                             recordBytes(dir, timeTick(), 30);
  for (const size_t n : zeroTails())
  {
    dir.write("log", intact + zeroes(n));
    const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
    ASSERT_EQ(r.tail, Tail::Torn) << n << " zero bytes";
    ASSERT_EQ(r.stopOffset, intact.size()) << n << " zero bytes";
    ASSERT_EQ(r.records.size(), 3u) << n << " zero bytes";
  }
}

TEST(VenueJournalRead, AFileOfZeroesIsAnEmptyTornOne)
{
  JournalDir dir("zero_file");
  for (const size_t n : zeroTails())
  {
    dir.write("log", zeroes(n));
    Journal::LoadReport r;
    ASSERT_NO_THROW(r = Journal::loadReported(dir.path("log"))) << n << " zero bytes";
    ASSERT_EQ(r.tail, Tail::Torn) << n << " zero bytes";
    ASSERT_EQ(r.stopOffset, 0u) << n << " zero bytes";
    ASSERT_TRUE(r.records.empty()) << n << " zero bytes";
  }
}

// The tail is longer than any record, so whatever the odd byte turns the
// record's length into there are bytes behind it.
TEST(VenueJournalRead, OneOtherByteAmongTheZeroesIsDamage)
{
  // Within the first 18 bytes it can be the beginning of a record that the
  // crash cut short: an empty body between the header and the checksum.
  constexpr size_t kEmptyRecord = 18;
  JournalDir dir("odd_byte");
  const std::string intact = recordBytes(dir, order(1), 10) + recordBytes(dir, timeTick(), 20);
  for (size_t at = 0; at < 600; ++at)
  {
    std::string tail = zeroes(600);
    tail[at] = 1;
    dir.write("log", intact + tail);
    const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
    ASSERT_EQ(r.tail, at < kEmptyRecord ? Tail::Torn : Tail::Corrupt) << "byte " << at;
    ASSERT_EQ(r.stopOffset, intact.size()) << "byte " << at;
    ASSERT_EQ(r.records.size(), 2u) << "byte " << at;

    dir.write("log", tail);
    ASSERT_THROW(Journal::loadReported(dir.path("log")), JournalFormatError) << "byte " << at;
  }
}

// A length reaching past the end of the file is how a cut record looks, and
// what follows a cut record is thrown away.
TEST(VenueJournalRead, ALengthThatRottedNearTheEndIsDamage)
{
  JournalDir dir("odd_length");
  const std::string first = recordBytes(dir, order(1), 10);
  const std::string last = recordBytes(dir, timeTick(), 30);
  for (const InboundCommand& cmd : {ladder(1000), order(2), timeTick()})
  {
    const std::string good = recordBytes(dir, cmd, 20);
    for (size_t bit = 0; bit < 32; ++bit)
    {
      SCOPED_TRACE("tag " + std::to_string(good[9]) + ", bit " + std::to_string(bit));
      std::string bad = good;
      char& byte = bad[10 + bit / 8];
      byte = static_cast<char>(byte ^ (1 << (bit % 8)));
      dir.write("log", first + bad + last);
      const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
      ASSERT_EQ(r.tail, Tail::Corrupt);
      ASSERT_EQ(r.stopOffset, first.size());
      ASSERT_EQ(r.records.size(), 1u);
    }
  }
}

TEST(VenueJournalRead, AByteFarBehindTheRecordsIsDamageToo)
{
  JournalDir dir("far_byte");
  const std::string intact = recordBytes(dir, order(1), 10);
  for (const size_t n : {70'000u, 1u << 20})
  {
    dir.write("log", intact + zeroes(n) + "x");
    const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
    EXPECT_EQ(r.tail, Tail::Corrupt) << n << " zero bytes before it";
    EXPECT_EQ(r.stopOffset, intact.size());
  }
}

// A cut record is one this build could have been writing. Anything else that
// ends early was not cut there by a crash.
TEST(VenueJournalRead, AShortRecordWithAHeaderNobodyWritesIsDamage)
{
  JournalDir dir("short_odd");
  const std::string first = recordBytes(dir, order(1), 10);
  const std::string cut = recordBytes(dir, order(2), 20).substr(0, 60);
  std::string version = cut;
  version[8] = static_cast<char>(version[8] ^ 1);
  std::string tag = cut;
  tag[9] = static_cast<char>(0xFE);
  std::string emptyBody = tag.substr(0, Journal::kHeaderSize);
  emptyBody.replace(10, 4, zeroes(4));
  ASSERT_EQ(Journal::expectedBodySizeForTag(0xFE), 0u);
  const std::vector<std::pair<const char*, std::string>> tails{
      {"another version", version},
      {"unknown command", tag},
      {"unknown command, header only", emptyBody},
      {"unknown command, zeroes behind it", tag.substr(0, Journal::kHeaderSize) + zeroes(20)},
  };
  for (const auto& [what, tail] : tails)
  {
    SCOPED_TRACE(what);
    dir.write("log", first + tail);
    const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
    EXPECT_EQ(r.tail, Tail::Corrupt);
    EXPECT_EQ(r.stopOffset, first.size());
    EXPECT_EQ(r.records.size(), 1u);
    EXPECT_FALSE(r.firstRecordBad) << "the first record is sound";
  }
}

namespace
{

// The file reads as nothing because its first record is bad: loadReported says
// so, and loadTimed, which has no way to, throws.
void expectFirstRecordBad(const JournalDir& dir, const std::string& bytes, Tail tail)
{
  dir.write("log", bytes);
  Journal::LoadReport r;
  ASSERT_NO_THROW(r = Journal::loadReported(dir.path("log")));
  ASSERT_TRUE(r.records.empty());
  ASSERT_TRUE(r.firstRecordBad);
  ASSERT_EQ(r.tail, tail);
  ASSERT_EQ(r.stopOffset, 0u);
  ASSERT_EQ(r.fileSize, bytes.size());
  ASSERT_THROW(Journal::loadTimed(dir.path("log")), JournalFormatError);
}

}  // namespace

TEST(VenueJournalRead, ABadFirstRecordIsSaidWithWhatFollowsIt)
{
  JournalDir dir("first_bad");
  const std::string next = recordBytes(dir, order(2), 20);
  for (const Kind& kind : recordKinds())
  {
    const std::string good = recordBytes(dir, kind.cmd, 10);
    std::vector<std::pair<std::string, std::string>> bad{
        {"no checksum", good.substr(0, good.size() - 4) + zeroes(4)},
        {"second half missing", good.substr(0, good.size() / 2) + zeroes(good.size() - good.size() / 2)},
    };
    for (size_t at = 0; at < good.size(); ++at)
    {
      if (at < 8 || at == 9 || at >= Journal::kHeaderSize)  // all but the version and the length
      {
        bad.emplace_back("byte " + std::to_string(at), flipped(good, at));
      }
    }
    for (const auto& [what, record] : bad)
    {
      SCOPED_TRACE(std::string(kind.name) + ", " + what);
      ASSERT_NO_FATAL_FAILURE(expectFirstRecordBad(dir, record, Tail::Torn));
      ASSERT_NO_FATAL_FAILURE(expectFirstRecordBad(dir, record + zeroes(300), Tail::Torn));
      ASSERT_NO_FATAL_FAILURE(expectFirstRecordBad(dir, record + next, Tail::Corrupt));
    }
  }
}

// With its length wrong there is no telling where the first record ends, only
// that it is bad.
TEST(VenueJournalRead, AFirstRecordWithARottedLengthIsNotAnEmptyHistory)
{
  JournalDir dir("first_length");
  const std::string next = recordBytes(dir, order(2), 20);
  for (const Kind& kind : recordKinds())
  {
    const std::string good = recordBytes(dir, kind.cmd, 10);
    for (size_t bit = 0; bit < 32; ++bit)
    {
      SCOPED_TRACE(std::string(kind.name) + ", bit " + std::to_string(bit));
      std::string bad = good;
      char& byte = bad[10 + bit / 8];
      byte = static_cast<char>(byte ^ (1 << (bit % 8)));
      ASSERT_NO_FATAL_FAILURE(expectFirstRecordBad(dir, bad + next, Tail::Corrupt));
    }
  }
}

TEST(VenueJournalRead, AFileCutInsideItsFirstRecordIsAnEmptyHistory)
{
  JournalDir dir("first_cut");
  for (const Kind& kind : recordKinds())
  {
    const std::string good = recordBytes(dir, kind.cmd, 10);
    for (size_t n = 0; n < good.size(); ++n)
    {
      SCOPED_TRACE(std::string(kind.name) + " cut to " + std::to_string(n) + " bytes");
      for (const std::string& bytes : {good.substr(0, n), zeroes(n)})
      {
        dir.write("log", bytes);
        const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
        ASSERT_EQ(r.tail, n == 0 ? Tail::Intact : Tail::Torn);
        ASSERT_FALSE(r.firstRecordBad);
        ASSERT_TRUE(r.records.empty());
        ASSERT_TRUE(Journal::loadTimed(dir.path("log")).empty());
      }
    }
  }
}

TEST(VenueJournalRead, ABadFirstRecordOfAnotherVersionIsRefusedByBothReaders)
{
  JournalDir dir("first_foreign");
  std::string foreign = recordBytes(dir, order(1), 10);
  foreign[8] = static_cast<char>(foreign[8] ^ 1);
  for (const std::string& bytes : {foreign, foreign + zeroes(300), foreign.substr(0, 60),
                                   foreign + recordBytes(dir, order(2), 20)})
  {
    SCOPED_TRACE(std::to_string(bytes.size()) + " bytes");
    dir.write("log", bytes);
    EXPECT_THROW(Journal::loadReported(dir.path("log")), JournalFormatError);
    EXPECT_THROW(Journal::loadTimed(dir.path("log")), JournalFormatError);
  }
}

// Such a record is all there, so no crash cut it short.
TEST(VenueJournalRead, ALengthItsCommandCannotHaveIsDamageAtTheEndToo)
{
  JournalDir dir("odd_body");
  const std::string first = recordBytes(dir, order(1), 10);
  std::vector<std::pair<std::string, std::string>> odd{
      {"miscounted ladder", miscountedLadder(dir, 7000, 20)}};
  for (const Kind& kind : recordKinds())
  {
    odd.emplace_back(std::string(kind.name) + ", one byte longer",
                     oneByteLonger(recordBytes(dir, kind.cmd, 20)));
  }
  for (const auto& [what, record] : odd)
  {
    for (const std::string& behind : {std::string{}, zeroes(300), first})
    {
      SCOPED_TRACE(what + ", " + std::to_string(behind.size()) + " bytes behind it");
      dir.write("log", first + record + behind);
      const Journal::LoadReport r = Journal::loadReported(dir.path("log"));
      ASSERT_EQ(r.tail, Tail::Corrupt);
      ASSERT_EQ(r.stopOffset, first.size());
      ASSERT_EQ(r.records.size(), 1u);
      ASSERT_FALSE(r.firstRecordBad);
      ASSERT_NO_FATAL_FAILURE(expectFirstRecordBad(dir, record + behind, Tail::Corrupt));
    }
  }
}

// ---- a torn tail at the start ------------------------------------------------

enum class Place
{
  Base,     // the file the caller named, before any checkpoint
  Segment,  // the segment a checkpoint opened
};

class VenueTornTail : public ::testing::TestWithParam<std::tuple<Sync, Place>>
{
 protected:
  Sync sync() const { return std::get<0>(GetParam()); }
  bool inSegment() const { return std::get<1>(GetParam()) == Place::Segment; }

  // What a run of the shard left on disk: five commands, or eight across a
  // checkpoint, then `last`.
  struct Run
  {
    FileSet files;
    TimedCommands all;    // `last` included
    std::string live;     // the file `last` went to
    size_t inLive{0};     // records there, `last` included
    std::string bytes;    // of that file
    uint64_t cutFrom{0};  // where `last` begins
  };

  Run runEndingIn(const JournalDir& dir, const InboundCommand& last, bool lastIsFirst = false)
  {
    Run run;
    dir.put({});
    run.live = "shard";
    ShardOn<> shard(dir, sync());
    shard->start();
    if (inSegment() || !lastIsFirst)
    {
      for (const InboundCommand& c : {order(1), ladder(1000), order(2), timeTick(), order(3)})
      {
        EXPECT_TRUE(shard.send(c));
      }
    }
    if (inSegment())
    {
      run.live = JournalDir::segmentName(dir.nextTs());
      EXPECT_TRUE(shard->checkpointNow());
      if (!lastIsFirst)
      {
        EXPECT_TRUE(shard.send(order(4)));
        EXPECT_TRUE(shard.send(ladder(2000)));
      }
    }
    EXPECT_TRUE(shard.send(last));
    shard->stop();
    run.files = dir.files();
    run.bytes = run.files[run.live];
    const TimedCommands live = dir.commandsIn(run.live);
    run.inLive = live.size();
    run.all = inSegment() ? joined(dir.commandsIn("shard"), live) : live;
    run.cutFrom = offsetOf(live, live.size() - 1);
    return run;
  }

  // The run again with `tail` in place of its last record.
  void expectTailDropped(const JournalDir& dir, const Run& run, const std::string& tail)
  {
    FileSet files = run.files;
    files[run.live] = run.bytes.substr(0, run.cutFrom) + tail;
    dir.put(files);
    std::string err;
    ASSERT_NO_FATAL_FAILURE(expectGoesOnFrom(dir, sync(), firstOf(run.all, run.all.size() - 1),
                                             run.live, run.inLive - 1, err));
    ASSERT_TRUE(aLineHas(err, {"WARN", run.live}, {run.inLive - 1, run.cutFrom, tail.size()},
                         {dir.base()}))
        << "no warning with the file, the record, the offset and the bytes dropped in: " << err;
  }
};

INSTANTIATE_TEST_SUITE_P(EveryModeAndFile, VenueTornTail,
                         ::testing::Combine(::testing::Values(Sync::Off, Sync::Group, Sync::Full),
                                            ::testing::Values(Place::Base, Place::Segment)),
                         [](const auto& info)
                         {
                           return std::string(nameOf(std::get<0>(info.param))) +
                                  (std::get<1>(info.param) == Place::Base ? "Base" : "Segment");
                         });

TEST_P(VenueTornTail, ARecordCutAtAnyLengthIsDroppedAndTheShardGoesOn)
{
  JournalDir dir("torn_cut");
  for (const Kind& kind : recordKinds())
  {
    const Run run = runEndingIn(dir, kind.cmd);
    const std::string record = run.bytes.substr(run.cutFrom);
    ASSERT_EQ(record.size(), recordSize(kind.cmd));
    ASSERT_NE(stateAfter(run.all), stateAfter(firstOf(run.all, run.all.size() - 1)))
        << "the state must tell whether the last record was applied";
    for (size_t n = 1; n < record.size(); ++n)
    {
      SCOPED_TRACE(std::string(kind.name) + " cut to " + std::to_string(n) + " bytes");
      ASSERT_NO_FATAL_FAILURE(expectTailDropped(dir, run, record.substr(0, n)));
    }
  }
}

TEST_P(VenueTornTail, AWholeLastRecordWithAWrongChecksumIsDropped)
{
  JournalDir dir("torn_crc");
  for (const Kind& kind : recordKinds())
  {
    const Run run = runEndingIn(dir, kind.cmd);
    const std::string record = run.bytes.substr(run.cutFrom);
    for (const size_t at : {size_t{0}, Journal::kHeaderSize, record.size() - 1})
    {
      SCOPED_TRACE(std::string(kind.name) + ", byte " + std::to_string(at));
      ASSERT_NO_FATAL_FAILURE(expectTailDropped(dir, run, flipped(record, at)));
    }
  }
}

TEST_P(VenueTornTail, ZeroesBehindTheRecordsAreDropped)
{
  JournalDir dir("torn_zero");
  const Run run = runEndingIn(dir, order(77));
  for (const size_t n : {1, 13, 14, 17, 18, 19, 40, 300, 4096, 65536})
  {
    SCOPED_TRACE(std::to_string(n) + " zero bytes");
    ASSERT_NO_FATAL_FAILURE(expectTailDropped(dir, run, zeroes(n)));
  }
}

// A crash, a start, some work and a crash again, over and over: what each run
// accepted has to be there at the end.
TEST_P(VenueTornTail, CrashAfterCrashLosesNothingThatWasAccepted)
{
  JournalDir dir("torn_again");
  const Run run = runEndingIn(dir, order(77));
  std::set<OrderId> accepted{1, 2, 3, 77};
  TimedCommands all = run.all;
  size_t inLive = run.inLive;
  const std::vector<Kind> kinds = recordKinds();
  for (size_t round = 0; round < 12; ++round)
  {
    SCOPED_TRACE("crash " + std::to_string(round));
    const std::string record = recordBytes(dir, kinds[round % 3].cmd, dir.nextTs());
    const std::string tail = round % 4 == 3 ? zeroes(100 + round)
                                            : record.substr(0, 1 + round * 7 % (record.size() - 1));
    dir.write(run.live, dir.read(run.live) + tail);

    ShardOn<> shard(dir, sync());
    std::string err;
    ASSERT_TRUE(startsWith(shard, err));
    ASSERT_TRUE(aLineHas(err, {"WARN", run.live}, {tail.size()}, {dir.base()})) << err;
    ASSERT_EQ(shard.state(), stateAfter(all));
    const OrderId id = 400 + round;
    ASSERT_TRUE(shard.send(order(id)));
    ASSERT_TRUE(shard.send(round % 2 == 0 ? timeTick() : ladder(10'000 + 1000 * round)));
    accepted.insert(id);
    shard->stop();
    const TimedCommands live = dir.commandsIn(run.live);
    inLive += 2;
    ASSERT_EQ(live.size(), inLive);
    all.insert(all.end(), live.end() - 2, live.end());
  }
  ShardOn<> last(dir, sync());
  std::string err;
  ASSERT_TRUE(startsWith(last, err));
  EXPECT_FALSE(aLineHas(err, {"WARN"})) << err;
  EXPECT_EQ(last.state(), stateAfter(all));
  for (const OrderId id : accepted)
  {
    EXPECT_TRUE(last.rests(id)) << "order " << id;
  }
}

// The crash came inside the first append to the file, so nothing of it is left.
TEST_P(VenueTornTail, AFileWithOnlyATornRecordIsEmptied)
{
  JournalDir dir("torn_first");
  for (const Kind& kind : recordKinds())
  {
    const Run run = runEndingIn(dir, kind.cmd, true);
    ASSERT_EQ(run.cutFrom, 0u);
    for (size_t n = 1; n < run.bytes.size(); ++n)
    {
      SCOPED_TRACE(std::string(kind.name) + " cut to " + std::to_string(n) + " bytes");
      ASSERT_NO_FATAL_FAILURE(expectTailDropped(dir, run, run.bytes.substr(0, n)));
    }
  }
  const Run run = runEndingIn(dir, order(77), true);
  for (const size_t n : {1, 14, 18, 19, 300, 4096})
  {
    SCOPED_TRACE(std::to_string(n) + " zero bytes");
    ASSERT_NO_FATAL_FAILURE(expectTailDropped(dir, run, zeroes(n)));
  }
}

// The length of the first record reached the disk and its data did not, or not
// all of it.
TEST_P(VenueTornTail, AWholeFirstRecordWithAWrongChecksumIsDropped)
{
  JournalDir dir("torn_first_crc");
  for (const Kind& kind : recordKinds())
  {
    const Run run = runEndingIn(dir, kind.cmd, true);
    const std::string& record = run.bytes;
    ASSERT_EQ(record.size(), recordSize(kind.cmd));
    const size_t half = record.size() / 2;
    const std::vector<std::pair<const char*, std::string>> tails{
        {"no checksum", record.substr(0, record.size() - 4) + zeroes(4)},
        {"second half missing", record.substr(0, half) + zeroes(record.size() - half)},
        {"last byte missing", record.substr(0, record.size() - 1)},
        {"last byte wrong", flipped(record, record.size() - 1)},
        {"no checksum, zeroes behind", record.substr(0, record.size() - 4) + zeroes(400)},
    };
    for (const auto& [what, tail] : tails)
    {
      SCOPED_TRACE(std::string(kind.name) + ", " + what);
      ASSERT_NO_FATAL_FAILURE(expectTailDropped(dir, run, tail));
    }
  }
}
