/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/funding_schedule.h"
#include "lrvx/testing/comma_locale.h"

#include <gtest/gtest.h>

#include <fstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr int64_t HOUR = 3600LL * 1'000'000'000LL;
}  // namespace

TEST(FundingSchedule, ConstantIntervalFiresAtBoundaries)
{
  auto sched = FundingSchedule::constant(8 * HOUR, 0.0001);  // 0.01% / 8h

  // Tick at 7h — no boundary crossed.
  auto p1 = sched.tick(7 * HOUR, {BTC}, {1.0}, {50000.0});
  EXPECT_TRUE(p1.empty());

  // Tick at 9h — crossed the 8h boundary once.
  auto p2 = sched.tick(9 * HOUR, {BTC}, {1.0}, {50000.0});
  ASSERT_EQ(p2.size(), 1u);
  EXPECT_EQ(p2[0].timestampNs.raw(), 8 * HOUR);
  EXPECT_EQ(p2[0].symbol, BTC);
  // long position pays positive funding: 1.0 * 50000 * 0.0001 = 5.0 paid
  EXPECT_NEAR(p2[0].amount, -5.0, 1e-9);
}

TEST(FundingSchedule, MultipleSymbolsSamePayment)
{
  auto sched = FundingSchedule::constant(8 * HOUR, 0.0002);

  auto p = sched.tick(9 * HOUR, {BTC, ETH},
                      {1.0, -2.0},         // long 1 BTC, short 2 ETH
                      {50000.0, 3000.0});  // BTC=50k, ETH=3k
  ASSERT_EQ(p.size(), 2u);
  // BTC long pays:    1 * 50000 * 0.0002 = 10 paid
  // ETH short receives: 2 * 3000 * 0.0002 = 1.2 received
  EXPECT_NEAR(p[0].amount, -10.0, 1e-9);
  EXPECT_NEAR(p[1].amount, +1.2, 1e-9);
}

TEST(FundingSchedule, NegativeRateFlipsSign)
{
  auto sched = FundingSchedule::constant(8 * HOUR, -0.0003);

  auto p = sched.tick(9 * HOUR, {BTC}, {1.0}, {50000.0});
  ASSERT_EQ(p.size(), 1u);
  // long receives in negative-funding regime: -(1 * 50000 * -0.0003) = +15
  EXPECT_NEAR(p[0].amount, +15.0, 1e-9);
}

TEST(FundingSchedule, ZeroPositionSkipped)
{
  auto sched = FundingSchedule::constant(8 * HOUR, 0.0001);

  auto p = sched.tick(9 * HOUR, {BTC, ETH}, {0.0, 1.0}, {50000.0, 3000.0});
  ASSERT_EQ(p.size(), 1u);
  EXPECT_EQ(p[0].symbol, ETH);
}

TEST(FundingSchedule, AdvanceCursorPreventsReplay)
{
  auto sched = FundingSchedule::constant(8 * HOUR, 0.0001);

  auto p1 = sched.tick(9 * HOUR, {BTC}, {1.0}, {50000.0});
  ASSERT_EQ(p1.size(), 1u);

  // Tick again at the same boundary — no replay.
  auto p2 = sched.tick(9 * HOUR, {BTC}, {1.0}, {50000.0});
  EXPECT_TRUE(p2.empty());

  // Next boundary at 16h.
  auto p3 = sched.tick(17 * HOUR, {BTC}, {1.0}, {50000.0});
  ASSERT_EQ(p3.size(), 1u);
  EXPECT_EQ(p3[0].timestampNs.raw(), 16 * HOUR);
}

TEST(FundingSchedule, MultipleBoundariesInSingleTick)
{
  auto sched = FundingSchedule::constant(8 * HOUR, 0.0001);
  // Advance through 24h — three 8h boundaries.
  sched.tick(0, {BTC}, {1.0}, {50000.0});
  auto p = sched.tick(25 * HOUR, {BTC}, {1.0}, {50000.0});
  EXPECT_EQ(p.size(), 3u);  // boundaries at 8h, 16h, 24h
}

TEST(FundingSchedule, TapeModeUsesRecordedRates)
{
  auto sched = FundingSchedule::tape({
      {8 * HOUR, 0.0001},
      {16 * HOUR, -0.00005},
      {24 * HOUR, 0.0002},
  });

  auto p = sched.tick(20 * HOUR, {BTC}, {1.0}, {50000.0});
  ASSERT_EQ(p.size(), 2u);
  // 8h: long pays 1*50000*0.0001 = 5 → -5
  // 16h: long receives -(1*50000*-0.00005) = +2.5
  EXPECT_NEAR(p[0].amount, -5.0, 1e-9);
  EXPECT_NEAR(p[1].amount, +2.5, 1e-9);
}

