/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Which files the segment operations write to and which they read: the name of
// a merged segment, the binary export of a directory, and the "._" files macOS
// leaves beside the segments.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/merged_tape_reader.h"
#include "lrvx/replay/ops/index_builder.h"
#include "lrvx/replay/ops/manifest.h"
#include "lrvx/replay/ops/segment_ops.h"
#include "lrvx/replay/ops/validator.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/readers/parallel_reader.h"
#include "support/segment_files.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using ::testing::ElementsAre;
using ::testing::IsEmpty;

namespace
{

// ===========================================================================
// The name of a merged segment
// ===========================================================================

struct Merge
{
  const char* name;
  MergeResult (*run)(const fs::path& in, const MergeConfig& config);
};

// `in` holds a.lrvx and b.floxlog.
const Merge kMerges[] = {
    {"one", [](const fs::path& in, const MergeConfig& config)
     { return SegmentOps::merge({in / "a.lrvx"}, config); }},
    {"two", [](const fs::path& in, const MergeConfig& config)
     { return SegmentOps::merge({in / "a.lrvx", in / "b.floxlog"}, config); }},
    {"directory", [](const fs::path& in, const MergeConfig& config)
     { return SegmentOps::mergeDirectory(in, config); }},
};

class MergedName : public SegmentFilesTest
{
 protected:
  void SetUp() override
  {
    SegmentFilesTest::SetUp();
    layOut();
  }

  void layOut()
  {
    _in = fresh("in");
    writeSegment(_in / "a.lrvx", _a);
    writeSegment(_in / "b.floxlog", _b);
    _out = fresh("out");
  }

  Prints wanted(const Merge& merge) const
  {
    return printsOf(merge.name == std::string("one") ? _a : _a + _b);
  }

