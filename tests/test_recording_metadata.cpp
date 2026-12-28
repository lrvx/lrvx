/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/error/lrvx_error.h"
#include "lrvx/replay/recording_metadata.h"
#include "support/segment_files.h"

#include <gtest/gtest.h>

#include <clocale>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <locale>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx::replay;

class RecordingMetadataTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _testDir = std::filesystem::temp_directory_path() / "lrvx_metadata_test";
    std::filesystem::create_directories(_testDir);
  }

  void TearDown() override { std::filesystem::remove_all(_testDir); }

  std::optional<RecordingMetadata> loadText(const std::string& text) const
  {
    const auto path = _testDir / "text.json";
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    return RecordingMetadata::load(path);
  }

  // The message of the error that load() gives for this text.
  std::string errorFor(const std::string& text) const
  {
    const auto path = _testDir / "broken.json";
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    try
    {
      RecordingMetadata::load(path);
    }
    catch (const lrvx::LrvxError& e)
    {
      return e.message();
    }
    return "no error";
  }

  std::filesystem::path _testDir;
};

TEST_F(RecordingMetadataTest, SaveAndLoad)
{
  RecordingMetadata meta;
  meta.recording_id = "test-recording-123";
  meta.description = "Test recording for BTCUSDT";
  meta.exchange = "binance";
  meta.exchange_type = "cex";
  meta.instrument_type = "perpetual";
  meta.connector_version = "1.2.3";
  meta.has_trades = true;
  meta.has_book_snapshots = true;
  meta.has_book_deltas = false;
  meta.book_depth = 20;
  meta.recording_start = "2025-01-15T10:30:00.000Z";
  meta.recording_end = "2025-01-15T18:45:00.000Z";
  meta.price_scale = 100000000;
  meta.qty_scale = 100000000;

  SymbolInfo sym;
  sym.symbol_id = 1;
  sym.name = "BTCUSDT";
  sym.base_asset = "BTC";
  sym.quote_asset = "USDT";
  sym.price_precision = 2;
  sym.qty_precision = 3;
  meta.symbols.push_back(sym);

  meta.custom["source"] = "live";
  meta.custom["region"] = "ap-northeast-1";

  auto path = _testDir / "metadata.json";
  ASSERT_TRUE(meta.save(path));
  ASSERT_TRUE(std::filesystem::exists(path));

  auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());

  EXPECT_EQ(loaded->recording_id, "test-recording-123");
  EXPECT_EQ(loaded->description, "Test recording for BTCUSDT");
  EXPECT_EQ(loaded->exchange, "binance");
  EXPECT_EQ(loaded->exchange_type, "cex");
  EXPECT_EQ(loaded->instrument_type, "perpetual");
  EXPECT_EQ(loaded->connector_version, "1.2.3");
  EXPECT_TRUE(loaded->has_trades);
  EXPECT_TRUE(loaded->has_book_snapshots);
  EXPECT_FALSE(loaded->has_book_deltas);
  EXPECT_EQ(loaded->book_depth, 20);
  EXPECT_EQ(loaded->recording_start, "2025-01-15T10:30:00.000Z");
  EXPECT_EQ(loaded->recording_end, "2025-01-15T18:45:00.000Z");
  EXPECT_EQ(loaded->price_scale, 100000000);
  EXPECT_EQ(loaded->qty_scale, 100000000);
  EXPECT_EQ(loaded->custom, meta.custom);
}

TEST_F(RecordingMetadataTest, MetadataPath)
{
  auto path = RecordingMetadata::metadataPath("/data/recordings/btcusdt");
  EXPECT_EQ(path.filename(), "metadata.json");
}

TEST_F(RecordingMetadataTest, LoadNonExistent)
{
  auto loaded = RecordingMetadata::load(_testDir / "nonexistent.json");
  EXPECT_FALSE(loaded.has_value());
}