TEST(FundingSchedule, ResetClearsCursor)
{
  auto sched = FundingSchedule::constant(8 * HOUR, 0.0001);
  sched.tick(9 * HOUR, {BTC}, {1.0}, {50000.0});
  sched.reset();
  EXPECT_EQ(sched.lastTickNs(), 0);
  // Same window now re-emits.
  auto p = sched.tick(9 * HOUR, {BTC}, {1.0}, {50000.0});
  EXPECT_EQ(p.size(), 1u);
}

TEST(FundingSchedule, CannedProfilesHaveCorrectIntervals)
{
  EXPECT_EQ(FundingSchedule::binance_um_futures().intervalNs(), 8 * HOUR);
  EXPECT_EQ(FundingSchedule::bybit_linear().intervalNs(), 8 * HOUR);
  EXPECT_EQ(FundingSchedule::okx_swap().intervalNs(), 8 * HOUR);
  EXPECT_EQ(FundingSchedule::bitget_hourly().intervalNs(), HOUR);
}

// === Per-symbol tape ===

TEST(FundingSchedule, TapeBySymbolPicksRatePerSymbolPerSettlement)
{
  // Two symbols, two settlements, four (sym, ts) rates.
  std::vector<FundingTapeEntry> entries = {
      {UnixNanos::fromRaw(8 * HOUR), BTC, 0.0001},
      {UnixNanos::fromRaw(8 * HOUR), ETH, -0.0002},
      {UnixNanos::fromRaw(16 * HOUR), BTC, 0.0003},
      {UnixNanos::fromRaw(16 * HOUR), ETH, 0.00015},
  };
  auto sched = FundingSchedule::tapeBySymbol(entries);

  auto p = sched.tick(20 * HOUR, {BTC, ETH}, {1.0, 2.0}, {50000.0, 3000.0});
  ASSERT_EQ(p.size(), 4u);
  // Order is by ts asc; within a ts, the order matches the symbols
  // vector. So: BTC@8h, ETH@8h, BTC@16h, ETH@16h.
  EXPECT_EQ(p[0].symbol, BTC);
  EXPECT_NEAR(p[0].rate, 0.0001, 1e-12);
  EXPECT_EQ(p[1].symbol, ETH);
  EXPECT_NEAR(p[1].rate, -0.0002, 1e-12);
  EXPECT_EQ(p[2].symbol, BTC);
  EXPECT_NEAR(p[2].rate, 0.0003, 1e-12);
  EXPECT_EQ(p[3].symbol, ETH);
  EXPECT_NEAR(p[3].rate, 0.00015, 1e-12);
}

TEST(FundingSchedule, TapeBySymbolFallsBackToConstantWhenSymbolMissing)
{
  // BTC has both settlements; ETH only the second. The first
  // settlement uses the constant-rate fallback for ETH (which we
  // override to a non-zero value to make the difference visible).
  std::vector<FundingTapeEntry> entries = {
      {UnixNanos::fromRaw(8 * HOUR), BTC, 0.0001},
      {UnixNanos::fromRaw(16 * HOUR), BTC, 0.0003},
      {UnixNanos::fromRaw(16 * HOUR), ETH, 0.00015},
  };
  auto sched = FundingSchedule::tapeBySymbol(entries);
  sched.setConstantRate(0.00005);  // fallback for missing (sym, ts)

  auto p = sched.tick(20 * HOUR, {BTC, ETH}, {1.0, 2.0}, {50000.0, 3000.0});
  ASSERT_EQ(p.size(), 4u);
  // ETH at 8h has no entry → falls back to constant rate.
  EXPECT_EQ(p[1].symbol, ETH);
  EXPECT_NEAR(p[1].rate, 0.00005, 1e-12);
  // BTC at 8h uses tape rate.
  EXPECT_NEAR(p[0].rate, 0.0001, 1e-12);
}

TEST(FundingSchedule, EmptyTapeProducesNoPayments)
{
  auto sched = FundingSchedule::tapeBySymbol({});
  auto p = sched.tick(20 * HOUR, {BTC, ETH}, {1.0, 1.0}, {50000.0, 3000.0});
  EXPECT_TRUE(p.empty());
}

