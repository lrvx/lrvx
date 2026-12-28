/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Reading an uncompressed segment frame by frame with BinaryLogIterator: which
// events come out, where each one came from, how many bytes were consumed and
// how the read ends. The segments are put together byte by byte, and what the
// iterator reports is compared after every call with a walk over the same
// bytes in memory (Reference). How the iterator reads the file is its own
// business, so frames are laid across every offset a block of the file could
// plausibly end at.

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include "support/segment_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;

namespace
{

constexpr size_t kDataStart = sizeof(SegmentHeader);
constexpr size_t kFrameHeader = sizeof(FrameHeader);
constexpr size_t kTradeFrame = kFrameHeader + sizeof(TradeRecord);
constexpr size_t kLargestPayload = 10u * 1024u * 1024u;

// The offsets a reader's blocks can end at: multiples of these, counted from
// the start of the file or from the end of the segment header.
constexpr std::array<size_t, 9> kBlocks{4096, 8192, 16384, 32768, 65536,
                                        131072, 262144, 524288, 1048576};
constexpr std::array<size_t, 2> kOrigins{0, kDataStart};

constexpr uint8_t kTrade = static_cast<uint8_t>(EventType::Trade);
constexpr uint8_t kSnapshot = static_cast<uint8_t>(EventType::BookSnapshot);
constexpr uint8_t kDelta = static_cast<uint8_t>(EventType::BookDelta);
constexpr uint8_t kQuote = static_cast<uint8_t>(EventType::OptionQuote);
constexpr uint8_t kPool = static_cast<uint8_t>(EventType::PoolState);
constexpr uint8_t kTop = static_cast<uint8_t>(EventType::BookTop);
constexpr uint8_t kStranger = 200;  // no such type

// ---- bytes ------------------------------------------------------------------

template <typename T>
void put(std::string& out, const T& value)
{
  out.append(reinterpret_cast<const char*>(&value), sizeof(value));
}

template <typename T>
T get(std::string_view bytes, size_t at)
{
  T value{};
  std::memcpy(&value, bytes.data() + at, sizeof(value));
  return value;
}

using Rng = std::mt19937_64;

size_t below(Rng& rng, size_t n) { return static_cast<size_t>(rng() % n); }

std::string noise(Rng& rng, size_t n)
{
  std::string out(n, '\0');
  for (size_t at = 0; at < n; at += sizeof(uint64_t))
  {
    const uint64_t word = rng();
    std::memcpy(out.data() + at, &word, std::min(sizeof(word), n - at));
  }
  return out;
}

// ---- records and frames -----------------------------------------------------

// Records of random bytes, so that every field of them counts in a comparison.

std::string tradeRecord(Rng& rng) { return noise(rng, sizeof(TradeRecord)); }
std::string quoteRecord(Rng& rng) { return noise(rng, sizeof(OptionQuoteRecord)); }

std::string bookRecord(Rng& rng, size_t bids, size_t asks)
{
  std::string out = noise(rng, sizeof(BookRecordHeader) + (bids + asks) * sizeof(BookLevel));
  auto header = get<BookRecordHeader>(out, 0);
  header.bid_count = static_cast<uint16_t>(bids);
  header.ask_count = static_cast<uint16_t>(asks);
  std::memcpy(out.data(), &header, sizeof(header));
  return out;
}

std::string poolRecord(Rng& rng, size_t payload)
{
  std::string out = noise(rng, sizeof(PoolStateRecordHeader) + payload);
  auto header = get<PoolStateRecordHeader>(out, 0);
  header.payload_len = static_cast<uint32_t>(payload);
  std::memcpy(out.data(), &header, sizeof(header));
  return out;
}

std::string at(int64_t ts, std::string record)
{
  std::memcpy(record.data(), &ts, sizeof(ts));
  return record;
}

std::string shortBy(size_t n, std::string record)
{
  record.resize(record.size() - n);
  return record;
}

enum class Crc
{
  Right,
  Wrong
};

std::string frame(uint8_t type, const std::string& payload, Crc crc = Crc::Right)
{
  FrameHeader header{};
  header.size = static_cast<uint32_t>(payload.size());
  header.crc32 = Crc32::compute(payload.data(), payload.size());
  if (crc == Crc::Wrong)
  {
    header.crc32 ^= 0x5A5A5A5Au;
  }
  header.type = type;
  std::string out;
  out.reserve(kFrameHeader + payload.size());
  put(out, header);
  return out + payload;
}

std::string tradeFrame(Rng& rng) { return frame(kTrade, tradeRecord(rng)); }

// The header of a frame that claims `size` bytes of payload.
std::string claim(size_t size)
{
  FrameHeader header{};
  header.size = static_cast<uint32_t>(size);
  header.type = kPool;
  std::string out;
  put(out, header);
  return out;
}

// An event of any type, mostly small.
std::string eventFrame(Rng& rng)
{
  switch (below(rng, 16))
  {
    case 0:
    case 1:
      return frame(kQuote, quoteRecord(rng));
    case 2:
    case 3:
      return frame(kTop, bookRecord(rng, 1, 1));
    case 4:
    {
      const size_t bids = below(rng, 200);
      return frame(kSnapshot, bookRecord(rng, bids, below(rng, 200)));
    }
    case 5:
    {
      const size_t bids = below(rng, 3);
      return frame(kDelta, bookRecord(rng, bids, below(rng, 3)));
    }
    case 6:  // bytes behind the record belong to the frame and to no event
    {
      std::string record = tradeRecord(rng);
      return frame(kTrade, record + noise(rng, 1 + below(rng, 40)));
    }
    case 7:
      return frame(kPool, poolRecord(rng, below(rng, 100)));
    case 8:
      return frame(kPool, poolRecord(rng, below(rng, 6'000)));
    case 9:
      return frame(kPool, poolRecord(rng, below(rng, below(rng, 8) == 0 ? 80'000 : 20)));
    default:
      return tradeFrame(rng);
  }
}

// A frame that is no event, for any of the reasons there are.
std::string skippedFrame(Rng& rng)
{
  constexpr std::array<uint8_t, 4> kStrangers{0, 7, kStranger, 255};
  const uint8_t stranger = kStrangers[below(rng, kStrangers.size())];
  switch (below(rng, 8))
  {
    case 0:
      return frame(stranger, noise(rng, below(rng, 100)));
    case 1:
      return frame(stranger, "");
    case 2:
      return frame(stranger, noise(rng, 20), Crc::Wrong);
    case 3:
      return frame(kTrade, tradeRecord(rng), Crc::Wrong);
    case 4:
      return frame(static_cast<uint8_t>(1 + below(rng, 6)), "");
    case 5:
      return frame(kTrade, shortBy(1, tradeRecord(rng)));
    case 6:
      return frame(kSnapshot, shortBy(1, bookRecord(rng, 2, 3)));
    default:
      return frame(kPool, shortBy(1, poolRecord(rng, 30)));
  }
}

// ---- a segment put together in memory ---------------------------------------

struct Image
{
  std::string bytes;
  std::vector<uint64_t> frames;  // where each one starts

  Image() { put(bytes, SegmentHeader{}); }

  uint64_t end() const { return bytes.size(); }

  void add(const std::string& frame)
  {
    frames.push_back(end());
    bytes += frame;
  }

  // One event up to `offset`, so that the next frame starts there.
  void fillTo(Rng& rng, uint64_t offset)
  {
    add(frame(kPool, poolRecord(rng, offset - end() - kFrameHeader - sizeof(PoolStateRecordHeader))));
    ASSERT_EQ(end(), offset);
  }

  void editHeader(const std::function<void(SegmentHeader&)>& edit)
  {
    SegmentHeader header = headerIn(bytes);
    edit(header);
    std::memcpy(bytes.data(), &header, sizeof(header));
  }

  // Says that the data ends at `offset`, whatever is there.
  void indexAt(uint64_t offset)
  {
    editHeader(
        [offset](SegmentHeader& header)
        {
          header.flags |= SegmentFlags::HasIndex;
          header.index_offset = offset;
        });
  }

  // Ends the data here and puts an index with these entries behind it.
  void close(const std::vector<IndexEntry>& entries)
  {
    indexAt(end());
    SegmentIndexHeader index{};
    index.entry_count = static_cast<uint32_t>(entries.size());
    index.crc32 = Crc32::compute(entries.data(), entries.size() * sizeof(IndexEntry));
    put(bytes, index);
    for (const IndexEntry& entry : entries)
    {
      put(bytes, entry);
    }
  }

  // An index with an entry for every `interval`-th frame.
  std::vector<IndexEntry> entries(size_t interval) const
  {
    std::vector<IndexEntry> out;
    for (size_t i = 0; i < frames.size(); i += interval)
    {
      out.push_back({get<int64_t>(bytes, frames[i] + kFrameHeader), frames[i]});
    }
    return out;
  }
};

// ---- what the iterator has to report ----------------------------------------

// Bytes of a payload that make up its record, or nothing when it does not hold
// a whole one.
std::optional<size_t> recordIn(uint8_t type, std::string_view payload)
{
  size_t need = 0;
  if (type == kTrade)
  {
    need = 48;
  }
  else if (type == kQuote)
  {
    need = 112;
  }
  else if (type == kPool)
  {
    need = 32;
    if (payload.size() >= need)
    {
      need += get<PoolStateRecordHeader>(payload, 0).payload_len;
    }
  }
  else
  {
    need = 40;
    if (payload.size() >= need)
    {
      const auto header = get<BookRecordHeader>(payload, 0);
      need += 16 * (size_t{header.bid_count} + header.ask_count);
    }
  }
  return payload.size() >= need ? std::optional<size_t>(need) : std::nullopt;
}

struct Report
{
  uint64_t last_offset{0};
  uint64_t consumed{0};
  uint64_t crc_errors{0};
  uint64_t unknown{0};
  bool truncated{false};
};

// Walks the frames of a segment that is in memory as a whole.
class Reference
{
 public:
  explicit Reference(std::string bytes) : _bytes(std::move(bytes)), _header(headerIn(_bytes)) {}

  // The next event as printOf() gives it, or nothing.
  std::optional<std::string> next()
  {
    while (!_report.truncated && !(_header.hasIndex() && _pos >= _header.index_offset))
    {
      const uint64_t left = _pos < _bytes.size() ? _bytes.size() - _pos : 0;
      const bool has_header = left >= kFrameHeader;
      const auto header = has_header ? get<FrameHeader>(_bytes, _pos) : FrameHeader{};
      if (header.size > kLargestPayload)
      {
        _report.truncated = true;
        break;
      }
      if (!has_header || left < kFrameHeader + header.size)
      {
        _report.truncated = _header.hasIndex();
        break;
      }
      const auto payload = std::string_view(_bytes).substr(_pos + kFrameHeader, header.size);
      _report.last_offset = _pos;
      _report.consumed += kFrameHeader + header.size;
      _pos += kFrameHeader + header.size;

      if (_verify && Crc32::compute(payload.data(), payload.size()) != header.crc32)
      {
        ++_report.crc_errors;
      }
      else if (header.type < 1 || header.type > 6)
      {
        ++_report.unknown;
      }
      else if (const auto record = recordIn(header.type, payload))
      {
        return std::string(1, static_cast<char>(header.type)).append(payload.substr(0, *record));
      }
      else
      {
        ++_report.crc_errors;
      }
    }
    return std::nullopt;
  }

  void moveTo(uint64_t offset) { _pos = offset; }
  void grow(const std::string& bytes) { _bytes += bytes; }
  void verifyCrc(bool verify) { _verify = verify; }
  const Report& report() const { return _report; }

 private:
  std::string _bytes;
  SegmentHeader _header;
  uint64_t _pos{kDataStart};
  bool _verify{true};
  Report _report;
};

// An iterator and the reference for its file, taking every step together.
class Checked
{
 public:
  Checked(const fs::path& path, std::string bytes) : _iter(path), _ref(std::move(bytes)) {}

  ::testing::AssertionResult step()
  {
    const auto expected = _ref.next();
    const bool got = _iter.next(_event);
    if (got != expected.has_value())
    {
      return failure() << "next() returned " << got << ", expected " << expected.has_value();
    }
    _ended = !got;
    if (got)
    {
      ++_events;
      if (_event.timestamp_ns != get<int64_t>(*expected, 1))
      {
        return failure() << "timestamp " << _event.timestamp_ns << ", expected "
                         << get<int64_t>(*expected, 1);
      }
      if (printOf(_event) != *expected)
      {
        return failure() << "the record is not the one in the file";
      }
      const bool book = _event.type == EventType::BookSnapshot ||
                        _event.type == EventType::BookDelta || _event.type == EventType::BookTop;
      if (!book && !(_event.bids.empty() && _event.asks.empty()))
      {
        return failure() << "book levels on an event that is no book";
      }
    }
    return sameReport();
  }

  ::testing::AssertionResult sameReport()
  {
    const Report& want = _ref.report();
    if (_iter.lastEventOffset() != want.last_offset)
    {
      return failure() << "lastEventOffset " << _iter.lastEventOffset() << ", expected "
                       << want.last_offset;
    }
    if (_iter.bytesConsumed() != want.consumed)
    {
      return failure() << "bytesConsumed " << _iter.bytesConsumed() << ", expected "
                       << want.consumed;
    }
    if (_iter.crcErrors() != want.crc_errors)
    {
      return failure() << "crcErrors " << _iter.crcErrors() << ", expected " << want.crc_errors;
    }
    if (_iter.unknownFramesSkipped() != want.unknown)
    {
      return failure() << "unknownFramesSkipped " << _iter.unknownFramesSkipped() << ", expected "
                       << want.unknown;
    }
    if (_iter.truncated() != want.truncated)
    {
      return failure() << "truncated " << _iter.truncated() << ", expected " << want.truncated;
    }
    return ::testing::AssertionSuccess();
  }

  // Exactly this many events.
  ::testing::AssertionResult read(size_t events)
  {
    for (size_t i = 0; i < events; ++i)
    {
      if (const auto result = step(); !result)
      {
        return result;
      }
      if (_ended)
      {
        return failure() << "the read ended " << events - i << " events early";
      }
    }
    return ::testing::AssertionSuccess();
  }

  // To the end, where next() goes on returning false.
  ::testing::AssertionResult drain()
  {
    do
    {
      if (const auto result = step(); !result)
      {
        return result;
      }
    } while (!_ended);
    for (int again = 0; again < 2; ++again)
    {
      if (auto result = step(); !result)
      {
        return result << " (after the end)";
      }
    }
    return ::testing::AssertionSuccess();
  }

  ::testing::AssertionResult seek(uint64_t offset)
  {
    if (!_iter.seekToFileOffset(offset))
    {
      return failure() << "seekToFileOffset(" << offset << ") failed";
    }
    _ref.moveTo(offset);
    _ended = false;
    return sameReport();
  }

  // Whether the last step found no event, and no seek came after it.
  bool ended() const { return _ended; }
  size_t events() const { return _events; }
  const Report& report() const { return _ref.report(); }
  const ReplayEvent& event() const { return _event; }
  BinaryLogIterator& iter() { return _iter; }
  Reference& ref() { return _ref; }

  void verifyCrc(bool verify)
  {
    _iter.setVerifyCrc(verify);
    _ref.verifyCrc(verify);
  }

 private:
  ::testing::AssertionResult failure() const
  {
    return ::testing::AssertionFailure() << "after " << _events << " events: ";
  }

  BinaryLogIterator _iter;
  Reference _ref;
  ReplayEvent _event;  // one for the whole read, as the readers have it
  size_t _events{0};
  bool _ended{false};
};

// The collector's side of a segment that is still being written.
class Collector
{
 public:
  explicit Collector(const fs::path& path) : _out(path, std::ios::binary | std::ios::app) {}

  void append(const std::string& bytes, Checked& reader)
  {
    _out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    _out.flush();
    ASSERT_TRUE(_out.good());
    reader.ref().grow(bytes);
  }

 private:
  std::ofstream _out;
};

class UncompressedSegmentReadTest : public SegmentFilesTest
{
 protected:
  fs::path write(const std::string& bytes) const
  {
    const fs::path path = _dir / "segment.lrvx";
    spit(path, bytes);
    return path;
  }
};

// ---- content ----------------------------------------------------------------

TEST_F(UncompressedSegmentReadTest, RandomSegmentsReadAsTheyWereWritten)
{
  for (uint64_t seed = 1; seed <= 4; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    Rng rng(seed);
    Image image;
    constexpr size_t kFrames = 1'200;
    const size_t large = below(rng, kFrames);
    const size_t huge = below(rng, kFrames);
    for (size_t i = 0; i < kFrames; ++i)
    {
      if (i % 100 == 50)
      {
        for (size_t run = below(rng, 60); run > 0; --run)
        {
          image.add(skippedFrame(rng));
        }
      }
      image.add(below(rng, 10) == 0 ? skippedFrame(rng) : eventFrame(rng));
      if (i == large)
      {
        image.add(frame(kPool, poolRecord(rng, 300'000 + below(rng, 400'000))));
      }
      if (i == huge)
      {
        image.add(frame(kPool, poolRecord(rng, (3u << 20) + below(rng, 1'000))));
      }
    }
    const uint64_t data = image.end() - kDataStart;

    {
      const fs::path path = write(image.bytes);
      Checked open_segment(path, image.bytes);
      ASSERT_TRUE(open_segment.drain());
      EXPECT_EQ(open_segment.report().consumed, data);
      EXPECT_FALSE(open_segment.report().truncated);
    }

    image.close({{0, kDataStart}});
    const fs::path path = write(image.bytes);
    Checked closed_segment(path, image.bytes);
    ASSERT_TRUE(closed_segment.drain());
    EXPECT_EQ(closed_segment.report().consumed, data);
    EXPECT_FALSE(closed_segment.report().truncated);
  }
}

// Around every offset a block can end at, four trades in a row, moved on by one
// byte each time until each byte of a frame has been the first one behind it.
TEST_F(UncompressedSegmentReadTest, FrameSplitAnywhereByTheEndOfABlock)
{
  for (size_t before = 0; before < kTradeFrame; ++before)
  {
    SCOPED_TRACE("trades start " + std::to_string(before) + " bytes before the end of a block");
    Rng rng(before);
    Image image;
    for (const size_t block : kBlocks)
    {
      image.fillTo(rng, block - before);
      for (int i = 0; i < 4; ++i)
      {
        image.add(tradeFrame(rng));
      }
    }
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 5 * kBlocks.size());
    EXPECT_EQ(reader.report().consumed, image.end() - kDataStart);
  }
}

// Small frames only, so that one block after another ends inside of one.
TEST_F(UncompressedSegmentReadTest, LongRunOfSmallFrames)
{
  constexpr size_t kTrades = 20'000;
  for (size_t shift = 0; shift < 4; ++shift)
  {
    SCOPED_TRACE("shift " + std::to_string(shift));
    Rng rng(shift);
    Image image;
    image.add(frame(kTrade, tradeRecord(rng) + noise(rng, shift)));
    for (size_t i = 1; i < kTrades; ++i)
    {
      image.add(tradeFrame(rng));
    }
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), kTrades);
    EXPECT_EQ(reader.report().consumed, kTrades * kTradeFrame + shift);
  }
}

// A frame around the size of a block, up to one whose payload alone is that
// size, as the first large frame of the read.
TEST_F(UncompressedSegmentReadTest, FrameAsLargeAsABlock)
{
  for (const size_t block : kBlocks)
  {
    for (size_t size = block - 1; size <= block + kFrameHeader + 1; ++size)
    {
      SCOPED_TRACE("frame of " + std::to_string(size));
      Rng rng(size);
      Image image;
      image.add(tradeFrame(rng));
      image.fillTo(rng, image.end() + size);
      image.add(tradeFrame(rng));
      const fs::path path = write(image.bytes);
      Checked reader(path, image.bytes);
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 3u);
    }
  }
}

// The second large frame begins when more than a block of what was read
// together with the first is still to be walked.
TEST_F(UncompressedSegmentReadTest, LargeFrameBehindALargerSkippedOne)
{
  constexpr size_t kLarge = size_t{3} << 20;
  for (const size_t rest : {size_t{70'000}, size_t{100'000}, size_t{250'000}})
  {
    SCOPED_TRACE(std::to_string(rest) + " bytes left");
    Rng rng(rest);
    Image image;
    image.add(frame(kPool, poolRecord(rng, kLarge), Crc::Wrong));
    const uint64_t first = image.end() - kDataStart;
    image.add(tradeFrame(rng));
    image.fillTo(rng, kDataStart + 2 * first - rest);
    image.add(frame(kPool, poolRecord(rng, 300'000)));
    image.add(tradeFrame(rng));
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 4u);
    EXPECT_EQ(reader.iter().crcErrors(), 1u);
  }
}

TEST_F(UncompressedSegmentReadTest, LargestFrameThereMayBe)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  image.add(frame(kPool, poolRecord(rng, kLargestPayload - sizeof(PoolStateRecordHeader))));
  image.add(tradeFrame(rng));
  const fs::path path = write(image.bytes);
  Checked reader(path, image.bytes);
  ASSERT_TRUE(reader.drain());
  EXPECT_EQ(reader.events(), 3u);
  EXPECT_EQ(reader.report().consumed, 2 * kTradeFrame + kFrameHeader + kLargestPayload);
  EXPECT_FALSE(reader.iter().truncated());
}

TEST_F(UncompressedSegmentReadTest, SegmentOfTheWriter)
{
  const Events events = tape(5'000);
  const fs::path path = _dir / "written.lrvx";
  ASSERT_NO_FATAL_FAILURE(writeSegment(path, events));
  const std::string bytes = slurp(path);
  ASSERT_TRUE(headerIn(bytes).hasIndex());

  Checked reader(path, bytes);
  ASSERT_TRUE(reader.drain());
  EXPECT_EQ(reader.events(), events.size());
  EXPECT_EQ(reader.iter().bytesConsumed(), headerIn(bytes).index_offset - kDataStart);
  EXPECT_FALSE(reader.iter().truncated());
  EXPECT_TRUE(holds(path, printsOf(events)));
}

TEST_F(UncompressedSegmentReadTest, FileShorterThanItsHeader)
{
  Image image;
  const fs::path path = write(image.bytes);
  {
    Checked empty(path, image.bytes);
    ASSERT_TRUE(empty.iter().isValid());
    ASSERT_TRUE(empty.drain());
    EXPECT_EQ(empty.events(), 0u);
    EXPECT_FALSE(empty.iter().truncated());
  }
  for (const size_t size : {size_t{63}, size_t{1}, size_t{0}})
  {
    fs::resize_file(path, size);
    BinaryLogIterator iter(path);
    ReplayEvent event;
    EXPECT_FALSE(iter.isValid()) << size;
    EXPECT_FALSE(iter.next(event)) << size;
    EXPECT_FALSE(iter.seekToFileOffset(kDataStart)) << size;
    EXPECT_FALSE(iter.truncated()) << size;
    EXPECT_EQ(iter.bytesConsumed(), 0u) << size;
  }
}

// ---- where the data ends ----------------------------------------------------

// What follows the index offset is laid out as events here, so that a read that
// goes past it has something to deliver.
TEST_F(UncompressedSegmentReadTest, ReadStopsAtTheIndex)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 20; ++i)
  {
    image.add(eventFrame(rng));
  }
  for (size_t kept = 0; kept < image.frames.size(); ++kept)
  {
    SCOPED_TRACE(std::to_string(kept) + " frames before the index");
    image.indexAt(image.frames[kept]);
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), kept);
    EXPECT_EQ(reader.report().consumed, image.frames[kept] - kDataStart);
    EXPECT_FALSE(reader.report().truncated);
  }
}

TEST_F(UncompressedSegmentReadTest, ReadStopsAtAnIndexAroundTheEndOfABlock)
{
  for (const size_t origin : kOrigins)
  {
    Rng rng(origin);
    Image image;
    for (const size_t block : kBlocks)
    {
      image.fillTo(rng, origin + block);
      image.add(tradeFrame(rng));
      image.add(tradeFrame(rng));
    }
    for (size_t b = 0; b < kBlocks.size(); ++b)
    {
      for (size_t trades = 0; trades < 3; ++trades)
      {
        const uint64_t index = origin + kBlocks[b] + trades * kTradeFrame;
        SCOPED_TRACE("index at " + std::to_string(index));
        image.indexAt(index);
        const fs::path path = write(image.bytes);
        Checked reader(path, image.bytes);
        ASSERT_TRUE(reader.drain());
        EXPECT_EQ(reader.events(), 3 * b + 1 + trades);
        EXPECT_EQ(reader.report().consumed, index - kDataStart);
        // The last one ends the file as well, which loses nothing either.
        EXPECT_FALSE(reader.report().truncated);
      }
    }
  }
}

// The index offset is compared with where a frame starts: one that starts
// before it is read as a whole.
TEST_F(UncompressedSegmentReadTest, IndexOffsetInsideAFrame)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 6; ++i)
  {
    image.add(tradeFrame(rng));
  }
  for (size_t into = 1; into < kTradeFrame; ++into)
  {
    SCOPED_TRACE(std::to_string(into) + " bytes into the frame");
    image.indexAt(image.frames[3] + into);
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 4u);
    EXPECT_EQ(reader.report().last_offset, image.frames[3]);
    EXPECT_EQ(reader.report().consumed, 4 * kTradeFrame);
    EXPECT_FALSE(reader.report().truncated);
  }
}

TEST_F(UncompressedSegmentReadTest, IndexOffsetPastTheEndOfTheFile)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 5; ++i)
  {
    image.add(tradeFrame(rng));
  }
  const uint64_t end = image.end();
  for (const uint64_t past : {uint64_t{1}, uint64_t{12}, uint64_t{60}, uint64_t{1} << 20})
  {
    SCOPED_TRACE(std::to_string(past) + " bytes past the end");
    image.indexAt(end + past);
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.read(5));
    EXPECT_FALSE(reader.iter().truncated());
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 5u);
    EXPECT_EQ(reader.iter().bytesConsumed(), 5 * kTradeFrame);
    EXPECT_TRUE(reader.iter().truncated());

    // There is no going on from there.
    ASSERT_TRUE(reader.seek(kDataStart));
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 5u);
  }
}