TEST_F(RecordingMetadataTest, EmptyMetadata)
{
  RecordingMetadata meta;
  auto path = _testDir / "empty.json";
  ASSERT_TRUE(meta.save(path));

  auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded->exchange.empty());
  EXPECT_EQ(loaded->price_scale, 100000000);  // default
  EXPECT_EQ(loaded->qty_scale, 100000000);    // default
}

TEST_F(RecordingMetadataTest, EscapedStrings)
{
  RecordingMetadata meta;
  meta.description = "Test with \"quotes\" and\nnewlines";
  meta.exchange = "test\\exchange";

  auto path = _testDir / "escaped.json";
  ASSERT_TRUE(meta.save(path));

  auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->description, "Test with \"quotes\" and\nnewlines");
  EXPECT_EQ(loaded->exchange, "test\\exchange");
}

TEST_F(RecordingMetadataTest, MultipleSymbols)
{
  RecordingMetadata meta;
  meta.exchange = "binance";

  for (uint32_t i = 0; i < 5; ++i)
  {
    SymbolInfo sym;
    sym.symbol_id = i;
    sym.name = "SYM" + std::to_string(i);
    sym.price_precision = static_cast<int8_t>(i + 1);
    meta.symbols.push_back(sym);
  }

  auto path = _testDir / "multi_sym.json";
  ASSERT_TRUE(meta.save(path));

  // Verify JSON structure
  std::ifstream file(path);
  std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

  EXPECT_NE(content.find("\"symbols\":"), std::string::npos);
  EXPECT_NE(content.find("\"SYM0\""), std::string::npos);
  EXPECT_NE(content.find("\"SYM4\""), std::string::npos);
}

TEST_F(RecordingMetadataTest, SymbolNamesComeBackAsWritten)
{
  const std::vector<std::string> names = {
      "A[1]", "]", "{B}", "}", "C\"D", "E\\", "\\\"F", "G,\"symbol_id\": 9", "tab\tnew\nline",
      "\xD0\x91\xD0\xA2\xD0\xA6-\xE2\x82\xBF-\xF0\x9F\x9A\x80", "", "LAST"};
  RecordingMetadata meta;
  meta.exchange = "test";
  for (size_t i = 0; i < names.size(); ++i)
  {
    SymbolInfo sym;
    sym.symbol_id = static_cast<uint32_t>(i + 1);
    sym.name = names[i];
    sym.base_asset = names[i];
    sym.quote_asset = "USD";
    sym.price_precision = 2;
    sym.qty_precision = -3;
    meta.symbols.push_back(sym);
  }
  const auto path = _testDir / "names.json";
  ASSERT_TRUE(meta.save(path));

  const auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_EQ(loaded->symbols.size(), names.size());
  for (size_t i = 0; i < names.size(); ++i)
  {
    const SymbolInfo& sym = loaded->symbols[i];
    EXPECT_EQ(sym.symbol_id, i + 1);
    EXPECT_EQ(sym.name, names[i]);
    EXPECT_EQ(sym.base_asset, names[i]);
    EXPECT_EQ(sym.quote_asset, "USD");
    EXPECT_EQ(sym.price_precision, 2);
    EXPECT_EQ(sym.qty_precision, -3);
  }
}

