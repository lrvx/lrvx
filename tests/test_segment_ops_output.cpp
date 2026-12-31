/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// What a segment operation does to the files around it.
//
// An operation reads its input to the end and only then replaces its output.
// So the output may be the input itself, and an operation that fails for any
// reason (a damaged input, a full disk, an exception from the caller's
// callback) leaves every file of the directory as it was and adds none.
//
// The operations that turn one segment into another share the cases of
// SegmentOperation, which runs once for each of them.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/ops/segment_ops.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "support/segment_files.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::ElementsAreArray;
using ::testing::HasSubstr;
using ::testing::StartsWith;

namespace
{

// Several stdio buffers of event data, compressed or not.
constexpr int kEvents = 6000;
// The window extractTimeRange is asked for, in event numbers.
constexpr int kFrom = 1500;
constexpr int kTo = 4500;
constexpr uint8_t kFutureType = 0x7E;

// The recording most cases start from.
const Events& fullTape()
{
  static const Events events = tape(kEvents);
  return events;
}

// The same with "\n" line ends, which a text export writes as "\r\n" on Windows.
std::string slurpText(const fs::path& p)
{
  std::ifstream in(p);
  return std::string((std::istreambuf_iterator<char>(in)), {});
}

// The same recording: events, order, and what the header promises about them.
void expectSameSegment(const fs::path& expected, const fs::path& actual)
{
  const Contents want = contentsOf(expected);
  const Contents got = contentsOf(actual);
  ASSERT_TRUE(want.opened);
  ASSERT_TRUE(got.opened) << actual;
  EXPECT_TRUE(got.whole);
  EXPECT_TRUE(sameEvents(want.events, got.events));
  EXPECT_EQ(got.header.flags, want.header.flags);
  EXPECT_EQ(got.header.compression, want.header.compression);
  EXPECT_EQ(got.header.event_count, want.header.event_count);
  EXPECT_EQ(got.header.first_event_ns, want.header.first_event_ns);
  EXPECT_EQ(got.header.last_event_ns, want.header.last_event_ns);
  EXPECT_EQ(got.index_usable, want.index_usable);
}

// ---- damage ----------------------------------------------------------------

void makeUnknown(const fs::path& path, int ordinal)
{
  editFrame(path, ordinal, [](FrameHeader& fh)
            { fh.type = kFutureType; });
}

void flipByteInBlock(const fs::path& path, int block)
{
  std::string bytes = slurp(path);
  size_t pos = sizeof(SegmentHeader);
  CompressedBlockHeader bh{};
  for (int i = 0;; ++i)
  {
    ASSERT_LE(pos + sizeof(bh), bytes.size());
    std::memcpy(&bh, bytes.data() + pos, sizeof(bh));
    if (i == block)
    {
      break;
    }
    pos += sizeof(bh) + bh.compressed_size;
  }
  bytes[pos + sizeof(bh) + bh.compressed_size / 2] ^= 0x20;
  spit(path, bytes);
}

// Ends the file at 60% of its event data. The header still points at an index
// further on.
void cutData(const fs::path& path)
{
  const std::string bytes = slurp(path);
  const SegmentHeader hdr = headerIn(bytes);
  ASSERT_TRUE(hdr.hasIndex());
  fs::resize_file(path, sizeof(hdr) + (hdr.index_offset - sizeof(hdr)) * 6 / 10);
}

struct Damage
{
  const char* name;
  CompressionType compression;
  void (*apply)(const fs::path&);
  // Only an operation that writes a segment minds a frame of an unknown type.
  bool segment_only;
};

constexpr std::array<Damage, 5> kDamages{{
    {"a flipped byte in an lz4 block", CompressionType::LZ4,
     [](const fs::path& p)
     { flipByteInBlock(p, 30); },
     false},
    {"a frame with a bad CRC", CompressionType::None,
     [](const fs::path& p)
     { spoilCrc(p, 3000); },
     false},
    {"a frame of an unknown type", CompressionType::None,
     [](const fs::path& p)
     { makeUnknown(p, 3000); },
     true},
    {"an indexed file cut short", CompressionType::None, cutData, false},
    {"an indexed lz4 file cut short", CompressionType::LZ4, cutData, false},
}};

// kEvents events with the damage in the middle of them.
void writeDamaged(const fs::path& path, const Damage& damage)
{
  writeSegment(path, fullTape(), damage.compression);
  damage.apply(path);
  const Contents got = contentsOf(path);
  ASSERT_TRUE(got.opened);
  ASSERT_FALSE(got.whole);
  ASSERT_GT(got.events.size(), static_cast<size_t>(kFrom));
  ASSERT_LT(got.events.size(), static_cast<size_t>(kEvents));
}

// What a collector that is still running has on disk: no index, and the last
// frame or block written halfway.
void writeLiveTail(const fs::path& path, CompressionType compression)
{
  const fs::path source = path.parent_path() / "collector";
  {
    BinaryLogWriter w(oneFile(source / "live.lrvx", compression));
    for (const auto& ev : fullTape())
    {
      ASSERT_TRUE(writeEvent(w, ev));
    }
    w.flush();
    fs::copy_file(source / "live.lrvx", path);
  }
  fs::remove_all(source);
  fs::resize_file(path, fs::file_size(path) - 5);

  const Contents got = contentsOf(path);
  ASSERT_TRUE(got.whole);
  ASSERT_FALSE(got.header.hasIndex());
  ASSERT_GT(got.events.size(), static_cast<size_t>(kTo));
  ASSERT_LT(got.events.size(), static_cast<size_t>(kEvents));
}

// ---- the operations that turn one segment into another ---------------------

struct Outcome
{
  bool ok{false};
  std::optional<uint64_t> count;  // absent where the operation reports none
  std::optional<uint64_t> bytes;
  std::string error;
};

struct Operation
{
  const char* name;
  Outcome (*run)(const fs::path& in, const fs::path& out, CompressionType compression);
  bool (*keeps)(const ReplayEvent&);
  // merge puts what it could read at an output path that is still free.
  bool keeps_partial_result;
};

void PrintTo(const Operation& op, std::ostream* os) { *os << op.name; }

bool keepsAll(const ReplayEvent&) { return true; }
bool keepsOneSymbol(const ReplayEvent& ev) { return ev.symbolId() == 2; }
bool keepsWindow(const ReplayEvent& ev)
{
  return ev.timestamp_ns >= kBase + kFrom * kStep && ev.timestamp_ns <= kBase + kTo * kStep;
}
bool keepsBooks(const ReplayEvent& ev) { return ev.type != EventType::Trade; }

Outcome runRecompress(const fs::path& in, const fs::path& out, CompressionType compression)
{
  Outcome got;
  got.ok = SegmentOps::recompress(in, out, compression, &got.error);
  return got;
}

Outcome runFilter(const fs::path& in, const fs::path& out, CompressionType compression)
{
  Outcome got;
  got.count = SegmentOps::filter(in, out, keepsBooks, oneFile(out, compression), &got.error);
  got.ok = got.error.empty();
  return got;
}

Outcome runExtractSymbols(const fs::path& in, const fs::path& out, CompressionType compression)
{
  Outcome got;
  got.count = SegmentOps::extractSymbols(in, out, {2}, oneFile(out, compression), &got.error);
  got.ok = got.error.empty();
  return got;
}

Outcome runExtractTimeRange(const fs::path& in, const fs::path& out, CompressionType compression)
{
  Outcome got;
  got.count = SegmentOps::extractTimeRange(in, out, kBase + kFrom * kStep, kBase + kTo * kStep,
                                           oneFile(out, compression), nullptr, &got.error);
  got.ok = got.error.empty();
  return got;
}

Outcome runExportBinary(const fs::path& in, const fs::path& out, CompressionType compression)
{
  const auto r = SegmentOps::exportData(in, ExportConfig{.output_path = out,
                                                         .format = ExportFormat::Binary,
                                                         .books_only = true,
                                                         .compression = compression});
  return Outcome{.ok = r.success, .count = r.events_exported, .error = joined(r.errors)};
}

Outcome runMerge(const fs::path& in, const fs::path& out, CompressionType compression)
{
  const auto r = SegmentOps::merge({in}, MergeConfig{.output_dir = out.parent_path(),
                                                     .output_name = out.filename().string(),
                                                     .compression = compression});
  return Outcome{.ok = r.success,
                 .count = r.events_written,
                 .bytes = r.bytes_written,
                 .error = joined(r.errors)};
}

const Operation kOperations[] = {
    {"recompress", runRecompress, keepsAll, false},
    {"filter", runFilter, keepsBooks, false},
    {"extractSymbols", runExtractSymbols, keepsOneSymbol, false},
    {"extractTimeRange", runExtractTimeRange, keepsWindow, false},
    {"exportDataBinary", runExportBinary, keepsBooks, false},
    {"merge", runMerge, keepsAll, true},
};

void expectSucceeded(const Outcome& got, uint64_t events)
{
  EXPECT_TRUE(got.ok);
  EXPECT_EQ(got.error, "");
  if (got.count)
  {
    EXPECT_EQ(*got.count, events);
  }
}

void expectRefused(const Outcome& got, const fs::path& named)
{
  EXPECT_FALSE(got.ok);
  EXPECT_TRUE(mentions(got.error, named));
  EXPECT_EQ(got.count.value_or(0), 0u);
  EXPECT_EQ(got.bytes.value_or(0), 0u);
}

// ---- fixtures --------------------------------------------------------------

class SegmentOpsOutput : public SegmentFilesTest
{
};

class SegmentOperation : public SegmentOpsOutput, public ::testing::WithParamInterface<Operation>
{
};

INSTANTIATE_TEST_SUITE_P(Each, SegmentOperation, ::testing::ValuesIn(kOperations),
                         [](const auto& info)
                         { return std::string(info.param.name); });

// One file under two names. `root` is laid out by layOutForSpelling.
struct Spelling
{
  std::string name;
  fs::path cwd;
  fs::path in;
  fs::path out;
};

void layOutForSpelling(const fs::path& root, CompressionType compression)
{
  fs::create_directories(root / "real" / "sub");
  fs::create_directories(root / "other");
  writeSegment(root / "real" / "tape.lrvx", fullTape(), compression);
#ifndef _WIN32
  fs::create_symlink(root / "real" / "tape.lrvx", root / "other" / "link.lrvx");
  fs::create_symlink("link.lrvx", root / "other" / "chain.lrvx");
  fs::create_symlink("../real/tape.lrvx", root / "other" / "relative.lrvx");
  fs::create_directory_symlink(root / "real", root / "linked");
#endif
}

std::vector<Spelling> spellings(const fs::path& root)
{
  const fs::path real = root / "real";
  const fs::path file = real / "tape.lrvx";
  std::vector<Spelling> out{
      {"the same path", root, file, file},
      {"relative output", real, file, "./tape.lrvx"},
      {"relative input", real, "./tape.lrvx", file},
      {"relative on both sides", root, "real/tape.lrvx", "real/tape.lrvx"},
      {"relative from below", real / "sub", file, "../tape.lrvx"},
      {"dir/../dir/x", root, file, real / ".." / "real" / "tape.lrvx"},
      {"dir/sub/../x as the input", root, real / "sub" / ".." / "tape.lrvx", file},
      {"dir/./x", root, file, real / "." / "tape.lrvx"},
  };
#ifndef _WIN32
  const fs::path other = root / "other";
  out.push_back({"output through a link", root, file, other / "link.lrvx"});
  out.push_back({"input through a link", root, other / "link.lrvx", file});
  out.push_back({"both through the link", root, other / "link.lrvx", other / "link.lrvx"});
  out.push_back({"output through a relative link", root, file, other / "relative.lrvx"});
  out.push_back({"output through a link to a link", root, file, other / "chain.lrvx"});
  out.push_back({"output through a linked directory", root, file, root / "linked" / "tape.lrvx"});
#endif
  return out;
}

#ifndef _WIN32
class Umask
{
 public:
  explicit Umask(mode_t mask) : _old(::umask(mask)) {}
  ~Umask() { ::umask(_old); }
  Umask(const Umask&) = delete;
  Umask& operator=(const Umask&) = delete;

 private:
  mode_t _old;
};

// A directory in which no file can be created while this lives.
class ReadOnlyDirectory
{
 public:
  explicit ReadOnlyDirectory(const fs::path& dir) : _dir(dir) { ::chmod(_dir.c_str(), 0555); }
  ~ReadOnlyDirectory() { ::chmod(_dir.c_str(), 0755); }
  ReadOnlyDirectory(const ReadOnlyDirectory&) = delete;
  ReadOnlyDirectory& operator=(const ReadOnlyDirectory&) = delete;

 private:
  fs::path _dir;
};

int permissionBits(const fs::path& p)
{
  struct stat st = {};
  return ::stat(p.c_str(), &st) == 0 ? static_cast<int>(st.st_mode & 07777) : -1;
}

// Nothing is refused to root.
bool isRoot() { return ::geteuid() == 0; }
#endif

// ===========================================================================
// Output = input
// ===========================================================================

TEST_P(SegmentOperation, InPlaceGivesWhatASeparateOutputGives)
{
  const Operation& op = GetParam();
  Events shuffled = fullTape();
  for (size_t i = 0; i + 250 < shuffled.size(); i += 500)
  {
    std::swap(shuffled[i], shuffled[i + 250]);
  }
  const std::pair<const char*, Events> tapes[] = {{"in order", fullTape()},
                                                  {"out of order", shuffled}};

  for (const auto& [order, events] : tapes)
  {
    for (const auto from : kCompressions)
    {
      for (const auto to : kCompressions)
      {
        SCOPED_TRACE(std::string(op.name) + ", " + nameOf(from) + " to " + nameOf(to) + ", " +
                     order);
        const fs::path dir = fresh("rec");
        writeSegment(dir / "tape.lrvx", events, from);
        const Prints wanted = [&]
        {
          Prints out;
          BinaryLogIterator iter(dir / "tape.lrvx");
          ReplayEvent ev;
          while (iter.next(ev))
          {
            if (op.keeps(ev))
            {
              out.push_back(printOf(ev));
            }
          }
          return out;
        }();
        ASSERT_GT(wanted.size(), 1000u);

        const Outcome separate = op.run(dir / "tape.lrvx", dir / "separate.lrvx", to);
        expectSucceeded(separate, wanted.size());
        const auto before = listing(dir);

        const Outcome in_place = op.run(dir / "tape.lrvx", dir / "tape.lrvx", to);
        expectSucceeded(in_place, wanted.size());
        EXPECT_EQ(in_place.bytes, separate.bytes);
        EXPECT_TRUE(onlyChanged(before, dir, {"tape.lrvx"}));
        expectSameSegment(dir / "separate.lrvx", dir / "tape.lrvx");
      }
    }
  }
}

TEST_P(SegmentOperation, InPlaceHoweverThePathIsSpelled)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  for (const auto compression : kCompressions)
  {
    const size_t n = spellings(_dir).size();
    for (size_t i = 0; i < n; ++i)
    {
      const fs::path root = fresh("root");
      layOutForSpelling(root, compression);
      const Spelling s = spellings(root)[i];
      SCOPED_TRACE(std::string(op.name) + ", " + nameOf(compression) + ", " + s.name);

      const auto before = listing(root);
      Outcome got;
      {
        WorkingDirectory cwd(s.cwd);
        got = op.run(s.in, s.out, compression);
      }
      expectSucceeded(got, wanted.size());
      EXPECT_TRUE(holds(root / "real" / "tape.lrvx", wanted));
      EXPECT_TRUE(onlyChanged(before, root, {"real/tape.lrvx"}));
    }
  }
}

// A relative path with no directory in it at all.
TEST_P(SegmentOperation, InPlaceUnderABareFileName)
{
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", fullTape());
  const auto before = listing(_dir);
  const Prints wanted = printsOf(fullTape(), op.keeps);
  {
    WorkingDirectory cwd(_dir);
    Outcome got;
    EXPECT_NO_THROW(got = op.run("tape.lrvx", "tape.lrvx", CompressionType::None));
    expectSucceeded(got, wanted.size());
  }
  EXPECT_TRUE(onlyChanged(before, _dir, {"tape.lrvx"}));
  EXPECT_TRUE(holds(_dir / "tape.lrvx", wanted));
}

// ===========================================================================
// An input that cannot be read whole
// ===========================================================================

TEST_P(SegmentOperation, ADamagedInputIsNotReplacedByWhatCouldBeRead)
{
  const Operation& op = GetParam();
  for (const auto& damage : kDamages)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + damage.name);
    const fs::path dir = fresh("rec");
    const fs::path tape_path = dir / "tape.lrvx";
    ASSERT_NO_FATAL_FAILURE(writeDamaged(tape_path, damage));
    const auto before = listing(dir);

    const Outcome got = op.run(tape_path, tape_path, CompressionType::LZ4);
    expectRefused(got, tape_path);
    EXPECT_TRUE(untouched(before, dir));
  }
}

TEST_P(SegmentOperation, ADamagedInputLeavesTheOldOutputAsItWas)
{
  const Operation& op = GetParam();
  for (const auto& damage : kDamages)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + damage.name);
    const fs::path dir = fresh("rec");
    ASSERT_NO_FATAL_FAILURE(writeDamaged(dir / "tape.lrvx", damage));
    writeSegment(dir / "taken.lrvx", tape(300));
    const auto before = listing(dir);

    const Outcome got = op.run(dir / "tape.lrvx", dir / "taken.lrvx", CompressionType::LZ4);
    expectRefused(got, dir / "tape.lrvx");
    if (op.keeps_partial_result)
    {
      EXPECT_TRUE(mentions(got.error, dir / "taken.lrvx"));
    }
    EXPECT_TRUE(untouched(before, dir));
  }
}

TEST_P(SegmentOperation, ADamagedInputWithNoFileAtTheOutput)
{
  const Operation& op = GetParam();
  for (const auto& damage : kDamages)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + damage.name);
    const fs::path dir = fresh("rec");
    ASSERT_NO_FATAL_FAILURE(writeDamaged(dir / "tape.lrvx", damage));
    const auto before = listing(dir);

    const Outcome got = op.run(dir / "tape.lrvx", dir / "out.lrvx", CompressionType::LZ4);
    if (op.keeps_partial_result)
    {
      const Prints readable = contentsOf(dir / "tape.lrvx").events;
      EXPECT_FALSE(got.ok);
      EXPECT_TRUE(mentions(got.error, dir / "tape.lrvx"));
      EXPECT_EQ(got.count.value_or(0), readable.size());
      EXPECT_GT(got.bytes.value_or(0), 0u);
      EXPECT_TRUE(onlyChanged(before, dir, {"out.lrvx"}));
      EXPECT_TRUE(holds(dir / "out.lrvx", readable));
    }
    else
    {
      expectRefused(got, dir / "tape.lrvx");
      EXPECT_TRUE(untouched(before, dir));
    }
  }
}

TEST_P(SegmentOperation, TheTailOfASegmentStillBeingWrittenIsANormalEnd)
{
  const Operation& op = GetParam();
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + nameOf(compression));
    const fs::path dir = fresh("rec");
    ASSERT_NO_FATAL_FAILURE(writeLiveTail(dir / "tape.lrvx", compression));
    Prints wanted = printsOf(fullTape());
    wanted.resize(contentsOf(dir / "tape.lrvx").events.size());
    ASSERT_TRUE(holds(dir / "tape.lrvx", wanted));
    wanted = printsOf(tape(static_cast<int>(wanted.size())), op.keeps);
    const auto before = listing(dir);

    const Outcome got = op.run(dir / "tape.lrvx", dir / "out.lrvx", compression);
    expectSucceeded(got, wanted.size());
    EXPECT_TRUE(onlyChanged(before, dir, {"out.lrvx"}));
    EXPECT_TRUE(holds(dir / "out.lrvx", wanted));
  }
}

TEST_P(SegmentOperation, TheTailOfASegmentStillBeingWrittenInPlace)
{
  const Operation& op = GetParam();
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + nameOf(compression));
    const fs::path dir = fresh("rec");
    ASSERT_NO_FATAL_FAILURE(writeLiveTail(dir / "tape.lrvx", compression));
    const auto readable = contentsOf(dir / "tape.lrvx").events.size();
    const Prints wanted = printsOf(tape(static_cast<int>(readable)), op.keeps);
    const auto before = listing(dir);

    const Outcome got = op.run(dir / "tape.lrvx", dir / "tape.lrvx", compression);
    expectSucceeded(got, wanted.size());
    EXPECT_TRUE(onlyChanged(before, dir, {"tape.lrvx"}));
    EXPECT_TRUE(holds(dir / "tape.lrvx", wanted));
  }
}

// The index is not part of the recording: every event is still there.
TEST_P(SegmentOperation, AFileCutInsideItsIndexIsReadWhole)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + nameOf(compression));
    const fs::path dir = fresh("rec");
    writeSegment(dir / "tape.lrvx", fullTape(), compression);
    fs::resize_file(dir / "tape.lrvx", fs::file_size(dir / "tape.lrvx") - 40);
    ASSERT_FALSE(contentsOf(dir / "tape.lrvx").index_usable);

    const Outcome got = op.run(dir / "tape.lrvx", dir / "out.lrvx", compression);
    expectSucceeded(got, wanted.size());
    EXPECT_TRUE(holds(dir / "out.lrvx", wanted));
  }
}

TEST_P(SegmentOperation, AnInputThatCannotBeOpenedLeavesTheOldOutputAsItWas)
{
  const Operation& op = GetParam();
  writeGarbage(_dir / "garbage.lrvx");
  writeSegment(_dir / "taken.lrvx", tape(300));
  const auto before = listing(_dir);
  for (const char* name : {"garbage.lrvx", "missing.lrvx"})
  {
    SCOPED_TRACE(std::string(op.name) + ", " + name);
    const Outcome got = op.run(_dir / name, _dir / "taken.lrvx", CompressionType::None);
    EXPECT_EQ(got.count.value_or(0), 0u);
    EXPECT_TRUE(untouched(before, _dir));
    op.run(_dir / name, _dir / "free.lrvx", CompressionType::None);
    EXPECT_TRUE(untouched(before, _dir));
  }
}

// ===========================================================================
// What stays as it is on good input
// ===========================================================================

TEST_P(SegmentOperation, ReplacesAnOlderOutputAndLeavesNothingElse)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  writeSegment(_dir / "tape.lrvx", fullTape());
  writeSegment(_dir / "taken.lrvx", tape(kEvents + 2000), CompressionType::LZ4);
  const auto before = listing(_dir);

  const Outcome got = op.run(_dir / "tape.lrvx", _dir / "taken.lrvx", CompressionType::None);
  expectSucceeded(got, wanted.size());
  EXPECT_TRUE(onlyChanged(before, _dir, {"taken.lrvx"}));
  EXPECT_TRUE(holds(_dir / "taken.lrvx", wanted));
}

TEST_P(SegmentOperation, CreatesAMissingOutputDirectory)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  writeSegment(_dir / "tape.lrvx", fullTape());
  const auto before = listing(_dir);

  const Outcome got =
      op.run(_dir / "tape.lrvx", _dir / "new" / "deeper" / "out.lrvx", CompressionType::LZ4);
  expectSucceeded(got, wanted.size());
  EXPECT_TRUE(onlyChanged(before, _dir, {"new", "new/deeper", "new/deeper/out.lrvx"}));
  EXPECT_TRUE(holds(_dir / "new" / "deeper" / "out.lrvx", wanted));
}

TEST_P(SegmentOperation, NothingToWriteCreatesNoFileAndReplacesNone)
{
  const Operation& op = GetParam();
  writeEventlessSegment(_dir / "eventless.lrvx");
  writeSegment(_dir / "taken.lrvx", tape(300));
  const auto before = listing(_dir);
  for (const char* out : {"free.lrvx", "taken.lrvx", "eventless.lrvx"})
  {
    SCOPED_TRACE(std::string(op.name) + " to " + out);
    const Outcome got = op.run(_dir / "eventless.lrvx", _dir / out, CompressionType::None);
    EXPECT_EQ(got.count.value_or(0), 0u);
    EXPECT_EQ(got.error, "");
    EXPECT_TRUE(untouched(before, _dir));
  }
}

#ifndef _WIN32
TEST_P(SegmentOperation, AnOutputThatIsALinkStaysOne)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  fs::create_directories(_dir / "rec");
  fs::create_directories(_dir / "store");
  writeSegment(_dir / "rec" / "tape.lrvx", fullTape());
  writeSegment(_dir / "store" / "kept.lrvx", tape(300));
  fs::create_symlink("../store/kept.lrvx", _dir / "rec" / "out.lrvx");
  const auto before = listing(_dir);

  const Outcome got =
      op.run(_dir / "rec" / "tape.lrvx", _dir / "rec" / "out.lrvx", CompressionType::LZ4);
  expectSucceeded(got, wanted.size());
  EXPECT_TRUE(onlyChanged(before, _dir, {"store/kept.lrvx"}));
  EXPECT_TRUE(holds(_dir / "store" / "kept.lrvx", wanted));
}

