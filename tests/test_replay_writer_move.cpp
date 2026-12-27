// tests/test_replay_writer_move.cpp
//
// A BinaryLogWriter that is moved in the middle of a recording: the new one
// goes on where the old one was, and the old one writes nothing any more. Each
// case compares what is on disk with the same recording made by one writer.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/recording_metadata.h"
#include "lrvx/replay/writers/binary_log_writer.h"
#include "support/segment_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;

static_assert(std::is_nothrow_move_constructible_v<BinaryLogWriter>);
static_assert(std::is_nothrow_move_assignable_v<BinaryLogWriter>);

namespace
{

constexpr int kEvents = 90;
constexpr int kBlock = 8;  // events per block / index entry

// ---- a recording -----------------------------------------------------------

struct Variant
{
  std::string name;
  CompressionType compression{CompressionType::None};
  bool callback{false};  // names from a callback, otherwise <stem>_NNNN
  bool in_order{true};
  bool rotates{true};
  bool index{true};
};

void PrintTo(const Variant& variant, std::ostream* os) { *os << variant.name; }

std::vector<Variant> variants()
{
  std::vector<Variant> out;
  for (const auto compression : kCompressions)
  {
    const std::string name = compression == CompressionType::LZ4 ? "lz4" : "plain";
    for (const bool callback : {false, true})
    {
      for (const bool in_order : {true, false})
      {
        out.push_back({.name = name + (callback ? "_callback" : "") + (in_order ? "" : "_unordered"),
                       .compression = compression,
                       .callback = callback,
                       .in_order = in_order});
      }
    }
    out.push_back({.name = name + "_one_file", .compression = compression, .rotates = false});
    out.push_back({.name = name + "_no_index", .compression = compression, .index = false});
  }
  return out;
}

// Names a file after its number and the calls made so far.
fs::path nameByCallback(void* user_data, const fs::path& dir, uint32_t number)
{
  int& calls = *static_cast<int*>(user_data);
  ++calls;
  return dir / ("call" + std::to_string(calls) + "_part" + std::to_string(number) + ".lrvx");
}

RecordingMetadata someMetadata()
{
  RecordingMetadata m;
  m.recording_id = "rec-1";
  m.exchange = "binance";
  m.symbols = {{1, "BTCUSDT", "BTC", "USDT", 2, 5}};
  m.recording_start = "2023-11-14T22:13:20.000Z";
  m.custom = {{"operator", "night shift"}};
  return m;
}

WriterConfig configOf(const Variant& variant, const fs::path& dir, int* calls)
{
  WriterConfig config{.output_dir = dir, .sync_on_rotate = false};
  config.output_filename = variant.callback ? "" : "tape.lrvx";
  if (variant.callback)
  {
    config.rotation_callback = nameByCallback;
    config.rotation_user_data = calls;
  }
  config.max_segment_bytes = !variant.rotates                               ? 1ull << 40
                             : variant.compression == CompressionType::None ? 2000
                                                                            : 1000;
  config.create_index = variant.index;
  config.index_interval = kBlock;
  config.compression = variant.compression;
  config.exchange_id = 3;
  config.metadata = someMetadata();
  return config;
}

// Every record type. Out of order it goes back within a block, over the end of
// a block, and over the end of a file.
Events eventsOf(const Variant& variant)
{
  Events out = tape(kEvents);
  if (!variant.in_order)
  {
    for (const int i : {3, 15, 40, 41, 63, 80})
    {
      std::swap(out[static_cast<size_t>(i)], out[static_cast<size_t>(i) + 1]);
    }
  }
  return out;
}

// Event `i` of a recording, and what else its user does at that point.
void step(BinaryLogWriter& w, int i, const Events& events)
{
  switch (i)
  {
    case 20:
      w.addSymbol({2, "ETHUSDT", "ETH", "USDT", 2, 4});
      break;
    case 35:
      w.flush();
      break;
    case 50:
    {
      auto metadata = *w.metadata();
      metadata.description = "changed on the way";
      w.setMetadata(metadata);
      break;
    }
    case 60:
      w.setHasTrades(true);
      w.setHasBookDeltas(true);
      w.metadata()->custom["late"] = "yes";
      break;
    default:
      break;
  }
  EXPECT_TRUE(writeEvent(w, events[static_cast<size_t>(i)])) << "event " << i;
}

void steps(BinaryLogWriter& w, int from, int to, const Events& events)
{
  for (int i = from; i < to; ++i)
  {
    step(w, i, events);
  }
}

// ---- what is on disk and in a writer ---------------------------------------

// The files without what comes from the clock: the time a segment was created
// at, and the end of the recording.
Listing onDisk(const fs::path& dir)
{
  Listing out = fs::exists(dir) ? listing(dir) : Listing{};
  for (auto& [name, bytes] : out)
  {
    if (isSegmentExtension(fs::path(name).extension().string()) &&
        bytes.size() >= sizeof(SegmentHeader))
    {
      std::memset(bytes.data() + offsetof(SegmentHeader, created_ns), 0,
                  sizeof(SegmentHeader::created_ns));
    }
    if (name == "metadata.json")
    {
      const std::string key = "\"recording_end\": \"";
      const size_t from = bytes.find(key);
      if (from != std::string::npos)
      {
        const size_t value = from + key.size();
        bytes.erase(value, bytes.find('"', value) - value);
      }
    }
  }
  return out;
}

::testing::AssertionResult sameOnDisk(const Listing& expected, const Listing& actual)
{
  std::string what;
  for (const auto& [name, bytes] : expected)
  {
    const auto it = actual.find(name);
    if (it == actual.end())
    {
      what += "\n  " + name + " is missing";
    }
    else if (it->second != bytes)
    {
      const auto diff = std::mismatch(bytes.begin(), bytes.end(), it->second.begin(),
                                      it->second.end());
      what += "\n  " + name + " differs at byte " + std::to_string(diff.first - bytes.begin()) +
              " (" + std::to_string(bytes.size()) + " bytes, here " +
              std::to_string(it->second.size()) + ")";
    }
  }
  for (const auto& [name, bytes] : actual)
  {
    if (expected.count(name) == 0)
    {
      what += "\n  " + name + " is one too many (" + std::to_string(bytes.size()) + " bytes)";
    }
  }
  if (!what.empty())
  {
    return ::testing::AssertionFailure() << what;
  }
  return ::testing::AssertionSuccess();
}

std::string textOf(const WriterStats& s)
{
  std::ostringstream out;
  out << "bytes " << s.bytes_written << ", events " << s.events_written << ", segments "
      << s.segments_created << ", trades " << s.trades_written << ", books "
      << s.book_updates_written << ", option quotes " << s.option_quotes_written << ", blocks "
      << s.blocks_written << ", uncompressed " << s.uncompressed_bytes << ", compressed "
      << s.compressed_bytes;
  return out.str();
}

// The state a writer shows, with its paths relative to the directory.
std::string stateOf(BinaryLogWriter& w, const fs::path& dir)
{
  std::ostringstream out;
  out << textOf(w.stats()) << "\nat "
      << w.currentSegmentPath().lexically_relative(dir).generic_string() << "\nfailed "
      << w.failed() << "\nmetadata ";
  if (const auto* m = w.metadata())
  {
    out << m->recording_id << "/" << m->description << "/" << m->symbols.size() << "/"
        << m->custom.size() << "/" << m->has_trades << m->has_book_snapshots << m->has_book_deltas
        << m->has_book_tops;
  }
  else
  {
    out << "none";
  }
  return out.str();
}

enum class Move
{
  Construct,
  Assign,
};

// ---- fixture ---------------------------------------------------------------

class ReplayWriterMove : public SegmentFilesTest
{
 protected:
  // `from` moved to a new writer. One that is assigned to had no recording.
  std::unique_ptr<BinaryLogWriter> moved(BinaryLogWriter& from, Move how) const
  {
    if (how == Move::Construct)
    {
      return std::make_unique<BinaryLogWriter>(std::move(from));
    }
    auto to = std::make_unique<BinaryLogWriter>(WriterConfig{.output_dir = _dir / "unused"});
    *to = std::move(from);
    return to;
  }