  const Events _a = tape(40);
  const Events _b = tape(30, kBase + kSec, kStep, 100);
  fs::path _in;
  fs::path _out;
};

TEST_F(MergedName, GetsTheExtensionOfASegment)
{
  const std::vector<std::pair<std::string, std::string>> names{
      {"day", "day.lrvx"},
      {"day.bin", "day.bin.lrvx"},
      {"day.lrvx", "day.lrvx"},
      {"day.floxlog", "day.floxlog"},
      {"day.LRVX", "day.LRVX.lrvx"},
      {"day.lrvx.gz", "day.lrvx.gz.lrvx"},
      {"day.lrvx1", "day.lrvx1.lrvx"},
      {"day.floxlog.lrvx", "day.floxlog.lrvx"},
      {"day_lrvx", "day_lrvx.lrvx"},
      {"2023.11.14", "2023.11.14.lrvx"},
      {"BTC USDT", "BTC USDT.lrvx"},
  };
  for (const auto& merge : kMerges)
  {
    for (const auto& [name, file] : names)
    {
      for (const bool older : {false, true})
      {
        SCOPED_TRACE(std::string(merge.name) + ", " + name + (older ? ", over an older one" : ""));
        const fs::path out = fresh("out");
        if (older)
        {
          writeSegment(out / file, tape(7));
        }
        const auto got = merge.run(_in, MergeConfig{.output_dir = out, .output_name = name});
        EXPECT_TRUE(got.success) << joined(got.errors);
        EXPECT_THAT(got.errors, IsEmpty());
        EXPECT_EQ(got.output_path, out / file);
        EXPECT_EQ(got.events_written, wanted(merge).size());
        EXPECT_EQ(listing(out).size(), 1u);
        EXPECT_TRUE(holds(out / file, wanted(merge)));
        EXPECT_EQ(got.bytes_written, slurp(out / file).size());
      }
    }
  }
}

TEST_F(MergedName, AFileWithoutTheExtensionStays)
{
  for (const auto& merge : kMerges)
  {
    SCOPED_TRACE(merge.name);
    const fs::path out = fresh("out");
    spit(out / "day", "a file of someone else");
    writeSegment(out / "day.bin", tape(5));
    const auto before = listing(out);
    for (const std::string name : {"day", "day.bin"})
    {
      const auto got = merge.run(_in, MergeConfig{.output_dir = out, .output_name = name});
      EXPECT_TRUE(got.success) << joined(got.errors);
      EXPECT_EQ(got.output_path, out / (name + ".lrvx"));
    }
    EXPECT_TRUE(onlyChanged(before, out, {"day.lrvx", "day.bin.lrvx"}));
  }
}

TEST_F(MergedName, WithTheExtensionAddedIsAnInput)
{
  for (const auto& merge : kMerges)
  {
    SCOPED_TRACE(merge.name);
    layOut();
    const auto got = merge.run(_in, MergeConfig{.output_dir = _in, .output_name = "a"});
    EXPECT_TRUE(got.success) << joined(got.errors);
    EXPECT_EQ(got.output_path, _in / "a.lrvx");
    EXPECT_TRUE(holds(_in / "a.lrvx", wanted(merge)));
    EXPECT_TRUE(holds(_in / "b.floxlog", printsOf(_b)));
    EXPECT_EQ(listing(_in).size(), 2u);
  }
}

TEST_F(MergedName, LeftOutIsOneFromTheClock)
{
  for (const auto& merge : kMerges)
  {
    SCOPED_TRACE(merge.name);
    const fs::path out = fresh("out");
    const auto got = merge.run(_in, MergeConfig{.output_dir = out});
    EXPECT_TRUE(got.success) << joined(got.errors);
    const auto files = segmentsIn(out);
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(listing(out).size(), 1u);
    EXPECT_EQ(got.output_path, out / *files.begin());
    EXPECT_EQ(got.output_path.extension(), ".lrvx");
    EXPECT_TRUE(holds(got.output_path, wanted(merge)));
  }
}

TEST_F(MergedName, OfADirectoryIsTakenAsItIs)
{
  for (const auto& merge : kMerges)
  {
    for (const std::string name : {"day", "day.bin", "day.lrvx"})
    {
      SCOPED_TRACE(std::string(merge.name) + ", " + name);
      const fs::path out = fresh("out");
      fs::create_directories(out / name);
      const auto before = listing(out);
      const auto got = merge.run(_in, MergeConfig{.output_dir = out, .output_name = name});
      EXPECT_FALSE(got.success);
      EXPECT_THAT(got.errors, ElementsAre("Cannot write output file: " + (out / name).string()));
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_EQ(got.bytes_written, 0u);
      EXPECT_TRUE(got.output_path.empty());
      EXPECT_TRUE(untouched(before, out));
    }
  }
}

#ifndef _WIN32
TEST_F(MergedName, OfADeviceIsTakenAsItIs)
{
  for (const auto& merge : kMerges)
  {
    for (const std::string name : {"day", "day.bin"})
    {
      SCOPED_TRACE(std::string(merge.name) + ", " + name);
      const fs::path out = fresh("out");
      fs::create_symlink("/dev/null", out / name);
      const auto before = listing(out);
      const auto got = merge.run(_in, MergeConfig{.output_dir = out, .output_name = name});
      EXPECT_TRUE(got.success) << joined(got.errors);
      EXPECT_EQ(got.output_path, out / name);
      EXPECT_EQ(got.events_written, wanted(merge).size());
      EXPECT_TRUE(untouched(before, out));
    }
  }
}

// The header of a segment is written last, which a pipe cannot take.
TEST_F(MergedName, OfAPipeIsTakenAsItIs)
{
  for (const auto& merge : kMerges)
  {
    SCOPED_TRACE(merge.name);
    const fs::path out = fresh("out");
    ASSERT_EQ(::mkfifo((out / "day").c_str(), 0600), 0);
    const int reader = ::open((out / "day").c_str(), O_RDONLY | O_NONBLOCK);
    ASSERT_GE(reader, 0);
    const auto before = listing(out);
    const auto got = merge.run(_in, MergeConfig{.output_dir = out, .output_name = "day"});
    ::close(reader);
    EXPECT_FALSE(got.success);
    EXPECT_TRUE(mentions(joined(got.errors), out / "day"));
    EXPECT_EQ(joined(got.errors).find("day.lrvx"), std::string::npos);
    EXPECT_TRUE(untouched(before, out));
  }
}

TEST_F(MergedName, ThroughALinkToAFileGetsTheExtension)
{
  spit(_dir / "someone", "else");
  fs::create_symlink("../someone", _out / "day");
  const auto before = listing(_dir);
  const auto got =
      SegmentOps::mergeDirectory(_in, MergeConfig{.output_dir = _out, .output_name = "day"});
  EXPECT_TRUE(got.success) << joined(got.errors);
  EXPECT_EQ(got.output_path, _out / "day.lrvx");
  EXPECT_TRUE(onlyChanged(before, _dir, {"out/day.lrvx"}));
}
#endif

TEST_F(MergedName, OfAPartialResultDoesNotReplaceAFile)
{
  writeSegment(_in / "c.lrvx", tape(200, kBase + 2 * kSec));
  ASSERT_NO_FATAL_FAILURE(spoilCrc(_in / "c.lrvx", 50));
  const std::vector<fs::path> inputs{_in / "a.lrvx", _in / "b.floxlog", _in / "c.lrvx"};
  for (const std::string name : {"day", "day.lrvx"})
  {
    for (const bool directory : {false, true})
    {
      SCOPED_TRACE(name + (directory ? ", a directory" : ""));
      const fs::path out = fresh("out");
      const MergeConfig config{.output_dir = out, .output_name = name};
      const auto run = [&]
      {
        return directory ? SegmentOps::mergeDirectory(_in, config)
                         : SegmentOps::merge(inputs, config);
      };
      auto got = run();
      EXPECT_FALSE(got.success);
      ASSERT_EQ(got.errors.size(), 1u);
      EXPECT_TRUE(mentions(got.errors[0], _in / "c.lrvx"));
      EXPECT_EQ(got.output_path, out / "day.lrvx");
      EXPECT_EQ(got.events_written, _a.size() + _b.size() + 199);
      EXPECT_EQ(listing(out).size(), 1u);
      EXPECT_EQ(contentsOf(out / "day.lrvx").events.size(), _a.size() + _b.size() + 199);

      writeSegment(out / "day.lrvx", tape(9));
      const auto before = listing(out);
      got = run();
      EXPECT_FALSE(got.success);
      ASSERT_EQ(got.errors.size(), 2u);
      EXPECT_TRUE(mentions(got.errors[0], _in / "c.lrvx"));
      EXPECT_EQ(got.errors[1], "Output file left as it was, the inputs were not all read: " +
                                   (out / "day.lrvx").string());
      EXPECT_TRUE(got.output_path.empty());
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_EQ(got.bytes_written, 0u);
      EXPECT_TRUE(untouched(before, out));
    }
  }
}

// ---- the operations that write exactly where they are told -------------------

struct Exact
{
  const char* name;
  std::string (*run)(const fs::path& in, const fs::path& out);  // the error
};

bool anyEvent(const ReplayEvent&) { return true; }

const Exact kExact[] = {
    {"recompress",
     [](const fs::path& in, const fs::path& out)
     {
       std::string error;
       EXPECT_TRUE(SegmentOps::recompress(in / "a.lrvx", out, CompressionType::LZ4, &error));
       return error;
     }},
    {"filter",
     [](const fs::path& in, const fs::path& out)
     {
       std::string error;
       EXPECT_EQ(SegmentOps::filter(in / "a.lrvx", out, anyEvent,
                                    oneFile(out, CompressionType::None), &error),
                 40u);
       return error;
     }},
    {"extractSymbols",
     [](const fs::path& in, const fs::path& out)
     {
       std::string error;
       EXPECT_EQ(SegmentOps::extractSymbols(in / "a.lrvx", out, {1, 2, 3},
                                            oneFile(out, CompressionType::None), &error),
                 40u);
       return error;
     }},
    {"extractTimeRange",
     [](const fs::path& in, const fs::path& out)
     {
       std::string error;
       EXPECT_EQ(SegmentOps::extractTimeRange(in / "a.lrvx", out, kBase, kBase + kSec,
                                              oneFile(out, CompressionType::None), nullptr, &error),
                 40u);
       return error;
     }},
    {"exportData",
     [](const fs::path& in, const fs::path& out)
     {
       const auto got = SegmentOps::exportData(
           in / "a.lrvx", ExportConfig{.output_path = out, .format = ExportFormat::Binary});
       EXPECT_EQ(got.output_path, out);
       EXPECT_EQ(got.events_exported, 40u);
       return joined(got.errors);
     }},
    {"exportDirectory",
     [](const fs::path& in, const fs::path& out)
     {
       const auto got = SegmentOps::exportDirectory(
           in, ExportConfig{.output_path = out, .format = ExportFormat::Binary});
       EXPECT_EQ(got.output_path, out);
       EXPECT_EQ(got.events_exported, 40u);
       return joined(got.errors);
     }},
};

class SegmentOpsNames : public SegmentFilesTest
{
};

TEST_F(SegmentOpsNames, OtherOperationsAddNoExtension)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", tape(40));
  for (const auto& op : kExact)
  {
    for (const char* name : {"day", "day.bin", "day.LRVX", "2023.11.14", "day.lrvx", "day.floxlog"})
    {
      for (const bool older : {false, true})
      {
        SCOPED_TRACE(std::string(op.name) + ", " + name + (older ? ", over an older one" : ""));
        const fs::path out = fresh("out");
        if (older)
        {
          writeSegment(out / name, tape(7));
        }
        EXPECT_EQ(op.run(in, out / name), "");
        EXPECT_EQ(listing(out).size(), 1u);
        EXPECT_TRUE(holds(out / name, printsOf(tape(40))));
      }
    }
  }
}