TEST_P(SegmentOperation, ALinkInAReadOnlyDirectoryStillLeadsToTheOutput)
{
  const Operation& op = GetParam();
  fs::create_directories(_dir / "rec");
  fs::create_directories(_dir / "store");
  writeSegment(_dir / "rec" / "tape.lrvx", fullTape());
  writeSegment(_dir / "store" / "kept.lrvx", tape(300));
  fs::create_symlink("../store/kept.lrvx", _dir / "rec" / "out.lrvx");
  const auto before = listing(_dir);
  const ReadOnlyDirectory closed(_dir / "rec");

  const Outcome got =
      op.run(_dir / "rec" / "tape.lrvx", _dir / "rec" / "out.lrvx", CompressionType::None);
  EXPECT_TRUE(got.ok) << got.error;
  EXPECT_TRUE(onlyChanged(before, _dir, {"store/kept.lrvx"}));
  EXPECT_TRUE(holds(_dir / "store" / "kept.lrvx", printsOf(fullTape(), op.keeps)));
}

TEST_P(SegmentOperation, LinksInACircleAreNoOutput)
{
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", fullTape());
  fs::create_symlink("back.lrvx", _dir / "out.lrvx");
  fs::create_symlink("out.lrvx", _dir / "back.lrvx");
  const auto before = listing(_dir);

  const Outcome got = op.run(_dir / "tape.lrvx", _dir / "out.lrvx", CompressionType::None);
  expectRefused(got, _dir / "out.lrvx");
  EXPECT_TRUE(untouched(before, _dir));
}

TEST_P(SegmentOperation, AnOutputThatIsALinkToNoFileCreatesTheFile)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  fs::create_directories(_dir / "rec");
  fs::create_directories(_dir / "store");
  writeSegment(_dir / "rec" / "tape.lrvx", fullTape());
  fs::create_symlink("../store/new.lrvx", _dir / "rec" / "out.lrvx");
  const auto before = listing(_dir);

  const Outcome got =
      op.run(_dir / "rec" / "tape.lrvx", _dir / "rec" / "out.lrvx", CompressionType::None);
  expectSucceeded(got, wanted.size());
  EXPECT_TRUE(onlyChanged(before, _dir, {"store/new.lrvx"}));
  EXPECT_TRUE(holds(_dir / "store" / "new.lrvx", wanted));
}

TEST_P(SegmentOperation, AReplacedFileKeepsItsPermissionsAndANewOneGetsTheUsualOnes)
{
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", fullTape());
  for (const mode_t mask : {022, 027, 077})
  {
    SCOPED_TRACE("umask " + std::to_string(mask));
    const Umask usual(mask);
    fs::remove(_dir / "free.lrvx");
    ASSERT_TRUE(op.run(_dir / "tape.lrvx", _dir / "free.lrvx", CompressionType::None).ok);
    EXPECT_EQ(permissionBits(_dir / "free.lrvx"), static_cast<int>(0666 & ~mask));

    for (const mode_t mode : {0600, 0640, 0664, 0755})
    {
      SCOPED_TRACE("a file of mode " + std::to_string(mode));
      // Another file, and the input itself.
      for (const char* out : {"taken.lrvx", "copy.lrvx"})
      {
        SCOPED_TRACE(out);
        fs::remove(_dir / "taken.lrvx");
        fs::remove(_dir / "copy.lrvx");
        writeSegment(_dir / "taken.lrvx", tape(20));
        fs::copy_file(_dir / "tape.lrvx", _dir / "copy.lrvx");
        ASSERT_EQ(::chmod((_dir / out).c_str(), mode), 0);
        const std::string old = slurp(_dir / out);
        ASSERT_TRUE(op.run(_dir / "copy.lrvx", _dir / out, CompressionType::LZ4).ok);
        EXPECT_NE(slurp(_dir / out), old);
        EXPECT_EQ(permissionBits(_dir / out), static_cast<int>(mode));
      }
    }
  }
}

// ===========================================================================
// A result that cannot be written
// ===========================================================================

TEST_P(SegmentOperation, AWriteThatFailsLeavesEverythingAsItWas)
{
  const Operation& op = GetParam();
  // 50 events stay in the stdio buffer, and in the block buffer of a
  // compressed segment, until the output is closed. They span the window of
  // extractTimeRange, which logs a warning when it is asked for more.
  for (const int n : {50, kEvents})
  {
    const Events events =
        n == kEvents ? fullTape() : tape(n, kBase + kFrom * kStep, 75 * kStep, kFrom);
    for (const auto compression : kCompressions)
    {
      const fs::path probe = fresh("probe");
      writeSegment(probe / "tape.lrvx", events);
      ASSERT_TRUE(op.run(probe / "tape.lrvx", probe / "out.lrvx", compression).ok);
      const uint64_t whole = fs::file_size(probe / "out.lrvx");

      // Room for all but the end of the index, for half the file, and for
      // little more than its header.
      for (const uint64_t cap : {whole - 8, whole / 2, uint64_t{100}})
      {
        for (const char* out : {"free.lrvx", "taken.lrvx", "tape.lrvx"})
        {
          SCOPED_TRACE(std::string(op.name) + ", " + std::to_string(n) + " events, " +
                       nameOf(compression) + ", room for " + std::to_string(cap) + " of " +
                       std::to_string(whole) + " bytes, to " + out);
          const fs::path dir = fresh("rec");
          writeSegment(dir / "tape.lrvx", events);
          writeSegment(dir / "taken.lrvx", tape(20));
          const auto before = listing(dir);

          Outcome got;
          bool capped = false;
          {
            FileSizeCap limit(cap);
            capped = limit.set();
            got = op.run(dir / "tape.lrvx", dir / out, compression);
          }
          ASSERT_TRUE(capped);
          EXPECT_FALSE(got.ok);
          EXPECT_TRUE(mentions(got.error, dir / out));
          EXPECT_TRUE(untouched(before, dir));
        }
      }
    }
  }
}

TEST_P(SegmentOperation, WhereNoFileCanBeCreatedTheOutputCannotBeWritten)
{
  if (isRoot())
  {
    GTEST_SKIP() << "root may create a file anywhere";
  }
  const Operation& op = GetParam();
  const fs::path dir = fresh("rec");
  writeSegment(dir / "tape.lrvx", fullTape());
  writeSegment(dir / "taken.lrvx", tape(20));
  const auto before = listing(dir);
  const ReadOnlyDirectory closed(dir);
  // The last one asks for a directory that cannot be created, the one before
  // it for a directory where a file is.
  for (const fs::path& out : {dir / "free.lrvx", dir / "taken.lrvx", dir / "tape.lrvx",
                              dir / "taken.lrvx" / "out.lrvx", dir / "new" / "out.lrvx"})
  {
    SCOPED_TRACE(out);
    const Outcome got = op.run(dir / "tape.lrvx", out, CompressionType::None);
    EXPECT_FALSE(got.ok);
    EXPECT_EQ(got.count.value_or(0), 0u);
    EXPECT_EQ(got.bytes.value_or(0), 0u);
    EXPECT_THAT(got.error, HasSubstr("Cannot write output file: " + out.string()));
    EXPECT_TRUE(untouched(before, dir));
  }
}

TEST_P(SegmentOperation, AWriteProtectedOutputIsNotReplaced)
{
  if (isRoot())
  {
    GTEST_SKIP() << "root may write any file";
  }
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", fullTape());
  writeSegment(_dir / "taken.lrvx", tape(20));
  ASSERT_EQ(::chmod((_dir / "tape.lrvx").c_str(), 0444), 0);
  ASSERT_EQ(::chmod((_dir / "taken.lrvx").c_str(), 0444), 0);
  const auto before = listing(_dir);
  for (const char* out : {"taken.lrvx", "tape.lrvx"})
  {
    SCOPED_TRACE(out);
    const Outcome got = op.run(_dir / "tape.lrvx", _dir / out, CompressionType::None);
    EXPECT_FALSE(got.ok);
    EXPECT_THAT(got.error, HasSubstr("Cannot write output file: " + (_dir / out).string()));
    EXPECT_TRUE(untouched(before, _dir));
    EXPECT_EQ(permissionBits(_dir / out), 0444);
  }
}
#endif

#ifndef _WIN32
// The header of a segment is written last, which a pipe cannot take.
TEST_P(SegmentOperation, ASegmentIntoAPipeIsAnError)
{
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", tape(20, kBase + kFrom * kStep, 150 * kStep));
  ASSERT_EQ(::mkfifo((_dir / "pipe").c_str(), 0600), 0);
  const int reader = ::open((_dir / "pipe").c_str(), O_RDONLY | O_NONBLOCK);
  ASSERT_GE(reader, 0);
  const auto before = listing(_dir);

  const Outcome got = op.run(_dir / "tape.lrvx", _dir / "pipe", CompressionType::None);
  ::close(reader);
  expectRefused(got, _dir / "pipe");
  EXPECT_TRUE(untouched(before, _dir));
}
#endif

TEST_P(SegmentOperation, ADirectoryAtTheOutputPathIsAnError)
{
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", fullTape());
  fs::create_directories(_dir / "out.lrvx");
  spit(_dir / "out.lrvx" / "notes.txt", "kept");
  const auto before = listing(_dir);

  const Outcome got = op.run(_dir / "tape.lrvx", _dir / "out.lrvx", CompressionType::None);
  EXPECT_FALSE(got.ok);
  EXPECT_TRUE(mentions(got.error, _dir / "out.lrvx"));
  EXPECT_TRUE(untouched(before, _dir));
}

// What a process that was stopped halfway has left, under the names the next
// operations would take.
TEST_F(SegmentOpsOutput, ATemporaryFileOfAnotherIsLeftAlone)
{
  writeSegment(_dir / "tape.lrvx", tape(300));
  const fs::path out = fresh("out");
  const auto run = [&](const std::function<bool(const ReplayEvent&)>& predicate)
  {
    std::string error;
    EXPECT_EQ(SegmentOps::filter(_dir / "tape.lrvx", out / "all.lrvx", predicate,
                                 oneFile(out / "all.lrvx", CompressionType::None), &error),
              300u);
    EXPECT_EQ(error, "");
  };
  std::string temporary;
  run([&](const ReplayEvent&)
      {
        temporary = listing(out).empty() ? "" : listing(out).begin()->first;
        return true; });
  std::smatch parts;
  ASSERT_TRUE(std::regex_match(temporary, parts, std::regex("(.*\\.)([0-9]+)(\\.tmp)")))
      << temporary;
  for (int next = 1; next <= 3; ++next)
  {
    spit(out / (parts.str(1) + std::to_string(std::stoi(parts.str(2)) + next) + parts.str(3)),
         "another's");
  }

  const auto before = listing(out);
  ASSERT_EQ(before.size(), 4u);
  run(keepsAll);
  EXPECT_TRUE(onlyChanged(before, out, {"all.lrvx"}));
  EXPECT_TRUE(holds(out / "all.lrvx", printsOf(tape(300))));
}

#ifndef _WIN32
// The longest name a file can have, and one that leaves less room behind it
// than the name of a temporary file takes.
constexpr std::array<size_t, 2> kLongNames{250, 255};

std::string nameOfLength(size_t bytes, char filler = 'n')
{
  const std::string extension = ".lrvx";
  return std::string(bytes - extension.size(), filler) + extension;
}

TEST_P(SegmentOperation, AnOutputWithALongName)
{
  const Operation& op = GetParam();
  const Prints wanted = printsOf(fullTape(), op.keeps);
  for (const size_t bytes : kLongNames)
  {
    const std::string name = nameOfLength(bytes);
    const fs::path dir = fresh("rec");
    writeSegment(dir / "tape.lrvx", fullTape());
    fs::create_symlink(name, dir / "link.lrvx");
    const auto check = [&](const char* what, const fs::path& in, const fs::path& out)
    {
      SCOPED_TRACE(std::string(op.name) + ", " + std::to_string(bytes) + " bytes, " + what);
      const auto before = listing(dir);
      Outcome got;
      {
        WorkingDirectory cwd(dir);
        got = op.run(in, out, CompressionType::LZ4);
      }
      expectSucceeded(got, wanted.size());
      EXPECT_TRUE(onlyChanged(before, dir, {name}));
      ASSERT_TRUE(holds(dir / name, wanted));
      EXPECT_EQ(headerIn(slurp(dir / name)).compression, static_cast<uint8_t>(CompressionType::LZ4));
    };

    check("a new file", dir / "tape.lrvx", dir / name);
    writeSegment(dir / name, tape(20));
    check("over an older file", dir / "tape.lrvx", dir / name);
    writeSegment(dir / name, tape(20));
    check("through a link", dir / "tape.lrvx", dir / "link.lrvx");
    fs::remove(dir / name);
    check("through a link to no file", dir / "tape.lrvx", dir / "link.lrvx");
    fs::remove(dir / name);
    check("a bare file name", "tape.lrvx", name);
    writeSegment(dir / name, fullTape());
    check("in place", dir / name, dir / name);
  }
}

TEST_P(SegmentOperation, AnOutputWithANameNoFileCanHave)
{
  const Operation& op = GetParam();
  writeSegment(_dir / "tape.lrvx", fullTape());
  writeSegment(_dir / nameOfLength(255), tape(20));
  const auto before = listing(_dir);
  const fs::path out = _dir / nameOfLength(256);

  const Outcome got = op.run(_dir / "tape.lrvx", out, CompressionType::None);
  expectRefused(got, out);
  EXPECT_THAT(got.error, HasSubstr("Cannot write output file: " + out.string()));
  EXPECT_TRUE(untouched(before, _dir));
}

