/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/backtest_result.h"
#include "lrvx/testing/comma_locale.h"
#include "lrvx/util/c_locale_number.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <locale>
#include <random>
#include <sstream>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{
void roundTrip(BacktestResult& result, double entry, double exit, int64_t enterTsRaw,
               int64_t exitTsRaw, OrderId baseId)
{
  Fill buy;
  buy.orderId = baseId;
  buy.symbol = 1;
  buy.side = Side::BUY;
  buy.price = Price::fromDouble(entry);
  buy.quantity = Quantity::fromDouble(1.0);
  buy.timestampNs = UnixNanos::fromRaw(enterTsRaw);
  result.recordFill(buy);

  Fill sell;
  sell.orderId = baseId + 1;
  sell.symbol = 1;
  sell.side = Side::SELL;
  sell.price = Price::fromDouble(exit);
  sell.quantity = Quantity::fromDouble(1.0);
  sell.timestampNs = UnixNanos::fromRaw(exitTsRaw);
  result.recordFill(sell);
}

void record(BacktestResult& result, SymbolId symbol, Side side, double price, double qty,
            int64_t tsRaw)
{
  Fill f;
  f.symbol = symbol;
  f.side = side;
  f.price = Price::fromDouble(price);
  f.quantity = Quantity::fromDouble(qty);
  f.timestampNs = UnixNanos::fromRaw(tsRaw);
  result.recordFill(f);
}

Side opposite(Side side) { return side == Side::BUY ? Side::SELL : Side::BUY; }

BacktestConfig noFees()
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  return cfg;
}

// `side` is the side of the position, and the profit is the one that side
// makes between the two prices.
void expectTrade(const TradeRecord& t, SymbolId symbol, Side side, double entry, double exit,
                 double qty)
{
  EXPECT_EQ(t.symbol, symbol);
  EXPECT_EQ(t.side, side);
  EXPECT_DOUBLE_EQ(t.entryPrice.toDouble(), entry);
  EXPECT_DOUBLE_EQ(t.exitPrice.toDouble(), exit);
  EXPECT_DOUBLE_EQ(t.quantity.toDouble(), qty);
  const double move = t.side == Side::BUY ? exit - entry : entry - exit;
  EXPECT_NEAR(t.pnl.toDouble(), move * qty, 1e-9);
}

void expectOneOpenPosition(const BacktestResult& result, Side side, double entry, double qty)
{
  const auto open = result.openPositions();
  ASSERT_EQ(open.size(), 1u);
  EXPECT_EQ(open[0].side, side);
  EXPECT_DOUBLE_EQ(open[0].entryPrice.toDouble(), entry);
  EXPECT_DOUBLE_EQ(open[0].quantity.toDouble(), qty);
}

std::vector<std::string> writtenCsvLines(const BacktestResult& result, const std::string& name)
{
  const auto path = std::filesystem::temp_directory_path() / ("lrvx_eq_" + name + ".csv");
  EXPECT_TRUE(result.writeEquityCurveCsv(path.string()));
  std::ifstream in(path, std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  in.close();
  std::filesystem::remove(path);

  std::vector<std::string> lines;
  std::string line;
  while (std::getline(text, line))
  {
    if (!line.empty() && line.back() == '\r')
    {
      line.pop_back();
    }
    lines.push_back(line);
  }
  return lines;
}

bool isPlainDecimal(const std::string& s)
{
  return !s.empty() && s.find_first_not_of("-.0123456789") == std::string::npos;
}

// Every row of the file holds the very doubles of the curve.
void expectCsvHoldsTheCurve(const BacktestResult& result, const std::string& name)
{
  const auto lines = writtenCsvLines(result, name);
  const auto& curve = result.equityCurve();
  ASSERT_EQ(lines.size(), curve.size() + 1);
  EXPECT_EQ(lines[0], "timestamp_ns,equity,drawdown_pct");
  for (size_t i = 0; i < curve.size(); ++i)
  {
    const std::string& line = lines[i + 1];
    ASSERT_EQ(std::count(line.begin(), line.end(), ','), 2) << line;
    const size_t a = line.find(',');
    const size_t b = line.find(',', a + 1);
    const std::string equity = line.substr(a + 1, b - a - 1);
    const std::string drawdown = line.substr(b + 1);
    ASSERT_EQ(line.substr(0, a), std::to_string(curve[i].timestampNs.raw()));
    ASSERT_TRUE(isPlainDecimal(equity)) << line;
    ASSERT_TRUE(isPlainDecimal(drawdown)) << line;
    ASSERT_EQ(std::bit_cast<uint64_t>(util::strtodC(equity.c_str(), nullptr)),
              std::bit_cast<uint64_t>(curve[i].equity))
        << line;
    ASSERT_EQ(std::bit_cast<uint64_t>(util::strtodC(drawdown.c_str(), nullptr)),
              std::bit_cast<uint64_t>(curve[i].drawdownPct))
        << line;
  }
}

// Comma for the decimal point, a dot between groups of three. A facet of our
// own, so the test does not depend on the locales of the host.
struct CommaDecimal : std::numpunct<char>
{
  char do_decimal_point() const override { return ','; }
  char do_thousands_sep() const override { return '.'; }
  std::string do_grouping() const override { return "\3"; }
};

class ScopedGlobalLocale
{
 public:
  explicit ScopedGlobalLocale(const std::locale& loc) : _prev(std::locale::global(loc)) {}
  ~ScopedGlobalLocale() { std::locale::global(_prev); }

  ScopedGlobalLocale(const ScopedGlobalLocale&) = delete;
  ScopedGlobalLocale& operator=(const ScopedGlobalLocale&) = delete;

 private:
  std::locale _prev;
};

constexpr int64_t kT0 = 1767225600000000000LL;

// A profit that six digits of the equity do not show, then a small loss.
BacktestResult largeAccount()
{
  BacktestConfig cfg = noFees();
  cfg.initialCapital = 100000.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 100.37, kT0, kT0 + 1000000000, 1);
  roundTrip(result, 100.0, 99.5, kT0 + 2000000000, kT0 + 3000000000, 3);
  return result;
}
}  // namespace