// ===========================================================================
// The binary export of a directory
// ===========================================================================

struct Selection
{
  std::string name;
  ExportConfig config;
};

std::vector<Selection> selections()
{
  struct Range
  {
    const char* name;
    std::optional<int64_t> from;
    std::optional<int64_t> to;
  };
  const std::vector<Range> ranges{
      {"all times", {}, {}},
      {"from an event on", kBase + 50 * kStep, {}},
      {"from between two events on", kBase + 50 * kStep + 1, {}},
      {"to an event", {}, kBase + 150 * kStep},
      {"to between two events", {}, kBase + 150 * kStep - 1},
      {"a window", kBase + 50 * kStep, kBase + 150 * kStep},
      {"one moment", kBase + 60 * kStep, kBase + 60 * kStep},
  };
  const std::vector<std::set<uint32_t>> symbols{{}, {2}, {1, 3}, {2, 99}};
  std::vector<Selection> out;
  for (const auto& range : ranges)
  {
    for (const auto& ids : symbols)
    {
      for (const char* types : {"", "trades", "books"})
      {
        Selection s;
        s.name = range.name;
        for (const auto id : ids)
        {
          s.name += ", symbol " + std::to_string(id);
        }
        s.name += std::string(", ") + types;
        s.config = ExportConfig{.format = ExportFormat::Binary,
                                .from_ts = range.from,
                                .to_ts = range.to,
                                .symbols = ids,
                                .trades_only = types == std::string("trades"),
                                .books_only = types == std::string("books")};
        out.push_back(s);
      }
    }
  }
  return out;
}

