// tests/test_replay_directory_metadata.cpp
//
// The metadata.json that BinaryLogWriter leaves in a directory: how a recording
// adds to the file of the segments that are there already, when it is refused
// because one file cannot describe both, what the file says while the recording
// runs and after close(), and who may change it in between.

#include "support/captured_log.h"
#include "support/recordings.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;
using lrvx::test_support::CapturedLog;

namespace
{

constexpr const char* kLongAgo = "2001-01-01T00:00:00.000Z";
constexpr const char* kFarAhead = "2041-01-01T00:00:00.000Z";

// Trades of the recording that is in a directory already.
constexpr int kEarlierTrades = 4;

class DirectoryMetadata : public SegmentFilesTest
{
 protected:
  // A directory with one segment of trades of symbol 1 and this metadata.json.
  fs::path earlier(const std::string& name, const std::optional<RecordingMetadata>& metadata) const
  {
    const fs::path dir = fresh(name);
    Events events;
    for (int i = 0; i < kEarlierTrades; ++i)
    {
      events.push_back(trade(i));
    }
    writeSegment(dir / "earlier.lrvx", events);
    if (metadata)
    {
      EXPECT_TRUE(metadata->save(metadataOf(dir)));
    }
    return dir;
  }

  static WriterConfig into(const fs::path& dir, std::optional<RecordingMetadata> metadata)
  {
    return WriterConfig{.output_dir = dir, .metadata = std::move(metadata)};
  }

  static void writeTrades(BinaryLogWriter& w, int first, int count, uint32_t symbol)
  {
    for (int i = first; i < first + count; ++i)
    {
      ASSERT_TRUE(w.writeTrade(trade(i, symbol).trade));
    }
  }

  // One recording from its beginning to its end.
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

// ---- a recording adds to the file ------------------------------------------

TEST_F(DirectoryMetadata, ASecondRecordingAddsItsSymbols)
{
  const fs::path dir = fresh("tape");
  record(into(dir, bybitPerpetual({kBtc})), {trade(0, 1), trade(1, 1)});
  record(into(dir, bybitPerpetual({kEth})), {trade(2, 2), trade(3, 2), trade(4, 2)});

  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, 2)}, {"ETHUSDT", pricesOf(2, 3)}}));
}

TEST_F(DirectoryMetadata, WordsOfTheNewRecordingStandWhereItHasThem)
{
  for (const auto word :
       {&RecordingMetadata::recording_id, &RecordingMetadata::description,
        &RecordingMetadata::connector_version, &RecordingMetadata::hostname,
        &RecordingMetadata::timezone, &RecordingMetadata::lrvx_version})
  {
    for (const auto& [before, added, expected] : std::vector<std::array<std::string, 3>>{
             {"old", "new", "new"}, {"old", "", "old"}, {"", "new", "new"}})
    {
      auto old_file = bybitPerpetual({kBtc});
      old_file.*word = before;
      auto recording = bybitPerpetual({kEth});
      recording.*word = added;
      const fs::path dir = earlier("tape", old_file);
      record(into(dir, recording), {trade(10, 2)});

      auto joined = fileIn(dir);
      EXPECT_EQ(joined.*word, expected);
      // And no other word took it.
      (joined.*word).clear();
      for (const auto other :
           {&RecordingMetadata::recording_id, &RecordingMetadata::description,
            &RecordingMetadata::connector_version, &RecordingMetadata::hostname,
            &RecordingMetadata::timezone, &RecordingMetadata::lrvx_version})
      {
        EXPECT_NE(joined.*other, "old");
        EXPECT_NE(joined.*other, "new");
      }
    }
  }
}

TEST_F(DirectoryMetadata, AnEmptyVenueAgreesWithAnyAndIsFilled)
{
  for (const auto word : {&RecordingMetadata::exchange, &RecordingMetadata::exchange_type,
                          &RecordingMetadata::instrument_type})
  {
    const std::string whole = bybitPerpetual({}).*word;
    SCOPED_TRACE(whole);
    for (const bool empty_in_file : {true, false})
    {
      auto old_file = bybitPerpetual({kBtc});
      auto recording = bybitPerpetual({kEth});
      ((empty_in_file ? old_file : recording).*word).clear();
      const fs::path dir = earlier("tape", old_file);
      EXPECT_EQ(refusalOf([&]
                          { record(into(dir, recording), {trade(10, 2)}); })
                    .message,
                "not refused");
      EXPECT_EQ(fileIn(dir).*word, whole);
    }
  }
}

TEST_F(DirectoryMetadata, CustomEntriesAreJoinedKeyByKey)
{
  auto old_file = bybitPerpetual({kBtc});
  old_file.custom = {{"operator", "night shift"}, {"run", "7"}, {"rack", "b2"}};
  auto recording = bybitPerpetual({kEth});
  recording.custom = {{"run", "8"}, {"rack", ""}, {"region", "tokyo"}};
  const fs::path dir = earlier("tape", old_file);
  record(into(dir, recording), {trade(10, 2)});

  EXPECT_EQ(fileIn(dir).custom,
            (std::map<std::string, std::string>{
                {"operator", "night shift"}, {"run", "8"}, {"rack", "b2"}, {"region", "tokyo"}}));
}

TEST_F(DirectoryMetadata, FlagsOfBothRecordings)
{
  auto old_file = bybitPerpetual({kBtc});
  old_file.has_trades = true;
  old_file.has_book_tops = true;
  const fs::path dir = earlier("tape", old_file);
  record(into(dir, bybitPerpetual({kEth})), {book(10, EventType::BookSnapshot, 2)});

  const auto joined = fileIn(dir);
  EXPECT_TRUE(joined.has_trades);
  EXPECT_TRUE(joined.has_book_snapshots);
  EXPECT_FALSE(joined.has_book_deltas);
  EXPECT_TRUE(joined.has_book_tops);
}

