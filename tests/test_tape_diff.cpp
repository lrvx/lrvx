/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/error/lrvx_error.h"
#include "lrvx/replay/tape_diff.h"
#include "lrvx/replay/writers/binary_log_writer.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <system_error>

using namespace lrvx::replay;

namespace
{
constexpr int64_t kStart = 1'700'000'000'000'000'000;

class TapeDiffTest : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _root = std::filesystem::temp_directory_path() / "lrvx_test_tape_diff";
    std::filesystem::remove_all(_root);
    std::filesystem::create_directories(_root);
  }

  void TearDown() override { std::filesystem::remove_all(_root); }

  void tape(const char* name, int64_t price = 100, int64_t quantity = 10,
            bool trade = false, bool delta = false, bool trailingSnapshot = false)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    if (trade)
    {
      ASSERT_TRUE(writer.writeTrade({.exchange_ts_ns = kStart, .price_raw = 90, .qty_raw = 5, .symbol_id = 1}));
    }
    BookRecordHeader book{.exchange_ts_ns = kStart + 10, .seq = 1, .symbol_id = 1, .bid_count = 1, .ask_count = 1};
    const std::array<BookLevel, 1> bids{{{price, quantity}}};
    const std::array<BookLevel, 1> asks{{{102, 10}}};
    ASSERT_TRUE(writer.writeBook(book, bids, asks));
    if (delta)
    {
      book.exchange_ts_ns += 10;
      book.seq++;
      book.type = 1;
      ASSERT_TRUE(writer.writeBook(book, bids, asks));
    }
    if (trailingSnapshot)
    {
      book.exchange_ts_ns = kStart + 30;
      book.seq = 3;
      book.type = 0;
      ASSERT_TRUE(writer.writeBook(book, bids, asks));
    }
    writer.close();
  }

  void timedTrades(const char* name, std::initializer_list<int64_t> seconds)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    for (const auto sec : seconds)
    {
      ASSERT_TRUE(writer.writeTrade({.exchange_ts_ns = kStart + sec * 1'000'000'000,
                                     .price_raw = 100 + sec,
                                     .qty_raw = 10,
                                     .symbol_id = sec == 5 ? 2U : 1U}));
    }
    writer.close();
  }

  void expectOneDifference(const char* name)
  {
    SCOPED_TRACE(name);
    const auto result = diffTapes(_root / "first", _root / name);
    EXPECT_FALSE(result.equal);
    EXPECT_EQ(result.first_divergence_index, 0);
    EXPECT_EQ(result.mismatches.size(), 1);
  }

  std::filesystem::path _root;
};

TEST_F(TapeDiffTest, IdenticalBooksAndTradesCompareEqual)
{
  tape("first", 100, 10, true, true);
  tape("second", 100, 10, true, true);
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_TRUE(result.equal);
  EXPECT_EQ(result.left_count, 1);
  EXPECT_EQ(result.left_events[static_cast<uint8_t>(EventType::BookSnapshot)], 1);
  EXPECT_EQ(result.left_events[static_cast<uint8_t>(EventType::BookDelta)], 1);
  EXPECT_EQ(result.left_events, result.right_events);
  EXPECT_TRUE(result.mismatches.empty());
}

TEST_F(TapeDiffTest, DifferentBookPricesOrQuantitiesCompareUnequal)
{
  tape("first");
  tape("price", 101, 10);
  tape("quantity", 100, 11);
  const auto price = diffTapes(_root / "first", _root / "price");
  EXPECT_FALSE(price.equal);
  ASSERT_EQ(price.mismatches.size(), 1);
  EXPECT_EQ(price.mismatches.front().left.price_raw, 100);
  EXPECT_EQ(price.mismatches.front().right.price_raw, 101);
  EXPECT_EQ(price.mismatches.front().left_kind, static_cast<uint8_t>(EventType::BookSnapshot));
  const auto quantity = diffTapes(_root / "first", _root / "quantity");
  EXPECT_FALSE(quantity.equal);
  ASSERT_EQ(quantity.mismatches.size(), 1);
  EXPECT_EQ(quantity.mismatches.front().left.qty_raw, 10);
  EXPECT_EQ(quantity.mismatches.front().right.qty_raw, 11);
}

TEST_F(TapeDiffTest, MatchingTradesDoNotHideDifferentBooks)
{
  tape("first", 100, 10, true);
  tape("second", 101, 10, true);
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  EXPECT_EQ(result.left_count, result.right_count);
  EXPECT_EQ(result.first_divergence_index, 1);
}