bool passes(const ExportConfig& c, const ReplayEvent& ev)
{
  return (!c.from_ts || ev.timestamp_ns >= *c.from_ts) && (!c.to_ts || ev.timestamp_ns <= *c.to_ts) &&
         (c.symbols.empty() || c.symbols.count(ev.symbolId()) == 1) &&
         (!c.trades_only || ev.type == EventType::Trade) &&
         (!c.books_only || ev.type != EventType::Trade);
}

Events byTime(Events events)
{
  std::stable_sort(events.begin(), events.end(), [](const ReplayEvent& a, const ReplayEvent& b)
                   { return a.timestamp_ns < b.timestamp_ns; });
  return events;
}

using Segments = std::vector<std::pair<std::string, Events>>;

class DirectoryExport : public SegmentFilesTest
{
 protected:
  // Exports the segments as a directory with every selection, and compares
  // with the export of one segment that holds all their events in order. Some
  // selections match nothing.
  void compare(const Segments& segments, CompressionType in_compression, CompressionType out_compression)
  {
    const fs::path in = fresh("in");
    Events all;
    for (const auto& [name, events] : segments)
    {
      writeSegment(in / name, events, in_compression);
      all = all + events;
    }
    all = byTime(all);
    const fs::path one = fresh("one");
    writeSegment(one / "all.lrvx", all);

    for (auto& [name, config] : selections())
    {
      SCOPED_TRACE(name);
      const fs::path out = fresh("out");
      config.compression = out_compression;
      config.output_path = out / "one.lrvx";
      const auto single = SegmentOps::exportData(one / "all.lrvx", config);
      ASSERT_TRUE(single.success) << joined(single.errors);
      config.output_path = out / "directory.lrvx";
      const auto got = SegmentOps::exportDirectory(in, config);
      EXPECT_TRUE(got.success) << joined(got.errors);
      EXPECT_THAT(got.errors, IsEmpty());

      const auto wanted =
          printsOf(all, [&config = config](const ReplayEvent& ev)
                   { return passes(config, ev); });
      EXPECT_EQ(single.events_exported, wanted.size());
      EXPECT_EQ(got.events_exported, wanted.size());
      if (wanted.empty())
      {
        EXPECT_EQ(got.bytes_written, 0u);
        EXPECT_TRUE(listing(out).empty());
        continue;
      }
      EXPECT_EQ(got.output_path, out / "directory.lrvx");
      EXPECT_TRUE(holds(out / "one.lrvx", wanted));
      EXPECT_TRUE(holds(out / "directory.lrvx", wanted));
      EXPECT_EQ(got.bytes_written, fs::file_size(out / "directory.lrvx"));
      EXPECT_EQ(contentsOf(out / "directory.lrvx").header.compression, static_cast<uint8_t>(out_compression));
      EXPECT_EQ(listing(out).size(), 2u);
    }
  }
};

