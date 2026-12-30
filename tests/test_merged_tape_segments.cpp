// tests/test_merged_tape_segments.cpp
//
// MergedTapeReader over tapes of several segments. The segments of one tape
// come out as one stream by (time, file name, place in the segment), the order
// BinaryLogReader::forEach and readTrades give. A tape of Sorted segments needs
// no reorder window for that, however long they overlap. A tape with a segment
// that is not Sorted, such as one still being written, goes through
// reorder_window_ns as a whole, and an event later than that is refused.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/replay/aggregator.h"
#include "support/recordings.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <cerrno>

#include <fcntl.h>
#include <sys/resource.h>
#endif

using namespace lrvx::replay;
using namespace lrvx::test_segments;

namespace
{

const int64_t kWindow = MergedTapeReaderConfig{}.reorder_window_ns;
constexpr uint32_t kSymbolsPerTape = 3;
constexpr uint16_t kBlock = 4;  // events in a compressed block

// ---- what the reader delivers ----------------------------------------------

struct Delivered
{
  uint32_t tape;
  int64_t at;
  std::string record;
  bool operator==(const Delivered&) const = default;
};

using Stream = std::vector<Delivered>;

Delivered deliveredAs(uint32_t tape, const ReplayEvent& ev)
{
  return {tape, ev.timestamp_ns, printOf(ev)};
}

std::string placeOf(const Stream& stream, size_t i)
{
  if (i >= stream.size())
  {
    return "nothing";
  }
  return "a record of type " + std::to_string(stream[i].record.front()) + " of tape " +
         std::to_string(stream[i].tape) + " at base + " + std::to_string(stream[i].at - kBase) +
         "ns";
}

::testing::AssertionResult same(const Stream& expected, const Stream& actual)
{
  const size_t common = std::min(expected.size(), actual.size());
  size_t i = 0;
  while (i < common && expected[i] == actual[i])
  {
    ++i;
  }
  if (i == expected.size() && i == actual.size())
  {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure()
         << "expected " << expected.size() << " events, got " << actual.size() << "; number " << i
         << " must be " << placeOf(expected, i) << " and is " << placeOf(actual, i);
}

// run() and the IMultiSegmentReader do not say which tape an event is from.
Stream withoutTapes(Stream stream)
{
  for (auto& event : stream)
  {
    event.tape = 0;
  }
  return stream;
}

Stream streamed(const MergedTapeReaderConfig& config)
{
  Stream out;
  MergedTapeReader reader(config);
  EXPECT_TRUE(reader.streamEvents(
      [&](uint32_t tape, const ReplayEvent& ev)
      {
        out.push_back(deliveredAs(tape, ev));
        return true;
      }));
  return out;
}

class Collector : public IAggregator
{
 public:
  explicit Collector(std::function<void()> onFirst = nullptr) : _onFirst(std::move(onFirst)) {}

  void reset() override { events.clear(); }
  void onEvent(const ReplayEvent& ev) override
  {
    if (events.empty() && _onFirst)
    {
      _onFirst();
    }
    events.push_back(deliveredAs(0, ev));
  }
  void finalize() override { ++finalized; }
  std::unique_ptr<IAggregator> cloneEmpty() const override { return std::make_unique<Collector>(); }
  void merge(const IAggregator&) override { ADD_FAILURE() << "one pass has nothing to merge"; }

  Stream events;
  int finalized{0};

 private:
  std::function<void()> _onFirst;
};

Stream aggregated(const MergedTapeReaderConfig& config)
{
  Collector collector;
  IAggregator* const panel[] = {&collector};
  EXPECT_TRUE(MergedTapeReader(config).run(panel));
  EXPECT_EQ(collector.finalized, 1);
  return std::move(collector.events);
}

Stream adapted(const MergedTapeReaderConfig& config)
{
  Stream out;
  MergedTapeReader reader(config);
  const uint64_t count = reader.asMultiSegmentReader()->forEach(
      [&](const ReplayEvent& ev)
      {
        out.push_back(deliveredAs(0, ev));
        return true;
      });
  EXPECT_EQ(count, out.size());
  return out;
}

void expectRead(const MergedTapeReaderConfig& config, const Stream& expected)
{
  EXPECT_TRUE(same(expected, streamed(config))) << "streamEvents";
  EXPECT_TRUE(same(withoutTapes(expected), aggregated(config))) << "run";
  EXPECT_TRUE(same(withoutTapes(expected), adapted(config))) << "asMultiSegmentReader";
}

// A tape that needs no window reads the same with a window of zero, which
// takes no late event at all.
void expectReadInAnyWindow(MergedTapeReaderConfig config, const Stream& expected)
{
  for (const int64_t window : {kWindow, int64_t{0}})
  {
    SCOPED_TRACE("reorder_window_ns " + std::to_string(window));
    config.reorder_window_ns = window;
    expectRead(config, expected);
  }
}

// ---- what it must deliver --------------------------------------------------

// The tapes of a test name different symbols, three each, so an id in the
// merged stream says which tape and which symbol of it is meant.
uint32_t globalId(size_t tape, uint32_t local)
{
  return static_cast<uint32_t>(tape) * kSymbolsPerTape + local;
}

using Keep = std::function<bool(const ReplayEvent&)>;

Events recordsOf(const fs::path& segment)
{
  Events out;
  BinaryLogIterator iter(segment);
  EXPECT_TRUE(iter.isValid()) << segment;
  ReplayEvent ev;
  while (iter.next(ev))
  {
    out.push_back(ev);
  }
  return out;
}

struct Placed
{
  uint32_t tape;
  ReplayEvent event;
};

// Reads one file after another in the order of their names and sorts by time.
std::vector<Placed> eventsInOrder(const std::vector<fs::path>& tapes, const Keep& keep = nullptr)
{
  std::vector<Placed> out;
  for (size_t tape = 0; tape < tapes.size(); ++tape)
  {
    for (const auto& name : segmentsIn(tapes[tape]))
    {
      for (ReplayEvent& ev : recordsOf(tapes[tape] / name))
      {
        ev.setSymbolId(globalId(tape, ev.symbolId()));
        if (!keep || keep(ev))
        {
          out.push_back({static_cast<uint32_t>(tape), std::move(ev)});
        }
      }
    }
  }
  std::ranges::stable_sort(out, {}, [](const Placed& p)
                           { return p.event.timestamp_ns; });
  return out;
}

Stream inOrder(const std::vector<fs::path>& tapes, const Keep& keep = nullptr)
{
  Stream out;
  for (const Placed& placed : eventsInOrder(tapes, keep))
  {
    out.push_back(deliveredAs(placed.tape, placed.event));
  }
  return out;
}

Stream byBinaryLogReader(const fs::path& dir, std::optional<int64_t> from = std::nullopt,
                         std::optional<int64_t> to = std::nullopt)
{
  Stream out;
  BinaryLogReader reader(ReaderConfig{.data_dir = dir, .from_ns = from, .to_ns = to});
  EXPECT_TRUE(reader.forEach(
      [&](const ReplayEvent& ev)
      {
        out.push_back(deliveredAs(0, ev));
        return true;
      }));
  return out;
}

// ---- the tapes -------------------------------------------------------------

enum class Packing
{
  Plain,
  Lz4,
  Mixed,
};

const char* nameOf(Packing packing)
{
  return packing == Packing::Plain ? "Plain" : packing == Packing::Lz4 ? "Lz4"
                                                                       : "Mixed";
}

void write(const fs::path& segment, const Events& events, CompressionType compression,
           uint16_t block = kBlock)
{
  WriterConfig config = oneFile(segment, compression);
  config.index_interval = block;
  BinaryLogWriter writer(config);
  for (const auto& ev : events)
  {
    ASSERT_TRUE(writeEvent(writer, ev));
  }
  writer.close();
}

bool isSorted(const fs::path& segment) { return headerIn(slurp(segment)).isSorted(); }

// Leaves the header a collector that was killed leaves.
void unfinish(const fs::path& segment)
{
  std::string bytes = slurp(segment);
  SegmentHeader header = headerIn(bytes);
  header.flags &= static_cast<uint8_t>(~SegmentFlags::Sorted);
  header.first_event_ns = 0;
  header.last_event_ns = 0;
  header.event_count = 0;
  std::memcpy(bytes.data(), &header, sizeof(header));
  spit(segment, bytes);
}

// Events at the seconds given, numbered from `first`.
Events atSeconds(const std::vector<int64_t>& seconds, int first)
{
  Events out;
  for (const int64_t second : seconds)
  {
    out.push_back(eventAt(kBase + second * kSec, first++));
  }
  return out;
}

// One event a second in [from, to].
Events everySecond(int64_t from, int64_t to, int first)
{
  return tape(static_cast<int>(to - from + 1), kBase + from * kSec, kSec, first);
}

// The same with the first and the last of every seven events in each other's
// place: out of order from one block to the next too, and at most 6 s late.
Events jumbled(int64_t from, int64_t to, int first)
{
  std::vector<int64_t> seconds(static_cast<size_t>(to - from + 1));
  std::iota(seconds.begin(), seconds.end(), from);
  for (size_t i = 0; i + 6 < seconds.size(); i += 7)
  {
    std::swap(seconds[i], seconds[i + 6]);
  }
  return atSeconds(seconds, first);
}

class MergedTapeSegments : public SegmentFilesTest
{
 protected:
  // An empty tape directory whose metadata.json names the symbols 1 to 3.
  fs::path newTape(const std::string& name) const
  {
    const fs::path dir = fresh(name);
    std::vector<SymbolInfo> symbols;
    for (uint32_t id = 1; id <= kSymbolsPerTape; ++id)
    {
      symbols.push_back({id, name + std::to_string(id), "", "USDT", 2, 4});
    }
    EXPECT_TRUE(bybitPerpetual(symbols).save(metadataOf(dir)));
    return dir;
  }
};

class MergedTapeSegmentsPacked : public MergedTapeSegments,
                                 public ::testing::WithParamInterface<Packing>
{
 protected:
  void add(const fs::path& dir, const std::string& name, const Events& events)
  {
    const bool lz4 =
        GetParam() == Packing::Lz4 || (GetParam() == Packing::Mixed && _written % 2 == 1);
    ++_written;
    write(dir / (name + ".lrvx"), events, lz4 ? CompressionType::LZ4 : CompressionType::None);
  }

  void addSorted(const fs::path& dir, const std::string& name, const Events& events)
  {
    add(dir, name, events);
    ASSERT_TRUE(isSorted(dir / (name + ".lrvx")));
  }

  void addUnsorted(const fs::path& dir, const std::string& name, const Events& events)
  {
    add(dir, name, events);
    ASSERT_FALSE(isSorted(dir / (name + ".lrvx")));
  }

  // The bytes of a segment that its writer has not closed.
  std::string stillOpen(const Events& events) const
  {
    const fs::path segment = fresh("live") / "live.lrvx";
    WriterConfig config = oneFile(segment, GetParam() == Packing::Plain ? CompressionType::None
                                                                        : CompressionType::LZ4);
    config.index_interval = kBlock;
    BinaryLogWriter live(config);
    for (const auto& ev : events)
    {
      EXPECT_TRUE(writeEvent(live, ev));
    }
    live.flush();
    std::ifstream in(segment, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }

  static void put(const fs::path& segment, std::string_view bytes)
  {
    std::ofstream out(segment, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    EXPECT_TRUE(out.flush());
  }

 private:
  int _written{0};
};

INSTANTIATE_TEST_SUITE_P(Packings, MergedTapeSegmentsPacked,
                         ::testing::Values(Packing::Plain, Packing::Lz4, Packing::Mixed),
                         [](const auto& info)
                         { return std::string(nameOf(info.param)); });

// ---- tapes of Sorted segments ----------------------------------------------

TEST_P(MergedTapeSegmentsPacked, OverlappingSegmentsComeOutByTime)
{
  for (const int count : {2, 3, 8})
  {
    SCOPED_TRACE(std::to_string(count) + " segments");
    const fs::path dir = newTape("tape");
    for (int k = 0; k < count; ++k)
    {
      addSorted(dir, std::string(1, static_cast<char>('a' + k)),
                tape(60, kBase + k * 7'300'000'000, kSec, 100 * k));
    }

    const Stream expected = inOrder({dir});
    ASSERT_EQ(expected.size(), 60u * count);
    EXPECT_TRUE(same(expected, byBinaryLogReader(dir)));
    expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
  }
}

TEST_P(MergedTapeSegmentsPacked, ImportsHoursApartInWriteOrderAreMerged)
{
  // The trades of a day, then its book, as two imports leave them.
  const fs::path dir = newTape("tape");
  addSorted(dir, "a", tape(24, kBase, kHour, 0));
  addSorted(dir, "b", tape(48, kBase + kHour / 4, kHour / 2, 100));

  const Stream expected = inOrder({dir});
  ASSERT_EQ(expected.size(), 72u);
  expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
}

TEST_P(MergedTapeSegmentsPacked, EqualTimesFollowTheNamesOfTheFiles)
{
  // The later a file is by name, the earlier it starts, and a time repeats
  // for longer than a block.
  const fs::path dir = newTape("tape");
  const std::vector<int64_t> ties{3, 3, 3, 3, 3, 3, 4, 4, 5, 5, 5, 5, 5, 6};
  addSorted(dir, "a", atSeconds(ties, 0));
  addSorted(dir, "b", atSeconds({2}, 100) + atSeconds(ties, 101));
  addSorted(dir, "c", atSeconds({1, 2}, 200) + atSeconds(ties, 202));

  const Stream expected = inOrder({dir});
  EXPECT_TRUE(same(expected, byBinaryLogReader(dir)));
  expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
}

TEST_P(MergedTapeSegmentsPacked, NestedSegmentsInAnyOrderOfNames)
{
  const std::vector<Events> nested{everySecond(0, 100, 0), everySecond(30, 70, 200),
                                   everySecond(45, 50, 300), atSeconds({47}, 400)};
  std::string names = "abcd";
  do
  {
    SCOPED_TRACE("from the outermost in: " + names);
    const fs::path dir = newTape("tape");
    for (size_t i = 0; i < nested.size(); ++i)
    {
      addSorted(dir, std::string(1, names[i]), nested[i]);
    }

    const Stream expected = inOrder({dir});
    ASSERT_EQ(expected.size(), 101u + 41u + 6u + 1u);
    expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
  } while (std::next_permutation(names.begin(), names.end()));
}

TEST_P(MergedTapeSegmentsPacked, SegmentsWrittenFromTheLastDayToTheFirst)
{
  // Each ends at the time the next one in time starts at: there the file
  // written first goes first, though it holds the later day.
  const fs::path dir = newTape("tape");
  for (int day = 3; day >= 0; --day)
  {
    addSorted(dir, "import" + std::to_string(3 - day),
              tape(25, kBase + day * 24 * kHour, kHour, 100 * day));
  }

  const Stream expected = inOrder({dir});
  EXPECT_TRUE(same(expected, byBinaryLogReader(dir)));
  expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
}

TEST_P(MergedTapeSegmentsPacked, EmptySegmentsDoNotSplitTheMerge)
{
  const fs::path dir = newTape("tape");
  writeEventlessSegment(dir / "a.lrvx");
  addSorted(dir, "b", everySecond(20, 60, 0));
  writeEventlessSegment(dir / "c.lrvx");
  writeEventlessSegment(dir / "d.lrvx");
  addSorted(dir, "e", everySecond(0, 40, 100));
  writeEventlessSegment(dir / "f.lrvx");

  const Stream expected = inOrder({dir});
  ASSERT_EQ(expected.size(), 82u);
  expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
}

TEST_F(MergedTapeSegments, ATapeOfEmptySegmentsIsRead)
{
  const fs::path empty = newTape("empty");
  writeEventlessSegment(empty / "a.lrvx");
  writeEventlessSegment(empty / "b.lrvx");
  const fs::path other = newTape("other");
  write(other / "a.lrvx", everySecond(0, 5, 0), CompressionType::None);

  expectReadInAnyWindow({.tape_dirs = {empty}}, {});
  expectReadInAnyWindow({.tape_dirs = {empty, other}}, inOrder({empty, other}));
}

// ---- tapes with a segment that is not Sorted -------------------------------

TEST_P(MergedTapeSegmentsPacked, AnUnsortedSegmentBetweenTwoRuns)
{
  // Both runs hold overlapping segments, the earlier one with the later name,
  // and reach into the times of the unsorted one.
  const fs::path dir = newTape("tape");
  addSorted(dir, "a", everySecond(20, 60, 0));
  addSorted(dir, "b", everySecond(0, 40, 100));
  addUnsorted(dir, "m", jumbled(55, 75, 200));
  addSorted(dir, "x", everySecond(80, 120, 300));
  addSorted(dir, "y", everySecond(70, 110, 400));

  const Stream expected = inOrder({dir});
  ASSERT_EQ(expected.size(), 4u * 41 + 21);
  expectRead({.tape_dirs = {dir}}, expected);
}

TEST_P(MergedTapeSegmentsPacked, ASegmentStillBeingWrittenComesAfterMergedImports)
{
  // The imports overlap by hours; the window is only for what the live segment
  // holds.
  const fs::path dir = newTape("tape");
  addSorted(dir, "a", tape(181, kBase, 60 * kSec, 0));
  addSorted(dir, "b", tape(61, kBase + kHour, 60 * kSec, 200));

  WriterConfig config = oneFile(dir / "live.lrvx", GetParam() == Packing::Plain
                                                       ? CompressionType::None
                                                       : CompressionType::LZ4);
  config.index_interval = kBlock;
  BinaryLogWriter live(config);
  for (const auto& ev : jumbled(3 * 3600 - 2, 3 * 3600 + 60, 300))
  {
    ASSERT_TRUE(writeEvent(live, ev));
  }
  live.flush();

  const Stream expected = inOrder({dir});
  ASSERT_GT(expected.size(), 181u + 61u + 50u);
  expectRead({.tape_dirs = {dir}}, expected);
}

TEST_P(MergedTapeSegmentsPacked, ASegmentWithNoEventsWhenTheReadStartsIsLeftOut)
{
  // A writer puts events into the segment while the tape is read: between two
  // imports by name, and after the last one. They are out of order and go back
  // behind the import before them.
  struct Case
  {
    std::string name;
    int64_t from;
    bool unsorted;  // the tape goes through the window
    bool by_run;
  };
  for (const Case& c : {Case{"m", 55, false, false}, Case{"m", 55, false, true},
                        Case{"m", 55, true, false}, Case{"m", 55, true, true},
                        Case{"z", 95, false, false}, Case{"z", 95, false, true},
                        Case{"z", 95, true, false}, Case{"z", 95, true, true}})
  {
    SCOPED_TRACE(c.name + (c.unsorted ? ", unsorted" : ", sorted") +
                 (c.by_run ? ", run" : ", streamEvents"));
    const fs::path dir = newTape("tape");
    add(dir, "a", c.unsorted ? jumbled(0, 40, 0) : everySecond(0, 40, 0));
    addSorted(dir, "b", everySecond(35, 60, 100));
    addSorted(dir, "y", everySecond(80, 100, 200));
    const Stream imports = inOrder({dir});
    ASSERT_EQ(imports.size(), 41u + 26u + 21u);

    // Only the header is in the file yet.
    const std::string written = stillOpen(jumbled(c.from, c.from + 20, 300));
    SegmentHeader header;
    ASSERT_GT(written.size(), sizeof(header));
    std::memcpy(&header, written.data(), sizeof(header));
    header.event_count = 0;
    header.first_event_ns = 0;
    header.last_event_ns = 0;
    const fs::path segment = dir / (c.name + ".lrvx");
    put(segment, {reinterpret_cast<const char*>(&header), sizeof(header)});
    const std::vector<SegmentInfo> found =
        BinaryLogReader(ReaderConfig{.data_dir = dir}).segments();
    ASSERT_EQ(std::ranges::count(found, segment, &SegmentInfo::path), 1);
    ASSERT_EQ(std::ranges::find(found, segment, &SegmentInfo::path)->event_count, 0u);
    const auto addEvents = [&]
    { put(segment, written); };

    MergedTapeReader reader(MergedTapeReaderConfig{
        .tape_dirs = {dir}, .reorder_window_ns = c.unsorted ? kWindow : int64_t{0}});
    Collector collector(addEvents);
    IAggregator* const panel[] = {&collector};
    if (c.by_run)
    {
      EXPECT_TRUE(reader.run(panel));
    }
    else
    {
      EXPECT_TRUE(reader.streamEvents(
          [&](uint32_t, const ReplayEvent& ev)
          {
            collector.onEvent(ev);
            return true;
          }));
    }
    EXPECT_TRUE(same(imports, collector.events));

    // The next read finds them in the file.
    const Stream all = inOrder({dir});
    ASSERT_GE(all.size(), imports.size() + 20);
    expectRead({.tape_dirs = {dir}}, all);
  }
}

TEST_P(MergedTapeSegmentsPacked, OneUnsortedSegmentPutsTheWholeTapeUnderTheWindow)
{
  // The late event is in a Sorted segment: it is the first one of "c", which
  // starts before "b" does and 15 s before the end of the unsorted "a".
  const auto build = [this](const Events& first, const std::string& name)
  {
    const fs::path dir = newTape(name);
    add(dir, "a", first);
    addSorted(dir, "b", everySecond(95, 130, 100));
    addSorted(dir, "c", everySecond(85, 120, 200));
    return dir;
  };
  const fs::path sorted = build(everySecond(60, 100, 0), "sorted");
  const fs::path unsorted = build(jumbled(60, 100, 0), "unsorted");
  ASSERT_TRUE(isSorted(sorted / "a.lrvx"));
  ASSERT_FALSE(isSorted(unsorted / "a.lrvx"));

  expectReadInAnyWindow({.tape_dirs = {sorted}}, inOrder({sorted}));

  expectRead({.tape_dirs = {unsorted}, .reorder_window_ns = 15 * kSec}, inOrder({unsorted}));
  const Refusal late = refusalOf(
      [&]
      { streamed({.tape_dirs = {unsorted}, .reorder_window_ns = 15 * kSec - 1}); });
  EXPECT_EQ(late.code, "E_DATA_002") << late.message;
  EXPECT_TRUE(contains(late.message, "delta=15000000000ns")) << late.message;
  EXPECT_TRUE(contains(late.message, (unsorted / "c.lrvx").string())) << late.message;
  EXPECT_TRUE(contains(late.message, "reorder_window_ns=14999999999 ")) << late.message;
  EXPECT_TRUE(contains(late.message, "larger reorder_window_ns")) << late.message;
}

TEST_F(MergedTapeSegments, SortedBlocksWithoutAnIndexGoUnderTheWindow)
{
  // Only its index says where a compressed segment starts. The first event of
  // "b" is 30 s before the last one of "a".
  for (const CompressionType compression : kCompressions)
  {
    SCOPED_TRACE(lrvx::test_segments::nameOf(compression));
    const fs::path dir = newTape("tape");
    const std::vector<std::pair<std::string, Events>> segments{{"a", everySecond(10, 30, 0)},
                                                               {"b", everySecond(0, 20, 100)}};
    for (const auto& [name, events] : segments)
    {
      const fs::path segment = dir / (name + ".lrvx");
      WriterConfig config = oneFile(segment, compression);
      config.index_interval = kBlock;
      config.create_index = false;
      BinaryLogWriter writer(config);
      for (const auto& ev : events)
      {
        ASSERT_TRUE(writeEvent(writer, ev));
      }
      writer.close();
      ASSERT_TRUE(isSorted(segment));
      ASSERT_FALSE(headerIn(slurp(segment)).hasIndex());
    }

    const Stream expected = inOrder({dir});
    if (compression == CompressionType::None)
    {
      expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
      continue;
    }
    expectRead({.tape_dirs = {dir}, .reorder_window_ns = 30 * kSec}, expected);
    EXPECT_EQ(refusalOf([&]
                        { streamed({.tape_dirs = {dir}, .reorder_window_ns = 30 * kSec - 1}); })
                  .code,
              "E_DATA_002");
  }
}

TEST_P(MergedTapeSegmentsPacked, TimesBeforeTheEpochAreOrderedLikeOthers)
{
  const auto at = [](const std::vector<int64_t>& seconds, int first)
  {
    Events out;
    for (const int64_t second : seconds)
    {
      out.push_back(eventAt(second * kSec, first++));
    }
    return out;
  };
  const fs::path sorted = newTape("sorted");
  addSorted(sorted, "a", at({-50, -40, -30, -20, -10, 5}, 0));
  addSorted(sorted, "b", at({-60, -45, -35, -30, -5, 10}, 100));
  expectReadInAnyWindow({.tape_dirs = {sorted}}, inOrder({sorted}));

  // As AnEventAsLateAsTheWindowIsTaken, a minute before 1970.
  const fs::path unsorted = newTape("unsorted");
  addUnsorted(unsorted, "a", at({-60, -55, -45, -40, -50, -39, -38, -37}, 0));
  expectRead({.tape_dirs = {unsorted}, .reorder_window_ns = 10 * kSec}, inOrder({unsorted}));
  EXPECT_EQ(refusalOf([&]
                      { streamed({.tape_dirs = {unsorted}, .reorder_window_ns = 10 * kSec - 1}); })
                .code,
            "E_DATA_002");
}

TEST_P(MergedTapeSegmentsPacked, AnEventAsLateAsTheWindowIsTaken)
{
  // The event at 10 opens the block after the one that ends at 20.
  const fs::path dir = newTape("tape");
  addUnsorted(dir, "a", atSeconds({0, 5, 15, 20, 10, 21, 22, 23}, 0));

  const Stream expected = inOrder({dir});
  expectRead({.tape_dirs = {dir}, .reorder_window_ns = 10 * kSec}, expected);

  const MergedTapeReaderConfig shorter{.tape_dirs = {dir}, .reorder_window_ns = 10 * kSec - 1};
  EXPECT_EQ(refusalOf([&]
                      { streamed(shorter); })
                .code,
            "E_DATA_002");
  EXPECT_EQ(refusalOf([&]
                      { aggregated(shorter); })
                .code,
            "E_DATA_002");
  EXPECT_EQ(refusalOf([&]
                      { adapted(shorter); })
                .code,
            "E_DATA_002");

  // A reader of one directory counts the late event where a merged read refuses.
  const auto lateIn = [&](int64_t window_ns)
  {
    BinaryLogReader reader(ReaderConfig{.data_dir = dir, .reorder_window_ns = window_ns});
    size_t taken = 0;
    reader.streamForEach([&](const ReplayEvent&)
                         {
                           ++taken;
                           return true; });
    EXPECT_EQ(taken + reader.stats().late_dropped, expected.size());
    return reader.stats().late_dropped;
  };
  EXPECT_EQ(lateIn(10 * kSec), 0u);
  EXPECT_EQ(lateIn(10 * kSec - 1), 1u);
}

// ---- from_ns, to_ns and symbol_filter --------------------------------------

TEST_P(MergedTapeSegmentsPacked, RangesCutInsideTheOverlapsAndOnTheirBounds)
{
  const fs::path sorted = newTape("sorted");
  addSorted(sorted, "a", everySecond(10, 24, 0));
  addSorted(sorted, "b", everySecond(0, 14, 100));
  addSorted(sorted, "c", everySecond(12, 30, 200));
  const fs::path unsorted = newTape("unsorted");
  addSorted(unsorted, "a", everySecond(10, 24, 0));
  addSorted(unsorted, "b", everySecond(0, 14, 100));
  addUnsorted(unsorted, "c", jumbled(18, 30, 200));

  std::vector<std::optional<int64_t>> bounds{std::nullopt};
  for (const int64_t second : {0, 10, 12, 14, 18, 24, 30})
  {
    for (const int64_t ns : {-1, 0, 1})
    {
      bounds.push_back(kBase + second * kSec + ns);
    }
  }
  for (const auto& from : bounds)
  {
    for (const auto& to : bounds)
    {
      if (from && to && *from > *to)
      {
        continue;
      }
      SCOPED_TRACE("from base + " + (from ? std::to_string(*from - kBase) : "nothing") +
                   "ns to base + " + (to ? std::to_string(*to - kBase) : "nothing") + "ns");
      const Keep within = [&](const ReplayEvent& ev)
      { return (!from || ev.timestamp_ns >= *from) && (!to || ev.timestamp_ns <= *to); };
      MergedTapeReaderConfig config{.tape_dirs = {unsorted}, .from_ns = from, .to_ns = to};
      EXPECT_TRUE(same(inOrder({unsorted}, within), streamed(config)));
      config.tape_dirs = {sorted};
      config.reorder_window_ns = 0;
      EXPECT_TRUE(same(inOrder({sorted}, within), streamed(config)));
      if (HasFailure())
      {
        return;
      }
    }
  }
}

TEST_P(MergedTapeSegmentsPacked, EventsOutsideTheRangeAreNeverLate)
{
  // The events at 20 and 21 are half a minute late, but only for a reader that
  // is also asked for those from 48 to 50.
  const fs::path dir = newTape("tape");
  addUnsorted(dir, "a", atSeconds({18, 19, 48, 49, 50, 20, 21, 51}, 0));

  const auto until = [&](int64_t second)
  { return MergedTapeReaderConfig{.tape_dirs = {dir}, .to_ns = kBase + second * kSec}; };
  const auto since = [&](int64_t second)
  { return MergedTapeReaderConfig{.tape_dirs = {dir}, .from_ns = kBase + second * kSec}; };
  expectRead(until(47), inOrder({dir}, [](const ReplayEvent& ev)
                                { return ev.timestamp_ns < kBase + 48 * kSec; }));
  expectRead(since(22), inOrder({dir}, [](const ReplayEvent& ev)
                                { return ev.timestamp_ns > kBase + 21 * kSec; }));
  EXPECT_EQ(refusalOf([&]
                      { streamed(until(50)); })
                .code,
            "E_DATA_002");
  EXPECT_EQ(refusalOf([&]
                      { streamed(since(20)); })
                .code,
            "E_DATA_002");
}

TEST_P(MergedTapeSegmentsPacked, TheFilterKeepsTheOrderOfTheOthers)
{
  const fs::path dir = newTape("tape");
  addSorted(dir, "a", everySecond(20, 60, 0));
  addSorted(dir, "b", everySecond(0, 40, 100));
  addSorted(dir, "c", everySecond(30, 50, 200));

  for (const std::vector<uint32_t>& wanted :
       std::vector<std::vector<uint32_t>>{{2}, {3, 1}, {1, 2, 3}, {99}})
  {
    SCOPED_TRACE("symbol " + std::to_string(wanted.front()) + " and " +
                 std::to_string(wanted.size() - 1) + " more");
    const Keep keep = [&](const ReplayEvent& ev)
    { return std::ranges::count(wanted, ev.symbolId()) != 0; };
    expectReadInAnyWindow({.tape_dirs = {dir}, .symbol_filter = wanted}, inOrder({dir}, keep));
  }
}

// Trades of symbol 1 that are in order among themselves, and one of `other`
// 40 s ahead of them and one 40 s behind.
Events tradesAround(uint32_t other)
{
  const auto at = [](int64_t second, uint32_t symbol)
  { return tradeAt(kBase + second * kSec, static_cast<int>(second), symbol); };
  return {at(50, 1), at(51, 1), at(52, 1), at(92, other), at(53, 1),
          at(54, 1), at(55, 1), at(12, other), at(56, 1), at(57, 1)};
}

TEST_P(MergedTapeSegmentsPacked, SymbolsLeftOutByTheFilterAreNeverLate)
{
  const fs::path dir = newTape("tape");
  addUnsorted(dir, "a", tradesAround(3));

  const auto only = [](uint32_t symbol) -> Keep
  { return [symbol](const ReplayEvent& ev)
    { return ev.symbolId() == symbol; }; };
  const Stream expected = inOrder({dir}, only(1));
  ASSERT_EQ(expected.size(), 8u);
  expectRead({.tape_dirs = {dir}, .symbol_filter = {1}}, expected);
  expectRead({.tape_dirs = {dir}, .symbol_filter = {1}, .reorder_window_ns = 0}, expected);

  // Asked for, they do count.
  EXPECT_EQ(refusalOf([&]
                      { streamed({.tape_dirs = {dir}, .symbol_filter = {1, 3}}); })
                .code,
            "E_DATA_002");
  const Refusal other = refusalOf([&]
                                  { streamed({.tape_dirs = {dir}, .symbol_filter = {3}}); });
  EXPECT_EQ(other.code, "E_DATA_002");
  EXPECT_TRUE(contains(other.message, "delta=80000000000ns")) << other.message;
}

TEST_P(MergedTapeSegmentsPacked, SymbolsTheMetadataDoesNotNameAreNeverLate)
{
  const fs::path dir = newTape("tape");
  addUnsorted(dir, "a", tradesAround(4242));

  const Stream expected = inOrder({dir}, [](const ReplayEvent& ev)
                                  { return ev.symbolId() == 1; });
  ASSERT_EQ(expected.size(), 8u);
  expectRead({.tape_dirs = {dir}}, expected);
}

// ---- several tapes ---------------------------------------------------------

TEST_P(MergedTapeSegmentsPacked, SeveralTapesWithOverlapsInEach)
{
  // The tapes cover the same seconds, most of them in several segments.
  const fs::path first = newTape("first");
  addSorted(first, "a", everySecond(20, 60, 0));
  addSorted(first, "b", everySecond(0, 40, 100));
  const fs::path second = newTape("second");
  addSorted(second, "a", everySecond(30, 60, 200));
  addSorted(second, "b", everySecond(0, 60, 300));
  addSorted(second, "c", everySecond(10, 35, 400));
  const fs::path third = newTape("third");
  addSorted(third, "a", everySecond(0, 60, 500));

  for (const auto& dirs : std::vector<std::vector<fs::path>>{{first, second, third},
                                                             {third, second, first}})
  {
    const Stream expected = inOrder(dirs);
    ASSERT_EQ(expected.size(), 2u * 41 + 31 + 61 + 26 + 61);
    expectReadInAnyWindow({.tape_dirs = dirs}, expected);
  }
}

TEST_P(MergedTapeSegmentsPacked, TheWindowOfOneTapeIsNotForTheOthers)
{
  // The segments of the first tape overlap for longer than the window that the
  // second one needs.
  const fs::path sorted = newTape("sorted");
  addSorted(sorted, "a", everySecond(20, 60, 0));
  addSorted(sorted, "b", everySecond(0, 40, 100));
  const fs::path unsorted = newTape("unsorted");
  addUnsorted(unsorted, "a", jumbled(30, 90, 200));

  for (const auto& dirs :
       std::vector<std::vector<fs::path>>{{sorted, unsorted}, {unsorted, sorted}})
  {
    expectRead({.tape_dirs = dirs}, inOrder(dirs));
  }
}

// ---- stopping --------------------------------------------------------------

TEST_P(MergedTapeSegmentsPacked, TheCallbackStopsTheReadAtAnyEvent)
{
  const fs::path sorted = newTape("sorted");
  addSorted(sorted, "a", everySecond(20, 40, 0));
  addSorted(sorted, "b", everySecond(0, 30, 100));
  const fs::path unsorted = newTape("unsorted");
  addUnsorted(unsorted, "a", jumbled(10, 30, 200));
  const std::vector<fs::path> dirs{sorted, unsorted};

  const Stream whole = inOrder(dirs);
  MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = dirs});
  const auto adapter = reader.asMultiSegmentReader();
  for (size_t stop = 1; stop <= whole.size(); ++stop)
  {
    SCOPED_TRACE("after " + std::to_string(stop));
    const Stream expected(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(stop));
    Stream seen;
    EXPECT_FALSE(reader.streamEvents(
        [&](uint32_t tape, const ReplayEvent& ev)
        {
          seen.push_back(deliveredAs(tape, ev));
          return seen.size() < stop;
        }));
    EXPECT_TRUE(same(expected, seen));

    seen.clear();
    EXPECT_EQ(adapter->forEach(
                  [&](const ReplayEvent& ev)
                  {
                    seen.push_back(deliveredAs(0, ev));
                    return seen.size() < stop;
                  }),
              stop);
    EXPECT_TRUE(same(withoutTapes(expected), seen));
  }
}

TEST_P(MergedTapeSegmentsPacked, AReaderReadsTheSameAgain)
{
  const fs::path sorted = newTape("sorted");
  addSorted(sorted, "a", everySecond(20, 40, 0));
  addSorted(sorted, "b", everySecond(0, 30, 100));
  const fs::path unsorted = newTape("unsorted");
  addUnsorted(unsorted, "a", jumbled(10, 30, 200));

  const int64_t from = kBase + 5 * kSec;
  const int64_t to = kBase + 35 * kSec;
  const Stream expected = inOrder({sorted, unsorted}, [&](const ReplayEvent& ev)
                                  { return ev.timestamp_ns >= from && ev.timestamp_ns <= to; });
  MergedTapeReader reader(
      MergedTapeReaderConfig{.tape_dirs = {sorted, unsorted}, .from_ns = from, .to_ns = to});
  EXPECT_FALSE(reader.streamEvents(nullptr));

  struct Thrown
  {
  };
  for (const size_t stop : {size_t{1}, expected.size() / 2, expected.size()})
  {
    SCOPED_TRACE("after a throw at event " + std::to_string(stop));
    Stream seen;
    EXPECT_THROW(reader.streamEvents(
                     [&](uint32_t tape, const ReplayEvent& ev)
                     {
                       seen.push_back(deliveredAs(tape, ev));
                       if (seen.size() == stop)
                       {
                         throw Thrown{};
                       }
                       return true;
                     }),
                 Thrown);
    EXPECT_TRUE(same({expected.begin(), expected.begin() + static_cast<std::ptrdiff_t>(stop)}, seen));

    seen.clear();
    EXPECT_TRUE(reader.streamEvents(
        [&](uint32_t tape, const ReplayEvent& ev)
        {
          seen.push_back(deliveredAs(tape, ev));
          return true;
        }));
    EXPECT_TRUE(same(expected, seen));

    Collector one;
    Collector another;
    IAggregator* const panel[] = {&one, &another};
    EXPECT_TRUE(reader.run(panel));
    for (const Collector* collector : {&one, &another})
    {
      EXPECT_TRUE(same(withoutTapes(expected), collector->events));
      EXPECT_EQ(collector->finalized, 1);
    }
  }
}

// ---- backtest --------------------------------------------------------------

// What a subscriber of the runner can tell an event by.
using Dispatched = std::tuple<int64_t, uint32_t, char, int64_t>;

class Subscriber : public lrvx::IMarketDataSubscriber
{
 public:
  lrvx::SubscriberId id() const override { return 1; }
  void onTrade(const lrvx::TradeEvent& ev) override
  {
    seen.emplace_back(ev.trade.exchangeTsNs.raw(), ev.trade.symbol, 't', ev.trade.price.raw());
  }
  void onBookUpdate(const lrvx::BookUpdateEvent& ev) override
  {
    seen.emplace_back(ev.update.exchangeTsNs.raw(), ev.update.symbol, 'b', ev.seq);
  }

  std::vector<Dispatched> seen;
};

std::vector<Dispatched> dispatched(const std::function<void(lrvx::BacktestRunner&)>& run)
{
  Subscriber subscriber;
  lrvx::BacktestRunner runner;
  runner.addMarketDataSubscriber(&subscriber);
  run(runner);
  return std::move(subscriber.seen);
}

TEST_P(MergedTapeSegmentsPacked, ABacktestGetsTheSegmentsMerged)
{
  const fs::path first = newTape("first");
  addSorted(first, "a", everySecond(20, 60, 0));
  addSorted(first, "b", everySecond(0, 40, 100));
  const fs::path second = newTape("second");
  addSorted(second, "a", everySecond(10, 50, 200));
  addSorted(second, "b", everySecond(0, 60, 300));

  const auto one = dispatched([&](lrvx::BacktestRunner& runner)
                              { runner.runTapes({first}); });
  EXPECT_EQ(one, dispatched([&](lrvx::BacktestRunner& runner)
                            { runner.runTape(first); }));

  std::vector<Dispatched> expected;
  for (const auto& [tape, ev] : eventsInOrder({first, second}))
  {
    if (ev.type == EventType::Trade)
    {
      expected.emplace_back(ev.timestamp_ns, ev.symbolId(), 't', ev.trade.price_raw);
    }
    else if (ev.type != EventType::OptionQuote && ev.type != EventType::PoolState)
    {
      expected.emplace_back(ev.timestamp_ns, ev.symbolId(), 'b', ev.book_header.seq);
    }
  }
  ASSERT_GT(expected.size(), 100u);
  EXPECT_EQ(expected, dispatched([&](lrvx::BacktestRunner& runner)
                                 { runner.runTapes({first, second}); }));
}

// ---- errors ----------------------------------------------------------------

TEST_P(MergedTapeSegmentsPacked, ASegmentThatNoLongerOpensEndsTheRead)
{
  const std::vector<std::pair<std::string, std::function<void(const fs::path&)>>> losses{
      {"removed", [](const fs::path& p)
       { fs::remove(p); }},
      {"emptied", [](const fs::path& p)
       { spit(p, ""); }},
      {"overwritten", [](const fs::path& p)
       { writeGarbage(p); }}};
  for (const bool unsorted : {false, true})
  {
    for (const auto& [what, lose] : losses)
    {
      SCOPED_TRACE(what + (unsorted ? ", unsorted" : ", sorted"));
      const auto build = [&]
      {
        const fs::path dir = newTape("tape");
        add(dir, "a", unsorted ? jumbled(0, 20, 0) : everySecond(0, 20, 0));
        addSorted(dir, "b", everySecond(10, 30, 100));
        addSorted(dir, "c", everySecond(100, 110, 200));
        return dir;
      };

      fs::path dir = build();
      size_t seen = 0;
      const Refusal streaming = refusalOf(
          [&]
          {
            MergedTapeReader(MergedTapeReaderConfig{.tape_dirs = {dir}})
                .streamEvents(
                    [&](uint32_t, const ReplayEvent&)
                    {
                      if (seen++ == 0)
                      {
                        lose(dir / "c.lrvx");
                      }
                      return true;
                    });
          });
      EXPECT_EQ(streaming.code, "E_IO_001") << streaming.message;
      EXPECT_TRUE(mentions(streaming.message, dir / "c.lrvx"));
      EXPECT_GT(seen, 0u);
      if (!unsorted)
      {
        // Sorted segments need no reading ahead: all of "a" and "b" is there.
        EXPECT_EQ(seen, 42u);
      }

      dir = build();
      Collector collector([&]
                          { lose(dir / "c.lrvx"); });
      IAggregator* const panel[] = {&collector};
      MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}});
      EXPECT_EQ(refusalOf([&]
                          { reader.run(panel); })
                    .code,
                "E_IO_001");
    }
  }
}

TEST_P(MergedTapeSegmentsPacked, ASegmentLostFromTheMiddleEndsTheReadWhereItStarts)
{
  const fs::path dir = newTape("tape");
  addSorted(dir, "a", everySecond(0, 20, 0));
  addSorted(dir, "b", everySecond(10, 30, 100));
  addSorted(dir, "c", everySecond(15, 40, 200));

  size_t seen = 0;
  MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}});
  const Refusal refusal = refusalOf(
      [&]
      {
        reader.streamEvents(
            [&](uint32_t, const ReplayEvent&)
            {
              if (seen++ == 0)
              {
                fs::remove(dir / "b.lrvx");
              }
              return true;
            });
      });
  EXPECT_EQ(refusal.code, "E_IO_001") << refusal.message;
  EXPECT_TRUE(mentions(refusal.message, dir / "b.lrvx"));
  EXPECT_TRUE(contains(refusal.message, "with 1 more")) << refusal.message;
  EXPECT_GE(seen, 10u);
  EXPECT_LE(seen, 11u);
}