TEST(FundingSchedule, LoadTapeReadsCsvWithHeader)
{
  // Build a CSV in a temp file, load it, then run a tick.
  const std::string path = ::testing::TempDir() + "/funding_t047.csv";
  {
    std::ofstream out(path);
    out << "timestamp_ns,symbol,funding_rate\n";
    out << (8 * HOUR) << "," << static_cast<int>(BTC) << ",0.0001\n";
    out << (8 * HOUR) << "," << static_cast<int>(ETH) << ",-0.0002\n";
    out << "# a comment row should be ignored\n";
    out << (16 * HOUR) << "," << static_cast<int>(BTC) << ",0.0003\n";
  }
  FundingSchedule sched;
  ASSERT_TRUE(sched.loadTape(path));
  EXPECT_FALSE(sched.isInterval());
  ASSERT_EQ(sched.perSymbolTape().size(), 3u);
  EXPECT_EQ(sched.settlementTimestamps().size(), 2u);

  auto p = sched.tick(20 * HOUR, {BTC, ETH}, {1.0, 1.0}, {50000.0, 3000.0});
  // 8h: both symbols. 16h: BTC (entry) + ETH (constant fallback = 0).
  // ETH at 16h with rate 0 → amount 0; payment still emitted.
  ASSERT_EQ(p.size(), 4u);
  EXPECT_EQ(p[0].symbol, BTC);
  EXPECT_NEAR(p[0].rate, 0.0001, 1e-12);
  EXPECT_EQ(p[2].symbol, BTC);
  EXPECT_NEAR(p[2].rate, 0.0003, 1e-12);
  EXPECT_EQ(p[3].symbol, ETH);
  EXPECT_NEAR(p[3].rate, 0.0, 1e-12);  // fallback
}

// Under a comma locale (a program that called setlocale(LC_ALL, "") for a
// German or French user) std::stod read "0.0001" as 0: every payment was zero.
TEST(FundingSchedule, LoadTapeReadsRatesUnderACommaLocale)
{
  const std::string path = ::testing::TempDir() + "/funding_comma_locale.csv";
  {
    std::ofstream out(path);
    out << "timestamp_ns,symbol,funding_rate\n";
    out << (8 * HOUR) << "," << static_cast<int>(BTC) << ",0.0001\n";
    out << (8 * HOUR) << "," << static_cast<int>(ETH) << ",-0.00025\n";
    out << (16 * HOUR) << "," << static_cast<int>(BTC) << ",1.5e-4\n";
  }
  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  FundingSchedule sched;
  ASSERT_TRUE(sched.loadTape(path));
  const auto& rows = sched.perSymbolTape();
  ASSERT_EQ(rows.size(), 3u);
  EXPECT_EQ(rows[0].rate, 0.0001);
  EXPECT_EQ(rows[1].rate, -0.00025);
  EXPECT_EQ(rows[2].rate, 1.5e-4);
}

TEST(FundingSchedule, LoadTapeReturnsFalseForMissingFile)
{
  FundingSchedule sched;
  EXPECT_FALSE(sched.loadTape("/definitely/not/here/funding.csv"));
}

TEST(FundingSchedule, LegacyTapeStillWorksAsWildcard)
{
  // Existing tape(events) API treats each (ts, rate) as a wildcard
  // entry; every symbol gets the same rate at that ts.
  auto sched = FundingSchedule::tape({
      {8 * HOUR, 0.0001},
      {16 * HOUR, 0.0002},
  });

  auto p = sched.tick(20 * HOUR, {BTC, ETH}, {1.0, 1.0}, {50000.0, 3000.0});
  ASSERT_EQ(p.size(), 4u);
  EXPECT_NEAR(p[0].rate, 0.0001, 1e-12);
  EXPECT_NEAR(p[1].rate, 0.0001, 1e-12);
  EXPECT_NEAR(p[2].rate, 0.0002, 1e-12);
  EXPECT_NEAR(p[3].rate, 0.0002, 1e-12);
}

// === Lists of different length ===