// The flag and the offset say it together.
TEST_F(UncompressedSegmentReadTest, HalfAnIndexIsNone)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 5; ++i)
  {
    image.add(tradeFrame(rng));
  }
  const auto reads_all = [&]
  {
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 5u);
    EXPECT_FALSE(reader.iter().truncated());
  };
  image.indexAt(0);
  reads_all();
  image.editHeader(
      [&](SegmentHeader& header)
      {
        header.flags = 0;
        header.index_offset = image.frames[2];
      });
  reads_all();
}

// ---- a file cut short -------------------------------------------------------

TEST_F(UncompressedSegmentReadTest, CutAtEveryByteOfTheLastFrames)
{
  Rng rng(1);
  Image image;
  std::vector<bool> is_event;
  const auto add = [&](const std::string& frame, bool event)
  {
    image.add(frame);
    is_event.push_back(event);
  };
  for (int i = 0; i < 3; ++i)
  {
    add(tradeFrame(rng), true);
  }
  add(frame(kSnapshot, bookRecord(rng, 2, 1)), true);
  add(frame(kStranger, noise(rng, 20)), false);
  add(frame(kPool, poolRecord(rng, 16)), true);
  add(frame(kStranger, ""), false);
  add(frame(kTrade, tradeRecord(rng), Crc::Wrong), false);
  add(tradeFrame(rng), true);
  const uint64_t end = image.end();

  for (const bool index : {false, true})
  {
    if (index)
    {
      image.indexAt(end);
    }
    const fs::path path = write(image.bytes);
    for (uint64_t cut = end; cut >= image.frames[2]; --cut)
    {
      SCOPED_TRACE("cut at " + std::to_string(cut) + (index ? " of " : " of an open ") +
                   std::to_string(end));
      size_t events = 0;
      uint64_t whole = kDataStart;
      for (size_t i = 0; i < image.frames.size(); ++i)
      {
        const uint64_t frame_end = i + 1 < image.frames.size() ? image.frames[i + 1] : end;
        if (frame_end <= cut)
        {
          events += is_event[i] ? 1 : 0;
          whole = frame_end;
        }
      }
      fs::resize_file(path, cut);
      Checked reader(path, image.bytes.substr(0, cut));
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), events);
      EXPECT_EQ(reader.report().consumed, whole - kDataStart);
      EXPECT_EQ(reader.report().truncated, index && cut < end);
    }
  }
}

