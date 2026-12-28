// tests/test_segment_ops_metadata.cpp
//
// metadata.json beside the output of a segment operation: what it says about
// the segments of that directory, when it is left out or left alone, and when
// an operation is refused because two files name one symbol id differently.

#include "lrvx/log/log_stream.h"
#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/replay/merged_tape_reader.h"
#include "lrvx/replay/ops/segment_ops.h"
#include "lrvx/replay/recording_metadata.h"
#include "support/segment_files.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using ::testing::AnyOf;
using ::testing::IsEmpty;
using ::testing::Not;

namespace
{

// ---- recordings ------------------------------------------------------------

constexpr int kEvents = 60;
// The window extractTimeRange is asked for, in event numbers.
constexpr int kFrom = 10;
constexpr int kTo = 40;

const SymbolInfo kBtc{1, "BTCUSDT", "BTC", "USDT", 2, 5};
const SymbolInfo kEth{2, "ETHUSDT", "ETH", "USDT", 2, 4};
const SymbolInfo kSol{3, "SOLUSDT", "SOL", "USDT", 3, 2};
const SymbolInfo kXrp{9, "XRPUSDT", "XRP", "USDT", 4, 1};

// Its flags, counts and times are those of no recording written here, so one
// that is copied and not counted shows.
RecordingMetadata binanceSpot(std::vector<SymbolInfo> symbols = {kXrp, kSol, kBtc, kEth})
{
  RecordingMetadata m;
  m.recording_id = "rec-1";
  m.description = "spot pairs";
  m.exchange = "binance";
  m.exchange_type = "cex";
  m.instrument_type = "spot";
  m.connector_version = "1.4";
  m.symbols = std::move(symbols);
  m.total_trades = 777;
  m.total_book_updates = 888;
  m.book_depth = 20;
  m.recording_start = "2001-01-01T00:00:00.000Z";
  m.recording_end = "2031-01-01T00:00:00.000Z";
  m.hostname = "collector-3";
  m.timezone = "UTC";
  m.lrvx_version = "0.9";
  m.custom = {{"operator", "night shift"}, {"run", "7"}};
  return m;
}

// One that is in the output directory already.
RecordingMetadata ownFile(std::vector<SymbolInfo> symbols)
{
  auto own = binanceSpot(std::move(symbols));
  own.recording_id = "mine";
  own.description = "my own words";
  own.connector_version = "2.0";
  own.hostname = "desk";
  own.timezone = "Asia/Tokyo";
  own.lrvx_version = "0.1";
  own.custom = {{"checked", "yes"}, {"run", "8"}};
  own.has_book_deltas = true;
  own.total_trades = 5;
  own.total_book_updates = 6;
  own.recording_start = "2023-11-14T10:00:00.000Z";
  own.recording_end = "2023-11-14T11:00:00.000Z";
  return own;
}

fs::path metadataOf(const fs::path& dir) { return RecordingMetadata::metadataPath(dir); }

// One trade of each symbol, 1 ms apart.
Events tradesOf(const std::vector<uint32_t>& symbols, int64_t first_ts = kBase)
{
  Events out;
  for (const uint32_t symbol : symbols)
  {
    const int i = static_cast<int>(out.size());
    out.push_back(tradeAt(first_ts + i * kStep, i, symbol));
  }
  return out;
}

// ---- what a metadata.json says ---------------------------------------------

// A time of 2023-11-14 from 22:13:20 on.
std::string isoOf(int64_t ns)
{
  const int64_t ms = 80'000'000 + (ns - kBase) / 1'000'000;
  std::ostringstream out;
  out << "2023-11-14T" << std::setfill('0') << std::setw(2) << ms / 3'600'000 << ':' << std::setw(2)
      << ms / 60'000 % 60 << ':' << std::setw(2) << ms / 1000 % 60 << '.' << std::setw(3)
      << ms % 1000 << 'Z';
  return out.str();
}

// Every field, a line each. The order of the symbols is left open.
std::string textOf(const RecordingMetadata& m)
{
  std::ostringstream out;
  out << std::boolalpha << "recording_id: " << m.recording_id << "\ndescription: " << m.description
      << "\nexchange: " << m.exchange << "\nexchange_type: " << m.exchange_type
      << "\ninstrument_type: " << m.instrument_type
      << "\nconnector_version: " << m.connector_version << "\nhas_trades: " << m.has_trades
      << "\nhas_book_snapshots: " << m.has_book_snapshots
      << "\nhas_book_deltas: " << m.has_book_deltas << "\nhas_book_tops: " << m.has_book_tops
      << "\ntotal_trades: " << m.total_trades << "\ntotal_book_updates: " << m.total_book_updates
      << "\nbook_depth: " << m.book_depth << "\nrecording_start: " << m.recording_start
      << "\nrecording_end: " << m.recording_end << "\nprice_scale: " << m.price_scale
      << "\nqty_scale: " << m.qty_scale << "\nhostname: " << m.hostname
      << "\ntimezone: " << m.timezone << "\nlrvx_version: " << m.lrvx_version << "\n";
  auto symbols = m.symbols;
  std::stable_sort(symbols.begin(), symbols.end(), [](const SymbolInfo& a, const SymbolInfo& b)
                   { return a.symbol_id < b.symbol_id; });
  for (const auto& s : symbols)
  {
    out << "symbol " << s.symbol_id << ": '" << s.name << "' '" << s.base_asset << "' '"
        << s.quote_asset << "' " << int{s.price_precision} << " " << int{s.qty_precision} << "\n";
  }
  for (const auto& [key, value] : m.custom)
  {
    out << "custom " << key << ": " << value << "\n";
  }
  return out.str();
}

void expectMetadata(const fs::path& dir, const RecordingMetadata& expected)
{
  ASSERT_TRUE(fs::is_regular_file(metadataOf(dir))) << "no metadata.json in " << dir;
  EXPECT_EQ(textOf(RecordingMetadata::load(metadataOf(dir)).value()), textOf(expected));
}

// `m` with the symbols, flags, counts and times of these events.
RecordingMetadata describing(RecordingMetadata m, const Events& events)
{
  std::set<uint32_t> ids;
  const auto count = [&](auto... types)
  {
    return static_cast<uint64_t>(std::count_if(events.begin(), events.end(), [=](const auto& ev)
                                               { return ((ev.type == types) || ...); }));
  };
  std::vector<int64_t> times;
  for (const auto& ev : events)
  {
    ids.insert(ev.symbolId());
    times.push_back(ev.timestamp_ns);
  }
  std::erase_if(m.symbols, [&](const SymbolInfo& s)
                { return ids.count(s.symbol_id) == 0; });
  m.has_trades = count(EventType::Trade) > 0;
  m.has_book_snapshots = count(EventType::BookSnapshot) > 0;
  m.has_book_deltas = count(EventType::BookDelta) > 0;
  m.has_book_tops = count(EventType::BookTop) > 0;
  m.total_trades = count(EventType::Trade);
  m.total_book_updates =
      count(EventType::BookSnapshot, EventType::BookDelta, EventType::BookTop);
  m.recording_start = isoOf(*std::min_element(times.begin(), times.end()));
  m.recording_end = isoOf(*std::max_element(times.begin(), times.end()));
  return m;
}

// The events with the name of their instrument in place of the symbol id.
using Named = std::vector<std::pair<std::string, std::string>>;

std::string printWithoutSymbol(ReplayEvent ev)
{
  ev.trade.symbol_id = 0;
  ev.book_header.symbol_id = 0;
  ev.option_quote.symbol_id = 0;
  ev.pool_state_header.symbol_id = 0;
  return printOf(ev);
}

bool isTradeOrBook(const ReplayEvent& ev)
{
  return ev.type != EventType::OptionQuote && ev.type != EventType::PoolState;
}
bool isQuoteOrPool(const ReplayEvent& ev) { return !isTradeOrBook(ev); }

Named named(const Events& events, const std::map<uint32_t, std::string>& names,
            bool (*of)(const ReplayEvent&) = isTradeOrBook)
{
  Named out;
  for (const auto& ev : events)
  {
    if (!of(ev))
    {
      continue;
    }
    if (const auto it = names.find(ev.symbolId()); it != names.end())
    {
      out.emplace_back(it->second, printWithoutSymbol(ev));
    }
  }
  return out;
}

Named readBack(const fs::path& dir, bool (*of)(const ReplayEvent&) = isTradeOrBook,
               std::vector<uint32_t> filter = {})
{
  MergedTapeReader reader(
      MergedTapeReaderConfig{.tape_dirs = {dir}, .symbol_filter = std::move(filter)});
  std::map<uint32_t, std::string> names;
  for (const auto& s : reader.symbols())
  {
    names[s.global_id] = s.exchange + " " + s.name;
  }
  Named out;
  reader.streamEvents(
      [&](uint32_t, const ReplayEvent& ev)
      {
        if (of(ev))
        {
          const auto it = names.find(ev.symbolId());
          out.emplace_back(it != names.end() ? it->second : "no symbol of the reader",
                           printWithoutSymbol(ev));
        }
        return true;
      });
  return out;
}

const std::map<uint32_t, std::string> kNames{
    {1, "binance BTCUSDT"}, {2, "binance ETHUSDT"}, {3, "binance SOLUSDT"}};

// ---- the operations --------------------------------------------------------

bool keepsAll(const ReplayEvent&) { return true; }
bool keepsBooks(const ReplayEvent& ev) { return ev.type != EventType::Trade; }
bool keepsTrades(const ReplayEvent& ev) { return ev.type == EventType::Trade; }
bool keepsEth(const ReplayEvent& ev) { return ev.symbolId() == kEth.symbol_id; }
bool keepsWindow(const ReplayEvent& ev)
{
  return ev.timestamp_ns >= kBase + kFrom * kStep && ev.timestamp_ns <= kBase + kTo * kStep;
}

std::string errorOf(bool success, const std::vector<std::string>& errors)
{
  if (success != errors.empty())
  {
    return "success is " + std::to_string(success) + " with these errors: " + joined(errors);
  }
  std::string out;
  for (const auto& e : errors)
  {
    out += (out.empty() ? "" : "\n") + e;
  }
  return out;
}

// Reads in/tape.lrvx and writes to the directory `out`. Gives the error, empty
// after a success.
struct Operation
{
  const char* name;
  std::string (*run)(const fs::path& in, const fs::path& out, CompressionType compression);
  bool (*keeps)(const ReplayEvent&);
  std::vector<std::string> outputs;  // the segments it writes for tape(kEvents)
  std::string first_with_eth;        // the one the first event of ETHUSDT goes to
};

void PrintTo(const Operation& op, std::ostream* os) { *os << op.name; }

const std::string kOut = "out.lrvx";

const std::vector<Operation>& operations()
{
  static const std::vector<Operation> all{
      {"recompress",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         std::string error;
         const bool ok = SegmentOps::recompress(in / "tape.lrvx", out / kOut, c, &error);
         return ok == error.empty() ? error : "returned " + std::to_string(ok) + " with: " + error;
       },
       keepsAll,
       {kOut},
       kOut},
      {"filter",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         std::string error;
         SegmentOps::filter(in / "tape.lrvx", out / kOut, keepsBooks, oneFile(out / kOut, c),
                            &error);
         return error;
       },
       keepsBooks,
       {kOut},
       kOut},
      {"extractSymbols",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         std::string error;
         SegmentOps::extractSymbols(in / "tape.lrvx", out / kOut, {kEth.symbol_id},
                                    oneFile(out / kOut, c), &error);
         return error;
       },
       keepsEth,
       {kOut},
       kOut},
      {"extractTimeRange",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         std::string error;
         SegmentOps::extractTimeRange(in / "tape.lrvx", out / kOut, kBase + kFrom * kStep,
                                      kBase + kTo * kStep, oneFile(out / kOut, c), nullptr, &error);
         return error;
       },
       keepsWindow,
       {kOut},
       kOut},
      {"exportData",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         const auto r = SegmentOps::exportData(in / "tape.lrvx",
                                               ExportConfig{.output_path = out / kOut,
                                                            .format = ExportFormat::Binary,
                                                            .books_only = true,
                                                            .compression = c});
         return errorOf(r.success, r.errors);
       },
       keepsBooks,
       {kOut},
       kOut},
      {"exportDirectory",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         const auto r =
             SegmentOps::exportDirectory(in, ExportConfig{.output_path = out / kOut,
                                                          .format = ExportFormat::Binary,
                                                          .trades_only = true,
                                                          .compression = c});
         return errorOf(r.success, r.errors);
       },
       keepsTrades,
       {kOut},
       kOut},
      {"merge",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         const auto r = SegmentOps::merge(
             {in / "tape.lrvx"},
             MergeConfig{.output_dir = out, .output_name = kOut, .compression = c});
         return errorOf(r.success, r.errors);
       },
       keepsAll,
       {kOut},
       kOut},
      {"mergeDirectory",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         const auto r = SegmentOps::mergeDirectory(
             in, MergeConfig{.output_dir = out, .output_name = kOut, .compression = c});
         return errorOf(r.success, r.errors);
       },
       keepsAll,
       {kOut},
       kOut},
      {"split",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         const auto r = SegmentOps::split(
             in / "tape.lrvx", SplitConfig{.output_dir = out,
                                           .mode = SplitMode::ByEventCount,
                                           .events_per_file = 25,
                                           .compression = c});
         return errorOf(r.success, r.errors);
       },
       keepsAll,
       {"segment_000000.lrvx", "segment_000001.lrvx", "segment_000002.lrvx"},
       "segment_000000.lrvx"},
      {"splitDirectory",
       [](const fs::path& in, const fs::path& out, CompressionType c)
       {
         const auto r = SegmentOps::splitDirectory(
             in,
             SplitConfig{.output_dir = out, .mode = SplitMode::BySymbol, .compression = c});
         return errorOf(r.success, r.errors);
       },
       keepsAll,
       {"symbol_1.lrvx", "symbol_2.lrvx", "symbol_3.lrvx"},
       "symbol_2.lrvx"},
  };
  return all;
}