TEST_F(RecordingMetadataTest, CustomEntriesComeBackAsWritten)
{
  std::string controls;
  for (int c = 0; c < 0x20; ++c)
  {
    controls += static_cast<char>(c);
  }
  controls += '\x7f';
  const std::vector<std::string> texts = {
      "plain", "", " ", "\"", "\\", "\\\"", "ends with \\", "C:\\data\\new", "a/b", "tab\tnew\nline\r",
      "{\"x\": [1, 2]}", "}", "]", ",", ": ", "null", "true", "1.50", "\\u0041", controls,
      "\xD0\x91\xD0\xA2\xD0\xA6-\xE2\x82\xBF-\xF0\x9F\x9A\x80", "exchange", "symbols", "custom"};
  RecordingMetadata meta;
  meta.exchange = "test";
  for (size_t i = 0; i < texts.size(); ++i)
  {
    meta.custom["value " + std::to_string(i)] = texts[i];
    meta.custom[texts[i]] = "key " + std::to_string(i);
  }
  ASSERT_EQ(meta.custom.size(), 2 * texts.size());
  const auto path = _testDir / "custom.json";
  ASSERT_TRUE(meta.save(path));

  auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->custom, meta.custom);
  EXPECT_EQ(loaded->exchange, "test");
  EXPECT_TRUE(loaded->symbols.empty());

  // And once more from what was read.
  ASSERT_TRUE(loaded->save(path));
  loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->custom, meta.custom);
}

// JSON allows no control character inside a string: other readers refuse the
// whole file.
TEST_F(RecordingMetadataTest, ControlCharactersAreWrittenAsEscapes)
{
  RecordingMetadata meta;
  meta.description = std::string("a\0b", 3) + "\x01\x0f\x10\x1a\x1f\x20\x7f";
  meta.custom["\b\f\v"] = "\x1b[0m";
  const auto path = _testDir / "controls.json";
  ASSERT_TRUE(meta.save(path));

  std::ifstream file(path, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(file), {}};
  EXPECT_NE(text.find("\"a\\u0000b\\u0001\\u000f\\u0010\\u001a\\u001f \x7f\""), std::string::npos) << text;
  EXPECT_NE(text.find("\"\\u0008\\u000c\\u000b\": \"\\u001b[0m\""), std::string::npos) << text;
  for (const char c : text)
  {
    EXPECT_TRUE(c == '\n' || static_cast<unsigned char>(c) >= 0x20) << static_cast<int>(c);
  }
}

// Files written before the escapes were, and those with the line ends of
// Windows.
TEST_F(RecordingMetadataTest, ControlCharactersAreReadAsTheyStand)
{
  std::string controls;
  for (int c = 0; c < 0x20; ++c)
  {
    controls += static_cast<char>(c);
  }
  const auto loaded = loadText("{\r\n  \"description\": \"" + controls +
                               "\",\r\n  \"exchange\": \"binance\"\r\n}\r\n");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->description, controls);
  EXPECT_EQ(loaded->exchange, "binance");
}

TEST_F(RecordingMetadataTest, CustomNumbersAndBooleansAreTheirText)
{
  const auto loaded = loadText(R"({"custom": {"int": 3, "decimal": 1.50, "negative": -0.25,
      "exponent": 1.5e3, "big exponent": -2E+9, "long": 123456789012345678901234567890,
      "zero": 0, "yes": true, "no": false, "text": "3"}})");
  ASSERT_TRUE(loaded.has_value());
  const std::map<std::string, std::string> wanted{
      {"int", "3"},
      {"decimal", "1.50"},
      {"negative", "-0.25"},
      {"exponent", "1.5e3"},
      {"big exponent", "-2E+9"},
      {"long", "123456789012345678901234567890"},
      {"zero", "0"},
      {"yes", "true"},
      {"no", "false"},
      {"text", "3"},
  };
  EXPECT_EQ(loaded->custom, wanted);
}

TEST_F(RecordingMetadataTest, OtherCustomValuesAreLeftOut)
{
  const auto loaded = loadText(R"({"custom": {"none": null, "a": "1", "list": [1, "x", {"b": "no"}],
      "empty list": [], "b": "2", "object": {"a": "no", "c": "no", "deep": {"d": [true]}},
      "empty object": {}, "c": "3", "last": null}, "exchange": "binance",
      "symbols": [{"symbol_id": 7, "name": "A"}], "hostname": "host"})");
  ASSERT_TRUE(loaded.has_value());
  const std::map<std::string, std::string> wanted{{"a", "1"}, {"b", "2"}, {"c", "3"}};
  EXPECT_EQ(loaded->custom, wanted);
  EXPECT_EQ(loaded->exchange, "binance");
  EXPECT_EQ(loaded->hostname, "host");
  ASSERT_EQ(loaded->symbols.size(), 1u);
  EXPECT_EQ(loaded->symbols[0].name, "A");
}