  struct Reference
  {
    Listing files;
    std::string stats;
    int calls{0};
  };

  // The recording by one writer that ends after `events` of them.
  Reference recordedByOne(const Variant& variant, const Events& all, int events = kEvents) const
  {
    Reference out;
    const fs::path dir = fresh("one");
    {
      BinaryLogWriter w(configOf(variant, dir, &out.calls));
      steps(w, 0, events, all);
      w.close();
      EXPECT_FALSE(w.failed());
      out.stats = textOf(w.stats());
    }
    out.files = onDisk(dir);
    return out;
  }
};

class MovedRecording : public ReplayWriterMove, public ::testing::WithParamInterface<Variant>
{
};

INSTANTIATE_TEST_SUITE_P(Each, MovedRecording, ::testing::ValuesIn(variants()),
                         [](const auto& info)
                         { return info.param.name; });

// ---- the new writer goes on ------------------------------------------------

// Before the first event, after each one, and after the last.
TEST_P(MovedRecording, IsTheSameWhereverItIsMoved)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);
  if (variant.rotates)
  {
    ASSERT_GE(one.files.size(), 4u) << "three files and metadata.json";
  }
  ASSERT_EQ(one.files.count("metadata.json"), 1u);

  for (const Move how : {Move::Construct, Move::Assign})
  {
    for (int at = 0; at <= kEvents; ++at)
    {
      SCOPED_TRACE((how == Move::Construct ? "constructed at " : "assigned at ") +
                   std::to_string(at));
      const fs::path dir = fresh("moved");
      int calls = 0;
      auto a = std::make_unique<BinaryLogWriter>(configOf(variant, dir, &calls));
      steps(*a, 0, at, events);
      const std::string before = stateOf(*a, dir);
      const Listing files = listing(dir);

      const auto b = moved(*a, how);
      ASSERT_EQ(stateOf(*b, dir), before);
      a.reset();
      ASSERT_EQ(listing(dir), files) << "written by the move or by the old writer";

      steps(*b, at, kEvents, events);
      b->close();
      ASSERT_FALSE(b->failed());
      ASSERT_EQ(textOf(b->stats()), one.stats);
      ASSERT_EQ(calls, one.calls);
      ASSERT_TRUE(sameOnDisk(one.files, onDisk(dir)));
      ASSERT_EQ(onDisk(_dir / "unused"), Listing{});
    }
  }
}