TEST_F(TapeDiffTest, AnExtraDeltaReportsTheMissingSide)
{
  tape("first", 100, 10, false, true);
  tape("second");
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  EXPECT_EQ(result.first_divergence_index, 1);
  ASSERT_EQ(result.mismatches.size(), 1);
  EXPECT_EQ(result.mismatches.front().left_kind, static_cast<uint8_t>(EventType::BookDelta));
  EXPECT_EQ(result.mismatches.front().right_kind, 0);
  EXPECT_EQ(result.left_events[static_cast<uint8_t>(EventType::BookDelta)], 1);
  EXPECT_EQ(result.right_events[static_cast<uint8_t>(EventType::BookDelta)], 0);
}

TEST_F(TapeDiffTest, ADeltaMissingBetweenSnapshotsChangesTheEventOrder)
{
  tape("first", 100, 10, false, true, true);
  tape("second", 100, 10, false, false, true);
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  EXPECT_EQ(result.first_divergence_index, 1);
  ASSERT_FALSE(result.mismatches.empty());
  EXPECT_EQ(result.mismatches.front().left_kind, static_cast<uint8_t>(EventType::BookDelta));
  EXPECT_EQ(result.mismatches.front().right_kind, static_cast<uint8_t>(EventType::BookSnapshot));
}

TEST_F(TapeDiffTest, InspectsEveryTradeWhenATapeHasALateEvent)
{
  timedTrades("late", {0, 20, 21, 5, 22});
  const auto result = inspectTape(_root / "late");
  EXPECT_EQ(result.events[static_cast<uint8_t>(EventType::Trade)], 5);
  EXPECT_EQ(result.first_ts_ns, kStart);
  EXPECT_EQ(result.last_ts_ns, kStart + 22'000'000'000);
  EXPECT_EQ(result.trade_symbol_ids, (std::vector<uint32_t>{1, 2}));
}

TEST_F(TapeDiffTest, ATimeOrderRetryRecountsBothTapesFromTheStart)
{
  timedTrades("late", {0, 20, 21, 5, 22});
  timedTrades("ordered", {0, 5, 20, 21, 22});
  for (const auto& [left, right] : {std::pair{"late", "ordered"}, std::pair{"ordered", "late"}})
  {
    SCOPED_TRACE(left);
    const auto result = diffTapes(_root / left, _root / right);
    EXPECT_TRUE(result.equal);
    EXPECT_EQ(result.left_count, 5);
    EXPECT_EQ(result.right_count, 5);
    EXPECT_EQ(result.first_divergence_index, std::nullopt);
    EXPECT_TRUE(result.mismatches.empty());
  }
}

TEST_F(TapeDiffTest, ARealReadErrorReachesTheCallerFromEitherTape)
{
  namespace fs = std::filesystem;
  tape("first");
  const auto readable = _root / "first";
  const auto unreadable = _root / "unreadable";
  ASSERT_TRUE(fs::create_directory(unreadable));
  const auto original = fs::status(unreadable).permissions();
  std::error_code error;
  fs::permissions(unreadable, fs::perms::none, error);
  if (error)
  {
    GTEST_SKIP() << "cannot make the test directory unreadable: " << error.message();
  }

  std::error_code read_error;
  (void)fs::directory_iterator(unreadable, read_error);
  if (!read_error)
  {
    fs::permissions(unreadable, original);
    GTEST_SKIP() << "this user can read a directory with no permission bits";
  }

  EXPECT_EQ(read_error, std::errc::permission_denied);
  EXPECT_THROW(diffTapes(readable, unreadable), fs::filesystem_error);
  EXPECT_THROW(diffTapes(unreadable, readable), fs::filesystem_error);
  fs::permissions(unreadable, original);
}

TEST_F(TapeDiffTest, TradeQuantitySideSymbolInstrumentAndExchangeAreCompared)
{
  const TradeRecord reference{.exchange_ts_ns = kStart, .price_raw = 90, .qty_raw = 5, .symbol_id = 1, .side = 0, .instrument = 1, .exchange_id = 10};
  const auto write = [&](const char* name, const TradeRecord& trade)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    ASSERT_TRUE(writer.writeTrade(trade));
    writer.close();
  };
  const auto check = [&](const char* name, auto change)
  {
    auto trade = reference;
    change(trade);
    write(name, trade);
    expectOneDifference(name);
  };
  write("first", reference);
  check("quantity", [](TradeRecord& trade)
        { ++trade.qty_raw; });
  check("side", [](TradeRecord& trade)
        { trade.side = 1; });
  check("symbol", [](TradeRecord& trade)
        { ++trade.symbol_id; });
  check("instrument", [](TradeRecord& trade)
        { ++trade.instrument; });
  check("exchange", [](TradeRecord& trade)
        { ++trade.exchange_id; });
}