TEST_F(MergedTapeSegments, ADamagedRecordIsLeftOut)
{
  const fs::path dir = newTape("tape");
  write(dir / "a.lrvx", everySecond(0, 20, 0), CompressionType::None);
  const Events second = everySecond(10, 30, 100);
  write(dir / "b.lrvx", second, CompressionType::None);
  Stream expected = inOrder({dir});
  EXPECT_EQ(std::erase(expected, deliveredAs(0, second[3])), 1u);

  spoilCrc(dir / "b.lrvx", 3);
  expectRead({.tape_dirs = {dir}}, expected);
}

TEST_P(MergedTapeSegmentsPacked, TheLongestWindowTakesAnyEvent)
{
  constexpr int64_t kLongest = std::numeric_limits<int64_t>::max();
  for (const int64_t base : {kBase, int64_t{0}, -100 * kSec})
  {
    SCOPED_TRACE(base);
    const fs::path dir = newTape("tape");
    Events events;
    for (const int64_t second : {0, 1, 2, 3, 1, 5, 6, 7})
    {
      events.push_back(eventAt(base + second * kSec, static_cast<int>(events.size())));
    }
    addUnsorted(dir, "a", events);
    const Stream expected = inOrder({dir});
    expectRead({.tape_dirs = {dir}, .reorder_window_ns = kLongest}, expected);

    std::vector<int64_t> times;
    BinaryLogReader reader(ReaderConfig{.data_dir = dir, .reorder_window_ns = kLongest});
    reader.streamForEach([&](const ReplayEvent& ev)
                         {
                           times.push_back(ev.timestamp_ns);
                           return true; });
    EXPECT_EQ(times.size(), events.size());
    EXPECT_TRUE(std::ranges::is_sorted(times));
    EXPECT_EQ(reader.stats().late_dropped, 0u);
  }
}