TEST_F(UncompressedSegmentReadTest, CutAroundTheEndOfABlock)
{
  for (const size_t origin : kOrigins)
  {
    Rng rng(origin);
    Image image;
    for (const size_t block : kBlocks)
    {
      image.fillTo(rng, origin + block);
      image.add(tradeFrame(rng));
      image.add(tradeFrame(rng));
    }
    for (const bool index : {false, true})
    {
      if (index)
      {
        image.indexAt(image.end());
      }
      const fs::path path = write(image.bytes);
      for (size_t b = kBlocks.size(); b-- > 0;)
      {
        const uint64_t boundary = origin + kBlocks[b];
        const uint64_t filler = image.frames[3 * b];
        // Where the cut is, the events in front of it and where they end.
        const std::array<std::array<uint64_t, 3>, 6> cuts{{
            {boundary + kTradeFrame, 3 * b + 2, boundary + kTradeFrame},
            {boundary + kFrameHeader, 3 * b + 1, boundary},
            {boundary + 1, 3 * b + 1, boundary},
            {boundary, 3 * b + 1, boundary},
            {boundary - 1, 3 * b, filler},
            {filler + kFrameHeader, 3 * b, filler},
        }};
        for (const auto& [cut, events, whole] : cuts)
        {
          SCOPED_TRACE("cut at " + std::to_string(cut) + (index ? ", indexed" : ""));
          fs::resize_file(path, cut);
          Checked reader(path, image.bytes.substr(0, cut));
          ASSERT_TRUE(reader.drain());
          EXPECT_EQ(reader.events(), events);
          EXPECT_EQ(reader.report().consumed, whole - kDataStart);
          EXPECT_EQ(reader.report().truncated, index);
        }
      }
    }
  }
}