TEST(BacktestMetrics, TradeRecordPopulatedFully)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 110.0, 1000, 2000, 1);

  ASSERT_EQ(result.trades().size(), 1u);
  const auto& t = result.trades()[0];
  EXPECT_DOUBLE_EQ(t.entryPrice.toDouble(), 100.0);
  EXPECT_DOUBLE_EQ(t.exitPrice.toDouble(), 110.0);
  EXPECT_DOUBLE_EQ(t.quantity.toDouble(), 1.0);
  EXPECT_EQ(t.entryTimeNs.raw(), 1000);
  EXPECT_EQ(t.exitTimeNs.raw(), 2000);
}

TEST(BacktestMetrics, ConsecutiveStreaks)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);

  // Pattern: W W W L L W L (max wins=3, max losses=2)
  const double pairs[][2] = {
      {100, 110},
      {100, 105},
      {100, 102},  // 3 wins
      {100, 95},
      {100, 99},   // 2 losses
      {100, 101},  // 1 win
      {100, 95},   // 1 loss
  };
  OrderId id = 1;
  int64_t ts = 1000;
  for (const auto& p : pairs)
  {
    roundTrip(result, p[0], p[1], ts, ts + 100, id);
    id += 2;
    ts += 1000;
  }

  auto stats = result.computeStats();
  EXPECT_EQ(stats.maxConsecutiveWins, 3u);
  EXPECT_EQ(stats.maxConsecutiveLosses, 2u);
}

TEST(BacktestMetrics, DurationStats)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 110.0, 0, 1000, 1);
  roundTrip(result, 100.0, 95.0, 2000, 5000, 3);
  roundTrip(result, 100.0, 120.0, 6000, 6500, 5);

  auto stats = result.computeStats();
  EXPECT_NEAR(stats.maxTradeDurationNs, 3000.0, 1.0);
  EXPECT_NEAR(stats.avgTradeDurationNs, (1000 + 3000 + 500) / 3.0, 1.0);
  EXPECT_NEAR(stats.medianTradeDurationNs, 1000.0, 1.0);
}

TEST(BacktestMetrics, EquityCurveRecordedPerTrade)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 110.0, 1000, 2000, 1);
  roundTrip(result, 100.0, 95.0, 3000, 4000, 3);

  const auto& curve = result.equityCurve();
  ASSERT_EQ(curve.size(), 2u);
  EXPECT_GT(curve[0].equity, cfg.initialCapital);
  EXPECT_LT(curve[1].equity, curve[0].equity);
  EXPECT_EQ(curve[1].timestampNs.raw(), 4000);
}