TEST_F(DirectoryMetadata, TheEarlierStartTheLaterEndAndTheLargerDepth)
{
  struct Case
  {
    const char* start_before;
    const char* start_added;
    const char* start_expected;
    uint16_t depth_before;
    uint16_t depth_added;
  };
  for (const auto& c : std::vector<Case>{{kLongAgo, "2020-05-05T00:00:00.000Z", kLongAgo, 20, 50},
                                         {"2020-05-05T00:00:00.000Z", kLongAgo, kLongAgo, 50, 20},
                                         {kLongAgo, "", kLongAgo, 50, 0},
                                         {"", kLongAgo, kLongAgo, 0, 50}})
  {
    SCOPED_TRACE(std::string(c.start_before) + " and " + c.start_added);
    auto old_file = bybitPerpetual({kBtc});
    old_file.recording_start = c.start_before;
    old_file.book_depth = c.depth_before;
    auto recording = bybitPerpetual({kEth});
    recording.recording_start = c.start_added;
    recording.book_depth = c.depth_added;
    const fs::path dir = earlier("tape", old_file);
    record(into(dir, recording), {trade(10, 2)});

    EXPECT_EQ(fileIn(dir).recording_start, c.start_expected);
    EXPECT_EQ(fileIn(dir).book_depth, std::max(c.depth_before, c.depth_added));
  }

  for (const std::string end : {kLongAgo, kFarAhead})
  {
    auto old_file = bybitPerpetual({kBtc});
    old_file.recording_end = end;
    const fs::path dir = earlier("tape", old_file);
    record(into(dir, bybitPerpetual({kEth})), {trade(10, 2)});
    if (end == kFarAhead)
    {
      EXPECT_EQ(fileIn(dir).recording_end, end);
    }
    else
    {
      EXPECT_GT(fileIn(dir).recording_end, end);
    }
  }
}

TEST_F(DirectoryMetadata, ASymbolOfBothRecordingsIsOneEntry)
{
  const SymbolInfo first{1, "BTCUSDT", "", "USDT", 2, 5};
  const SymbolInfo second{1, "BTCUSDT", "BTC", "", 3, 4};
  const std::vector<SymbolInfo> expected{{1, "BTCUSDT", "BTC", "USDT", 3, 5}};
  for (const bool swapped : {false, true})
  {
    const fs::path dir = earlier("tape", bybitPerpetual({swapped ? second : first}));
    record(into(dir, bybitPerpetual({swapped ? first : second})), {trade(10)});
    EXPECT_EQ(fileIn(dir).symbols, expected);
    EXPECT_EQ(tradesIn(dir),
              (ByName{{"BTCUSDT", {priceOf(0), priceOf(1), priceOf(2), priceOf(3), priceOf(10)}}}));
  }
}

TEST_F(DirectoryMetadata, ASymbolAddedTwiceIsOneEntry)
{
  const fs::path dir = fresh("tape");
  {
    BinaryLogWriter w(into(dir, bybitPerpetual({})));
    w.addSymbol({1, "BTCUSDT", "", "USDT", 2, 5});
    writeTrades(w, 0, 1, 1);
    w.addSymbol({1, "BTCUSDT", "BTC", "", 3, 4});
    writeTrades(w, 1, 1, 1);
    w.close();
  }
  EXPECT_EQ(fileIn(dir).symbols, (std::vector<SymbolInfo>{{1, "BTCUSDT", "BTC", "USDT", 3, 5}}));
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, 2)}}));
}

// ---- what cannot be one file -----------------------------------------------

TEST_F(DirectoryMetadata, AnEntryWithoutANameTakesTheNameOfTheOther)
{
  const SymbolInfo nameless{1, "", "", "", 0, 0};
  for (const bool named_first : {false, true})
  {
    SCOPED_TRACE(named_first ? "the name first" : "the name last");
    const auto& first = named_first ? kBtc : nameless;
    const auto& second = named_first ? nameless : kBtc;
    const Names expected{{1, "BTCUSDT"}};

    const fs::path joined = earlier("joined", bybitPerpetual({first}));
    record(into(joined, bybitPerpetual({second})), {trade(10, 1)});
    EXPECT_EQ(namesOf(fileIn(joined)), expected);

    const fs::path added = fresh("added");
    BinaryLogWriter w(into(added, bybitPerpetual({first})));
    w.addSymbol(second);
    writeTrades(w, 10, 1, 1);
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
    EXPECT_EQ(namesOf(fileIn(added)), expected);
  }
}

TEST_F(DirectoryMetadata, OneIdWithTwoNamesIsRefusedBeforeAnythingIsRecorded)
{
  const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
  const auto before = listing(dir);
  const auto refusal = refusalOf([&]
                                 { BinaryLogWriter w(into(dir, bybitPerpetual({kEthAsOne}))); });
  EXPECT_EQ(refusal.code, "E_INPUT_004");
  EXPECT_TRUE(contains(refusal.message, "Symbol 1 is BTCUSDT (bybit perpetual) in " +
                                            metadataOf(dir).string() +
                                            " and ETHUSDT (bybit perpetual) in this recording"))
      << refusal.message;
  EXPECT_TRUE(contains(refusal.message, " directory")) << refusal.message;
  EXPECT_TRUE(untouched(before, dir));
}

TEST_F(DirectoryMetadata, TheRefusalSpellsThePathAsItWasGiven)
{
  const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
  const WorkingDirectory in_it(dir.parent_path());
  const auto refusal = refusalOf(
      [&]
      { BinaryLogWriter w(into("tape", bybitPerpetual({kEthAsOne}))); });
  EXPECT_EQ(refusal.code, "E_INPUT_004");
  EXPECT_TRUE(contains(refusal.message, " in " + metadataOf("tape").string() + " and "))
      << refusal.message;
}

struct Term
{
  const char* name;
  void (*apply)(RecordingMetadata&);
};

const Term kTerms[] = {
    {"exchange", [](RecordingMetadata& m)
     { m.exchange = "binance"; }},
    {"exchange type", [](RecordingMetadata& m)
     { m.exchange_type = "dex"; }},
    {"instrument type", [](RecordingMetadata& m)
     { m.instrument_type = "spot"; }},
    {"price scale", [](RecordingMetadata& m)
     { m.price_scale = 100; }},
    {"quantity scale", [](RecordingMetadata& m)
     { m.qty_scale = 100; }},
};

