/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Where the C merge calls write to, what they return and what they leave in
// the last error, and the numbers and modes the C split and export take.

#include "lrvx/capi/lrvx_capi.h"
#include "support/segment_files.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using ::testing::HasSubstr;

namespace
{

constexpr uint8_t kByTime = 0;
constexpr uint8_t kByEventCount = 1;
constexpr uint8_t kBySize = 2;
constexpr uint8_t kBySymbol = 3;

class CapiSegmentMerge : public SegmentFilesTest
{
 protected:
  void SetUp() override
  {
    SegmentFilesTest::SetUp();
    _in = fresh("in");
    writeSegment(_in / "a.lrvx", _a);
    writeSegment(_in / "b.floxlog", _b);
    lrvx_clear_last_error();
  }

  uint8_t merge(const fs::path& out) const
  {
    lrvx_clear_last_error();
    return lrvx_segment_merge(_in.string().c_str(), out.string().c_str());
  }

  // One file is in `dir`, with a name from the clock and every event.
  void expectOneFromTheClock(const fs::path& dir) const
  {
    const auto files = listing(dir);
    ASSERT_EQ(files.size(), 1u);
    const std::string& name = files.begin()->first;
    EXPECT_EQ(fs::path(name).extension(), ".lrvx");
    EXPECT_NE(name, "merged.lrvx");
    EXPECT_TRUE(holds(dir / name, _all));
  }

  // A damaged segment and one that cannot be opened, beside the good two.
  void addBadInputs() const
  {
    writeSegment(_in / "c.lrvx", tape(100, kBase + 2 * kSec, kStep, 200));
    ASSERT_NO_FATAL_FAILURE(spoilCrc(_in / "c.lrvx", 99));
    writeGarbage(_in / "d.lrvx");
  }

