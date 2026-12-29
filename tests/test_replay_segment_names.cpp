// tests/test_replay_segment_names.cpp
//
// The names BinaryLogWriter gives its segments in a directory that holds files
// already: a recording takes the place of none, unless it is told to or the
// name comes from the caller's rotation callback.

#include "support/recordings.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

using namespace lrvx::replay;
using namespace lrvx::test_segments;

namespace
{

using FileNames = std::set<std::string>;

// Three trades of the generator fit, not four.
constexpr uint64_t kThreeTrades =
    sizeof(SegmentHeader) + 3 * (sizeof(FrameHeader) + sizeof(TradeRecord));

Events tradesFrom(int first, int count)
{
  Events out;
  for (int i = first; i < first + count; ++i)
  {
    out.push_back(trade(i));
  }
  return out;
}

class SegmentNames : public SegmentFilesTest
{
 protected:
  static WriterConfig named(const fs::path& path)
  {
    return WriterConfig{.output_dir = path.parent_path(),
                        .output_filename = path.filename().string(),
                        .max_segment_bytes = kThreeTrades};
  }

  static void record(const WriterConfig& config, const Events& events)
  {
    BinaryLogWriter w(config);
    for (const auto& ev : events)
    {
      ASSERT_TRUE(writeEvent(w, ev));
    }
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
  }
};

TEST_F(SegmentNames, ANameThatIsTakenIsRefused)
{
  struct Taken
  {
    std::string name;
    void (*make)(const fs::path&);
  };
  std::vector<Taken> files{
      {"a recording", [](const fs::path& p)
       { writeSegment(p, tradesFrom(0, 3)); }},
      {"a segment without events", [](const fs::path& p)
       { writeEventlessSegment(p); }},
      {"an empty file", [](const fs::path& p)
       { spit(p, ""); }},
      {"a file of another kind", [](const fs::path& p)
       { spit(p, "notes"); }},
#ifndef _WIN32
      {"a link to a recording", [](const fs::path& p)
       {
         writeSegment(p.parent_path() / "target.lrvx", tradesFrom(0, 3));
         fs::create_symlink("target.lrvx", p);
       }},
#endif
  };
  for (const auto& file : files)
  {
    for (const bool described : {false, true})
    {
      SCOPED_TRACE(file.name + (described ? ", with metadata" : ""));
      const fs::path path = fresh("tape") / "day.lrvx";
      file.make(path);
      const auto before = listing(path.parent_path());
      auto config = named(path);
      if (described)
      {
        config.metadata = bybitPerpetual({kBtc});
      }
      const auto refusal = refusalOf([&]
                                     {
                                       BinaryLogWriter w(config);
                                       w.writeTrade(trade(9).trade); });
      EXPECT_EQ(refusal.code, "E_IO_002");
      EXPECT_TRUE(mentions(refusal.message, path));
      EXPECT_TRUE(untouched(before, path.parent_path()));
    }
  }
}

TEST_F(SegmentNames, ReplaceExistingWritesOverTheSegmentsOfAnEarlierRun)
{
  const fs::path dir = fresh("tape");
  record(named(dir / "day.lrvx"), tradesFrom(0, 5));
  ASSERT_EQ(segmentsIn(dir), (FileNames{"day.lrvx", "day_0002.lrvx"}));

  auto config = named(dir / "day.lrvx");
  config.replace_existing = true;
  record(config, tradesFrom(10, 5));
  EXPECT_EQ(segmentsIn(dir), (FileNames{"day.lrvx", "day_0002.lrvx"}));
  EXPECT_TRUE(holds(dir / "day.lrvx", printsOf(tradesFrom(10, 3))));
  EXPECT_TRUE(holds(dir / "day_0002.lrvx", printsOf(tradesFrom(13, 2))));
}

// The one segment the old file described is gone, and with it what the file
// said.
TEST_F(SegmentNames, ReplacingTheOnlySegmentReplacesItsMetadata)
{
  const fs::path dir = fresh("tape");
  auto config = named(dir / "day.lrvx");
  config.metadata = bybitPerpetual({kBtc});
  config.metadata->description = "the first try";
  record(config, tradesFrom(0, 3));
  ASSERT_EQ(fileIn(dir).total_trades, 3u);

  config.metadata->description.clear();
  config.replace_existing = true;
  record(config, tradesFrom(10, 2));
  EXPECT_EQ(fileIn(dir).total_trades, 2u);
  EXPECT_EQ(fileIn(dir).description, "");
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(10, 2)}}));
}