TEST_F(DirectoryMetadata, AnotherVenueOrScaleThanTheFileIsRefused)
{
  for (const auto& term : kTerms)
  {
    SCOPED_TRACE(term.name);
    const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
    const auto before = listing(dir);
    auto recording = bybitPerpetual({kEth});
    term.apply(recording);
    const auto refusal = refusalOf([&]
                                   { BinaryLogWriter w(into(dir, recording)); });
    EXPECT_EQ(refusal.code, "E_INPUT_004");
    EXPECT_TRUE(mentions(refusal.message, metadataOf(dir)));
    EXPECT_TRUE(contains(refusal.message, " directory")) << refusal.message;
    EXPECT_TRUE(untouched(before, dir));
  }
}

// Every way to change the metadata of a writer to something the file of the
// directory does not allow.
struct Change
{
  std::string name;
  void (*make)(BinaryLogWriter&);
};

std::vector<Change> refusedChanges()
{
  std::vector<Change> out{
      {"addSymbol", [](BinaryLogWriter& w)
       { w.addSymbol(kEthAsOne); }},
      {"setMetadata, one id with two names", [](BinaryLogWriter& w)
       { w.setMetadata(bybitPerpetual({kEth, kEthAsOne})); }},
      {"setMetadata, another exchange", [](BinaryLogWriter& w)
       {
         auto other = bybitPerpetual({kEth});
         other.exchange = "binance";
         w.setMetadata(other);
       }},
      {"setMetadata, another scale", [](BinaryLogWriter& w)
       {
         auto other = bybitPerpetual({kEth});
         other.price_scale = 100;
         w.setMetadata(other);
       }},
  };
  return out;
}

TEST_F(DirectoryMetadata, AfterARefusedChangeTheRecordingGoesOnAsItWas)
{
  for (const auto& change : refusedChanges())
  {
    for (const int written : {0, 2})
    {
      SCOPED_TRACE(change.name + " after " + std::to_string(written) + " trades");
      const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
      BinaryLogWriter w(into(dir, bybitPerpetual({kEth})));
      writeTrades(w, 10, written, 2);
      ASSERT_NE(w.metadata(), nullptr);
      const RecordingMetadata before = *w.metadata();

      const auto refusal = refusalOf([&]
                                     { change.make(w); });
      EXPECT_EQ(refusal.code, "E_INPUT_004");
      EXPECT_TRUE(mentions(refusal.message, metadataOf(dir)));
      ASSERT_NE(w.metadata(), nullptr);
      EXPECT_TRUE(*w.metadata() == before);

      writeTrades(w, 10 + written, 3, 2);
      w.close();
      EXPECT_FALSE(w.failed()) << w.failure();
      EXPECT_EQ(fileIn(dir).exchange, "bybit");
      EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
      EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, kEarlierTrades)},
                                       {"ETHUSDT", pricesOf(10, written + 3)}}));
    }
  }
}

TEST_F(DirectoryMetadata, ARefusedChangeGivesNoMetadataToAWriterWithoutAny)
{
  for (const auto& change : refusedChanges())
  {
    SCOPED_TRACE(change.name);
    const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
    const auto before = slurp(metadataOf(dir));
    BinaryLogWriter w(into(dir, std::nullopt));
    EXPECT_EQ(refusalOf([&]
                        { change.make(w); })
                  .code,
              "E_INPUT_004");
    EXPECT_EQ(w.metadata(), nullptr);
    writeTrades(w, 10, 3, 1);
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
    EXPECT_EQ(slurp(metadataOf(dir)), before);
  }
}

TEST_F(DirectoryMetadata, TwoNamesForOneIdWithinARecordingAreRefused)
{
  for (const bool others : {false, true})
  {
    SCOPED_TRACE(others ? "beside other segments" : "in an empty directory");
    const fs::path dir = others ? earlier("tape", bybitPerpetual({kBtc})) : fresh("tape");
    BinaryLogWriter w(into(dir, bybitPerpetual({})));
    w.addSymbol(kEth);
    writeTrades(w, 10, 2, 2);
    ASSERT_NE(w.metadata(), nullptr);
    const RecordingMetadata before = *w.metadata();

    const auto refusal = refusalOf(
        [&]
        { w.addSymbol({2, "SOLUSDT", "SOL", "USDT", 3, 2}); });
    EXPECT_EQ(refusal.code, "E_INPUT_004");
    EXPECT_TRUE(contains(refusal.message, "Symbol 2 is ETHUSDT")) << refusal.message;
    EXPECT_TRUE(contains(refusal.message, "SOLUSDT")) << refusal.message;
    EXPECT_TRUE(contains(refusal.message, "in this recording")) << refusal.message;
    ASSERT_NE(w.metadata(), nullptr);
    EXPECT_TRUE(*w.metadata() == before);

    writeTrades(w, 12, 1, 2);
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
    EXPECT_EQ(namesOf(fileIn(dir)),
              others ? (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}) : (Names{{2, "ETHUSDT"}}));
    const auto read = tradesIn(dir);
    ASSERT_EQ(read.count("ETHUSDT"), 1u);
    EXPECT_EQ(read.at("ETHUSDT"), pricesOf(10, 3));
  }
}

// ---- a file that cannot be read --------------------------------------------

struct FileState
{
  std::string name;
  void (*make)(const fs::path&);
};

std::vector<FileState> unreadableFiles()
{
  std::vector<FileState> out{
      {"cut short", [](const fs::path& p)
       { spit(p, R"({"exchange": "bybit", "symbols": [)"); }},
      {"empty", [](const fs::path& p)
       { spit(p, ""); }},
      {"no JSON at all", [](const fs::path& p)
       { writeGarbage(p); }},
#ifndef _WIN32
      // The content is for root, whom the mode does not stop.
      {"nobody may read it", [](const fs::path& p)
       {
         writeGarbage(p);
         fs::permissions(p, fs::perms::owner_write);
       }},
#endif
  };
  return out;
}

void letItBeRead(const fs::path& p)
{
  std::error_code ec;
  fs::permissions(p, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::add, ec);
}

std::string bytesOf(const fs::path& p)
{
  letItBeRead(p);
  return slurp(p);
}