TEST_F(RecordingMetadataTest, ACustomThatIsNoObjectIsIgnored)
{
  for (const std::string value :
       {"5", "\"text\"", "null", "true", "[]", R"([{"a": "b"}])", R"(["a", "b"])", "{}", "{ }"})
  {
    for (const auto& [before, after] : std::vector<std::pair<std::string, std::string>>{
             {"{\"custom\": ", ", \"exchange\": \"binance\"}"},
             {"{\"exchange\": \"binance\", \"custom\": ", "}"}})
    {
      SCOPED_TRACE(before + value + after);
      const auto loaded = loadText(before + value + after);
      ASSERT_TRUE(loaded.has_value());
      EXPECT_TRUE(loaded->custom.empty());
      EXPECT_EQ(loaded->exchange, "binance");
    }
  }
}

TEST_F(RecordingMetadataTest, NoCustomIsAnEmptyMap)
{
  const auto loaded = loadText(R"({"exchange": "binance"})");
  ASSERT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded->custom.empty());
}

TEST_F(RecordingMetadataTest, CustomThatIsNotJsonIsAnError)
{
  for (const std::string value :
       {R"({"a": })", R"({"a" "b"})", R"({"a": 1.})", R"({"a": 01})", R"({a: 1})", R"({"a": "b",})",
        R"({"a": "b" "c": "d"})", R"({"a": tru})", R"({"a": nul})", R"({"a": "b)",
        R"({"a": [1, })", R"({"a": {"b": }})", R"({"a": "b")", R"(["a")", R"({"a": -})", R"({5: 1})"})
  {
    const std::string text = "{\"exchange\": \"binance\", \"custom\": " + value + "}";
    SCOPED_TRACE(text);
    try
    {
      loadText(text);
      ADD_FAILURE() << "accepted";
    }
    catch (const lrvx::LrvxError& e)
    {
      EXPECT_EQ(e.code(), "E_INPUT_002");
      EXPECT_NE(e.message().find("text.json"), std::string::npos) << e.message();
    }
  }
}

TEST_F(RecordingMetadataTest, EveryFieldComesBackInItsOwnPlace)
{
  RecordingMetadata meta;
  meta.has_book_tops = true;
  meta.total_trades = 11;
  meta.total_book_updates = 12;
  meta.price_scale = 100;
  meta.qty_scale = 1000;
  meta.hostname = "host";
  meta.timezone = "UTC";
  meta.lrvx_version = "1.2.3";
  const auto path = _testDir / "fields.json";
  ASSERT_TRUE(meta.save(path));

  const auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_FALSE(loaded->has_trades);
  EXPECT_FALSE(loaded->has_book_snapshots);
  EXPECT_FALSE(loaded->has_book_deltas);
  EXPECT_TRUE(loaded->has_book_tops);
  EXPECT_EQ(loaded->total_trades, 11u);
  EXPECT_EQ(loaded->total_book_updates, 12u);
  EXPECT_EQ(loaded->price_scale, 100);
  EXPECT_EQ(loaded->qty_scale, 1000);
  EXPECT_EQ(loaded->hostname, "host");
  EXPECT_EQ(loaded->timezone, "UTC");
  EXPECT_EQ(loaded->lrvx_version, "1.2.3");
}

