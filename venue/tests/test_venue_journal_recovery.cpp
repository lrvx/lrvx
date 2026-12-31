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