TEST_F(DirectoryMetadata, ARefusedWriterCreatesNoDirectory)
{
  const fs::path dir = _dir / "tape";
  EXPECT_EQ(refusalOf([&]
                      { BinaryLogWriter w(into(dir, bybitPerpetual({kBtc, kEthAsOne}))); })
                .code,
            "E_INPUT_004");
  EXPECT_FALSE(fs::exists(dir));
}

TEST_F(DirectoryMetadata, AnUnreadableFileBesideOtherSegmentsIsAnErrorAndStays)
{
  for (const auto& state : unreadableFiles())
  {
    SCOPED_TRACE(state.name);
    const fs::path like_it = _dir / "like_it";
    state.make(like_it);
    const std::string bytes = bytesOf(like_it);
    fs::remove(like_it);

    const fs::path dir = earlier("tape", std::nullopt);
    state.make(metadataOf(dir));
    const auto refusal = refusalOf([&]
                                   { BinaryLogWriter w(into(dir, bybitPerpetual({kBtc}))); });
    EXPECT_EQ(refusal.code, "E_INPUT_002");
    EXPECT_TRUE(mentions(refusal.message, metadataOf(dir)));

    // A writer without metadata has nothing to put into the file until it is
    // given some.
    {
      BinaryLogWriter w(into(dir, std::nullopt));
      EXPECT_EQ(refusalOf([&]
                          { w.addSymbol(kBtc); })
                    .code,
                "E_INPUT_002");
      EXPECT_EQ(refusalOf([&]
                          { w.setMetadata(bybitPerpetual({kBtc})); })
                    .code,
                "E_INPUT_002");
      writeTrades(w, 10, 1, 1);
      w.close();
      EXPECT_FALSE(w.failed()) << w.failure();
    }
    EXPECT_EQ(bytesOf(metadataOf(dir)), bytes);
  }
}

TEST_F(DirectoryMetadata, WithoutOtherSegmentsTheFileIsReplacedWhateverItSays)
{
  auto states = unreadableFiles();
  states.push_back({"another recording", [](const fs::path& p)
                    {
                      auto other = bybitPerpetual({kEthAsOne, kSol});
                      other.exchange = "binance";
                      other.price_scale = 100;
                      other.description = "of segments that are gone";
                      other.has_book_tops = true;
                      other.total_trades = 100;
                      other.total_book_updates = 50;
                      other.book_depth = 20;
                      other.recording_start = kLongAgo;
                      other.custom = {{"run", "7"}};
                      ASSERT_TRUE(other.save(p));
                    }});
  for (const auto& state : states)
  {
    for (const bool lookalikes : {false, true})
    {
      SCOPED_TRACE(state.name + (lookalikes ? ", beside files that are no segments" : ""));
      const fs::path dir = fresh("tape");
      state.make(metadataOf(dir));
      if (lookalikes)
      {
        writeGarbage(dir / "._tape.lrvx");
        spit(dir / "notes.txt", "mine");
        fs::create_directory(dir / "old.lrvx");
      }
      EXPECT_EQ(refusalOf([&]
                          { record(into(dir, bybitPerpetual({kBtc})),
                                   {trade(0), trade(1), book(2, EventType::BookDelta)}); })
                    .message,
                "not refused");

      // A file that takes the place of another may take its mode too.
      letItBeRead(metadataOf(dir));
      auto expected = bybitPerpetual({kBtc});
      expected.has_trades = true;
      expected.has_book_deltas = true;
      expected.total_trades = 2;
      expected.total_book_updates = 1;
      auto file = fileIn(dir);
      EXPECT_GT(file.recording_end, kLongAgo);
      file.recording_end.clear();
      EXPECT_TRUE(file == expected) << slurp(metadataOf(dir));
    }
  }
}

TEST_F(DirectoryMetadata, ASegmentWithTheOlderExtensionIsASegment)
{
  const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
  fs::rename(dir / "earlier.lrvx", dir / ("earlier" + std::string(kLegacySegmentExtension)));
  EXPECT_EQ(refusalOf([&]
                      { BinaryLogWriter w(into(dir, bybitPerpetual({kEthAsOne}))); })
                .code,
            "E_INPUT_004");
}

TEST_F(DirectoryMetadata, OtherSegmentsWithoutAFileGiveAWarningAndNoCounts)
{
  const fs::path dir = earlier("tape", std::nullopt);
  const CapturedLog log;
  {
    BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
    writeTrades(w, 10, 5, 1);
    ASSERT_TRUE(writeEvent(w, book(15, EventType::BookSnapshot)));
    w.close();
    writeTrades(w, 16, 1, 1);
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
  }
  const auto warnings = log.warnings();
  EXPECT_EQ(CapturedLog::mentioning(warnings, dir.string()), 1u) << joined(warnings);

  const auto file = fileIn(dir);
  EXPECT_EQ(namesOf(file), (Names{{1, "BTCUSDT"}}));
  EXPECT_TRUE(file.has_trades);
  EXPECT_TRUE(file.has_book_snapshots);
  EXPECT_EQ(file.total_trades, 0u);
  EXPECT_EQ(file.total_book_updates, 0u);
}

// The warning is given once the metadata.json of a directory can be written again.
TEST_F(DirectoryMetadata, ALoggerCanRecordTheWarning)
{
  class Recording : public lrvx::ILogger
  {
   public:
    explicit Recording(const fs::path& dir) : _writer(into(dir, bybitPerpetual({kEth})))
    {
      lrvx::setGlobalLogger(this);
    }
    ~Recording() override { lrvx::setGlobalLogger(nullptr); }
    void info(std::string_view) override {}
    void warn(std::string_view) override { writeTrades(_writer, 20, 1, 2); }
    void error(std::string_view) override {}

   private:
    BinaryLogWriter _writer;
  };

  const fs::path dir = earlier("tape", std::nullopt);
  const fs::path warnings = fresh("warnings");
  {
    const Recording log(warnings);
    record(into(dir, bybitPerpetual({kBtc})), {trade(10, 1)});
  }
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}}));
  EXPECT_EQ(tradesIn(warnings), (ByName{{"ETHUSDT", pricesOf(20, 1)}}));
}