TEST_P(MovedRecording, IsTheSameWhenItIsMovedBeforeEveryEvent)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);

  const fs::path dir = fresh("moved");
  int calls = 0;
  auto w = std::make_unique<BinaryLogWriter>(configOf(variant, dir, &calls));
  // The old ones live as long as the recording does.
  std::vector<std::unique_ptr<BinaryLogWriter>> old;
  for (int i = 0; i < kEvents; ++i)
  {
    auto next = moved(*w, i % 2 == 0 ? Move::Construct : Move::Assign);
    old.push_back(std::move(w));
    w = std::move(next);
    step(*w, i, events);
  }
  w->close();
  EXPECT_FALSE(w->failed());
  EXPECT_EQ(textOf(w->stats()), one.stats);
  old.clear();
  EXPECT_TRUE(sameOnDisk(one.files, onDisk(dir)));
}

// The end without close(), in the destructor.
TEST_P(MovedRecording, EndsInTheDestructorOfTheNewWriter)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  // Whole blocks, and one half full.
  for (const int end : {0, 1, 40, 45, kEvents})
  {
    SCOPED_TRACE(end);
    const Reference one = recordedByOne(variant, events, end);
    const fs::path dir = fresh("moved");
    int calls = 0;
    {
      BinaryLogWriter a(configOf(variant, dir, &calls));
      steps(a, 0, end, events);
      const BinaryLogWriter b(std::move(a));
    }
    EXPECT_TRUE(sameOnDisk(one.files, onDisk(dir)));
  }
}

// The only event out of order is the first one after the move, so the new
// writer has to know the last time the old one saw.
TEST_F(ReplayWriterMove, AnEventBeforeTheLastOneOfTheOldWriterIsNoticed)
{
  for (const auto compression : kCompressions)
  {
    const Variant variant{.name = nameOf(compression), .compression = compression, .rotates = false};
    for (int at = 1; at < 4 * kBlock; ++at)
    {
      SCOPED_TRACE(variant.name + " at " + std::to_string(at));
      Events events = tape(kEvents);
      // Before all of the last block, so that sorting one block does not mend it.
      events[static_cast<size_t>(at)] = eventAt(kBase - kStep, at);
      const Reference one = recordedByOne(variant, events);
      // An event that goes back within the first block is sorted into it.
      const bool sorted = compression == CompressionType::LZ4 && at < kBlock;
      ASSERT_EQ(headerIn(one.files.at("tape.lrvx")).flags & SegmentFlags::Sorted,
                sorted ? SegmentFlags::Sorted : 0);

      const fs::path dir = fresh("moved");
      int calls = 0;
      BinaryLogWriter a(configOf(variant, dir, &calls));
      steps(a, 0, at, events);
      BinaryLogWriter b(std::move(a));
      steps(b, at, kEvents, events);
      b.close();
      ASSERT_TRUE(sameOnDisk(one.files, onDisk(dir)));
    }
  }
}