// ---- a segment still being written ------------------------------------------

// What a cut leaves of the last frame is not counted, whatever the frame is and
// whether or not its bytes are checked.
TEST_F(UncompressedSegmentReadTest, CutFrameIsNotCounted)
{
  Rng rng(1);
  for (const uint8_t type : {kTrade, kStranger})
  {
    const std::string last = frame(type, tradeRecord(rng));
    for (const bool verify : {true, false})
    {
      for (const bool index : {false, true})
      {
        for (size_t left = 0; left < last.size(); ++left)
        {
          SCOPED_TRACE("type " + std::to_string(type) + (verify ? ", checked" : ", not checked") +
                       (index ? ", indexed, " : ", open, ") + std::to_string(left) + " bytes left");
          Image image;
          image.add(tradeFrame(rng));
          if (index)
          {
            image.indexAt(image.end() + last.size());
          }
          const std::string bytes = image.bytes + last.substr(0, left);
          const fs::path path = write(bytes);
          Checked reader(path, bytes);
          reader.verifyCrc(verify);
          ASSERT_TRUE(reader.drain());
          EXPECT_EQ(reader.events(), 1u);
          EXPECT_EQ(reader.iter().unknownFramesSkipped(), 0u);
          EXPECT_EQ(reader.iter().bytesConsumed(), kTradeFrame);
          EXPECT_EQ(reader.iter().truncated(), index);
        }
      }
    }
  }
}

TEST_F(UncompressedSegmentReadTest, FramesAppendedDuringTheRead)
{
  for (uint64_t seed = 1; seed <= 3; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    Rng rng(seed);
    Image image;
    image.add(tradeFrame(rng));
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    Collector collector(path);
    size_t written = 1;
    for (int round = 0; round < 200; ++round)
    {
      std::string bytes;
      for (size_t n = below(rng, 12); n > 0; --n)
      {
        bytes += eventFrame(rng);
        ++written;
      }
      if (round % 50 == 25)
      {
        bytes += frame(kPool, poolRecord(rng, below(rng, 700'000)));
        ++written;
      }
      ASSERT_NO_FATAL_FAILURE(collector.append(bytes, reader));
      // Up to the last event there is, without asking for one more.
      ASSERT_TRUE(reader.read(below(rng, written - reader.events() + 1)));
    }
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), written);
    EXPECT_FALSE(reader.report().truncated);
  }
}

// The file ends inside a frame while the iterator reads the events before it;
// the rest is there by the time it gets to that frame.
TEST_F(UncompressedSegmentReadTest, HalfFrameCompletedBeforeTheReadGetsToIt)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 5; ++i)
  {
    image.add(tradeFrame(rng));
  }
  for (size_t written = 0; written < kTradeFrame; ++written)
  {
    for (size_t read = 0; read <= 3; ++read)
    {
      SCOPED_TRACE(std::to_string(written) + " bytes of the frame written, " +
                   std::to_string(read) + " events read");
      const std::string start = image.bytes.substr(0, image.frames[3] + written);
      const fs::path path = write(start);
      Checked reader(path, start);
      ASSERT_TRUE(reader.read(read));
      Collector(path).append(image.bytes.substr(start.size()), reader);
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 5u);
      EXPECT_EQ(reader.report().consumed, 5 * kTradeFrame);
    }
  }
}

// The rest of the frame and not a byte more is there when the read asks for it,
// and that is not the end yet.
TEST_F(UncompressedSegmentReadTest, FramesCompletedOneAtATime)
{
  for (size_t written = 0; written < kTradeFrame; ++written)
  {
    SCOPED_TRACE(std::to_string(written) + " bytes of the next frame written");
    Rng rng(1);
    Image image;
    for (int i = 0; i < 6; ++i)
    {
      image.add(tradeFrame(rng));
    }
    const std::string start = image.bytes.substr(0, image.frames[1] + written);
    const fs::path path = write(start);
    Checked reader(path, start);
    Collector collector(path);
    size_t from = start.size();
    for (size_t i = 0; i < 5; ++i)
    {
      ASSERT_TRUE(reader.read(1));
      const size_t to = i < 4 ? image.frames[i + 2] + (i % 2 == 0 ? 0 : written) : image.end();
      ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(from, to - from), reader));
      from = to;
    }
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 6u);
  }
}

TEST_F(UncompressedSegmentReadTest, LargeFrameCompletedInParts)
{
  for (const size_t payload : {size_t{5'000}, size_t{70'000}, size_t{300'000}, size_t{3} << 20})
  {
    SCOPED_TRACE("payload of " + std::to_string(payload));
    Rng rng(payload);
    Image image;
    for (int i = 0; i < 10; ++i)
    {
      image.add(tradeFrame(rng));
    }
    image.add(frame(kPool, poolRecord(rng, payload)));
    image.add(tradeFrame(rng));

    const size_t first = image.frames[10] + payload / 3;
    const size_t second = image.frames[10] + payload / 3 * 2;
    const std::string start = image.bytes.substr(0, first);
    const fs::path path = write(start);
    Checked reader(path, start);
    Collector collector(path);
    ASSERT_TRUE(reader.read(4));
    ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(first, second - first), reader));
    ASSERT_TRUE(reader.read(6));
    ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(second), reader));
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 12u);
    EXPECT_EQ(reader.report().consumed, image.end() - kDataStart);
  }
}

TEST_F(UncompressedSegmentReadTest, FileThatEndedWhereABlockDoes)
{
  for (const size_t origin : kOrigins)
  {
    for (const size_t block : kBlocks)
    {
      Rng rng(origin + block);
      Image image;
      image.add(tradeFrame(rng));
      image.fillTo(rng, origin + block);
      image.add(tradeFrame(rng));
      image.add(tradeFrame(rng));
      // The old end, and the whole events in front of it.
      const std::array<std::pair<uint64_t, size_t>, 3> ends{
          {{origin + block - 1, 1}, {origin + block, 2}, {origin + block + 1, 2}}};
      for (const auto& [old_end, whole] : ends)
      {
        SCOPED_TRACE("old end at " + std::to_string(old_end));
        const std::string start = image.bytes.substr(0, old_end);
        const fs::path path = write(start);
        Checked reader(path, start);
        ASSERT_TRUE(reader.read(whole));
        Collector(path).append(image.bytes.substr(old_end), reader);
        ASSERT_TRUE(reader.drain());
        EXPECT_EQ(reader.events(), 4u);
        EXPECT_EQ(reader.report().consumed, image.end() - kDataStart);
      }
    }
  }
}

// A read that got to the unfinished frame ends there and has lost nothing: from
// the offset of that frame the rest can be had once it is written.
TEST_F(UncompressedSegmentReadTest, HalfFrameAtTheTailIsReadAfterASeek)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 5; ++i)
  {
    image.add(tradeFrame(rng));
  }
  for (size_t written = 0; written < kTradeFrame; ++written)
  {
    for (const size_t back : {size_t{3}, size_t{1}, size_t{0}})
    {
      SCOPED_TRACE(std::to_string(written) + " bytes of the frame written, back to frame " +
                   std::to_string(back));
      const std::string start = image.bytes.substr(0, image.frames[3] + written);
      const fs::path path = write(start);
      Checked reader(path, start);
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 3u);
      EXPECT_EQ(reader.iter().bytesConsumed(), 3 * kTradeFrame);
      EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[2]);
      EXPECT_FALSE(reader.iter().truncated());

      Collector(path).append(image.bytes.substr(start.size()), reader);
      ASSERT_TRUE(reader.seek(image.frames[back]));
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 3 + (5 - back));
      EXPECT_EQ(reader.iter().bytesConsumed(), (3 + (5 - back)) * kTradeFrame);
      EXPECT_FALSE(reader.iter().truncated());
    }
  }
}