const Events& fullTape()
{
  static const Events events = tape(kEvents);
  return events;
}

Events keptOf(const Operation& op, const Events& events = fullTape())
{
  Events out;
  std::copy_if(events.begin(), events.end(), std::back_inserter(out), op.keeps);
  return out;
}

// The segments an operation writes are there and hold what it keeps.
void expectOutputs(const Operation& op, const fs::path& out, const Events& events = fullTape())
{
  Prints got;
  for (const auto& name : op.outputs)
  {
    const Contents part = contentsOf(out / name);
    ASSERT_TRUE(part.whole) << out / name;
    got.insert(got.end(), part.events.begin(), part.events.end());
  }
  Prints want = printsOf(keptOf(op, events));
  std::sort(got.begin(), got.end());
  std::sort(want.begin(), want.end());
  EXPECT_TRUE(sameEvents(want, got)) << " in " << out;
}

std::set<std::string> withMetadata(const Operation& op)
{
  std::set<std::string> out(op.outputs.begin(), op.outputs.end());
  out.insert("metadata.json");
  return out;
}

std::set<std::string> withoutMetadata(const Operation& op)
{
  return {op.outputs.begin(), op.outputs.end()};
}

// ---- files that cannot be read ---------------------------------------------

struct Unreadable
{
  const char* name;
  void (*make)(const fs::path& metadata);
};

std::vector<Unreadable> unreadables()
{
  std::vector<Unreadable> out{
      {"cut short", [](const fs::path& p)
       { spit(p, R"({"exchange": "binance", "symbols": [)"); }},
      {"empty", [](const fs::path& p)
       { spit(p, ""); }},
      {"no JSON at all", [](const fs::path& p)
       { writeGarbage(p); }},
      {"a directory", [](const fs::path& p)
       { fs::create_directories(p); }},
      {"a directory with a file in it", [](const fs::path& p)
       {
         fs::create_directories(p);
         spit(p / "note.txt", "mine");
       }},
#ifndef _WIN32
      // The content is for root, whom the mode does not stop.
      {"a file nobody may open", [](const fs::path& p)
       {
         writeGarbage(p);
         fs::permissions(p, fs::perms::none);
       }},
      {"a file that may only be written", [](const fs::path& p)
       {
         writeGarbage(p);
         fs::permissions(p, fs::perms::owner_write);
       }},
#endif
  };
  return out;
}

// ---- differences that make a recording another one -------------------------

struct Difference
{
  const char* name;
  void (*apply)(RecordingMetadata&);
};

const Difference kExchangeType{"exchange type", [](RecordingMetadata& m)
                               { m.exchange_type = "dex"; }};

// What makes an own file one of another recording.
const Difference kDifferences[] = {
    {"exchange", [](RecordingMetadata& m)
     { m.exchange = "bybit"; }},
    {"kind of instrument", [](RecordingMetadata& m)
     { m.instrument_type = "perpetual"; }},
    {"price scale", [](RecordingMetadata& m)
     { m.price_scale = 100; }},
    {"quantity scale", [](RecordingMetadata& m)
     { m.qty_scale = 1000; }},
};

// What input directories may not disagree on.
std::vector<Difference> inputDifferences()
{
  std::vector<Difference> out(std::begin(kDifferences), std::end(kDifferences));
  out.push_back(kExchangeType);
  return out;
}

// ---- log -------------------------------------------------------------------

class CapturedLog : public lrvx::ILogger
{
 public:
  CapturedLog() { lrvx::setGlobalLogger(this); }
  ~CapturedLog() override { lrvx::setGlobalLogger(nullptr); }
  CapturedLog(const CapturedLog&) = delete;
  CapturedLog& operator=(const CapturedLog&) = delete;

  void info(std::string_view msg) override { lines.emplace_back(msg); }
  void warn(std::string_view msg) override
  {
    lines.emplace_back(msg);
    warnings.emplace_back(msg);
  }
  void error(std::string_view msg) override { lines.emplace_back(msg); }

  std::vector<std::string> lines;
  std::vector<std::string> warnings;
};

// ---- fixtures --------------------------------------------------------------

class SegmentOpsMetadata : public SegmentFilesTest
{
 protected:
  // A directory with one segment, tape.lrvx, and the metadata.json given.
  fs::path recording(const std::string& name, const Events& events,
                     const std::optional<RecordingMetadata>& metadata,
                     CompressionType compression = CompressionType::None) const
  {
    const fs::path dir = fresh(name);
    writeSegment(dir / "tape.lrvx", events, compression);
    if (metadata)
    {
      EXPECT_TRUE(metadata->save(metadataOf(dir)));
    }
    return dir;
  }

  // Merges the tape.lrvx of each directory.
  static MergeResult mergeOf(const std::vector<fs::path>& dirs, const fs::path& out)
  {
    std::vector<fs::path> inputs;
    for (const auto& dir : dirs)
    {
      inputs.push_back(dir / "tape.lrvx");
    }
    return SegmentOps::merge(inputs, MergeConfig{.output_dir = out, .output_name = kOut});
  }

  // Keeps the many warnings these tests cause off the console as well.
  CapturedLog _log;
};

class MetadataOfOperation : public SegmentOpsMetadata,
                            public ::testing::WithParamInterface<Operation>
{
};

INSTANTIATE_TEST_SUITE_P(Each, MetadataOfOperation, ::testing::ValuesIn(operations()),
                         [](const auto& info)
                         { return std::string(info.param.name); });

// ---- one directory ---------------------------------------------------------

TEST_P(MetadataOfOperation, InTheDirectoryOfTheInputNothingChanges)
{
  const Operation& op = GetParam();
  struct State
  {
    const char* name;
    std::function<void(const fs::path&)> make;
  };
  std::vector<State> states{
      {"no metadata.json", [](const fs::path&) {}},
      {"one that does not describe the segments", [](const fs::path& p)
       { spit(p, "{ \"exchange\":\"binance\",\n\n \"unknown\": [1, 2] }"); }},
  };
  for (const auto& u : unreadables())
  {
    states.push_back({u.name, u.make});
  }
  for (const auto& state : states)
  {
    SCOPED_TRACE(state.name);
    std::vector<std::pair<std::string, std::function<fs::path(const fs::path&)>>> spellings{
        {"the same", [](const fs::path& d)
         { return d; }},
        {"dir/.", [](const fs::path& d)
         { return d / "."; }},
        {"dir/sub/..", [](const fs::path& d)
         { return d / "sub" / ".."; }},
        {"relative", [](const fs::path&)
         { return fs::path("."); }},
    };
#ifndef _WIN32
    spellings.push_back({"a link to it", [](const fs::path& d)
                         {
                           const fs::path link = d.parent_path() / "link";
                           fs::remove(link);
                           fs::create_directory_symlink(d, link);
                           return link;
                         }});
#endif
    for (const auto& [spelling, spelled] : spellings)
    {
      for (const bool input_spelled : {false, true})
      {
        SCOPED_TRACE(spelling + (input_spelled ? " as the input" : " as the output"));
        const fs::path dir = recording("rec", fullTape(), std::nullopt);
        fs::create_directories(dir / "sub");
        state.make(metadataOf(dir));
        const auto before = listing(dir);
        const WorkingDirectory in_it(dir);
        const fs::path other = spelled(dir);
        EXPECT_EQ(op.run(input_spelled ? other : dir, input_spelled ? dir : other,
                         CompressionType::None),
                  "");
        EXPECT_TRUE(onlyChanged(before, dir, withoutMetadata(op)));
        expectOutputs(op, dir);
      }
    }
  }
}

TEST_F(SegmentOpsMetadata, TwoSpellingsOfOneDirectoryAreOneDirectory)
{
  const fs::path dir = fresh("rec");
  fs::create_directories(dir / "sub");
  writeSegment(dir / "a.lrvx", tradesOf({1, 2}));
  writeSegment(dir / "b.lrvx", tradesOf({3}, kBase + kSec));
  ASSERT_TRUE(binanceSpot().save(metadataOf(dir)));
  const auto before = listing(dir);
  const auto r = SegmentOps::merge({dir / "a.lrvx", dir / "sub" / ".." / "b.lrvx"},
                                   MergeConfig{.output_dir = dir / ".", .output_name = kOut});
  EXPECT_EQ(errorOf(r.success, r.errors), "");
  EXPECT_TRUE(onlyChanged(before, dir, {kOut}));

  const fs::path out = fresh("out");
  const auto elsewhere =
      SegmentOps::merge({dir / "a.lrvx", dir / "sub" / ".." / "b.lrvx"},
                        MergeConfig{.output_dir = out, .output_name = kOut});
  EXPECT_EQ(errorOf(elsewhere.success, elsewhere.errors), "");
  expectMetadata(out, describing(binanceSpot(), tradesOf({1, 2}) + tradesOf({3}, kBase + kSec)));
}