// Names from the clock, one file.
TEST_F(ReplayWriterMove, ARecordingWithANameFromTheClockStaysInItsFile)
{
  const Events events = tape(kEvents);
  for (const int at : {0, 1, 45, kEvents})
  {
    SCOPED_TRACE(at);
    const fs::path expected = fresh("one");
    {
      BinaryLogWriter w(WriterConfig{.output_dir = expected, .index_interval = kBlock});
      for (const auto& ev : events)
      {
        ASSERT_TRUE(writeEvent(w, ev));
      }
    }
    const fs::path dir = fresh("moved");
    {
      BinaryLogWriter a(WriterConfig{.output_dir = dir, .index_interval = kBlock});
      for (int i = 0; i < at; ++i)
      {
        ASSERT_TRUE(writeEvent(a, events[static_cast<size_t>(i)]));
      }
      BinaryLogWriter b(std::move(a));
      for (int i = at; i < kEvents; ++i)
      {
        ASSERT_TRUE(writeEvent(b, events[static_cast<size_t>(i)]));
      }
    }
    const Listing want = onDisk(expected);
    const Listing got = onDisk(dir);
    ASSERT_EQ(want.size(), 1u);
    ASSERT_EQ(got.size(), 1u) << "no metadata.json was asked for either";
    EXPECT_EQ(got.begin()->second, want.begin()->second);
  }
}

// The second file cannot be opened, a directory has its name.
TEST_F(ReplayWriterMove, ThatSomethingFailedIsNotForgotten)
{
  const Events events = tape(kEvents);
  const auto config = [](const fs::path& dir)
  {
    fs::create_directories(dir / "part2.lrvx");
    return WriterConfig{
        .output_dir = dir,
        .max_segment_bytes = 2000,
        .index_interval = kBlock,
        .rotation_callback = [](void*, const fs::path& out, uint32_t number)
        { return out / ("part" + std::to_string(number) + ".lrvx"); }};
  };
  const auto record = [&](BinaryLogWriter& w, int from, int to, std::vector<bool>& written)
  {
    for (int i = from; i < to; ++i)
    {
      written.push_back(writeEvent(w, events[static_cast<size_t>(i)]));
    }
  };

  const fs::path expected = fresh("one");
  std::vector<bool> written_by_one;
  std::string stats;
  int first_lost = 0;
  {
    BinaryLogWriter w(config(expected));
    record(w, 0, kEvents, written_by_one);
    w.close();
    ASSERT_TRUE(w.failed());
    stats = textOf(w.stats());
    first_lost = static_cast<int>(
        std::find(written_by_one.begin(), written_by_one.end(), false) - written_by_one.begin());
    ASSERT_GT(first_lost, 0);
    ASSERT_LT(first_lost, kEvents);
  }

  for (const Move how : {Move::Construct, Move::Assign})
  {
    for (const int at : {0, first_lost, first_lost + 1, kEvents})
    {
      SCOPED_TRACE((how == Move::Construct ? "constructed at " : "assigned at ") +
                   std::to_string(at));
      const fs::path dir = fresh("moved");
      std::vector<bool> written;
      BinaryLogWriter a(config(dir));
      record(a, 0, at, written);
      const bool failed = a.failed();
      EXPECT_EQ(failed, at > first_lost);
      const auto b = moved(a, how);
      EXPECT_EQ(b->failed(), failed);
      record(*b, at, kEvents, written);
      b->close();
      EXPECT_TRUE(b->failed());
      EXPECT_EQ(textOf(b->stats()), stats);
      EXPECT_EQ(written, written_by_one);
      EXPECT_TRUE(sameOnDisk(onDisk(expected), onDisk(dir)));
    }
  }
}

// Moved after close(), and then used as a closed writer may be.
TEST_P(MovedRecording, IsTheSameWhenItIsMovedAfterItsEnd)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  for (const int end : {0, 45, kEvents})
  {
    const fs::path expected = fresh("one");
    int expected_calls = 0;
    BinaryLogWriter w(configOf(variant, expected, &expected_calls));
    steps(w, 0, end, events);
    w.close();
    const Listing at_the_end = onDisk(expected);

    for (const Move how : {Move::Construct, Move::Assign})
    {
      SCOPED_TRACE((how == Move::Construct ? "constructed at " : "assigned at ") +
                   std::to_string(end));
      const fs::path dir = fresh("moved");
      int calls = 0;
      {
        BinaryLogWriter a(configOf(variant, dir, &calls));
        steps(a, 0, end, events);
        a.close();
        const std::string before = stateOf(a, dir);
        const Listing files = listing(dir);
        const auto b = moved(a, how);
        EXPECT_EQ(stateOf(*b, dir), before);
        EXPECT_EQ(listing(dir), files);
        b->close();
        EXPECT_TRUE(sameOnDisk(at_the_end, onDisk(dir)));
      }
      EXPECT_TRUE(sameOnDisk(at_the_end, onDisk(dir)));
      EXPECT_EQ(calls, expected_calls);
    }
  }
}