namespace
{
struct Lengths
{
  size_t symbols;
  size_t positions;
  size_t marks;
};

std::vector<FundingPayment> tickWith(FundingSchedule& sched, int64_t nowNs, const Lengths& n)
{
  std::vector<SymbolId> symbols;
  for (size_t i = 0; i < n.symbols; ++i)
  {
    symbols.push_back(static_cast<SymbolId>(i + 1));
  }
  return sched.tick(nowNs, symbols, std::vector<double>(n.positions, 2.0),
                    std::vector<double>(n.marks, 1000.0));
}

using PaymentFields = std::tuple<int64_t, SymbolId, double, double, double, double>;

std::vector<PaymentFields> fieldsOf(const std::vector<FundingPayment>& payments)
{
  std::vector<PaymentFields> out;
  for (const auto& p : payments)
  {
    out.emplace_back(p.timestampNs.raw(), p.symbol, p.rate, p.markPrice, p.positionSigned,
                     p.amount);
  }
  return out;
}

struct NamedSchedule
{
  const char* name;
  FundingSchedule schedule;
};

// Each settles at 8h, 16h and 24h.
std::vector<NamedSchedule> everyKindOfSchedule()
{
  std::vector<FundingTapeEntry> rows;
  for (const int64_t hour : {8, 16, 24})
  {
    rows.push_back({UnixNanos::fromRaw(hour * HOUR), BTC, 0.0001 * static_cast<double>(hour)});
    rows.push_back({UnixNanos::fromRaw(hour * HOUR), ETH, -0.0002});
  }
  return {
      {"constant", FundingSchedule::constant(8 * HOUR, 0.0001)},
      {"tape", FundingSchedule::tape({{8 * HOUR, 0.0001}, {16 * HOUR, -0.0002}, {24 * HOUR, 0.0003}})},
      {"per-symbol tape", FundingSchedule::tapeBySymbol(rows)},
  };
}

constexpr Lengths kDifferent[] = {
    {0, 0, 1},
    {0, 1, 0},
    {1, 0, 0},
    {0, 1, 1},
    {1, 0, 1},
    {1, 1, 0},
    {2, 1, 2},
    {2, 2, 1},
    {2, 1, 1},
    {1, 2, 1},
    {1, 1, 2},
    {1, 2, 2},
    {1, 2, 3},
    {3, 2, 1},
    {64, 63, 64},
    {64, 64, 63},
};
}  // namespace

TEST(FundingSchedule, ListsOfDifferentLengthAreRefusedAndChangeNothing)
{
  // The refused call comes before any tick or after one, and at an hour when
  // nothing, one or two settlements are due.
  for (const auto& [name, fresh] : everyKindOfSchedule())
  {
    for (const int64_t ticked : {0, 1, 9})
    {
      for (const int64_t hour : {10, 15, 17, 25})
      {
        for (const auto& n : kDifferent)
        {
          SCOPED_TRACE(std::string(name) + ", ticked at " + std::to_string(ticked) + "h, now " +
                       std::to_string(hour) + "h, lengths " + std::to_string(n.symbols) + " " +
                       std::to_string(n.positions) + " " + std::to_string(n.marks));
          FundingSchedule sched = fresh;
          FundingSchedule untouched = fresh;
          if (ticked > 0)
          {
            tickWith(sched, ticked * HOUR, {2, 2, 2});
            tickWith(untouched, ticked * HOUR, {2, 2, 2});
          }

          try
          {
            tickWith(sched, hour * HOUR, n);
            ADD_FAILURE() << "not refused";
          }
          catch (const std::invalid_argument& e)
          {
            const std::pair<size_t, const char*> got[] = {
                {n.symbols, " symbols"}, {n.positions, " positions"}, {n.marks, " mark prices"}};
            for (const auto& [length, list] : got)
            {
              const std::string said = " " + std::to_string(length) + list;
              EXPECT_NE(std::string(e.what()).find(said), std::string::npos)
                  << said << " in: " << e.what();
            }
          }
          EXPECT_EQ(sched.lastTickNs(), untouched.lastTickNs());

          // 26h settles what is due since the last good tick.
          const auto got = fieldsOf(tickWith(sched, 26 * HOUR, {2, 2, 2}));
          EXPECT_EQ(got, fieldsOf(tickWith(untouched, 26 * HOUR, {2, 2, 2})));
          EXPECT_FALSE(got.empty());
        }
      }
    }
  }
}

TEST(FundingSchedule, ThreeEmptyListsSettleNothingAndMoveOn)
{
  for (auto& [name, sched] : everyKindOfSchedule())
  {
    SCOPED_TRACE(name);
    EXPECT_TRUE(tickWith(sched, 9 * HOUR, {0, 0, 0}).empty());
    EXPECT_EQ(sched.lastTickNs(), 9 * HOUR);
    const auto next = tickWith(sched, 17 * HOUR, {1, 1, 1});
    ASSERT_EQ(next.size(), 1u);
    EXPECT_EQ(next[0].timestampNs.raw(), 16 * HOUR);
  }
}