TEST_F(RecordingMetadataTest, TheLocaleDoesNotChangeTheNumbers)
{
  struct Restore
  {
    std::locale previous{std::locale()};
    ~Restore()
    {
      std::locale::global(previous);
      std::setlocale(LC_ALL, "C");
    }
  } restore;
  bool installed = false;
  for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8"})
  {
    try
    {
      std::locale::global(std::locale(name));
      installed = true;
      break;
    }
    catch (const std::runtime_error&)
    {
    }
  }
  if (!installed)
  {
    GTEST_SKIP() << "no locale with a decimal comma on this machine";
  }

  const auto path = _testDir / "locale.json";
  std::ofstream(path) << R"({"custom": {"qty_multiplier": 1.0}, "exchange": "binance"})";
  auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->exchange, "binance");

  ASSERT_TRUE(RecordingMetadata{}.save(path));
  loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->price_scale, 100000000);
}

TEST_F(RecordingMetadataTest, AByteOrderMarkIsSkipped)
{
  const auto path = _testDir / "bom.json";
  std::ofstream(path, std::ios::binary) << "\xEF\xBB\xBF{\"exchange\": \"binance\"}";
  const auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->exchange, "binance");
}

TEST_F(RecordingMetadataTest, TheErrorNamesTheReason)
{
  for (const char* text : {R"({"symbols": null})", R"({"symbols": 5})", R"({"symbols": {}})",
                           R"({"symbols": ["A"]})", R"({"symbols": [{}, null]})"})
  {
    EXPECT_NE(errorFor(text).find("\"symbols\" must be an array of objects"), std::string::npos)
        << text << ": " << errorFor(text);
  }
  EXPECT_NE(errorFor("[]").find("must be a JSON object"), std::string::npos) << errorFor("[]");
  const std::string deep = R"({"a": )" + std::string(5000, '[') + std::string(5000, ']') + "}";
  EXPECT_NE(errorFor(deep).find("nested too deeply"), std::string::npos) << errorFor(deep);
  for (const char* text : {"", R"({"symbols": nul})", R"({"symbols": [)", R"({"a": 01})",
                           R"({"a": 1.})", R"({"a": 1,5})", R"({"a": -})", R"({"a": 1e})"})
  {
    EXPECT_NE(errorFor(text).find("not valid JSON"), std::string::npos)
        << text << ": " << errorFor(text);
  }
}

// Python writes the file sorted, with \\u escapes, nested custom values and
// members this version does not know.
TEST_F(RecordingMetadataTest, ReadsWhatOtherWritersWrite)
{
  const auto path = _testDir / "python.json";
  std::ofstream(path) << R"({"custom": {"exchange": "wrong", "list": [1, {"a": null}], "x": 1.5e3},
    "exchange": "binance", "future": [[], {}], "has_trades": true, "hostname": null,
    "numbers": [0, -1, 0.5, -2.25e-3, 1E+9],
    "symbols": [{"extra": [true], "name": "\u0411\ud83d\ude80\/", "symbol_id": 7}],
    "total_trades": 12})";

  const auto loaded = RecordingMetadata::load(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->exchange, "binance");
  EXPECT_TRUE(loaded->has_trades);
  EXPECT_EQ(loaded->hostname, "");
  EXPECT_EQ(loaded->total_trades, 12u);
  EXPECT_EQ(loaded->price_scale, 100000000);
  ASSERT_EQ(loaded->symbols.size(), 1u);
  EXPECT_EQ(loaded->symbols[0].symbol_id, 7u);
  EXPECT_EQ(loaded->symbols[0].name, "\xD0\x91\xF0\x9F\x9A\x80/");
}