TEST(BacktestMetrics, EquityCurveCsvRoundTrip)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 110.0, 1000, 2000, 1);
  roundTrip(result, 100.0, 95.0, 3000, 4000, 3);

  auto path = std::filesystem::temp_directory_path() / "lrvx_eq_curve.csv";
  ASSERT_TRUE(result.writeEquityCurveCsv(path.string()));

  std::ifstream in(path);
  ASSERT_TRUE(in);
  std::string header;
  std::getline(in, header);
  EXPECT_EQ(header, "timestamp_ns,equity,drawdown_pct");

  size_t rows = 0;
  std::string line;
  while (std::getline(in, line))
  {
    if (!line.empty())
    {
      ++rows;
    }
  }
  EXPECT_EQ(rows, result.equityCurve().size());
  // Closed before removing: Windows refuses to delete a file that is still
  // open, where POSIX is happy to unlink one out from under a reader. The
  // stream would have closed at the end of scope anyway, which is exactly why
  // this went unnoticed on the platforms that tolerate it.
  in.close();
  std::filesystem::remove(path);
}

TEST(BacktestMetrics, TimeWeightedReturnNonZero)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 110.0, 1000, 2000, 1);
  auto stats = result.computeStats();
  EXPECT_GT(stats.timeWeightedReturn, 0.0);
}

TEST(BacktestMetrics, AvgWinLossRatio)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);
  roundTrip(result, 100.0, 110.0, 1000, 2000, 1);  // +10
  roundTrip(result, 100.0, 95.0, 3000, 4000, 3);   // -5
  auto stats = result.computeStats();
  EXPECT_NEAR(stats.avgWinLossRatio, 2.0, 0.01);
}

TEST(BacktestMetrics, TradeFeeIncludesEntryAndExit)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.001;  // 10 bps per fill
  cfg.usePercentageFee = true;
  BacktestResult result(cfg);

  // Entry fee = 100 * 1 * 0.001 = 0.1, exit fee = 110 * 1 * 0.001 = 0.11
  roundTrip(result, 100.0, 110.0, 1000, 2000, 1);

  ASSERT_EQ(result.trades().size(), 1u);
  const double tradeFee = result.trades()[0].fee.toDouble();
  EXPECT_NEAR(tradeFee, 0.21, 1e-4);

  auto stats = result.computeStats();
  // totalFees aggregates both legs as well.
  EXPECT_NEAR(stats.totalFees, 0.21, 1e-4);
}

// (sverh, found alongside B09) Calmar ratio: annualizing a very short equity
// curve raises (1 + twr) to a huge power (252 periods-per-year / n observed
// periods), producing values on the order of 1e37+ from an entirely
// ordinary two-trade backtest. computeCalmarRatio now refuses to annualize
// below a minimum sample count instead of extrapolating a two-point curve
// into a bogus "per year" figure.
TEST(BacktestMetrics, CalmarRatioRefusesToAnnualizeVeryShortCurves)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);

  // Trade 1: a huge win doubles the account (~100% return in one trade).
  roundTrip(result, 100.0, 100100.0, 1000, 2000, 1);
  // Trade 2: a small loss creates a nonzero drawdown off the new peak.
  roundTrip(result, 100.0, 50.0, 3000, 4000, 3);

  ASSERT_EQ(result.equityCurve().size(), 2u);
  auto stats = result.computeStats();
  ASSERT_GT(stats.maxDrawdown, 0.0);
  ASSERT_GT(stats.timeWeightedReturn, 0.9);  // ~99.95% cumulative return

  // Before the fix this was on the order of 1e37+ ((1.9995)^126, since
  // 252 / 2 periods = 126). With too few sampled periods to annualize
  // responsibly, it must be exactly 0.0.
  EXPECT_DOUBLE_EQ(stats.calmarRatio, 0.0);
}

// Regression guard: the minimum-periods floor must not suppress Calmar on a
// backtest with a reasonable number of sampled periods.
TEST(BacktestMetrics, CalmarRatioComputesNormallyWithEnoughPeriods)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.0;
  BacktestResult result(cfg);

  roundTrip(result, 100.0, 110.0, 0, 100, 1);
  roundTrip(result, 100.0, 95.0, 200, 300, 3);
  roundTrip(result, 100.0, 108.0, 400, 500, 5);
  roundTrip(result, 100.0, 97.0, 600, 700, 7);
  roundTrip(result, 100.0, 112.0, 800, 900, 9);

  ASSERT_EQ(result.equityCurve().size(), 5u);
  auto stats = result.computeStats();
  ASSERT_GT(stats.maxDrawdown, 0.0);
  // A finite, sane Calmar ratio -- not suppressed by the minimum-periods
  // floor, and nowhere near the pathological blowup a short curve produces.
  EXPECT_GT(stats.calmarRatio, 0.0);
  EXPECT_LT(stats.calmarRatio, 1000.0);
}