TEST_F(DirectoryExport, SelectsAsTheExportOfOneSegmentDoes)
{
  // One after the other, one inside the other, and one time in both.
  const Segments segments{{"a.lrvx", tape(100)},
                          {"b.floxlog", tape(100, kBase + 100 * kStep, kStep, 100)},
                          {"c.lrvx", tape(150, kBase + 20 * kStep, kStep, 1000)}};
  for (const auto in : kCompressions)
  {
    for (const auto out : kCompressions)
    {
      SCOPED_TRACE(std::string(nameOf(in)) + " to " + nameOf(out));
      compare(segments, in, out);
    }
  }
}

TEST_F(DirectoryExport, OfOneSegment)
{
  compare({{"a.lrvx", tape(300)}}, CompressionType::None, CompressionType::None);
}

// Several events of one time in each segment: they stay as recorded, and those
// of the first segment come first.
TEST_F(DirectoryExport, KeepsTheOrderOfEventsOfOneTime)
{
  Events a;
  Events b;
  for (int i = 0; i < 200; ++i)
  {
    a.push_back(eventAt(kBase + (i / 4) * 5 * kStep, 1000 - i));
    b.push_back(eventAt(kBase + (i / 4) * 5 * kStep, 5000 - i));
  }
  compare({{"a.lrvx", a}, {"b.lrvx", b}}, CompressionType::None, CompressionType::None);
}

TEST_F(DirectoryExport, PutsAnUnsortedSegmentInOrder)
{
  Events a = tape(200);
  std::swap(a[10], a[150]);
  std::rotate(a.begin() + 40, a.begin() + 90, a.begin() + 120);
  const Events b = tape(100, kBase + 100 * kStep, kStep, 300);
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    compare({{"a.lrvx", a}, {"b.lrvx", b}}, compression, CompressionType::None);
    compare({{"a.lrvx", b}, {"b.lrvx", a}}, compression, CompressionType::LZ4);
  }
}

TEST_F(DirectoryExport, OfNothingWritesNothing)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", tape(100));
  writeSegment(in / "b.lrvx", tape(100, kBase + kSec));
  spit(in / "metadata.json", R"({"exchange": "binance"})");
  const std::vector<Selection> nothing{
      {"before", ExportConfig{.format = ExportFormat::Binary, .to_ts = kBase - 1}},
      {"after", ExportConfig{.format = ExportFormat::Binary, .from_ts = kBase + 2 * kSec}},
      {"between",
       ExportConfig{.format = ExportFormat::Binary,
                    .from_ts = kBase + 200 * kStep,
                    .to_ts = kBase + 300 * kStep}},
      {"no such symbol", ExportConfig{.format = ExportFormat::Binary, .symbols = {99}}},
      {"no trade of the time",
       ExportConfig{.format = ExportFormat::Binary,
                    .from_ts = kBase + kStep,
                    .to_ts = kBase + kStep,
                    .trades_only = true}},
      {"no book of the time",
       ExportConfig{.format = ExportFormat::Binary,
                    .from_ts = kBase,
                    .to_ts = kBase,
                    .books_only = true}},
  };
  const fs::path out = fresh("out");
  writeSegment(out / "older.lrvx", tape(20));
  spit(out / "metadata.json", R"({"exchange": "bybit"})");
  const auto before = listing(_dir);
  for (auto [name, config] : nothing)
  {
    for (const fs::path& to : {out / "older.lrvx", out / "free.lrvx", in / "a.lrvx"})
    {
      SCOPED_TRACE(name + " to " + to.filename().string());
      config.output_path = to;
      const auto got = SegmentOps::exportDirectory(in, config);
      EXPECT_TRUE(got.success);
      EXPECT_THAT(got.errors, IsEmpty());
      EXPECT_EQ(got.events_exported, 0u);
      EXPECT_EQ(got.bytes_written, 0u);
      EXPECT_TRUE(untouched(before, _dir));
    }
  }
}