// Nor does it stand in the way of another recording under the same name.
TEST_F(SegmentNames, ReplacingTheOnlySegmentDoesNotAskItsMetadata)
{
  for (const bool readable : {true, false})
  {
    SCOPED_TRACE(readable ? "another symbol under the id" : "a file that cannot be read");
    const fs::path dir = fresh("tape");
    auto config = named(dir / "day.lrvx");
    config.metadata = bybitPerpetual({kEthAsOne});
    record(config, tradesFrom(0, 3));
    if (!readable)
    {
      spit(metadataOf(dir), "{");
    }

    config.metadata = bybitPerpetual({kBtc});
    config.replace_existing = true;
    EXPECT_EQ(refusalOf([&]
                        { record(config, tradesFrom(10, 2)); })
                  .message,
              "not refused");
    EXPECT_EQ(fileIn(dir).total_trades, 2u);
    EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(10, 2)}}));
  }
}

TEST_F(SegmentNames, ARotationTakesTheNextFreeNumber)
{
  const fs::path dir = fresh("tape");
  writeSegment(dir / "day_0002.lrvx", tradesFrom(90, 3));
  writeSegment(dir / "day_0004.lrvx", tradesFrom(95, 3));
  const auto before = listing(dir);

  record(named(dir / "day.lrvx"), tradesFrom(0, 8));
  EXPECT_TRUE(onlyChanged(before, dir, {"day.lrvx", "day_0003.lrvx", "day_0005.lrvx"}));
  EXPECT_EQ(slurp(dir / "day_0002.lrvx"), before.at("day_0002.lrvx"));
  EXPECT_EQ(slurp(dir / "day_0004.lrvx"), before.at("day_0004.lrvx"));
  EXPECT_TRUE(holds(dir / "day.lrvx", printsOf(tradesFrom(0, 3))));
  EXPECT_TRUE(holds(dir / "day_0003.lrvx", printsOf(tradesFrom(3, 3))));
  EXPECT_TRUE(holds(dir / "day_0005.lrvx", printsOf(tradesFrom(6, 2))));
}

TEST_F(SegmentNames, ASegmentAfterCloseTakesTheNextFreeNumberToo)
{
  const fs::path dir = fresh("tape");
  writeSegment(dir / "day_0002.lrvx", tradesFrom(90, 3));
  const auto before = listing(dir);

  BinaryLogWriter w(named(dir / "day.lrvx"));
  ASSERT_TRUE(w.writeTrade(trade(0).trade));
  w.close();
  ASSERT_TRUE(w.writeTrade(trade(1).trade));
  EXPECT_EQ(w.currentSegmentPath(), dir / "day_0003.lrvx");
  w.close();
  EXPECT_TRUE(onlyChanged(before, dir, {"day.lrvx", "day_0003.lrvx"}));
  EXPECT_TRUE(holds(dir / "day.lrvx", printsOf(tradesFrom(0, 1))));
  EXPECT_TRUE(holds(dir / "day_0003.lrvx", printsOf(tradesFrom(1, 1))));
}

// The name was free when the writer was made and is taken when it opens the
// file.
TEST_F(SegmentNames, ANameTakenBeforeTheFirstEventIsNotWrittenOver)
{
  const fs::path dir = fresh("tape");
  BinaryLogWriter late(named(dir / "day.lrvx"));
  record(named(dir / "day.lrvx"), tradesFrom(0, 3));
  EXPECT_FALSE(late.writeTrade(trade(9).trade));
  EXPECT_TRUE(late.failed());
  EXPECT_TRUE(mentions(late.failure(), dir / "day.lrvx"));
  late.close();
  EXPECT_EQ(segmentsIn(dir), (FileNames{"day.lrvx"}));
  EXPECT_TRUE(holds(dir / "day.lrvx", printsOf(tradesFrom(0, 3))));
}

// The clock of some systems counts in microseconds, or in tenths of them, so
// that writers that begin at once ask for one name.
TEST_F(SegmentNames, SegmentsNamedByTheClockDoNotMeet)
{
  constexpr int kThreads = 8;
  constexpr int kRounds = 100;
  const fs::path dir = fresh("tape");
  std::atomic<int> refused{0};
  std::atomic<int> ready{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t)
  {
    threads.emplace_back(
        [&, t]
        {
          for (int round = 0; round < kRounds; ++round)
          {
            BinaryLogWriter w(WriterConfig{.output_dir = dir});
            // Nobody begins the round before all are there.
            ready.fetch_add(1);
            while (ready.load() < (round + 1) * kThreads)
            {
              std::this_thread::yield();
            }
            if (!w.writeTrade(trade(round * kThreads + t).trade))
            {
              refused.fetch_add(1);
            }
            w.close();
          }
        });
  }
  for (auto& thread : threads)
  {
    thread.join();
  }
  EXPECT_EQ(refused.load(), 0);
  EXPECT_EQ(segmentsIn(dir).size(), static_cast<size_t>(kThreads * kRounds));
  std::set<std::string> read;
  for (const auto& name : segmentsIn(dir))
  {
    for (const auto& print : contentsOf(dir / name).events)
    {
      read.insert(print);
    }
  }
  const auto written = printsOf(tradesFrom(0, kThreads * kRounds));
  EXPECT_TRUE(read == std::set<std::string>(written.begin(), written.end()))
      << read.size() << " trades of " << written.size();
}

