// tests/support/recordings.h
//
// Shared by the tests of what a recording leaves in its directory
// (test_replay_directory_metadata, test_replay_segment_names,
// test_recorder_*): what metadata.json says, the tape read back by the names in
// it, and the error a call is refused with.

#pragma once

#include "lrvx/error/lrvx_error.h"
#include "lrvx/replay/merged_tape_reader.h"
#include "lrvx/replay/recording_metadata.h"
#include "segment_files.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::test_segments
{

inline const replay::SymbolInfo kBtc{1, "BTCUSDT", "BTC", "USDT", 2, 5};
inline const replay::SymbolInfo kEth{2, "ETHUSDT", "ETH", "USDT", 2, 4};
inline const replay::SymbolInfo kSol{3, "SOLUSDT", "SOL", "USDT", 3, 2};

// Another instrument under the id of BTCUSDT.
inline const replay::SymbolInfo kEthAsOne{1, "ETHUSDT", "ETH", "USDT", 2, 4};

inline RecordingMetadata bybitPerpetual(std::vector<replay::SymbolInfo> symbols)
{
  RecordingMetadata m;
  m.exchange = "bybit";
  m.exchange_type = "cex";
  m.instrument_type = "perpetual";
  m.symbols = std::move(symbols);
  return m;
}

inline fs::path metadataOf(const fs::path& dir) { return RecordingMetadata::metadataPath(dir); }

// What the metadata.json of a directory says. Without one that can be read the
// test fails and goes on with an empty one.
inline RecordingMetadata fileIn(const fs::path& dir)
{
  try
  {
    if (auto metadata = RecordingMetadata::load(metadataOf(dir)))
    {
      return *std::move(metadata);
    }
    ADD_FAILURE() << "no metadata.json in " << dir;
  }
  catch (const std::exception& e)
  {
    ADD_FAILURE() << e.what();
  }
  return {};
}

// One entry for each symbol of the file, so that one named twice shows.
using Names = std::vector<std::pair<uint32_t, std::string>>;

inline Names namesOf(const RecordingMetadata& metadata)
{
  Names out;
  for (const auto& symbol : metadata.symbols)
  {
    out.emplace_back(symbol.symbol_id, symbol.name);
  }
  std::sort(out.begin(), out.end());
  return out;
}

// ---- the tape by the names of metadata.json --------------------------------

using ByName = std::map<std::string, std::vector<int64_t>>;

// The prices of the trades of each symbol, in the order of time.
inline ByName tradesIn(const fs::path& dir)
{
  ByName out;
  try
  {
    MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}});
    std::map<uint32_t, std::string> names;
    for (const auto& symbol : reader.symbols())
    {
      names[symbol.global_id] = symbol.name;
    }
    for (const auto& row : reader.readTrades())
    {
      out[names[row.global_symbol_id]].push_back(row.price_raw);
    }
  }
  catch (const std::exception& e)
  {
    ADD_FAILURE() << e.what();
  }
  return out;
}

// The sequence numbers of the book updates of each symbol.
inline ByName booksIn(const fs::path& dir)
{
  ByName out;
  try
  {
    MergedTapeReader reader(MergedTapeReaderConfig{.tape_dirs = {dir}});
    std::map<uint32_t, std::string> names;
    for (const auto& symbol : reader.symbols())
    {
      names[symbol.global_id] = symbol.name;
    }
    for (const auto& row : reader.readBooks().first)
    {
      out[names[row.global_symbol_id]].push_back(row.seq);
    }
  }
  catch (const std::exception& e)
  {
    ADD_FAILURE() << e.what();
  }
  return out;
}

// Trade number i has a price of its own and is one step later than i - 1.
inline ReplayEvent trade(int i, uint32_t symbol = kBtc.symbol_id)
{
  return tradeAt(kBase + i * kStep, i, symbol);
}

inline int64_t priceOf(int i) { return trade(i).trade.price_raw; }

inline std::vector<int64_t> pricesOf(int first, int count)
{
  std::vector<int64_t> out;
  for (int i = first; i < first + count; ++i)
  {
    out.push_back(priceOf(i));
  }
  return out;
}

// A book update of the type given, with the sequence number i.
inline ReplayEvent book(int i, EventType type, uint32_t symbol = kBtc.symbol_id)
{
  const int like = type == EventType::BookSnapshot ? 1 : type == EventType::BookDelta ? 3
                                                                                      : 5;
  ReplayEvent ev = eventAt(kBase + i * kStep, like);
  ev.book_header.seq = i;
  ev.book_header.symbol_id = symbol;
  return ev;
}

// ---- errors ----------------------------------------------------------------

struct Refusal
{
  std::string code;  // empty when the call was not refused
  std::string message;
};

template <typename Call>
Refusal refusalOf(Call&& call)
{
  try
  {
    call();
  }
  catch (const LrvxError& e)
  {
    return {e.code(), e.message()};
  }
  catch (const std::exception& e)
  {
    return {"no LrvxError", e.what()};
  }
  return {"", "not refused"};
}

inline bool contains(const std::string& text, const std::string& what)
{
  return text.find(what) != std::string::npos;
}

}  // namespace lrvx::test_segments