  const Events _a = tape(40);
  const Events _b = tape(30, kBase + kSec, kStep, 100);
  const Prints _all = printsOf(_a + _b);
  fs::path _in;
};

TEST_F(CapiSegmentMerge, APathWithTheExtensionOfASegmentIsTheFile)
{
  const fs::path out = fresh("out");
  for (const std::string name : {"day.lrvx", "day.floxlog", "day.bin.lrvx", "new/deep/day.lrvx"})
  {
    for (const bool older : {false, true})
    {
      SCOPED_TRACE(name + (older ? ", over an older one" : ""));
      fresh("out");
      if (older)
      {
        fs::create_directories((out / name).parent_path());
        writeSegment(out / name, tape(5));
      }
      EXPECT_EQ(merge(out / name), 1);
      EXPECT_EQ(lrvx_last_error_code(), 0);
      EXPECT_TRUE(fs::is_regular_file(out / name));
      EXPECT_TRUE(holds(out / name, _all));
      EXPECT_EQ(listing((out / name).parent_path()).size(), 1u);
    }
  }
}

TEST_F(CapiSegmentMerge, ABareNameIsInTheCurrentDirectory)
{
  const fs::path out = fresh("out");
  {
    const WorkingDirectory there(out);
    EXPECT_EQ(merge("day.lrvx"), 1);
  }
  EXPECT_EQ(listing(out).size(), 1u);
  EXPECT_TRUE(holds(out / "day.lrvx", _all));

  fresh("out");
  {
    const WorkingDirectory there(out);
    EXPECT_EQ(merge("day"), 1);
  }
  EXPECT_EQ(listing(out).size(), 2u);
  expectOneFromTheClock(out / "day");
}

TEST_F(CapiSegmentMerge, AnyOtherPathIsTheDirectory)
{
  for (const std::string name :
       {"day", "day.bin", "day.LRVX", "day.lrvx.gz", "2023.11.14", "new/deep/day"})
  {
    for (const bool exists : {false, true})
    {
      SCOPED_TRACE(name + (exists ? ", which is there" : ""));
      const fs::path out = fresh("out");
      if (exists)
      {
        fs::create_directories(out / name);
      }
      EXPECT_EQ(merge(out / name), 1);
      EXPECT_EQ(lrvx_last_error_code(), 0);
      ASSERT_TRUE(fs::is_directory(out / name));
      expectOneFromTheClock(out / name);
      EXPECT_TRUE(segmentsIn((out / name).parent_path()).empty());
    }
  }
}

TEST_F(CapiSegmentMerge, ADirectoryIsOneWhateverItsExtension)
{
  for (const char* name : {"day.lrvx", "day.floxlog"})
  {
    SCOPED_TRACE(name);
    const fs::path out = fresh("out");
    fs::create_directories(out / name);
    EXPECT_EQ(merge(out / name), 1);
    EXPECT_EQ(lrvx_last_error_code(), 0);
    ASSERT_TRUE(fs::is_directory(out / name));
    expectOneFromTheClock(out / name);
    EXPECT_EQ(listing(out).size(), 2u);
  }
}

TEST_F(CapiSegmentMerge, AFileWhereTheDirectoryShouldBe)
{
  const fs::path out = fresh("out");
  spit(out / "day", "a file of someone else");
  const auto before = listing(out);
  EXPECT_EQ(merge(out / "day"), 0);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_STRNE(lrvx_last_error_message(), "");
  EXPECT_TRUE(untouched(before, out));
}

#ifndef _WIN32
TEST_F(CapiSegmentMerge, ThroughALink)
{
  const fs::path out = fresh("out");
  fs::create_directories(out / "store");
  fs::create_symlink("store", out / "day.lrvx");
  EXPECT_EQ(merge(out / "day.lrvx"), 1);
  EXPECT_TRUE(fs::is_symlink(out / "day.lrvx"));
  expectOneFromTheClock(out / "store");

  fs::create_symlink("/dev/null", out / "null.lrvx");
  const auto before = listing(out);
  EXPECT_EQ(merge(out / "null.lrvx"), 1);
  EXPECT_TRUE(untouched(before, out));
}
#endif

TEST_F(CapiSegmentMerge, APartialResultGoesToAFreePathOnly)
{
  ASSERT_NO_FATAL_FAILURE(addBadInputs());
  const auto expectNamed = [&]
  {
    EXPECT_NE(lrvx_last_error_code(), 0);
    const std::string message = lrvx_last_error_message();
    EXPECT_THAT(message, HasSubstr("merged 2 segment(s); errors: "));
    EXPECT_THAT(message, HasSubstr("Cannot open: " + (_in / "d.lrvx").string()));
    EXPECT_THAT(message, HasSubstr((_in / "c.lrvx").string()));
  };
  const auto readable = printsOf(_a + _b + tape(99, kBase + 2 * kSec, kStep, 200));

  // A file.
  fs::path out = fresh("out");
  EXPECT_EQ(merge(out / "day.lrvx"), 0);
  expectNamed();
  EXPECT_EQ(listing(out).size(), 1u);
  EXPECT_EQ(contentsOf(out / "day.lrvx").events, readable);

  writeSegment(out / "day.lrvx", tape(5));
  const auto before = listing(out);
  EXPECT_EQ(merge(out / "day.lrvx"), 0);
  EXPECT_NE(lrvx_last_error_code(), 0);
  const std::string message = lrvx_last_error_message();
  EXPECT_THAT(message, HasSubstr("Cannot open: " + (_in / "d.lrvx").string()));
  EXPECT_THAT(message, HasSubstr((_in / "c.lrvx").string()));
  EXPECT_THAT(message, HasSubstr("Output file left as it was, the inputs were not all read: " +
                                 (out / "day.lrvx").string()));
  EXPECT_TRUE(untouched(before, out));

  // A directory.
  out = fresh("out");
  EXPECT_EQ(merge(out / "day"), 0);
  expectNamed();
  const auto files = listing(out / "day");
  ASSERT_EQ(files.size(), 1u);
  EXPECT_EQ(contentsOf(out / "day" / files.begin()->first).events, readable);
}

TEST_F(CapiSegmentMerge, OfNothingIsAnError)
{
  const fs::path out = fresh("out");
  writeSegment(out / "day.lrvx", tape(5));
  const auto before = listing(out);

  const fs::path empty = fresh("empty");
  const fs::path garbage = fresh("garbage");
  writeGarbage(garbage / "a.lrvx");
  for (const fs::path& in : {empty, garbage, _dir / "missing"})
  {
    for (const char* name : {"day.lrvx", "free.lrvx"})
    {
      SCOPED_TRACE(in.filename().string() + " to " + name);
      lrvx_clear_last_error();
      EXPECT_EQ(lrvx_segment_merge(in.string().c_str(), (out / name).string().c_str()), 0);
      EXPECT_NE(lrvx_last_error_code(), 0);
      EXPECT_STRNE(lrvx_last_error_message(), "");
      EXPECT_TRUE(untouched(before, out));
    }
  }

  const fs::path eventless = fresh("eventless");
  writeEventlessSegment(eventless / "a.lrvx");
  for (const char* name : {"day.lrvx", "free.lrvx"})
  {
    EXPECT_EQ(lrvx_segment_merge(eventless.string().c_str(), (out / name).string().c_str()), 0);
    EXPECT_TRUE(untouched(before, out));
  }
}

TEST_F(CapiSegmentMerge, IntoItsOwnInput)
{
  EXPECT_EQ(merge(_in / "a.lrvx"), 1);
  EXPECT_TRUE(holds(_in / "a.lrvx", _all));
  EXPECT_TRUE(holds(_in / "b.floxlog", printsOf(_b)));
  EXPECT_EQ(listing(_in).size(), 2u);
}

// The other three take a directory, also under a name with the extension.
TEST_F(CapiSegmentMerge, TheOtherMergesTakeADirectory)
{
  for (const bool exists : {false, true})
  {
    SCOPED_TRACE(exists ? "a directory that is there" : "a new directory");
    const auto place = [&]
    {
      const fs::path out = fresh("out") / "day.lrvx";
      if (exists)
      {
        fs::create_directories(out);
      }
      lrvx_clear_last_error();
      return out;
    };

    fs::path out = place();
    LrvxMergeResult got = lrvx_segment_merge_dir(_in.string().c_str(), out.string().c_str());
    EXPECT_EQ(got.success, 1);
    EXPECT_EQ(got.segments_merged, 2u);
    EXPECT_EQ(got.events_written, 70u);
    ASSERT_TRUE(fs::is_directory(out));
    expectOneFromTheClock(out);

    out = place();
    char path[4096] = {0};
    char errors[256] = {0};
    EXPECT_EQ(lrvx_segment_merge_dir_report(_in.string().c_str(), out.string().c_str(), &got, path,
                                            sizeof(path), errors, sizeof(errors)),
              1);
    EXPECT_EQ(got.success, 1);
    EXPECT_STREQ(errors, "");
    ASSERT_TRUE(fs::is_directory(out));
    expectOneFromTheClock(out);
    EXPECT_EQ(fs::path(path), out / *segmentsIn(out).begin());

    out = place();
    const std::string inputs =
        (_in / "a.lrvx").string() + '\0' + (_in / "b.floxlog").string() + '\0';
    got = lrvx_segment_merge_full(inputs.c_str(), 2, out.string().c_str(), "merged", 1);
    EXPECT_EQ(got.success, 1);
    EXPECT_EQ(got.events_written, 70u);
    ASSERT_TRUE(fs::is_directory(out));
    EXPECT_EQ(listing(out).size(), 1u);
    EXPECT_TRUE(holds(out / "merged.lrvx", _all));
    EXPECT_EQ(lrvx_last_error_code(), 0);
  }
}

// ---- split and export --------------------------------------------------------

class CapiSegmentSplit : public SegmentFilesTest
{
 protected:
  LrvxSplitResult split(uint8_t mode, int64_t interval, uint64_t per_file, const fs::path& out) const
  {
    lrvx_clear_last_error();
    return lrvx_segment_split((_dir / "tape.lrvx").string().c_str(), out.string().c_str(), mode,
                              interval, per_file);
  }
};

TEST_F(CapiSegmentSplit, NoIntervalIsAnHour)
{
  constexpr int64_t kHour22 = kBase - 800 * kSec;  // 2023-11-14 22:00:00 UTC
  writeSegment(_dir / "tape.lrvx",
               {tradeAt(kHour22, 0, 1), tradeAt(kHour22 + kHour - 1, 1, 1),
                tradeAt(kHour22 + kHour, 2, 1)});
  const fs::path out = fresh("out");
  const auto got = split(kByTime, 0, 0, out);
  EXPECT_EQ(got.success, 1) << lrvx_last_error_message();
  EXPECT_EQ(got.segments_created, 2u);
  EXPECT_EQ(got.events_written, 3u);
  EXPECT_EQ(segmentsIn(out), (std::set<std::string>{"20231114_220000.lrvx", "20231114_230000.lrvx"}));
}

TEST_F(CapiSegmentSplit, NoEventCountIsAMillion)
{
  writeSegment(_dir / "tape.lrvx", tape(3000));
  const fs::path out = fresh("out");
  const auto got = split(kByEventCount, 0, 0, out);
  EXPECT_EQ(got.success, 1) << lrvx_last_error_message();
  EXPECT_EQ(got.segments_created, 1u);
  EXPECT_EQ(got.events_written, 3000u);
  EXPECT_TRUE(holds(out / "segment_000000.lrvx", printsOf(tape(3000))));
}

TEST_F(CapiSegmentSplit, PerFileIsEventsOrBytesAsTheModeSays)
{
  writeSegment(_dir / "tape.lrvx", tape(300));
  struct Case
  {
    uint8_t mode;
    uint64_t per_file;
    uint32_t parts;
  };
  for (const Case& c : {Case{kByEventCount, 100, 3}, Case{kByEventCount, 1 << 20, 1},
                        Case{kBySize, 1, 300}, Case{kBySize, 1 << 20, 1}, Case{kBySize, 0, 1},
                        Case{kByTime, 1, 1}})
  {
    SCOPED_TRACE(std::to_string(c.mode) + " with " + std::to_string(c.per_file));
    const auto got = split(c.mode, 0, c.per_file, fresh("out"));
    EXPECT_EQ(got.success, 1) << lrvx_last_error_message();
    EXPECT_EQ(got.segments_created, c.parts);
    EXPECT_EQ(got.events_written, 300u);
  }
  const auto by_symbol = split(kBySymbol, 0, 0, fresh("a"));
  EXPECT_EQ(split(kBySymbol, 0, 1, fresh("b")).segments_created, by_symbol.segments_created);
}

TEST_F(CapiSegmentSplit, WhatItCannotTakeIsAnError)
{
  writeSegment(_dir / "tape.lrvx", tape(300));
  const auto before = listing(_dir);
  const fs::path out = _dir / "out";
  const auto expectNone = [&](const LrvxSplitResult& got, const std::string& reason)
  {
    EXPECT_EQ(got.success, 0);
    EXPECT_EQ(got.segments_created, 0u);
    EXPECT_EQ(got.events_written, 0u);
    EXPECT_NE(lrvx_last_error_code(), 0);
    EXPECT_THAT(lrvx_last_error_message(), HasSubstr(reason));
    EXPECT_TRUE(untouched(before, _dir));
  };
  for (const int64_t interval : {int64_t{-1}, std::numeric_limits<int64_t>::min()})
  {
    SCOPED_TRACE(interval);
    expectNone(split(kByTime, interval, 0, out),
               "Split interval is negative: " + std::to_string(interval) + " ns");
  }
  for (const int mode : {4, 255})
  {
    SCOPED_TRACE(mode);
    expectNone(split(static_cast<uint8_t>(mode), 0, 0, out),
               "Unknown split mode: " + std::to_string(mode));
  }
  EXPECT_EQ(split(kByEventCount, -1, 100, out).segments_created, 3u) << "the interval is not used";
}

TEST_F(CapiSegmentSplit, AnUnknownExportFormatIsAnError)
{
  writeSegment(_dir / "tape.lrvx", tape(300));
  spit(_dir / "older", "kept");
  const auto before = listing(_dir);
  for (const int format : {4, 255})
  {
    for (const char* out : {"older", "free"})
    {
      SCOPED_TRACE(std::to_string(format) + " to " + out);
      lrvx_clear_last_error();
      const auto got = lrvx_segment_export((_dir / "tape.lrvx").string().c_str(),
                                           (_dir / out).string().c_str(),
                                           static_cast<uint8_t>(format), 0, 0, nullptr, 0);
      EXPECT_EQ(got.success, 0);
      EXPECT_EQ(got.events_exported, 0u);
      EXPECT_EQ(got.bytes_written, 0u);
      EXPECT_NE(lrvx_last_error_code(), 0);
      EXPECT_THAT(lrvx_last_error_message(),
                  HasSubstr("Unknown export format: " + std::to_string(format)));
      EXPECT_TRUE(untouched(before, _dir));
    }
  }
}

}  // namespace