// Follows a growing file: to the end, wait for more, seek to where the data
// ended.
TEST_F(UncompressedSegmentReadTest, SeekAfterTheEndReadsWhatWasAppended)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  const fs::path path = write(image.bytes);
  Checked reader(path, image.bytes);
  Collector collector(path);
  size_t written = 1;
  for (int round = 0; round < 60; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    ASSERT_TRUE(reader.drain());
    ASSERT_EQ(reader.events(), written);
    const uint64_t end = kDataStart + reader.iter().bytesConsumed();

    std::string bytes;
    for (size_t n = 1 + below(rng, 10); n > 0; --n)
    {
      bytes += eventFrame(rng);
      ++written;
    }
    if (round % 20 == 10)
    {
      bytes += frame(kPool, poolRecord(rng, 1'500'000));
      ++written;
    }
    ASSERT_NO_FATAL_FAILURE(collector.append(bytes, reader));
    ASSERT_TRUE(reader.seek(end));
  }
  EXPECT_FALSE(reader.iter().truncated());
}

// The end stays the end until a seek, whatever is appended after it and however
// much of it there is.
TEST_F(UncompressedSegmentReadTest, NothingAppendedIsReadPastTheEndWithoutASeek)
{
  for (const size_t half : {size_t{0}, size_t{5}, size_t{30}})
  {
    for (const size_t payload : {size_t{0}, size_t{200}, size_t{70'000}, size_t{300'000}})
    {
      SCOPED_TRACE(std::to_string(half) + " bytes of a frame at the end, " +
                   std::to_string(payload) + " bytes appended");
      Rng rng(1);
      Image image;
      image.add(tradeFrame(rng));
      image.add(tradeFrame(rng));
      image.add(tradeFrame(rng));
      image.add(frame(kPool, poolRecord(rng, payload)));
      const std::string start = image.bytes.substr(0, image.frames[2] + half);
      const fs::path path = write(start);
      Checked reader(path, start);
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 2u);

      Collector(path).append(image.bytes.substr(start.size()), reader);
      ReplayEvent event;
      for (int again = 0; again < 3; ++again)
      {
        EXPECT_FALSE(reader.iter().next(event));
        EXPECT_FALSE(reader.iter().truncated());
        EXPECT_EQ(reader.iter().bytesConsumed(), 2 * kTradeFrame);
        EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[1]);
      }
      ASSERT_TRUE(reader.seek(image.frames[2]));
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 4u);
    }
  }
}

// The same when the read finds the beginning of a frame and the end of the file
// in one go, with no event in front of them.
TEST_F(UncompressedSegmentReadTest, NothingAppendedToAFrameJustBegunIsReadWithoutASeek)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  image.add(tradeFrame(rng));
  for (const size_t before : {size_t{0}, size_t{1}})
  {
    for (size_t half = 1; half < kTradeFrame; ++half)
    {
      SCOPED_TRACE(std::to_string(half) + " bytes of frame " + std::to_string(before));
      const std::string start = image.bytes.substr(0, image.frames[before] + half);
      const fs::path path = write(start);
      Checked reader(path, start);
      ASSERT_TRUE(reader.seek(image.frames[before]));
      ASSERT_TRUE(reader.step());
      ASSERT_TRUE(reader.ended());

      Collector(path).append(image.bytes.substr(start.size()), reader);
      ReplayEvent event;
      EXPECT_FALSE(reader.iter().next(event));
      EXPECT_FALSE(reader.iter().next(event));
      EXPECT_EQ(reader.iter().bytesConsumed(), 0u);
      ASSERT_TRUE(reader.seek(image.frames[before]));
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 2 - before);
    }
  }
}

TEST_F(UncompressedSegmentReadTest, FrameThatGrowsAndIsStillNotWhole)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  image.add(tradeFrame(rng));
  const uint64_t last = image.frames[1];
  for (const size_t half : {size_t{0}, size_t{5}, size_t{15}, size_t{40}})
  {
    SCOPED_TRACE(std::to_string(half) + " bytes of the frame at first");
    const std::string start = image.bytes.substr(0, last + half);
    const fs::path path = write(start);
    Checked reader(path, start);
    Collector collector(path);
    ASSERT_TRUE(reader.read(1));
    ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(last + half, 10), reader));
    ASSERT_TRUE(reader.step());
    ASSERT_TRUE(reader.ended());

    ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(last + half + 10), reader));
    ReplayEvent event;
    EXPECT_FALSE(reader.iter().next(event));
    ASSERT_TRUE(reader.seek(last));
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 2u);
  }
}

// The seek comes first and the bytes after it.
TEST_F(UncompressedSegmentReadTest, SeekToTheEndReadsWhatIsAppendedLater)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  const uint64_t end = image.end();
  const std::string next = tradeFrame(rng);
  for (const bool read_first : {false, true})
  {
    SCOPED_TRACE(read_first ? "after a read to the end" : "before any read");
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    if (read_first)
    {
      ASSERT_TRUE(reader.drain());
    }
    ASSERT_TRUE(reader.seek(end));
    Collector(path).append(next, reader);
    ASSERT_TRUE(reader.read(1));
    EXPECT_EQ(reader.iter().lastEventOffset(), end);
    ASSERT_TRUE(reader.drain());
  }
}

TEST_F(UncompressedSegmentReadTest, SegmentTheWriterIsStillWriting)
{
  const Events events = tape(3'000);
  WriterConfig config = oneFile(_dir / "live.lrvx", CompressionType::None);
  BinaryLogWriter writer(config);
  size_t written = 0;
  const auto write_up_to = [&](size_t count)
  {
    for (; written < count; ++written)
    {
      ASSERT_TRUE(writeEvent(writer, events[written]));
    }
    writer.flush();
  };
  ASSERT_NO_FATAL_FAILURE(write_up_to(100));

  BinaryLogIterator iter(_dir / "live.lrvx");
  ASSERT_TRUE(iter.isValid());
  ReplayEvent event;
  Prints got;
  for (size_t count = 200; count <= events.size(); count += 100)
  {
    for (int i = 0; i < 100; ++i)
    {
      ASSERT_TRUE(iter.next(event)) << got.size();
      got.push_back(printOf(event));
    }
    ASSERT_NO_FATAL_FAILURE(write_up_to(count));
  }
  while (iter.next(event))
  {
    got.push_back(printOf(event));
  }
  EXPECT_TRUE(sameEvents(printsOf(events), got));
  EXPECT_FALSE(iter.truncated());
  EXPECT_EQ(iter.bytesConsumed(), fs::file_size(_dir / "live.lrvx") - kDataStart);
}

// ---- frames that are no events ----------------------------------------------

TEST_F(UncompressedSegmentReadTest, SkippedFramesAreCountedByReason)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));                                          // 0
  image.add(frame(kStranger, noise(rng, 5)));                          // 1
  image.add(frame(kStranger, ""));                                     // 2
  image.add(tradeFrame(rng));                                          // 3
  image.add(frame(kTrade, tradeRecord(rng), Crc::Wrong));              // 4
  image.add(frame(kStranger, noise(rng, 5), Crc::Wrong));              // 5
  image.add(frame(kTrade, shortBy(1, tradeRecord(rng))));              // 6
  image.add(frame(kQuote, ""));                                        // 7
  image.add(frame(kSnapshot, shortBy(1, bookRecord(rng, 1, 1))));      // 8
  image.add(frame(kPool, shortBy(1, poolRecord(rng, 8))));             // 9
  image.add(tradeFrame(rng));                                          // 10
  image.add(frame(kStranger, noise(rng, 7)));                          // 11
  image.add(frame(kTrade, shortBy(1, tradeRecord(rng)), Crc::Wrong));  // 12
  const auto until = [&](size_t frame)
  {
    return (frame < image.frames.size() ? image.frames[frame] : image.end()) - kDataStart;
  };
  const fs::path path = write(image.bytes);

  struct Stop
  {
    bool event;
    size_t last;  // the frame the iterator stopped at
    uint64_t crc_errors;
    uint64_t unknown;
  };
  const auto stops_at = [&](Checked& reader, const std::vector<Stop>& stops)
  {
    for (const Stop& stop : stops)
    {
      SCOPED_TRACE("frame " + std::to_string(stop.last));
      ASSERT_TRUE(reader.step());
      EXPECT_EQ(!reader.ended(), stop.event);
      EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[stop.last]);
      EXPECT_EQ(reader.iter().bytesConsumed(), until(stop.last + 1));
      EXPECT_EQ(reader.iter().crcErrors(), stop.crc_errors);
      EXPECT_EQ(reader.iter().unknownFramesSkipped(), stop.unknown);
      EXPECT_FALSE(reader.iter().truncated());
    }
  };
  {
    SCOPED_TRACE("CRC checked");
    Checked reader(path, image.bytes);
    stops_at(reader,
             {{true, 0, 0, 0}, {true, 3, 0, 2}, {true, 10, 6, 2}, {false, 12, 7, 3}, {false, 12, 7, 3}});
  }
  {
    SCOPED_TRACE("CRC not checked");
    Checked reader(path, image.bytes);
    reader.verifyCrc(false);
    stops_at(reader, {{true, 0, 0, 0},
                      {true, 3, 0, 2},
                      {true, 4, 0, 2},
                      {true, 10, 4, 3},
                      {false, 12, 5, 4},
                      {false, 12, 5, 4}});
  }
}