// The output directory is that of one input only.
TEST_F(SegmentOpsMetadata, AMergeIntoTheDirectoryOfOneInputExtendsItsMetadata)
{
  for (const bool first : {true, false})
  {
    SCOPED_TRACE(first ? "of the first input" : "of the second input");
    auto mine = binanceSpot({kBtc});
    mine.recording_start = "2023-11-14T22:13:20.000Z";
    mine.recording_end = "2023-11-14T22:13:20.000Z";
    mine.has_trades = true;
    auto theirs = binanceSpot({kEth});
    theirs.recording_id = "rec-2";
    const fs::path here = recording("here", tradesOf({1}), mine);
    const fs::path there = recording("there", tradesOf({2}, kBase + kSec), theirs);
    const auto before = listing(here);
    const auto r =
        mergeOf(first ? std::vector{here, there} : std::vector{there, here}, here);
    EXPECT_EQ(errorOf(r.success, r.errors), "");
    EXPECT_TRUE(onlyChanged(before, here, {kOut, "metadata.json"}));

    auto expected = mine;
    expected.symbols = {kBtc, kEth};
    expected.total_trades = 0;
    expected.total_book_updates = 0;
    expected.recording_end = "2023-11-14T22:13:21.000Z";
    expectMetadata(here, expected);
  }
}

// The merged file takes the place of the only segment that was there.
TEST_F(SegmentOpsMetadata, AMergeOverOneOfItsInputsLeavesNoOtherSegment)
{
  const auto mine = ownFile({kBtc});
  const fs::path here = recording("here", tradesOf({1}), mine);
  const fs::path there = recording("there", tradesOf({2}, kBase + kSec), binanceSpot({kEth}));
  const auto r = SegmentOps::merge({here / "tape.lrvx", there / "tape.lrvx"},
                                   MergeConfig{.output_dir = here, .output_name = "tape.lrvx"});
  EXPECT_EQ(errorOf(r.success, r.errors), "");
  EXPECT_TRUE(onlyChanged({}, here, {"tape.lrvx", "metadata.json"}));
  auto expected = mine;
  expected.symbols = {kBtc, kEth};
  expectMetadata(here, describing(expected, tradesOf({1}) + tradesOf({2}, kBase + kSec)));
}

// ---- written ---------------------------------------------------------------

TEST_P(MetadataOfOperation, AnotherDirectoryGetsTheMetadataOfWhatWasWritten)
{
  const Operation& op = GetParam();
  for (const auto compression : kCompressions)
  {
    for (const bool there : {true, false})
    {
      SCOPED_TRACE(std::string(nameOf(compression)) +
                   (there ? ", an empty directory" : ", a directory that is not there yet"));
      auto metadata = binanceSpot();
      metadata.has_trades = op.keeps == keepsBooks;  // the opposite of what is written
      const fs::path in = recording("rec", fullTape(), metadata, compression);
      const auto before = listing(in);
      fs::path out = fresh("out");
      if (!there)
      {
        out = out / "new" / "deeper";
      }
      EXPECT_EQ(op.run(in, out, compression), "");
      expectOutputs(op, out);
      EXPECT_TRUE(onlyChanged({}, out, withMetadata(op)));
      EXPECT_TRUE(untouched(before, in));
      expectMetadata(out, describing(metadata, keptOf(op)));
    }
  }
}

TEST_P(MetadataOfOperation, TheTimesAreTheSmallestAndTheLargestInAnyOrder)
{
  const Operation& op = GetParam();
  Events events = tape(kEvents, kBase + 999'999);
  std::reverse(events.begin(), events.end());
  std::swap(events.front(), events[20]);
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path in = recording("rec", events, binanceSpot());
    const fs::path out = fresh("out");
    EXPECT_EQ(op.run(in, out, compression), "");
    expectOutputs(op, out, events);
    expectMetadata(out, describing(binanceSpot(), keptOf(op, events)));
  }
}

TEST_P(MetadataOfOperation, TheSameAgainGivesTheSameFile)
{
  const Operation& op = GetParam();
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  EXPECT_EQ(op.run(in, out, CompressionType::LZ4), "");
  const std::string first = slurp(metadataOf(out));
  for (int again = 0; again < 2; ++again)
  {
    EXPECT_EQ(op.run(in, out, CompressionType::LZ4), "");
    EXPECT_EQ(slurp(metadataOf(out)), first);
    EXPECT_TRUE(onlyChanged({}, out, withMetadata(op)));
  }
}

TEST_F(SegmentOpsMetadata, TheFlagsAndCountsAreThoseOfTheTypesWritten)
{
  struct Case
  {
    const char* name;
    int i;  // of eventAt
    bool trades, snapshots, deltas, tops;
  };
  const Case cases[] = {
      {"trade", 0, true, false, false, false},
      {"snapshot", 1, false, true, false, false},
      {"delta", 3, false, false, true, false},
      {"top", 5, false, false, false, true},
      {"option quote", 7, false, false, false, false},
      {"pool state", 9, false, false, false, false},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    Events events;
    for (int k = 0; k < 3; ++k)
    {
      events.push_back(eventAt(kBase + k * kStep, c.i));
    }
    const SymbolInfo written = std::array{kBtc, kEth, kSol}[static_cast<size_t>(c.i) % 3];
    for (const bool said : {false, true})
    {
      auto metadata = binanceSpot();
      metadata.has_trades = metadata.has_book_snapshots = said;
      metadata.has_book_deltas = metadata.has_book_tops = said;
      const fs::path in = recording("rec", events, metadata);
      const fs::path out = fresh("out");
      const auto r = mergeOf({in}, out);
      EXPECT_EQ(errorOf(r.success, r.errors), "");

      auto expected = metadata;
      expected.symbols = {written};
      expected.has_trades = c.trades;
      expected.has_book_snapshots = c.snapshots;
      expected.has_book_deltas = c.deltas;
      expected.has_book_tops = c.tops;
      expected.total_trades = c.trades ? 3 : 0;
      expected.total_book_updates = c.snapshots || c.deltas || c.tops ? 3 : 0;
      expected.recording_start = "2023-11-14T22:13:20.000Z";
      expected.recording_end = "2023-11-14T22:13:20.002Z";
      expectMetadata(out, expected);
    }
  }
}

TEST_F(SegmentOpsMetadata, TheTimesAreMillisecondsRoundedDown)
{
  struct Case
  {
    std::vector<int64_t> times;
    const char* start;
    const char* end;
  };
  const Case cases[] = {
      {{kBase}, "2023-11-14T22:13:20.000Z", "2023-11-14T22:13:20.000Z"},
      {{kBase + 5'999'999, kBase + 1'999'999, kBase + 3'000'000},
       "2023-11-14T22:13:20.001Z",
       "2023-11-14T22:13:20.005Z"},
      {{kBase + 999'999'999, kBase + kHour * 2 - 1},
       "2023-11-14T22:13:20.999Z",
       "2023-11-15T00:13:19.999Z"},
      {{1}, "1970-01-01T00:00:00.000Z", "1970-01-01T00:00:00.000Z"},
      {{0, 0}, "", ""},
      // An event without a time says nothing of when the recording was made.
      {{kBase, 0}, "2023-11-14T22:13:20.000Z", "2023-11-14T22:13:20.000Z"},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.start);
    Events events;
    for (const int64_t ts : c.times)
    {
      events.push_back(tradeAt(ts, 0, 1));
    }
    const fs::path in = recording("rec", events, binanceSpot());
    for (const bool merged : {true, false})
    {
      const fs::path out = fresh("out");
      if (merged)
      {
        EXPECT_TRUE(mergeOf({in}, out).success);
      }
      else
      {
        EXPECT_TRUE(SegmentOps::recompress(in / "tape.lrvx", out / kOut, CompressionType::LZ4));
      }
      auto expected = binanceSpot({kBtc});
      expected.has_trades = true;
      expected.total_trades = c.times.size();
      expected.total_book_updates = 0;
      expected.recording_start = c.start;
      expected.recording_end = c.end;
      expectMetadata(out, expected);
    }
  }
}