TEST(BacktestMetrics, PartialCloseProratesEntryFee)
{
  BacktestConfig cfg;
  cfg.feeRate = 0.001;
  BacktestResult result(cfg);

  // Open long 2 @ 100 with 1 fill. Entry fee = 100 * 2 * 0.001 = 0.2.
  Fill buy;
  buy.orderId = 1;
  buy.symbol = 1;
  buy.side = Side::BUY;
  buy.price = Price::fromDouble(100.0);
  buy.quantity = Quantity::fromDouble(2.0);
  buy.timestampNs = UnixNanos::fromRaw(1000);
  result.recordFill(buy);

  // Close 1 @ 110. Exit fee = 110 * 1 * 0.001 = 0.11.
  // Trade fee = entry_portion (0.1) + exit_portion (0.11) = 0.21.
  Fill sell1;
  sell1.orderId = 2;
  sell1.symbol = 1;
  sell1.side = Side::SELL;
  sell1.price = Price::fromDouble(110.0);
  sell1.quantity = Quantity::fromDouble(1.0);
  sell1.timestampNs = UnixNanos::fromRaw(2000);
  result.recordFill(sell1);

  ASSERT_EQ(result.trades().size(), 1u);
  EXPECT_NEAR(result.trades()[0].fee.toDouble(), 0.21, 1e-4);

  // Close remaining 1 @ 120. Entry portion residual (0.1) + exit (0.12) = 0.22.
  Fill sell2;
  sell2.orderId = 3;
  sell2.symbol = 1;
  sell2.side = Side::SELL;
  sell2.price = Price::fromDouble(120.0);
  sell2.quantity = Quantity::fromDouble(1.0);
  sell2.timestampNs = UnixNanos::fromRaw(3000);
  result.recordFill(sell2);

  ASSERT_EQ(result.trades().size(), 2u);
  EXPECT_NEAR(result.trades()[1].fee.toDouble(), 0.22, 1e-4);
}

// A winning and a losing trade of each side: the side does not follow the
// sign of the profit.
TEST(BacktestMetrics, ClosedLongHasTheBuySide)
{
  BacktestResult result(noFees());
  record(result, 1, Side::BUY, 100.0, 2.0, 1000);
  record(result, 1, Side::SELL, 110.0, 2.0, 2000);
  record(result, 1, Side::BUY, 100.0, 2.0, 3000);
  record(result, 1, Side::SELL, 95.0, 2.0, 4000);

  ASSERT_EQ(result.trades().size(), 2u);
  expectTrade(result.trades()[0], 1, Side::BUY, 100.0, 110.0, 2.0);
  expectTrade(result.trades()[1], 1, Side::BUY, 100.0, 95.0, 2.0);
  EXPECT_GT(result.trades()[0].pnl.raw(), 0);
  EXPECT_LT(result.trades()[1].pnl.raw(), 0);
}

TEST(BacktestMetrics, ClosedShortHasTheSellSide)
{
  BacktestResult result(noFees());
  record(result, 1, Side::SELL, 100.0, 2.0, 1000);
  record(result, 1, Side::BUY, 90.0, 2.0, 2000);
  record(result, 1, Side::SELL, 100.0, 2.0, 3000);
  record(result, 1, Side::BUY, 105.0, 2.0, 4000);

  ASSERT_EQ(result.trades().size(), 2u);
  expectTrade(result.trades()[0], 1, Side::SELL, 100.0, 90.0, 2.0);
  expectTrade(result.trades()[1], 1, Side::SELL, 100.0, 105.0, 2.0);
  EXPECT_GT(result.trades()[0].pnl.raw(), 0);
  EXPECT_LT(result.trades()[1].pnl.raw(), 0);
}