// ---- counts ----------------------------------------------------------------

struct Flags
{
  bool trades{false};
  bool snapshots{false};
  bool deltas{false};
  bool tops{false};
};

struct Counted
{
  std::string name;
  uint64_t trades;
  uint64_t books;
  Flags flags;
  uint64_t trades_after;
  uint64_t books_after;
};

TEST_F(DirectoryMetadata, CountsAddUpWhereTheFileKnowsThem)
{
  const std::vector<Counted> cases{
      {"trades and no books", 100, 0, {.trades = true}, 105, 3},
      {"trades unknown, and so are books", 0, 0, {.trades = true}, 0, 0},
      {"nothing said at all", 0, 0, {}, 0, 0},
      {"both", 100, 7, {.trades = true, .snapshots = true, .deltas = true}, 105, 10},
      {"no trades", 0, 7, {.deltas = true}, 5, 10},
      {"trades, their number unknown", 0, 7, {.trades = true, .deltas = true}, 0, 10},
      {"snapshots, their number unknown", 100, 0, {.trades = true, .snapshots = true}, 105, 0},
      {"deltas, their number unknown", 100, 0, {.trades = true, .deltas = true}, 105, 0},
      {"tops, their number unknown", 100, 0, {.trades = true, .tops = true}, 105, 0},
  };
  for (const auto& c : cases)
  {
    SCOPED_TRACE(c.name);
    auto old_file = bybitPerpetual({kBtc});
    old_file.total_trades = c.trades;
    old_file.total_book_updates = c.books;
    old_file.has_trades = c.flags.trades;
    old_file.has_book_snapshots = c.flags.snapshots;
    old_file.has_book_deltas = c.flags.deltas;
    old_file.has_book_tops = c.flags.tops;
    const fs::path dir = earlier("tape", old_file);
    Events events;
    for (int i = 10; i < 15; ++i)
    {
      events.push_back(trade(i));
    }
    events.push_back(book(15, EventType::BookSnapshot));
    events.push_back(book(16, EventType::BookDelta));
    events.push_back(book(17, EventType::BookTop));
    record(into(dir, bybitPerpetual({kBtc})), events);
    EXPECT_EQ(fileIn(dir).total_trades, c.trades_after);
    EXPECT_EQ(fileIn(dir).total_book_updates, c.books_after);
  }
}

RecordingMetadata withCounts(RecordingMetadata m, uint64_t trades, uint64_t deltas)
{
  m.has_trades = trades > 0;
  m.has_book_deltas = deltas > 0;
  m.total_trades = trades;
  m.total_book_updates = deltas;
  return m;
}

// The segments of the recording itself are no other segments.
TEST_F(DirectoryMetadata, CountsOfARecordingWithSeveralSegments)
{
  const fs::path dir = earlier("tape", withCounts(bybitPerpetual({kBtc}), 100, 7));
  auto config = into(dir, bybitPerpetual({kEth}));
  config.max_segment_bytes = 2000;
  {
    BinaryLogWriter w(config);
    writeTrades(w, 10, 90, 2);
    w.close();
    EXPECT_GT(w.stats().segments_created, 2u);
  }
  EXPECT_EQ(fileIn(dir).total_trades, 190u);
  EXPECT_EQ(fileIn(dir).total_book_updates, 7u);
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, kEarlierTrades)},
                                   {"ETHUSDT", pricesOf(10, 90)}}));
}

TEST_F(DirectoryMetadata, CountsAreUnknownOnceTheOtherSegmentsAreNotTheSame)
{
  for (const bool appears : {true, false})
  {
    SCOPED_TRACE(appears ? "a segment appears" : "a segment is gone");
    const fs::path dir = earlier("tape", withCounts(bybitPerpetual({kBtc}), 100, 7));
    writeSegment(dir / "second.lrvx", {trade(5)});
    BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
    writeTrades(w, 10, 5, 1);
    if (appears)
    {
      writeSegment(dir / "third.lrvx", {trade(6)});
    }
    else
    {
      fs::remove(dir / "second.lrvx");
    }
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
    EXPECT_EQ(fileIn(dir).total_trades, 0u);
    EXPECT_EQ(fileIn(dir).total_book_updates, 0u);
    EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}}));
  }
}

// ---- while the recording runs ----------------------------------------------

TEST_F(DirectoryMetadata, TheFileIsThereFromTheFirstEventOn)
{
  for (const bool others : {false, true})
  {
    SCOPED_TRACE(others ? "beside other segments" : "in an empty directory");
    auto old_file = withCounts(bybitPerpetual({kSol}), 100, 0);
    old_file.recording_end = kLongAgo;
    const fs::path dir = others ? earlier("tape", old_file) : fresh("tape");
    const auto before = listing(dir);
    const std::string end = others ? kLongAgo : "";
    const auto names = [&](Names own)
    {
      if (others)
      {
        own.emplace_back(3, "SOLUSDT");
      }
      return own;
    };

    BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
    EXPECT_TRUE(untouched(before, dir));

    const auto expectRunning = [&](const char* when, const Names& expected, const Flags& flags)
    {
      SCOPED_TRACE(when);
      const auto file = fileIn(dir);
      EXPECT_EQ(namesOf(file), names(expected));
      EXPECT_EQ(file.has_trades, flags.trades || others);
      EXPECT_EQ(file.has_book_snapshots, flags.snapshots);
      EXPECT_EQ(file.has_book_deltas, flags.deltas);
      EXPECT_EQ(file.has_book_tops, flags.tops);
      EXPECT_EQ(file.total_trades, 0u);
      EXPECT_EQ(file.total_book_updates, 0u);
      EXPECT_EQ(file.recording_end, end);
    };

    ASSERT_TRUE(writeEvent(w, book(10, EventType::BookDelta)));
    expectRunning("the first event", {{1, "BTCUSDT"}}, {.deltas = true});
    writeTrades(w, 11, 1, 1);
    expectRunning("the first trade", {{1, "BTCUSDT"}}, {.trades = true, .deltas = true});
    ASSERT_TRUE(writeEvent(w, book(12, EventType::BookTop)));
    expectRunning("the first top", {{1, "BTCUSDT"}},
                  {.trades = true, .deltas = true, .tops = true});
    ASSERT_TRUE(writeEvent(w, book(13, EventType::BookSnapshot)));
    const Flags all{.trades = true, .snapshots = true, .deltas = true, .tops = true};
    expectRunning("the first snapshot", {{1, "BTCUSDT"}}, all);

    w.addSymbol(kEth);
    writeTrades(w, 14, 1, 2);
    expectRunning("a symbol was added", {{1, "BTCUSDT"}, {2, "ETHUSDT"}}, all);

    auto described = bybitPerpetual({kBtc, kEth});
    described.description = "given later";
    w.setMetadata(described);
    writeTrades(w, 15, 1, 2);
    expectRunning("other metadata was set", {{1, "BTCUSDT"}, {2, "ETHUSDT"}}, all);
    EXPECT_EQ(fileIn(dir).description, "given later");

    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
    const auto file = fileIn(dir);
    EXPECT_EQ(file.total_trades, others ? 103u : 3u);
    EXPECT_EQ(file.total_book_updates, 3u);
    EXPECT_GT(file.recording_end, kLongAgo);
  }
}