TEST_F(UncompressedSegmentReadTest, SkippedFramesAroundTheEndOfABlock)
{
  // Frames of 12, 60, 59, 12 and 72 bytes that are no events, then a trade.
  constexpr size_t kRun = 12 + 60 + 59 + 12 + 72 + kTradeFrame;
  for (size_t before = 0; before < kRun; before += 5)
  {
    SCOPED_TRACE("they start " + std::to_string(before) + " bytes before the end of a block");
    Rng rng(before);
    Image image;
    for (const size_t block : kBlocks)
    {
      image.fillTo(rng, block - before);
      const uint64_t start = image.end();
      image.add(frame(kStranger, ""));
      image.add(frame(kTrade, tradeRecord(rng), Crc::Wrong));
      image.add(frame(kTrade, shortBy(1, tradeRecord(rng))));
      image.add(frame(kQuote, ""));
      image.add(frame(kStranger, noise(rng, 60)));
      image.add(tradeFrame(rng));
      ASSERT_EQ(image.end() - start, kRun);
    }
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 2 * kBlocks.size());
    EXPECT_EQ(reader.report().crc_errors, 3 * kBlocks.size());
    EXPECT_EQ(reader.report().unknown, 2 * kBlocks.size());
    EXPECT_EQ(reader.report().consumed, image.end() - kDataStart);
  }
}

TEST_F(UncompressedSegmentReadTest, NothingButSkippedFrames)
{
  Rng rng(1);
  Image image;
  constexpr size_t kFrames = 30'000;
  for (size_t i = 0; i < kFrames; ++i)
  {
    image.add(skippedFrame(rng));
  }
  for (const bool index : {false, true})
  {
    if (index)
    {
      image.close({{0, kDataStart}});
    }
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 0u);
    EXPECT_EQ(reader.iter().lastEventOffset(), image.frames.back());
    EXPECT_EQ(reader.iter().crcErrors() + reader.iter().unknownFramesSkipped(), kFrames);
    EXPECT_FALSE(reader.iter().truncated());
  }
}

// The setting is about the frames read after it is made, the next one included.
TEST_F(UncompressedSegmentReadTest, CrcCheckSwitchedDuringTheRead)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 6; ++i)
  {
    image.add(frame(kTrade, tradeRecord(rng), i == 0 || i == 3 ? Crc::Right : Crc::Wrong));
  }
  const fs::path path = write(image.bytes);
  Checked reader(path, image.bytes);
  ASSERT_TRUE(reader.read(1));
  reader.verifyCrc(false);
  ASSERT_TRUE(reader.read(1));
  EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[1]);
  EXPECT_EQ(reader.iter().crcErrors(), 0u);
  reader.verifyCrc(true);
  ASSERT_TRUE(reader.read(1));
  EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[3]);
  EXPECT_EQ(reader.iter().crcErrors(), 1u);
  reader.verifyCrc(false);
  ASSERT_TRUE(reader.read(2));
  EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[5]);
  EXPECT_EQ(reader.iter().crcErrors(), 1u);
}

TEST_F(UncompressedSegmentReadTest, FrameTooLargeToBeOneEndsTheRead)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  image.add(tradeFrame(rng));
  const std::string bytes = image.bytes;
  // With everything the frame claims behind it, with other frames there, and
  // as the last thing in the file.
  const std::array<std::string, 3> tails{claim(kLargestPayload + 1) + std::string(kLargestPayload + 1, 'x'),
                                         claim(0xFFFFFFFFu) + tradeFrame(rng) + tradeFrame(rng),
                                         claim(kLargestPayload + 1)};
  for (size_t t = 0; t < tails.size(); ++t)
  {
    for (const bool index : {false, true})
    {
      SCOPED_TRACE("tail " + std::to_string(t) + (index ? ", indexed" : ""));
      image.bytes = bytes + tails[t];
      if (index)
      {
        image.indexAt(image.end());
      }
      const fs::path path = write(image.bytes);
      Checked reader(path, image.bytes);
      ASSERT_TRUE(reader.read(2));
      EXPECT_FALSE(reader.iter().truncated());
      ASSERT_TRUE(reader.drain());
      EXPECT_TRUE(reader.iter().truncated());
      EXPECT_EQ(reader.iter().bytesConsumed(), 2 * kTradeFrame);
      EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[1]);
      EXPECT_EQ(reader.iter().crcErrors(), 0u);

      ASSERT_TRUE(reader.seek(kDataStart));
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), 2u);
    }
  }

  // Its header has to be there as a whole before it means anything.
  for (size_t written = 0; written <= kFrameHeader; ++written)
  {
    SCOPED_TRACE(std::to_string(written) + " bytes of the header");
    const std::string cut = bytes + tails[2].substr(0, written);
    const fs::path path = write(cut);
    Checked reader(path, cut);
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 2u);
    EXPECT_EQ(reader.iter().truncated(), written == kFrameHeader);
  }
}

// ---- moving about in the file -----------------------------------------------

TEST_F(UncompressedSegmentReadTest, SeekFromAnyFrameToAnyOther)
{
  Rng rng(1);
  Image image;
  std::vector<uint64_t> sizes;
  for (size_t i = 0; i < 36; ++i)
  {
    std::string next = tradeFrame(rng);
    if (i % 12 == 7)
    {
      next = frame(kPool, poolRecord(rng, 5'000 * i));
    }
    else if (i % 5 == 3)
    {
      next = frame(kSnapshot, bookRecord(rng, i, 40));
    }
    sizes.push_back(next.size());
    image.add(next);
  }
  image.close({{0, kDataStart}});
  const fs::path path = write(image.bytes);
  Checked reader(path, image.bytes);
  uint64_t consumed = 0;
  for (size_t from = 0; from < image.frames.size(); ++from)
  {
    for (size_t to = 0; to < image.frames.size(); ++to)
    {
      SCOPED_TRACE("from frame " + std::to_string(from) + " to " + std::to_string(to));
      ASSERT_TRUE(reader.seek(image.frames[from]));
      ASSERT_TRUE(reader.read(1));
      ASSERT_TRUE(reader.seek(image.frames[to]));
      ASSERT_TRUE(reader.read(1));
      EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[to]);
      consumed += sizes[from] + sizes[to];
      EXPECT_EQ(reader.iter().bytesConsumed(), consumed);
    }
  }
  ASSERT_TRUE(reader.seek(image.frames[30]));
  ASSERT_TRUE(reader.drain());
  EXPECT_FALSE(reader.iter().truncated());
}

TEST_F(UncompressedSegmentReadTest, SeekToTheEndAndPastIt)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 6; ++i)
  {
    image.add(tradeFrame(rng));
  }
  const uint64_t end = image.end();
  for (const bool index : {false, true})
  {
    SCOPED_TRACE(index ? "indexed" : "open");
    if (index)
    {
      image.close(image.entries(2));
    }
    const fs::path path = write(image.bytes);
    Checked reader(path, image.bytes);
    for (const uint64_t offset : {end, image.end(), image.end() + 1, image.end() + (3u << 20)})
    {
      SCOPED_TRACE("offset " + std::to_string(offset));
      ASSERT_TRUE(reader.seek(kDataStart));
      ASSERT_TRUE(reader.read(2));
      ASSERT_TRUE(reader.seek(offset));
      ASSERT_TRUE(reader.step());
      EXPECT_TRUE(reader.ended());
      EXPECT_FALSE(reader.iter().truncated());
      EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[1]);
    }
    ASSERT_TRUE(reader.seek(image.frames[4]));
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.events(), 4 * 2 + 2);
  }
}

TEST_F(UncompressedSegmentReadTest, SeekThatFailsLeavesTheReadWhereItWas)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 6; ++i)
  {
    image.add(tradeFrame(rng));
  }
  const fs::path path = write(image.bytes);
  Checked reader(path, image.bytes);
  for (size_t i = 0; i < 6; ++i)
  {
    EXPECT_FALSE(reader.iter().seekToFileOffset(std::numeric_limits<uint64_t>::max()));
    ASSERT_TRUE(reader.sameReport());
    ASSERT_TRUE(reader.read(1));
    EXPECT_EQ(reader.iter().lastEventOffset(), image.frames[i]);
  }
  ASSERT_TRUE(reader.drain());
}

TEST_F(UncompressedSegmentReadTest, SeekThatFailsAfterTheEndLeavesItTheEnd)
{
  Rng rng(1);
  Image image;
  image.add(tradeFrame(rng));
  const uint64_t end = image.end();
  const fs::path path = write(image.bytes);
  Checked reader(path, image.bytes);
  ASSERT_TRUE(reader.drain());
  Collector(path).append(tradeFrame(rng), reader);

  EXPECT_FALSE(reader.iter().seekToFileOffset(std::numeric_limits<uint64_t>::max()));
  ReplayEvent event;
  EXPECT_FALSE(reader.iter().next(event));
  ASSERT_TRUE(reader.seek(end));
  ASSERT_TRUE(reader.drain());
  EXPECT_EQ(reader.events(), 2u);
}

// There are no blocks here to go to. Where the data ends the call still moves
// the read there.
TEST_F(UncompressedSegmentReadTest, SeekToABlockWhereTheDataEnds)
{
  Rng rng(1);
  Image image;
  for (int i = 0; i < 4; ++i)
  {
    image.add(tradeFrame(rng));
  }
  const uint64_t end = image.end();
  for (const bool index : {false, true})
  {
    SCOPED_TRACE(index ? "indexed" : "open");
    if (index)
    {
      image.close(image.entries(2));
    }
    BinaryLogIterator iter(write(image.bytes));
    ReplayEvent event;
    ASSERT_TRUE(iter.next(event));
    EXPECT_FALSE(iter.seekToBlockOffset(end));
    EXPECT_FALSE(iter.next(event));
    EXPECT_FALSE(iter.truncated());
    EXPECT_EQ(iter.bytesConsumed(), kTradeFrame);
  }
}