TEST_P(SegmentOperation, AFailureUnderALongNameLeavesEverythingAsItWas)
{
  const Operation& op = GetParam();
  for (const size_t bytes : kLongNames)
  {
    SCOPED_TRACE(std::string(op.name) + ", " + std::to_string(bytes) + " bytes");
    const fs::path dir = fresh("rec");
    ASSERT_NO_FATAL_FAILURE(writeDamaged(dir / "damaged.lrvx", kDamages[0]));
    writeSegment(dir / "tape.lrvx", fullTape());
    writeSegment(dir / nameOfLength(bytes), tape(20));
    const auto before = listing(dir);

    const Outcome unread =
        op.run(dir / "damaged.lrvx", dir / nameOfLength(bytes), CompressionType::None);
    expectRefused(unread, dir / "damaged.lrvx");
    EXPECT_TRUE(untouched(before, dir));

    for (const char filler : {'n', 'f'})  // the older file, and a free name
    {
      const fs::path out = dir / nameOfLength(bytes, filler);
      Outcome unwritten;
      bool capped = false;
      {
        FileSizeCap limit(20'000);
        capped = limit.set();
        unwritten = op.run(dir / "tape.lrvx", out, CompressionType::None);
      }
      ASSERT_TRUE(capped);
      expectRefused(unwritten, out);
      EXPECT_TRUE(untouched(before, dir));
    }
  }
}

// Their temporary files are not named after them, and still are two files,
// neither of them a segment, and none of them one that was there.
TEST_F(SegmentOpsOutput, TwoOutputsWithLongNamesAtOnce)
{
  const Events other = tape(2000, kBase, kStep, 50'000);
  const std::string outer = nameOfLength(255, 'o');
  const std::string inner = nameOfLength(255, 'i');
  writeSegment(_dir / "tape.lrvx", fullTape());
  writeSegment(_dir / "other.lrvx", other);
  const auto before = listing(_dir);

  int seen = 0;
  std::set<std::string> visible;
  std::string anothers;
  const auto predicate = [&](const ReplayEvent&)
  {
    if (++seen == 3000)
    {
      visible = segmentsIn(_dir);
      std::smatch parts;
      for (const auto& [name, bytes] : listing(_dir))
      {
        if (std::regex_match(name, parts, std::regex("(lrvx\\.[0-9]+\\.)([0-9]+)(\\.tmp)")))
        {
          anothers = parts.str(1) + std::to_string(std::stoi(parts.str(2)) + 1) + parts.str(3);
        }
      }
      if (!anothers.empty())
      {
        spit(_dir / anothers, "another's");
      }
      std::string error;
      EXPECT_TRUE(SegmentOps::recompress(_dir / "other.lrvx", _dir / inner, CompressionType::LZ4,
                                         &error));
      EXPECT_EQ(error, "");
    }
    return true;
  };
  std::string error;
  EXPECT_EQ(SegmentOps::filter(_dir / "tape.lrvx", _dir / outer, predicate,
                               oneFile(_dir / outer, CompressionType::None), &error),
            static_cast<uint64_t>(kEvents));
  EXPECT_EQ(error, "");
  EXPECT_EQ(visible, (std::set<std::string>{"other.lrvx", "tape.lrvx"}));
  ASSERT_NE(anothers, "") << "no temporary file named after lrvx";
  EXPECT_EQ(slurp(_dir / anothers), "another's");
  EXPECT_TRUE(onlyChanged(before, _dir, {outer, inner, anothers}));
  EXPECT_TRUE(holds(_dir / outer, printsOf(fullTape())));
  EXPECT_TRUE(holds(_dir / inner, printsOf(other)));
}
#endif

#ifndef _WIN32
TEST_P(SegmentOperation, OperationsOnOneOutputAtOnceDoNotMix)
{
  const Operation& op = GetParam();
  const Events first = fullTape();
  const Events second = tape(kEvents, kBase, kStep, 30'000);
  writeSegment(_dir / "first.lrvx", first);
  writeSegment(_dir / "second.lrvx", second, CompressionType::LZ4);
  const Prints wanted[] = {printsOf(first, op.keeps), printsOf(second, op.keeps)};
  const auto before = listing(_dir);
  const fs::path out = _dir / "out.lrvx";
  const auto whole = [&]
  {
    // Read once: another thread may replace the file between two reads.
    const Contents now = contentsOf(out);
    return now.whole && (now.events == wanted[0] || now.events == wanted[1]);
  };

  std::atomic<int> failed{0};
  std::atomic<int> mixed{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t)
  {
    threads.emplace_back(
        [&, t]
        {
          const fs::path in = _dir / (t % 2 == 0 ? "first.lrvx" : "second.lrvx");
          for (int round = 0; round < 5; ++round)
          {
            const Outcome got = op.run(in, out, CompressionType::None);
            if (!got.ok || (got.count && *got.count != wanted[t % 2].size()))
            {
              ++failed;
            }
            // Whichever result is there by now, it is there whole.
            if (!whole())
            {
              ++mixed;
            }
          }
        });
  }
  for (auto& t : threads)
  {
    t.join();
  }
  EXPECT_EQ(failed.load(), 0);
  EXPECT_EQ(mixed.load(), 0) << "times out of 20 the output was neither result";
  EXPECT_TRUE(onlyChanged(before, _dir, {"out.lrvx"}));
  EXPECT_TRUE(whole());
}
#endif

// ===========================================================================
// filter: the caller's predicate
// ===========================================================================

TEST_F(SegmentOpsOutput, AnExceptionFromTheFilterPredicateChangesNothing)
{
  for (const auto compression : kCompressions)
  {
    for (const int at : {0, 3000, kEvents - 1})
    {
      for (const char* out : {"free.lrvx", "taken.lrvx", "tape.lrvx"})
      {
        SCOPED_TRACE(std::string(nameOf(compression)) + ", thrown at event " + std::to_string(at) +
                     ", to " + out);
        const fs::path dir = fresh("rec");
        writeSegment(dir / "tape.lrvx", fullTape());
        writeSegment(dir / "taken.lrvx", tape(300));
        const auto before = listing(dir);

        int seen = 0;
        const auto predicate = [&](const ReplayEvent&)
        {
          if (seen++ == at)
          {
            throw std::runtime_error("the caller's own");
          }
          return true;
        };
        try
        {
          SegmentOps::filter(dir / "tape.lrvx", dir / out, predicate,
                             oneFile(dir / out, compression));
          ADD_FAILURE() << "the exception did not reach the caller";
        }
        catch (const std::runtime_error& e)
        {
          EXPECT_STREQ(e.what(), "the caller's own");
        }
        EXPECT_TRUE(untouched(before, dir));
      }
    }
  }
}

TEST_F(SegmentOpsOutput, AnUnfinishedFilterShowsNoSegment)
{
  for (const auto compression : kCompressions)
  {
    for (const char* out : {"free.lrvx", "taken.lrvx", "tape.lrvx"})
    {
      SCOPED_TRACE(std::string(nameOf(compression)) + ", to " + out);
      const fs::path dir = fresh("rec");
      writeSegment(dir / "tape.lrvx", fullTape());
      writeSegment(dir / "taken.lrvx", tape(300));
      const auto tape_before = slurp(dir / "tape.lrvx");
      const auto taken_before = slurp(dir / "taken.lrvx");

      int seen = 0;
      std::set<std::string> visible;
      bool changed = false;
      const auto predicate = [&](const ReplayEvent&)
      {
        if (++seen % 1000 == 0)
        {
          visible.merge(segmentsIn(dir));
          changed = changed || slurp(dir / "tape.lrvx") != tape_before ||
                    slurp(dir / "taken.lrvx") != taken_before;
        }
        return true;
      };
      std::string error;
      EXPECT_EQ(SegmentOps::filter(dir / "tape.lrvx", dir / out, predicate,
                                   oneFile(dir / out, compression), &error),
                static_cast<uint64_t>(kEvents));
      EXPECT_EQ(error, "");
      EXPECT_EQ(visible, (std::set<std::string>{"tape.lrvx", "taken.lrvx"}));
      EXPECT_FALSE(changed) << "a file changed before the operation was over";
    }
  }
}

// The second operation starts and ends inside the first, so a file the two
// shared would hold the events of both.
TEST_F(SegmentOpsOutput, AnOperationInsideAnotherOnTheSameOutput)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path dir = fresh("rec");
    const Events other = tape(2000, kBase, kStep, 50'000);
    writeSegment(dir / "tape.lrvx", fullTape());
    writeSegment(dir / "other.lrvx", other);
    const auto before = listing(dir);

    int seen = 0;
    const auto predicate = [&](const ReplayEvent&)
    {
      if (++seen == 3000)
      {
        std::string error;
        EXPECT_TRUE(
            SegmentOps::recompress(dir / "other.lrvx", dir / "out.lrvx", compression, &error));
        EXPECT_EQ(error, "");
        EXPECT_TRUE(holds(dir / "out.lrvx", printsOf(other)));
      }
      return true;
    };
    std::string error;
    EXPECT_EQ(SegmentOps::filter(dir / "tape.lrvx", dir / "out.lrvx", predicate,
                                 oneFile(dir / "out.lrvx", compression), &error),
              static_cast<uint64_t>(kEvents));
    EXPECT_EQ(error, "");
    EXPECT_TRUE(onlyChanged(before, dir, {"out.lrvx"}));
    EXPECT_TRUE(holds(dir / "out.lrvx", printsOf(fullTape())));
  }
}

TEST_F(SegmentOpsOutput, AFilterThatMatchesNothingLeavesItsInputAlone)
{
  writeSegment(_dir / "tape.lrvx", fullTape());
  const fs::path p = _dir / "tape.lrvx";
  const auto before = listing(_dir);
  const auto config = oneFile(p, CompressionType::None);

  std::string error = "left from before";
  EXPECT_EQ(SegmentOps::filter(
                p, p, [](const ReplayEvent&)
                { return false; },
                config, &error),
            0u);
  EXPECT_EQ(error, "");

  error = "left from before";
  EXPECT_EQ(SegmentOps::extractSymbols(p, p, {999}, config, &error), 0u);
  EXPECT_EQ(error, "");

  // Between two events.
  error = "left from before";
  EXPECT_EQ(SegmentOps::extractTimeRange(p, p, kBase + 1, kBase + 2, config, nullptr, &error), 0u);
  EXPECT_EQ(error, "");

  const auto exported = SegmentOps::exportData(
      p, ExportConfig{.output_path = p, .format = ExportFormat::Binary, .symbols = {999}});
  EXPECT_TRUE(exported.success);
  EXPECT_EQ(exported.events_exported, 0u);
  EXPECT_TRUE(exported.errors.empty());

  EXPECT_TRUE(untouched(before, _dir));
}

TEST_F(SegmentOpsOutput, AFilterWithNoFileNameNamesAndRotatesItsOwnFiles)
{
  fs::create_directories(_dir / "in");
  writeSegment(_dir / "in" / "tape.lrvx", fullTape());
  const WriterConfig config{.output_dir = _dir / "out", .max_segment_bytes = 200'000};

  std::string error;
  EXPECT_EQ(SegmentOps::filter(_dir / "in" / "tape.lrvx", _dir / "out", keepsAll, config, &error),
            static_cast<uint64_t>(kEvents));
  EXPECT_EQ(error, "");

  Prints all;
  const auto names = segmentsIn(_dir / "out");
  EXPECT_GT(names.size(), 1u);
  for (const auto& name : names)
  {
    const Contents got = contentsOf(_dir / "out" / name);
    EXPECT_TRUE(got.whole) << name;
    all.insert(all.end(), got.events.begin(), got.events.end());
  }
  EXPECT_TRUE(sameEvents(printsOf(fullTape()), all));
  EXPECT_EQ(listing(_dir / "out").size(), names.size());
}

TEST_F(SegmentOpsOutput, AFilterWithMetadataWritesItBesideTheOutput)
{
  fs::create_directories(_dir / "in");
  writeSegment(_dir / "in" / "tape.lrvx", fullTape());
  auto config = oneFile(_dir / "out" / "all.lrvx", CompressionType::None);
  config.metadata = RecordingMetadata{};
  std::string error;
  EXPECT_EQ(SegmentOps::filter(_dir / "in" / "tape.lrvx", _dir / "out" / "all.lrvx", keepsAll,
                               config, &error),
            static_cast<uint64_t>(kEvents));
  EXPECT_EQ(error, "");
  EXPECT_TRUE(holds(_dir / "out" / "all.lrvx", printsOf(fullTape())));
  EXPECT_TRUE(fs::exists(RecordingMetadata::metadataPath(_dir / "out")));
  EXPECT_EQ(listing(_dir / "out").size(), 2u);
}

TEST_F(SegmentOpsOutput, TheMetadataOfAFilterDescribesItsOutput)
{
  writeSegment(_dir / "tape.lrvx", fullTape());
  const auto metadataOf = [&](const std::function<bool(const ReplayEvent&)>& predicate,
                              bool has_book_tops)
  {
    const fs::path out = fresh("out");
    auto config = oneFile(out / "some.lrvx", CompressionType::LZ4);
    config.metadata = RecordingMetadata{};
    config.metadata->has_book_tops = has_book_tops;
    config.metadata->total_trades = 7;
    EXPECT_GT(SegmentOps::filter(_dir / "tape.lrvx", out / "some.lrvx", predicate, config), 0u);
    return RecordingMetadata::load(RecordingMetadata::metadataPath(out)).value();
  };
  const auto count = [](auto... types)
  {
    return static_cast<uint64_t>(std::count_if(fullTape().begin(), fullTape().end(),
                                               [=](const ReplayEvent& ev)
                                               { return ((ev.type == types) || ...); }));
  };

  const auto all = metadataOf(keepsAll, false);
  EXPECT_EQ(all.total_trades, count(EventType::Trade));
  EXPECT_EQ(all.total_book_updates,
            count(EventType::BookSnapshot, EventType::BookDelta, EventType::BookTop));
  EXPECT_TRUE(all.has_book_tops);
  EXPECT_TRUE(std::regex_match(
      all.recording_end, std::regex("\\d{4}-\\d\\d-\\d\\dT\\d\\d:\\d\\d:\\d\\d\\.\\d{3}Z")))
      << all.recording_end;

  const auto books = metadataOf(keepsBooks, false);
  EXPECT_EQ(books.total_trades, 0u);
  EXPECT_TRUE(books.has_book_tops);

  const auto isTrade = [](const ReplayEvent& ev)
  { return ev.type == EventType::Trade; };
  EXPECT_FALSE(metadataOf(isTrade, false).has_book_tops);
  EXPECT_TRUE(metadataOf(isTrade, true).has_book_tops) << "what the caller knew already";
}

// metadata.json describes the segment beside it, so it changes with that and
// not without it.
TEST_F(SegmentOpsOutput, AFilterThatPlacesNothingLeavesTheMetadataAlone)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", fullTape());
  ASSERT_NO_FATAL_FAILURE(writeDamaged(in / "damaged.lrvx", kDamages[1]));
  for (const bool older : {false, true})
  {
    SCOPED_TRACE(older ? "over an older metadata.json" : "no metadata.json yet");
    const fs::path out = fresh("out");
    const fs::path metadata = RecordingMetadata::metadataPath(out);
    writeSegment(out / "taken.lrvx", tape(20));
    fs::create_directories(out / "a_directory.lrvx");
    if (older)
    {
      spit(metadata, "{}");
    }
    const auto before = listing(out);
    const auto run = [&](const char* from, const char* to, const auto& predicate)
    {
      auto config = oneFile(out / to, CompressionType::None);
      config.metadata = RecordingMetadata{};
      std::string error;
      const uint64_t count = SegmentOps::filter(in / from, out / to, predicate, config, &error);
      return std::make_pair(count, error);
    };

    for (const char* to : {"free.lrvx", "taken.lrvx"})
    {
      SCOPED_TRACE(to);
      auto [count, error] = run("damaged.lrvx", to, keepsAll);
      EXPECT_EQ(count, 0u);
      EXPECT_TRUE(mentions(error, in / "damaged.lrvx"));
      EXPECT_TRUE(untouched(before, out));

      std::tie(count, error) = run("tape.lrvx", to, [](const ReplayEvent&)
                                   { return false; });
      EXPECT_EQ(count, 0u);
      EXPECT_EQ(error, "");
      EXPECT_TRUE(untouched(before, out));

      int seen = 0;
      const auto throwing = [&seen](const ReplayEvent&)
      { return ++seen < 100 ? true : throw std::runtime_error("the caller's own"); };
      EXPECT_THROW(run("tape.lrvx", to, throwing), std::runtime_error);
      EXPECT_TRUE(untouched(before, out));
    }
    auto [count, error] = run("tape.lrvx", "a_directory.lrvx", keepsAll);
    EXPECT_EQ(count, 0u);
    EXPECT_TRUE(mentions(error, out / "a_directory.lrvx"));
    EXPECT_TRUE(untouched(before, out));

    // Written whole, and then something else is at the output path.
    int seen = 0;
    std::tie(count, error) = run("tape.lrvx", "free.lrvx", [&](const ReplayEvent&)
                                 { return ++seen != 100 || fs::create_directory(out / "free.lrvx"); });
    EXPECT_EQ(count, 0u);
    EXPECT_TRUE(mentions(error, out / "free.lrvx"));
    EXPECT_TRUE(fs::remove(out / "free.lrvx"));
    EXPECT_TRUE(untouched(before, out));

    EXPECT_EQ(run("tape.lrvx", "taken.lrvx", keepsAll).first, static_cast<uint64_t>(kEvents));
    EXPECT_TRUE(onlyChanged(before, out, {"taken.lrvx", metadata.filename().string()}));
    EXPECT_GT(fs::file_size(metadata), 2u);
  }
}

TEST_F(SegmentOpsOutput, AFilterWithNoFileNameWhereItsDirectoryCannotBeMade)
{
  writeSegment(_dir / "tape.lrvx", tape(20));
  spit(_dir / "taken", "kept");
  const auto before = listing(_dir);
  std::string error;
  EXPECT_EQ(SegmentOps::filter(_dir / "tape.lrvx", _dir / "taken", keepsAll,
                               WriterConfig{.output_dir = _dir / "taken"}, &error),
            0u);
  EXPECT_THAT(error, HasSubstr("Cannot write output file: " + (_dir / "taken").string()));
  EXPECT_TRUE(untouched(before, _dir));
}

// Files the writer named and closed on its way are recordings of their own.
TEST_F(SegmentOpsOutput, AFilterWithNoFileNameKeepsTheFilesItClosedBeforeAFailure)
{
  const fs::path in = fresh("in");
  ASSERT_NO_FATAL_FAILURE(writeDamaged(in / "tape.lrvx", kDamages[1]));
  const WriterConfig config{.output_dir = _dir / "out", .max_segment_bytes = 100'000};
  std::string error;
  EXPECT_EQ(SegmentOps::filter(in / "tape.lrvx", _dir / "out", keepsAll, config, &error), 0u);
  EXPECT_TRUE(mentions(error, in / "tape.lrvx"));

  const auto names = segmentsIn(_dir / "out");
  EXPECT_GT(names.size(), 1u);
  EXPECT_EQ(listing(_dir / "out").size(), names.size());
  for (const auto& name : names)
  {
    EXPECT_TRUE(contentsOf(_dir / "out" / name).whole) << name;
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, WhatReplacesAPrivateFileIsPrivateWhileItIsWritten)
{
  const Umask usual(022);
  writeSegment(_dir / "tape.lrvx", fullTape());
  ASSERT_EQ(::chmod((_dir / "tape.lrvx").c_str(), 0600), 0);
  std::set<int> seen;
  size_t files = 0;
  const auto look = [&](const ReplayEvent&)
  {
    if (files == 2)
    {
      return true;
    }
    files = 0;
    for (const auto& entry : fs::directory_iterator(_dir))
    {
      ++files;
      seen.insert(permissionBits(entry.path()));
    }
    return true;
  };
  std::string error;
  EXPECT_EQ(SegmentOps::filter(_dir / "tape.lrvx", _dir / "tape.lrvx", look,
                               oneFile(_dir / "tape.lrvx", CompressionType::None), &error),
            static_cast<uint64_t>(kEvents));
  EXPECT_EQ(files, 2u) << "the input and what is being written";
  EXPECT_EQ(seen, std::set<int>{0600});
  EXPECT_EQ(permissionBits(_dir / "tape.lrvx"), 0600);
}
#endif

// ===========================================================================
// extractTimeRange: the part of the file it reads
// ===========================================================================

TEST_F(SegmentOpsOutput, ATimeRangeMindsOnlyTheDamageItReads)
{
  struct Case
  {
    const char* name;
    int from;
    int to;
    bool ok;
  };
  // Damage at event 3000 of an indexed Sorted segment.
  constexpr std::array<Case, 5> cases{{
      {"window before the damage", 1000, 2000, true},
      {"window after the damage", 4000, 5000, true},
      {"window up to the end, after the damage", 4000, kEvents - 1, true},
      {"window over the damage", 2500, 3500, false},
      {"window from the start over the damage", 0, 3500, false},
  }};
  constexpr std::array<std::pair<CompressionType, void (*)(const fs::path&)>, 3> damages{{
      {CompressionType::None, [](const fs::path& p)
       { spoilCrc(p, 3000); }},
      {CompressionType::None, [](const fs::path& p)
       { makeUnknown(p, 3000); }},
      {CompressionType::LZ4, [](const fs::path& p)
       { flipByteInBlock(p, 30); }},
  }};
  for (size_t d = 0; d < damages.size(); ++d)
  {
    for (const auto& c : cases)
    {
      SCOPED_TRACE(std::string(c.name) + ", damage " + std::to_string(d));
      const fs::path dir = fresh("rec");
      writeSegment(dir / "tape.lrvx", fullTape(), damages[d].first);
      damages[d].second(dir / "tape.lrvx");
      ASSERT_FALSE(contentsOf(dir / "tape.lrvx").whole);
      const auto before = listing(dir);

      std::string error;
      const auto count = SegmentOps::extractTimeRange(
          dir / "tape.lrvx", dir / "out.lrvx", kBase + c.from * kStep, kBase + c.to * kStep,
          oneFile(dir / "out.lrvx", CompressionType::None), nullptr, &error);
      if (c.ok)
      {
        const int n = c.to - c.from + 1;
        EXPECT_EQ(error, "");
        EXPECT_EQ(count, static_cast<uint64_t>(n));
        EXPECT_TRUE(onlyChanged(before, dir, {"out.lrvx"}));
        EXPECT_TRUE(
            holds(dir / "out.lrvx", printsOf(tape(n, kBase + c.from * kStep, kStep, c.from))));
      }
      else
      {
        EXPECT_TRUE(mentions(error, dir / "tape.lrvx"));
        EXPECT_EQ(count, 0u);
        EXPECT_TRUE(untouched(before, dir));
      }
    }
  }
}

// ===========================================================================
// merge
// ===========================================================================

// Three recordings whose events alternate in time.
std::vector<Events> threeTapes()
{
  std::vector<Events> out;
  for (int k = 0; k < 3; ++k)
  {
    out.push_back(tape(4000, kBase + k * (kStep / 4), kStep, k * 10'000));
  }
  return out;
}

// Stops a merge that reads more events than its inputs hold.
SegmentOps::ProgressCallback noMoreThan(uint64_t events)
{
  return [events](uint64_t done, uint64_t)
  {
    if (done > events)
    {
      throw std::runtime_error("more events were read than the inputs hold");
    }
  };
}

TEST_F(SegmentOpsOutput, MergeIntoAnyOfItsInputs)
{
  const auto tapes = threeTapes();
  const std::array<std::string, 3> names{"a.lrvx", "b.lrvx", "c.lrvx"};
  for (const bool sorted : {true, false})
  {
    for (const auto from : kCompressions)
    {
      for (const auto to : kCompressions)
      {
        for (size_t target = 0; target < names.size(); ++target)
        {
          SCOPED_TRACE(std::string(sorted ? "sorted" : "unsorted") + ", " + nameOf(from) + " to " +
                       nameOf(to) + ", into input " + std::to_string(target + 1));
          const fs::path dir = fresh("rec");
          std::vector<fs::path> inputs;
          for (size_t k = 0; k < names.size(); ++k)
          {
            writeSegment(dir / names[k], tapes[k], from);
            inputs.push_back(dir / names[k]);
          }
          MergeConfig config{.output_dir = dir,
                             .output_name = "separate.lrvx",
                             .compression = to,
                             .sort_by_timestamp = sorted};
          const auto separate = SegmentOps::merge(inputs, config);
          ASSERT_TRUE(separate.success);
          ASSERT_EQ(separate.events_written, 12'000u);
          const auto before = listing(dir);

          config.output_name = names[target];
          MergeResult got;
          EXPECT_NO_THROW(got = SegmentOps::merge(inputs, config, noMoreThan(12'000)));
          EXPECT_TRUE(got.success) << joined(got.errors);
          EXPECT_TRUE(got.errors.empty());
          EXPECT_EQ(got.segments_merged, 3u);
          EXPECT_EQ(got.events_written, 12'000u);
          EXPECT_EQ(got.bytes_written, separate.bytes_written);
          EXPECT_TRUE(onlyChanged(before, dir, {names[target]}));
          expectSameSegment(dir / "separate.lrvx", dir / names[target]);
        }
      }
    }
  }
}

TEST_F(SegmentOpsOutput, MergeADirectoryIntoOneOfItsSegments)
{
  const auto tapes = threeTapes();
  writeSegment(_dir / "a.lrvx", tapes[0]);
  writeSegment(_dir / "b.lrvx", tapes[1], CompressionType::LZ4);
  const auto before = listing(_dir);

  const auto got =
      SegmentOps::mergeDirectory(_dir, MergeConfig{.output_dir = _dir, .output_name = "b.lrvx"});
  EXPECT_TRUE(got.success) << joined(got.errors);
  EXPECT_EQ(got.segments_merged, 2u);
  EXPECT_EQ(got.events_written, 8000u);
  EXPECT_TRUE(onlyChanged(before, _dir, {"b.lrvx"}));

  Events sorted = tapes[0] + tapes[1];
  std::stable_sort(sorted.begin(), sorted.end(),
                   [](const ReplayEvent& a, const ReplayEvent& b)
                   { return a.timestamp_ns < b.timestamp_ns; });
  EXPECT_TRUE(holds(_dir / "b.lrvx", printsOf(sorted)));
}

TEST_F(SegmentOpsOutput, MergeReportsTheFileItMade)
{
  writeSegment(_dir / "a.lrvx", tape(1000));
  writeSegment(_dir / "b.lrvx", tape(1000, kBase + 1000 * kStep, kStep, 1000));
  const std::vector<fs::path> inputs{_dir / "a.lrvx", _dir / "b.lrvx"};

  for (const bool sorted : {true, false})
  {
    SCOPED_TRACE(sorted ? "sorted" : "unsorted");
    const fs::path out = fresh("out");
    auto got = SegmentOps::merge(inputs, MergeConfig{.output_dir = out,
                                                     .output_name = "all.lrvx",
                                                     .sort_by_timestamp = sorted});
    EXPECT_TRUE(got.success);
    EXPECT_EQ(got.output_path, out / "all.lrvx");
    EXPECT_TRUE(holds(out / "all.lrvx", printsOf(tape(2000))));
    EXPECT_EQ(listing(out).size(), 1u);

    const fs::path unnamed = fresh("unnamed");
    got = SegmentOps::merge(inputs,
                            MergeConfig{.output_dir = unnamed, .sort_by_timestamp = sorted});
    EXPECT_TRUE(got.success);
    EXPECT_EQ(got.output_path.parent_path(), unnamed);
    const std::string name = got.output_path.filename().string();
    EXPECT_NE(name.find("_merged.lrvx"), std::string::npos) << name;
    EXPECT_TRUE(holds(got.output_path, printsOf(tape(2000))));
    EXPECT_EQ(listing(unnamed).size(), 1u);
  }
}

TEST_F(SegmentOpsOutput, AMergeReportsTheSizeOfItsFile)
{
  writeSegment(_dir / "a.lrvx", tape(1050));
  writeSegment(_dir / "b.lrvx", tape(1000, kBase + 2000 * kStep));
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const auto got = SegmentOps::merge({_dir / "a.lrvx", _dir / "b.lrvx"},
                                       MergeConfig{.output_dir = _dir,
                                                   .output_name = "all.lrvx",
                                                   .compression = compression});
    EXPECT_TRUE(got.success);
    EXPECT_EQ(got.bytes_written, fs::file_size(_dir / "all.lrvx"));
  }
}

TEST_F(SegmentOpsOutput, AMergeOfOneInputKeepsItsOrder)
{
  const Events events = tape(100, kBase + kSec) + tape(100, kBase, kStep, 100);
  writeSegment(_dir / "tape.lrvx", events);
  const auto got = SegmentOps::merge(
      {_dir / "tape.lrvx"},
      MergeConfig{.output_dir = _dir, .output_name = "all.lrvx", .sort_by_timestamp = true});
  EXPECT_TRUE(got.success);
  EXPECT_TRUE(holds(_dir / "all.lrvx", printsOf(events)));
}

struct BadInput
{
  std::string name;
  bool opens;
  std::function<void(const fs::path&)> make;
};

std::vector<BadInput> badInputs()
{
  std::vector<BadInput> out{
      {"a missing file", false, [](const fs::path&) {}},
      {"a file that is no segment", false, writeGarbage},
  };
  for (const auto& damage : kDamages)
  {
    out.push_back({damage.name, true, [damage](const fs::path& p)
                   { writeDamaged(p, damage); }});
  }
  return out;
}

TEST_F(SegmentOpsOutput, MergeOfAPartlyReadableSetToAFreePath)
{
  const Events first = tape(1000, kBase - 10'000 * kStep, kStep, 0);
  const Events last = tape(1000, kBase + 10'000 * kStep, kStep, 0);
  for (const auto& bad : badInputs())
  {
    for (const bool sorted : {true, false})
    {
      SCOPED_TRACE(bad.name + (sorted ? ", sorted" : ", unsorted"));
      const fs::path dir = fresh("rec");
      writeSegment(dir / "a.lrvx", first);
      ASSERT_NO_FATAL_FAILURE(bad.make(dir / "bad.lrvx"));
      writeSegment(dir / "c.lrvx", last);
      Prints wanted = printsOf(first);
      const Prints readable = contentsOf(dir / "bad.lrvx").events;
      wanted.insert(wanted.end(), readable.begin(), readable.end());
      const Prints tail = printsOf(last);
      wanted.insert(wanted.end(), tail.begin(), tail.end());
      const auto before = listing(dir);

      const auto got = SegmentOps::merge({dir / "a.lrvx", dir / "bad.lrvx", dir / "c.lrvx"},
                                         MergeConfig{.output_dir = dir,
                                                     .output_name = "all.lrvx",
                                                     .sort_by_timestamp = sorted});
      EXPECT_FALSE(got.success);
      EXPECT_TRUE(mentions(joined(got.errors), dir / "bad.lrvx"));
      EXPECT_FALSE(mentions(joined(got.errors), dir / "a.lrvx"));
      if (!bad.opens)
      {
        EXPECT_THAT(got.errors, Contains("Cannot open: " + (dir / "bad.lrvx").string()));
        EXPECT_EQ(got.segments_merged, 2u);
      }
      EXPECT_EQ(got.events_written, wanted.size());
      EXPECT_GT(got.bytes_written, 0u);
      EXPECT_EQ(got.output_path, dir / "all.lrvx");
      EXPECT_TRUE(onlyChanged(before, dir, {"all.lrvx"}));
      EXPECT_TRUE(holds(dir / "all.lrvx", wanted));
    }
  }
}

TEST_F(SegmentOpsOutput, MergeOfAPartlyReadableSetToATakenPath)
{
  for (const auto& bad : badInputs())
  {
    for (const bool sorted : {true, false})
    {
      // Another file, a good input and the bad one itself.
      for (const char* out : {"taken.lrvx", "a.lrvx", "bad.lrvx"})
      {
        SCOPED_TRACE(bad.name + (sorted ? ", sorted" : ", unsorted") + ", to " + out);
        const fs::path dir = fresh("rec");
        writeSegment(dir / "a.lrvx", tape(1000, kBase - 10'000 * kStep));
        ASSERT_NO_FATAL_FAILURE(bad.make(dir / "bad.lrvx"));
        writeSegment(dir / "c.lrvx", tape(1000, kBase + 10'000 * kStep));
        writeSegment(dir / "taken.lrvx", tape(300));
        if (!fs::exists(dir / out))
        {
          continue;
        }
        const auto before = listing(dir);

        MergeResult got;
        EXPECT_NO_THROW(got = SegmentOps::merge(
                            {dir / "a.lrvx", dir / "bad.lrvx", dir / "c.lrvx"},
                            MergeConfig{.output_dir = dir,
                                        .output_name = out,
                                        .sort_by_timestamp = sorted},
                            noMoreThan(2000 + kEvents)));
        EXPECT_FALSE(got.success);
        EXPECT_TRUE(mentions(joined(got.errors), dir / "bad.lrvx"));
        EXPECT_TRUE(mentions(joined(got.errors), dir / out));
        EXPECT_EQ(got.events_written, 0u);
        EXPECT_EQ(got.bytes_written, 0u);
        EXPECT_TRUE(untouched(before, dir));
      }
    }
  }
}

TEST_F(SegmentOpsOutput, MergeADirectoryWithBadSegments)
{
  const fs::path in = fresh("in");
  const Events good = tape(1000, kBase - 10'000 * kStep);
  writeSegment(in / "a.lrvx", good);
  ASSERT_NO_FATAL_FAILURE(writeDamaged(in / "b.lrvx", kDamages[0]));
  writeGarbage(in / "c.lrvx");
  Prints wanted = printsOf(good);
  const Prints readable = contentsOf(in / "b.lrvx").events;
  wanted.insert(wanted.end(), readable.begin(), readable.end());

  const fs::path out = fresh("out");
  const MergeConfig config{.output_dir = out, .output_name = "all.lrvx"};
  auto got = SegmentOps::mergeDirectory(in, config);
  EXPECT_FALSE(got.success);
  EXPECT_TRUE(mentions(joined(got.errors), in / "b.lrvx"));
  EXPECT_TRUE(mentions(joined(got.errors), in / "c.lrvx"));
  EXPECT_EQ(got.events_written, wanted.size());
  EXPECT_TRUE(holds(out / "all.lrvx", wanted));
  EXPECT_EQ(listing(out).size(), 1u);

  // The partial result is a file like any other to the next call.
  const auto before = listing(out);
  got = SegmentOps::mergeDirectory(in, config);
  EXPECT_FALSE(got.success);
  EXPECT_TRUE(mentions(joined(got.errors), out / "all.lrvx"));
  EXPECT_EQ(got.events_written, 0u);
  EXPECT_EQ(got.bytes_written, 0u);
  EXPECT_TRUE(untouched(before, out));
}

TEST_F(SegmentOpsOutput, AnExceptionFromTheMergeProgressChangesNothing)
{
  for (const bool sorted : {true, false})
  {
    for (const char* out : {"free.lrvx", "taken.lrvx", "a.lrvx"})
    {
      SCOPED_TRACE(std::string(sorted ? "sorted" : "unsorted") + ", to " + out);
      const fs::path dir = fresh("rec");
      writeSegment(dir / "a.lrvx", tape(6000));
      writeSegment(dir / "b.lrvx", tape(6000, kBase + 6000 * kStep));
      writeSegment(dir / "taken.lrvx", tape(300));
      const auto before = listing(dir);

      const auto progress = [](uint64_t, uint64_t)
      { throw std::runtime_error("the caller's own"); };
      EXPECT_THROW(SegmentOps::merge({dir / "a.lrvx", dir / "b.lrvx"},
                                     MergeConfig{.output_dir = dir,
                                                 .output_name = out,
                                                 .sort_by_timestamp = sorted},
                                     progress),
                   std::runtime_error);
      EXPECT_TRUE(untouched(before, dir));
    }
  }
}

// The result is written whole, and then something else is at the output path.
TEST_F(SegmentOpsOutput, ADirectoryAppearsAtTheOutputPathOfAMerge)
{
  writeSegment(_dir / "a.lrvx", tape(6000));
  writeSegment(_dir / "b.lrvx", tape(6000, kBase + 6000 * kStep));
  const auto before = listing(_dir);
  for (const bool sorted : {true, false})
  {
    SCOPED_TRACE(sorted ? "sorted" : "unsorted");
    const auto got = SegmentOps::merge(
        {_dir / "a.lrvx", _dir / "b.lrvx"},
        MergeConfig{.output_dir = _dir, .output_name = "all.lrvx", .sort_by_timestamp = sorted},
        [&](uint64_t, uint64_t)
        { fs::create_directory(_dir / "all.lrvx"); });
    EXPECT_FALSE(got.success);
    EXPECT_THAT(got.errors,
                ElementsAre("Cannot write output file: " + (_dir / "all.lrvx").string()));
    EXPECT_EQ(got.segments_merged, 0u);
    EXPECT_EQ(got.events_written, 0u);
    EXPECT_EQ(got.bytes_written, 0u);
    EXPECT_EQ(got.output_path, fs::path());
    EXPECT_TRUE(fs::remove(_dir / "all.lrvx"));
    EXPECT_TRUE(untouched(before, _dir));
  }
}

TEST_F(SegmentOpsOutput, AnUnfinishedMergeShowsNoSegment)
{
  for (const bool sorted : {true, false})
  {
    SCOPED_TRACE(sorted ? "sorted" : "unsorted");
    const fs::path dir = fresh("rec");
    writeSegment(dir / "a.lrvx", tape(6000));
    writeSegment(dir / "b.lrvx", tape(6000, kBase + 6000 * kStep));

    std::vector<std::set<std::string>> visible;
    const auto got = SegmentOps::merge(
        {dir / "a.lrvx", dir / "b.lrvx"},
        MergeConfig{.output_dir = dir, .output_name = "all.lrvx", .sort_by_timestamp = sorted},
        [&](uint64_t, uint64_t)
        { visible.push_back(segmentsIn(dir)); });
    EXPECT_TRUE(got.success);
    ASSERT_EQ(visible.size(), 1u);
    EXPECT_EQ(visible[0], (std::set<std::string>{"a.lrvx", "b.lrvx"}));
    EXPECT_EQ(segmentsIn(dir), (std::set<std::string>{"a.lrvx", "all.lrvx", "b.lrvx"}));
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, AMergeOfSeveralThatCannotBeWritten)
{
  for (const int n : {20, 3000})
  {
    for (const bool sorted : {true, false})
    {
      for (const char* out : {"free.lrvx", "taken.lrvx", "b.lrvx"})
      {
        SCOPED_TRACE(std::to_string(n) + " events, " + (sorted ? "sorted" : "unsorted") + ", to " +
                     out);
        const fs::path dir = fresh("rec");
        writeSegment(dir / "a.lrvx", tape(n));
        writeSegment(dir / "b.lrvx", tape(n, kBase + n * kStep));
        writeSegment(dir / "taken.lrvx", tape(10));
        const auto before = listing(dir);
        const uint64_t cap = fs::file_size(dir / "a.lrvx");

        MergeResult got;
        bool capped = false;
        {
          FileSizeCap limit(cap);
          capped = limit.set();
          got = SegmentOps::merge({dir / "a.lrvx", dir / "b.lrvx"},
                                  MergeConfig{.output_dir = dir,
                                              .output_name = out,
                                              .sort_by_timestamp = sorted});
        }
        ASSERT_TRUE(capped);
        EXPECT_FALSE(got.success);
        EXPECT_TRUE(mentions(joined(got.errors), dir / out));
        EXPECT_EQ(got.segments_merged, 0u);
        EXPECT_EQ(got.events_written, 0u);
        EXPECT_EQ(got.bytes_written, 0u);
        EXPECT_EQ(got.output_path, fs::path());
        EXPECT_TRUE(untouched(before, dir));
      }
    }
  }
}
#endif

#ifndef _WIN32
// Both an input and the disk are at fault, and the disk decides the counts.
TEST_F(SegmentOpsOutput, AMergeOfAPartlyReadableSetThatCannotBeWritten)
{
  writeSegment(_dir / "a.lrvx", tape(20));
  writeGarbage(_dir / "bad.lrvx");
  writeSegment(_dir / "taken.lrvx", tape(10));
  const auto before = listing(_dir);
  MergeResult got;
  bool capped = false;
  {
    FileSizeCap limit(100);
    capped = limit.set();
    got = SegmentOps::merge({_dir / "a.lrvx", _dir / "bad.lrvx"},
                            MergeConfig{.output_dir = _dir, .output_name = "taken.lrvx"});
  }
  ASSERT_TRUE(capped);
  EXPECT_FALSE(got.success);
  EXPECT_THAT(got.errors,
              ElementsAre("Cannot open: " + (_dir / "bad.lrvx").string(),
                          "Cannot write output file: " + (_dir / "taken.lrvx").string()));
  EXPECT_EQ(got.segments_merged, 0u);
  EXPECT_EQ(got.events_written, 0u);
  EXPECT_TRUE(untouched(before, _dir));
}
#endif

TEST_F(SegmentOpsOutput, AMergeCountsTheInputsItReadWhole)
{
  for (const auto& damage : kDamages)
  {
    for (const bool sorted : {true, false})
    {
      SCOPED_TRACE(std::string(damage.name) + (sorted ? ", sorted" : ", unsorted"));
      const fs::path dir = fresh("rec");
      writeSegment(dir / "a.lrvx", tape(1000, kBase - 10'000 * kStep));
      ASSERT_NO_FATAL_FAILURE(writeDamaged(dir / "bad.lrvx", damage));
      writeSegment(dir / "c.lrvx", tape(1000, kBase + 10'000 * kStep));
      const std::vector<fs::path> inputs{dir / "a.lrvx", dir / "bad.lrvx", dir / "c.lrvx"};
      const MergeConfig config{
          .output_dir = dir, .output_name = "all.lrvx", .sort_by_timestamp = sorted};

      const auto partial = SegmentOps::merge(inputs, config);
      EXPECT_EQ(partial.segments_merged, 2u);
      EXPECT_EQ(partial.output_path, dir / "all.lrvx");

      // Now a file is there, and the result is not put in its place.
      const auto withheld = SegmentOps::merge(inputs, config);
      EXPECT_FALSE(withheld.success);
      EXPECT_EQ(withheld.segments_merged, 2u);
      EXPECT_EQ(withheld.events_written, 0u);
      EXPECT_EQ(withheld.output_path, fs::path());
    }
  }
}

std::string leftAsItWas(const fs::path& out)
{
  return "Output file left as it was, the inputs were not all read: " + out.string();
}

// Two segments, a.lrvx and b.lrvx, that give no event, and not because there
// is none.
struct NothingToRead
{
  const char* name;
  void (*make)(const fs::path& dir);
  // How the errors about them start, in their order.
  std::vector<std::pair<std::string, std::string>> errors;
  bool one_opens;
  uint32_t read_whole;

  std::vector<::testing::Matcher<std::string>> errorsIn(const fs::path& dir) const
  {
    std::vector<::testing::Matcher<std::string>> out;
    for (const auto& [text, segment] : errors)
    {
      out.push_back(StartsWith(text + (dir / segment).string()));
    }
    return out;
  }
};

const std::vector<NothingToRead>& nothingToRead()
{
  static const std::vector<NothingToRead> sets{
      {"two files that are no segments",
       [](const fs::path& dir)
       {
         writeGarbage(dir / "a.lrvx");
         writeGarbage(dir / "b.lrvx");
       },
       {{"Cannot open: ", "a.lrvx"}, {"Cannot open: ", "b.lrvx"}},
       false,
       0},
      {"a segment with no events after a file that is none",
       [](const fs::path& dir)
       {
         writeGarbage(dir / "a.lrvx");
         writeEventlessSegment(dir / "b.lrvx");
       },
       {{"Cannot open: ", "a.lrvx"}},
       true,
       1},
      {"a segment whose only event is damaged, and a file that is none",
       [](const fs::path& dir)
       {
         writeSegment(dir / "a.lrvx", tape(1));
         spoilCrc(dir / "a.lrvx", 0);
         writeGarbage(dir / "b.lrvx");
       },
       {{"Input file not read whole: ", "a.lrvx"}, {"Cannot open: ", "b.lrvx"}},
       true,
       0},
  };
  return sets;
}

TEST_F(SegmentOpsOutput, AMergeWithNothingToRead)
{
  for (const auto& set : nothingToRead())
  {
    const fs::path in = fresh("in");
    ASSERT_NO_FATAL_FAILURE(set.make(in));
    const fs::path dir = fresh("out");
    writeSegment(dir / "taken.lrvx", tape(300));
    // Whether a file is at the output path.
    std::vector<std::pair<fs::path, bool>> outputs{
        {dir / "free.lrvx", false}, {dir / "taken.lrvx", true}, {in / "a.lrvx", true}};
#ifndef _WIN32
    fs::create_symlink("taken.lrvx", dir / "link.lrvx");
    fs::create_symlink("nowhere.lrvx", dir / "broken.lrvx");
    outputs.push_back({dir / "link.lrvx", true});
    outputs.push_back({dir / "broken.lrvx", false});
#endif
    const auto before = listing(_dir);

    for (const auto& [out, taken] : outputs)
    {
      auto errors = set.errorsIn(in);
      if (taken)
      {
        errors.push_back(leftAsItWas(out));
      }
      for (const bool sorted : {true, false})
      {
        const MergeConfig config{.output_dir = out.parent_path(),
                                 .output_name = out.filename().string(),
                                 .sort_by_timestamp = sorted};
        for (const bool directory : {false, true})
        {
          SCOPED_TRACE(std::string(set.name) + (sorted ? ", sorted" : ", unsorted") +
                       (directory ? ", a directory" : "") + ", to " + out.string());
          const auto got = directory ? SegmentOps::mergeDirectory(in, config)
                                     : SegmentOps::merge({in / "a.lrvx", in / "b.lrvx"}, config);
          EXPECT_FALSE(got.success);
          EXPECT_THAT(got.errors, ElementsAreArray(errors));
          EXPECT_EQ(got.segments_merged, set.read_whole);
          EXPECT_EQ(got.events_written, 0u);
          EXPECT_EQ(got.bytes_written, 0u);
          EXPECT_EQ(got.output_path, fs::path());
          EXPECT_TRUE(untouched(before, _dir));
        }
      }
    }
  }
}

TEST_F(SegmentOpsOutput, AMergeOfOneMissingInput)
{
  writeSegment(_dir / "taken.lrvx", tape(300));
  const auto before = listing(_dir);
  const std::string missing = "Cannot open: " + (_dir / "missing.lrvx").string();

  auto got = SegmentOps::merge({_dir / "missing.lrvx"},
                               MergeConfig{.output_dir = _dir, .output_name = "taken.lrvx"});
  EXPECT_FALSE(got.success);
  EXPECT_THAT(got.errors, ElementsAre(missing, leftAsItWas(_dir / "taken.lrvx")));
  EXPECT_TRUE(untouched(before, _dir));

  got = SegmentOps::merge({_dir / "missing.lrvx"},
                          MergeConfig{.output_dir = _dir, .output_name = "free.lrvx"});
  EXPECT_FALSE(got.success);
  EXPECT_THAT(got.errors, ElementsAre(missing));
  EXPECT_TRUE(untouched(before, _dir));
}

// ===========================================================================
// split
// ===========================================================================

using Parts = std::vector<std::pair<std::string, Events>>;

// The result, the names it gives, and the files on disk tell the same story.
void expectParts(const SplitResult& got, const fs::path& dir, const Parts& wanted)
{
  EXPECT_TRUE(got.success) << joined(got.errors);
  EXPECT_TRUE(got.errors.empty());
  EXPECT_EQ(got.segments_created, wanted.size());

  std::vector<fs::path> paths;
  std::set<std::string> names;
  uint64_t events = 0;
  for (const auto& [name, part] : wanted)
  {
    paths.push_back(dir / name);
    names.insert(name);
    events += part.size();
    EXPECT_TRUE(holds(dir / name, printsOf(part)));
  }
  EXPECT_EQ(got.output_paths, paths);
  EXPECT_EQ(got.events_written, events);
  EXPECT_EQ(segmentsIn(dir), names);
}

void expectNoParts(const SplitResult& got)
{
  EXPECT_FALSE(got.success);
  EXPECT_FALSE(got.errors.empty());
  EXPECT_EQ(got.segments_created, 0u);
  EXPECT_TRUE(got.output_paths.empty());
}

constexpr int64_t kHour22 = kBase - 800 * kSec;  // 2023-11-14 22:00:00 UTC

struct Mode
{
  const char* name;
  SplitMode mode;
  const char* first_part;
};

constexpr std::array<Mode, 4> kModes{{
    {"by time", SplitMode::ByTime, "20231114_220000.lrvx"},
    {"by event count", SplitMode::ByEventCount, "segment_000000.lrvx"},
    {"by size", SplitMode::BySize, "segment_000000.lrvx"},
    {"by symbol", SplitMode::BySymbol, "symbol_1.lrvx"},
}};

// 100 trades a part where the mode counts events or bytes.
SplitConfig splitTo(const fs::path& dir, SplitMode mode,
                    CompressionType compression = CompressionType::None)
{
  return SplitConfig{.output_dir = dir,
                     .mode = mode,
                     .events_per_file = 100,
                     .bytes_per_file = 100 * (sizeof(FrameHeader) + sizeof(TradeRecord)),
                     .index_interval = kInterval,
                     .compression = compression};
}

SplitResult splitAny(const fs::path& in, const SplitConfig& config)
{
  return fs::is_directory(in) ? SegmentOps::splitDirectory(in, config)
                              : SegmentOps::split(in, config);
}

// The files an earlier call has left, by name: the same parts, created at
// another time.
Listing earlierParts(const fs::path& in, SplitConfig config, const fs::path& scratch)
{
  config.output_dir = scratch;
  const auto got = splitAny(in, config);
  EXPECT_TRUE(got.success) << joined(got.errors);
  for (const auto& path : got.output_paths)
  {
    backdate(path);
  }
  return listing(scratch);
}

std::string notWritten(const fs::path& part)
{
  return "Cannot write output file: " + part.string();
}

std::string anotherFile(const fs::path& part)
{
  return notWritten(part) + ": there is another file of this name";
}

TEST_F(SegmentOpsOutput, SplitByTimeKeepsEventsThatGoBackToAnEarlierInterval)
{
  // One event late, a run back to the first hour, and another one.
  const Events h22 = tape(400, kHour22);
  const Events h23 = tape(300, kHour22 + kHour, kStep, 1000);
  const Events late = tape(1, kHour22 + 900 * kStep, kStep, 2000);
  const Events h23_again = tape(200, kHour22 + kHour + 900 * kStep, kStep, 3000);
  const Events h22_again = tape(250, kHour22 + 2000 * kStep, kStep, 4000);
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path out = fresh("out");
    writeSegment(_dir / "tape.lrvx", h22 + h23 + late + h23_again + h22_again);

    const auto got =
        SegmentOps::split(_dir / "tape.lrvx", splitTo(out, SplitMode::ByTime, compression));
    expectParts(got, out,
                {{"20231114_220000.lrvx", h22},
                 {"20231114_230000.lrvx", h23},
                 {"20231114_220000_2.lrvx", late},
                 {"20231114_230000_2.lrvx", h23_again},
                 {"20231114_220000_3.lrvx", h22_again}});
  }
}

TEST_F(SegmentOpsOutput, SplitByAnIntervalShorterThanASecond)
{
  // 120 events 10 ms apart: twelve parts of 100 ms, ten of them in the first
  // second.
  constexpr int64_t kMs = 1'000'000;
  writeSegment(_dir / "tape.lrvx", tape(120, kBase, 10 * kMs));
  Parts wanted;
  for (int part = 0; part < 12; ++part)
  {
    std::string name = part < 10 ? "20231114_221320" : "20231114_221321";
    const int nth = part % 10 + 1;
    name += (nth == 1 ? "" : "_" + std::to_string(nth)) + ".lrvx";
    wanted.emplace_back(name, tape(10, kBase + part * 100 * kMs, 10 * kMs, part * 10));
  }
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path out = fresh("out");
    auto config = splitTo(out, SplitMode::ByTime, compression);
    config.time_interval_ns = 100 * kMs;
    expectParts(SegmentOps::split(_dir / "tape.lrvx", config), out, wanted);
  }
}

// Names that do not repeat are the plain ones, in every mode.
TEST_F(SegmentOpsOutput, SplitNamesItsPartsPlainlyWhenTheyDoNotRepeat)
{
  const Events h22 = trades(100, kHour22, 0);
  const Events h23 = trades(100, kHour22 + kHour, 100);
  const Events h00 = trades(50, kHour22 + 2 * kHour, 200);
  const Events all = h22 + h23 + h00;
  writeSegment(_dir / "tape.lrvx", all);
  Events symbols[2];
  for (const auto& ev : all)
  {
    symbols[ev.symbolId() - 1].push_back(ev);
  }
  const Parts counted{
      {"segment_000000.lrvx", h22}, {"segment_000001.lrvx", h23}, {"segment_000002.lrvx", h00}};
  const std::map<SplitMode, Parts> wanted{
      {SplitMode::ByTime,
       {{"20231114_220000.lrvx", h22},
        {"20231114_230000.lrvx", h23},
        {"20231115_000000.lrvx", h00}}},
      {SplitMode::ByEventCount, counted},
      {SplitMode::BySize, counted},
      {SplitMode::BySymbol, {{"symbol_1.lrvx", symbols[0]}, {"symbol_2.lrvx", symbols[1]}}}};

  for (const auto& mode : kModes)
  {
    for (const auto compression : kCompressions)
    {
      SCOPED_TRACE(std::string(mode.name) + ", " + nameOf(compression));
      const fs::path out = fresh("out");
      const auto config = splitTo(out / "new" / "parts", mode.mode, compression);
      // The second call meets the files of the first and replaces them.
      for (int call = 0; call < 2; ++call)
      {
        SCOPED_TRACE("call " + std::to_string(call + 1));
        expectParts(SegmentOps::split(_dir / "tape.lrvx", config), out / "new" / "parts",
                    wanted.at(mode.mode));
        EXPECT_EQ(listing(out).size(), 2 + wanted.at(mode.mode).size());
      }
    }
  }
}

TEST_F(SegmentOpsOutput, SplitASecondTimeReplacesTheNumberedPartsToo)
{
  const Events h22 = tape(400, kHour22);
  const Events h23 = tape(300, kHour22 + kHour, kStep, 1000);
  const Events late = tape(5, kHour22 + 900 * kStep, kStep, 2000);
  writeSegment(_dir / "tape.lrvx", h22 + h23 + late);
  const Parts wanted{{"20231114_220000.lrvx", h22},
                     {"20231114_230000.lrvx", h23},
                     {"20231114_220000_2.lrvx", late}};
  const fs::path out = fresh("out");
  spit(out / "notes.txt", "kept");
  for (int call = 0; call < 3; ++call)
  {
    SCOPED_TRACE("call " + std::to_string(call + 1));
    expectParts(SegmentOps::split(_dir / "tape.lrvx", splitTo(out, SplitMode::ByTime)), out,
                wanted);
    EXPECT_EQ(slurp(out / "notes.txt"), "kept");
    EXPECT_EQ(listing(out).size(), 4u);
    for (const auto& [name, events] : wanted)
    {
      EXPECT_NE(createdAt(out / name), kEarlier) << name << " is the one of the call before";
      backdate(out / name);
    }
  }

  // Under the name of the numbered part there is one of another recording.
  writeSegment(out / "20231114_220000_2.lrvx", tape(5, kHour22 + 900 * kStep, kStep, 2001));
  const auto before = listing(out);
  const auto got = SegmentOps::split(_dir / "tape.lrvx", splitTo(out, SplitMode::ByTime));
  expectNoParts(got);
  EXPECT_EQ(got.events_written, 0u);
  EXPECT_THAT(got.errors, ElementsAre(anotherFile(out / "20231114_220000_2.lrvx")));
  EXPECT_TRUE(untouched(before, out));
}

TEST_F(SegmentOpsOutput, SplitOfAMissingInput)
{
  const fs::path out = fresh("out");
  for (const auto& mode : kModes)
  {
    SCOPED_TRACE(mode.name);
    const auto got = SegmentOps::split(_dir / "missing.lrvx", splitTo(out, mode.mode));
    expectNoParts(got);
    EXPECT_THAT(got.errors, ElementsAre("Cannot open input file: " + (_dir / "missing.lrvx").string()));
    EXPECT_TRUE(listing(out).empty());
  }
}

TEST_F(SegmentOpsOutput, SplitAFileNamedLikeOneOfItsParts)
{
  const Events h22 = trades(100, kHour22, 0);
  const Events h23 = trades(100, kHour22 + kHour, 100);
  const Events h22_again = trades(50, kHour22 + 500 * kStep, 200);
  const Events all = h22 + h23 + h22_again;
  Events symbols[2];
  for (const auto& ev : all)
  {
    symbols[ev.symbolId() - 1].push_back(ev);
  }
  const Parts counted{{"segment_000000.lrvx", h22},
                      {"segment_000001.lrvx", h23},
                      {"segment_000002.lrvx", h22_again}};
  const std::map<SplitMode, Parts> wanted{
      {SplitMode::ByTime,
       {{"20231114_220000.lrvx", h22},
        {"20231114_230000.lrvx", h23},
        {"20231114_220000_2.lrvx", h22_again}}},
      {SplitMode::ByEventCount, counted},
      {SplitMode::BySize, counted},
      {SplitMode::BySymbol, {{"symbol_1.lrvx", symbols[0]}, {"symbol_2.lrvx", symbols[1]}}}};

  for (const auto& mode : kModes)
  {
    for (const auto compression : kCompressions)
    {
      SCOPED_TRACE(std::string(mode.name) + ", " + nameOf(compression));
      const fs::path dir = fresh("rec");
      writeSegment(dir / mode.first_part, all, compression);
      expectParts(
          SegmentOps::split(dir / mode.first_part, splitTo(dir, mode.mode, compression)), dir,
          wanted.at(mode.mode));
      EXPECT_EQ(listing(dir).size(), wanted.at(mode.mode).size());
    }
  }
}

TEST_F(SegmentOpsOutput, SplitADirectoryNumbersNamesAcrossItsSegments)
{
  // 100, 300 and 200 trades; the hours of neighbouring segments overlap.
  const fs::path in = fresh("in");
  const Events a = trades(100, kHour22, 0);
  const Events b1 = trades(100, kHour22 + 200 * kStep, 1000);
  const Events b2 = trades(100, kHour22 + kHour, 1100);
  const Events b3 = trades(100, kHour22 + kHour + 100 * kStep, 1200);
  const Events c1 = trades(100, kHour22 + kHour + 500 * kStep, 2000);
  const Events c2 = trades(100, kHour22 + 2 * kHour, 2100);
  writeSegment(in / "a.lrvx", a);
  writeSegment(in / "b.lrvx", b1 + b2 + b3, CompressionType::LZ4);
  writeSegment(in / "c.lrvx", c1 + c2);

  const auto symbol = [](const Events& from, uint32_t id)
  {
    Events out;
    std::copy_if(from.begin(), from.end(), std::back_inserter(out),
                 [id](const ReplayEvent& ev)
                 { return ev.symbolId() == id; });
    return out;
  };
  const Parts counted{{"segment_000000.lrvx", a}, {"segment_000000_2.lrvx", b1}, {"segment_000001.lrvx", b2}, {"segment_000002.lrvx", b3}, {"segment_000000_3.lrvx", c1}, {"segment_000001_2.lrvx", c2}};
  const std::map<SplitMode, Parts> wanted{
      {SplitMode::ByTime,
       {{"20231114_220000.lrvx", a},
        {"20231114_220000_2.lrvx", b1},
        {"20231114_230000.lrvx", b2 + b3},
        {"20231114_230000_2.lrvx", c1},
        {"20231115_000000.lrvx", c2}}},
      {SplitMode::ByEventCount, counted},
      {SplitMode::BySize, counted},
      {SplitMode::BySymbol,
       {{"symbol_1.lrvx", symbol(a, 1)},
        {"symbol_2.lrvx", symbol(a, 2)},
        {"symbol_1_2.lrvx", symbol(b1 + b2 + b3, 1)},
        {"symbol_2_2.lrvx", symbol(b1 + b2 + b3, 2)},
        {"symbol_1_3.lrvx", symbol(c1 + c2, 1)},
        {"symbol_2_3.lrvx", symbol(c1 + c2, 2)}}}};

  const auto inputs = listing(in);
  for (const auto& mode : kModes)
  {
    for (const auto compression : kCompressions)
    {
      SCOPED_TRACE(std::string(mode.name) + ", " + nameOf(compression));
      const fs::path out = fresh("out");
      for (int call = 0; call < 2; ++call)
      {
        SCOPED_TRACE("call " + std::to_string(call + 1));
        expectParts(SegmentOps::splitDirectory(in, splitTo(out, mode.mode, compression)), out,
                    wanted.at(mode.mode));
        EXPECT_EQ(listing(out).size(), wanted.at(mode.mode).size());
      }
      EXPECT_TRUE(untouched(inputs, in));
    }
  }
}

TEST_F(SegmentOpsOutput, SplitADirectoryWhoseFirstSegmentRepeatsAName)
{
  const fs::path in = fresh("in");
  const Events early = trades(100, kHour22, 0);
  const Events late = trades(100, kHour22 + kHour, 100);
  const Events back = trades(100, kHour22 + 200 * kStep, 200);
  const Events next = trades(100, kHour22 + 400 * kStep, 1000);
  writeSegment(in / "a.lrvx", early + late + back);
  writeSegment(in / "b.lrvx", next);
  const fs::path out = fresh("out");
  expectParts(SegmentOps::splitDirectory(in, splitTo(out, SplitMode::ByTime)), out,
              {{"20231114_220000.lrvx", early},
               {"20231114_230000.lrvx", late},
               {"20231114_220000_2.lrvx", back},
               {"20231114_220000_3.lrvx", next}});
}

// The parts of the first segment carry the name of the second one, which has
// not been read yet.
TEST_F(SegmentOpsOutput, SplitADirectoryIntoItselfLosesNoEvent)
{
  const Events a = trades(200, kHour22, 0);
  const Events b = trades(200, kHour22 + 300 * kStep, 1000);
  writeSegment(_dir / "segment_000000.lrvx", a);
  writeSegment(_dir / "segment_000001.lrvx", b);

  const auto got = SegmentOps::splitDirectory(_dir, splitTo(_dir, SplitMode::ByEventCount));
  expectParts(got, _dir,
              {{"segment_000000.lrvx", trades(100, kHour22, 0)},
               {"segment_000001.lrvx", trades(100, kHour22 + 100 * kStep, 100)},
               {"segment_000000_2.lrvx", trades(100, kHour22 + 300 * kStep, 1000)},
               {"segment_000001_2.lrvx", trades(100, kHour22 + 400 * kStep, 1100)}});
  EXPECT_EQ(listing(_dir).size(), 4u);
}

TEST_F(SegmentOpsOutput, SplitOfADamagedInputPlacesNoPart)
{
  for (const auto& damage : kDamages)
  {
    const fs::path in = fresh("in");
    ASSERT_NO_FATAL_FAILURE(writeDamaged(in / "tape.lrvx", damage));
    for (const auto& mode : kModes)
    {
      for (const bool taken : {false, true})
      {
        SCOPED_TRACE(std::string(damage.name) + ", " + mode.name +
                     (taken ? ", over an older part" : ""));
        const fs::path out = fresh("out");
        if (taken)
        {
          writeSegment(out / mode.first_part, tape(300));
        }
        const auto before = listing(out);
        const auto got = SegmentOps::split(in / "tape.lrvx", splitTo(out, mode.mode));
        expectNoParts(got);
        EXPECT_EQ(got.events_written, 0u);
        EXPECT_TRUE(mentions(joined(got.errors), in / "tape.lrvx"));
        EXPECT_TRUE(untouched(before, out));
      }
    }
  }
}

// In every mode the parts of the readable segment are placed, and nothing of
// the damaged one.
TEST_F(SegmentOpsOutput, SplitADirectoryWithADamagedSegment)
{
  const fs::path in = fresh("in");
  const Events readable = tape(400, kHour22);
  writeSegment(in / "a.lrvx", readable);
  Prints expected = printsOf(readable);
  std::sort(expected.begin(), expected.end());
  ASSERT_NO_FATAL_FAILURE(writeDamaged(in / "b.lrvx", kDamages[1]));
  const auto inputs = listing(in);
  for (const auto& mode : kModes)
  {
    SCOPED_TRACE(mode.name);
    const fs::path out = fresh("out");
    const auto got = SegmentOps::splitDirectory(in, splitTo(out, mode.mode));
    EXPECT_FALSE(got.success);
    EXPECT_TRUE(mentions(joined(got.errors), in / "b.lrvx"));

    EXPECT_EQ(got.segments_created, got.output_paths.size());
    std::set<std::string> names;
    Prints placed;
    for (const auto& path : got.output_paths)
    {
      names.insert(path.filename().string());
      const Contents part = contentsOf(path);
      EXPECT_TRUE(part.whole) << path;
      placed.insert(placed.end(), part.events.begin(), part.events.end());
    }
    EXPECT_EQ(names.size(), got.output_paths.size());
    EXPECT_EQ(segmentsIn(out), names);
    EXPECT_EQ(listing(out).size(), names.size());
    EXPECT_EQ(got.events_written, expected.size());
    std::sort(placed.begin(), placed.end());
    EXPECT_TRUE(sameEvents(expected, placed));
    EXPECT_TRUE(untouched(inputs, in));
  }
}

TEST_F(SegmentOpsOutput, SplitADirectoryPlacesThePartsOfItsReadableSegments)
{
  const fs::path in = fresh("in");
  const Events a = trades(200, kHour22, 0);
  const Events d = trades(100, kHour22 + 300 * kStep, 1000);
  writeSegment(in / "a.lrvx", a);
  ASSERT_NO_FATAL_FAILURE(writeDamaged(in / "b.lrvx", kDamages[1]));
  writeGarbage(in / "c.lrvx");
  writeSegment(in / "d.lrvx", d);
  const fs::path out = fresh("out");

  const auto got = SegmentOps::splitDirectory(in, splitTo(out, SplitMode::ByEventCount));
  EXPECT_FALSE(got.success);
  EXPECT_EQ(got.errors.size(), 2u);
  EXPECT_TRUE(mentions(joined(got.errors), in / "b.lrvx"));
  EXPECT_TRUE(mentions(joined(got.errors), in / "c.lrvx"));
  EXPECT_EQ(got.segments_created, 3u);
  EXPECT_EQ(got.events_written, 300u);
  // The names the damaged segment would have taken go to the next one.
  const std::vector<fs::path> paths{out / "segment_000000.lrvx", out / "segment_000001.lrvx",
                                    out / "segment_000000_2.lrvx"};
  EXPECT_EQ(got.output_paths, paths);
  EXPECT_EQ(listing(out).size(), 3u);
  EXPECT_TRUE(holds(paths[0], printsOf(trades(100, kHour22, 0))));
  EXPECT_TRUE(holds(paths[1], printsOf(trades(100, kHour22 + 100 * kStep, 100))));
  EXPECT_TRUE(holds(paths[2], printsOf(d)));
}

// segment_000001.lrvx is both the second part of the good segment and the
// damaged one, whose readable events have no other copy.
TEST_F(SegmentOpsOutput, SplitADirectoryIntoItselfKeepsASegmentItCouldNotSplit)
{
  writeSegment(_dir / "segment_000000.lrvx", trades(200, kHour22, 0));
  ASSERT_NO_FATAL_FAILURE(writeDamaged(_dir / "segment_000001.lrvx", kDamages[1]));
  const auto before = listing(_dir);

  for (const fs::path& out : {_dir, _dir / ".." / _dir.filename()})
  {
    SCOPED_TRACE(out);
    const auto got = SegmentOps::splitDirectory(_dir, splitTo(out, SplitMode::ByEventCount));
    expectNoParts(got);
    EXPECT_EQ(got.events_written, 0u);
    EXPECT_TRUE(mentions(joined(got.errors), _dir / "segment_000001.lrvx"));
    EXPECT_TRUE(untouched(before, _dir));
  }
}

TEST_F(SegmentOpsOutput, ASplitThatCannotPlaceOnePartPlacesNone)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(12'000));
  for (const auto& [taken, parts] : {std::pair{false, 120}, {true, 120}, {false, 3}, {true, 3}})
  {
    SCOPED_TRACE(std::to_string(parts) + (taken ? " parts over older ones" : " parts"));
    const fs::path out = fresh("out");
    auto config = splitTo(out, SplitMode::ByEventCount);
    config.events_per_file = 12'000 / parts;
    if (taken)
    {
      const auto earlier = earlierParts(in / "tape.lrvx", config, fresh("earlier"));
      for (const int i : {0, 1, parts - 1})
      {
        const std::string number = std::to_string(i);
        const std::string name = "segment_" + std::string(6 - number.size(), '0') + number + ".lrvx";
        spit(out / name, earlier.at(name));
      }
    }
    const auto before = listing(out);

    // Something else removes one of the files the split has finished so far. Not
    // the last one: it is still open, and Windows does not remove an open file.
    std::string removed;
    const auto progress = [&](uint64_t, uint64_t)
    {
      std::vector<std::string> added;
      for (const auto& [name, bytes] : listing(out))
      {
        if (before.count(name) == 0)
        {
          added.push_back(name);
        }
      }
      ASSERT_GT(added.size(), 1u);
      removed = added[added.size() / 2];
      EXPECT_TRUE(fs::remove(out / removed));
    };
    const auto got = SegmentOps::split(in / "tape.lrvx", config, progress);
    expectNoParts(got);
    EXPECT_EQ(got.events_written, 0u);
    const std::string part = removed.substr(0, std::strlen("segment_000000.lrvx"));
    EXPECT_THAT(got.errors, ElementsAre(notWritten(out / part)));
    EXPECT_TRUE(untouched(before, out));
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, SplitWhereNoFileCanBeCreated)
{
  if (isRoot())
  {
    GTEST_SKIP() << "root may create a file anywhere";
  }
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(300));
  const fs::path dir = fresh("out");
  const ReadOnlyDirectory closed(dir);
  for (const auto& mode : kModes)
  {
    for (const fs::path& out : {dir, dir / "new"})
    {
      SCOPED_TRACE(std::string(mode.name) + " to " + out.string());
      const auto got = SegmentOps::split(in / "tape.lrvx", splitTo(out, mode.mode));
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors,
                  Contains("Cannot write output file: " + (out / mode.first_part).string()));
      EXPECT_TRUE(listing(dir).empty());
    }
  }
}
#endif

#ifndef _WIN32
// Each part is closed before the next one starts.
TEST_F(SegmentOpsOutput, SplitIntoMorePartsThanFilesMayBeOpen)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(12'000));
  const fs::path out = fresh("out");
  rlimit usual{};
  ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &usual), 0);
  rlimit few = usual;
  few.rlim_cur = 60;
  ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &few), 0);
  const auto got = SegmentOps::split(in / "tape.lrvx", splitTo(out, SplitMode::ByEventCount));
  setrlimit(RLIMIT_NOFILE, &usual);
  EXPECT_TRUE(got.success) << joined(got.errors);
  EXPECT_EQ(got.segments_created, 120u);
  EXPECT_EQ(listing(out).size(), 120u);
}
#endif

TEST_F(SegmentOpsOutput, SplitOfASegmentStillBeingWritten)
{
  ASSERT_NO_FATAL_FAILURE(writeLiveTail(_dir / "tape.lrvx", CompressionType::None));
  const int readable = static_cast<int>(contentsOf(_dir / "tape.lrvx").events.size());
  const fs::path out = fresh("out");
  expectParts(SegmentOps::split(_dir / "tape.lrvx", splitTo(out, SplitMode::ByTime)), out,
              {{"20231114_220000.lrvx", tape(readable)}});
}

TEST_F(SegmentOpsOutput, SplitIntoTheCurrentDirectory)
{
  writeSegment(_dir / "tape.txt", trades(150, kHour22, 0));
  WorkingDirectory cwd(_dir);
  expectParts(SegmentOps::split("tape.txt", splitTo("", SplitMode::ByEventCount)), "",
              {{"segment_000000.lrvx", trades(100, kHour22, 0)},
               {"segment_000001.lrvx", trades(50, kHour22 + 100 * kStep, 100)}});
}

TEST_F(SegmentOpsOutput, SplitOfASegmentWithNoEventsMakesNoPart)
{
  writeEventlessSegment(_dir / "tape.lrvx");
  for (const auto& mode : kModes)
  {
    SCOPED_TRACE(mode.name);
    const fs::path out = fresh("out") / "new";
    expectParts(SegmentOps::split(_dir / "tape.lrvx", splitTo(out, mode.mode)), out, {});
    EXPECT_TRUE(listing(out).empty());
  }
}

TEST_F(SegmentOpsOutput, AnExceptionFromTheSplitProgressChangesNothing)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(12'000));
  for (const auto& mode : kModes)
  {
    SCOPED_TRACE(mode.name);
    const fs::path out = fresh("out");
    writeSegment(out / mode.first_part, tape(300));
    const auto before = listing(out);
    const auto progress = [](uint64_t, uint64_t)
    { throw std::runtime_error("the caller's own"); };
    EXPECT_THROW(SegmentOps::split(in / "tape.lrvx", splitTo(out, mode.mode), progress),
                 std::runtime_error);
    EXPECT_TRUE(untouched(before, out));
  }
}

TEST_F(SegmentOpsOutput, AnUnfinishedSplitShowsNoPart)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(12'000));
  for (const auto& mode : kModes)
  {
    for (const bool same : {true, false})
    {
      SCOPED_TRACE(std::string(mode.name) +
                   (same ? ", over the part of an earlier call" : ", over another file"));
      const fs::path out = fresh("out");
      const auto config = splitTo(out, mode.mode);
      if (same)
      {
        const auto earlier = earlierParts(in / "tape.lrvx", config, fresh("earlier"));
        spit(out / mode.first_part, earlier.at(mode.first_part));
      }
      else
      {
        writeSegment(out / mode.first_part, tape(300));
      }
      const auto before = listing(out);

      int calls = 0;
      std::set<std::string> visible;
      bool changed = false;
      const auto got =
          SegmentOps::split(in / "tape.lrvx", config,
                            [&](uint64_t, uint64_t)
                            {
                              ++calls;
                              visible = segmentsIn(out);
                              changed = slurp(out / mode.first_part) != before.at(mode.first_part);
                            });
      EXPECT_EQ(calls, 1);
      EXPECT_EQ(visible, std::set<std::string>{mode.first_part});
      EXPECT_FALSE(changed) << "the older file changed before the split was over";
      if (same)
      {
        EXPECT_TRUE(got.success) << joined(got.errors);
        EXPECT_EQ(got.events_written, 12'000u);
        EXPECT_NE(createdAt(out / mode.first_part), kEarlier);
      }
      else
      {
        expectNoParts(got);
        EXPECT_EQ(got.events_written, 0u);
        EXPECT_THAT(got.errors, ElementsAre(anotherFile(out / mode.first_part)));
        EXPECT_TRUE(untouched(before, out));
      }
    }
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, SplitThatCannotWriteAPartPlacesNone)
{
  struct Case
  {
    const char* name;
    SplitMode mode;
    Events events;
    uint64_t cap;
    std::string old_part;
  };
  // Room for the first part and not for the second; then parts so small that
  // all of them wait in the stdio buffer for the close.
  Events uneven;
  for (int i = 0; i < 4000; ++i)
  {
    const bool first = i < 20;
    uneven.push_back(tradeAt(kHour22 + (first ? 0 : kHour) + i * kStep, i, first ? 1 : 2));
  }
  std::vector<Case> cases{
      {"second hour too large", SplitMode::ByTime, uneven, 20'000, "20231114_220000.lrvx"},
      {"second symbol too large", SplitMode::BySymbol, uneven, 20'000, "symbol_1.lrvx"},
  };
  for (const auto& mode : kModes)
  {
    cases.push_back({mode.name, mode.mode, trades(250, kHour22, 0), 1000, mode.first_part});
  }

  const fs::path in = fresh("in");
  for (const auto& c : cases)
  {
    writeSegment(in / "tape.lrvx", c.events);
    for (const auto compression : kCompressions)
    {
      for (const bool taken : {false, true})
      {
        SCOPED_TRACE(std::string(c.name) + ", " + nameOf(compression) +
                     (taken ? ", over an older part" : ""));
        const fs::path out = fresh("out");
        if (taken)
        {
          writeSegment(out / c.old_part, tape(5));
        }
        const auto before = listing(out);
        SplitResult got;
        bool capped = false;
        {
          FileSizeCap limit(c.cap);
          capped = limit.set();
          got = SegmentOps::split(in / "tape.lrvx", splitTo(out, c.mode, compression));
        }
        ASSERT_TRUE(capped);
        expectNoParts(got);
        EXPECT_TRUE(mentions(joined(got.errors), out));
        EXPECT_TRUE(untouched(before, out));
      }
    }
  }
}
#endif

// The name the first part of a second input gets in one call.
std::string secondOf(const Mode& mode)
{
  return fs::path(mode.first_part).stem().string() + "_2.lrvx";
}

// An input that cannot be read costs its own parts. A part that cannot be
// written costs those of every input, and no further input is read.
TEST_F(SegmentOpsOutput, SplitADirectoryWithAPartThatCannotBeWritten)
{
  const fs::path in = fresh("in");
  const Events a = trades(100, kHour22, 0);
  const Events c = trades(100, kHour22 + 200 * kStep, 1000);
  writeSegment(in / "a.lrvx", a);
  writeGarbage(in / "b.lrvx");
  writeSegment(in / "c.lrvx", c);
  writeGarbage(in / "d.lrvx");
  const std::string b_error = "Cannot open input file: " + (in / "b.lrvx").string();
  const std::string d_error = "Cannot open input file: " + (in / "d.lrvx").string();

  for (const auto& mode : kModes)
  {
    for (const bool taken : {false, true})
    {
      SCOPED_TRACE(std::string(mode.name) + (taken ? ", over older parts" : ""));
      const fs::path out = fresh("out");
      const auto config = splitTo(out, mode.mode);
      if (taken)
      {
        const auto earlier = earlierParts(in / "a.lrvx", config, fresh("earlier"));
        ASSERT_EQ(earlier.count(mode.first_part), 1u);
        for (const auto& [name, bytes] : earlier)
        {
          spit(out / name, bytes);
        }
      }
      // Where the first part of c.lrvx goes there is no room for a file.
      fs::create_directories(out / secondOf(mode));
      spit(out / secondOf(mode) / "notes.txt", "kept");
      const auto before = listing(out);

      auto got = SegmentOps::splitDirectory(in, config);
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors, ElementsAre(b_error, notWritten(out / secondOf(mode))));
      EXPECT_TRUE(untouched(before, out));

      fs::remove_all(out / secondOf(mode));
      got = SegmentOps::splitDirectory(in, config);
      EXPECT_FALSE(got.success);
      EXPECT_THAT(got.errors, ElementsAre(b_error, d_error));
      EXPECT_EQ(got.events_written, 200u);
      const size_t parts_each = mode.mode == SplitMode::BySymbol ? 2 : 1;
      EXPECT_EQ(got.segments_created, 2 * parts_each);
      ASSERT_EQ(got.output_paths.size(), 2 * parts_each);
      EXPECT_EQ(got.output_paths[0], out / mode.first_part);
      EXPECT_EQ(got.output_paths[parts_each], out / secondOf(mode));
      Prints placed;
      for (const auto& path : got.output_paths)
      {
        const Contents part = contentsOf(path);
        EXPECT_TRUE(part.whole) << path;
        placed.insert(placed.end(), part.events.begin(), part.events.end());
      }
      Prints wanted = printsOf(a + c);
      std::sort(wanted.begin(), wanted.end());
      std::sort(placed.begin(), placed.end());
      EXPECT_TRUE(sameEvents(wanted, placed));
      EXPECT_EQ(listing(out).size(), 2 * parts_each);
      EXPECT_NE(createdAt(out / mode.first_part), kEarlier);
    }

    // Files of another recording where the first parts of both go.
    SCOPED_TRACE(std::string(mode.name) + ", over another recording");
    const fs::path out = fresh("out");
    writeSegment(out / mode.first_part, trades(20, kHour22, 5000));
    writeSegment(out / secondOf(mode), trades(20, kHour22, 6000));
    const auto before = listing(out);
    const auto got = SegmentOps::splitDirectory(in, splitTo(out, mode.mode));
    expectNoParts(got);
    EXPECT_EQ(got.events_written, 0u);
    EXPECT_THAT(got.errors,
                ::testing::UnorderedElementsAre(b_error, d_error, anotherFile(out / mode.first_part),
                                                anotherFile(out / secondOf(mode))));
    EXPECT_TRUE(untouched(before, out));
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, SplitADirectoryOntoAFullDisk)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", trades(50, kHour22, 0));
  writeSegment(in / "b.lrvx", trades(300, kHour22 + 100 * kStep, 1000));
  writeGarbage(in / "c.lrvx");
  const fs::path earlier = fresh("earlier");
  writeSegment(earlier / "a.lrvx", trades(20, kHour22, 5000));
  writeSegment(earlier / "b.lrvx", trades(20, kHour22 + kSec, 6000));

  for (const auto& mode : kModes)
  {
    for (const auto compression : kCompressions)
    {
      const fs::path alone = fresh("alone");
      ASSERT_TRUE(
          SegmentOps::split(in / "a.lrvx", splitTo(alone, mode.mode, compression)).success);
      uint64_t largest = 0;
      for (const auto& [name, bytes] : listing(alone))
      {
        largest = std::max<uint64_t>(largest, bytes.size());
      }
      // Room for the parts of a.lrvx to the last byte, and for none at all.
      for (const auto& [cap, part] :
           {std::pair{largest, secondOf(mode)}, {uint64_t{100}, std::string(mode.first_part)}})
      {
        for (const bool taken : {false, true})
        {
          SCOPED_TRACE(std::string(mode.name) + ", " + nameOf(compression) + ", room for " +
                       std::to_string(cap) + " bytes" + (taken ? ", over older parts" : ""));
          const fs::path out = fresh("out");
          const auto config = splitTo(out, mode.mode, compression);
          if (taken)
          {
            ASSERT_TRUE(SegmentOps::splitDirectory(earlier, config).success);
            ASSERT_TRUE(fs::exists(out / secondOf(mode)));
          }
          const auto before = listing(out);
          SplitResult got;
          bool capped = false;
          {
            FileSizeCap limit(cap);
            capped = limit.set();
            got = SegmentOps::splitDirectory(in, config);
          }
          ASSERT_TRUE(capped);
          expectNoParts(got);
          EXPECT_EQ(got.events_written, 0u);
          EXPECT_THAT(got.errors,
                      ElementsAre("Cannot write output file: " + (out / part).string()));
          EXPECT_TRUE(untouched(before, out));
        }
      }
    }
  }
}

TEST_F(SegmentOpsOutput, SplitADirectoryWhereNoFileCanBeCreated)
{
  if (isRoot())
  {
    GTEST_SKIP() << "root may create a file anywhere";
  }
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", trades(100, kHour22, 0));
  writeSegment(in / "b.lrvx", trades(100, kHour22 + 200 * kStep, 1000));
  writeGarbage(in / "c.lrvx");
  const fs::path earlier = fresh("earlier");
  writeSegment(earlier / "a.lrvx", trades(20, kHour22, 5000));
  writeSegment(earlier / "b.lrvx", trades(20, kHour22 + kSec, 6000));

  for (const auto& mode : kModes)
  {
    const fs::path dir = fresh("out");
    ASSERT_TRUE(SegmentOps::splitDirectory(earlier, splitTo(dir, mode.mode)).success);
    const auto refused = [&](const fs::path& out, const std::string& part)
    {
      SCOPED_TRACE(std::string(mode.name) + ", " + (out / part).string());
      const auto before = listing(dir);
      const auto got = SegmentOps::splitDirectory(in, splitTo(out, mode.mode));
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors, ElementsAre("Cannot write output file: " + (out / part).string()));
      EXPECT_TRUE(untouched(before, dir));
    };
    refused(dir / mode.first_part / "below_a_file", mode.first_part);
    {
      const ReadOnlyDirectory closed(dir);
      refused(dir, mode.first_part);
      refused(dir / "new", mode.first_part);
    }
    // Only the older part of b.lrvx is protected.
    ASSERT_EQ(::chmod((dir / secondOf(mode)).c_str(), 0444), 0);
    refused(dir, secondOf(mode));
  }
}

// Two parts in one file would leave the events of the later one only.
TEST_F(SegmentOpsOutput, SplitIntoPartsThatLeadToOneFileIsRefused)
{
  struct Case
  {
    const char* name;
    std::vector<std::pair<std::string, std::string>> links;  // name and target, below the root
    std::string file;                                        // where the parts lead
    std::vector<std::string> parts;                          // those that lead there, in order
  };
  const std::string first = "segment_000000.lrvx";
  const std::string second = "segment_000001.lrvx";
  const std::string third = "segment_000002.lrvx";
  const std::string long_name = nameOfLength(255);
  const std::vector<Case> cases{
      {"to the first part", {{"out/" + second, first}}, "out/" + first, {first, second}},
      {"from the first part", {{"out/" + first, second}}, "out/" + second, {first, second}},
      {"from the last part", {{"out/" + third, first}}, "out/" + first, {first, third}},
      {"over a chain of links",
       {{"out/" + second, "../store/hop"}, {"store/hop", "../out/" + first}},
       "out/" + first,
       {first, second}},
      {"over links from part to part",
       {{"out/" + second, first}, {"out/" + third, second}},
       "out/" + first,
       {first, second, third}},
      {"through a linked directory",
       {{"linked", "out"}, {"out/" + second, "../linked/" + first}},
       "out/" + first,
       {first, second}},
      {"two parts to a file elsewhere",
       {{"out/" + first, "../store/kept"}, {"out/" + second, "../store/kept"}},
       "store/kept",
       {first, second}},
      {"two parts to a file elsewhere in two spellings",
       {{"out/" + first, "../store/kept"}, {"out/" + third, "../out/../store/kept"}},
       "store/kept",
       {first, third}},
      {"two parts to a file with a long name",
       {{"out/" + first, "../store/" + long_name}, {"out/" + second, "../store/" + long_name}},
       "store/" + long_name,
       {first, second}},
  };
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  for (const auto& c : cases)
  {
    for (const char* older : {"no file", "the first of them from an earlier call",
                              "another recording"})
    {
      for (const bool directory : {false, true})
      {
        SCOPED_TRACE(std::string(c.name) + ", there is " + older + (directory ? ", a directory" : ""));
        const fs::path root = fresh("root");
        const fs::path out = root / "out";
        fs::create_directories(out);
        fs::create_directories(root / "store");
        for (const auto& [name, target] : c.links)
        {
          fs::create_symlink(target, root / name);
        }
        const auto config = splitTo(out, SplitMode::ByEventCount);
        std::vector<std::string> errors;
        if (older == std::string("no file"))
        {
          errors.push_back(notWritten(out / c.parts[1]));
        }
        else if (older == std::string("another recording"))
        {
          writeSegment(root / c.file, tape(30));
          for (const auto& part : c.parts)
          {
            errors.push_back(anotherFile(out / part));
          }
        }
        else
        {
          // It is not what the others of them are.
          spit(root / c.file,
               earlierParts(in / "tape.lrvx", config, fresh("earlier")).at(c.parts[0]));
          for (size_t i = 1; i < c.parts.size(); ++i)
          {
            errors.push_back(anotherFile(out / c.parts[i]));
          }
        }
        const auto before = listing(root);

        const auto got = splitAny(directory ? in : in / "tape.lrvx", config);
        expectNoParts(got);
        EXPECT_EQ(got.events_written, 0u);
        if (older == std::string("no file") && c.parts.size() > 2)
        {
          EXPECT_THAT(got.errors, Contains(errors[0]));
        }
        else
        {
          EXPECT_THAT(got.errors, ElementsAreArray(errors));
        }
        EXPECT_TRUE(untouched(before, root));
      }
    }
  }
}

// The file there is what the later part would be, and not what the first one is.
TEST_F(SegmentOpsOutput, SplitIntoPartsThatLeadToTheLaterOneOfAnEarlierCall)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  const fs::path out = fresh("out");
  const auto config = splitTo(out, SplitMode::ByEventCount);
  const auto earlier = earlierParts(in / "tape.lrvx", config, fresh("earlier"));
  spit(out / "segment_000001.lrvx", earlier.at("segment_000001.lrvx"));
  fs::create_symlink("segment_000001.lrvx", out / "segment_000000.lrvx");
  const auto before = listing(out);
  for (const fs::path& from : {in / "tape.lrvx", in})
  {
    const auto got = splitAny(from, config);
    expectNoParts(got);
    EXPECT_EQ(got.events_written, 0u);
    EXPECT_THAT(got.errors, Contains(anotherFile(out / "segment_000000.lrvx")));
    EXPECT_TRUE(untouched(before, out));
  }
}

TEST_F(SegmentOpsOutput, SplitADirectoryIntoPartsOfTwoInputsThatLeadToOneFile)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", trades(100, kHour22, 0));
  writeSegment(in / "b.lrvx", trades(100, kHour22 + 200 * kStep, 1000));
  for (const auto& mode : kModes)
  {
    const auto run = [&](const char* older, const std::string& bytes,
                         const std::function<std::vector<std::string>(const fs::path&)>& errors)
    {
      SCOPED_TRACE(std::string(mode.name) + ", " + older);
      const fs::path out = fresh("out");
      if (!bytes.empty())
      {
        spit(out / mode.first_part, bytes);
      }
      fs::create_symlink(mode.first_part, out / secondOf(mode));
      const auto before = listing(out);
      const auto got = SegmentOps::splitDirectory(in, splitTo(out, mode.mode));
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors, ElementsAreArray(errors(out)));
      EXPECT_TRUE(untouched(before, out));
    };
    using Errors = std::vector<std::string>;
    run("no file there", "", [&](const fs::path& out)
        { return Errors{notWritten(out / secondOf(mode))}; });
    const auto earlier = earlierParts(in, splitTo("", mode.mode), fresh("earlier"));
    run("over the first part from an earlier call", earlier.at(mode.first_part),
        [&](const fs::path& out)
        { return Errors{anotherFile(out / secondOf(mode))}; });
    writeSegment(_dir / "other.lrvx", tape(30));
    run("over another recording", slurp(_dir / "other.lrvx"), [&](const fs::path& out)
        { return Errors{anotherFile(out / mode.first_part), anotherFile(out / secondOf(mode))}; });
  }
}

TEST_F(SegmentOpsOutput, SplitThroughLinksToAFileEach)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  const std::pair<std::string, std::string> stores[] = {
      {"kept.lrvx", "new.lrvx"},
      {nameOfLength(255, 'k'), nameOfLength(255, 'n')},
  };
  for (const auto& [kept, added] : stores)
  {
    SCOPED_TRACE(kept);
    const fs::path root = fresh("root");
    const fs::path out = root / "out";
    fs::create_directories(out);
    fs::create_directories(root / "store");
    fs::create_symlink("../store/" + kept, out / "segment_000000.lrvx");
    fs::create_symlink("../store/" + added, out / "segment_000001.lrvx");
    const auto config = splitTo(out, SplitMode::ByEventCount);

    writeSegment(root / "store" / kept, tape(30));
    auto before = listing(root);
    const auto got = SegmentOps::split(in / "tape.lrvx", config);
    expectNoParts(got);
    EXPECT_EQ(got.events_written, 0u);
    EXPECT_THAT(got.errors, ElementsAre(anotherFile(out / "segment_000000.lrvx")));
    EXPECT_TRUE(untouched(before, root));

    spit(root / "store" / kept,
         earlierParts(in / "tape.lrvx", config, fresh("earlier")).at("segment_000000.lrvx"));
    before = listing(root);
    expectParts(SegmentOps::split(in / "tape.lrvx", config), out,
                {{"segment_000000.lrvx", trades(100, kHour22, 0)},
                 {"segment_000001.lrvx", trades(100, kHour22 + 100 * kStep, 100)},
                 {"segment_000002.lrvx", trades(100, kHour22 + 200 * kStep, 200)}});
    EXPECT_TRUE(onlyChanged(before, root,
                            {"store/" + kept, "store/" + added, "out/segment_000002.lrvx"}));
    EXPECT_NE(createdAt(root / "store" / kept), kEarlier);
  }
}

// Two names that some file systems take for one.
struct NamePair
{
  const char* name;
  const char* one;
  const char* other;
};

constexpr std::array<NamePair, 2> kNamePairs{{
    {"letter case", "kept.lrvx", "KEPT.lrvx"},
    {"Unicode form", "caf\xC3\xA9.lrvx", "cafe\xCC\x81.lrvx"},
}};

bool isOneName(const fs::path& dir, const std::string& one, const std::string& other)
{
  spit(dir / one, "");
  const bool same = fs::exists(dir / other);
  fs::remove(dir / one);
  return same;
}

TEST_F(SegmentOpsOutput, SplitIntoPartsWhoseNamesMayBeOneToTheFileSystem)
{
  struct Case
  {
    std::string name;
    std::vector<std::pair<std::string, std::string>> links;  // name in the output and target
    fs::path one;                                            // where the parts lead, below the root
    fs::path other;
  };
  const std::string first = "segment_000000.lrvx";
  const std::string second = "segment_000001.lrvx";
  std::vector<Case> cases{{"the first part in capitals",
                           {{second, "SEGMENT_000000.LRVX"}},
                           "out/" + first,
                           "out/SEGMENT_000000.LRVX"}};
  for (const auto& s : kNamePairs)
  {
    const fs::path one = fs::path("store") / s.one;
    const fs::path other = fs::path("store") / s.other;
    cases.push_back({s.name, {{first, ".." / one}, {second, ".." / other}}, one, other});
    cases.push_back({std::string(s.name) + ", the other way round",
                     {{first, ".." / other}, {second, ".." / one}},
                     other,
                     one});
  }
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  for (const auto& c : cases)
  {
    const bool same = isOneName(fresh("probe"), c.one.filename().string(),
                                c.other.filename().string());
    for (const std::string older : {"no file", "the first part from an earlier call",
                                    "another recording"})
    {
      for (const bool directory : {false, true})
      {
        SCOPED_TRACE(c.name + (same ? ", one file" : ", two files") + ", there is " + older +
                     (directory ? ", a directory" : ""));
        const fs::path root = fresh("root");
        const fs::path out = root / "out";
        fs::create_directories(out);
        fs::create_directories(root / "store");
        for (const auto& [name, target] : c.links)
        {
          fs::create_symlink(target, out / name);
        }
        const auto config = splitTo(out, SplitMode::ByEventCount);
        std::vector<std::string> errors;
        if (older == "another recording")
        {
          writeSegment(root / c.one, tape(30));
          errors.push_back(anotherFile(out / first));
          if (same)
          {
            errors.push_back(anotherFile(out / second));
          }
        }
        else if (older == "no file")
        {
          if (same)
          {
            errors.push_back(notWritten(out / second));
          }
        }
        else
        {
          spit(root / c.one, earlierParts(in / "tape.lrvx", config, fresh("earlier")).at(first));
          if (same)
          {
            errors.push_back(anotherFile(out / second));
          }
        }
        const auto before = listing(root);

        const auto got = splitAny(directory ? in : in / "tape.lrvx", config);
        if (!errors.empty())
        {
          expectNoParts(got);
          EXPECT_EQ(got.events_written, 0u);
          EXPECT_THAT(got.errors, ElementsAreArray(errors));
          EXPECT_TRUE(untouched(before, root));
        }
        else
        {
          expectParts(got, out,
                      {{first, trades(100, kHour22, 0)},
                       {second, trades(100, kHour22 + 100 * kStep, 100)},
                       {"segment_000002.lrvx", trades(100, kHour22 + 200 * kStep, 200)}});
          EXPECT_TRUE(onlyChanged(before, root,
                                  {c.one.generic_string(), c.other.generic_string(),
                                   "out/segment_000002.lrvx"}));
          EXPECT_NE(createdAt(root / c.one), kEarlier);
        }
      }
    }
  }
}

// The fourth of five parts has the place of the second, and by then the first
// three are where they belong: over older files and at a free path.
TEST_F(SegmentOpsOutput, SplitWithALaterPartAtTheOtherNameOfAnEarlierOne)
{
  const Events all = trades(500, kHour22, 0);
  const auto hundred = [&all](int i)
  {
    return Events(all.begin() + i * 100, all.begin() + (i + 1) * 100);
  };
  const fs::path single = fresh("single");
  writeSegment(single / "tape.lrvx", all);
  const fs::path pair = fresh("pair");
  writeSegment(pair / "a.lrvx", hundred(0) + hundred(1) + hundred(2));
  writeSegment(pair / "b.lrvx", hundred(3) + hundred(4));
  const std::vector<std::string> of_single{"segment_000000.lrvx", "segment_000001.lrvx",
                                           "segment_000002.lrvx", "segment_000003.lrvx",
                                           "segment_000004.lrvx"};
  const std::vector<std::string> of_pair{"segment_000000.lrvx", "segment_000001.lrvx",
                                         "segment_000002.lrvx", "segment_000000_2.lrvx",
                                         "segment_000001_2.lrvx"};
  for (const auto& s : kNamePairs)
  {
    const bool same = isOneName(fresh("probe"), s.one, s.other);
    for (const bool directory : {false, true})
    {
      SCOPED_TRACE(std::string(s.name) + (same ? ", one file" : ", two files") +
                   (directory ? ", a directory" : ""));
      const auto& names = directory ? of_pair : of_single;
      const fs::path root = fresh("root");
      const fs::path out = root / "out";
      fs::create_directories(out);
      fs::create_directories(root / "store");
      const auto config = splitTo(out, SplitMode::ByEventCount);
      const fs::path in = directory ? pair : single / "tape.lrvx";
      const auto earlier = earlierParts(in, config, fresh("earlier"));
      spit(out / names[0], earlier.at(names[0]));
      fs::create_symlink(fs::path("../store") / s.one, out / names[1]);
      spit(root / "store" / "older.lrvx", earlier.at(names[2]));
      fs::create_symlink("../store/older.lrvx", out / names[2]);
      fs::create_symlink(fs::path("../store") / s.other, out / names[3]);
      const auto before = listing(root);

      const auto got = splitAny(in, config);
      if (same)
      {
        expectNoParts(got);
        EXPECT_EQ(got.events_written, 0u);
        EXPECT_THAT(got.errors, ElementsAre(notWritten(out / names[3])));
        EXPECT_TRUE(untouched(before, root));
      }
      else
      {
        Parts wanted;
        for (int i = 0; i < 5; ++i)
        {
          wanted.emplace_back(names[static_cast<size_t>(i)], hundred(i));
        }
        expectParts(got, out, wanted);
        EXPECT_TRUE(onlyChanged(before, root,
                                {"out/" + names[0], "out/" + names[4], "store/older.lrvx",
                                 std::string("store/") + s.one, std::string("store/") + s.other}));
        EXPECT_NE(createdAt(out / names[0]), kEarlier);
        EXPECT_NE(createdAt(root / "store" / "older.lrvx"), kEarlier);
      }
    }
  }
}

// A device has no place to lose: every part may be written to it.
TEST_F(SegmentOpsOutput, SplitThroughLinksToOneDevice)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  const fs::path out = fresh("out");
  fs::create_symlink("/dev/null", out / "segment_000000.lrvx");
  fs::create_symlink("/dev/null", out / "segment_000001.lrvx");
  const auto before = listing(out);

  const auto got = SegmentOps::split(in / "tape.lrvx", splitTo(out, SplitMode::ByEventCount));
  EXPECT_TRUE(got.success) << joined(got.errors);
  EXPECT_EQ(got.segments_created, 3u);
  EXPECT_EQ(got.events_written, 300u);
  EXPECT_TRUE(onlyChanged(before, out, {"segment_000002.lrvx"}));
  EXPECT_TRUE(holds(out / "segment_000002.lrvx", printsOf(trades(100, kHour22 + 200 * kStep, 200))));
}
#endif

// ---- parts over files that are there already --------------------------------

// The names a split gives, in the order it gives them.
std::vector<std::string> partNames(const fs::path& in, SplitConfig config, const fs::path& scratch)
{
  config.output_dir = scratch;
  const auto got = splitAny(in, config);
  EXPECT_TRUE(got.success) << joined(got.errors);
  std::vector<std::string> names;
  for (const auto& path : got.output_paths)
  {
    names.push_back(path.filename().string());
  }
  return names;
}

TEST_F(SegmentOpsOutput, TheSameSplitAgainAndAgain)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", trades(250, kHour22, 0) + trades(50, kHour22 + kHour, 300) +
                                  trades(20, kHour22 + 260 * kStep, 400));
  writeSegment(in / "b.floxlog", trades(150, kHour22 + 300 * kStep, 1000));
  for (const auto& mode : kModes)
  {
    for (const auto compression : kCompressions)
    {
      for (const fs::path& from : {in / "a.lrvx", in})
      {
        SCOPED_TRACE(std::string(mode.name) + ", " + nameOf(compression) + ", " +
                     from.filename().string());
        const fs::path out = fresh("out");
        const auto config = splitTo(out, mode.mode, compression);
        const auto first = splitAny(from, config);
        ASSERT_TRUE(first.success) << joined(first.errors);
        EXPECT_EQ(first.events_written, from == in ? 470u : 320u);
        EXPECT_GE(first.output_paths.size(), 2u);
        const auto files = listing(out);
        EXPECT_EQ(files.size(), first.output_paths.size());
        for (int call = 2; call <= 4; ++call)
        {
          SCOPED_TRACE("call " + std::to_string(call));
          for (const auto& path : first.output_paths)
          {
            backdate(path);
          }
          const auto got = splitAny(from, config);
          EXPECT_TRUE(got.success) << joined(got.errors);
          EXPECT_TRUE(got.errors.empty());
          EXPECT_EQ(got.output_paths, first.output_paths);
          EXPECT_EQ(got.segments_created, first.segments_created);
          EXPECT_EQ(got.events_written, first.events_written);
          auto now = listing(out);
          ASSERT_EQ(now.size(), files.size());
          for (auto& [name, bytes] : now)
          {
            EXPECT_NE(headerIn(bytes).created_ns, kEarlier) << name;
            const std::string& was = files.at(name);
            bytes.replace(8, 8, was, 8, 8);
            EXPECT_TRUE(bytes == was) << name << " is not what the first call wrote";
          }
        }
      }
    }
  }
}

// Every byte of the file counts, but for the eight that say when it was
// created.
TEST_F(SegmentOpsOutput, APartThatDiffersInOneByteIsAnotherFile)
{
  static_assert(offsetof(SegmentHeader, created_ns) == 8);
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(12, kHour22));
  for (const auto compression : kCompressions)
  {
    const fs::path out = fresh("out");
    const auto config = splitTo(out, SplitMode::ByEventCount, compression);
    const fs::path part = out / "segment_000000.lrvx";
    const auto earlier = earlierParts(in / "tape.lrvx", config, fresh("earlier"));
    ASSERT_EQ(earlier.size(), 1u);
    const std::string& bytes = earlier.at("segment_000000.lrvx");
    for (size_t i = 0; i < bytes.size(); ++i)
    {
      SCOPED_TRACE(std::string(nameOf(compression)) + ", byte " + std::to_string(i) + " of " +
                   std::to_string(bytes.size()));
      std::string other = bytes;
      other[i] = static_cast<char>(other[i] ^ (i % 2 == 0 ? 0x01 : 0x80));
      spit(part, other);
      const auto got = SegmentOps::split(in / "tape.lrvx", config);
      if (i >= 8 && i < 16)
      {
        EXPECT_TRUE(got.success) << joined(got.errors);
        EXPECT_FALSE(slurp(part) == other) << "the file of the call before is still there";
        EXPECT_TRUE(holds(part, printsOf(tape(12, kHour22))));
      }
      else
      {
        EXPECT_FALSE(got.success);
        EXPECT_THAT(got.errors, ElementsAre(anotherFile(part)));
        EXPECT_TRUE(slurp(part) == other);
      }
      EXPECT_EQ(listing(out).size(), 1u);
      if (HasFailure())
      {
        return;
      }
    }
  }
}

TEST_F(SegmentOpsOutput, ALargePartThatDiffersInOneByteIsAnotherFile)
{
  const fs::path in = fresh("in");
  const Events events = trades(40'000, kHour22, 0);
  writeSegment(in / "tape.lrvx", events);
  const fs::path out = fresh("out");
  auto config = splitTo(out, SplitMode::ByEventCount);
  config.events_per_file = 0;
  const fs::path part = out / "segment_000000.lrvx";
  const auto earlier = earlierParts(in / "tape.lrvx", config, fresh("earlier"));
  ASSERT_EQ(earlier.size(), 1u);
  const std::string& bytes = earlier.at("segment_000000.lrvx");
  constexpr size_t kMiB = 1 << 20;
  ASSERT_GT(bytes.size(), 2 * kMiB + 1);
  for (const size_t i :
       {sizeof(SegmentHeader), size_t{4095}, size_t{4096}, size_t{8191}, size_t{8192}, size_t{65'535},
        size_t{65'536}, size_t{65'536 + 8}, size_t{131'072}, kMiB - 1, kMiB, 2 * kMiB, bytes.size() / 2, bytes.size() - 2,
        bytes.size() - 1})
  {
    SCOPED_TRACE("byte " + std::to_string(i));
    std::string other = bytes;
    other[i] = static_cast<char>(other[i] ^ 0x10);
    spit(part, other);
    const auto got = SegmentOps::split(in / "tape.lrvx", config);
    expectNoParts(got);
    EXPECT_THAT(got.errors, ElementsAre(anotherFile(part)));
    EXPECT_TRUE(slurp(part) == other);
    EXPECT_EQ(listing(out).size(), 1u);
  }
  spit(part, bytes);
  EXPECT_TRUE(SegmentOps::split(in / "tape.lrvx", config).success);
  EXPECT_NE(createdAt(part), kEarlier);
}

TEST_F(SegmentOpsOutput, FilesThatAreNotTheSamePart)
{
  const fs::path in = fresh("in");
  const Events events = tape(300, kHour22);
  writeSegment(in / "tape.lrvx", events);
  writeSegment(_dir / "whole.lrvx", tape(100, kHour22), CompressionType::LZ4);
  const auto config = splitTo("", SplitMode::ByEventCount);
  const std::string same =
      earlierParts(in / "tape.lrvx", config, fresh("earlier")).at("segment_000001.lrvx");
  const std::map<std::string, std::string> others{
      {"nothing", ""},
      {"a text", "2023-11-14, my notes\n"},
      {"zeros", std::string(200, '\0')},
      {"a header alone", same.substr(0, sizeof(SegmentHeader))},
      {"the part without its last byte", same.substr(0, same.size() - 1)},
      {"the part and one byte more", same + '\0'},
      {"the part twice", same + same},
      {"another part of the split", earlierParts(in / "tape.lrvx", config, fresh("earlier"))
                                        .at("segment_000000.lrvx")},
      {"a segment of other events", slurp(_dir / "whole.lrvx")},
  };
  for (const auto& [name, bytes] : others)
  {
    for (const fs::path& from : {in / "tape.lrvx", in})
    {
      SCOPED_TRACE(name + ", " + from.filename().string());
      const fs::path out = fresh("out");
      spit(out / "segment_000001.lrvx", bytes);
      spit(out / "notes.txt", "kept");
      const auto before = listing(out);
      auto to_out = config;
      to_out.output_dir = out;
      const auto got = splitAny(from, to_out);
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors, ElementsAre(anotherFile(out / "segment_000001.lrvx")));
      EXPECT_TRUE(untouched(before, out));
    }
  }
}

// The events are the same, the files are not.
TEST_F(SegmentOpsOutput, PartsOfTheSameEventsWithOtherSettingsAreOtherFiles)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  for (const auto& mode : kModes)
  {
    for (const auto compression : kCompressions)
    {
      const auto config = splitTo("", mode.mode, compression);
      const auto names = partNames(in / "tape.lrvx", config, fresh("names"));
      std::map<std::string, SplitConfig> settings{
          {"the other compression", config}, {"another interval", config}, {"no index", config}};
      settings.at("the other compression").compression =
          compression == CompressionType::LZ4 ? CompressionType::None : CompressionType::LZ4;
      settings.at("another interval").index_interval = 10;
      settings.at("no index").create_index = false;
      for (const auto& [name, other] : settings)
      {
        SCOPED_TRACE(std::string(mode.name) + ", " + nameOf(compression) + ", over parts with " +
                     name);
        const fs::path out = fresh("out");
        std::vector<std::string> errors;
        for (const auto& [part, bytes] : earlierParts(in / "tape.lrvx", other, fresh("earlier")))
        {
          spit(out / part, bytes);
        }
        for (const auto& part : names)
        {
          ASSERT_TRUE(fs::exists(out / part));
          errors.push_back(anotherFile(out / part));
        }
        const auto before = listing(out);
        auto to_out = config;
        to_out.output_dir = out;
        const auto got = SegmentOps::split(in / "tape.lrvx", to_out);
        expectNoParts(got);
        EXPECT_THAT(got.errors, ElementsAreArray(errors));
        EXPECT_TRUE(untouched(before, out));
      }
    }
  }
}

TEST_F(SegmentOpsOutput, EveryPartThatMeetsAnotherFileIsAnError)
{
  const fs::path in = fresh("in");
  // Names repeat in the mode by time, within a segment and across the two.
  writeSegment(in / "a.lrvx", trades(200, kHour22, 0) + trades(100, kHour22 + kHour, 300) +
                                  trades(100, kHour22 + 250 * kStep, 400));
  writeSegment(in / "b.lrvx", trades(200, kHour22 + 500 * kStep, 1000));
  spit(in / "metadata.json", R"({"exchange": "binance", "symbols": [{"symbol_id": 1, "name": "A"}]})");
  for (const auto& mode : kModes)
  {
    for (const fs::path& from : {in / "a.lrvx", in})
    {
      const auto config = splitTo("", mode.mode);
      const auto names = partNames(from, config, fresh("names"));
      ASSERT_GE(names.size(), 2u);
      const auto earlier = earlierParts(from, config, fresh("earlier"));
      for (const size_t good : {size_t{0}, size_t{1}, names.size() - 1, names.size()})
      {
        SCOPED_TRACE(std::string(mode.name) + ", " + from.filename().string() + ", part " +
                     std::to_string(good) + " of " + std::to_string(names.size()) + " is the same");
        const fs::path out = fresh("out");
        spit(out / "metadata.json", R"({"exchange": "binance", "description": "older"})");
        std::vector<std::string> errors;
        for (size_t i = 0; i < names.size(); ++i)
        {
          if (i == good)
          {
            spit(out / names[i], earlier.at(names[i]));
            continue;
          }
          if (i % 3 == 0)
          {
            writeSegment(out / names[i], tape(30));
          }
          else if (i % 3 == 1)
          {
            spit(out / names[i], "no segment");
          }
          else
          {
            spit(out / names[i], earlier.at(names[i]) + "x");
          }
          errors.push_back(anotherFile(out / names[i]));
        }
        const auto before = listing(out);
        auto to_out = config;
        to_out.output_dir = out;
        const auto got = splitAny(from, to_out);
        expectNoParts(got);
        EXPECT_EQ(got.events_written, 0u);
        EXPECT_THAT(got.errors, ElementsAreArray(errors));
        EXPECT_TRUE(untouched(before, out));
      }
    }
  }
}

// A free place between two that are taken is no error, and nothing is put there.
TEST_F(SegmentOpsOutput, SomePartsMeetOtherFilesAndSomeNone)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(500, kHour22, 0));
  const fs::path out = fresh("out");
  for (const char* name : {"segment_000001.lrvx", "segment_000003.lrvx", "segment_000004.lrvx"})
  {
    spit(out / name, name);
  }
  const auto before = listing(out);
  for (const fs::path& from : {in / "tape.lrvx", in})
  {
    const auto got = splitAny(from, splitTo(out, SplitMode::ByEventCount));
    expectNoParts(got);
    EXPECT_THAT(got.errors, ElementsAre(anotherFile(out / "segment_000001.lrvx"),
                                        anotherFile(out / "segment_000003.lrvx"),
                                        anotherFile(out / "segment_000004.lrvx")));
    EXPECT_TRUE(untouched(before, out));
  }
}

// One file has two names: the part takes one of them, the recording keeps the
// other.
TEST_F(SegmentOpsOutput, APartOverAnotherNameOfAnInput)
{
  const Events a = trades(150, kHour22, 0) + trades(150, kHour22 + kHour, 150);
  const Events b = trades(200, kHour22 + 400 * kStep, 1000);
  for (const auto& mode : kModes)
  {
    for (const char* linked : {"a.lrvx", "b.lrvx"})
    {
      for (const bool directory : {false, true})
      {
        if (!directory && linked == std::string("b.lrvx"))
        {
          continue;
        }
        SCOPED_TRACE(std::string(mode.name) + ", " + linked + (directory ? ", a directory" : ""));
        const fs::path in = fresh("in");
        writeSegment(in / "a.lrvx", a);
        writeSegment(in / "b.lrvx", b);
        const auto inputs = listing(in);
        const fs::path from = directory ? in : in / "a.lrvx";
        const fs::path out = fresh("out");
        const auto config = splitTo(out, mode.mode);
        const auto names = partNames(from, config, fresh("names"));
        fs::create_hard_link(in / linked, out / names[1]);

        const auto got = splitAny(from, config);
        EXPECT_TRUE(got.success) << joined(got.errors);
        EXPECT_EQ(got.events_written, directory ? 500u : 300u);
        EXPECT_EQ(segmentsIn(out), std::set<std::string>(names.begin(), names.end()));
        EXPECT_FALSE(slurp(out / names[1]) == inputs.at(linked));
        EXPECT_TRUE(untouched(inputs, in));
      }
    }
  }
}

// b.lrvx is beside the input but is none.
TEST_F(SegmentOpsOutput, ASegmentBesideTheInputIsNoInput)
{
  writeSegment(_dir / "segment_000000.lrvx", trades(200, kHour22, 0));
  writeSegment(_dir / "segment_000001.lrvx", trades(200, kHour22 + 300 * kStep, 1000));
  const auto before = listing(_dir);
  const auto got = SegmentOps::split(_dir / "segment_000000.lrvx",
                                     splitTo(_dir, SplitMode::ByEventCount));
  expectNoParts(got);
  EXPECT_THAT(got.errors, ElementsAre(anotherFile(_dir / "segment_000001.lrvx")));
  EXPECT_TRUE(untouched(before, _dir));
}

TEST_F(SegmentOpsOutput, APartOverAnInputThatIsNotSplitIsRefused)
{
  const auto notSplit = [](const fs::path& part)
  {
    return notWritten(part) + ": it is an input not split";
  };
  writeGarbage(_dir / "garbage");
  ASSERT_NO_FATAL_FAILURE(writeDamaged(_dir / "damaged.lrvx", kDamages[1]));
  for (const fs::path& bad : {_dir / "garbage", _dir / "damaged.lrvx"})
  {
    SCOPED_TRACE(bad.filename());
    const fs::path in = fresh("in");
    writeSegment(in / "segment_000000.lrvx", trades(200, kHour22, 0));
    fs::copy_file(bad, in / "segment_000001.lrvx");
    const auto before = listing(in);
    for (const fs::path& out : {in, _dir / "in" / ".." / "in"})
    {
      const auto got = SegmentOps::splitDirectory(in, splitTo(out, SplitMode::ByEventCount));
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      ASSERT_EQ(got.errors.size(), 2u) << joined(got.errors);
      EXPECT_THAT(got.errors, Contains(notSplit(out / "segment_000001.lrvx")));
      EXPECT_TRUE(untouched(before, in));
    }

    // The same through another name of the file.
    const fs::path out = fresh("out");
    fs::create_hard_link(in / "segment_000001.lrvx", out / "segment_000001.lrvx");
    const auto got = SegmentOps::splitDirectory(in, splitTo(out, SplitMode::ByEventCount));
    expectNoParts(got);
    EXPECT_THAT(got.errors, Contains(notSplit(out / "segment_000001.lrvx")));
    EXPECT_EQ(listing(out).size(), 1u);
    EXPECT_TRUE(untouched(before, in));
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, APartWhosePlaceIsALink)
{
  const Events all = trades(150, kHour22, 0) + trades(150, kHour22 + kHour, 150);
  for (const auto& mode : kModes)
  {
    for (const bool directory : {false, true})
    {
      SCOPED_TRACE(std::string(mode.name) + (directory ? ", a directory" : ""));
      const fs::path in = fresh("in");
      writeSegment(in / "tape.lrvx", all);
      const fs::path from = directory ? in : in / "tape.lrvx";
      const auto config = splitTo(_dir / "out", mode.mode);
      const auto names = partNames(from, config, fresh("names"));
      const auto earlier = earlierParts(from, config, fresh("earlier"));

      // To the same part, to a file that is not there, to the input.
      fs::path out = fresh("out");
      fs::path store = fresh("store");
      spit(store / "same", earlier.at(names[0]));
      fs::create_symlink("same", store / "hop");
      fs::create_symlink("../store/hop", out / names[0]);
      fs::create_symlink("../store/none", out / names[1]);
      auto got = splitAny(from, config);
      EXPECT_TRUE(got.success) << joined(got.errors);
      EXPECT_EQ(got.events_written, 300u);
      EXPECT_EQ(fs::read_symlink(out / names[0]), "../store/hop");
      EXPECT_EQ(fs::read_symlink(store / "hop"), "same");
      EXPECT_EQ(fs::read_symlink(out / names[1]), "../store/none");
      EXPECT_NE(createdAt(store / "same"), kEarlier);
      EXPECT_TRUE(contentsOf(store / "none").whole);
      EXPECT_EQ(listing(store).size(), 3u);

      out = fresh("out");
      fs::create_symlink("../in/tape.lrvx", out / names[0]);
      const auto first = contentsOf(_dir / "names" / names[0]).events;
      got = splitAny(from, config);
      EXPECT_TRUE(got.success) << joined(got.errors);
      EXPECT_EQ(fs::read_symlink(out / names[0]), "../in/tape.lrvx");
      EXPECT_TRUE(holds(in / "tape.lrvx", first));
      EXPECT_EQ(listing(in).size(), 1u);

      // To another file.
      writeSegment(in / "tape.lrvx", all);
      out = fresh("out");
      store = fresh("store");
      spit(store / "notes", "kept");
      fs::create_symlink("../store/notes", out / names[1]);
      const auto before = listing(_dir);
      got = splitAny(from, config);
      expectNoParts(got);
      EXPECT_THAT(got.errors, ElementsAre(anotherFile(out / names[1])));
      EXPECT_TRUE(untouched(before, _dir));
    }
  }
}

TEST_F(SegmentOpsOutput, APartWhosePlaceIsALinkToAnInputNotSplit)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", trades(200, kHour22, 0));
  writeGarbage(in / "b.lrvx");
  const fs::path out = fresh("out");
  fs::create_symlink("../in/b.lrvx", out / "segment_000001.lrvx");
  const auto before = listing(_dir);
  const auto got = SegmentOps::splitDirectory(in, splitTo(out, SplitMode::ByEventCount));
  expectNoParts(got);
  EXPECT_THAT(got.errors, Contains(notWritten(out / "segment_000001.lrvx") +
                                   ": it is an input not split"));
  EXPECT_TRUE(untouched(before, _dir));
}
#endif

// ---- the numbers and modes of a split ----------------------------------------

// The files of two directories are the same but for the time they were created.
::testing::AssertionResult sameFiles(const fs::path& expected, const fs::path& actual)
{
  auto one = listing(expected);
  auto other = listing(actual);
  for (auto* files : {&one, &other})
  {
    for (auto& [name, bytes] : *files)
    {
      if (bytes.size() >= sizeof(SegmentHeader))
      {
        bytes.replace(8, 8, 8, '\0');
      }
    }
  }
  if (one.size() != other.size())
  {
    return ::testing::AssertionFailure() << one.size() << " files and " << other.size();
  }
  for (const auto& [name, bytes] : one)
  {
    if (other.count(name) == 0 || other.at(name) != bytes)
    {
      return ::testing::AssertionFailure() << name << " differs";
    }
  }
  return ::testing::AssertionSuccess();
}

TEST_F(SegmentOpsOutput, ASplitWithNoIntervalTakesAnHour)
{
  const fs::path in = fresh("in");
  const Events h22{tradeAt(kHour22, 0, 1), tradeAt(kHour22 + kHour / 2, 1, 1),
                   tradeAt(kHour22 + kHour - 1, 2, 1)};
  const Events h23{tradeAt(kHour22 + kHour, 3, 1), tradeAt(kHour22 + 2 * kHour - 1, 4, 1)};
  const Events h00{tradeAt(kHour22 + 2 * kHour, 5, 1)};
  writeSegment(in / "tape.lrvx", h22 + h23 + h00);
  for (const fs::path& from : {in / "tape.lrvx", in})
  {
    const fs::path zero = fresh("zero");
    const auto got = splitAny(from, SplitConfig{.output_dir = zero, .time_interval_ns = 0});
    expectParts(got, zero,
                {{"20231114_220000.lrvx", h22},
                 {"20231114_230000.lrvx", h23},
                 {"20231115_000000.lrvx", h00}});
    const fs::path left_out = fresh("left_out");
    EXPECT_TRUE(splitAny(from, SplitConfig{.output_dir = left_out}).success);
    EXPECT_TRUE(sameFiles(left_out, zero));
  }
}

TEST_F(SegmentOpsOutput, ASplitWithNoEventCountTakesAMillion)
{
  const fs::path in = fresh("in");
  {
    BinaryLogWriter w(oneFile(in / "tape.lrvx", CompressionType::LZ4));
    for (int i = 0; i < 1'000'050; ++i)
    {
      ASSERT_TRUE(w.writeTrade(tradeAt(kHour22 + i, i, 1).trade));
    }
  }
  const auto config = [](const fs::path& out)
  {
    return SplitConfig{.output_dir = out,
                       .mode = SplitMode::ByEventCount,
                       .compression = CompressionType::LZ4};
  };
  const fs::path left_out = fresh("left_out");
  EXPECT_TRUE(SegmentOps::split(in / "tape.lrvx", config(left_out)).success);
  for (const fs::path& from : {in / "tape.lrvx", in})
  {
    const fs::path zero = fresh("zero");
    auto with_zero = config(zero);
    with_zero.events_per_file = 0;
    const auto got = splitAny(from, with_zero);
    EXPECT_TRUE(got.success) << joined(got.errors);
    EXPECT_EQ(got.events_written, 1'000'050u);
    const std::vector<fs::path> parts{zero / "segment_000000.lrvx", zero / "segment_000001.lrvx"};
    ASSERT_EQ(got.output_paths, parts);
    const SegmentHeader first = BinaryLogIterator(parts[0]).header();
    EXPECT_EQ(first.event_count, 1'000'000u);
    EXPECT_EQ(first.last_event_ns, kHour22 + 999'999);
    const SegmentHeader second = BinaryLogIterator(parts[1]).header();
    EXPECT_EQ(second.event_count, 50u);
    EXPECT_EQ(second.first_event_ns, kHour22 + 1'000'000);
    EXPECT_TRUE(sameFiles(left_out, zero));
  }
}

// Four books of 256 KiB make a MiB to the byte, so 1024 of them are the
// default size exactly.
TEST_F(SegmentOpsOutput, ASplitWithNoSizeTakes256MiB)
{
  const fs::path in = fresh("in");
  uint64_t bytes = 0;
  {
    auto writer = oneFile(in / "tape.lrvx", CompressionType::LZ4);
    writer.index_interval = 4;
    BinaryLogWriter w(writer);
    std::vector<BookLevel> levels(16'381, {100'000, 5});
    for (int i = 0; i < 1028; ++i)
    {
      ReplayEvent ev = eventAt(kHour22 + i, 1);
      const size_t asks = i % 4 == 3 ? 1 : 2;
      ev.book_header.bid_count = static_cast<uint16_t>(levels.size() - 2);
      ev.book_header.ask_count = static_cast<uint16_t>(asks);
      ev.book_header.exchange_ts_ns = kHour22 + i;
      const std::span<const BookLevel> all(levels);
      ASSERT_TRUE(w.writeBook(ev.book_header, all.first(levels.size() - 2), all.first(asks)));
      bytes += sizeof(FrameHeader) + sizeof(BookRecordHeader) +
               (levels.size() - 2 + asks) * sizeof(BookLevel);
    }
  }
  ASSERT_EQ(bytes, 257ull << 20);
  const fs::path out = fresh("out");
  const auto got = SegmentOps::split(in / "tape.lrvx",
                                     SplitConfig{.output_dir = out,
                                                 .mode = SplitMode::BySize,
                                                 .bytes_per_file = 0,
                                                 .index_interval = 4,
                                                 .compression = CompressionType::LZ4});
  EXPECT_TRUE(got.success) << joined(got.errors);
  const std::vector<fs::path> parts{out / "segment_000000.lrvx", out / "segment_000001.lrvx"};
  ASSERT_EQ(got.output_paths, parts);
  EXPECT_EQ(BinaryLogIterator(parts[0]).header().event_count, 1024u);
  EXPECT_EQ(BinaryLogIterator(parts[1]).header().event_count, 4u);
}

TEST_F(SegmentOpsOutput, ANegativeIntervalIsAnError)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  const auto before = listing(_dir);
  for (const int64_t interval : {int64_t{-1}, -kHour, std::numeric_limits<int64_t>::min()})
  {
    for (const fs::path& from : {in / "tape.lrvx", in})
    {
      SCOPED_TRACE(std::to_string(interval) + ", " + from.filename().string());
      auto config = splitTo(_dir / "new" / "out", SplitMode::ByTime);
      config.time_interval_ns = interval;
      auto got = splitAny(from, config);
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors,
                  ElementsAre("Split interval is negative: " + std::to_string(interval) + " ns"));
      EXPECT_TRUE(untouched(before, _dir));

      for (const auto& mode : kModes)
      {
        if (mode.mode == SplitMode::ByTime)
        {
          continue;
        }
        SCOPED_TRACE(mode.name);
        const fs::path plain = fresh("plain");
        EXPECT_TRUE(splitAny(from, splitTo(plain, mode.mode)).success);
        const fs::path out = fresh("out");
        config = splitTo(out, mode.mode);
        config.time_interval_ns = interval;
        got = splitAny(from, config);
        EXPECT_TRUE(got.success) << joined(got.errors);
        EXPECT_EQ(got.events_written, 300u);
        EXPECT_TRUE(sameFiles(plain, out));
      }
      fs::remove_all(_dir / "plain");
      fs::remove_all(_dir / "out");
    }
  }
}

TEST_F(SegmentOpsOutput, AnUnknownSplitModeIsAnError)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", trades(300, kHour22, 0));
  const auto before = listing(_dir);
  for (const int mode : {4, 5, 255, -1})
  {
    for (const fs::path& from : {in / "tape.lrvx", in})
    {
      SCOPED_TRACE(std::to_string(mode) + ", " + from.filename().string());
      const auto got = splitAny(from, splitTo(_dir / "new" / "out", static_cast<SplitMode>(mode)));
      expectNoParts(got);
      EXPECT_EQ(got.events_written, 0u);
      EXPECT_THAT(got.errors, ElementsAre("Unknown split mode: " + std::to_string(mode)));
      EXPECT_TRUE(untouched(before, _dir));
    }
  }
}

// ===========================================================================
// Text exports
// ===========================================================================

struct TextFormat
{
  const char* name;
  ExportFormat format;
};

constexpr std::array<TextFormat, 3> kTextFormats{{
    {"csv", ExportFormat::CSV},
    {"json", ExportFormat::JSON},
    {"jsonlines", ExportFormat::JSONLines},
}};

ExportConfig exportTo(const fs::path& out, ExportFormat format)
{
  return ExportConfig{.output_path = out, .format = format};
}

void expectNothingExported(const ExportResult& got)
{
  EXPECT_FALSE(got.success);
  EXPECT_FALSE(got.errors.empty());
  EXPECT_EQ(got.events_exported, 0u);
  EXPECT_EQ(got.bytes_written, 0u);
}

// The text a good export of `events` gives.
std::string textOf(const fs::path& scratch, const Events& events, ExportFormat format)
{
  fs::create_directories(scratch);
  writeSegment(scratch / "tape.lrvx", events);
  const auto got =
      SegmentOps::exportData(scratch / "tape.lrvx", exportTo(scratch / "text", format));
  EXPECT_TRUE(got.success);
  EXPECT_EQ(got.events_exported, events.size());
  std::string text = slurp(scratch / "text");
  EXPECT_EQ(got.bytes_written, text.size());
  fs::remove_all(scratch);
  return text;
}

TEST_F(SegmentOpsOutput, ATextExportOntoItsInputIsRefused)
{
  for (const auto& format : kTextFormats)
  {
    const size_t n = spellings(_dir).size();
    for (size_t i = 0; i <= n; ++i)
    {
      const fs::path root = fresh("root");
      layOutForSpelling(root, CompressionType::None);
      const Spelling s =
          i < n ? spellings(root)[i]
                : Spelling{"a bare file name", root / "real", "tape.lrvx", "tape.lrvx"};
      SCOPED_TRACE(std::string(format.name) + ", " + s.name);
      const auto before = listing(root);
      ExportResult got;
      {
        WorkingDirectory cwd(s.cwd);
        got = SegmentOps::exportData(s.in, exportTo(s.out, format.format));
      }
      expectNothingExported(got);
      const std::string errors = joined(got.errors);
      EXPECT_TRUE(mentions(errors, s.in) || mentions(errors, s.out)) << errors;
      EXPECT_TRUE(untouched(before, root));
    }
  }
}

TEST_F(SegmentOpsOutput, ATextExportOntoItsInputInOtherLetterCase)
{
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    const fs::path dir = fresh("rec");
    writeSegment(dir / "tape.lrvx", tape(1000));
    if (!fs::exists(dir / "TAPE.LRVX"))
    {
      GTEST_SKIP() << "names differing in case are different files here";
    }
    const auto before = listing(dir);
    expectNothingExported(
        SegmentOps::exportData(dir / "tape.lrvx", exportTo(dir / "TAPE.LRVX", format.format)));
    EXPECT_TRUE(untouched(before, dir));
  }
}

TEST_F(SegmentOpsOutput, ATextExportOntoAHardLinkOfItsInputKeepsTheRecording)
{
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    const fs::path dir = fresh("rec");
    writeSegment(dir / "tape.lrvx", tape(1000));
    fs::create_hard_link(dir / "tape.lrvx", dir / "second.lrvx");
    SegmentOps::exportData(dir / "tape.lrvx", exportTo(dir / "second.lrvx", format.format));
    EXPECT_TRUE(holds(dir / "tape.lrvx", printsOf(tape(1000))));
  }
}

TEST_F(SegmentOpsOutput, ATextExportOfADamagedInputWritesNothing)
{
  for (const auto& damage : kDamages)
  {
    if (damage.segment_only)
    {
      continue;
    }
    for (const auto& format : kTextFormats)
    {
      SCOPED_TRACE(std::string(format.name) + ", " + damage.name);
      const fs::path dir = fresh("rec");
      ASSERT_NO_FATAL_FAILURE(writeDamaged(dir / "tape.lrvx", damage));
      spit(dir / "taken.txt", "an older export\n");
      const auto before = listing(dir);
      for (const char* out : {"free.txt", "taken.txt"})
      {
        SCOPED_TRACE(out);
        const auto got =
            SegmentOps::exportData(dir / "tape.lrvx", exportTo(dir / out, format.format));
        expectNothingExported(got);
        EXPECT_TRUE(mentions(joined(got.errors), dir / "tape.lrvx"));
        EXPECT_TRUE(untouched(before, dir));
      }
    }
  }
}

TEST_F(SegmentOpsOutput, ATextExportSkipsAFrameOfAnUnknownType)
{
  Events rest = tape(1000);
  rest.erase(rest.begin() + 500);
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    const std::string wanted = textOf(_dir / "scratch", rest, format.format);
    const fs::path dir = fresh("rec");
    writeSegment(dir / "tape.lrvx", tape(1000));
    makeUnknown(dir / "tape.lrvx", 500);

    const auto one = SegmentOps::exportData(dir / "tape.lrvx", exportTo(_dir / "a", format.format));
    EXPECT_TRUE(one.success) << joined(one.errors);
    EXPECT_EQ(one.events_exported, 999u);
    EXPECT_TRUE(slurp(_dir / "a") == wanted);

    const auto all = SegmentOps::exportDirectory(dir, exportTo(_dir / "b", format.format));
    EXPECT_TRUE(all.success) << joined(all.errors);
    EXPECT_EQ(all.events_exported, 999u);
    EXPECT_TRUE(slurp(_dir / "b") == wanted);
  }
}

TEST_F(SegmentOpsOutput, ATextExportReplacesAnOlderOneAndLeavesNothingElse)
{
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    const std::string wanted = textOf(_dir / "scratch", tape(1000), format.format);
    const fs::path dir = fresh("rec");
    writeSegment(dir / "tape.lrvx", tape(1000));
    spit(dir / "text", std::string(wanted.size() + 1000, 'x'));
    const auto before = listing(dir);

    const auto got = SegmentOps::exportData(dir / "tape.lrvx", exportTo(dir / "text", format.format));
    EXPECT_TRUE(got.success);
    EXPECT_TRUE(got.errors.empty());
    EXPECT_EQ(got.events_exported, 1000u);
    EXPECT_EQ(got.bytes_written, wanted.size());
    EXPECT_EQ(got.output_path, dir / "text");
    EXPECT_TRUE(onlyChanged(before, dir, {"text"}));
    EXPECT_TRUE(slurp(dir / "text") == wanted);
  }
}

// A text export that matches nothing is still a text: the CSV header, or an
// empty JSON array.
TEST_F(SegmentOpsOutput, ATextExportThatMatchesNothing)
{
  writeSegment(_dir / "tape.lrvx", tape(100));
  const std::map<ExportFormat, std::string> wanted{
      {ExportFormat::CSV,
       "type,timestamp_ns,symbol_id,price,qty,side,trade_id,bid_count,ask_count\n"},
      {ExportFormat::JSON, "[\n\n]\n"},
      {ExportFormat::JSONLines, ""}};
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    auto config = exportTo(_dir / "text", format.format);
    config.symbols = {999};
    const auto got = SegmentOps::exportData(_dir / "tape.lrvx", config);
    EXPECT_TRUE(got.success);
    EXPECT_EQ(got.events_exported, 0u);
    EXPECT_EQ(slurpText(_dir / "text"), wanted.at(format.format));
  }
}