// A vector moves its elements when it grows.
TEST_F(ReplayWriterMove, WritersInAVectorThatGrows)
{
  const Variant variant{.name = "lz4", .compression = CompressionType::LZ4, .in_order = false};
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);

  int calls = 0;
  std::vector<BinaryLogWriter> writers;
  std::vector<int> written;
  while (written.empty() || written.back() < kEvents)
  {
    if (writers.size() < 6)
    {
      const fs::path dir = fresh("moved" + std::to_string(writers.size()));
      writers.emplace_back(configOf(variant, dir, &calls));
      written.push_back(0);
    }
    for (size_t k = 0; k < writers.size(); ++k)
    {
      for (int i = 0; i < 5 && written[k] < kEvents; ++i)
      {
        step(writers[k], written[k]++, events);
      }
    }
  }
  writers.clear();
  for (size_t k = 0; k < written.size(); ++k)
  {
    EXPECT_TRUE(sameOnDisk(one.files, onDisk(_dir / ("moved" + std::to_string(k))))) << k;
  }
}

// ---- the old writer --------------------------------------------------------

// The recording is complete and taken away, and then the old writer goes. What
// it writes is all there is.
TEST_P(MovedRecording, LeavesAnOldWriterThatWritesNothing)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  for (const int at : {0, 1, kBlock, kBlock + 3, 45, kEvents})
  {
    for (const Move how : {Move::Construct, Move::Assign})
    {
      for (const bool closed : {false, true})
      {
        SCOPED_TRACE(std::to_string(at) + (how == Move::Construct ? ", constructed" : ", assigned") +
                     (closed ? ", closed" : ", destroyed"));
        const fs::path dir = fresh("moved");
        int calls = 0;
        auto a = std::make_unique<BinaryLogWriter>(configOf(variant, dir, &calls));
        steps(*a, 0, at, events);
        auto b = moved(*a, how);
        steps(*b, at, kEvents, events);
        b.reset();

        fresh("moved");
        const int calls_before = calls;
        if (closed)
        {
          a->close();
          EXPECT_EQ(listing(dir), Listing{});
        }
        a.reset();
        EXPECT_EQ(listing(dir), Listing{});
        EXPECT_EQ(calls, calls_before);
      }
    }
  }
}

TEST_P(MovedRecording, LeavesAnOldWriterThatCanBeAssignedToAgain)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);
  for (const int at : {0, kBlock + 3, 45})
  {
    for (const bool closed : {false, true})
    {
      SCOPED_TRACE(std::to_string(at) + (closed ? ", closed in between" : ""));
      const fs::path first = fresh("first");
      const fs::path second = fresh("second");
      int first_calls = 0;
      int second_calls = 0;
      {
        BinaryLogWriter a(configOf(variant, first, &first_calls));
        steps(a, 0, at, events);
        BinaryLogWriter b(std::move(a));
        if (closed)
        {
          a.close();
        }
        a = BinaryLogWriter(configOf(variant, second, &second_calls));
        // Both at once, so that nothing they share would go unnoticed.
        for (int i = 0; i < kEvents; ++i)
        {
          step(a, i, events);
          if (i >= at)
          {
            step(b, i, events);
          }
        }
        a.close();
        EXPECT_EQ(textOf(a.stats()), one.stats);
        b.close();
        EXPECT_EQ(textOf(b.stats()), one.stats);
      }
      EXPECT_TRUE(sameOnDisk(one.files, onDisk(first)));
      EXPECT_TRUE(sameOnDisk(one.files, onDisk(second)));
    }
  }
}

// The recording goes away and comes back.
TEST_P(MovedRecording, CanComeBackToTheOldWriter)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);
  const fs::path dir = fresh("moved");
  int calls = 0;
  {
    BinaryLogWriter a(configOf(variant, dir, &calls));
    steps(a, 0, 30, events);
    BinaryLogWriter b(std::move(a));
    steps(b, 30, 45, events);
    a = std::move(b);
    steps(a, 45, kEvents, events);
  }
  EXPECT_TRUE(sameOnDisk(one.files, onDisk(dir)));
}