TEST_F(UncompressedSegmentReadTest, OffsetsThatDoNotFitIn32Bits)
{
  if (sizeof(long) < sizeof(int64_t))
  {
    GTEST_SKIP() << "the file is positioned with a 32-bit offset here";
  }
  Rng rng(1);
  for (const uint64_t base : {uint64_t{3} << 30, uint64_t{5} << 30})
  {
    for (const bool index : {false, true})
    {
      SCOPED_TRACE(std::to_string(base) + (index ? ", indexed" : ", open"));
      Image image;
      image.add(tradeFrame(rng));
      if (index)
      {
        image.indexAt(base + kTradeFrame);
      }
      const fs::path path = write(image.bytes);
      fs::resize_file(path, base);  // a hole, not bytes on the disk
      std::ofstream(path, std::ios::binary | std::ios::app) << tradeFrame(rng) << tradeFrame(rng);

      BinaryLogIterator iter(path);
      ReplayEvent event;
      ASSERT_TRUE(iter.seekToFileOffset(base));
      ASSERT_TRUE(iter.next(event));
      EXPECT_EQ(iter.lastEventOffset(), base);
      if (!index)
      {
        ASSERT_TRUE(iter.next(event));
        EXPECT_EQ(iter.lastEventOffset(), base + kTradeFrame);
      }
      EXPECT_FALSE(iter.next(event));
      EXPECT_FALSE(iter.truncated());
    }
  }
}