TEST_F(DirectoryMetadata, AnEventWithoutAFlagOfItsOwnWritesTheFileToo)
{
  const fs::path dir = fresh("tape");
  BinaryLogWriter w(into(dir, bybitPerpetual({kBtc, kEth})));
  const auto quote = eventAt(kBase, 7);
  ASSERT_EQ(quote.type, EventType::OptionQuote);
  ASSERT_TRUE(writeEvent(w, quote));
  const auto file = fileIn(dir);
  EXPECT_EQ(namesOf(file), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_FALSE(file.has_trades || file.has_book_snapshots || file.has_book_deltas ||
               file.has_book_tops);
}

TEST_F(DirectoryMetadata, FurtherEventsOfAKindDoNotWriteTheFileAgain)
{
  const fs::path dir = fresh("tape");
  BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
  writeTrades(w, 0, 1, 1);
  ASSERT_TRUE(fs::remove(metadataOf(dir)));
  writeTrades(w, 1, 50, 1);
  w.flush();
  EXPECT_FALSE(fs::exists(metadataOf(dir)));
  w.close();
  EXPECT_EQ(fileIn(dir).total_trades, 51u);
}

// What a process that is killed leaves: the directory as it is while the
// writer is open.
TEST_F(DirectoryMetadata, AKilledRecordingIsReadByItsNames)
{
  for (const auto compression : kCompressions)
  {
    SCOPED_TRACE(nameOf(compression));
    const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
    auto config = into(dir, bybitPerpetual({kEth}));
    config.compression = compression;
    config.index_interval = kInterval;
    BinaryLogWriter w(config);
    writeTrades(w, 10, 2 * kInterval, 2);
    w.flush();

    const fs::path left = fresh("left");
    fs::copy(dir, left, fs::copy_options::recursive);
    EXPECT_EQ(namesOf(fileIn(left)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
    EXPECT_EQ(tradesIn(left), (ByName{{"BTCUSDT", pricesOf(0, kEarlierTrades)},
                                      {"ETHUSDT", pricesOf(10, 2 * kInterval)}}));

    // The next recording goes on in what was left.
    record(into(left, bybitPerpetual({kSol})), {trade(500, 3)});
    EXPECT_EQ(namesOf(fileIn(left)),
              (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}, {3, "SOLUSDT"}}));
    EXPECT_EQ(fileIn(left).total_trades, 0u);
  }
}

TEST_F(DirectoryMetadata, AWriterWithoutMetadataWritesNoFile)
{
  const Events events{trade(10), book(11, EventType::BookSnapshot), book(12, EventType::BookDelta),
                      book(13, EventType::BookTop), eventAt(kBase + 14 * kStep, 7)};
  for (const bool others : {false, true})
  {
    SCOPED_TRACE(others ? "beside other segments" : "in an empty directory");
    const fs::path dir =
        others ? earlier("tape", withCounts(bybitPerpetual({kBtc}), 100, 0)) : fresh("tape");
    const std::string before = others ? slurp(metadataOf(dir)) : "";
    BinaryLogWriter w(into(dir, std::nullopt));
    for (const auto& ev : events)
    {
      ASSERT_TRUE(writeEvent(w, ev));
    }
    EXPECT_EQ(fs::exists(metadataOf(dir)), others);
    w.close();
    EXPECT_EQ(fs::exists(metadataOf(dir)), others);
    EXPECT_EQ(slurp(metadataOf(dir)), before);
  }
}

// ---- flags -----------------------------------------------------------------

TEST_F(DirectoryMetadata, FlagsFollowTheEventsWritten)
{
  struct Kind
  {
    const char* name;
    ReplayEvent event;
    bool RecordingMetadata::*flag;
  };
  const std::vector<Kind> kinds{
      {"trade", trade(0), &RecordingMetadata::has_trades},
      {"snapshot", book(0, EventType::BookSnapshot), &RecordingMetadata::has_book_snapshots},
      {"delta", book(0, EventType::BookDelta), &RecordingMetadata::has_book_deltas},
      {"top", book(0, EventType::BookTop), &RecordingMetadata::has_book_tops},
  };
  for (const auto& kind : kinds)
  {
    SCOPED_TRACE(kind.name);
    const fs::path dir = fresh("tape");
    record(into(dir, bybitPerpetual({kBtc})), {kind.event});
    const auto file = fileIn(dir);
    for (const auto& other : kinds)
    {
      EXPECT_EQ(file.*(other.flag), other.flag == kind.flag) << other.name;
    }
  }
}

TEST_F(DirectoryMetadata, AFlagSetByHandStays)
{
  const fs::path dir = fresh("tape");
  auto metadata = bybitPerpetual({kBtc});
  metadata.has_book_snapshots = true;
  {
    BinaryLogWriter w(into(dir, metadata));
    w.setHasBookDeltas(true);
    writeTrades(w, 0, 1, 1);
    EXPECT_TRUE(fileIn(dir).has_book_deltas);
    w.close();
  }
  const auto file = fileIn(dir);
  EXPECT_TRUE(file.has_trades);
  EXPECT_TRUE(file.has_book_snapshots);
  EXPECT_TRUE(file.has_book_deltas);
  EXPECT_FALSE(file.has_book_tops);
}

// ---- close -----------------------------------------------------------------

TEST_F(DirectoryMetadata, AfterCloseTheFileIsTheUsers)
{
  for (const bool others : {false, true})
  {
    SCOPED_TRACE(others ? "beside other segments" : "in an empty directory");
    const fs::path dir = others ? earlier("tape", bybitPerpetual({kBtc})) : fresh("tape");
    const std::string mine = "my own notes";
    {
      BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
      writeTrades(w, 10, 2, 1);
      w.close();
      EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}}));
      spit(metadataOf(dir), mine);
      w.close();
      EXPECT_EQ(slurp(metadataOf(dir)), mine);
    }
    EXPECT_EQ(slurp(metadataOf(dir)), mine);
  }
}