TEST_F(SegmentOpsMetadata, EverySymbolOfManyIsNamed)
{
  std::vector<uint32_t> ids;
  std::vector<SymbolInfo> symbols;
  for (const uint32_t id : {1u, 63u, 64u, 65u, 129u, 257u, 1'025u, 65'537u, 4'000'000'001u})
  {
    ids.push_back(id);
    symbols.push_back({id, "S" + std::to_string(id), "S", "USDT", 2, 2});
  }
  // Each after every other one, and one of them alone.
  Events events;
  for (const uint32_t first : ids)
  {
    for (const uint32_t second : ids)
    {
      events = events + tradesOf({first, second}, kBase + static_cast<int64_t>(events.size()) * kStep);
    }
  }
  for (const auto& written : {events, tradesOf({65})})
  {
    const fs::path in = recording("rec", written, binanceSpot(symbols));
    const fs::path out = fresh("out");
    EXPECT_TRUE(mergeOf({in}, out).success);
    expectMetadata(out, describing(binanceSpot(symbols), written));
  }
}

TEST_F(SegmentOpsMetadata, SeveralSegmentsOfOneDirectoryAreCountedTogether)
{
  const Events first = tradesOf({1, 1, 2});
  const Events second = {eventAt(kBase + 5 * kStep, 1), eventAt(kBase + 9 * kStep, 5)};
  const fs::path in = fresh("rec");
  writeSegment(in / "a.lrvx", first);
  writeSegment(in / "b.floxlog", second);
  ASSERT_TRUE(binanceSpot().save(metadataOf(in)));
  const auto expected = describing(binanceSpot(), first + second);
  ASSERT_EQ(expected.total_trades, 3u);
  ASSERT_EQ(expected.total_book_updates, 2u);

  const auto merged = SegmentOps::mergeDirectory(
      in, MergeConfig{.output_dir = _dir / "merged", .output_name = kOut});
  EXPECT_EQ(errorOf(merged.success, merged.errors), "");
  expectMetadata(_dir / "merged", expected);

  const auto exported = SegmentOps::exportDirectory(
      in, ExportConfig{.output_path = _dir / "exported" / kOut, .format = ExportFormat::Binary});
  EXPECT_EQ(errorOf(exported.success, exported.errors), "");
  expectMetadata(_dir / "exported", expected);

  for (const auto mode : {SplitMode::ByTime, SplitMode::ByEventCount, SplitMode::BySize,
                          SplitMode::BySymbol})
  {
    SCOPED_TRACE(static_cast<int>(mode));
    const fs::path out = fresh("split");
    const auto split = SegmentOps::splitDirectory(in, SplitConfig{.output_dir = out, .mode = mode});
    EXPECT_EQ(errorOf(split.success, split.errors), "");
    expectMetadata(out, expected);
  }
}

// Without a file name the writer gives the names and goes on to the next file
// when one is full. All of them are outputs of the call.
TEST_F(SegmentOpsMetadata, AFilterThatWritesSeveralFilesHasOneMetadata)
{
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  WriterConfig config{.output_dir = out, .max_segment_bytes = 2000};
  config.rotation_callback = [](void*, const fs::path& dir, uint32_t number)
  { return dir / ("part" + std::to_string(number) + ".lrvx"); };
  std::string error;
  EXPECT_EQ(SegmentOps::filter(in / "tape.lrvx", out, keepsAll, config, &error),
            static_cast<uint64_t>(kEvents));
  EXPECT_EQ(error, "");
  EXPECT_GT(segmentsIn(out).size(), 2u);
  expectMetadata(out, describing(binanceSpot(), fullTape()));
}

// ---- several input directories ---------------------------------------------

TEST_F(SegmentOpsMetadata, ASymbolIsFilledFromEveryFileThatKnowsIt)
{
  const std::array<SymbolInfo, 3> known{{
      {1, "", "BTC", "", 2, 5},
      {1, "BTCUSDT", "", "", 1, 6},
      {1, "", "", "USDT", 3, 0},
  }};
  std::array<size_t, 3> order{0, 1, 2};
  do
  {
    std::vector<fs::path> dirs;
    std::string trace;
    for (const size_t k : order)
    {
      trace += std::to_string(k);
      auto metadata = binanceSpot({known[k], kXrp});
      metadata.book_depth = static_cast<uint16_t>(std::array{5, 400, 20}[k]);
      dirs.push_back(recording("in" + std::to_string(k),
                               tradesOf({1}, kBase + static_cast<int64_t>(k) * kSec), metadata));
    }
    SCOPED_TRACE(trace);
    const fs::path out = fresh("out");
    const auto r = mergeOf(dirs, out);
    EXPECT_EQ(errorOf(r.success, r.errors), "");

    auto expected = binanceSpot({{1, "BTCUSDT", "BTC", "USDT", 3, 6}});
    expected.book_depth = 400;
    expected.has_trades = true;
    expected.total_trades = 3;
    expected.total_book_updates = 0;
    expected.recording_start = "2023-11-14T22:13:20.000Z";
    expected.recording_end = "2023-11-14T22:13:22.000Z";
    expectMetadata(out, expected);
  } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(SegmentOpsMetadata, SymbolsTypesAndTimesOfAllDirectoriesAreJoined)
{
  const Events a = tradesOf({3}, kBase + 2 * kSec);
  const Events b = {eventAt(kBase + 3 * kSec, 3)};                                // a delta of 1
  const Events c = {eventAt(kBase + kSec, 7), eventAt(kBase + kSec + kStep, 1)};  // 2: quote, book
  std::vector<std::pair<std::string, std::pair<Events, SymbolInfo>>> each{
      {"a", {a, kSol}}, {"b", {b, kBtc}}, {"c", {c, kEth}}};
  for (size_t n = 1; n <= 3; ++n)
  {
    for (int rotated = 0; rotated < 3; ++rotated)
    {
      SCOPED_TRACE(std::to_string(n) + " directories, " + each.front().first + " first");
      std::vector<fs::path> dirs;
      Events all;
      std::vector<SymbolInfo> symbols;
      for (size_t k = 0; k < n; ++k)
      {
        const auto& [name, what] = each[k];
        dirs.push_back(recording(name, what.first, binanceSpot({what.second, kXrp})));
        all = all + what.first;
        symbols.push_back(what.second);
      }
      const fs::path out = fresh("out");
      const auto r = mergeOf(dirs, out);
      EXPECT_EQ(errorOf(r.success, r.errors), "");
      EXPECT_EQ(r.events_written, all.size());
      expectMetadata(out, describing(binanceSpot(symbols), all));
      std::rotate(each.begin(), each.begin() + 1, each.end());
    }
  }
}

TEST_F(SegmentOpsMetadata, ATextIsKeptWhenAllDirectoriesSayTheSame)
{
  struct Text
  {
    const char* name;
    void (*set)(RecordingMetadata&, const std::string&);
  };
  const Text texts[] = {
      {"recording_id", [](RecordingMetadata& m, const std::string& v)
       { m.recording_id = v; }},
      {"description", [](RecordingMetadata& m, const std::string& v)
       { m.description = v; }},
      {"connector_version", [](RecordingMetadata& m, const std::string& v)
       { m.connector_version = v; }},
      {"hostname", [](RecordingMetadata& m, const std::string& v)
       { m.hostname = v; }},
      {"timezone", [](RecordingMetadata& m, const std::string& v)
       { m.timezone = v; }},
      {"lrvx_version", [](RecordingMetadata& m, const std::string& v)
       { m.lrvx_version = v; }},
      {"a custom entry", [](RecordingMetadata& m, const std::string& v)
       {
         m.custom.erase("run");
         if (!v.empty())
         {
           m.custom["run"] = v;
         }
       }},
  };
  for (const auto& text : texts)
  {
    for (const size_t n : {2u, 3u})
    {
      for (size_t odd = 0; odd <= n; ++odd)
      {
        SCOPED_TRACE(std::string(text.name) + ", " + std::to_string(n) + " directories, " +
                     (odd < n ? "another in " + std::to_string(odd) : "the same in all"));
        std::vector<fs::path> dirs;
        std::vector<uint32_t> ids;
        for (size_t k = 0; k < n; ++k)
        {
          auto metadata = binanceSpot({kBtc});
          text.set(metadata, k == odd ? "another" : "the same");
          dirs.push_back(recording("in" + std::to_string(k),
                                   tradesOf({1}, kBase + static_cast<int64_t>(k) * kStep),
                                   metadata));
          ids.push_back(1);
        }
        const fs::path out = fresh("out");
        const auto r = mergeOf(dirs, out);
        EXPECT_EQ(errorOf(r.success, r.errors), "");
        auto expected = describing(binanceSpot({kBtc}), tradesOf(ids));
        text.set(expected, odd < n ? "" : "the same");
        expectMetadata(out, expected);
      }
    }
  }
}

TEST_F(SegmentOpsMetadata, ACustomEntryThatOneDirectoryLacksIsLeftOut)
{
  auto more = binanceSpot({kBtc});
  more.custom["only here"] = "1";
  const auto less = binanceSpot({kBtc});
  for (const bool more_first : {true, false})
  {
    const fs::path a = recording("a", tradesOf({1}), more_first ? more : less);
    const fs::path b = recording("b", tradesOf({1}), more_first ? less : more);
    const fs::path out = fresh("out");
    EXPECT_TRUE(mergeOf({a, b}, out).success);
    EXPECT_EQ(RecordingMetadata::load(metadataOf(out)).value().custom, less.custom);
  }
}

TEST_F(SegmentOpsMetadata, AnEmptyTextAgreesWithAny)
{
  struct Text
  {
    const char* name;
    std::string RecordingMetadata::*field;
  };
  const Text texts[] = {
      {"exchange", &RecordingMetadata::exchange},
      {"exchange type", &RecordingMetadata::exchange_type},
      {"kind of instrument", &RecordingMetadata::instrument_type},
  };
  for (const auto& text : texts)
  {
    for (size_t empty = 0; empty < 3; ++empty)
    {
      for (const bool agree : {true, false})
      {
        SCOPED_TRACE(std::string(text.name) + " empty in " + std::to_string(empty) +
                     (agree ? ", the others agree" : ", the others do not"));
        std::vector<fs::path> dirs;
        for (size_t k = 0; k < 3; ++k)
        {
          auto metadata = binanceSpot({std::array{kBtc, kEth, kSol}[k]});
          if (k == empty)
          {
            metadata.*text.field = "";
          }
          else if (!agree && k == (empty + 1) % 3)
          {
            metadata.*text.field = "another";
          }
          dirs.push_back(recording("in" + std::to_string(k),
                                   tradesOf({static_cast<uint32_t>(k) + 1}), metadata));
        }
        const fs::path out = fresh("out");
        const auto r = mergeOf(dirs, out);
        EXPECT_EQ(errorOf(r.success, r.errors), "");
        EXPECT_EQ(r.events_written, 3u);
        if (!agree)
        {
          EXPECT_TRUE(onlyChanged({}, out, {kOut}));
          continue;
        }
        auto expected = binanceSpot({kBtc, kEth, kSol});
        expected.has_trades = true;
        expected.total_trades = 3;
        expected.total_book_updates = 0;
        expected.recording_start = expected.recording_end = "2023-11-14T22:13:20.000Z";
        expectMetadata(out, expected);
      }
    }
  }
}

TEST_F(SegmentOpsMetadata, AnEmptyTextIsNoConflictOverASymbol)
{
  for (const auto field : {&RecordingMetadata::exchange, &RecordingMetadata::exchange_type,
                           &RecordingMetadata::instrument_type})
  {
    for (const bool empty_first : {true, false})
    {
      auto empty = binanceSpot({kBtc});
      empty.*field = "";
      const fs::path a = recording("a", tradesOf({1}), empty_first ? empty : binanceSpot({kBtc}));
      const fs::path b = recording("b", tradesOf({1}), empty_first ? binanceSpot({kBtc}) : empty);
      const fs::path out = fresh("out");
      const auto r = mergeOf({a, b}, out);
      EXPECT_EQ(errorOf(r.success, r.errors), "");
      expectMetadata(out, describing(binanceSpot({kBtc}), tradesOf({1, 1}, kBase - kStep / 2)));
    }
  }
}

TEST_F(SegmentOpsMetadata, ScalesThatAgreeAreKept)
{
  auto scaled = binanceSpot({kBtc, kEth});
  scaled.price_scale = 100;
  scaled.qty_scale = 1000;
  const fs::path a = recording("a", tradesOf({1}), scaled);
  const fs::path b = recording("b", tradesOf({2}, kBase + kStep), scaled);
  const fs::path out = fresh("out");
  const auto r = mergeOf({a, b}, out);
  EXPECT_EQ(errorOf(r.success, r.errors), "");
  expectMetadata(out, describing(scaled, tradesOf({1, 2})));

  // An own file of the same scales is one of the same recording.
  writeSegment(out / "other.lrvx", tradesOf({1}));
  const auto again = mergeOf({a, b}, out);
  EXPECT_EQ(errorOf(again.success, again.errors), "");
  auto expected = describing(scaled, tradesOf({1, 2}));
  expected.total_trades = 0;
  expectMetadata(out, expected);
}

// ---- not written -----------------------------------------------------------

TEST_P(MetadataOfOperation, AnInputDirectoryWithNoReadableFileGivesNone)
{
  const Operation& op = GetParam();
  auto cases = unreadables();
  cases.push_back({"no file", [](const fs::path&) {}});
  for (const auto& c : cases)
  {
    for (const char* own : {"no own file", "an own file", "an own file and other segments"})
    {
      SCOPED_TRACE(std::string(c.name) + ", " + own);
      const fs::path in = recording("rec", fullTape(), std::nullopt);
      c.make(metadataOf(in));
      const fs::path out = fresh("out");
      if (own != std::string("no own file"))
      {
        ASSERT_TRUE(binanceSpot({kXrp}).save(metadataOf(out)));
      }
      if (own == std::string("an own file and other segments"))
      {
        writeSegment(out / "other.lrvx", tradesOf({9}));
      }
      const auto before = listing(out);
      const auto in_before = listing(in);
      EXPECT_EQ(op.run(in, out, CompressionType::None), "");
      expectOutputs(op, out);
      EXPECT_TRUE(onlyChanged(before, out, withoutMetadata(op)));
      EXPECT_TRUE(untouched(in_before, in));
    }
  }
}

TEST_F(SegmentOpsMetadata, OneOfSeveralInputDirectoriesWithNoReadableFileGivesNone)
{
  auto cases = unreadables();
  cases.push_back({"no file", [](const fs::path&) {}});
  for (const auto& c : cases)
  {
    for (const size_t n : {2u, 3u})
    {
      for (size_t odd = 0; odd < n; ++odd)
      {
        for (const bool own : {false, true})
        {
          SCOPED_TRACE(std::string(c.name) + " in " + std::to_string(odd) + " of " +
                       std::to_string(n) + (own ? ", an own file" : ""));
          std::vector<fs::path> dirs;
          Events all;
          for (size_t k = 0; k < n; ++k)
          {
            const Events events = tradesOf({static_cast<uint32_t>(k) + 1},
                                           kBase + static_cast<int64_t>(k) * kStep);
            dirs.push_back(recording(
                "in" + std::to_string(k), events,
                k == odd ? std::nullopt : std::optional(binanceSpot({kBtc, kEth, kSol}))));
            all = all + events;
          }
          c.make(metadataOf(dirs[odd]));
          const fs::path out = fresh("out");
          if (own)
          {
            ASSERT_TRUE(binanceSpot().save(metadataOf(out)));
          }
          const auto before = listing(out);
          const auto r = mergeOf(dirs, out);
          EXPECT_EQ(errorOf(r.success, r.errors), "");
          EXPECT_TRUE(onlyChanged(before, out, {kOut}));
          EXPECT_TRUE(holds(out / kOut, printsOf(all)));
        }
      }
    }
  }
}

TEST_F(SegmentOpsMetadata, InputsThatDisagreeGiveNone)
{
  for (const auto& difference : inputDifferences())
  {
    for (const size_t n : {2u, 3u})
    {
      for (size_t odd = 0; odd < n; ++odd)
      {
        for (const bool own : {false, true})
        {
          SCOPED_TRACE(std::string(difference.name) + " of " + std::to_string(odd) + " of " +
                       std::to_string(n) + (own ? ", an own file" : ""));
          std::vector<fs::path> dirs;
          Events all;
          for (size_t k = 0; k < n; ++k)
          {
            // A symbol of its own each: one id for two instruments is an error.
            auto metadata = binanceSpot({std::array{kBtc, kEth, kSol}[k]});
            if (k == odd)
            {
              difference.apply(metadata);
            }
            const Events events = tradesOf({static_cast<uint32_t>(k) + 1},
                                           kBase + static_cast<int64_t>(k) * kStep);
            dirs.push_back(recording("in" + std::to_string(k), events, metadata));
            all = all + events;
          }
          const fs::path out = fresh("out");
          if (own)
          {
            ASSERT_TRUE(binanceSpot().save(metadataOf(out)));
          }
          const auto before = listing(out);
          const auto r = mergeOf(dirs, out);
          EXPECT_EQ(errorOf(r.success, r.errors), "");
          EXPECT_TRUE(onlyChanged(before, out, {kOut}));
          EXPECT_TRUE(holds(out / kOut, printsOf(all)));
        }
      }
    }
  }
}

TEST_P(MetadataOfOperation, OtherSegmentsWithNoMetadataGetNone)
{
  const Operation& op = GetParam();
  for (const char* other : {"other.lrvx", "other.floxlog", ".hidden.lrvx", "_other.lrvx"})
  {
    SCOPED_TRACE(other);
    const fs::path in = recording("rec", fullTape(), binanceSpot());
    const fs::path out = fresh("out");
    writeSegment(out / other, tradesOf({1}));
    const auto before = listing(out);
    EXPECT_EQ(op.run(in, out, CompressionType::None), "");
    expectOutputs(op, out);
    EXPECT_TRUE(onlyChanged(before, out, withoutMetadata(op)));
  }
}

TEST_P(MetadataOfOperation, WhatIsNoOtherSegmentDoesNotKeepTheMetadataAway)
{
  const Operation& op = GetParam();
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  writeGarbage(out / "._other.lrvx");
  writeGarbage(out / "._other.floxlog");
  writeGarbage(out / "notes.txt");
  writeSegment(out / "other.lrvx.bak", tradesOf({1}));
  fs::create_directories(out / "directory.lrvx");
  fs::create_directories(out / "sub");
  writeSegment(out / "sub" / "other.lrvx", tradesOf({1}));
  const auto before = listing(out);
  EXPECT_EQ(op.run(in, out, CompressionType::None), "");
  expectOutputs(op, out);
  EXPECT_TRUE(onlyChanged(before, out, withMetadata(op)));
  expectMetadata(out, describing(binanceSpot(), keptOf(op)));
}

// The segments an earlier call wrote are replaced, so there is no other one.
TEST_P(MetadataOfOperation, OlderOutputsOfTheCallAreNoOtherSegments)
{
  const Operation& op = GetParam();
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  EXPECT_EQ(op.run(in, out, CompressionType::None), "");
  ASSERT_TRUE(fs::remove(metadataOf(out)));
  EXPECT_EQ(op.run(in, out, CompressionType::None), "");
  expectMetadata(out, describing(binanceSpot(), keptOf(op)));
}

TEST_F(SegmentOpsMetadata, ATextExportWritesNone)
{
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  for (const auto format : {ExportFormat::CSV, ExportFormat::JSON, ExportFormat::JSONLines})
  {
    SCOPED_TRACE(static_cast<int>(format));
    const ExportConfig config{.output_path = _dir / "out" / "tape.txt", .format = format};
    fresh("out");
    EXPECT_TRUE(SegmentOps::exportData(in / "tape.lrvx", config).success);
    EXPECT_TRUE(onlyChanged({}, _dir / "out", {"tape.txt"}));
    fresh("out");
    EXPECT_TRUE(SegmentOps::exportDirectory(in, config).success);
    EXPECT_TRUE(onlyChanged({}, _dir / "out", {"tape.txt"}));
  }
}

TEST_F(SegmentOpsMetadata, TheLogSaysWhyNoneIsWritten)
{
  auto of_bybit = binanceSpot({kEth});
  of_bybit.exchange = "bybit";
  struct Case
  {
    const char* name;
    std::optional<RecordingMetadata> second;
    bool garbage;
    bool other_segment;
  };
  const Case cases[] = {
      {"an input directory has none", std::nullopt, false, false},
      {"that of an input directory cannot be read", std::nullopt, true, false},
      {"the inputs disagree", of_bybit, false, false},
      {"other segments and no own file", binanceSpot({kEth}), false, true},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    const fs::path a = recording("a", tradesOf({1}), binanceSpot({kBtc}));
    const fs::path b = recording("b", tradesOf({2}), c.second);
    if (c.garbage)
    {
      writeGarbage(metadataOf(b));
    }
    const fs::path out = fresh("out");
    if (c.other_segment)
    {
      writeSegment(out / "other.lrvx", tradesOf({9}));
    }
    _log.lines.clear();
    EXPECT_TRUE(mergeOf({a, b}, out).success);
    EXPECT_FALSE(fs::exists(metadataOf(out)));
    EXPECT_THAT(_log.lines, Not(IsEmpty()));
  }
}

// ---- an own file, and only outputs of the call -----------------------------

TEST_P(MetadataOfOperation, AnOwnFileKeepsItsTextsAndDescribesTheOutputs)
{
  const Operation& op = GetParam();
  // The second names an instrument that is gone from the directory, and
  // another one under an id that is written.
  for (const auto& symbols :
       {std::vector{kBtc, kEth, kSol}, std::vector{kXrp, SymbolInfo{2, "OLDUSDT", "OLD", "USDT"}},
        std::vector<SymbolInfo>{}})
  {
    for (const bool older_outputs : {false, true})
    {
      SCOPED_TRACE(std::to_string(symbols.size()) + " symbols" +
                   (older_outputs ? ", over older outputs" : ""));
      const fs::path in = recording("rec", fullTape(), binanceSpot());
      const fs::path out = fresh("out");
      if (older_outputs)
      {
        ASSERT_EQ(op.run(in, out, CompressionType::None), "");
      }
      auto own = ownFile(symbols);
      own.recording_end = "2023-11-16T00:00:00.000Z";
      ASSERT_TRUE(own.save(metadataOf(out)));
      writeGarbage(out / "._other.lrvx");
      const auto before = listing(out);
      EXPECT_EQ(op.run(in, out, CompressionType::None), "");
      expectOutputs(op, out);
      EXPECT_TRUE(onlyChanged(before, out, withMetadata(op)));
      auto expected = own;
      expected.symbols = binanceSpot().symbols;
      expectMetadata(out, describing(expected, keptOf(op)));
    }
  }
}

TEST_P(MetadataOfOperation, AnOwnFileOfAnotherRecordingIsReplaced)
{
  const Operation& op = GetParam();
  for (const auto& difference : kDifferences)
  {
    for (const auto& symbols : {std::vector{kBtc, kEth, kSol}, std::vector{kXrp}})
    {
      SCOPED_TRACE(std::string(difference.name) + ", " + std::to_string(symbols.size()) +
                   " symbols");
      const fs::path in = recording("rec", fullTape(), binanceSpot());
      const fs::path out = fresh("out");
      auto own = ownFile(symbols);
      difference.apply(own);
      ASSERT_TRUE(own.save(metadataOf(out)));
      EXPECT_EQ(op.run(in, out, CompressionType::None), "");
      expectOutputs(op, out);
      expectMetadata(out, describing(binanceSpot(), keptOf(op)));
    }
  }
}

// ---- an own file, and other segments ---------------------------------------

TEST_P(MetadataOfOperation, AnOwnFileWithOtherSegmentsIsExtended)
{
  const Operation& op = GetParam();
  struct Case
  {
    const char* name;
    const char* start;  // of the own file
    const char* end;
    bool starts_earlier;
    bool ends_later;
    uint16_t depth;
  };
  const Case cases[] = {
      {"before", "2023-11-14T10:00:00.000Z", "2023-11-14T11:00:00.000Z", true, false, 5},
      {"after", "2023-11-14T23:00:00.000Z", "2023-11-15T01:00:00.000Z", false, true, 20},
      {"around", "2022-12-31T23:59:59.999Z", "2024-01-01T00:00:00.000Z", true, true, 50},
      {"inside", "2023-11-14T22:13:20.030Z", "2023-11-14T22:13:20.031Z", false, false, 0},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    const fs::path in = recording("rec", fullTape(), binanceSpot());
    const fs::path out = fresh("out");
    writeSegment(out / "other.lrvx", tradesOf({9}));
    auto own = ownFile({kXrp, kEth});
    own.recording_start = c.start;
    own.recording_end = c.end;
    own.book_depth = c.depth;
    own.has_trades = false;
    own.has_book_deltas = true;
    ASSERT_TRUE(own.save(metadataOf(out)));
    const auto before = listing(out);
    EXPECT_EQ(op.run(in, out, CompressionType::None), "");
    expectOutputs(op, out);
    EXPECT_TRUE(onlyChanged(before, out, withMetadata(op)));

    const auto written = describing(binanceSpot(), keptOf(op));
    auto expected = own;
    expected.symbols = written.symbols;
    std::erase_if(expected.symbols, [](const SymbolInfo& s)
                  { return s.symbol_id == kEth.symbol_id; });
    expected.symbols.push_back(kXrp);
    expected.symbols.push_back(kEth);
    expected.has_trades = written.has_trades;
    expected.has_book_snapshots = written.has_book_snapshots;
    expected.has_book_tops = written.has_book_tops;
    expected.total_trades = 0;
    expected.total_book_updates = 0;
    expected.book_depth = std::max(c.depth, written.book_depth);
    expected.recording_start = c.starts_earlier ? c.start : written.recording_start;
    expected.recording_end = c.ends_later ? c.end : written.recording_end;
    expectMetadata(out, expected);
  }
}

TEST_F(SegmentOpsMetadata, AnOwnFileWithOtherSegmentsKeepsItsFlags)
{
  const Events quotes{eventAt(kBase, 7)};
  ASSERT_EQ(quotes[0].type, EventType::OptionQuote);
  bool RecordingMetadata::*const flags[] = {
      &RecordingMetadata::has_trades, &RecordingMetadata::has_book_snapshots,
      &RecordingMetadata::has_book_deltas, &RecordingMetadata::has_book_tops};
  for (const auto kept : flags)
  {
    SCOPED_TRACE(std::find(flags, std::end(flags), kept) - flags);
    const fs::path in = recording("rec", quotes, binanceSpot());
    const fs::path out = fresh("out");
    writeSegment(out / "other.lrvx", tradesOf({9}));
    auto own = ownFile({kXrp});
    for (const auto flag : flags)
    {
      own.*flag = flag == kept;
    }
    ASSERT_TRUE(own.save(metadataOf(out)));
    EXPECT_TRUE(mergeOf({in}, out).success);
    const auto got = RecordingMetadata::load(metadataOf(out)).value();
    for (const auto flag : flags)
    {
      EXPECT_EQ(got.*flag, flag == kept);
    }
  }
}

TEST_P(MetadataOfOperation, AForeignOwnFileThatNamesNoneOfTheSymbolsStays)
{
  const Operation& op = GetParam();
  for (const auto& difference : kDifferences)
  {
    SCOPED_TRACE(difference.name);
    const fs::path in = recording("rec", fullTape(), binanceSpot());
    const fs::path out = fresh("out");
    writeSegment(out / "other.lrvx", tradesOf({9}));
    auto own = ownFile({kXrp});
    difference.apply(own);
    ASSERT_TRUE(own.save(metadataOf(out)));
    const auto before = listing(out);
    EXPECT_EQ(op.run(in, out, CompressionType::None), "");
    expectOutputs(op, out);
    EXPECT_TRUE(onlyChanged(before, out, withoutMetadata(op)));
  }
}

TEST_P(MetadataOfOperation, AnOwnFileThatCannotBeReadStays)
{
  const Operation& op = GetParam();
  for (const auto& c : unreadables())
  {
    for (const bool others : {false, true})
    {
      SCOPED_TRACE(std::string(c.name) + (others ? ", other segments" : ""));
      const fs::path in = recording("rec", fullTape(), binanceSpot());
      const fs::path out = fresh("out");
      c.make(metadataOf(out));
      if (others)
      {
        writeSegment(out / "other.lrvx", tradesOf({9}));
      }
      const auto before = listing(out);
      _log.warnings.clear();
      EXPECT_EQ(op.run(in, out, CompressionType::None), "");
      EXPECT_THAT(_log.warnings, Not(IsEmpty()));
      expectOutputs(op, out);
      EXPECT_TRUE(onlyChanged(before, out, withoutMetadata(op)));
    }
  }
}

// ---- one id, two instruments -----------------------------------------------

std::string conflict(const fs::path& output, uint32_t id, const std::string& one,
                     const fs::path& in_one, const std::string& other, const fs::path& in_other)
{
  return "Cannot write output file: " + output.string() + ": Symbol " + std::to_string(id) +
         " is " + one + " in " + metadataOf(in_one).string() + " and " + other + " in " +
         metadataOf(in_other).string();
}

struct Clash
{
  const char* name;
  void (*apply)(RecordingMetadata&);  // to a file that names BTCUSDT as 7
  std::string said;                   // of that file
};

const std::vector<Clash>& clashes()
{
  static const std::vector<Clash> all{
      {"another name", [](RecordingMetadata& m)
       { m.symbols[0].name = "ETHUSDT"; },
       "ETHUSDT (binance spot)"},
      {"another exchange", [](RecordingMetadata& m)
       { m.exchange = "bybit"; },
       "BTCUSDT (bybit spot)"},
      {"another exchange type", kExchangeType.apply, "BTCUSDT (binance spot)"},
      {"another kind", [](RecordingMetadata& m)
       { m.instrument_type = "perpetual"; },
       "BTCUSDT (binance perpetual)"},
      {"another name and exchange", [](RecordingMetadata& m)
       {
         m.symbols[0].name = "ETHUSDT";
         m.exchange = "bybit";
       },
       "ETHUSDT (bybit spot)"},
  };
  return all;
}

// It names one symbol more, which no other file in the case should name.
RecordingMetadata namingSeven(const SymbolInfo& other, const std::string& name = "BTCUSDT")
{
  return binanceSpot({{7, name, "BTC", "USDT", 2, 5}, other});
}

TEST_F(SegmentOpsMetadata, OneIdForTwoInstrumentsIsAnError)
{
  // The trades of either directory: of the symbol in question, or of another.
  struct Written
  {
    const char* name;
    uint32_t a;
    uint32_t b;
  };
  const Written cases[] = {{"by both", 7, 7}, {"by the first", 7, 2}, {"by the second", 3, 7}};
  for (const auto& clash : clashes())
  {
    for (const bool odd_first : {true, false})
    {
      for (const auto& written : cases)
      {
        for (const std::string there : {"nothing", "older files", "other segments"})
        {
          SCOPED_TRACE(std::string(clash.name) + (odd_first ? " in the first" : " in the second") +
                       ", written " + written.name + ", at the output: " + there);
          auto of_a = namingSeven(kSol);
          auto of_b = namingSeven(kEth);
          clash.apply(odd_first ? of_a : of_b);
          const fs::path a = recording("a", tradesOf({written.a}), of_a);
          const fs::path b = recording("b", tradesOf({written.b}), of_b);
          const fs::path out = fresh("out");
          if (there == "older files")
          {
            writeSegment(out / kOut, tradesOf({7}));
            ASSERT_TRUE(ownFile({kXrp}).save(metadataOf(out)));
          }
          else if (there == "other segments")
          {
            writeSegment(out / "other.lrvx", tradesOf({9}));
          }
          const auto before = listing(out);
          const auto r = mergeOf({a, b}, out);
          EXPECT_FALSE(r.success);
          EXPECT_EQ(r.events_written, 0u);
          const std::string usual = "BTCUSDT (binance spot)";
          const std::string in_a = odd_first ? clash.said : usual;
          const std::string in_b = odd_first ? usual : clash.said;
          EXPECT_THAT(joined(r.errors), AnyOf(conflict(out / kOut, 7, in_a, a, in_b, b) + "\n",
                                              conflict(out / kOut, 7, in_b, b, in_a, a) + "\n"));
          EXPECT_TRUE(untouched(before, out));
        }
      }
    }
  }
}

TEST_F(SegmentOpsMetadata, OneIdForTwoInstrumentsIsAnErrorInTheDirectoryOfAnInputToo)
{
  const fs::path a = recording("a", tradesOf({7}), namingSeven(kSol));
  const fs::path b = recording("b", tradesOf({7}), namingSeven(kEth, "ETHUSDT"));
  for (const auto& out : {a, b})
  {
    const auto before = listing(out);
    const auto r = mergeOf({a, b}, out);
    EXPECT_FALSE(r.success);
    const std::string btc = "BTCUSDT (binance spot)";
    const std::string eth = "ETHUSDT (binance spot)";
    EXPECT_THAT(joined(r.errors), AnyOf(conflict(out / kOut, 7, btc, a, eth, b) + "\n",
                                        conflict(out / kOut, 7, eth, b, btc, a) + "\n"));
    EXPECT_TRUE(untouched(before, out));
  }
}

// The scales are named where they are not the usual ones.
TEST_F(SegmentOpsMetadata, OneIdForTwoScalesIsAnErrorThatNamesThem)
{
  struct Case
  {
    int64_t price;
    int64_t qty;
    std::string said;
  };
  const Case cases[] = {
      {100, 100'000'000, "scales 100 and 100000000)"},
      {100'000'000, 1000, "scales 100000000 and 1000)"},
      {100, 1000, "scales 100 and 1000)"},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.said);
    auto scaled = namingSeven(kEth);
    scaled.price_scale = c.price;
    scaled.qty_scale = c.qty;
    const fs::path a = recording("a", tradesOf({7}), namingSeven(kSol));
    const fs::path b = recording("b", tradesOf({7}), scaled);
    const fs::path out = fresh("out");
    const auto r = mergeOf({a, b}, out);
    EXPECT_FALSE(r.success);
    ASSERT_EQ(r.errors.size(), 1u);
    const std::string& error = r.errors[0];
    EXPECT_THAT(error, ::testing::StartsWith("Cannot write output file: " + (out / kOut).string() +
                                             ": Symbol 7 is BTCUSDT (binance spot"));
    EXPECT_THAT(error, ::testing::HasSubstr("BTCUSDT (binance spot) in " + metadataOf(a).string()));
    EXPECT_THAT(error, ::testing::HasSubstr(c.said + " in " + metadataOf(b).string()));
    EXPECT_TRUE(untouched({}, out));
  }
}

TEST_F(SegmentOpsMetadata, ASymbolWithoutANameIsNamedSo)
{
  auto other = namingSeven(kEth, "");
  other.exchange = "bybit";
  const fs::path a = recording("a", tradesOf({7}), namingSeven(kSol, ""));
  const fs::path b = recording("b", tradesOf({7}), other);
  const fs::path out = fresh("out");
  const auto r = mergeOf({a, b}, out);
  EXPECT_FALSE(r.success);
  const std::string in_a = "a symbol without a name (binance spot)";
  const std::string in_b = "a symbol without a name (bybit spot)";
  EXPECT_THAT(joined(r.errors), AnyOf(conflict(out / kOut, 7, in_a, a, in_b, b) + "\n",
                                      conflict(out / kOut, 7, in_b, b, in_a, a) + "\n"));
  EXPECT_TRUE(untouched({}, out));
}

// A third directory, with or without a metadata.json, does not hide it.
TEST_F(SegmentOpsMetadata, OneIdForTwoInstrumentsIsAnErrorWhereNoFileWouldBeWritten)
{
  for (const char* third : {"agrees", "no file", "garbage", "another exchange"})
  {
    for (size_t place = 0; place < 3; ++place)
    {
      SCOPED_TRACE(std::string("the third directory: ") + third + ", place " +
                   std::to_string(place));
      const fs::path a = recording("a", tradesOf({7}), namingSeven(kEth));
      const fs::path b = recording("b", tradesOf({7}, kBase + kStep), namingSeven(kXrp, "ETHUSDT"));
      auto metadata = binanceSpot({kSol});
      if (third == std::string("another exchange"))
      {
        metadata.exchange = "bybit";
      }
      const fs::path c = recording("c", tradesOf({3}, kBase + 2 * kStep), metadata);
      if (third == std::string("no file"))
      {
        fs::remove(metadataOf(c));
      }
      else if (third == std::string("garbage"))
      {
        writeGarbage(metadataOf(c));
      }
      std::vector<fs::path> dirs{a, b};
      dirs.insert(dirs.begin() + static_cast<std::ptrdiff_t>(place), c);
      const fs::path out = fresh("out");
      const auto r = mergeOf(dirs, out);
      EXPECT_FALSE(r.success);
      EXPECT_EQ(r.events_written, 0u);
      const std::string btc = "BTCUSDT (binance spot)";
      const std::string eth = "ETHUSDT (binance spot)";
      EXPECT_THAT(joined(r.errors), AnyOf(conflict(out / kOut, 7, btc, a, eth, b) + "\n",
                                          conflict(out / kOut, 7, eth, b, btc, a) + "\n"));
      EXPECT_TRUE(untouched({}, out));
    }
  }
}

TEST_F(SegmentOpsMetadata, TheThirdDirectoryMayBeTheOneThatDiffers)
{
  for (size_t odd = 0; odd < 3; ++odd)
  {
    SCOPED_TRACE(odd);
    std::vector<fs::path> dirs;
    for (size_t k = 0; k < 3; ++k)
    {
      dirs.push_back(recording("in" + std::to_string(k), tradesOf({7}),
                               namingSeven(kSol, k == odd ? "ETHUSDT" : "BTCUSDT")));
    }
    const fs::path out = fresh("out");
    const auto r = mergeOf(dirs, out);
    EXPECT_FALSE(r.success);
    const std::string error = joined(r.errors);
    EXPECT_THAT(error, ::testing::StartsWith("Cannot write output file: " + (out / kOut).string() +
                                             ": Symbol 7 is "));
    EXPECT_THAT(error, ::testing::HasSubstr("ETHUSDT (binance spot) in " +
                                            metadataOf(dirs[odd]).string()));
    EXPECT_THAT(error, ::testing::HasSubstr("BTCUSDT (binance spot) in "));
    EXPECT_TRUE(untouched({}, out));
  }
}

TEST_F(SegmentOpsMetadata, ASymbolOfWhichNothingIsWrittenIsNoError)
{
  for (const auto& clash : clashes())
  {
    SCOPED_TRACE(clash.name);
    auto odd = namingSeven(kEth);
    clash.apply(odd);
    const fs::path a = recording("a", tradesOf({3}), namingSeven(kSol));
    const fs::path b = recording("b", tradesOf({2}, kBase + kStep), odd);
    const fs::path out = fresh("out");
    const auto r = mergeOf({a, b}, out);
    EXPECT_EQ(errorOf(r.success, r.errors), "");
    EXPECT_EQ(r.events_written, 2u);
    EXPECT_TRUE(holds(out / kOut, printsOf(tradesOf({3}) + tradesOf({2}, kBase + kStep))));
    if (clash.name == std::string("another name"))
    {
      const auto got = RecordingMetadata::load(metadataOf(out)).value();
      EXPECT_EQ(std::count_if(got.symbols.begin(), got.symbols.end(), [](const SymbolInfo& s)
                              { return s.symbol_id == 7; }),
                0);
    }
    else
    {
      EXPECT_TRUE(onlyChanged({}, out, {kOut}));
    }
  }
}

TEST_P(MetadataOfOperation, AnIdThatTheOwnFileGivesToAnotherIsAnError)
{
  const Operation& op = GetParam();
  struct Case
  {
    const char* name;
    void (*apply)(RecordingMetadata&);  // to an own file that names ETHUSDT as 2
    std::string said;
  };
  const Case cases[] = {
      {"another name", [](RecordingMetadata& m)
       { m.symbols[1].name = "OLDUSDT"; },
       "OLDUSDT (binance spot)"},
      {"another exchange", kDifferences[0].apply, "ETHUSDT (bybit spot)"},
      {"another kind", kDifferences[1].apply, "ETHUSDT (binance perpetual)"},
      {"another name and exchange", [](RecordingMetadata& m)
       {
         m.symbols[1].name = "OLDUSDT";
         m.exchange = "bybit";
       },
       "OLDUSDT (bybit spot)"},
  };
  for (const auto& c : cases)
  {
    for (const bool older_outputs : {false, true})
    {
      SCOPED_TRACE(std::string(c.name) + (older_outputs ? ", over older outputs" : ""));
      const fs::path in = recording("rec", fullTape(), binanceSpot());
      const fs::path out = fresh("out");
      if (older_outputs)
      {
        ASSERT_EQ(op.run(in, out, CompressionType::None), "");
        for (const auto& name : op.outputs)
        {
          ASSERT_NO_FATAL_FAILURE(backdate(out / name));
        }
      }
      writeSegment(out / "other.lrvx", tradesOf({9}));
      auto own = ownFile({kXrp, kEth});
      c.apply(own);
      ASSERT_TRUE(own.save(metadataOf(out)));
      const auto before = listing(out);
      const std::string error = op.run(in, out, CompressionType::None);
      EXPECT_EQ(error.substr(0, error.find('\n')),
                conflict(out / op.first_with_eth, 2, c.said, out, "ETHUSDT (binance spot)", in));
      EXPECT_TRUE(untouched(before, out));
    }
  }
}

TEST_P(MetadataOfOperation, AnIdOfTheOwnFileOfWhichNothingIsWrittenIsNoError)
{
  const Operation& op = GetParam();
  // XRPUSDT is named by the input and has no event.
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  writeSegment(out / "other.lrvx", tradesOf({9}));
  auto own = ownFile({{9, "OLDUSDT", "OLD", "USDT", 1, 1}});
  ASSERT_TRUE(own.save(metadataOf(out)));
  EXPECT_EQ(op.run(in, out, CompressionType::None), "");
  expectOutputs(op, out);
  auto expected = describing(binanceSpot(), keptOf(op)).symbols;
  expected.push_back({9, "OLDUSDT", "OLD", "USDT", 1, 1});
  auto got = RecordingMetadata::load(metadataOf(out)).value();
  auto want = got;
  want.symbols = expected;
  EXPECT_EQ(textOf(got), textOf(want));
}

TEST_F(SegmentOpsMetadata, TheOwnFileIsAskedBeforeItIsKnownWhetherOneIsWritten)
{
  for (const char* second : {"no file", "another exchange"})
  {
    SCOPED_TRACE(second);
    auto other = binanceSpot({kSol});
    other.exchange = "bybit";
    const fs::path a = recording("a", tradesOf({2}), binanceSpot({kEth}));
    const fs::path b =
        recording("b", tradesOf({3}),
                  second == std::string("no file") ? std::nullopt : std::optional(other));
    const fs::path out = fresh("out");
    writeSegment(out / "other.lrvx", tradesOf({9}));
    ASSERT_TRUE(ownFile({{2, "OLDUSDT", "OLD", "USDT", 1, 1}}).save(metadataOf(out)));
    const auto before = listing(out);
    const auto r = mergeOf({a, b}, out);
    EXPECT_FALSE(r.success);
    EXPECT_EQ(joined(r.errors), conflict(out / kOut, 2, "OLDUSDT (binance spot)", out,
                                         "ETHUSDT (binance spot)", a) +
                                    "\n");
    EXPECT_TRUE(untouched(before, out));
  }
}

// ---- metadata given by the caller ------------------------------------------

TEST_F(SegmentOpsMetadata, MetadataInTheConfigIsWhatTheFileIsWrittenFrom)
{
  struct Write
  {
    const char* name;
    std::string (*run)(const fs::path& in, const WriterConfig& config);
    const Operation* op;
  };
  const Write writes[] = {
      {"filter",
       [](const fs::path& in, const WriterConfig& config)
       {
         std::string error;
         SegmentOps::filter(in / "tape.lrvx", config.output_dir / kOut, keepsBooks, config, &error);
         return error;
       },
       &operations()[1]},
      {"extractSymbols",
       [](const fs::path& in, const WriterConfig& config)
       {
         std::string error;
         SegmentOps::extractSymbols(in / "tape.lrvx", config.output_dir / kOut, {kEth.symbol_id},
                                    config, &error);
         return error;
       },
       &operations()[2]},
      {"extractTimeRange",
       [](const fs::path& in, const WriterConfig& config)
       {
         std::string error;
         SegmentOps::extractTimeRange(in / "tape.lrvx", config.output_dir / kOut,
                                      kBase + kFrom * kStep, kBase + kTo * kStep, config, nullptr,
                                      &error);
         return error;
       },
       &operations()[3]},
  };
  struct Input
  {
    const char* name;
    void (*make)(const fs::path& metadata);
  };
  std::vector<Input> inputs{
      {"no file", [](const fs::path&) {}},
      {"a file of another exchange", [](const fs::path& p)
       {
         auto m = binanceSpot();
         m.exchange = "bybit";
         EXPECT_TRUE(m.save(p));
       }},
  };
  for (const auto& u : unreadables())
  {
    inputs.push_back({u.name, u.make});
  }

  RecordingMetadata given = ownFile({{1, "A", "B", "C", 1, 1}, {2, "D", "E", "F", 0, 0}, kXrp});
  given.recording_id = "given";
  given.exchange = "kraken";
  given.price_scale = 100;
  for (const auto& write : writes)
  {
    for (const auto& input : inputs)
    {
      for (const char* there : {"nothing", "other segments", "an own file", "both"})
      {
        SCOPED_TRACE(std::string(write.name) + ", the input directory: " + input.name +
                     ", the output directory: " + there);
        const fs::path in = recording("rec", fullTape(), std::nullopt);
        input.make(metadataOf(in));
        const fs::path out = fresh("out");
        if (there == std::string("other segments") || there == std::string("both"))
        {
          writeSegment(out / "other.lrvx", tradesOf({9}));
        }
        if (there == std::string("an own file") || there == std::string("both"))
        {
          // Under these ids it names other instruments than the one given.
          ASSERT_TRUE(ownFile({kBtc, kEth}).save(metadataOf(out)));
        }
        const auto before = listing(out);
        auto config = oneFile(out / kOut, CompressionType::None);
        config.metadata = given;
        EXPECT_EQ(write.run(in, config), "");
        expectOutputs(*write.op, out);
        EXPECT_TRUE(onlyChanged(before, out, {kOut, "metadata.json"}));
        const auto got = RecordingMetadata::load(metadataOf(out)).value();
        EXPECT_EQ(got.recording_id, "given");
        EXPECT_EQ(got.description, given.description);
        EXPECT_EQ(got.exchange, "kraken");
        EXPECT_EQ(got.exchange_type, "cex");
        EXPECT_EQ(got.instrument_type, "spot");
        EXPECT_EQ(got.hostname, given.hostname);
        EXPECT_EQ(got.price_scale, 100);
        EXPECT_EQ(got.qty_scale, 100'000'000);
        EXPECT_EQ(got.custom, given.custom);
        auto symbols = got;
        symbols.symbols = given.symbols;
        EXPECT_EQ(textOf(got), textOf(symbols));
        const auto written = describing(given, keptOf(*write.op));
        EXPECT_EQ(got.total_trades, written.total_trades);
        EXPECT_EQ(got.total_book_updates, written.total_book_updates);
      }
    }
  }
}

// ---- put in place together -------------------------------------------------

TEST_P(MetadataOfOperation, WithNoEventTheOwnFileStays)
{
  const Operation& op = GetParam();
  for (const char* input : {"no event at all", "none that is kept"})
  {
    for (const bool own : {false, true})
    {
      SCOPED_TRACE(std::string(input) + (own ? ", an own file" : ", no own file"));
      // A trade of BTCUSDT before the window, or a quote of it for exportDirectory.
      const bool eventless = input == std::string("no event at all");
      if (!eventless && op.keeps == keepsAll)
      {
        continue;
      }
      const Events left_out{op.keeps == keepsTrades ? eventAt(kBase, 3) : tradeAt(kBase, 0, 1)};
      const fs::path in = recording("rec", left_out, binanceSpot());
      if (eventless)
      {
        writeEventlessSegment(in / "tape.lrvx");
      }
      else
      {
        ASSERT_TRUE(keptOf(op, left_out).empty());
      }
      const fs::path out = fresh("out");
      if (own)
      {
        ASSERT_TRUE(ownFile({kEth}).save(metadataOf(out)));
      }
      const std::string before = own ? slurp(metadataOf(out)) : "";
      const std::string error = op.run(in, out, CompressionType::None);
      if (!eventless)
      {
        EXPECT_EQ(error, "");
      }
      EXPECT_EQ(fs::exists(metadataOf(out)), own);
      EXPECT_EQ(slurp(metadataOf(out)), before);
    }
  }
}

TEST_P(MetadataOfOperation, AnInputThatIsDamagedChangesNothing)
{
  const Operation& op = GetParam();
  for (const bool own : {false, true})
  {
    SCOPED_TRACE(own ? "an own file" : "no own file");
    const fs::path in = recording("rec", fullTape(), binanceSpot());
    const fs::path out = fresh("out");
    ASSERT_EQ(op.run(in, out, CompressionType::None), "");
    for (const auto& name : op.outputs)
    {
      ASSERT_NO_FATAL_FAILURE(backdate(out / name));
    }
    fs::remove(metadataOf(out));
    if (own)
    {
      ASSERT_TRUE(ownFile({kEth}).save(metadataOf(out)));
    }
    ASSERT_NO_FATAL_FAILURE(spoilCrc(in / "tape.lrvx", 30));
    const auto before = listing(out);
    EXPECT_NE(op.run(in, out, CompressionType::None), "");
    EXPECT_TRUE(untouched(before, out));
  }
}

std::string cannotWriteMetadata(const fs::path& out)
{
  return "Cannot write output file: " + metadataOf(out).string();
}

#ifndef _WIN32

// The segments are far below the limit and metadata.json is above it.
TEST_P(MetadataOfOperation, MetadataThatCannotBeWrittenLeavesEverythingAsItWas)
{
  const Operation& op = GetParam();
  const std::string long_text(300'000, 'n');
  for (const bool older : {false, true})
  {
    SCOPED_TRACE(older ? "over older files" : "an empty directory");
    auto metadata = binanceSpot();
    metadata.custom["note"] = long_text;
    const fs::path in = recording("rec", fullTape(), metadata);
    const fs::path out = fresh("out");
    if (older)
    {
      ASSERT_EQ(op.run(in, out, CompressionType::None), "");
      for (const auto& name : op.outputs)
      {
        ASSERT_NO_FATAL_FAILURE(backdate(out / name));
      }
      auto own = ownFile({kEth});
      own.custom["note"] = long_text;
      ASSERT_TRUE(own.save(metadataOf(out)));
    }
    const auto before = listing(out);
    std::string error;
    bool capped = false;
    {
      const FileSizeCap cap(100'000);
      capped = cap.set();
      error = op.run(in, out, CompressionType::None);
    }
    ASSERT_TRUE(capped);
    EXPECT_EQ(error, cannotWriteMetadata(out));
    EXPECT_TRUE(untouched(before, out));

    // Nothing is in the way of the next call.
    EXPECT_EQ(op.run(in, out, CompressionType::None), "");
    expectOutputs(op, out);
    EXPECT_TRUE(onlyChanged({}, out, withMetadata(op)));
  }
}

#endif  // _WIN32

#ifdef __APPLE__

// A file that can be read and not replaced.
TEST_P(MetadataOfOperation, AnOwnFileThatCannotBeReplacedLeavesEverythingAsItWas)
{
  const Operation& op = GetParam();
  for (const bool older : {false, true})
  {
    SCOPED_TRACE(older ? "over older outputs" : "no output yet");
    const fs::path in = recording("rec", fullTape(), binanceSpot());
    const fs::path out = fresh("out");
    if (older)
    {
      ASSERT_EQ(op.run(in, out, CompressionType::None), "");
      for (const auto& name : op.outputs)
      {
        ASSERT_NO_FATAL_FAILURE(backdate(out / name));
      }
    }
    ASSERT_TRUE(ownFile({kEth}).save(metadataOf(out)));
    const auto before = listing(out);
    ASSERT_EQ(::chflags(metadataOf(out).c_str(), UF_IMMUTABLE), 0);
    const std::string error = op.run(in, out, CompressionType::None);
    ASSERT_EQ(::chflags(metadataOf(out).c_str(), 0), 0);
    EXPECT_EQ(error, cannotWriteMetadata(out));
    EXPECT_TRUE(untouched(before, out));
  }
}

#endif  // __APPLE__

#ifndef _WIN32

TEST_P(MetadataOfOperation, ADeviceGetsNone)
{
  const Operation& op = GetParam();
  if (op.outputs.size() > 1)
  {
    GTEST_SKIP() << "a split names its files itself";
  }
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  fs::create_symlink("/dev/null", out / kOut);
  const auto before = listing(out);
  EXPECT_EQ(op.run(in, out, CompressionType::None), "");
  EXPECT_TRUE(untouched(before, out));
}

TEST_F(SegmentOpsMetadata, TheNullDeviceItselfGetsNone)
{
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  std::string error;
  EXPECT_TRUE(SegmentOps::recompress(in / "tape.lrvx", "/dev/null", CompressionType::None, &error));
  EXPECT_EQ(error, "");
  EXPECT_EQ(SegmentOps::filter(in / "tape.lrvx", "/dev/null", keepsAll,
                               oneFile("/dev/null", CompressionType::None), &error),
            static_cast<uint64_t>(kEvents));
  EXPECT_EQ(error, "");
  const auto merged = SegmentOps::merge(
      {in / "tape.lrvx"}, MergeConfig{.output_dir = "/dev", .output_name = "null"});
  EXPECT_EQ(errorOf(merged.success, merged.errors), "");
  const auto exported = SegmentOps::exportData(
      in / "tape.lrvx", ExportConfig{.output_path = "/dev/null", .format = ExportFormat::Binary});
  EXPECT_EQ(errorOf(exported.success, exported.errors), "");
  EXPECT_FALSE(fs::exists("/dev/metadata.json"));
}

#endif  // _WIN32

// ---- read back -------------------------------------------------------------

TEST_P(MetadataOfOperation, TheOutputDirectoryIsReadWithTheNames)
{
  const Operation& op = GetParam();
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path in = recording("rec", fullTape(), binanceSpot());
    const fs::path out = fresh("out");
    ASSERT_EQ(op.run(in, out, compression), "");
    EXPECT_EQ(readBack(out), named(keptOf(op), kNames));
  }
}

TEST_P(MetadataOfOperation, AnExtendedDirectoryIsReadWithTheNames)
{
  const Operation& op = GetParam();
  const fs::path in = recording("rec", fullTape(), binanceSpot());
  const fs::path out = fresh("out");
  const Events earlier = tradesOf({9, 2, 9}, kBase - kHour);
  writeSegment(out / "other.lrvx", earlier);
  ASSERT_TRUE(ownFile({kXrp, kEth}).save(metadataOf(out)));
  ASSERT_EQ(op.run(in, out, CompressionType::None), "");
  auto names = kNames;
  names[9] = "binance XRPUSDT";
  EXPECT_EQ(readBack(out), named(earlier + keptOf(op), names));
}

TEST_F(SegmentOpsMetadata, AMergeOfSeveralDirectoriesIsReadWithTheNames)
{
  const Events a = tape(30);
  const Events b = tradesOf({9, 9}, kBase + kSec);
  const Events c = tradesOf({2, 4}, kBase + 2 * kSec);
  const SymbolInfo ada{4, "ADAUSDT", "ADA", "USDT", 4, 1};
  const std::vector<fs::path> dirs{recording("a", a, binanceSpot({kBtc, kEth, kSol})),
                                   recording("b", b, binanceSpot({kXrp})),
                                   recording("c", c, binanceSpot({ada, kEth}))};
  const fs::path out = fresh("out");
  EXPECT_TRUE(mergeOf(dirs, out).success);
  auto names = kNames;
  names[9] = "binance XRPUSDT";
  names[4] = "binance ADAUSDT";
  EXPECT_EQ(readBack(out), named(a + b + c, names));
}

// Splits of two days, one after the other, into one directory.
TEST_F(SegmentOpsMetadata, TwoSplitsIntoOneDirectoryAreReadWithTheNames)
{
  const Events monday = tape(30, kBase, kHour / 10);
  const Events tuesday = tradesOf({9, 1, 9}, kBase + 24 * kHour);
  const fs::path a = recording("a", monday, binanceSpot({kBtc, kEth, kSol}));
  const fs::path b = recording("b", tuesday, binanceSpot({kXrp, kBtc}));
  const fs::path out = fresh("out");
  for (int again = 0; again < 2; ++again)
  {
    for (const auto& dir : {a, b})
    {
      const auto r = SegmentOps::splitDirectory(dir, SplitConfig{.output_dir = out});
      EXPECT_EQ(errorOf(r.success, r.errors), "");
    }
    auto names = kNames;
    names[9] = "binance XRPUSDT";
    EXPECT_EQ(readBack(out), named(monday + tuesday, names));
    const auto got = RecordingMetadata::load(metadataOf(out)).value();
    EXPECT_EQ(got.total_trades, 0u);
    EXPECT_EQ(got.total_book_updates, 0u);
    EXPECT_EQ(got.recording_start, "2023-11-14T22:13:20.000Z");
    EXPECT_EQ(got.recording_end, "2023-11-15T22:13:20.002Z");
  }
}

TEST_F(SegmentOpsMetadata, OptionQuotesAndPoolStatesAreReadWithTheNames)
{
  // The ids of the reader follow the order of metadata.json, so here they are
  // not those of the recording.
  const fs::path in = recording("rec", fullTape(), binanceSpot({kSol, kEth, kBtc}));
  const fs::path out = fresh("out");
  EXPECT_TRUE(mergeOf({in}, out).success);
  auto metadata = RecordingMetadata::load(metadataOf(out)).value();
  metadata.symbols = {kSol, kEth, kBtc};
  ASSERT_TRUE(metadata.save(metadataOf(out)));
  EXPECT_EQ(readBack(out, isQuoteOrPool), named(fullTape(), kNames, isQuoteOrPool));
}

TEST_F(SegmentOpsMetadata, TheReaderFiltersEveryTypeOfEventByItsSymbol)
{
  const fs::path dir = recording("rec", fullTape(), binanceSpot({kSol, kEth, kBtc}));
  const auto ids = MergedTapeReader(MergedTapeReaderConfig{.tape_dirs = {dir}}).symbols();
  ASSERT_EQ(ids.size(), 3u);
  for (const auto& s : ids)
  {
    SCOPED_TRACE(s.name);
    auto names = kNames;
    std::erase_if(names, [&](const auto& n)
                  { return n.second != "binance " + s.name; });
    ASSERT_EQ(names.size(), 1u);
    for (const auto of : {isTradeOrBook, isQuoteOrPool})
    {
      ASSERT_FALSE(named(fullTape(), names, of).empty());
      EXPECT_EQ(readBack(dir, of, {s.global_id}), named(fullTape(), names, of));
    }
  }
}

TEST_F(SegmentOpsMetadata, TheReaderLeavesOutWhatIsNotNamedAndThrowsWithNoFile)
{
  const fs::path dir = recording("rec", fullTape(), binanceSpot({kBtc, kSol}));
  const std::map<uint32_t, std::string> names{{1, "binance BTCUSDT"}, {3, "binance SOLUSDT"}};
  for (const auto of : {isTradeOrBook, isQuoteOrPool})
  {
    ASSERT_LT(named(fullTape(), names, of).size(), named(fullTape(), kNames, of).size());
    EXPECT_EQ(readBack(dir, of), named(fullTape(), names, of));
  }
  fs::remove(metadataOf(dir));
  EXPECT_ANY_THROW(readBack(dir));
}

}  // namespace