// What could be read is selected all the same, and is a partial result.
TEST_F(DirectoryExport, OfADirectoryWithADamagedSegment)
{
  const fs::path in = fresh("in");
  const Events a = tape(100);
  Events b = tape(100, kBase + 50 * kStep, kStep, 500);
  writeSegment(in / "a.lrvx", a);
  writeSegment(in / "b.lrvx", b);
  ASSERT_NO_FATAL_FAILURE(spoilCrc(in / "b.lrvx", 0));
  b.erase(b.begin());
  ExportConfig config{.output_path = fresh("out") / "day",
                      .format = ExportFormat::Binary,
                      .from_ts = kBase + 40 * kStep,
                      .symbols = {1},
                      .trades_only = true};
  const auto wanted = printsOf(byTime(a + b), [&config](const ReplayEvent& ev)
                               { return passes(config, ev); });
  auto got = SegmentOps::exportDirectory(in, config);
  EXPECT_FALSE(got.success);
  ASSERT_EQ(got.errors.size(), 1u);
  EXPECT_TRUE(mentions(got.errors[0], in / "b.lrvx"));
  EXPECT_EQ(got.events_exported, wanted.size());
  EXPECT_TRUE(holds(config.output_path, wanted));

  writeSegment(config.output_path, tape(5));
  const auto before = listing(_dir);
  got = SegmentOps::exportDirectory(in, config);
  EXPECT_FALSE(got.success);
  ASSERT_EQ(got.errors.size(), 2u);
  EXPECT_TRUE(mentions(got.errors[0], in / "b.lrvx"));
  EXPECT_EQ(got.errors[1], "Output file left as it was, the inputs were not all read: " +
                               config.output_path.string());
  EXPECT_EQ(got.events_exported, 0u);
  EXPECT_EQ(got.bytes_written, 0u);
  EXPECT_TRUE(untouched(before, _dir));
}

// ===========================================================================
// Files named "._*"
// ===========================================================================

constexpr const char* kNames =
    R"({"exchange": "binance", "symbols": [{"symbol_id": 1, "name": "A"},
        {"symbol_id": 2, "name": "B"}, {"symbol_id": 3, "name": "C"}]})";

// What everything that takes the segments of a directory makes of `dir`.
struct Seen
{
  std::vector<std::string> files;
  Prints events;
  Prints parallel;
  uint64_t inspected{0};
  uint64_t inspected_with_symbols{0};
  std::vector<int64_t> merged_tape;
  uint64_t merged_tape_total{0};
  uint32_t merged{0};
  Prints merged_events;
  uint32_t parts{0};
  uint64_t split_events{0};
  std::vector<uint64_t> exported;
  std::vector<std::string> errors;
  uint64_t index_results{0};
  uint32_t globally_indexed{0};
  uint64_t globally_indexed_events{0};
  uint64_t manifest_segments{0};
  uint64_t manifest_events{0};
  uint32_t validated{0};
  uint32_t valid{0};
  uint64_t validated_events{0};
  bool dataset_valid{false};

  bool operator==(const Seen&) const = default;
};