TEST(BacktestMetrics, EveryPartialCloseHasTheSideOfThePosition)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    BacktestResult result(noFees());
    record(result, 1, side, 100.0, 3.0, 1000);
    record(result, 1, opposite(side), 104.0, 1.0, 2000);
    expectOneOpenPosition(result, side, 100.0, 2.0);
    record(result, 1, opposite(side), 97.0, 0.5, 3000);
    // Added to between two closes: the average entry is 102.
    record(result, 1, side, 104.0, 1.5, 4000);
    record(result, 1, opposite(side), 103.0, 1.0, 5000);
    expectOneOpenPosition(result, side, 102.0, 2.0);
    record(result, 1, opposite(side), 101.0, 2.0, 6000);

    const auto& trades = result.trades();
    ASSERT_EQ(trades.size(), 4u);
    expectTrade(trades[0], 1, side, 100.0, 104.0, 1.0);
    expectTrade(trades[1], 1, side, 100.0, 97.0, 0.5);
    expectTrade(trades[2], 1, side, 102.0, 103.0, 1.0);
    expectTrade(trades[3], 1, side, 102.0, 101.0, 2.0);
    EXPECT_TRUE(result.openPositions().empty());
  }
}

TEST(BacktestMetrics, FlipInOneFillClosesTheOldSideAndOpensTheNewOne)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long to short" : "short to long");
    BacktestResult result(noFees());
    record(result, 1, side, 100.0, 1.0, 1000);
    record(result, 1, opposite(side), 106.0, 3.0, 2000);
    ASSERT_EQ(result.trades().size(), 1u);
    expectTrade(result.trades()[0], 1, side, 100.0, 106.0, 1.0);
    expectOneOpenPosition(result, opposite(side), 106.0, 2.0);

    record(result, 1, side, 101.0, 2.0, 3000);
    ASSERT_EQ(result.trades().size(), 2u);
    expectTrade(result.trades()[1], 1, opposite(side), 106.0, 101.0, 2.0);
    EXPECT_EQ(result.trades()[1].entryTimeNs.raw(), 2000);
    EXPECT_TRUE(result.openPositions().empty());
  }
}

TEST(BacktestMetrics, FeesLeaveTheSideAndTheGrossPnlAlone)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    BacktestConfig cfg;
    cfg.feeRate = 0.001;
    BacktestResult result(cfg);
    record(result, 1, side, 100.0, 2.0, 1000);
    record(result, 1, opposite(side), 110.0, 1.0, 2000);
    // Closes the rest and opens 3 the other way: a quarter of the fee is the
    // closed trade's.
    record(result, 1, opposite(side), 90.0, 4.0, 3000);
    record(result, 1, side, 95.0, 3.0, 4000);

    const auto& trades = result.trades();
    ASSERT_EQ(trades.size(), 3u);
    expectTrade(trades[0], 1, side, 100.0, 110.0, 1.0);
    expectTrade(trades[1], 1, side, 100.0, 90.0, 1.0);
    expectTrade(trades[2], 1, opposite(side), 90.0, 95.0, 3.0);
    EXPECT_NEAR(trades[0].fee.toDouble(), 0.1 + 0.11, 1e-7);
    EXPECT_NEAR(trades[1].fee.toDouble(), 0.1 + 0.09, 1e-7);
    EXPECT_NEAR(trades[2].fee.toDouble(), 0.27 + 0.285, 1e-7);

    double equity = cfg.initialCapital;
    ASSERT_EQ(result.equityCurve().size(), trades.size());
    for (size_t i = 0; i < trades.size(); ++i)
    {
      equity += trades[i].pnl.toDouble() - trades[i].fee.toDouble();
      EXPECT_NEAR(result.equityCurve()[i].equity, equity, 1e-6);
    }
  }
}

// 300 is past the symbols kept in the flat array.
TEST(BacktestMetrics, SymbolsHeldAtOnceKeepTheirOwnSides)
{
  BacktestResult result(noFees());
  record(result, 1, Side::BUY, 100.0, 1.0, 1000);
  record(result, 2, Side::SELL, 50.0, 4.0, 2000);
  record(result, 300, Side::SELL, 10.0, 5.0, 3000);
  record(result, 2, Side::BUY, 45.0, 4.0, 4000);
  record(result, 1, Side::SELL, 103.0, 1.0, 5000);
  record(result, 300, Side::BUY, 12.0, 5.0, 6000);

  const auto& trades = result.trades();
  ASSERT_EQ(trades.size(), 3u);
  expectTrade(trades[0], 2, Side::SELL, 50.0, 45.0, 4.0);
  expectTrade(trades[1], 1, Side::BUY, 100.0, 103.0, 1.0);
  expectTrade(trades[2], 300, Side::SELL, 10.0, 12.0, 5.0);
}