TEST_F(SegmentOpsOutput, AnExceptionFromTheExportProgressChangesNothing)
{
  writeSegment(_dir / "tape.lrvx", tape(12'000));
  spit(_dir / "taken.txt", "an older export\n");
  const auto before = listing(_dir);
  for (const auto& format : kTextFormats)
  {
    for (const char* out : {"free.txt", "taken.txt"})
    {
      SCOPED_TRACE(std::string(format.name) + ", to " + out);
      const auto progress = [](uint64_t, uint64_t)
      { throw std::runtime_error("the caller's own"); };
      EXPECT_THROW(
          SegmentOps::exportData(_dir / "tape.lrvx", exportTo(_dir / out, format.format), progress),
          std::runtime_error);
      EXPECT_TRUE(untouched(before, _dir));
      fs::remove(_dir / "free.txt");
      spit(_dir / "taken.txt", "an older export\n");
    }
  }
}

TEST_F(SegmentOpsOutput, ADirectoryAppearsAtTheOutputPathOfATextExport)
{
  writeSegment(_dir / "tape.lrvx", tape(12'000));
  const auto before = listing(_dir);
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    const auto got = SegmentOps::exportData(
        _dir / "tape.lrvx", exportTo(_dir / "text", format.format),
        [&](uint64_t, uint64_t)
        { fs::create_directory(_dir / "text"); });
    expectNothingExported(got);
    EXPECT_THAT(got.errors, ElementsAre("Cannot write output file: " + (_dir / "text").string()));
    EXPECT_TRUE(fs::remove(_dir / "text"));
    EXPECT_TRUE(untouched(before, _dir));
  }
}

TEST_F(SegmentOpsOutput, AnUnfinishedTextExportLeavesTheOlderOneInPlace)
{
  writeSegment(_dir / "tape.lrvx", tape(12'000));
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    spit(_dir / "text", "an older export\n");
    std::vector<std::string> seen;
    std::set<std::string> segments;
    const auto got =
        SegmentOps::exportData(_dir / "tape.lrvx", exportTo(_dir / "text", format.format),
                               [&](uint64_t, uint64_t)
                               {
                                 seen.push_back(slurp(_dir / "text").substr(0, 100));
                                 segments = segmentsIn(_dir);
                               });
    EXPECT_TRUE(got.success);
    EXPECT_EQ(seen, std::vector<std::string>{"an older export\n"});
    EXPECT_EQ(segments, std::set<std::string>{"tape.lrvx"});
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, ATextExportThatCannotBeWrittenLeavesEverythingAsItWas)
{
  for (const int n : {50, kEvents})
  {
    for (const auto& format : kTextFormats)
    {
      const uint64_t whole = textOf(_dir / "scratch", tape(n), format.format).size();
      for (const uint64_t cap : {whole - 1, whole / 2})
      {
        for (const char* out : {"free.txt", "taken.txt"})
        {
          SCOPED_TRACE(std::string(format.name) + ", " + std::to_string(n) + " events, room for " +
                       std::to_string(cap) + " of " + std::to_string(whole) + " bytes, to " + out);
          const fs::path dir = fresh("rec");
          const fs::path in = fresh("in");
          writeSegment(in / "tape.lrvx", tape(n));
          spit(dir / "taken.txt", "an older export\n");
          const auto before = listing(dir);

          ExportResult one;
          ExportResult all;
          bool capped = false;
          {
            FileSizeCap limit(cap);
            capped = limit.set();
            one = SegmentOps::exportData(in / "tape.lrvx", exportTo(dir / out, format.format));
          }
          ASSERT_TRUE(capped);
          EXPECT_FALSE(one.success);
          EXPECT_TRUE(mentions(joined(one.errors), dir / out));
          EXPECT_TRUE(untouched(before, dir));

          fs::remove(dir / "free.txt");
          spit(dir / "taken.txt", "an older export\n");
          {
            FileSizeCap limit(cap);
            capped = limit.set();
            all = SegmentOps::exportDirectory(in, exportTo(dir / out, format.format));
          }
          ASSERT_TRUE(capped);
          EXPECT_FALSE(all.success);
          EXPECT_TRUE(mentions(joined(all.errors), dir / out));
          EXPECT_TRUE(untouched(before, dir));
        }
      }
    }
  }
}

// The disk has room again before the export ends, which does not bring the
// lost text back.
TEST_F(SegmentOpsOutput, ATextExportThatCouldNotWriteForAWhile)
{
  writeSegment(_dir / "tape.lrvx", tape(12'000));
  const auto before = listing(_dir);
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    std::optional<FileSizeCap> limit(100'000);
    const bool capped = limit->set();
    const auto got =
        SegmentOps::exportData(_dir / "tape.lrvx", exportTo(_dir / "text", format.format),
                               [&](uint64_t, uint64_t)
                               { limit.reset(); });
    limit.reset();
    ASSERT_TRUE(capped);
    expectNothingExported(got);
    EXPECT_TRUE(untouched(before, _dir));
  }
}

TEST_F(SegmentOpsOutput, ATextExportThroughALinkKeepsTheLink)
{
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    const std::string wanted = textOf(_dir / "scratch", tape(1000), format.format);
    const fs::path dir = fresh("rec");
    fs::create_directories(dir / "store");
    writeSegment(dir / "tape.lrvx", tape(1000));
    spit(dir / "store" / "text", "an older export\n");
    fs::create_symlink("store/text", dir / "text");
    const auto before = listing(dir);

    const auto got = SegmentOps::exportData(dir / "tape.lrvx", exportTo(dir / "text", format.format));
    EXPECT_TRUE(got.success);
    EXPECT_TRUE(onlyChanged(before, dir, {"store/text"}));
    EXPECT_TRUE(slurp(dir / "store" / "text") == wanted);

    fs::remove(dir / "store" / "text");
    const auto anew = SegmentOps::exportData(dir / "tape.lrvx", exportTo(dir / "text", format.format));
    EXPECT_TRUE(anew.success) << "through a link to no file: " << joined(anew.errors);
    EXPECT_TRUE(onlyChanged(before, dir, {"store/text"}));
    EXPECT_TRUE(slurp(dir / "store" / "text") == wanted);
  }
}

TEST_F(SegmentOpsOutput, ATextExportKeepsThePermissionsOfTheFileItReplaces)
{
  writeSegment(_dir / "tape.lrvx", tape(1000));
  const Umask usual(027);
  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(format.name);
    fs::remove(_dir / "text");
    const auto config = exportTo(_dir / "text", format.format);
    ASSERT_TRUE(SegmentOps::exportData(_dir / "tape.lrvx", config).success);
    EXPECT_EQ(permissionBits(_dir / "text"), 0640);
    for (const mode_t mode : {0200, 0600, 0664})
    {
      ASSERT_EQ(::chmod((_dir / "text").c_str(), mode), 0);
      ASSERT_TRUE(SegmentOps::exportData(_dir / "tape.lrvx", config).success);
      EXPECT_EQ(permissionBits(_dir / "text"), static_cast<int>(mode));
    }
  }
}

TEST_F(SegmentOpsOutput, ATextExportWhereNoFileCanBeCreated)
{
  if (isRoot())
  {
    GTEST_SKIP() << "root may create a file anywhere";
  }
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(300));
  const fs::path dir = fresh("out");
  spit(dir / "taken", "an older export\n");
  spit(dir / "protected", "an older export\n");
  ASSERT_EQ(::chmod((dir / "protected").c_str(), 0444), 0);
  fs::create_symlink("circle", dir / "circle");
  const auto before = listing(dir);
  const auto refused = [&](const fs::path& out)
  {
    for (const auto& format : kTextFormats)
    {
      SCOPED_TRACE(std::string(format.name) + " to " + out.string());
      for (const bool directory : {false, true})
      {
        const auto got = directory
                             ? SegmentOps::exportDirectory(in, exportTo(out, format.format))
                             : SegmentOps::exportData(in / "tape.lrvx", exportTo(out, format.format));
        expectNothingExported(got);
        EXPECT_TRUE(mentions(joined(got.errors), out));
        EXPECT_TRUE(untouched(before, dir));
      }
    }
  };
  refused(dir / "protected");
  refused(dir / "circle");
  refused(dir / "new" / "text");
  const ReadOnlyDirectory closed(dir);
  refused(dir / "free");
  refused(dir / "taken");
}

// An output that is no regular file cannot be replaced: the text goes into it.
TEST_F(SegmentOpsOutput, ATextExportIntoAPipeOrADevice)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(20));
  const fs::path partly = fresh("partly");
  writeSegment(partly / "a.lrvx", tape(20));
  writeGarbage(partly / "b.lrvx");
  ASSERT_EQ(::mkfifo((_dir / "pipe").c_str(), 0600), 0);
  fs::create_symlink("pipe", _dir / "to_pipe");
  // The reading end is open before the export starts, and the text fits the
  // pipe, so neither side waits for the other.
  const int reader = ::open((_dir / "pipe").c_str(), O_RDONLY | O_NONBLOCK);
  ASSERT_GE(reader, 0);
  const auto received = [reader]
  {
    std::string out;
    char chunk[4096];
    for (ssize_t n = 0; (n = ::read(reader, chunk, sizeof(chunk))) > 0;)
    {
      out.append(chunk, static_cast<size_t>(n));
    }
    return out;
  };

  bool pipes_ok = true;
  for (const auto& format : kTextFormats)
  {
    const std::string wanted = textOf(_dir / "scratch", tape(20), format.format);
    ASSERT_LT(wanted.size(), 4096u);
    for (const char* out : {"pipe", "to_pipe"})
    {
      SCOPED_TRACE(std::string(format.name) + " to " + out);
      const auto before = listing(_dir);
      const auto one = SegmentOps::exportData(in / "tape.lrvx", exportTo(_dir / out, format.format));
      EXPECT_TRUE(one.success) << joined(one.errors);
      EXPECT_EQ(one.events_exported, 20u);
      EXPECT_EQ(one.bytes_written, wanted.size());
      EXPECT_EQ(received(), wanted);

      const auto all = SegmentOps::exportDirectory(in, exportTo(_dir / out, format.format));
      EXPECT_TRUE(all.success) << joined(all.errors);
      EXPECT_EQ(all.events_exported, 20u);
      EXPECT_EQ(received(), wanted);

      // What was readable is in the pipe already, and is counted.
      const auto some = SegmentOps::exportDirectory(partly, exportTo(_dir / out, format.format));
      EXPECT_FALSE(some.success);
      EXPECT_THAT(some.errors, ElementsAre("Cannot open: " + (partly / "b.lrvx").string()));
      EXPECT_EQ(some.events_exported, 20u);
      EXPECT_EQ(some.bytes_written, wanted.size());
      EXPECT_EQ(received(), wanted);

      EXPECT_TRUE(untouched(before, _dir));
      pipes_ok = pipes_ok && fs::is_fifo(_dir / "pipe") && fs::is_symlink(_dir / "to_pipe");
    }
  }
  ::close(reader);
  // Not tried on the real device by an export that replaces what it writes to.
  ASSERT_TRUE(pipes_ok);

  for (const auto& format : kTextFormats)
  {
    SCOPED_TRACE(std::string(format.name) + " to /dev/null");
    const auto got = SegmentOps::exportData(in / "tape.lrvx", exportTo("/dev/null", format.format));
    EXPECT_TRUE(got.success) << joined(got.errors);
    EXPECT_EQ(got.events_exported, 20u);
    EXPECT_TRUE(fs::is_character_file("/dev/null"));
  }
}

// As /dev/stdout is after "> file" in a shell.
TEST_F(SegmentOpsOutput, ATextExportIntoADescriptorThatLeadsToAFile)
{
  writeSegment(_dir / "tape.lrvx", tape(20));
  for (const auto& format : kTextFormats)
  {
    const std::string wanted = textOf(_dir / "scratch", tape(20), format.format);
    for (const bool linked : {false, true})
    {
      SCOPED_TRACE(std::string(format.name) + (linked ? " through a link" : ""));
      const int fd = ::open((_dir / "redirected").c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
      ASSERT_GE(fd, 0);
      const fs::path descriptor = "/dev/fd/" + std::to_string(fd);
      fs::remove(_dir / "link");
      fs::create_symlink(descriptor, _dir / "link");
      const auto before = listing(_dir);

      const auto got = SegmentOps::exportData(
          _dir / "tape.lrvx", exportTo(linked ? _dir / "link" : descriptor, format.format));
      EXPECT_TRUE(got.success) << joined(got.errors);
      EXPECT_EQ(got.bytes_written, wanted.size());
      std::string through(wanted.size() + 1, '\0');
      through.resize(static_cast<size_t>(::pread(fd, through.data(), through.size(), 0)));
      ::close(fd);
      EXPECT_EQ(through, wanted);
      EXPECT_TRUE(onlyChanged(before, _dir, {"redirected"}));
    }
  }
}
#endif

// ===========================================================================
// exportData in every format
// ===========================================================================

constexpr std::array<TextFormat, 4> kAllFormats{{
    {"csv", ExportFormat::CSV},
    {"json", ExportFormat::JSON},
    {"jsonlines", ExportFormat::JSONLines},
    {"binary", ExportFormat::Binary},
}};

::testing::AssertionResult sameExport(const fs::path& expected, const fs::path& actual,
                                      ExportFormat format)
{
  if (format == ExportFormat::Binary)
  {
    return holds(actual, contentsOf(expected).events);
  }
  const std::string want = slurp(expected);
  const std::string got = slurp(actual);
  if (want == got)
  {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << actual << " holds other text (" << got.size() << " bytes, expected " << want.size()
         << ")";
}

TEST_F(SegmentOpsOutput, AnExportOfAnInputThatCannotBeOpenedSaysWhich)
{
  writeGarbage(_dir / "garbage.lrvx");
  spit(_dir / "taken", "an older export\n");
  const auto before = listing(_dir);
  for (const auto& format : kAllFormats)
  {
    for (const char* in : {"missing.lrvx", "garbage.lrvx"})
    {
      for (const char* out : {"free", "taken"})
      {
        SCOPED_TRACE(std::string(format.name) + " of " + in + " to " + out);
        const auto got = SegmentOps::exportData(_dir / in, exportTo(_dir / out, format.format));
        expectNothingExported(got);
        EXPECT_THAT(got.errors, ElementsAre("Cannot open input file: " + (_dir / in).string()));
        EXPECT_EQ(got.output_path, _dir / out);
        EXPECT_TRUE(untouched(before, _dir));
      }
    }
  }
}

// ===========================================================================
// exportDirectory
// ===========================================================================

TEST_F(SegmentOpsOutput, ATextExportOfADirectoryOntoOneOfItsSegmentsIsRefused)
{
  for (const auto& format : kTextFormats)
  {
    const size_t n = spellings(_dir).size();
    for (size_t i = 0; i < n; ++i)
    {
      const fs::path root = fresh("root");
      layOutForSpelling(root, CompressionType::None);
      writeSegment(root / "real" / "another.lrvx", tape(100));
      const Spelling s = spellings(root)[i];
      SCOPED_TRACE(std::string(format.name) + ", " + s.name);
      const auto before = listing(root);
      ExportResult got;
      {
        WorkingDirectory cwd(s.cwd);
        got = SegmentOps::exportDirectory(root / "real", exportTo(s.out, format.format));
      }
      expectNothingExported(got);
      const std::string errors = joined(got.errors);
      EXPECT_TRUE(mentions(errors, root / "real" / "tape.lrvx") || mentions(errors, s.out))
          << errors;
      EXPECT_TRUE(untouched(before, root));
    }
  }
}

TEST_F(SegmentOpsOutput, ABinaryExportOfADirectoryOntoOneOfItsSegments)
{
  for (const char* out : {"a.lrvx", "b.lrvx"})
  {
    SCOPED_TRACE(out);
    const fs::path in = fresh("in");
    writeSegment(in / "a.lrvx", tape(3000));
    writeSegment(in / "b.lrvx", tape(3000, kBase + 3000 * kStep, kStep, 3000));
    const auto before = listing(in);

    const auto got = SegmentOps::exportDirectory(in, exportTo(in / out, ExportFormat::Binary));
    EXPECT_TRUE(got.success) << joined(got.errors);
    EXPECT_TRUE(got.errors.empty());
    EXPECT_EQ(got.events_exported, 6000u);
    EXPECT_EQ(got.bytes_written, fs::file_size(in / out));
    EXPECT_EQ(got.output_path, in / out);
    EXPECT_TRUE(onlyChanged(before, in, {out}));
    EXPECT_TRUE(holds(in / out, printsOf(tape(6000))));
  }
}

TEST_F(SegmentOpsOutput, AnExportOfADirectoryWithBadSegments)
{
  for (const auto& bad : badInputs())
  {
    if (bad.name == "a missing file")
    {
      continue;
    }
    for (const auto& format : kAllFormats)
    {
      if (bad.name == "a frame of an unknown type" && format.format != ExportFormat::Binary)
      {
        continue;
      }
      SCOPED_TRACE(std::string(format.name) + ", " + bad.name);
      const Events first = tape(1000, kBase - 10'000 * kStep);
      const Events last = tape(1000, kBase + 10'000 * kStep);
      const fs::path in = fresh("in");
      writeSegment(in / "a.lrvx", first);
      ASSERT_NO_FATAL_FAILURE(bad.make(in / "bad.lrvx"));
      writeSegment(in / "c.lrvx", last);

      // What can be read of it, as segments with nothing wrong.
      const fs::path clean = fresh("clean");
      writeSegment(clean / "a.lrvx", first);
      if (bad.opens)
      {
        Events readable;
        BinaryLogIterator iter(in / "bad.lrvx");
        ReplayEvent ev;
        while (iter.next(ev))
        {
          readable.push_back(ev);
        }
        writeSegment(clean / "bad.lrvx", readable);
      }
      writeSegment(clean / "c.lrvx", last);
      const auto wanted =
          SegmentOps::exportDirectory(clean, exportTo(_dir / "wanted", format.format));
      ASSERT_TRUE(wanted.success);

      const fs::path out = fresh("out");
      auto got = SegmentOps::exportDirectory(in, exportTo(out / "all", format.format));
      EXPECT_FALSE(got.success);
      EXPECT_TRUE(mentions(joined(got.errors), in / "bad.lrvx"));
      if (!bad.opens)
      {
        EXPECT_THAT(got.errors, Contains("Cannot open: " + (in / "bad.lrvx").string()));
      }
      EXPECT_EQ(got.events_exported, wanted.events_exported);
      EXPECT_EQ(got.bytes_written, wanted.bytes_written);
      EXPECT_TRUE(sameExport(_dir / "wanted", out / "all", format.format));
      EXPECT_EQ(listing(out).size(), 1u);

      spit(out / "all", "an older export\n");
      const auto before = listing(out);
      got = SegmentOps::exportDirectory(in, exportTo(out / "all", format.format));
      expectNothingExported(got);
      EXPECT_EQ(got.output_path, out / "all");
      EXPECT_TRUE(mentions(joined(got.errors), in / "bad.lrvx"));
      EXPECT_TRUE(mentions(joined(got.errors), out / "all"));
      EXPECT_TRUE(untouched(before, out));
    }
  }
}

TEST_F(SegmentOpsOutput, AnExportOfADirectoryUnderABareFileName)
{
  writeSegment(_dir / "a.lrvx", tape(1000));
  writeSegment(_dir / "b.lrvx", tape(1000, kBase + 1000 * kStep, kStep, 1000));
  for (const auto& format : kAllFormats)
  {
    SCOPED_TRACE(format.name);
    const auto wanted = SegmentOps::exportDirectory(_dir, exportTo(_dir / "wanted", format.format));
    ASSERT_TRUE(wanted.success);
    const auto before = listing(_dir);
    WorkingDirectory cwd(_dir);
    const auto got = SegmentOps::exportDirectory(".", exportTo("all", format.format));
    EXPECT_TRUE(got.success) << joined(got.errors);
    EXPECT_EQ(got.events_exported, 2000u);
    EXPECT_TRUE(onlyChanged(before, _dir, {"all"}));
    EXPECT_TRUE(sameExport(_dir / "wanted", _dir / "all", format.format));
  }
}

TEST_F(SegmentOpsOutput, AnExportOfADirectoryReplacesAnOlderOneAndLeavesNothingElse)
{
  const fs::path in = fresh("in");
  writeSegment(in / "a.lrvx", tape(1000));
  writeSegment(in / "b.lrvx", tape(1000, kBase + 1000 * kStep, kStep, 1000), CompressionType::LZ4);
  const auto inputs = listing(in);
  for (const auto& format : kAllFormats)
  {
    SCOPED_TRACE(format.name);
    const fs::path one = fresh("one");
    writeSegment(one / "tape.lrvx", tape(2000));
    ASSERT_TRUE(
        SegmentOps::exportDirectory(one, exportTo(_dir / "wanted", format.format)).success);

    const fs::path out = fresh("out");
    spit(out / "all", std::string(1 << 20, 'x'));
    const auto got = SegmentOps::exportDirectory(in, exportTo(out / "all", format.format));
    EXPECT_TRUE(got.success);
    EXPECT_TRUE(got.errors.empty());
    EXPECT_EQ(got.events_exported, 2000u);
    EXPECT_EQ(got.output_path, out / "all");
    EXPECT_TRUE(sameExport(_dir / "wanted", out / "all", format.format));
    EXPECT_EQ(listing(out).size(), 1u);
    EXPECT_TRUE(untouched(inputs, in));
  }
}

TEST_F(SegmentOpsOutput, AnExportOfADirectoryWithNothingToRead)
{
  for (const auto& set : nothingToRead())
  {
    const fs::path in = fresh("in");
    ASSERT_NO_FATAL_FAILURE(set.make(in));
    const fs::path dir = fresh("out");
    spit(dir / "taken", "an older export\n");
    const auto before = listing(_dir);
    for (const auto& format : kAllFormats)
    {
      SCOPED_TRACE(std::string(set.name) + ", " + format.name);
      auto errors = set.errorsIn(in);
      // A text export starts its file at the first input that opens, so there
      // is one to put at a free path, if only with a header.
      if (!set.one_opens || format.format == ExportFormat::Binary)
      {
        const auto got = SegmentOps::exportDirectory(in, exportTo(dir / "free", format.format));
        expectNothingExported(got);
        EXPECT_THAT(got.errors, ElementsAreArray(errors));
        EXPECT_EQ(got.output_path, dir / "free");
        EXPECT_TRUE(untouched(before, _dir));
      }

      errors.push_back(leftAsItWas(dir / "taken"));
      const auto got = SegmentOps::exportDirectory(in, exportTo(dir / "taken", format.format));
      expectNothingExported(got);
      EXPECT_THAT(got.errors, ElementsAreArray(errors));
      EXPECT_EQ(got.output_path, dir / "taken");
      EXPECT_TRUE(untouched(before, _dir));

      // The export of one segment has nothing to choose between.
      const auto one =
          SegmentOps::exportData(in / "a.lrvx", exportTo(dir / "taken", format.format));
      expectNothingExported(one);
      EXPECT_THAT(one.errors, ElementsAre(HasSubstr((in / "a.lrvx").string())));
      EXPECT_FALSE(mentions(joined(one.errors), dir / "taken"));
      EXPECT_TRUE(untouched(before, _dir));
    }
  }
}

TEST_F(SegmentOpsOutput, AnUnknownExportFormatIsAnError)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(300));
  spit(_dir / "older", "kept");
  const auto before = listing(_dir);
  for (const int format : {4, 5, 255, -1})
  {
    for (const fs::path& out : {_dir / "older", _dir / "free", _dir / "new" / "out"})
    {
      for (const bool directory : {false, true})
      {
        SCOPED_TRACE(std::to_string(format) + " to " + out.filename().string() +
                     (directory ? ", a directory" : ""));
        const auto config = exportTo(out, static_cast<ExportFormat>(format));
        const auto got = directory ? SegmentOps::exportDirectory(in, config)
                                   : SegmentOps::exportData(in / "tape.lrvx", config);
        expectNothingExported(got);
        EXPECT_THAT(got.errors, ElementsAre("Unknown export format: " + std::to_string(format)));
        EXPECT_TRUE(untouched(before, _dir));
      }
    }
  }
}

#ifndef _WIN32
TEST_F(SegmentOpsOutput, AnExportWithALongName)
{
  const fs::path in = fresh("in");
  writeSegment(in / "tape.lrvx", tape(1000));
  for (const auto& format : kAllFormats)
  {
    for (const bool directory : {false, true})
    {
      const auto run = [&](const fs::path& out)
      {
        const auto config = exportTo(out, format.format);
        return directory ? SegmentOps::exportDirectory(in, config)
                         : SegmentOps::exportData(in / "tape.lrvx", config);
      };
      const auto wanted = run(_dir / "wanted");
      ASSERT_TRUE(wanted.success);
      for (const size_t bytes : kLongNames)
      {
        const std::string name = nameOfLength(bytes);
        const fs::path out = fresh("out");
        for (const bool taken : {false, true})
        {
          SCOPED_TRACE(std::string(format.name) + (directory ? " of a directory, " : ", ") +
                       std::to_string(bytes) + " bytes" + (taken ? ", over an older one" : ""));
          if (taken)
          {
            spit(out / name, "an older export\n");
          }
          const auto got = run(out / name);
          EXPECT_TRUE(got.success) << joined(got.errors);
          EXPECT_EQ(got.events_exported, 1000u);
          EXPECT_EQ(got.bytes_written, wanted.bytes_written);
          EXPECT_TRUE(sameExport(_dir / "wanted", out / name, format.format));
          EXPECT_EQ(listing(out).size(), 1u);
        }

        const auto before = listing(out);
        const auto got = run(out / nameOfLength(256));
        expectNothingExported(got);
        EXPECT_TRUE(mentions(joined(got.errors), out / nameOfLength(256)));
        EXPECT_TRUE(untouched(before, out));
      }
    }
  }
}
#endif

// ===========================================================================
// a directory without a segment
// ===========================================================================

TEST_F(SegmentOpsOutput, ADirectoryThatIsNotThereOrHasNoSegments)
{
  fs::create_directories(_dir / "no segments");
  std::ofstream(_dir / "no segments" / "notes.txt") << "monday";
  const auto before = listing(_dir);

  for (const fs::path& input : {_dir / "missing", _dir / "no segments"})
  {
    SCOPED_TRACE(input.filename().string());
    MergeResult merged;
    ASSERT_NO_THROW(merged = SegmentOps::mergeDirectory(
                        input, MergeConfig{.output_dir = _dir / "out", .output_name = "all"}));
    EXPECT_FALSE(merged.success);
    EXPECT_THAT(merged.errors, ElementsAre("No input files specified"));
    EXPECT_EQ(merged.events_written, 0u);
    EXPECT_TRUE(untouched(before, _dir));

    for (const auto& format : kAllFormats)
    {
      SCOPED_TRACE(format.name);
      ExportResult exported;
      ASSERT_NO_THROW(exported = SegmentOps::exportDirectory(
                          input, exportTo(_dir / "out" / "tape", format.format)));
      expectNothingExported(exported);
      EXPECT_THAT(exported.errors, ElementsAre("No segment files found in directory"));
      EXPECT_TRUE(untouched(before, _dir));
    }

    for (const auto& mode : kModes)
    {
      SCOPED_TRACE(mode.name);
      SplitResult split;
      ASSERT_NO_THROW(split = SegmentOps::splitDirectory(input, splitTo(_dir / "out", mode.mode)));
      EXPECT_FALSE(split.success);
      EXPECT_THAT(split.errors, ElementsAre("No segment files found in directory"));
      EXPECT_EQ(split.segments_created, 0u);
      EXPECT_EQ(split.events_written, 0u);
      EXPECT_TRUE(split.output_paths.empty());
      EXPECT_TRUE(untouched(before, _dir));
    }
  }
}

}  // namespace
