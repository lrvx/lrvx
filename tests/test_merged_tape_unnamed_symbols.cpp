// tests/test_merged_tape_unnamed_symbols.cpp
//
// MergedTapeReader over tapes with events of symbols that their metadata.json
// does not name: the events are left out, and a warning says so once for each
// tape and symbol.

#include "support/captured_log.h"
#include "support/recordings.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using lrvx::test_support::CapturedLog;

namespace
{

// Ids whose digits are in no path and no time of this test.
constexpr uint32_t kUnnamed = 4242;
constexpr uint32_t kAlsoUnnamed = 7171;

class UnnamedSymbols : public SegmentFilesTest
{
 protected:
  // Trades and books of the symbol 1, which the file names, and of others.
  fs::path tapeOf(const std::string& name, const std::string& symbol,
                  const std::vector<uint32_t>& unnamed) const
  {
    const fs::path dir = fresh(name);
    Events events;
    int i = 0;
    std::vector<uint32_t> symbols{1};
    symbols.insert(symbols.end(), unnamed.begin(), unnamed.end());
    for (int round = 0; round < 3; ++round)
    {
      for (const uint32_t id : symbols)
      {
        events.push_back(trade(i++, id));
        events.push_back(book(i++, EventType::BookSnapshot, id));
      }
    }
    writeSegment(dir / "tape.lrvx", events);
    EXPECT_TRUE(bybitPerpetual({{1, symbol, "", "USDT", 2, 4}}).save(metadataOf(dir)));
    return dir;
  }
};

size_t warningsAbout(const std::vector<std::string>& lines, const fs::path& dir, uint32_t symbol)
{
  return static_cast<size_t>(
      std::count_if(lines.begin(), lines.end(), [&](const auto& line)
                    { return contains(line, dir.string()) && contains(line, std::to_string(symbol)); }));
}

TEST_F(UnnamedSymbols, OneWarningForEachTapeAndSymbol)
{
  const fs::path first = tapeOf("first", "BTCUSDT", {kUnnamed, kAlsoUnnamed});
  const fs::path second = tapeOf("second", "ETHUSDT", {kUnnamed});

  const auto trades = [](MergedTapeReader& reader)
  { EXPECT_EQ(reader.readTrades().size(), 6u); };
  const auto books = [](MergedTapeReader& reader)
  { EXPECT_EQ(reader.readBooks().first.size(), 6u); };
  const auto stream = [](MergedTapeReader& reader)
  {
    size_t events = 0;
    reader.streamEvents(
        [&](uint32_t, const ReplayEvent&)
        {
          ++events;
          return true;
        });
    EXPECT_EQ(events, 12u);
  };
  using Read = std::pair<std::string, std::function<void(MergedTapeReader&)>>;
  std::vector<Read> reads{{"trades", trades}, {"books", books}, {"stream", stream}};

  // Whoever reads first warns, and nobody after it.
  for (size_t turn = 0; turn < reads.size(); ++turn)
  {
    SCOPED_TRACE(reads.front().first + " first");
    const CapturedLog log;
    MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {first, second}});
    for (int round = 0; round < 2; ++round)
    {
      for (const auto& [name, read] : reads)
      {
        SCOPED_TRACE(name);
        read(reader);
        const auto lines = log.warnings();
        EXPECT_EQ(warningsAbout(lines, first, kUnnamed), 1u) << joined(lines);
        EXPECT_EQ(warningsAbout(lines, first, kAlsoUnnamed), 1u) << joined(lines);
        EXPECT_EQ(warningsAbout(lines, second, kUnnamed), 1u) << joined(lines);
        EXPECT_EQ(lines.size(), 3u) << joined(lines);
      }
    }
    std::rotate(reads.begin(), reads.begin() + 1, reads.end());
  }
}

TEST_F(UnnamedSymbols, NoWarningAboutEventsOutsideTheRange)
{
  // The first two events are of the symbol 1.
  const fs::path dir = tapeOf("tape", "BTCUSDT", {kUnnamed});
  const CapturedLog log;
  MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}, .to_ns = kBase + kStep});
  EXPECT_EQ(reader.readTrades().size(), 1u);
  EXPECT_EQ(reader.readBooks().first.size(), 1u);
  size_t events = 0;
  EXPECT_TRUE(reader.streamEvents(
      [&](uint32_t, const ReplayEvent&)
      {
        ++events;
        return true;
      }));
  EXPECT_EQ(events, 2u);
  EXPECT_TRUE(log.warnings().empty()) << joined(log.warnings());
}

TEST_F(UnnamedSymbols, NoWarningWhenAllAreNamed)
{
  const fs::path first = tapeOf("first", "BTCUSDT", {});
  const fs::path second = tapeOf("second", "ETHUSDT", {});
  const CapturedLog log;
  MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {first, second}});
  EXPECT_EQ(reader.readTrades().size(), 6u);
  EXPECT_EQ(reader.readBooks().first.size(), 6u);
  EXPECT_TRUE(reader.streamEvents([](uint32_t, const ReplayEvent&)
                                  { return true; }));
  EXPECT_TRUE(log.warnings().empty()) << joined(log.warnings());
}

}  // namespace