TEST(BacktestMetrics, EquityCurveCsvShowsASmallProfitOnALargeAccount)
{
  const BacktestResult result = largeAccount();
  const auto lines = writtenCsvLines(result, "large_account");
  ASSERT_EQ(lines.size(), 3u);
  EXPECT_EQ(lines[1], "1767225601000000000,100000.37,0");
  EXPECT_EQ(lines[2].rfind("1767225603000000000,99999.87,0.000499998", 0), 0u) << lines[2];
  expectCsvHoldsTheCurve(result, "large_account");
}

TEST(BacktestMetrics, EquityCurveCsvHoldsTheExactCurveOfARandomRun)
{
  BacktestConfig cfg;
  cfg.initialCapital = 250000.0;
  cfg.feeRate = 0.0004;
  BacktestResult result(cfg);
  std::mt19937_64 rng(7);
  std::uniform_real_distribution<double> price(90.0, 110.0);
  std::uniform_real_distribution<double> qty(0.001, 40.0);
  for (int i = 0; i < 2000; ++i)
  {
    record(result, 1, rng() % 2 == 0 ? Side::BUY : Side::SELL, price(rng), qty(rng),
           kT0 + i * 1000000007LL);
  }
  ASSERT_GT(result.equityCurve().size(), 500u);
  expectCsvHoldsTheCurve(result, "random_run");
}

// 0.00000001 off nine digits of capital is a drawdown near 1e-15 per cent, and
// an account that lost more than it had is below zero.
TEST(BacktestMetrics, EquityCurveCsvHasNoExponentAtTheEndsOfTheRange)
{
  BacktestConfig cfg = noFees();
  cfg.initialCapital = 1000000000.0;
  BacktestResult tiny(cfg);
  roundTrip(tiny, 1.0, 0.99999999, kT0, kT0 + 1, 1);
  ASSERT_GT(tiny.equityCurve()[0].drawdownPct, 0.0);
  ASSERT_LT(tiny.equityCurve()[0].drawdownPct, 1e-14);
  expectCsvHoldsTheCurve(tiny, "tiny_drawdown");

  cfg.initialCapital = 80000000000.0;
  BacktestResult large(cfg);
  roundTrip(large, 100.0, 101.0, kT0, kT0 + 1, 1);
  EXPECT_EQ(writtenCsvLines(large, "large_equity").at(1), "1767225600000000001,80000000001,0");
  expectCsvHoldsTheCurve(large, "large_equity");

  cfg.initialCapital = 100.0;
  BacktestResult broke(cfg);
  roundTrip(broke, 500.0, 249.75, kT0, kT0 + 1, 1);
  EXPECT_EQ(writtenCsvLines(broke, "negative_equity").at(1),
            "1767225600000000001,-150.25,250.25");
  expectCsvHoldsTheCurve(broke, "negative_equity");
}

// A run without a closed trade writes the header line alone, over whatever the
// file held before.
TEST(BacktestMetrics, EquityCurveCsvOfAnEmptyCurveReplacesTheFile)
{
  const auto path = std::filesystem::temp_directory_path() / "lrvx_eq_replaced.csv";
  EXPECT_TRUE(largeAccount().writeEquityCurveCsv(path.string()));
  EXPECT_TRUE(BacktestResult(noFees()).writeEquityCurveCsv(path.string()));
  std::ifstream in(path);
  std::stringstream text;
  text << in.rdbuf();
  in.close();
  std::filesystem::remove(path);
  EXPECT_EQ(text.str(), "timestamp_ns,equity,drawdown_pct\n");
}

#if defined(__linux__)
// The file opens, and nothing written to it is ever stored.
TEST(BacktestMetrics, EquityCurveCsvOnAFullDiskIsAFailure)
{
  EXPECT_FALSE(largeAccount().writeEquityCurveCsv("/dev/full"));
}
#endif

TEST(BacktestMetrics, EquityCurveCsvIsTheSameUnderACommaLocale)
{
  const BacktestResult result = largeAccount();
  const auto expected = writtenCsvLines(result, "comma_reference");
  {
    ScopedGlobalLocale global(std::locale(std::locale::classic(), new CommaDecimal));
    std::ostringstream os;
    os << 1234.5;
    ASSERT_EQ(os.str(), "1.234,5") << "the facet is in effect for a new stream";
    EXPECT_EQ(writtenCsvLines(result, "comma_facet"), expected);
  }
  expectCsvHoldsTheCurve(result, "comma_after");

  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  EXPECT_EQ(writtenCsvLines(result, "comma_c_locale"), expected);
}
