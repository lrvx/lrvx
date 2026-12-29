// tests/support/segment_files.h
//
// Shared by the tests of what the segment operations and the writer leave on
// disk (test_segment_ops_*, test_capi_segment_merge, test_replay_writer_move):
// recordings to start from, segments and whole directories read back so that
// they can be compared, and a directory of its own for each test.

#pragma once

#include "lrvx/book/book_update.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace lrvx::test_segments
{

using namespace lrvx::replay;
namespace fs = std::filesystem;

inline constexpr int64_t kBase = 1'700'000'000'000'000'000LL;  // 2023-11-14 22:13:20 UTC
inline constexpr int64_t kStep = 1'000'000;
inline constexpr int64_t kSec = 1'000'000'000LL;
inline constexpr int64_t kHour = 3600 * kSec;

inline constexpr uint16_t kInterval = 100;  // events per block / index entry

inline constexpr std::array<CompressionType, 2> kCompressions{CompressionType::None, CompressionType::LZ4};

inline const char* nameOf(CompressionType c) { return c == CompressionType::LZ4 ? "lz4" : "uncompressed"; }

using Events = std::vector<ReplayEvent>;
using Prints = std::vector<std::string>;

inline ReplayEvent tradeAt(int64_t ts, int i, uint32_t symbol)
{
  ReplayEvent ev;
  ev.type = EventType::Trade;
  ev.timestamp_ns = ts;
  ev.trade.exchange_ts_ns = ts;
  ev.trade.recv_ts_ns = ts + 1;
  ev.trade.price_raw = 100'000 + i;
  ev.trade.qty_raw = 1 + i % 7;
  ev.trade.trade_id = static_cast<uint64_t>(i);
  ev.trade.symbol_id = symbol;
  ev.trade.side = static_cast<uint8_t>(i % 2);
  return ev;
}

// Every record type the format carries, symbols 1 to 3.
inline ReplayEvent eventAt(int64_t ts, int i)
{
  const uint32_t symbol = 1 + static_cast<uint32_t>(i) % 3;
  ReplayEvent ev;
  ev.timestamp_ns = ts;
  const auto book = [&](EventType type, BookUpdateType wire, size_t bids, size_t asks)
  {
    ev.type = type;
    ev.book_header.exchange_ts_ns = ts;
    ev.book_header.recv_ts_ns = ts + 1;
    ev.book_header.seq = i;
    ev.book_header.symbol_id = symbol;
    ev.book_header.bid_count = static_cast<uint16_t>(bids);
    ev.book_header.ask_count = static_cast<uint16_t>(asks);
    ev.book_header.type = static_cast<uint8_t>(wire);
    for (size_t l = 0; l < bids; ++l)
    {
      ev.bids.push_back({99'000 + i - static_cast<int64_t>(l), 5});
    }
    for (size_t l = 0; l < asks; ++l)
    {
      ev.asks.push_back({101'000 + i + static_cast<int64_t>(l), 7});
    }
  };
  switch (i % 10)
  {
    case 1:
      book(EventType::BookSnapshot, BookUpdateType::SNAPSHOT, 3, 2);
      break;
    case 3:
      book(EventType::BookDelta, BookUpdateType::DELTA, 1, 2);
      break;
    case 5:
      book(EventType::BookTop, BookUpdateType::TOP_OF_BOOK, 1, 1);
      break;
    case 7:
      ev.type = EventType::OptionQuote;
      ev.option_quote.exchange_ts_ns = ts;
      ev.option_quote.recv_ts_ns = ts + 1;
      ev.option_quote.mark_price_raw = 4'000 + i;
      ev.option_quote.symbol_id = symbol;
      break;
    case 9:
      ev.type = EventType::PoolState;
      ev.pool_state_header.exchange_ts_ns = ts;
      ev.pool_state_header.recv_ts_ns = ts + 1;
      ev.pool_state_header.symbol_id = symbol;
      ev.pool_state_header.sub_type = static_cast<uint8_t>(PoolStateKind::SwapDelta);
      ev.pool_state_header.payload_len = 16;
      ev.pool_state_payload.assign(16, static_cast<std::byte>(i % 251));
      break;
    default:
      return tradeAt(ts, i, symbol);
  }
  return ev;
}

inline Events tape(int n, int64_t first_ts = kBase, int64_t step = kStep, int first = 0)
{
  Events out;
  out.reserve(static_cast<size_t>(n));
  for (int i = 0; i < n; ++i)
  {
    out.push_back(eventAt(first_ts + i * step, first + i));
  }
  return out;
}

inline Events trades(int n, int64_t first_ts, int first)
{
  Events out;
  for (int i = 0; i < n; ++i)
  {
    out.push_back(tradeAt(first_ts + i * kStep, first + i, 1 + static_cast<uint32_t>(i) % 2));
  }
  return out;
}

inline Events operator+(Events a, const Events& b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

// The whole record of an event as bytes, so that two events compare equal only
// when nothing of either was lost.
inline std::string printOf(const ReplayEvent& ev)
{
  std::string out(1, static_cast<char>(ev.type));
  const auto add = [&out](const void* p, size_t n)
  {
    out.append(static_cast<const char*>(p), n);
  };
  switch (ev.type)
  {
    case EventType::Trade:
      add(&ev.trade, sizeof(ev.trade));
      break;
    case EventType::OptionQuote:
      add(&ev.option_quote, sizeof(ev.option_quote));
      break;
    case EventType::PoolState:
      add(&ev.pool_state_header, sizeof(ev.pool_state_header));
      add(ev.pool_state_payload.data(), ev.pool_state_payload.size());
      break;
    default:
      add(&ev.book_header, sizeof(ev.book_header));
      add(ev.bids.data(), ev.bids.size() * sizeof(replay::BookLevel));
      add(ev.asks.data(), ev.asks.size() * sizeof(replay::BookLevel));
      break;
  }
  return out;
}

inline Prints printsOf(const Events& events,
                       const std::function<bool(const ReplayEvent&)>& keep = nullptr)
{
  Prints out;
  for (const auto& ev : events)
  {
    if (!keep || keep(ev))
    {
      out.push_back(printOf(ev));
    }
  }
  return out;
}

inline bool writeEvent(BinaryLogWriter& w, const ReplayEvent& ev)
{
  switch (ev.type)
  {
    case EventType::Trade:
      return w.writeTrade(ev.trade);
    case EventType::OptionQuote:
      return w.writeOptionQuote(ev.option_quote);
    case EventType::PoolState:
      return w.writePoolState(ev.pool_state_header, ev.pool_state_payload.data(),
                              ev.pool_state_payload.size());
    default:
      return w.writeBook(ev.book_header, ev.bids, ev.asks);
  }
}

inline WriterConfig oneFile(const fs::path& path, CompressionType compression)
{
  return WriterConfig{.output_dir = path.parent_path(),
                      .output_filename = path.filename().string(),
                      .max_segment_bytes = 1ull << 40,
                      .index_interval = kInterval,
                      .compression = compression};
}

// Replaces a segment of that name.
inline void writeSegment(const fs::path& path, const Events& events,
                         CompressionType compression = CompressionType::None)
{
  WriterConfig config = oneFile(path, compression);
  config.replace_existing = true;
  BinaryLogWriter w(config);
  for (const auto& ev : events)
  {
    ASSERT_TRUE(writeEvent(w, ev));
  }
  w.close();
  ASSERT_TRUE(fs::exists(path));
}

// A segment a collector opened and has written no event to.
inline void writeEventlessSegment(const fs::path& path)
{
  SegmentHeader hdr{};
  hdr.created_ns = kBase;
  std::ofstream out(path, std::ios::binary);
  out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
}

inline void writeGarbage(const fs::path& path)
{
  std::ofstream out(path, std::ios::binary);
  out << std::string(200, 'x');
}

inline std::string slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::ostringstream bytes;
  bytes << in.rdbuf();
  return std::move(bytes).str();
}

inline void spit(const fs::path& p, const std::string& bytes)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

struct Contents
{
  bool opened{false};
  bool whole{false};
  bool index_usable{false};
  SegmentHeader header{};
  Prints events;
};

inline Contents contentsOf(const fs::path& path)
{
  Contents out;
  BinaryLogIterator iter(path);
  out.opened = iter.isValid();
  if (!out.opened)
  {
    return out;
  }
  out.header = iter.header();
  ReplayEvent ev;
  while (iter.next(ev))
  {
    out.events.push_back(printOf(ev));
  }
  out.whole = !iter.truncated() && iter.crcErrors() == 0 && iter.unknownFramesSkipped() == 0;
  BinaryLogIterator indexed(path);
  out.index_usable = indexed.loadIndex();
  return out;
}

inline ::testing::AssertionResult sameEvents(const Prints& expected, const Prints& actual)
{
  if (expected.size() != actual.size())
  {
    return ::testing::AssertionFailure()
           << "expected " << expected.size() << " events, got " << actual.size();
  }
  const auto diff = std::mismatch(expected.begin(), expected.end(), actual.begin());
  if (diff.first != expected.end())
  {
    return ::testing::AssertionFailure()
           << "event " << (diff.first - expected.begin()) << " of " << expected.size()
           << " differs";
  }
  return ::testing::AssertionSuccess();
}

inline ::testing::AssertionResult holds(const fs::path& path, const Prints& expected)
{
  const Contents got = contentsOf(path);
  if (!got.opened)
  {
    return ::testing::AssertionFailure() << path << " cannot be opened as a segment";
  }
  if (!got.whole)
  {
    return ::testing::AssertionFailure() << path << " cannot be read whole";
  }
  return sameEvents(expected, got.events) << " in " << path;
}

// ---- a directory before and after ------------------------------------------

using Listing = std::map<std::string, std::string>;

inline Listing listing(const fs::path& dir)
{
  Listing out;
  for (const auto& entry : fs::recursive_directory_iterator(dir))
  {
    const auto name = entry.path().lexically_relative(dir).generic_string();
    if (entry.is_symlink())
    {
      out[name] = "link to " + fs::read_symlink(entry.path()).string();
    }
    else if (entry.is_directory())
    {
      out[name] = "directory";
    }
    else if (entry.is_regular_file())
    {
      out[name] = slurp(entry.path());
    }
    else
    {
      out[name] = "special file";
    }
  }
  return out;
}

// The directory holds what it held, apart from the files named: those must be
// there now, with whatever content.
inline ::testing::AssertionResult onlyChanged(const Listing& before, const fs::path& dir,
                                              const std::set<std::string>& names)
{
  const Listing after = listing(dir);
  std::string what;
  for (const auto& [name, bytes] : before)
  {
    const auto it = after.find(name);
    if (it == after.end())
    {
      what += "\n  " + name + " is gone";
    }
    else if (it->second != bytes && names.count(name) == 0)
    {
      what += "\n  " + name + " changed (" + std::to_string(bytes.size()) + " bytes, now " +
              std::to_string(it->second.size()) + ")";
    }
  }
  for (const auto& [name, bytes] : after)
  {
    if (before.count(name) == 0 && names.count(name) == 0)
    {
      what += "\n  " + name + " was left behind (" + std::to_string(bytes.size()) + " bytes)";
    }
  }
  for (const auto& name : names)
  {
    if (after.count(name) == 0)
    {
      what += "\n  " + name + " is missing";
    }
  }
  if (!what.empty())
  {
    return ::testing::AssertionFailure() << "in " << dir << ":" << what;
  }
  return ::testing::AssertionSuccess();
}

inline ::testing::AssertionResult untouched(const Listing& before, const fs::path& dir)
{
  return onlyChanged(before, dir, {});
}

inline std::set<std::string> segmentsIn(const fs::path& dir)
{
  std::set<std::string> out;
  for (const auto& entry : fs::directory_iterator(dir.empty() ? "." : dir))
  {
    if (isSegmentExtension(entry.path().extension().string()))
    {
      out.insert(entry.path().filename().string());
    }
  }
  return out;
}

inline ::testing::AssertionResult mentions(const std::string& text, const fs::path& path)
{
  if (text.find(path.string()) != std::string::npos)
  {
    return ::testing::AssertionSuccess();
  }
  return ::testing::AssertionFailure() << '"' << text << "\" does not name " << path;
}

inline std::string joined(const std::vector<std::string>& errors)
{
  std::string out;
  for (const auto& e : errors)
  {
    out += e + "\n";
  }
  return out;
}

// ---- a file edited afterwards ----------------------------------------------

inline SegmentHeader headerIn(const std::string& bytes)
{
  SegmentHeader hdr{};
  std::memcpy(&hdr, bytes.data(), sizeof(hdr));
  return hdr;
}

inline void editFrame(const fs::path& path, int ordinal, const std::function<void(FrameHeader&)>& edit)
{
  std::string bytes = slurp(path);
  size_t pos = sizeof(SegmentHeader);
  FrameHeader fh{};
  for (int i = 0;; ++i)
  {
    ASSERT_LE(pos + sizeof(fh), bytes.size());
    std::memcpy(&fh, bytes.data() + pos, sizeof(fh));
    if (i == ordinal)
    {
      break;
    }
    pos += sizeof(fh) + fh.size;
  }
  edit(fh);
  std::memcpy(bytes.data() + pos, &fh, sizeof(fh));
  spit(path, bytes);
}

inline void spoilCrc(const fs::path& path, int ordinal)
{
  editFrame(path, ordinal, [](FrameHeader& fh)
            { fh.crc32 ^= 0x5A5A5A5Au; });
}

class WorkingDirectory
{
 public:
  explicit WorkingDirectory(const fs::path& dir) : _old(fs::current_path()) { fs::current_path(dir); }
  ~WorkingDirectory() { fs::current_path(_old); }
  WorkingDirectory(const WorkingDirectory&) = delete;
  WorkingDirectory& operator=(const WorkingDirectory&) = delete;

 private:
  fs::path _old;
};

// The time a segment says it was created at.
inline int64_t createdAt(const fs::path& path) { return headerIn(slurp(path)).created_ns; }

// A time no segment written now gets.
inline constexpr int64_t kEarlier = 1'600'000'000'000'000'000LL;

// Makes a segment one that was written earlier, and leaves everything else in
// it. A link is followed.
inline void backdate(const fs::path& path)
{
  std::string bytes = slurp(path);
  ASSERT_GE(bytes.size(), sizeof(SegmentHeader));
  std::memcpy(bytes.data() + offsetof(SegmentHeader, created_ns), &kEarlier, sizeof(kEarlier));
  spit(path, bytes);
}

#ifndef _WIN32
// Makes every write past `bytes` of a file fail while it lives. The limit is
// the whole process's, so nothing is printed and nothing else is written under
// it.
class FileSizeCap
{
 public:
  explicit FileSizeCap(uint64_t bytes)
  {
    _oldHandler = std::signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &_old);
    rlimit capped = _old;
    capped.rlim_cur = static_cast<rlim_t>(bytes);
    _set = setrlimit(RLIMIT_FSIZE, &capped) == 0;
  }
  ~FileSizeCap()
  {
    setrlimit(RLIMIT_FSIZE, &_old);
    std::signal(SIGXFSZ, _oldHandler);
  }
  FileSizeCap(const FileSizeCap&) = delete;
  FileSizeCap& operator=(const FileSizeCap&) = delete;
  bool set() const { return _set; }

 private:
  rlimit _old{};
  void (*_oldHandler)(int){SIG_DFL};
  bool _set{false};
};
#endif

// ---- fixture ---------------------------------------------------------------

class SegmentFilesTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    std::string name = std::string(info->test_suite_name()) + "_" + info->name();
    std::replace(name.begin(), name.end(), '/', '_');
    _dir = fs::temp_directory_path() / ("lrvx_" + name);
    fs::remove_all(_dir);
    fs::create_directories(_dir);
  }
  void TearDown() override { fs::remove_all(_dir); }

  // An empty directory, whatever an earlier round left in it.
  fs::path fresh(const std::string& name) const
  {
    fs::remove_all(_dir / name);
    fs::create_directories(_dir / name);
    return _dir / name;
  }

  fs::path _dir;
};

}  // namespace lrvx::test_segments