fs::path nameFromTheCaller(void*, const fs::path& dir, uint32_t number)
{
  return dir / ("part" + std::to_string(number) + ".lrvx");
}

TEST_F(SegmentNames, NamesOfTheRotationCallbackAreUsedAsGiven)
{
  const fs::path dir = fresh("tape");
  writeSegment(dir / "part1.lrvx", tradesFrom(90, 3));
  writeSegment(dir / "part2.lrvx", tradesFrom(95, 3));
  record(WriterConfig{.output_dir = dir,
                      .max_segment_bytes = kThreeTrades,
                      .rotation_callback = nameFromTheCaller},
         tradesFrom(0, 5));
  EXPECT_EQ(segmentsIn(dir), (FileNames{"part1.lrvx", "part2.lrvx"}));
  EXPECT_TRUE(holds(dir / "part1.lrvx", printsOf(tradesFrom(0, 3))));
  EXPECT_TRUE(holds(dir / "part2.lrvx", printsOf(tradesFrom(3, 2))));
}

fs::path nextDoor(void*, const fs::path& dir, uint32_t)
{
  return dir.parent_path() / "elsewhere" / "part.lrvx";
}

// A segment of the caller's in another directory says nothing about the one of
// that name in this.
TEST_F(SegmentNames, ASegmentPutElsewhereIsNotTheOneOfThatNameHere)
{
  const fs::path dir = fresh("tape");
  const fs::path elsewhere = fresh("elsewhere");
  writeSegment(dir / "part.lrvx", tradesFrom(0, 3));
  ASSERT_TRUE(bybitPerpetual({kBtc}).save(metadataOf(dir)));

  WriterConfig config{.output_dir = dir, .rotation_callback = nextDoor};
  config.metadata = bybitPerpetual({kEth});
  record(config, {trade(10, 2)});
  EXPECT_EQ(segmentsIn(elsewhere), (FileNames{"part.lrvx"}));
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
}

TEST_F(SegmentNames, ADirectoryAtTheNameIsAFailureOfTheWrite)
{
  for (const bool replace : {false, true})
  {
    SCOPED_TRACE(replace ? "replace_existing" : "by default");
    const fs::path path = fresh("tape") / "day.lrvx";
    fs::create_directory(path);
    auto config = named(path);
    config.replace_existing = replace;
    std::optional<BinaryLogWriter> w;
    ASSERT_EQ(refusalOf([&]
                        { w.emplace(config); })
                  .message,
              "not refused");
    EXPECT_FALSE(w->failed());
    EXPECT_FALSE(w->writeTrade(trade(0).trade));
    EXPECT_TRUE(w->failed());
    EXPECT_TRUE(mentions(w->failure(), path));
    EXPECT_TRUE(fs::is_directory(path));
  }
}

TEST_F(SegmentNames, ADirectoryAtTheNameOfARotationIsAFailureToo)
{
  const fs::path dir = fresh("tape");
  fs::create_directory(dir / "day_0002.lrvx");
  BinaryLogWriter w(named(dir / "day.lrvx"));
  for (const auto& ev : tradesFrom(0, 3))
  {
    ASSERT_TRUE(writeEvent(w, ev));
  }
  EXPECT_FALSE(w.writeTrade(trade(3).trade));
  EXPECT_TRUE(w.failed());
  EXPECT_TRUE(mentions(w.failure(), dir / "day_0002.lrvx"));
  w.close();
  EXPECT_TRUE(holds(dir / "day.lrvx", printsOf(tradesFrom(0, 3))));
}

#ifndef _WIN32
TEST_F(SegmentNames, ADirectoryThatMayNotBeWrittenIsAFailureOfTheWrite)
{
  if (::geteuid() == 0)
  {
    GTEST_SKIP() << "the mode does not stop root";
  }
  const fs::path path = fresh("tape") / "day.lrvx";
  fs::permissions(path.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
  {
    std::optional<BinaryLogWriter> w;
    EXPECT_EQ(refusalOf([&]
                        { w.emplace(named(path)); })
                  .message,
              "not refused");
    if (w)
    {
      EXPECT_FALSE(w->writeTrade(trade(0).trade));
      EXPECT_TRUE(w->failed());
      EXPECT_TRUE(mentions(w->failure(), path));
    }
  }
  fs::permissions(path.parent_path(), fs::perms::owner_all);
}
#endif

}  // namespace