class AppleDoubleFiles : public SegmentFilesTest
{
 protected:
  Seen look(const fs::path& dir) const
  {
    Seen seen;
    const auto add = [&seen](const std::vector<std::string>& errors)
    {
      seen.errors.insert(seen.errors.end(), errors.begin(), errors.end());
    };

    BinaryLogReader reader(ReaderConfig{.data_dir = dir});
    for (const auto& path : reader.segmentFiles())
    {
      seen.files.push_back(path.filename().string());
    }
    EXPECT_TRUE(reader.forEach(
        [&](const ReplayEvent& ev)
        {
          seen.events.push_back(printOf(ev));
          return true;
        }));
    EXPECT_EQ(BinaryLogReader(ReaderConfig{.data_dir = dir}).count(), seen.events.size());
    seen.inspected = BinaryLogReader::inspect(dir).total_events;
    seen.inspected_with_symbols = BinaryLogReader::inspectWithSymbols(dir).total_events;

    ParallelReader parallel(ParallelReaderConfig{.data_dir = dir, .num_threads = 2});
    parallel.forEach(
        [&](const ReplayEvent& ev)
        {
          seen.parallel.push_back(printOf(ev));
          return true;
        });

    MergedTapeReader tapes(MergedTapeReaderConfig{.tape_dirs = {dir}});
    seen.merged_tape_total = tapes.summary().total_events;
    EXPECT_TRUE(tapes.streamEvents(
        [&](uint32_t, const ReplayEvent& ev)
        {
          seen.merged_tape.push_back(ev.timestamp_ns);
          return true;
        }));

    const fs::path out = fresh("scratch");
    const auto merged =
        SegmentOps::mergeDirectory(dir, MergeConfig{.output_dir = out, .output_name = "merged"});
    EXPECT_TRUE(merged.success);
    seen.merged = merged.segments_merged;
    seen.merged_events = contentsOf(out / "merged.lrvx").events;
    add(merged.errors);

    const auto split = SegmentOps::splitDirectory(
        dir, SplitConfig{.output_dir = out / "parts", .mode = SplitMode::ByEventCount});
    EXPECT_TRUE(split.success);
    seen.parts = split.segments_created;
    seen.split_events = split.events_written;
    add(split.errors);

    for (const auto format :
         {ExportFormat::CSV, ExportFormat::JSON, ExportFormat::JSONLines, ExportFormat::Binary})
    {
      const auto exported = SegmentOps::exportDirectory(
          dir, ExportConfig{.output_path = out / "exported", .format = format});
      EXPECT_TRUE(exported.success);
      seen.exported.push_back(exported.events_exported);
      add(exported.errors);
      fs::remove(out / "exported");
    }

    const auto global = GlobalIndexBuilder::build(dir, out / "index");
    EXPECT_TRUE(global.success) << global.error;
    seen.globally_indexed = global.segments_indexed;
    seen.globally_indexed_events = global.total_events;

    const auto manifest = SegmentManifest::build(dir);
    seen.manifest_segments = manifest.segmentCount();
    seen.manifest_events = manifest.totalEvents();

    const auto validation = DatasetValidator().validate(dir);
    seen.validated = validation.total_segments;
    seen.valid = validation.valid_segments;
    seen.validated_events = validation.total_events;
    seen.dataset_valid = validation.valid;

    for (const auto& name : seen.files)
    {
      IndexBuilder::removeIndex(dir / name);
    }
    const auto built = IndexBuilder().buildForDirectory(dir);
    seen.index_results = built.size();
    for (const auto& result : built)
    {
      EXPECT_TRUE(result.success) << result.error;
    }
    for (const auto& name : seen.files)
    {
      EXPECT_TRUE(IndexBuilder::hasIndex(dir / name)) << name;
    }
    return seen;
  }

  void layOut(const std::string& first, const std::string& second) const
  {
    const fs::path dir = fresh("rec");
    writeSegment(dir / first, tape(100));
    writeSegment(dir / second, tape(50, kBase + kSec, kStep, 100));
    spit(dir / "metadata.json", kNames);
  }
};

TEST_F(AppleDoubleFiles, AreNoSegments)
{
  layOut("tape.lrvx", "tape2.floxlog");
  const Seen without = look(_dir / "rec");
  EXPECT_THAT(without.files, ElementsAre("tape.lrvx", "tape2.floxlog"));
  EXPECT_TRUE(sameEvents(printsOf(tape(100) + tape(50, kBase + kSec, kStep, 100)), without.events));
  EXPECT_EQ(without.parallel.size(), 150u);
  EXPECT_EQ(without.merged_tape.size(), 150u);
  EXPECT_EQ(without.merged, 2u);
  EXPECT_EQ(without.parts, 2u);
  EXPECT_THAT(without.exported, ElementsAre(150u, 150u, 150u, 150u));
  EXPECT_EQ(without.index_results, 2u);
  EXPECT_EQ(without.globally_indexed, 2u);
  EXPECT_EQ(without.manifest_segments, 2u);
  EXPECT_EQ(without.validated, 2u);
  EXPECT_TRUE(without.dataset_valid);

  for (const bool garbage : {true, false})
  {
    SCOPED_TRACE(garbage ? "attributes" : "a segment by its content");
    layOut("tape.lrvx", "tape2.floxlog");
    const std::vector<fs::path> added{_dir / "rec" / "._tape.lrvx", _dir / "rec" / "._tape2.floxlog",
                                      _dir / "rec" / "._.lrvx"};
    for (const auto& path : added)
    {
      if (garbage)
      {
        writeGarbage(path);
      }
      else
      {
        writeSegment(path, tape(30, kBase + 2 * kSec, kStep, 500));
      }
    }
    std::vector<std::string> bytes;
    for (const auto& path : added)
    {
      bytes.push_back(slurp(path));
    }
    const Seen with = look(_dir / "rec");
    EXPECT_EQ(with.files, without.files);
    EXPECT_TRUE(sameEvents(without.events, with.events));
    EXPECT_EQ(with.parallel.size(), without.parallel.size());
    EXPECT_EQ(with.inspected, without.inspected);
    EXPECT_EQ(with.inspected_with_symbols, without.inspected_with_symbols);
    EXPECT_EQ(with.merged_tape, without.merged_tape);
    EXPECT_EQ(with.merged_tape_total, without.merged_tape_total);
    EXPECT_EQ(with.merged, without.merged);
    EXPECT_EQ(with.parts, without.parts);
    EXPECT_EQ(with.exported, without.exported);
    EXPECT_EQ(with.errors, without.errors);
    EXPECT_EQ(with.index_results, without.index_results);
    EXPECT_EQ(with.globally_indexed, without.globally_indexed);
    EXPECT_EQ(with.manifest_segments, without.manifest_segments);
    EXPECT_EQ(with.manifest_events, without.manifest_events);
    EXPECT_EQ(with.validated, without.validated);
    EXPECT_EQ(with.valid, without.valid);
    EXPECT_TRUE(with.dataset_valid);
    EXPECT_TRUE(with == without);
    for (size_t i = 0; i < added.size(); ++i)
    {
      EXPECT_TRUE(slurp(added[i]) == bytes[i]) << added[i] << " changed";
    }
  }
}