TEST_P(MergedTapeSegmentsPacked, ASegmentAfterTheRangeIsNotOpened)
{
  const fs::path dir = newTape("tape");
  addSorted(dir, "a", everySecond(0, 20, 0));
  addSorted(dir, "b", everySecond(10, 30, 100));
  addSorted(dir, "c", everySecond(100, 110, 200));

  size_t seen = 0;
  MergedTapeReader reader(
      MergedTapeReaderConfig{.tape_dirs = {dir}, .to_ns = kBase + 99 * kSec});
  EXPECT_TRUE(reader.streamEvents(
      [&](uint32_t, const ReplayEvent&)
      {
        if (seen++ == 0)
        {
          fs::remove(dir / "c.lrvx");
        }
        return true;
      }));
  EXPECT_EQ(seen, 42u);
}

// The number after `name=` in an error, or -1.
int64_t numberIn(const std::string& message, const std::string& name)
{
  const size_t at = message.find(name + "=");
  return at == std::string::npos ? -1 : std::stoll(message.substr(at + name.size() + 1));
}

// The records at a file offset: the frame there, or the block.
Prints recordsAt(const fs::path& segment, int64_t offset)
{
  const std::string bytes = slurp(segment);
  if (headerIn(bytes).isCompressed())
  {
    Prints out;
    BinaryLogIterator iter(segment);
    if (iter.seekToBlockOffset(static_cast<uint64_t>(offset)))
    {
      iter.setStopAtBlockEnd(true);
      ReplayEvent ev;
      while (iter.next(ev))
      {
        out.push_back(printOf(ev));
      }
    }
    return out;
  }
  size_t pos = sizeof(SegmentHeader);
  for (const auto& ev : recordsOf(segment))
  {
    if (static_cast<int64_t>(pos) == offset)
    {
      return {printOf(ev)};
    }
    FrameHeader frame{};
    std::memcpy(&frame, bytes.data() + pos, sizeof(frame));
    pos += sizeof(frame) + frame.size;
  }
  return {};
}