TEST_F(TapeDiffTest, BookAskKindInstrumentAndExchangeAreCompared)
{
  const BookRecordHeader reference{.exchange_ts_ns = kStart, .symbol_id = 1, .bid_count = 1, .ask_count = 1, .instrument = 1, .exchange_id = 10};
  const std::array<BookLevel, 1> bids{{{100, 10}}};
  const BookLevel ask{102, 10};
  const auto write = [&](const char* name, const BookRecordHeader& header, BookLevel level)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    ASSERT_TRUE(writer.writeBook(header, bids, std::span<const BookLevel>(&level, 1)));
    writer.close();
  };
  const auto check = [&](const char* name, auto change)
  {
    auto header = reference;
    change(header);
    write(name, header, ask);
    expectOneDifference(name);
  };
  write("first", reference, ask);
  write("ask", reference, BookLevel{103, 10});
  expectOneDifference("ask");
  check("kind", [](BookRecordHeader& header)
        { header.type = 1; });
  check("instrument", [](BookRecordHeader& header)
        { ++header.instrument; });
  check("exchange", [](BookRecordHeader& header)
        { ++header.exchange_id; });
}

TEST_F(TapeDiffTest, PoolStateHeaderAndPayloadAreCompared)
{
  const PoolStateRecordHeader reference{.exchange_ts_ns = kStart, .symbol_id = 1, .sub_type = 1, .venue = 1, .exchange_id = 10};
  const std::array payload{std::byte{1}, std::byte{2}};
  const auto write = [&](const char* name, const PoolStateRecordHeader& header, const auto& bytes)
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    ASSERT_TRUE(writer.writePoolState(header, bytes.data(), bytes.size()));
    writer.close();
  };
  const auto check = [&](const char* name, auto change)
  {
    auto header = reference;
    change(header);
    write(name, header, payload);
    expectOneDifference(name);
  };
  write("first", reference, payload);
  write("payload", reference, std::array{std::byte{1}, std::byte{3}});
  expectOneDifference("payload");
  check("subtype", [](PoolStateRecordHeader& header)
        { ++header.sub_type; });
  check("venue", [](PoolStateRecordHeader& header)
        { ++header.venue; });
  check("exchange", [](PoolStateRecordHeader& header)
        { ++header.exchange_id; });
}

TEST_F(TapeDiffTest, OptionQuoteChangeComparesUnequal)
{
  for (const auto [name, bid_iv] : {std::pair{"first", 25}, std::pair{"second", 26}})
  {
    BinaryLogWriter writer(WriterConfig{.output_dir = _root / name});
    ASSERT_TRUE(writer.writeOptionQuote({.exchange_ts_ns = kStart, .bid_iv_raw = bid_iv, .symbol_id = 1}));
    writer.close();
  }
  const auto result = diffTapes(_root / "first", _root / "second");
  EXPECT_FALSE(result.equal);
  ASSERT_EQ(result.mismatches.size(), 1);
  EXPECT_EQ(result.mismatches.front().left_kind, static_cast<uint8_t>(EventType::OptionQuote));
}

TEST_F(TapeDiffTest, InspectionUsesTimestampsFromEveryEvent)
{
  tape("first", 100, 10, true, true);
  const auto result = inspectTape(_root / "first");
  EXPECT_EQ(result.first_ts_ns, kStart);
  EXPECT_EQ(result.last_ts_ns, kStart + 20);
  EXPECT_EQ(result.events[static_cast<uint8_t>(EventType::BookSnapshot)], 1);
  EXPECT_EQ(result.events[static_cast<uint8_t>(EventType::BookDelta)], 1);
}

TEST_F(TapeDiffTest, ADirectoryMustExist)
{
  tape("tape");
  const auto there = _root / "tape";
  const auto missing = _root / "missing";
  const auto refusal = [](const auto& read) -> std::string
  {
    try
    {
      read();
    }
    catch (const lrvx::LrvxError& error)
    {
      return error.what();
    }
    return "";
  };
  for (const std::string& error : {refusal([&]
                                           { diffTapes(there, missing); }),
                                   refusal([&]
                                           { diffTapes(missing, there); }),
                                   refusal([&]
                                           { inspectTape(missing); })})
  {
    EXPECT_NE(error.find("'" + missing.string() + "' is not a tape directory"), std::string::npos)
        << error;
  }
}
}  // namespace