// One that appears beside a saved manifest does not make it out of date.
TEST_F(AppleDoubleFiles, DoNotOutdateAManifest)
{
  layOut("tape.lrvx", "tape2.floxlog");
  const fs::path dir = _dir / "rec";
  const auto manifest = SegmentManifest::buildAndSave(dir);
  ASSERT_EQ(manifest.segmentCount(), 2u);
  const auto saved = [&]
  { return SegmentManifest::load(manifestPath(dir)).value(); };
  ASSERT_TRUE(saved().isUpToDate());
  writeSegment(dir / "._tape.lrvx", tape(30));
  EXPECT_TRUE(saved().isUpToDate());
  writeSegment(dir / "tape3.lrvx", tape(30));
  EXPECT_FALSE(saved().isUpToDate());
}

TEST_F(AppleDoubleFiles, OtherNamesWithADotOrAnUnderscoreAreSegments)
{
  layOut("tape.lrvx", "tape2.floxlog");
  const Seen plain = look(_dir / "rec");
  for (const auto& [first, second] :
       std::vector<std::pair<std::string, std::string>>{{".tape.lrvx", ".tape2.floxlog"},
                                                        {"_tape.lrvx", "_tape2.floxlog"},
                                                        {"_.tape.lrvx", "a._tape.lrvx"},
                                                        {".a._tape.lrvx", "__tape.lrvx"}})
  {
    SCOPED_TRACE(first + " and " + second);
    layOut(first, second);
    Seen seen = look(_dir / "rec");
    EXPECT_THAT(seen.files, ::testing::UnorderedElementsAre(first, second));
    seen.files = plain.files;
    EXPECT_TRUE(seen == plain);
  }
}

// A directory of nothing else holds no recording.
TEST_F(AppleDoubleFiles, AloneAreAnEmptyDirectory)
{
  const auto run = [&]
  {
    const fs::path dir = _dir / "rec";
    const fs::path out = fresh("out");
    std::vector<std::string> errors;
    const auto merged =
        SegmentOps::mergeDirectory(dir, MergeConfig{.output_dir = out, .output_name = "day"});
    EXPECT_EQ(merged.events_written, 0u);
    errors.insert(errors.end(), merged.errors.begin(), merged.errors.end());
    const auto split = SegmentOps::splitDirectory(dir, SplitConfig{.output_dir = out});
    EXPECT_EQ(split.events_written, 0u);
    errors.insert(errors.end(), split.errors.begin(), split.errors.end());
    const auto exported = SegmentOps::exportDirectory(
        dir, ExportConfig{.output_path = out / "day", .format = ExportFormat::Binary});
    EXPECT_EQ(exported.events_exported, 0u);
    errors.insert(errors.end(), exported.errors.begin(), exported.errors.end());
    EXPECT_TRUE(listing(out).empty());
    EXPECT_TRUE(BinaryLogReader(ReaderConfig{.data_dir = dir}).segmentFiles().empty());
    EXPECT_TRUE(SegmentManifest::build(dir).empty());
    EXPECT_TRUE(IndexBuilder().buildForDirectory(dir).empty());
    EXPECT_EQ(DatasetValidator().validate(dir).total_segments, 0u);
    return errors;
  };
  fresh("rec");
  const auto empty = run();
  writeSegment(_dir / "rec" / "._tape.lrvx", tape(30));
  EXPECT_EQ(run(), empty);
}

}  // namespace