TEST_F(UncompressedSegmentReadTest, LoadIndexDuringTheRead)
{
  Rng rng(1);
  Image image;
  for (size_t i = 0; i < 10; ++i)
  {
    image.add(i == 5 ? frame(kPool, poolRecord(rng, 100'000)) : tradeFrame(rng));
  }
  const std::string open_segment = image.bytes;
  const std::vector<IndexEntry> entries = image.entries(3);
  image.close(entries);
  const uint64_t index = headerIn(image.bytes).index_offset;

  const auto spoiled = [&](const std::function<void(SegmentIndexHeader&)>& edit)
  {
    std::string bytes = image.bytes;
    auto header = get<SegmentIndexHeader>(bytes, index);
    edit(header);
    std::memcpy(bytes.data() + index, &header, sizeof(header));
    return bytes;
  };
  struct Case
  {
    std::string name;
    std::string bytes;
    bool loads;
    bool restarts;  // the read goes back to the first event
  };
  const std::vector<Case> cases{
      {"good index", image.bytes, true, true},
      {"no index", open_segment, false, false},
      {"wrong magic", spoiled([](SegmentIndexHeader& h)
                              { h.magic ^= 1; }),
       false, true},
      {"wrong CRC", spoiled([](SegmentIndexHeader& h)
                            { h.crc32 ^= 1; }),
       false, true},
      {"no entries", spoiled([](SegmentIndexHeader& h)
                             { h.entry_count = 0; }),
       false, true},
      {"entries cut short", shortBy(1, image.bytes), false, true},
      {"header cut short", image.bytes.substr(0, index + 31), false, true},
      {"nothing where the index should be", image.bytes.substr(0, index), false, true},
  };
  for (const Case& c : cases)
  {
    const fs::path path = write(c.bytes);
    for (size_t read = 0; read <= 11; ++read)
    {
      SCOPED_TRACE(c.name + " after " + std::to_string(read) + " events");
      Checked reader(path, c.bytes);
      ASSERT_TRUE(reader.read(std::min<size_t>(read, 10)));
      if (read > 10)
      {
        ASSERT_TRUE(reader.drain());
      }
      EXPECT_EQ(reader.iter().loadIndex(), c.loads);
      EXPECT_EQ(reader.iter().indexEntries().size(), c.loads ? entries.size() : 0u);
      if (c.restarts)
      {
        reader.ref().moveTo(kDataStart);
      }
      ASSERT_TRUE(reader.sameReport());
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), std::min<size_t>(read, 10) + 10 - (c.restarts ? 0 : std::min<size_t>(read, 10)));
      EXPECT_FALSE(reader.iter().truncated());
    }
  }
}

// Two events share every timestamp, and an index entry can point at either.
TEST_F(UncompressedSegmentReadTest, SeekToTimestampDuringTheReadAndAfterTheEnd)
{
  Rng rng(1);
  Image image;
  constexpr size_t kFrames = 60;
  constexpr size_t kEvery = 5;
  const auto time_of = [](size_t frame)
  {
    return static_cast<int64_t>(1'000 + 10 * (frame / 2));
  };
  for (size_t i = 0; i < kFrames; ++i)
  {
    image.add(i % 20 == 9 ? frame(kPool, at(time_of(i), poolRecord(rng, 50'000)))
                          : frame(kTrade, at(time_of(i), tradeRecord(rng))));
  }
  image.editHeader([](SegmentHeader& header)
                   { header.flags |= SegmentFlags::Sorted; });
  image.close(image.entries(kEvery));
  const fs::path path = write(image.bytes);

  Checked reader(path, image.bytes);
  for (int64_t target = 990; target <= time_of(kFrames - 1) + 10; target += 5)
  {
    size_t start = 0;  // the last indexed frame from before the target
    for (size_t i = 0; i < kFrames; i += kEvery)
    {
      start = time_of(i) < target ? i : start;
    }
    for (const bool from_the_end : {false, true})
    {
      SCOPED_TRACE("target " + std::to_string(target) + (from_the_end ? " from the end" : ""));
      if (from_the_end)
      {
        ASSERT_TRUE(reader.drain());
      }
      ASSERT_TRUE(reader.iter().seekToTimestamp(target));
      reader.ref().moveTo(image.frames[start]);
      ASSERT_TRUE(reader.sameReport());
      ASSERT_TRUE(reader.read(3));
      EXPECT_EQ(reader.event().timestamp_ns, time_of(start + 2));
    }
  }
}

TEST_F(UncompressedSegmentReadTest, SeekToTimestampThatFailsGoesToTheFirstEvent)
{
  Rng rng(1);
  Image image;
  for (size_t i = 0; i < 10; ++i)
  {
    image.add(frame(kTrade, at(static_cast<int64_t>(1'000 + i), tradeRecord(rng))));
  }
  const auto sorted = [](SegmentHeader& header)
  {
    header.flags |= SegmentFlags::Sorted;
  };
  Image unsorted = image;
  unsorted.close(image.entries(2));
  Image open_segment = image;
  open_segment.editHeader(sorted);
  Image damaged = unsorted;
  damaged.editHeader(sorted);
  damaged.bytes.back() ^= 1;  // the CRC of the index
  Image shifted = image;
  shifted.editHeader(sorted);
  shifted.close({{1'001, image.frames[1]}, {1'005, image.frames[5]}});  // not from the first frame

  for (const Image* tape : {&unsorted, &open_segment, &damaged, &shifted})
  {
    const fs::path path = write(tape->bytes);
    for (const size_t read : {size_t{0}, size_t{4}, size_t{10}})
    {
      SCOPED_TRACE("after " + std::to_string(read) + " events");
      Checked reader(path, tape->bytes);
      ASSERT_TRUE(reader.read(read));
      EXPECT_FALSE(reader.iter().seekToTimestamp(1'006));
      reader.ref().moveTo(kDataStart);
      ASSERT_TRUE(reader.sameReport());
      ASSERT_TRUE(reader.drain());
      EXPECT_EQ(reader.events(), read + 10);
      EXPECT_FALSE(reader.iter().truncated());
    }
  }
}

TEST_F(UncompressedSegmentReadTest, AnySequenceOfCallsOnAClosedSegment)
{
  for (uint64_t seed = 1; seed <= 3; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    Rng rng(seed);
    Image image;
    int64_t ts = 1'000;
    std::vector<IndexEntry> entries;
    for (size_t i = 0; i < 1'000; ++i)
    {
      if (i % 50 == 0)
      {
        entries.push_back({ts, image.end()});
      }
      if (i % 50 != 0 && below(rng, 5) == 0)
      {
        image.add(skippedFrame(rng));
        continue;
      }
      image.add(i % 90 == 31 ? frame(kPool, at(ts, poolRecord(rng, below(rng, 150'000))))
                             : frame(kTrade, at(ts, tradeRecord(rng))));
      ts += static_cast<int64_t>(below(rng, 3));
    }
    image.editHeader([](SegmentHeader& header)
                     { header.flags |= SegmentFlags::Sorted; });
    image.close(entries);
    const fs::path path = write(image.bytes);

    Checked reader(path, image.bytes);
    for (int call = 0; call < 1'500; ++call)
    {
      SCOPED_TRACE("call " + std::to_string(call));
      switch (below(rng, 8))
      {
        case 0:
          ASSERT_TRUE(reader.seek(image.frames[below(rng, image.frames.size())]));
          break;
        case 1:  // a short way, which may not leave what has been read already
        {
          const auto here = std::upper_bound(image.frames.begin(), image.frames.end(),
                                             reader.iter().lastEventOffset()) -
                            image.frames.begin();
          const size_t first = static_cast<size_t>(std::max<std::ptrdiff_t>(here - 10, 0));
          ASSERT_TRUE(reader.seek(
              image.frames[std::min(first + below(rng, 20), image.frames.size() - 1)]));
          break;
        }
        case 2:
          if (below(rng, 4) == 0)
          {
            ASSERT_TRUE(reader.iter().loadIndex());
            reader.ref().moveTo(kDataStart);
          }
          break;
        case 3:
        {
          const int64_t target = 990 + static_cast<int64_t>(below(rng, static_cast<size_t>(ts - 980)));
          ASSERT_TRUE(reader.iter().seekToTimestamp(target));
          uint64_t start = kDataStart;
          for (const IndexEntry& entry : entries)
          {
            start = entry.timestamp_ns < target ? entry.file_offset : start;
          }
          reader.ref().moveTo(start);
          break;
        }
        case 4:
          reader.verifyCrc(below(rng, 3) != 0);
          break;
        default:
          for (size_t n = below(rng, 40); n > 0; --n)
          {
            ASSERT_TRUE(reader.step());
          }
      }
      ASSERT_TRUE(reader.sameReport());
    }
  }
}

// The same on a segment that grows, by whole frames and by parts of them. Once
// next() has found no event the reader seeks before it asks again.
TEST_F(UncompressedSegmentReadTest, AnySequenceOfCallsOnAGrowingSegment)
{
  for (uint64_t seed = 1; seed <= 3; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    Rng rng(seed);
    Image image;  // everything there will ever be; the file is some way behind
    for (size_t i = 0; i < 3'000; ++i)
    {
      image.add(below(rng, 5) == 0 ? skippedFrame(rng) : eventFrame(rng));
    }
    size_t size = image.frames[10];
    const fs::path path = write(image.bytes.substr(0, size));
    Checked reader(path, image.bytes.substr(0, size));
    Collector collector(path);
    const auto known = [&]
    {
      return static_cast<size_t>(
          std::upper_bound(image.frames.begin(), image.frames.end(), size) - image.frames.begin());
    };
    for (int call = 0; call < 1'500; ++call)
    {
      SCOPED_TRACE("call " + std::to_string(call));
      switch (below(rng, 4))
      {
        case 0:
        {
          const size_t limit = below(rng, 20) == 0 ? 60'000 : 400;
          const size_t more = std::min(below(rng, limit), image.bytes.size() - size);
          ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(size, more), reader));
          size += more;
          break;
        }
        case 1:
        {
          const size_t back = 1 + below(rng, below(rng, 4) == 0 ? known() : std::min<size_t>(known(), 6));
          ASSERT_TRUE(reader.seek(image.frames[known() - back]));
          for (size_t n = below(rng, 4); n > 0 && !reader.ended(); --n)
          {
            ASSERT_TRUE(reader.step());
          }
          break;
        }
        default:
          for (size_t n = below(rng, 12); n > 0 && !reader.ended(); --n)
          {
            ASSERT_TRUE(reader.step());
          }
      }
    }
    ASSERT_NO_FATAL_FAILURE(collector.append(image.bytes.substr(size), reader));
    ASSERT_TRUE(reader.seek(kDataStart));
    const uint64_t consumed = reader.iter().bytesConsumed();
    ASSERT_TRUE(reader.drain());
    EXPECT_EQ(reader.iter().bytesConsumed() - consumed, image.end() - kDataStart);
    EXPECT_FALSE(reader.iter().truncated());
  }
}

TEST_F(UncompressedSegmentReadTest, IteratorsOverOneFileDoNotMeet)
{
  // Several of the largest blocks long, so that no two of them hold the same.
  Rng rng(1);
  Image image;
  for (size_t i = 0; i < 1'500; ++i)
  {
    image.add(below(rng, 10) == 0 ? skippedFrame(rng) : eventFrame(rng));
    if (i % 75 == 40)
    {
      image.add(frame(kPool, poolRecord(rng, 250'000)));
    }
  }
  ASSERT_GT(image.end(), 4 * kBlocks.back());
  image.close({{0, kDataStart}});
  const fs::path path = write(image.bytes);

  std::vector<std::unique_ptr<Checked>> readers;
  for (int i = 0; i < 5; ++i)
  {
    readers.push_back(std::make_unique<Checked>(path, image.bytes));
  }
  for (int turn = 0; turn < 3'000; ++turn)
  {
    SCOPED_TRACE("turn " + std::to_string(turn));
    Checked& reader = *readers[below(rng, readers.size())];
    if (below(rng, 10) == 0)
    {
      ASSERT_TRUE(reader.seek(image.frames[below(rng, image.frames.size())]));
    }
    for (size_t n = below(rng, 6); n > 0; --n)
    {
      ASSERT_TRUE(reader.step());
    }
  }
  readers.erase(readers.begin() + 2);  // one is gone, the others read on
  for (const auto& reader : readers)
  {
    ASSERT_TRUE(reader->drain());
    EXPECT_FALSE(reader->iter().truncated());
  }
}

// ---- through BinaryLogReader ------------------------------------------------

TEST_F(UncompressedSegmentReadTest, ReaderAddsUpWhatTheIteratorsReport)
{
  // Events in order of time, a fifth of the frames are none.
  Rng rng(1);
  int64_t ts = 1'000;
  const auto segment = [&](size_t frames)
  {
    Image image;
    for (size_t i = 0; i < frames; ++i)
    {
      image.add(i % 5 == 4   ? skippedFrame(rng)
                : i % 5 == 3 ? frame(kPool, at(ts, poolRecord(rng, below(rng, 3'000))))
                             : frame(kTrade, at(ts, tradeRecord(rng))));
      ts += 10;
    }
    return image;
  };
  Image whole = segment(500);
  whole.close({{1'000, kDataStart}});
  Image torn = segment(500);
  torn.add(claim(kLargestPayload + 1));
  torn.add(tradeFrame(rng));
  Image live = segment(500);
  const uint64_t live_end = live.end();
  live.bytes += tradeFrame(rng).substr(0, 30);

  const uint64_t data = (headerIn(whole.bytes).index_offset - kDataStart) +
                        (torn.frames[500] - kDataStart) + (live_end - kDataStart);
  const fs::path dir = fresh("tape");
  spit(dir / "1.lrvx", whole.bytes);
  spit(dir / "2.lrvx", torn.bytes);
  spit(dir / "3.lrvx", live.bytes);

  for (const bool verify : {true, false})
  {
    Prints expected;
    uint64_t crc_errors = 0;
    uint64_t unknown = 0;
    uint64_t trades = 0;
    for (const Image* image : {&whole, &torn, &live})
    {
      Reference ref(image->bytes);
      ref.verifyCrc(verify);
      while (auto event = ref.next())
      {
        trades += static_cast<uint8_t>(event->front()) == kTrade ? 1 : 0;
        expected.push_back(std::move(*event));
      }
      crc_errors += ref.report().crc_errors;
      unknown += ref.report().unknown;
    }
    if (verify)
    {
      ASSERT_EQ(expected.size(), 1'200u);
      ASSERT_EQ(trades, 900u);
      ASSERT_EQ(crc_errors + unknown, 300u);
    }
    else
    {
      // The damaged frames carry times of their own, which the reader sorts by.
      std::sort(expected.begin(), expected.end());
    }

    BinaryLogReader reader(ReaderConfig{.data_dir = dir, .verify_crc = verify});
    Prints got;
    ASSERT_TRUE(reader.forEach(
        [&](const ReplayEvent& event)
        {
          got.push_back(printOf(event));
          return true;
        }));
    if (!verify)
    {
      std::sort(got.begin(), got.end());
    }
    EXPECT_TRUE(sameEvents(expected, got));
    const ReaderStats stats = reader.stats();
    EXPECT_EQ(stats.files_read, 3u);
    EXPECT_EQ(stats.events_read, expected.size());
    EXPECT_EQ(stats.trades_read, trades);
    EXPECT_EQ(stats.book_updates_read, expected.size() - trades);
    EXPECT_EQ(stats.bytes_read, data);
    EXPECT_EQ(stats.crc_errors, crc_errors);
    EXPECT_EQ(stats.unknown_frames_skipped, unknown);
    EXPECT_EQ(stats.segments_truncated, 1u);
  }
}

// A range of a sorted segment is entered through the index and left at the
// first event past it, and only the frames in between count as read.
TEST_F(UncompressedSegmentReadTest, ReaderEntersARangeThroughTheIndex)
{
  const Events events = tape(2'000);
  const fs::path dir = fresh("tape");
  ASSERT_NO_FATAL_FAILURE(writeSegment(dir / "tape.lrvx", events));
  std::vector<uint64_t> offsets;
  {
    BinaryLogIterator iter(dir / "tape.lrvx");
    ReplayEvent event;
    while (iter.next(event))
    {
      offsets.push_back(iter.lastEventOffset());
    }
    offsets.push_back(iter.header().index_offset);
  }
  ASSERT_EQ(offsets.size(), events.size() + 1);

  for (const auto& [first, last] : std::vector<std::pair<size_t, size_t>>{
           {0, 10}, {50, 60}, {100, 100}, {101, 750}, {999, 1'000}, {1'950, 1'998}})
  {
    SCOPED_TRACE("events " + std::to_string(first) + " to " + std::to_string(last));
    BinaryLogReader reader(ReaderConfig{.data_dir = dir,
                                        .from_ns = events[first].timestamp_ns,
                                        .to_ns = events[last].timestamp_ns});
    Prints got;
    ASSERT_TRUE(reader.streamForEach(
        [&](const ReplayEvent& event)
        {
          got.push_back(printOf(event));
          return true;
        }));
    EXPECT_TRUE(sameEvents(printsOf(Events(events.begin() + static_cast<std::ptrdiff_t>(first),
                                           events.begin() + static_cast<std::ptrdiff_t>(last) + 1)),
                           got));
    const size_t entry = first == 0 ? 0 : (first - 1) / kInterval * kInterval;
    EXPECT_EQ(reader.stats().bytes_read, offsets[last + 2] - offsets[entry]);
  }
}

}  // namespace