TEST_F(DirectoryMetadata, TheDestructorClosesTheRecording)
{
  const fs::path dir = earlier("tape", withCounts(bybitPerpetual({kBtc}), 100, 0));
  {
    BinaryLogWriter w(into(dir, bybitPerpetual({kEth})));
    writeTrades(w, 10, 2, 2);
  }
  EXPECT_EQ(fileIn(dir).total_trades, 102u);
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
}

TEST_F(DirectoryMetadata, MoreEventsAfterCloseAreAddedByTheNextClose)
{
  for (const bool others : {false, true})
  {
    SCOPED_TRACE(others ? "beside other segments" : "in an empty directory");
    const fs::path dir =
        others ? earlier("tape", withCounts(bybitPerpetual({kBtc}), 100, 0)) : fresh("tape");
    const size_t segments = segmentsIn(dir).size();
    const uint64_t counted = others ? 100 : 0;
    BinaryLogWriter w(into(dir, bybitPerpetual({kEth})));
    writeTrades(w, 10, 3, 2);
    w.close();
    EXPECT_EQ(fileIn(dir).total_trades, counted + 3);

    w.addSymbol(kSol);
    writeTrades(w, 13, 2, 3);
    w.close();
    EXPECT_FALSE(w.failed()) << w.failure();
    EXPECT_EQ(fileIn(dir).total_trades, counted + 5);
    EXPECT_EQ(segmentsIn(dir).size(), segments + 2);
    ByName expected{{"ETHUSDT", pricesOf(10, 3)}, {"SOLUSDT", pricesOf(13, 2)}};
    if (others)
    {
      expected["BTCUSDT"] = pricesOf(0, kEarlierTrades);
    }
    EXPECT_EQ(tradesIn(dir), expected);
  }
}

// A process killed after it went on would leave counts that are too small.
TEST_F(DirectoryMetadata, AfterCloseTheNextEventMakesTheFileThatOfARunningRecording)
{
  for (const auto& next : {trade(20), eventAt(kBase + 20 * kStep, 7)})
  {
    SCOPED_TRACE(next.type == EventType::Trade ? "a trade" : "an event nobody counts");
    const fs::path dir = fresh("tape");
    BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
    writeTrades(w, 10, 2, 1);
    ASSERT_TRUE(writeEvent(w, book(12, EventType::BookDelta)));
    w.close();
    EXPECT_NE(fileIn(dir).recording_end, "");

    ASSERT_TRUE(writeEvent(w, next));
    EXPECT_EQ(fileIn(dir).total_trades, 0u);
    EXPECT_EQ(fileIn(dir).total_book_updates, 0u);
    EXPECT_EQ(fileIn(dir).recording_end, "");

    w.close();
    EXPECT_EQ(fileIn(dir).total_trades, next.type == EventType::Trade ? 3u : 2u);
    EXPECT_EQ(fileIn(dir).total_book_updates, 1u);
    EXPECT_NE(fileIn(dir).recording_end, "");
  }
}

TEST_F(DirectoryMetadata, WhatTheRecordingTookBackIsNotInTheFile)
{
  const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
  auto metadata = bybitPerpetual({kEth});
  metadata.custom = {{"first", "1"}};
  BinaryLogWriter w(into(dir, metadata));
  writeTrades(w, 10, 1, 2);
  EXPECT_TRUE(fileIn(dir).custom.contains("first"));

  metadata.custom = {{"second", "2"}};
  w.setMetadata(metadata);
  w.close();
  EXPECT_FALSE(fileIn(dir).custom.contains("first"));
  EXPECT_TRUE(fileIn(dir).custom.contains("second"));
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
}

TEST_F(DirectoryMetadata, AWriterMovedWhileItRecordsGoesOnWithTheFile)
{
  const fs::path dir = earlier("tape", withCounts(bybitPerpetual({kBtc}), 100, 0));
  BinaryLogWriter begun(into(dir, bybitPerpetual({kEth})));
  writeTrades(begun, 10, 2, 2);

  BinaryLogWriter w(std::move(begun));
  const std::string running = slurp(metadataOf(dir));
  ASSERT_TRUE(fs::remove(metadataOf(dir)));
  writeTrades(w, 12, 1, 2);
  EXPECT_FALSE(fs::exists(metadataOf(dir))) << "written again for a kind it names already";
  spit(metadataOf(dir), running);
  w.close();

  EXPECT_FALSE(w.failed()) << w.failure();
  EXPECT_EQ(fileIn(dir).total_trades, 103u);
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, kEarlierTrades)},
                                   {"ETHUSDT", pricesOf(10, 3)}}));
}

TEST_F(DirectoryMetadata, ASymbolAddedAfterCloseIsInTheFileOfTheNextClose)
{
  const fs::path dir = fresh("tape");
  BinaryLogWriter w(into(dir, bybitPerpetual({kBtc})));
  writeTrades(w, 0, 3, 1);
  w.close();
  w.addSymbol(kEth);
  w.close();
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(fileIn(dir).total_trades, 3u);
}

// ---- how the file is written -----------------------------------------------