struct LateEvent
{
  ReplayEvent event;
  int64_t delta;
};

void expectNamed(const Refusal& refusal, const LateEvent& late, const fs::path& segment)
{
  const std::string& text = refusal.message;
  EXPECT_EQ(refusal.code, "E_DATA_002") << text;
  EXPECT_EQ(numberIn(text, "symbol_id"), late.event.symbolId()) << text;
  EXPECT_EQ(numberIn(text, "event_type"), static_cast<int64_t>(late.event.type)) << text;
  EXPECT_EQ(numberIn(text, "delta"), late.delta) << text;
  EXPECT_EQ(numberIn(text, "reorder_window_ns"), kWindow) << text;
  EXPECT_TRUE(mentions(text, segment));
  const Prints found = recordsAt(segment, numberIn(text, "offset"));
  EXPECT_LE(found.size(), size_t{kBlock}) << text;
  EXPECT_EQ(std::ranges::count(found, printOf(late.event)), 1) << text;
}

TEST_P(MergedTapeSegmentsPacked, ALateEventIsNamedWithItsPlaceInTheFile)
{
  // A trade, a snapshot, a delta, a top of book, an option quote and a pool
  // state in turn, 15 s behind the event before it.
  for (const int kind : {0, 1, 3, 5, 7, 9})
  {
    SCOPED_TRACE("event " + std::to_string(kind));
    const fs::path dir = newTape("tape");
    const LateEvent late{eventAt(kBase + 34 * kSec, 500 + kind), 15 * kSec};
    addSorted(dir, "a", everySecond(0, 20, 0));
    addUnsorted(dir, "b", everySecond(30, 49, 100) + Events{late.event} + everySecond(50, 60, 200));

    expectNamed(refusalOf([&]
                          { streamed({.tape_dirs = {dir}}); }),
                late, dir / "b.lrvx");
  }
}