TEST_F(RecordingMetadataTest, AFileThatIsNotJsonIsAnErrorWithItsPath)
{
  RecordingMetadata meta;
  meta.exchange = "test";
  meta.symbols.push_back(SymbolInfo{.symbol_id = 1, .name = "A"});
  const auto path = _testDir / "cut.json";
  ASSERT_TRUE(meta.save(path));
  std::string whole;
  {
    std::ifstream file(path);
    whole.assign(std::istreambuf_iterator<char>(file), {});
  }

  // Cut after every byte that is before the closing brace.
  std::vector<std::string> broken;
  for (size_t n = 0; n <= whole.rfind('}'); ++n)
  {
    broken.push_back(whole.substr(0, n));
  }
  broken.insert(broken.end(), {"[]", "{} x", R"({"a": tru})", R"({"a": 1 2})", R"({"symbols": 5})",
                               R"({"symbols": ["A"]})", "{\"a\": " + std::string(5000, '[')});
  for (const std::string& text : broken)
  {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    try
    {
      RecordingMetadata::load(path);
      ADD_FAILURE() << "accepted: " << text.substr(0, 200);
    }
    catch (const lrvx::LrvxError& e)
    {
      EXPECT_EQ(e.code(), "E_INPUT_002");
      EXPECT_NE(e.message().find("cut.json"), std::string::npos) << e.message();
    }
  }
}

// The writer never made these: a backslash of a name is written as two.
TEST_F(RecordingMetadataTest, AnEscapeJsonDoesNotHaveIsAnError)
{
  for (const std::string escape : {R"(\q)", R"(\x41)", R"(\0)", R"(\')", R"(\N)", R"(\u12)", R"(\u)",
                                   R"(\u12G4)", R"(\u 041)", R"(\U0041)"})
  {
    for (const auto& [before, after] : std::vector<std::pair<std::string, std::string>>{
             {R"({"description": "a)", R"(b"})"},
             {R"({"description": "a)", R"("})"},
             {R"({"custom": {"a)", R"(b": "1"}})"},
             {R"({"symbols": [{"symbol_id": 1, "name": "a)", R"(b"}]})"},
             {R"({"a member of a later version": ["a)", R"(b"]})"}})
    {
      const std::string text = before + escape + after;
      try
      {
        loadText(text);
        ADD_FAILURE() << "accepted: " << text;
      }
      catch (const lrvx::LrvxError& e)
      {
        EXPECT_EQ(e.code(), "E_INPUT_002") << text;
        EXPECT_NE(e.message().find("text.json"), std::string::npos) << e.message();
      }
    }
  }
  const auto good = loadText(R"({"description": "\"\\\/\b\f\n\r\t\u0041\u00e9"})");
  ASSERT_TRUE(good.has_value());
  EXPECT_EQ(good->description, "\"\\/\b\f\n\r\tA\xC3\xA9");
}

#ifndef _WIN32
TEST_F(RecordingMetadataTest, SaveSaysWhenTheDiskIsFull)
{
  RecordingMetadata meta;
  meta.exchange = "binance";
  const auto whole = _testDir / "whole.json";
  ASSERT_TRUE(meta.save(whole));
  const auto size = std::filesystem::file_size(whole);
  // Nothing fits, and all but the last byte.
  for (const uint64_t room : {uint64_t{0}, uint64_t{size - 1}})
  {
    const auto path = _testDir / ("room" + std::to_string(room) + ".json");
    bool capped = false;
    bool saved = true;
    {
      const lrvx::test_segments::FileSizeCap cap(room);
      capped = cap.set();
      saved = meta.save(path);
    }
    ASSERT_TRUE(capped);
    EXPECT_FALSE(saved) << "room for " << room << " of " << size << " bytes";
  }
}
#endif

TEST_F(RecordingMetadataTest, JsonFormat)
{
  RecordingMetadata meta;
  meta.exchange = "bybit";
  meta.has_trades = true;
  meta.book_depth = 10;

  auto path = _testDir / "format.json";
  ASSERT_TRUE(meta.save(path));

  std::ifstream file(path);
  std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

  // Check JSON structure
  EXPECT_NE(content.find("{"), std::string::npos);
  EXPECT_NE(content.find("}"), std::string::npos);
  EXPECT_NE(content.find("\"exchange\": \"bybit\""), std::string::npos);
  EXPECT_NE(content.find("\"has_trades\": true"), std::string::npos);
  EXPECT_NE(content.find("\"book_depth\": 10"), std::string::npos);
}