// Another name of the old file keeps the old text when a new file takes its
// place, and loses it when the file is written over.
TEST_F(DirectoryMetadata, TheFileIsReplacedAndNotWrittenOver)
{
  const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
  const std::string old_text = slurp(metadataOf(dir));
  std::error_code ec;
  fs::create_hard_link(metadataOf(dir), dir / "old.json", ec);
  if (ec)
  {
    GTEST_SKIP() << "no hard links here: " << ec.message();
  }
  BinaryLogWriter w(into(dir, bybitPerpetual({kEth})));
  writeTrades(w, 10, 1, 2);
  EXPECT_NE(slurp(metadataOf(dir)), old_text);
  EXPECT_EQ(slurp(dir / "old.json"), old_text);
  const std::string running = slurp(metadataOf(dir));

  fs::create_hard_link(metadataOf(dir), dir / "running.json", ec);
  ASSERT_FALSE(ec) << ec.message();
  w.close();
  EXPECT_NE(slurp(metadataOf(dir)), running);
  EXPECT_EQ(slurp(dir / "running.json"), running);
}

#ifndef _WIN32
TEST_F(DirectoryMetadata, AFullDiskLeavesTheOldFileWhole)
{
  // Enough for the segment, too little for the file.
  constexpr uint64_t kRoom = 3000;
  auto old_file = bybitPerpetual({kBtc});
  old_file.description = std::string(5000, 'd');
  const fs::path dir = earlier("tape", old_file);
  const std::string old_text = slurp(metadataOf(dir));
  const auto segments_before = segmentsIn(dir);

  const CapturedLog log;  // nothing is printed under the cap
  BinaryLogWriter w(into(dir, bybitPerpetual({kEth})));
  bool capped = false;
  {
    const FileSizeCap cap(kRoom);
    capped = cap.set();
    w.writeTrade(trade(10, 2).trade);
  }
  ASSERT_TRUE(capped);
  EXPECT_EQ(slurp(metadataOf(dir)), old_text);
  EXPECT_TRUE(w.failed());
  EXPECT_TRUE(mentions(w.failure(), metadataOf(dir)));

  // With room again the next one is written.
  w.addSymbol(kSol);
  writeTrades(w, 11, 1, 2);
  const std::string running = slurp(metadataOf(dir));
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}, {3, "SOLUSDT"}}));
  {
    const FileSizeCap cap(kRoom);
    capped = cap.set();
    w.close();
  }
  ASSERT_TRUE(capped);
  EXPECT_EQ(slurp(metadataOf(dir)), running);
  EXPECT_TRUE(w.failed());
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", pricesOf(0, kEarlierTrades)},
                                   {"ETHUSDT", pricesOf(10, 2)}}));
  // No half of a file is left under another name.
  EXPECT_EQ(listing(dir).size(), segments_before.size() + 2);
}
#endif

// ---- somebody else writes the file meanwhile -------------------------------

TEST_F(DirectoryMetadata, WhatSomebodyElseWroteMeanwhileIsNotOverwritten)
{
  struct Other
  {
    std::string name;
    std::string text;
    std::string reason;
  };
  const auto textOf = [&](const RecordingMetadata& metadata)
  {
    EXPECT_TRUE(metadata.save(_dir / "saved.json"));
    return slurp(_dir / "saved.json");
  };
  auto elsewhere = bybitPerpetual({kBtc});
  elsewhere.exchange = "binance";
  const std::vector<Other> others{
      {"another name for the symbol", textOf(bybitPerpetual({kBtc, {2, "SOLUSDT", "SOL", "USDT", 3, 2}})), "SOLUSDT"},
      {"another exchange", textOf(elsewhere), ""},
      {"no JSON", "being edited", ""},
  };
  for (const auto& other : others)
  {
    for (const bool running : {false, true})
    {
      SCOPED_TRACE(other.name + (running ? " after the first event" : " before the first event"));
      const fs::path dir = earlier("tape", bybitPerpetual({kBtc}));
      const auto before = segmentsIn(dir);
      const CapturedLog log;
      BinaryLogWriter w(into(dir, bybitPerpetual({kEth})));
      if (running)
      {
        writeTrades(w, 10, 1, 2);
        EXPECT_FALSE(w.failed()) << w.failure();
      }
      spit(metadataOf(dir), other.text);
      for (int i = running ? 11 : 10; i < 13; ++i)
      {
        w.writeTrade(trade(i, 2).trade);
      }
      EXPECT_NO_THROW(w.close());

      EXPECT_EQ(slurp(metadataOf(dir)), other.text);
      EXPECT_TRUE(w.failed());
      EXPECT_TRUE(mentions(w.failure(), metadataOf(dir)));
      EXPECT_TRUE(contains(w.failure(), other.reason)) << w.failure();
      EXPECT_EQ(log.errors().size(), 1u) << joined(log.errors());

      // The events are not lost with it.
      auto segments = segmentsIn(dir);
      ASSERT_EQ(segments.size(), before.size() + 1);
      segments.erase("earlier.lrvx");
      EXPECT_TRUE(holds(dir / *segments.begin(),
                        printsOf({trade(10, 2), trade(11, 2), trade(12, 2)})));
    }
  }
}

TEST_F(DirectoryMetadata, ARecordingMadeMeanwhileStaysInTheFile)
{
  const fs::path dir = fresh("tape");
  BinaryLogWriter first(into(dir, bybitPerpetual({kBtc})));
  writeTrades(first, 0, 2, 1);
  record(into(dir, bybitPerpetual({kEth})), {trade(2, 2), trade(3, 2)});
  writeTrades(first, 4, 1, 1);
  first.close();

  EXPECT_FALSE(first.failed()) << first.failure();
  const auto file = fileIn(dir);
  EXPECT_EQ(namesOf(file), (Names{{1, "BTCUSDT"}, {2, "ETHUSDT"}}));
  EXPECT_EQ(file.total_trades, 0u);
  EXPECT_EQ(tradesIn(dir), (ByName{{"BTCUSDT", {priceOf(0), priceOf(1), priceOf(4)}},
                                   {"ETHUSDT", pricesOf(2, 2)}}));
}

}  // namespace