TEST_P(MergedTapeSegmentsPacked, ALateEventOfAMergedRunIsNamedWithItsOwnFile)
{
  // Of the two segments after the unsorted one, "c" starts first. The filter
  // leaves out its first event, so the late one is its second.
  const fs::path dir = newTape("tape");
  const auto at = [](int64_t second, uint32_t symbol)
  { return tradeAt(kBase + second * kSec, static_cast<int>(second), symbol); };
  addUnsorted(dir, "a", {at(80, 1), at(81, 1), at(82, 1), at(100, 1), at(95, 1), at(96, 1)});
  addSorted(dir, "b", {at(88, 1), at(89, 1), at(110, 1)});
  addSorted(dir, "c", {at(86, 3), at(87, 1), at(88, 1), at(111, 1)});

  expectNamed(refusalOf([&]
                        { streamed({.tape_dirs = {dir}, .symbol_filter = {1}}); }),
              {at(87, 1), 13 * kSec}, dir / "c.lrvx");
}

TEST_P(MergedTapeSegmentsPacked, ALateEventIsNamedWithTheSymbolItHasInItsTape)
{
  // The first tape gives BTCUSDT the global id it has there. In the second one
  // it is 7, and SOLUSDT, 3 in the merged stream, is 5.
  const fs::path first = newTape("first");
  const fs::path second = newTape("second");
  ASSERT_TRUE(bybitPerpetual({{1, "BTCUSDT"}, {2, "ETHUSDT"}}).save(metadataOf(first)));
  ASSERT_TRUE(bybitPerpetual({{5, "SOLUSDT"}, {7, "BTCUSDT"}}).save(metadataOf(second)));
  const auto at = [](int64_t second_of_tape, uint32_t symbol)
  { return tradeAt(kBase + second_of_tape * kSec, static_cast<int>(second_of_tape), symbol); };
  addSorted(first, "a", {at(0, 1), at(1, 2), at(40, 1), at(41, 2)});

  struct Case
  {
    uint32_t local;
    uint32_t other;
    uint32_t global;
  };
  for (const Case& c : {Case{7, 5, 1}, Case{5, 7, 3}})
  {
    SCOPED_TRACE("symbol " + std::to_string(c.local) + " of the tape");
    fs::remove(second / "a.lrvx");
    const ReplayEvent late = at(15, c.local);
    addUnsorted(second, "a",
                {at(0, c.other), at(1, c.local), at(2, c.other), at(30, c.local),  //
                 at(29, c.other), late, at(32, c.other), at(33, c.local)});

    MergedTapeReaderConfig config{.tape_dirs = {first, second}};
    for (const std::vector<uint32_t>& filter : {std::vector<uint32_t>{}, {c.global}})
    {
      SCOPED_TRACE(filter.empty() ? "all symbols" : "this symbol only");
      config.symbol_filter = filter;
      config.reorder_window_ns = kWindow;
      expectNamed(refusalOf([&]
                            { streamed(config); }),
                  {late, 15 * kSec}, second / "a.lrvx");

      config.reorder_window_ns = 15 * kSec;
      ReplayEvent delivered = late;
      delivered.setSymbolId(c.global);
      EXPECT_EQ(std::ranges::count(streamed(config), deliveredAs(1, delivered)), 1);
    }
  }
}