// ---- the writer that is assigned to ----------------------------------------

TEST_P(MovedRecording, AssignedToAWriterClosesTheRecordingOfThatOneFirst)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);
  for (const int own : {0, 1, kBlock, 45, kEvents})
  {
    SCOPED_TRACE(own);
    const Reference ended = recordedByOne(variant, events, own);
    const fs::path mine = fresh("mine");
    const fs::path theirs = fresh("theirs");
    int my_calls = 0;
    int their_calls = 0;
    {
      BinaryLogWriter to(configOf(variant, mine, &my_calls));
      steps(to, 0, own, events);
      BinaryLogWriter from(configOf(variant, theirs, &their_calls));
      steps(from, 0, 37, events);
      to = std::move(from);
      EXPECT_TRUE(sameOnDisk(ended.files, onDisk(mine))) << "complete when it is assigned to";
      steps(to, 37, kEvents, events);
      to.close();
      EXPECT_EQ(textOf(to.stats()), one.stats);
    }
    EXPECT_TRUE(sameOnDisk(ended.files, onDisk(mine)));
    EXPECT_TRUE(sameOnDisk(one.files, onDisk(theirs)));
  }
}

// Closed by its user before.
TEST_P(MovedRecording, AssignedToAWriterThatIsClosedLeavesTheRecordingOfThatOne)
{
  const Variant& variant = GetParam();
  const Events events = eventsOf(variant);
  const Reference one = recordedByOne(variant, events);
  const Reference ended = recordedByOne(variant, events, 45);
  const fs::path mine = fresh("mine");
  const fs::path theirs = fresh("theirs");
  int my_calls = 0;
  int their_calls = 0;
  {
    BinaryLogWriter to(configOf(variant, mine, &my_calls));
    steps(to, 0, 45, events);
    to.close();
    BinaryLogWriter from(configOf(variant, theirs, &their_calls));
    steps(from, 0, 37, events);
    to = std::move(from);
    EXPECT_TRUE(sameOnDisk(ended.files, onDisk(mine)));
    steps(to, 37, kEvents, events);
  }
  EXPECT_TRUE(sameOnDisk(ended.files, onDisk(mine)));
  EXPECT_TRUE(sameOnDisk(one.files, onDisk(theirs)));
}

// The new writer had metadata of its own, or none: it takes that of the old one.
TEST_F(ReplayWriterMove, TheMetadataIsThatOfTheOldWriter)
{
  for (const bool old_has : {false, true})
  {
    for (const bool new_has : {false, true})
    {
      SCOPED_TRACE(std::string(old_has ? "one with" : "one without") + " to " +
                   (new_has ? "one with" : "one without"));
      const fs::path mine = fresh("mine");
      const fs::path theirs = fresh("theirs");
      WriterConfig to_config{.output_dir = mine, .output_filename = "tape.lrvx"};
      WriterConfig from_config{.output_dir = theirs, .output_filename = "tape.lrvx"};
      if (new_has)
      {
        to_config.metadata = RecordingMetadata{.recording_id = "mine"};
      }
      if (old_has)
      {
        from_config.metadata = RecordingMetadata{.recording_id = "theirs"};
      }
      {
        BinaryLogWriter to(to_config);
        BinaryLogWriter from(from_config);
        EXPECT_TRUE(writeEvent(from, tradeAt(kBase, 0, 1)));
        to = std::move(from);
        ASSERT_EQ(to.metadata() != nullptr, old_has);
        EXPECT_EQ(from.metadata(), nullptr) << "it is not with both";
        EXPECT_TRUE(writeEvent(to, tradeAt(kBase + kStep, 1, 1)));
      }
      EXPECT_TRUE(holds(theirs / "tape.lrvx",
                        printsOf({tradeAt(kBase, 0, 1), tradeAt(kBase + kStep, 1, 1)})));
      const auto got = RecordingMetadata::load(RecordingMetadata::metadataPath(theirs));
      ASSERT_EQ(got.has_value(), old_has);
      if (old_has)
      {
        EXPECT_EQ(got->recording_id, "theirs");
        EXPECT_EQ(got->total_trades, 2u);
      }
      EXPECT_FALSE(fs::exists(mine / "tape.lrvx"));
    }
  }
}

}  // namespace