#ifndef _WIN32
// Leaves the process `spare` more files to open while it lives. The limit is
// the whole process's, so nothing else is opened under it.
class OpenFilesCap
{
 public:
  explicit OpenFilesCap(int spare)
  {
    // The limit is on the numbers of descriptors, and some below the highest
    // one in use can be free.
    int end = 0;
    for (int found = 0; found < spare; ++end)
    {
      found += ::fcntl(end, F_GETFD) == -1 && errno == EBADF ? 1 : 0;
    }
    if (getrlimit(RLIMIT_NOFILE, &_old) == 0 && static_cast<rlim_t>(end) <= _old.rlim_cur)
    {
      rlimit capped = _old;
      capped.rlim_cur = static_cast<rlim_t>(end);
      _set = setrlimit(RLIMIT_NOFILE, &capped) == 0;
    }
  }
  ~OpenFilesCap()
  {
    if (_set)
    {
      setrlimit(RLIMIT_NOFILE, &_old);
    }
  }
  OpenFilesCap(const OpenFilesCap&) = delete;
  OpenFilesCap& operator=(const OpenFilesCap&) = delete;
  bool set() const { return _set; }

 private:
  rlimit _old{};
  bool _set{false};
};

TEST_P(MergedTapeSegmentsPacked, MoreOverlappingSegmentsThanFilesMayBeOpen)
{
  // Each starts a second after the one before it and lasts until all are open,
  // so a read that stops for want of files has events to show by then.
  constexpr int kSegments = 40;
  const fs::path dir = newTape("tape");
  for (int k = 0; k < kSegments; ++k)
  {
    addSorted(dir, std::to_string(100 + k), everySecond(k, k + 49, 100 * k));
  }
  size_t trades = 0;
  size_t books = 0;
  size_t events = 0;
  for (const Placed& placed : eventsInOrder({dir}))
  {
    const EventType type = placed.event.type;
    ++events;
    trades += type == EventType::Trade ? 1 : 0;
    books += type == EventType::BookSnapshot || type == EventType::BookDelta ||
                     type == EventType::BookTop
                 ? 1
                 : 0;
  }
  ASSERT_EQ(events, 50u * kSegments);

  MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}});
  struct Read
  {
    std::string name;
    size_t whole;
    std::function<size_t()> call;
  };
  const std::vector<Read> reads{
      {"readTrades", trades, [&]
       { return reader.readTrades().size(); }},
      {"readBooks", books, [&]
       { return reader.readBooks().first.size(); }},
      {"streamEvents", events, [&]
       {
         size_t seen = 0;
         reader.streamEvents(
             [&seen](uint32_t, const ReplayEvent&)
             {
               ++seen;
               return true;
             });
         return seen;
       }}};
  for (const Read& read : reads)
  {
    SCOPED_TRACE(read.name);
    Refusal refusal;
    {
      const OpenFilesCap cap(kSegments / 2);
      ASSERT_TRUE(cap.set());
      refusal = refusalOf(read.call);
    }
    EXPECT_EQ(refusal.code, "E_IO_001") << refusal.message;
    EXPECT_TRUE(mentions(refusal.message, dir));

    // One file for each segment and a few to look around are enough.
    size_t got = 0;
    {
      const OpenFilesCap cap(kSegments + 8);
      ASSERT_TRUE(cap.set());
      refusal = refusalOf([&]
                          { got = read.call(); });
    }
    EXPECT_EQ(refusal.code, "") << refusal.message;
    EXPECT_EQ(got, read.whole);
  }
}

TEST_P(MergedTapeSegmentsPacked, SegmentsInTurnAreClosedInTurn)
{
  // The symbol 2 is in the last segment only.
  constexpr int kSegments = 40;
  const fs::path dir = newTape("tape");
  for (int k = 0; k < kSegments; ++k)
  {
    Events events;
    for (int i = 0; i < 5; ++i)
    {
      events.push_back(tradeAt(kBase + (10 * k + i) * kSec, i, k + 1 < kSegments ? 1 : 2));
    }
    addSorted(dir, std::to_string(100 + k), events);
  }

  for (const auto& [symbol, count] : {std::pair{1u, size_t{5 * (kSegments - 1)}}, {2u, size_t{5}}})
  {
    SCOPED_TRACE("symbol " + std::to_string(symbol));
    MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}, .symbol_filter = {symbol}});
    size_t seen = 0;
    Refusal refusal;
    {
      const OpenFilesCap cap(8);
      ASSERT_TRUE(cap.set());
      refusal = refusalOf(
          [&]
          {
            reader.streamEvents(
                [&seen](uint32_t, const ReplayEvent&)
                {
                  ++seen;
                  return true;
                });
          });
    }
    EXPECT_EQ(refusal.code, "") << refusal.message;
    EXPECT_EQ(seen, count);
  }
}
#endif

TEST_F(MergedTapeSegments, ATapeThatIsNotThereIsNamed)
{
  const fs::path dir = newTape("tape");
  const fs::path missing = _dir / "missing";
  const Refusal absent = refusalOf([&]
                                   { MergedTapeReader reader({.tape_dirs = {dir, missing}}); });
  EXPECT_EQ(absent.code, "E_INPUT_002");
  EXPECT_TRUE(contains(absent.message, missing.string())) << absent.message;

  const Refusal none = refusalOf([]
                                 { MergedTapeReader reader(MergedTapeReaderConfig{}); });
  EXPECT_EQ(none.code, "E_INPUT_001");
  EXPECT_TRUE(contains(none.message, "paths list is empty")) << none.message;
}

TEST_F(MergedTapeSegments, ANegativeWindowIsRefused)
{
  const fs::path dir = newTape("tape");
  write(dir / "a.lrvx", everySecond(0, 5, 0), CompressionType::None);

  for (const int64_t window : {int64_t{-1}, std::numeric_limits<int64_t>::min()})
  {
    const MergedTapeReaderConfig tapes{.tape_dirs = {dir}, .reorder_window_ns = window};
    const ReaderConfig tape{.data_dir = dir, .reorder_window_ns = window};
    const Refusal merged = refusalOf([&]
                                     { MergedTapeReader reader(tapes); });
    const Refusal single = refusalOf([&]
                                     { BinaryLogReader reader(tape); });
    for (const Refusal& refusal : {merged, single})
    {
      EXPECT_EQ(refusal.code, "E_VAL_002");
      EXPECT_TRUE(contains(refusal.message, "reorder_window_ns")) << refusal.message;
      EXPECT_TRUE(contains(refusal.message, std::to_string(window))) << refusal.message;
    }
  }

  expectRead({.tape_dirs = {dir}, .reorder_window_ns = 0}, inOrder({dir}));
  EXPECT_EQ(refusalOf([&]
                      { BinaryLogReader(ReaderConfig{.data_dir = dir, .reorder_window_ns = 0}); })
                .code,
            "");
}

// ---- random tapes ----------------------------------------------------------

// Whether a tape holds an event later than the window allows. In a tape of
// Sorted segments nothing is late. In any other one, Sorted segments next to
// each other are merged first, and a segment that is not Sorted is taken in the
// order it was written.
bool hasLateEvent(const fs::path& dir, size_t tape, const Keep& keep, int64_t window)
{
  std::vector<int64_t> times;
  size_t run = 0;
  bool ordered = true;
  for (const auto& name : segmentsIn(dir))
  {
    const Events events = recordsOf(dir / name);
    const bool in_run = events.empty() || isSorted(dir / name);
    ordered = ordered && in_run;
    for (ReplayEvent ev : events)
    {
      ev.setSymbolId(globalId(tape, ev.symbolId()));
      if (keep(ev))
      {
        times.push_back(ev.timestamp_ns);
      }
    }
    if (in_run)
    {
      std::sort(times.begin() + static_cast<std::ptrdiff_t>(run), times.end());
    }
    else
    {
      run = times.size();
    }
  }
  int64_t latest = std::numeric_limits<int64_t>::min();
  return !ordered && std::ranges::any_of(times,
                                         [&](int64_t time)
                                         {
                                           latest = std::max(latest, time);
                                           return latest - time > window;
                                         });
}

class RandomTapes : public MergedTapeSegments
{
 protected:
  int upTo(int n) { return static_cast<int>(_rng() % static_cast<unsigned>(n + 1)); }
  bool oneIn(int n) { return upTo(n - 1) == 0; }

  // Up to six segments over the same few instants, so that most times repeat.
  fs::path randomTape(const std::string& name, bool sorted)
  {
    const fs::path dir = newTape(name);
    std::string names = "abcdef";
    std::ranges::shuffle(names, _rng);
    names.resize(static_cast<size_t>(upTo(6)));
    for (const char segment : names)
    {
      const fs::path path = dir / (std::string(1, segment) + ".lrvx");
      std::vector<int64_t> times(static_cast<size_t>(upTo(12)));
      const int first = upTo(kInstants);
      for (auto& time : times)
      {
        time = kBase + std::min(kInstants, first + upTo(8)) * kStep;
      }
      if (sorted || !oneIn(3))
      {
        std::ranges::sort(times);
      }
      Events events;
      for (const int64_t time : times)
      {
        events.push_back(eventAt(time, _next++));
      }
      if (events.empty())
      {
        writeEventlessSegment(path);
        continue;
      }
      write(path, events, oneIn(2) ? CompressionType::LZ4 : CompressionType::None,
            static_cast<uint16_t>(1 + upTo(4)));
      if (!sorted && oneIn(6))
      {
        unfinish(path);
      }
    }
    return dir;
  }

  std::optional<int64_t> randomBound()
  {
    return oneIn(2) ? std::nullopt : std::optional(kBase + upTo(kInstants) * kStep);
  }

  static constexpr int kInstants = 20;
  std::mt19937 _rng;
  int _next{0};
};

void expectTradesAsReadTrades(const MergedTapeReaderConfig& config, const Stream& stream)
{
  Stream trades;
  for (const auto& row : MergedTapeReader(config).readTrades())
  {
    ReplayEvent ev;
    ev.type = EventType::Trade;
    ev.timestamp_ns = row.exchange_ts_ns;
    ev.trade.exchange_ts_ns = row.exchange_ts_ns;
    ev.trade.recv_ts_ns = row.recv_ts_ns;
    ev.trade.price_raw = row.price_raw;
    ev.trade.qty_raw = row.qty_raw;
    ev.trade.trade_id = row.trade_id;
    ev.trade.symbol_id = row.global_symbol_id;
    ev.trade.side = row.side;
    trades.push_back(deliveredAs(row.tape_index, ev));
  }
  Stream streamedTrades;
  std::ranges::copy_if(stream, std::back_inserter(streamedTrades), [](const Delivered& event)
                       { return event.record.front() == static_cast<char>(EventType::Trade); });
  EXPECT_TRUE(same(trades, streamedTrades)) << "readTrades";
}

BookRecordHeader bookHeaderOf(const Delivered& event)
{
  BookRecordHeader header{};
  std::memcpy(&header, event.record.data() + 1, sizeof(header));
  return header;
}

// readBooks breaks a tie by seq, where the stream keeps the order of the tape.
void expectBooksAsReadBooks(const MergedTapeReaderConfig& config, const Stream& stream)
{
  Stream books;
  const auto [rows, levels] = MergedTapeReader(config).readBooks();
  for (const auto& row : rows)
  {
    ReplayEvent ev;
    ev.type = static_cast<EventType>(row.event_type);
    ev.timestamp_ns = row.exchange_ts_ns;
    ev.book_header.exchange_ts_ns = row.exchange_ts_ns;
    ev.book_header.recv_ts_ns = row.recv_ts_ns;
    ev.book_header.seq = row.seq;
    ev.book_header.symbol_id = row.global_symbol_id;
    ev.book_header.bid_count = row.bid_count;
    ev.book_header.ask_count = row.ask_count;
    ev.book_header.type = static_cast<uint8_t>(
        ev.type == EventType::BookSnapshot ? lrvx::BookUpdateType::SNAPSHOT
        : ev.type == EventType::BookDelta  ? lrvx::BookUpdateType::DELTA
                                           : lrvx::BookUpdateType::TOP_OF_BOOK);
    ASSERT_LE(row.level_offset + row.bid_count + row.ask_count, levels.size());
    const auto bids = levels.begin() + static_cast<std::ptrdiff_t>(row.level_offset);
    ev.bids.assign(bids, bids + row.bid_count);
    ev.asks.assign(bids + row.bid_count, bids + row.bid_count + row.ask_count);
    books.push_back(deliveredAs(row.tape_index, ev));
  }
  Stream streamedBooks;
  std::ranges::copy_if(stream, std::back_inserter(streamedBooks),
                       [](const Delivered& event)
                       {
                         const auto type = static_cast<EventType>(event.record.front());
                         return type == EventType::BookSnapshot || type == EventType::BookDelta ||
                                type == EventType::BookTop;
                       });
  std::ranges::stable_sort(streamedBooks, {},
                           [](const Delivered& event)
                           { return std::tuple(event.at, event.tape, bookHeaderOf(event).seq); });
  EXPECT_TRUE(same(books, streamedBooks)) << "readBooks";
}

TEST_F(MergedTapeSegments, TheTimeInADamagedFirstRecordPlacesNothing)
{
  const Events second = everySecond(10, 30, 100);
  for (const int64_t wrong : {kBase + 1000 * kSec, kBase - 1000 * kSec})
  {
    SCOPED_TRACE(wrong);
    const fs::path dir = newTape("tape");
    write(dir / "a.lrvx", everySecond(0, 20, 0), CompressionType::None);
    write(dir / "b.lrvx", second, CompressionType::None);
    write(dir / "c.lrvx", everySecond(15, 40, 200), CompressionType::None);
    Stream expected = inOrder({dir});
    EXPECT_EQ(std::erase(expected, deliveredAs(0, second[0])), 1u);

    auto bytes = slurp(dir / "b.lrvx");
    std::memcpy(bytes.data() + sizeof(SegmentHeader) + sizeof(FrameHeader), &wrong, sizeof(wrong));
    spit(dir / "b.lrvx", bytes);

    expectReadInAnyWindow({.tape_dirs = {dir}}, expected);
    const MergedTapeReaderConfig inRange{.tape_dirs = {dir}, .to_ns = kBase + 100 * kSec};
    expectReadInAnyWindow(inRange, expected);
    expectTradesAsReadTrades(inRange, expected);
    std::vector<int64_t> times;
    BinaryLogReader(ReaderConfig{.data_dir = dir}).forEach([&](const ReplayEvent& ev)
                                                           {
                                                             times.push_back(ev.timestamp_ns);
                                                             return true; });
    EXPECT_EQ(times.size(), expected.size());
    EXPECT_TRUE(std::ranges::is_sorted(times));
  }
}

TEST_F(RandomTapes, SortedSegmentsReadAsByTheOtherReaders)
{
  for (unsigned seed = 0; seed < 300; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    _rng.seed(seed);
    std::vector<fs::path> dirs;
    for (int i = 0, n = 1 + upTo(2); i < n; ++i)
    {
      dirs.push_back(randomTape("tape" + std::to_string(i), /*sorted=*/true));
    }
    const MergedTapeReaderConfig config{.tape_dirs = dirs,
                                        .from_ns = randomBound(),
                                        .to_ns = randomBound(),
                                        .reorder_window_ns = 0};

    const Stream expected = inOrder(
        dirs, [&](const ReplayEvent& ev)
        { return (!config.from_ns || ev.timestamp_ns >= *config.from_ns) &&
                 (!config.to_ns || ev.timestamp_ns <= *config.to_ns); });
    const Stream stream = streamed(config);
    EXPECT_TRUE(same(expected, stream));
    if (dirs.size() == 1)
    {
      EXPECT_TRUE(same(byBinaryLogReader(dirs[0], config.from_ns, config.to_ns), stream))
          << "BinaryLogReader::forEach";
    }
    expectTradesAsReadTrades(config, stream);
    expectBooksAsReadBooks(config, stream);
    if (HasFailure())
    {
      return;
    }
  }
}

TEST_F(RandomTapes, AnySegmentsReadInOrderOrAreRefused)
{
  int read = 0;
  int refused = 0;
  for (unsigned seed = 0; seed < 300; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    _rng.seed(seed);
    std::vector<fs::path> dirs;
    for (int i = 0, n = 1 + upTo(1); i < n; ++i)
    {
      dirs.push_back(randomTape("tape" + std::to_string(i), /*sorted=*/false));
    }
    MergedTapeReaderConfig config{.tape_dirs = dirs,
                                  .from_ns = randomBound(),
                                  .to_ns = randomBound(),
                                  .reorder_window_ns = upTo(kInstants / 2) * kStep};
    for (uint32_t id = 1; id <= dirs.size() * kSymbolsPerTape; ++id)
    {
      if (oneIn(2))
      {
        config.symbol_filter.push_back(id);
      }
    }
    const Keep wanted = [&](const ReplayEvent& ev)
    {
      return (!config.from_ns || ev.timestamp_ns >= *config.from_ns) &&
             (!config.to_ns || ev.timestamp_ns <= *config.to_ns) &&
             (config.symbol_filter.empty() ||
              std::ranges::count(config.symbol_filter, ev.symbolId()) != 0);
    };

    bool late = false;
    for (size_t i = 0; i < dirs.size(); ++i)
    {
      late = late || hasLateEvent(dirs[i], i, wanted, config.reorder_window_ns);
    }

    Stream stream;
    const Refusal refusal = refusalOf([&]
                                      { stream = streamed(config); });
    EXPECT_EQ(refusal.code, late ? "E_DATA_002" : "") << refusal.message;
    if (!late)
    {
      EXPECT_TRUE(same(inOrder(dirs, wanted), stream));
      expectTradesAsReadTrades(config, stream);
      expectBooksAsReadBooks(config, stream);
    }
    ++(late ? refused : read);
    if (HasFailure())
    {
      return;
    }
  }
  // Both outcomes are what the seeds are for.
  EXPECT_GT(read, 40);
  EXPECT_GT(refused, 40);
}

}  // namespace
