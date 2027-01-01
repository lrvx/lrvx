/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/grid_search.h"

#include "support/cost_model.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

// Prices, money and quantity end at 92 233 720 368, a little under int64.

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr SymbolId SOL = 300;  // past the flat table of positions
constexpr double BN = 1e9;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kRate = 1.0 / 1024.0;
constexpr int64_t kLastUnit = 92'233'720'368 * Volume::Scale;

BacktestConfig fixedFee(double capital, double fee = 0.0)
{
  BacktestConfig config;
  config.initialCapital = capital;
  config.usePercentageFee = false;
  config.fixedFeePerTrade = fee;
  return config;
}

BacktestConfig rateFee(double capital, double rate)
{
  BacktestConfig config;
  config.initialCapital = capital;
  config.feeRate = rate;
  return config;
}

// One side has its own rate, the other one pays the flat rate.
BacktestConfig sideRate(bool maker, double rate, double flat)
{
  BacktestConfig config = rateFee(100'000.0, flat);
  (maker ? config.makerFeeRate : config.takerFeeRate) = rate;
  return config;
}

// A taker pays the rate, a maker gets it: the total of the fees stays small.
BacktestConfig rebateRate(double rate)
{
  BacktestConfig config = rateFee(0.0, 0.0);
  config.takerFeeRate = rate;
  config.makerFeeRate = -rate;
  return config;
}

FeeSchedule ladder(const std::vector<FeeTier>& tiers)
{
  FeeSchedule fees;
  for (const FeeTier& tier : tiers)
  {
    fees.addTier(tier.minNotional30d, tier.makerBps, tier.takerBps);
  }
  return fees;
}

FeeSchedule ladder(double bps) { return ladder({{0.0, bps, bps}}); }

struct Books
{
  BacktestResult result;
  int64_t now{0};

  explicit Books(const BacktestConfig& config) : result(config) {}

  void record(Side side, Quantity quantity, Price price, SymbolId symbol = BTC, bool maker = false)
  {
    Fill f;
    f.symbol = symbol;
    f.side = side;
    f.price = price;
    f.quantity = quantity;
    f.isMaker = maker;
    f.timestampNs = UnixNanos::fromRaw(++now);
    result.recordFill(f);
  }
  void fill(Side side, double quantity, double price, SymbolId symbol = BTC, bool maker = false)
  {
    record(side, Quantity::fromDouble(quantity), Price::fromDouble(price), symbol, maker);
  }
  void make(Side side, double quantity, double price, SymbolId symbol)
  {
    fill(side, quantity, price, symbol, true);
  }
  void buy(double quantity, double price, SymbolId symbol = BTC)
  {
    fill(Side::BUY, quantity, price, symbol);
  }
  void sell(double quantity, double price, SymbolId symbol = BTC)
  {
    fill(Side::SELL, quantity, price, symbol);
  }
  // Opens 10 at a billion, a long for a gain and a short for a loss.
  void open(double pnl, SymbolId symbol = BTC)
  {
    fill(pnl > 0 ? Side::BUY : Side::SELL, 10.0, BN, symbol);
  }
  static double exitOf(double pnl) { return BN + std::abs(pnl) / 10.0; }
  void trade(double pnl, SymbolId symbol = BTC)
  {
    open(pnl, symbol);
    fill(pnl > 0 ? Side::SELL : Side::BUY, 10.0, exitOf(pnl), symbol);
  }
  // The same in units of 1e-8.
  void tradeUnits(int64_t pnl)
  {
    const Quantity one = Quantity::fromDouble(1.0);
    record(Side::BUY, one, Price::fromRaw(pnl > 0 ? 1 : 1 - pnl));
    record(Side::SELL, one, Price::fromRaw(pnl > 0 ? 1 + pnl : 1));
  }
  void hold(double pnl, SymbolId symbol = BTC)
  {
    open(pnl, symbol);
    result.markPrice(symbol, exitOf(pnl));
  }
  void funding(double amount)
  {
    FundingPayment p;
    p.timestampNs = UnixNanos::fromRaw(++now);
    p.symbol = BTC;
    p.amount = amount;
    result.recordFunding(p);
  }
  void cover(double amount) { result.recordCoveredLoss(Volume::fromDouble(amount)); }
};

struct Money
{
  double pnl{0.0};
  double fees{0.0};
  double funding{0.0};
  double finalCapital{0.0};
  double grossProfit{0.0};
  double grossLoss{0.0};
  double drawdown{0.0};
  double unrealized{0.0};
  double finalEquity{0.0};
  double covered{0.0};
};

void expectMoney(const BacktestStats& s, const Money& want)
{
  EXPECT_EQ(s.totalPnl, want.pnl);
  EXPECT_EQ(s.totalFees, want.fees);
  EXPECT_EQ(s.totalFunding, want.funding);
  EXPECT_EQ(s.finalCapital, want.finalCapital);
  EXPECT_EQ(s.grossProfit, want.grossProfit);
  EXPECT_EQ(s.grossLoss, want.grossLoss);
  EXPECT_EQ(s.maxDrawdown, want.drawdown);
  EXPECT_EQ(s.unrealizedPnl, want.unrealized);
  EXPECT_EQ(s.finalEquity, want.finalEquity);
  EXPECT_EQ(s.coveredLoss, want.covered);
}

std::string lower(std::string text)
{
  for (char& c : text)
  {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}

// Runs `steps` and returns the text of the error, "" without one.
template <typename Error>
std::string errorOf(const std::function<void()>& steps)
{
  try
  {
    steps();
  }
  catch (const Error& e)
  {
    return std::string("error: ") + e.what();
  }
  return "";
}

std::string overflowOf(const std::function<void()>& steps)
{
  return errorOf<std::overflow_error>(steps);
}

void expectNamed(const std::string& text, const std::vector<std::string>& words,
                 const std::vector<std::string>& others = {})
{
  ASSERT_NE(text, "") << "no error of the expected type";
  for (const auto& word : words)
  {
    EXPECT_NE(lower(text).find(word), std::string::npos) << word << " in: " << text;
  }
  for (const auto& word : others)
  {
    EXPECT_EQ(lower(text).find(word), std::string::npos) << word << " in: " << text;
  }
}

// One number and what the books hold when it is just inside the range. `past`
// and `inside` are the values of x.
struct Case
{
  const char* name;
  std::vector<std::string> words;   // the text has all of them
  std::vector<std::string> others;  // and none of these
  double past;
  double inside;
  std::function<BacktestConfig(double x)> config;
  std::function<void(Books& b, double x)> steps;
  Money expected;
  // The steps can be recorded, it is computeStats() that refuses.
  bool inStats{false};
};

BacktestConfig plain(double) { return fixedFee(100'000.0); }

std::function<BacktestConfig(double)> capital(double amount)
{
  return [amount](double)
  { return fixedFee(amount); };
}

const std::vector<Case>& cases()
{
  static const std::vector<Case> all = {
      // The value of a fill. One that opens or adds is the value of a position too.
      {"a fill that opens a long", {"value"}, {}, 100.0, 92.0, plain, [](Books& b, double x)
       {
         b.buy(x, BN);
         b.result.markPrice(BTC, 1.5 * BN);
       },
       {.finalCapital = 100'000.0, .unrealized = 46'000'000'000.0, .finalEquity = 46'000'100'000.0}},
      {"a fill that opens a short", {"value"}, {}, 100.0, 92.0, plain, [](Books& b, double x)
       {
         b.sell(x, BN);
         b.result.markPrice(BTC, 1.5 * BN);
       },
       {.finalCapital = 100'000.0, .unrealized = -46'000'000'000.0, .finalEquity = -45'999'900'000.0}},
      {"a fill that adds", {"value"}, {}, 100.0, 91.5, plain, [](Books& b, double x)
       {
         b.buy(0.5, BN);
         b.buy(x, BN);
       },
       {.finalCapital = 100'000.0, .finalEquity = 100'000.0}},
      {"a fill that closes, with a fee rate", {"value", "fill"}, {}, 2.5 * BN, 2.3 * BN, [](double)
       { return rateFee(100'000.0, 1.0 / 1024.0); },
       [](Books& b, double x)
       {
         b.buy(40.0, BN);
         b.sell(40.0, x);
       },
       {.pnl = 52'000'000'000.0,
        .fees = 128'906'250.0,  // 4e10 / 1024 + 9.2e10 / 1024
        .finalCapital = 51'871'193'750.0,
        .grossProfit = 52'000'000'000.0,
        .finalEquity = 51'871'193'750.0}},
      {"a fill that closes, with a fee ladder", {"value", "fill"}, {}, 2.5 * BN, 2.3 * BN, [](double)
       { return rateFee(100'000.0, 0.0); },
       [](Books& b, double x)
       {
         b.result.setFeeSchedule(ladder(10.0));
         b.buy(40.0, BN);
         b.sell(40.0, x);
       },
       {.pnl = 52'000'000'000.0, .fees = 132'000'000.0, .finalCapital = 51'868'100'000.0, .grossProfit = 52'000'000'000.0, .finalEquity = 51'868'100'000.0}},
      // The value and the size of a position.
      {"the value of a long", {"value", "position"}, {}, 50.0, 42.0, plain, [](Books& b, double x)
       {
         b.buy(50.0, BN);
         b.buy(x, BN);
         b.result.markPrice(BTC, BN + 1.0);
       },
       {.finalCapital = 100'000.0, .unrealized = 92.0, .finalEquity = 100'092.0}},
      {"the value of a short", {"value", "position"}, {}, 50.0, 42.0, plain, [](Books& b, double x)
       {
         b.sell(90.0, BN);
         b.buy(40.0, BN);
         b.sell(x, BN);
         b.result.markPrice(BTC, BN + 1.0);
       },
       {.finalCapital = 100'000.0, .unrealized = -92.0, .finalEquity = 99'908.0}},
      {"the size of a long", {"size", "position"}, {"value"}, 50 * BN, 42 * BN, plain, [](Books& b, double x)
       {
         b.buy(50 * BN, 0.01);
         b.buy(x, 0.01);
         b.result.markPrice(BTC, 0.02);
       },
       {.finalCapital = 100'000.0, .unrealized = 920'000'000.0, .finalEquity = 920'100'000.0}},
      {"the size of a short", {"size", "position"}, {"value"}, 50 * BN, 42 * BN, plain, [](Books& b, double x)
       {
         b.sell(50 * BN, 0.01);
         b.sell(x, 0.01);
         b.result.markPrice(BTC, 0.02);
       },
       {.finalCapital = 100'000.0, .unrealized = -920'000'000.0, .finalEquity = -919'900'000.0}},
      // Fees.
      {"a fee from a rate", {"fee"}, {"total"}, 2.0, 1.75, [](double x)
       { return rateFee(100'000.0, x); },
       [](Books& b, double)
       { b.buy(50.0, BN); },
       {.fees = 87'500'000'000.0, .finalCapital = -87'499'900'000.0, .finalEquity = -87'499'900'000.0}},
      {"a rebate from a rate", {"fee"}, {"total"}, -2.0, -1.75, [](double x)
       {
         BacktestConfig config = rateFee(100'000.0, 0.0);
         config.takerFeeRate = x;
         return config; },
       [](Books& b, double)
       { b.sell(50.0, BN); },
       {.fees = -87'500'000'000.0, .finalCapital = 87'500'100'000.0, .finalEquity = 87'500'100'000.0}},
      {"a fee from a ladder", {"fee"}, {"total"}, 20'000.0, 17'500.0, [](double)
       { return rateFee(100'000.0, 0.0); },
       [](Books& b, double x)
       {
         b.result.setFeeSchedule(ladder(x));
         b.buy(50.0, BN);
       },
       {.fees = 87'500'000'000.0, .finalCapital = -87'499'900'000.0, .finalEquity = -87'499'900'000.0}},
      {"a fixed fee", {"fee"}, {"total"}, 100 * BN, 90 * BN, [](double x)
       { return fixedFee(100'000.0, x); },
       [](Books& b, double)
       { b.buy(1.0, 100.0); },
       {.fees = 90'000'000'000.0, .finalCapital = -89'999'900'000.0, .finalEquity = -89'999'900'000.0}},
      {"a fixed rebate", {"fee"}, {"total"}, -100 * BN, -90 * BN, [](double x)
       { return fixedFee(100'000.0, x); },
       [](Books& b, double)
       { b.buy(1.0, 100.0); },
       {.fees = -90'000'000'000.0, .finalCapital = 90'000'100'000.0, .finalEquity = 90'000'100'000.0}},
      {"the total of the fees", {"total", "fee"}, {}, 50 * BN, 46 * BN, [](double x)
       { return fixedFee(100'000.0, x); },
       [](Books& b, double)
       {
         b.buy(1.0, 100.0, BTC);
         b.buy(1.0, 100.0, ETH);
       },
       {.fees = 92'000'000'000.0, .finalCapital = -91'999'900'000.0, .finalEquity = -91'999'900'000.0}},
      {"the total of the rebates", {"total", "fee"}, {}, -50 * BN, -46 * BN, [](double x)
       { return fixedFee(100'000.0, x); },
       [](Books& b, double)
       {
         b.buy(1.0, 100.0, BTC);
         b.sell(1.0, 100.0, SOL);
       },
       {.fees = -92'000'000'000.0, .finalCapital = 92'000'100'000.0, .finalEquity = 92'000'100'000.0}},
      {"the fee of a trade, a long", {"the fee of a trade"}, {}, 50.0, 46.0, [](double)
       { return rebateRate(1.0); },
       [](Books& b, double x)
       {
         b.buy(x, BN);
         b.make(Side::BUY, x, BN, ETH);
         b.sell(x, BN);
       },
       {.fees = 46'000'000'000.0, .finalCapital = -46'000'000'000.0, .drawdown = 92'000'000'000.0, .finalEquity = -46'000'000'000.0}},
      {"the fee of a trade, a short", {"the fee of a trade"}, {}, 50.0, 46.0, [](double)
       { return rebateRate(1.0); },
       [](Books& b, double x)
       {
         b.sell(x, BN);
         b.make(Side::SELL, x, BN, ETH);
         b.buy(x, BN);
       },
       {.fees = 46'000'000'000.0, .finalCapital = -46'000'000'000.0, .drawdown = 92'000'000'000.0, .finalEquity = -46'000'000'000.0}},
      {"the fees of a long", {"the fees of a position"}, {}, 40.0, 30.5, [](double)
       { return rebateRate(1.5); },
       [](Books& b, double x)
       {
         b.buy(x, BN);
         b.make(Side::BUY, x, BN, ETH);
         b.buy(x, BN);
       },
       {.fees = 45'750'000'000.0, .finalCapital = -45'750'000'000.0, .finalEquity = -45'750'000'000.0}},
      {"the fees of a short", {"the fees of a position"}, {}, 40.0, 30.5, [](double)
       { return rebateRate(1.5); },
       [](Books& b, double x)
       {
         b.sell(x, BN);
         b.make(Side::SELL, x, BN, ETH);
         b.sell(x, BN);
       },
       {.fees = 45'750'000'000.0, .finalCapital = -45'750'000'000.0, .finalEquity = -45'750'000'000.0}},
      // PnL. With a fixed fee the value of a fill that closes does not count:
      // here it is 1.4e11 and 1.68e11.
      {"the PnL of a long", {"pnl"}, {"total"}, 3.0 * BN, 2.8 * BN, plain, [](Books& b, double x)
       {
         b.buy(50.0, BN);
         b.sell(50.0, x);
       },
       {.pnl = 90'000'000'000.0, .finalCapital = 90'000'100'000.0, .grossProfit = 90'000'000'000.0, .finalEquity = 90'000'100'000.0}},
      {"the PnL of a short", {"pnl"}, {"total"}, 2.25 * BN, 2.1 * BN, plain, [](Books& b, double x)
       {
         b.sell(80.0, BN);
         b.buy(80.0, x);
       },
       {.pnl = -88'000'000'000.0, .finalCapital = -87'999'900'000.0, .grossLoss = 88'000'000'000.0, .drawdown = 88'000'000'000.0, .finalEquity = -87'999'900'000.0}},
      {"the total PnL, a gain", {"total", "pnl"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.trade(x);
         b.funding(-60 * BN);
         b.trade(x);
       },
       {.pnl = 92'000'000'000.0, .funding = -60'000'000'000.0, .finalCapital = 32'000'100'000.0, .grossProfit = 92'000'000'000.0, .drawdown = 14'000'000'000.0, .finalEquity = 32'000'100'000.0}},
      {"the total PnL, a loss", {"total", "pnl"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.trade(-x);
         b.funding(60 * BN);
         b.trade(-x, SOL);
       },
       {.pnl = -92'000'000'000.0, .funding = 60'000'000'000.0, .finalCapital = -31'999'900'000.0, .grossLoss = 92'000'000'000.0, .drawdown = 46'000'000'000.0, .finalEquity = -31'999'900'000.0}},
      // The equity and the drawdown.
      {"the equity, by a gain", {"equity"}, {"final"}, 5 * BN, 2 * BN, capital(90 * BN), [](Books& b, double x)
       { b.trade(x); },
       {.pnl = 2'000'000'000.0, .finalCapital = 92'000'000'000.0, .grossProfit = 2'000'000'000.0, .finalEquity = 92'000'000'000.0}},
      {"the equity, by a loss", {"equity"}, {"final"}, 5 * BN, 2 * BN, capital(-90 * BN), [](Books& b, double x)
       { b.trade(-x); },
       {.pnl = -2'000'000'000.0, .finalCapital = -92'000'000'000.0, .grossLoss = 2'000'000'000.0, .drawdown = 2'000'000'000.0, .finalEquity = -92'000'000'000.0}},
      {"the equity, by funding", {"equity"}, {"final"}, 5 * BN, 2 * BN, capital(90 * BN), [](Books& b, double x)
       { b.funding(x); },
       {.funding = 2'000'000'000.0, .finalCapital = 92'000'000'000.0, .finalEquity = 92'000'000'000.0}},
      {"the equity, by funding paid", {"equity"}, {"final"}, 5 * BN, 2 * BN, capital(-90 * BN), [](Books& b, double x)
       { b.funding(-x); },
       {.funding = -2'000'000'000.0, .finalCapital = -92'000'000'000.0, .finalEquity = -92'000'000'000.0}},
      {"the equity, by a covered loss", {"equity"}, {"final"}, 5 * BN, 2 * BN, capital(90 * BN), [](Books& b, double x)
       { b.cover(x); },
       {.finalCapital = 92'000'000'000.0, .finalEquity = 92'000'000'000.0, .covered = 2'000'000'000.0}},
      {"the equity, by fees", {"equity"}, {"final"}, 2 * BN, 1 * BN, [](double x)
       { return fixedFee(-90 * BN, x); },
       [](Books& b, double)
       {
         b.buy(1.0, 100.0);
         b.sell(1.0, 100.0);
       },
       {.fees = 2'000'000'000.0, .finalCapital = -92'000'000'000.0, .drawdown = 2'000'000'000.0, .finalEquity = -92'000'000'000.0}},
      {"the equity, by rebates", {"equity"}, {"final"}, -2 * BN, -1 * BN, [](double x)
       { return fixedFee(90 * BN, x); },
       [](Books& b, double)
       {
         b.buy(1.0, 100.0);
         b.sell(1.0, 100.0);
       },
       {.fees = -2'000'000'000.0, .finalCapital = 92'000'000'000.0, .finalEquity = 92'000'000'000.0}},
      {"the drawdown", {"drawdown"}, {}, 60 * BN, 52 * BN, capital(50 * BN), [](Books& b, double x)
       {
         b.funding(-40 * BN);
         b.trade(-x);
       },
       {.pnl = -52'000'000'000.0, .funding = -40'000'000'000.0, .finalCapital = -42'000'000'000.0, .grossLoss = 52'000'000'000.0, .drawdown = 92'000'000'000.0, .finalEquity = -42'000'000'000.0}},
      // Funding.
      {"a funding payment received", {"funding", "payment"}, {"total"}, 100 * BN, 90 * BN, plain, [](Books& b, double x)
       { b.funding(x); },
       {.funding = 90'000'000'000.0, .finalCapital = 90'000'100'000.0, .finalEquity = 90'000'100'000.0}},
      {"a funding payment paid", {"funding", "payment"}, {"total"}, -100 * BN, -90 * BN, plain, [](Books& b, double x)
       { b.funding(x); },
       {.funding = -90'000'000'000.0, .finalCapital = -89'999'900'000.0, .finalEquity = -89'999'900'000.0}},
      {"the total of the funding received", {"total", "funding"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.funding(x);
         b.trade(-60 * BN);
         b.funding(x);
       },
       {.pnl = -60'000'000'000.0, .funding = 92'000'000'000.0, .finalCapital = 32'000'100'000.0, .grossLoss = 60'000'000'000.0, .drawdown = 14'000'000'000.0, .finalEquity = 32'000'100'000.0}},
      {"the total of the funding paid", {"total", "funding"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.funding(-x);
         b.trade(60 * BN);
         b.funding(-x);
       },
       {.pnl = 60'000'000'000.0, .funding = -92'000'000'000.0, .finalCapital = -31'999'900'000.0, .grossProfit = 60'000'000'000.0, .finalEquity = -31'999'900'000.0}},
      {"the covered loss", {"the covered loss"}, {}, 50 * BN, 46 * BN, capital(0.0), [](Books& b, double x)
       {
         b.cover(x);
         b.funding(-x);
         b.cover(x);
       },
       {.funding = -46'000'000'000.0, .finalCapital = 46'000'000'000.0, .finalEquity = 46'000'000'000.0, .covered = 92'000'000'000.0}},
      // What computeStats() adds up.
      {"the gross profit", {"gross profit"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.trade(x);
         b.trade(-x);
         b.trade(x);
       },
       {.pnl = 46'000'000'000.0, .finalCapital = 46'000'100'000.0, .grossProfit = 92'000'000'000.0, .grossLoss = 46'000'000'000.0, .drawdown = 46'000'000'000.0, .finalEquity = 46'000'100'000.0},
       true},
      {"the gross loss", {"gross loss"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.trade(-x);
         b.trade(x);
         b.trade(-x);
       },
       {.pnl = -46'000'000'000.0, .finalCapital = -45'999'900'000.0, .grossProfit = 46'000'000'000.0, .grossLoss = 92'000'000'000.0, .drawdown = 46'000'000'000.0, .finalEquity = -45'999'900'000.0},
       true},
      {"the unrealized PnL of a long", {"pnl"}, {"total pnl"}, 100 * BN, 90 * BN, plain, [](Books& b, double x)
       { b.hold(x); },
       {.finalCapital = 100'000.0, .unrealized = 90'000'000'000.0, .finalEquity = 90'000'100'000.0},
       true},
      {"the unrealized PnL of a short", {"pnl"}, {"total pnl"}, 100 * BN, 90 * BN, plain, [](Books& b, double x)
       { b.hold(-x); },
       {.finalCapital = 100'000.0, .unrealized = -90'000'000'000.0, .finalEquity = -89'999'900'000.0},
       true},
      {"the unrealized PnL of two longs", {"unrealized pnl"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.hold(x, BTC);
         b.hold(x, SOL);
       },
       {.finalCapital = 100'000.0, .unrealized = 92'000'000'000.0, .finalEquity = 92'000'100'000.0},
       true},
      {"the unrealized PnL of two shorts", {"unrealized pnl"}, {}, 50 * BN, 46 * BN, plain, [](Books& b, double x)
       {
         b.hold(-x, BTC);
         b.hold(-x, ETH);
       },
       {.finalCapital = 100'000.0, .unrealized = -92'000'000'000.0, .finalEquity = -91'999'900'000.0},
       true},
      {"the final equity, up", {"final equity"}, {}, 5 * BN, 2 * BN, capital(90 * BN), [](Books& b, double x)
       { b.hold(x); },
       {.finalCapital = 90'000'000'000.0, .unrealized = 2'000'000'000.0, .finalEquity = 92'000'000'000.0},
       true},
      {"the final equity, down", {"final equity"}, {}, 35 * BN, 32 * BN, plain, [](Books& b, double x)
       {
         b.trade(-60 * BN);
         b.hold(-x, ETH);
       },
       {.pnl = -60'000'000'000.0, .finalCapital = -59'999'900'000.0, .grossLoss = 60'000'000'000.0, .drawdown = 60'000'000'000.0, .unrealized = -32'000'000'000.0, .finalEquity = -91'999'900'000.0},
       true},
      {"the balance, by a rebate", {"the balance"}, {}, -45 * BN, -42 * BN, [](double x)
       { return fixedFee(50 * BN, x); },
       [](Books& b, double)
       { b.buy(1.0, 100.0); },
       {.fees = -42'000'000'000.0, .finalCapital = 92'000'000'000.0, .finalEquity = 92'000'000'000.0},
       true},
      {"the balance, by a fee and not the final equity", {"the balance"}, {}, 45 * BN, 42 * BN, [](double x)
       { return fixedFee(-50 * BN, x); },
       [](Books& b, double)
       { b.hold(5 * BN); },
       {.fees = 42'000'000'000.0, .finalCapital = -92'000'000'000.0, .unrealized = 5'000'000'000.0, .finalEquity = -87'000'000'000.0},
       true},
      {"the balance, with funding", {"the balance"}, {}, -40 * BN, -37 * BN, [](double x)
       { return fixedFee(50 * BN, x); },
       [](Books& b, double)
       {
         b.funding(5 * BN);
         b.hold(-5 * BN);
       },
       {.fees = -37'000'000'000.0, .funding = 5'000'000'000.0, .finalCapital = 92'000'000'000.0, .unrealized = -5'000'000'000.0, .finalEquity = 87'000'000'000.0},
       true},
      {"the balance, with a covered loss", {"the balance"}, {}, -40 * BN, -37 * BN, [](double x)
       { return fixedFee(50 * BN, x); },
       [](Books& b, double)
       {
         b.cover(5 * BN);
         b.hold(-5 * BN);
       },
       {.fees = -37'000'000'000.0, .finalCapital = 92'000'000'000.0, .unrealized = -5'000'000'000.0, .finalEquity = 87'000'000'000.0, .covered = 5'000'000'000.0},
       true},
      {"the net PnL, by a gain and rebates", {"the net pnl"}, {"trade"}, 20 * BN, 12 * BN, [](double)
       { return fixedFee(-90 * BN, -20 * BN); },
       [](Books& b, double x)
       {
         b.trade(x);
         b.buy(1.0, 100.0, ETH);
         b.buy(1.0, 100.0, SOL);
       },
       {.pnl = 12'000'000'000.0, .fees = -80'000'000'000.0, .finalCapital = 2'000'000'000.0, .grossProfit = 12'000'000'000.0, .finalEquity = 2'000'000'000.0},
       true},
      {"the net PnL, by a loss and fees", {"the net pnl"}, {"trade"}, 20 * BN, 12 * BN, [](double)
       { return fixedFee(90 * BN, 20 * BN); },
       [](Books& b, double x)
       {
         b.trade(-x);
         b.buy(1.0, 100.0, ETH);
         b.buy(1.0, 100.0, SOL);
       },
       {.pnl = -12'000'000'000.0, .fees = 80'000'000'000.0, .finalCapital = -2'000'000'000.0, .grossLoss = 12'000'000'000.0, .drawdown = 52'000'000'000.0, .finalEquity = -2'000'000'000.0},
       true},
      {"the net PnL, by a gain and funding", {"the net pnl"}, {"trade"}, 90 * BN, 46 * BN, capital(-90 * BN), [](Books& b, double x)
       {
         b.trade(x);
         b.funding(x);
       },
       {.pnl = 46'000'000'000.0, .funding = 46'000'000'000.0, .finalCapital = 2'000'000'000.0, .grossProfit = 46'000'000'000.0, .finalEquity = 2'000'000'000.0},
       true},
      {"the net PnL, by a loss and funding", {"the net pnl"}, {"trade"}, 90 * BN, 46 * BN, capital(90 * BN), [](Books& b, double x)
       {
         b.trade(-x);
         b.funding(-x);
       },
       {.pnl = -46'000'000'000.0, .funding = -46'000'000'000.0, .finalCapital = -2'000'000'000.0, .grossLoss = 46'000'000'000.0, .drawdown = 46'000'000'000.0, .finalEquity = -2'000'000'000.0},
       true},
      {"the net PnL, by a gain and a covered loss", {"the net pnl"}, {"trade"}, 50 * BN, 46 * BN, capital(-90 * BN), [](Books& b, double x)
       {
         b.trade(x);
         b.cover(x);
       },
       {.pnl = 46'000'000'000.0, .finalCapital = 2'000'000'000.0, .grossProfit = 46'000'000'000.0, .finalEquity = 2'000'000'000.0, .covered = 46'000'000'000.0},
       true},
  };
  return all;
}
}  // namespace

TEST(BacktestAmountBounds, ANumberPastTheRangeIsNamed)
{
  for (const Case& c : cases())
  {
    SCOPED_TRACE(c.name);
    Books books(c.config(c.past));
    std::string text = overflowOf([&]
                                  { c.steps(books, c.past); });
    if (c.inStats)
    {
      EXPECT_EQ(text, "") << "refused while it was recorded";
      text = overflowOf([&]
                        { books.result.computeStats(); });
    }
    expectNamed(text, c.words, c.others);
  }
}

TEST(BacktestAmountBounds, NumbersJustInsideAreExact)
{
  for (const Case& c : cases())
  {
    SCOPED_TRACE(c.name);
    Books books(c.config(c.inside));
    c.steps(books, c.inside);
    const BacktestStats stats = books.result.computeStats();
    expectMoney(stats, c.expected);
    EXPECT_EQ(stats.netPnl, c.expected.finalCapital - c.config(c.inside).initialCapital);
  }
}

TEST(BacktestAmountBounds, TheInitialCapital)
{
  for (const double size : {std::nextafter(92'233'720'368.0, 1e11), 92'233'720'369.0, 1e11, 1e12, 1e300, std::numeric_limits<double>::infinity()})
  {
    for (const double amount : {size, -size})
    {
      SCOPED_TRACE(amount);
      expectNamed(overflowOf([&]
                             { BacktestResult result(fixedFee(amount)); }),
                  {"initial capital"});
    }
  }
  for (const double size : {92'233'720'368.0, 90'000'000'000.25, 1.0, 0.0})
  {
    for (const double amount : {size, -size})
    {
      SCOPED_TRACE(amount);
      const auto stats = Books(fixedFee(amount)).result.computeStats();
      EXPECT_EQ(stats.initialCapital, amount);
      EXPECT_EQ(stats.finalCapital, amount);
      EXPECT_EQ(stats.finalEquity, amount);
    }
  }
}

TEST(BacktestAmountBounds, APositionIsReadableAtTheEndOfTheRange)
{
  Books books(fixedFee(100'000.0));
  books.buy(40.0, 1.0 * BN);
  books.buy(50.0, 1.04 * BN);
  books.result.markPrice(BTC, 1.0 * BN);
  const auto open = books.result.openPositions();
  ASSERT_EQ(open.size(), 1u);
  EXPECT_EQ(open[0].quantity, Quantity::fromDouble(90.0));
  EXPECT_EQ(open[0].entryPrice, Price::fromRaw(102'222'222'222'222'222));  // 9.2e10 / 90
  EXPECT_EQ(open[0].unrealizedPnl, Volume::fromDouble(-2.0 * BN));

  // Two gains that do not fit together do one by one.
  Books two(fixedFee(100'000.0));
  two.hold(50 * BN, BTC);
  two.hold(50 * BN, ETH);
  EXPECT_EQ(two.result.openPositions().size(), 2u);

  two.result.markPrice(ETH, 20 * BN);
  expectNamed(overflowOf([&]
                         { two.result.openPositions(); }),
              {"pnl"});
}

// What does not fit is refused as it comes in, and nothing of it is kept.
TEST(BacktestAmountBounds, AnInputPastTheRangeChangesNothing)
{
  const Price tiny = Price::fromRaw(1);
  struct Input
  {
    const char* name;
    const char* words;
    bool signedNumber;
    bool isFill;
    std::function<void(Books&, int64_t raw)> give;
  };
  const Input inputs[] = {
      {"the price of a buy", "the price of a fill", true, true, [](Books& b, int64_t raw)
       { b.record(Side::BUY, Quantity::fromRaw(1), Price::fromRaw(raw), ETH); }},
      {"the price of a sell", "the price of a fill", true, true, [](Books& b, int64_t raw)
       { b.record(Side::SELL, Quantity::fromRaw(1), Price::fromRaw(raw), ETH); }},
      {"the size of a buy", "the size of a fill", false, true, [&](Books& b, int64_t raw)
       { b.record(Side::BUY, Quantity::fromRaw(raw), tiny, ETH); }},
      {"the size of a sell", "the size of a fill", false, true, [&](Books& b, int64_t raw)
       { b.record(Side::SELL, Quantity::fromRaw(raw), tiny, ETH); }},
      {"the size of a sell that turns a long", "the size of a fill", false, true, [&](Books& b, int64_t raw)
       { b.record(Side::SELL, Quantity::fromRaw(raw), tiny, BTC); }},
      {"the size of a buy that turns a short", "the size of a fill", false, true, [&](Books& b, int64_t raw)
       { b.record(Side::BUY, Quantity::fromRaw(raw), tiny, SOL); }},
      {"a mark price", "a mark price", true, false, [](Books& b, int64_t raw)
       { b.result.markPrice(BTC, Price::fromRaw(raw)); }},
  };
  // The ends of int64 are what a number past them is clamped to.
  ASSERT_EQ(Price::fromDouble(1e11).raw(), std::numeric_limits<int64_t>::max());
  ASSERT_EQ(Quantity::fromDouble(-1e11).raw(), std::numeric_limits<int64_t>::min());
  const int64_t bad[] = {kLastUnit + 1, -kLastUnit - 1, std::numeric_limits<int64_t>::max(),
                         std::numeric_limits<int64_t>::min()};

  const auto start = []
  {
    Books b(fixedFee(1'000.0, 1.0));
    b.buy(0.5, 1.0, BTC);
    b.sell(0.5, 1.0, SOL);
    b.result.markPrice(BTC, 2.0);
    return b;
  };
  const auto expectAsStarted = [](const BacktestResult& result)
  {
    EXPECT_EQ(result.fills().size(), 2u);
    EXPECT_TRUE(result.trades().empty());
    const auto open = result.openPositions();
    ASSERT_EQ(open.size(), 2u);
    for (const OpenPosition& p : open)
    {
      EXPECT_EQ(p.side, p.symbol == BTC ? Side::BUY : Side::SELL);
      EXPECT_EQ(p.quantity, Quantity::fromDouble(0.5));
      EXPECT_EQ(p.markPrice, Price::fromDouble(p.symbol == BTC ? 2.0 : 1.0));
    }
    expectMoney(result.computeStats(),
                {.fees = 2.0, .finalCapital = 998.0, .unrealized = 0.5, .finalEquity = 998.5});
  };
  for (const Input& input : inputs)
  {
    for (const int64_t raw : {kLastUnit, -kLastUnit})
    {
      if (raw < 0 && !input.signedNumber)
      {
        continue;
      }
      SCOPED_TRACE(std::string(input.name) + ", taken " + std::to_string(raw));
      Books b = start();
      EXPECT_EQ(overflowOf([&]
                           { input.give(b, raw); }),
                "");
      EXPECT_EQ(b.result.fills().size(), input.isFill ? 3u : 2u);
      if (!input.isFill && raw > 0)
      {
        EXPECT_EQ(b.result.openPositions().at(0).markPrice.raw(), raw);
      }
      else if (!input.isFill)
      {
        // The entry is above zero, so the way down to this mark is too long.
        expectNamed(overflowOf([&]
                               { b.result.openPositions(); }),
                    {"the price move of a position"});
      }
    }
    for (const int64_t raw : bad)
    {
      SCOPED_TRACE(std::string(input.name) + ", refused " + std::to_string(raw));
      Books b = start();
      expectNamed(overflowOf([&]
                             { input.give(b, raw); }),
                  {input.words});
      EXPECT_EQ(overflowOf([&]
                           { expectAsStarted(b.result); }),
                "");
    }
  }
}

namespace
{
// A way in for a number that is not finite.
struct WayIn
{
  const char* name;
  std::string words;
  std::function<BacktestConfig(double x)> config;
  std::function<void(Books& b, double x)> give;
};

const std::vector<WayIn>& waysIn()
{
  static const auto taker = [](Books& b, double)
  { b.buy(4.0, 256.0); };
  static const auto maker = [](Books& b, double)
  { b.make(Side::BUY, 4.0, 256.0, BTC); };
  const auto free = [](double)
  { return rateFee(0.0, 0.0); };
  static const std::vector<WayIn> all = {
      {"the initial capital", "the initial capital", [](double x)
       { return fixedFee(x); },
       [](Books&, double) {}},
      {"the flat rate, a taker", "a fee", [](double x)
       { return rateFee(0.0, x); },
       taker},
      {"the flat rate, a maker", "a fee", [](double x)
       { return rateFee(0.0, x); },
       maker},
      {"the flat rate of the side without its own", "a fee", [](double x)
       { return sideRate(true, kRate, x); },
       taker},
      {"the maker rate", "a fee", [](double x)
       { return sideRate(true, x, kRate); },
       maker},
      {"the taker rate", "a fee", [](double x)
       { return sideRate(false, x, kRate); },
       taker},
      {"the taker rate, a close", "a fee", [](double x)
       { return sideRate(false, x, 0.0); },
       [](Books& b, double x)
       {
         maker(b, x);
         b.sell(4.0, 256.0);
       }},
      {"the fixed fee", "a fee", [](double x)
       { return fixedFee(0.0, x); },
       taker},
      {"the maker rate of a ladder", "a fee", free, [](Books& b, double x)
       {
         b.result.setFeeSchedule(ladder({{0.0, x, 1.0}}));
         maker(b, x);
       }},
      {"the taker rate of a ladder", "a fee", free, [](Books& b, double x)
       {
         b.result.setFeeSchedule(ladder({{0.0, 1.0, x}}));
         taker(b, x);
       }},
      {"the second tier of a ladder", "a fee", free, [](Books& b, double x)
       {
         b.result.setFeeSchedule(ladder({{0.0, 1.0, 1.0}, {1'000.0, x, x}}));
         taker(b, x);
         taker(b, x);
       }},
      {"a funding payment", "a funding payment", plain, [](Books& b, double x)
       { b.funding(x); }},
      {"a mark price", "a mark price", plain, [](Books& b, double x)
       {
         taker(b, x);
         b.result.markPrice(BTC, x);
       }},
  };
  return all;
}
}  // namespace

TEST(BacktestAmountBounds, ANaNIsNamedAsNoNumber)
{
  for (const WayIn& way : waysIn())
  {
    SCOPED_TRACE(way.name);
    expectNamed(errorOf<std::invalid_argument>(
                    [&]
                    {
                      Books b(way.config(kNaN));
                      way.give(b, kNaN);
                    }),
                {"backtest: " + way.words + " is not a number"}, {"does not fit"});
  }
}

TEST(BacktestAmountBounds, AnInfinityDoesNotFit)
{
  for (const WayIn& way : waysIn())
  {
    for (const double x : {kInf, -kInf})
    {
      SCOPED_TRACE(std::string(way.name) + ", " + std::to_string(x));
      expectNamed(overflowOf(
                      [&]
                      {
                        Books b(way.config(x));
                        way.give(b, x);
                      }),
                  {"backtest: " + way.words + " does not fit"}, {"not a number"});
    }
  }
}

TEST(BacktestAmountBounds, ARateThatIsNotUsedMayBeNaN)
{
  BacktestConfig sides = rateFee(0.0, kNaN);
  sides.makerFeeRate = kRate;
  sides.takerFeeRate = kRate;
  BacktestConfig fixed = rateFee(0.0, kNaN);
  fixed.makerFeeRate = kNaN;
  fixed.takerFeeRate = kNaN;
  BacktestConfig onLadder = fixed;
  fixed.usePercentageFee = false;
  fixed.fixedFeePerTrade = 1.0;
  BacktestConfig rate = rateFee(0.0, kRate);
  rate.fixedFeePerTrade = kNaN;
  onLadder.fixedFeePerTrade = kNaN;

  constexpr double bps = 1e4 * kRate;
  struct Unused
  {
    const char* name;
    BacktestConfig config;
    std::vector<FeeTier> tiers;
  };
  for (const bool maker : {false, true})
  {
    const Unused all[] = {
        {"the flat rate next to both side rates", sides, {}},
        {"every rate next to a fixed fee", fixed, {}},
        {"a ladder next to a fixed fee", fixed, {{0.0, kNaN, kNaN}}},
        {"a fixed fee next to a rate", rate, {}},
        {"the rate of the other side", sideRate(!maker, kNaN, kRate), {}},
        {"every rate next to a ladder", onLadder, {{0.0, bps, bps}}},
        {"the other side of a ladder", onLadder, {{0.0, maker ? bps : kNaN, maker ? kNaN : bps}}},
        {"a tier that is not reached", onLadder, {{0.0, bps, bps}, {1e6, kNaN, kNaN}}},
    };
    for (const Unused& unused : all)
    {
      SCOPED_TRACE(std::string(unused.name) + (maker ? ", a maker" : ", a taker"));
      EXPECT_EQ(errorOf<std::exception>(
                    [&]
                    {
                      Books b(unused.config);
                      b.result.setFeeSchedule(ladder(unused.tiers));
                      b.fill(Side::BUY, 4.0, 256.0, BTC, maker);
                      b.fill(Side::SELL, 4.0, 256.0, BTC, maker);
                      EXPECT_EQ(b.result.computeStats().totalFees, 2.0);
                    }),
                "");
    }
  }
}

TEST(BacktestAmountBounds, ARefusedFundingPaymentIsNotKept)
{
  for (const double bad : {kNaN, 1e11, -1e11, kInf, -kInf})
  {
    SCOPED_TRACE(bad);
    Books b(fixedFee(1'000.0));
    b.funding(3.0);
    EXPECT_NE(errorOf<std::exception>([&]
                                      { b.funding(bad); }),
              "");
    EXPECT_EQ(b.result.fundingPayments().size(), 1u);
    expectMoney(b.result.computeStats(),
                {.funding = 3.0, .finalCapital = 1'003.0, .finalEquity = 1'003.0});

    b.funding(-5.0);
    EXPECT_EQ(b.result.fundingPayments().size(), 2u);
    EXPECT_EQ(b.result.fundingPayments().back().amount, -5.0);
    b.trade(10.0);
    EXPECT_EQ(b.result.equityCurve().back().equity, 1'008.0);
  }
}

TEST(BacktestAmountBounds, ANaNMarkLeavesTheLastOne)
{
  Books b(fixedFee(1'000.0));
  const auto marks = [&b]
  {
    std::vector<std::pair<SymbolId, double>> all;
    for (const OpenPosition& p : b.result.openPositions())
    {
      all.emplace_back(p.symbol, p.markPrice.toDouble());
    }
    return all;
  };
  using Marks = decltype(marks());
  b.buy(0.5, 1.0, BTC);
  b.result.markPrice(BTC, 2.0);
  b.buy(0.5, 1.0, ETH);
  for (const SymbolId symbol : {BTC, ETH, SOL})
  {
    EXPECT_NE(errorOf<std::invalid_argument>([&]
                                             { b.result.markPrice(symbol, kNaN); }),
              "")
        << symbol;
  }
  EXPECT_EQ(marks(), (Marks{{BTC, 2.0}, {ETH, 1.0}}));

  // Without a mark a position still goes by its last fill.
  for (const SymbolId symbol : {BTC, ETH, SOL})
  {
    b.buy(0.5, 3.0, symbol);
  }
  EXPECT_EQ(marks(), (Marks{{BTC, 2.0}, {ETH, 3.0}, {SOL, 3.0}}));
  b.result.markPrice(ETH, 4.0);
  EXPECT_EQ(marks(), (Marks{{BTC, 2.0}, {ETH, 4.0}, {SOL, 3.0}}));
}

namespace
{
// Opens 1e6 at 90 000 on one side of the book and closes at 95 000 on the
// other: the close of all of it is a fill of 95 billion.
constexpr double kHeld = 1e6;

void openHeld(Books& b, bool isLong, bool closedByMaker)
{
  b.fill(isLong ? Side::BUY : Side::SELL, kHeld, 90'000.0, BTC, !closedByMaker);
}
void closeHeld(Books& b, bool isLong, bool maker, double quantity = kHeld)
{
  b.fill(isLong ? Side::SELL : Side::BUY, quantity, 95'000.0, BTC, maker);
}
std::string tripName(const char* name, bool isLong, bool maker)
{
  return std::string(name) + (isLong ? ", a long" : ", a short") +
         (maker ? " closed by a maker" : " closed by a taker");
}
}  // namespace

TEST(BacktestAmountBounds, ACloseAtARateOfZeroIsTakenAtAnyValue)
{
  constexpr double most = kHeld * 63 / 64;  // still a fill of 93.5 billion
  struct Free
  {
    const char* name;
    BacktestConfig config;
    double openFee;
  };
  for (const bool isLong : {true, false})
  {
    for (const bool maker : {true, false})
    {
      BacktestConfig sides = rateFee(100'000.0, kNaN);
      sides.makerFeeRate = 0.0;
      sides.takerFeeRate = 0.0;
      const Free all[] = {
          {"the flat rate", rateFee(100'000.0, 0.0), 0.0},
          {"the rate of the side", sideRate(maker, 0.0, kRate), 9e10 * kRate},
          {"both side rates, the flat rate is a NaN", sides, 0.0},
      };
      for (const Free& free : all)
      {
        for (const double closed : {kHeld, most})
        {
          SCOPED_TRACE(tripName(free.name, isLong, maker) + ", " + std::to_string(closed));
          const double gain = closed * 5'000.0;
          const double pnl = isLong ? gain : -gain;
          const double unrealized = (isLong ? 5'000.0 : -5'000.0) * (kHeld - closed);
          const double finalCapital = 100'000.0 + pnl - free.openFee;
          EXPECT_EQ(errorOf<std::exception>(
                        [&]
                        {
                          Books b(free.config);
                          b.result.setFeeSchedule(FeeSchedule{});  // without a tier it is no ladder
                          openHeld(b, isLong, maker);
                          closeHeld(b, isLong, maker, closed);
                          expectMoney(b.result.computeStats(),
                                      {.pnl = pnl,
                                       .fees = free.openFee,
                                       .finalCapital = finalCapital,
                                       .grossProfit = isLong ? gain : 0.0,
                                       .grossLoss = isLong ? 0.0 : gain,
                                       .drawdown = isLong ? 0.0 : gain + free.openFee * closed / kHeld,
                                       .unrealized = unrealized,
                                       .finalEquity = finalCapital + unrealized});
                        }),
                    "");
        }
      }
    }
  }
}

TEST(BacktestAmountBounds, ACloseWithARateOrALadderNeedsItsValue)
{
  struct Paid
  {
    const char* name;
    BacktestConfig config;
    bool zeroLadder;
  };
  for (const bool isLong : {true, false})
  {
    for (const bool maker : {true, false})
    {
      const Paid all[] = {
          {"the flat rate", rateFee(100'000.0, kRate), false},
          {"the rate of the side", sideRate(maker, kRate, 0.0), false},
          {"a rebate of the side", sideRate(maker, -kRate, 0.0), false},
          {"a ladder of zero rates", rateFee(100'000.0, 0.0), true},
      };
      for (const Paid& paid : all)
      {
        SCOPED_TRACE(tripName(paid.name, isLong, maker));
        Books b(paid.config);
        if (paid.zeroLadder)
        {
          b.result.setFeeSchedule(ladder(0.0));
        }
        EXPECT_EQ(overflowOf([&]
                             { openHeld(b, isLong, maker); }),
                  "");
        expectNamed(overflowOf([&]
                               { closeHeld(b, isLong, maker); }),
                    {"backtest: the value of a fill does not fit"});
      }
    }
  }
}

TEST(BacktestAmountBounds, AtARateOfZeroAnOpeningFillIsThePosition)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const bool maker : {true, false})
    {
      for (const bool adds : {false, true})
      {
        SCOPED_TRACE(std::string(side == Side::BUY ? "a buy" : "a sell") +
                     (maker ? " by a maker" : " by a taker") + (adds ? " that adds" : ""));
        Books b(sideRate(maker, 0.0, kRate));
        if (adds)
        {
          b.fill(side, 1.0, 95'000.0, BTC, maker);
        }
        expectNamed(overflowOf([&]
                               { b.fill(side, kHeld, 95'000.0, BTC, maker); }),
                    {"backtest: the value of a position does not fit"});
      }
    }
  }
}

// Each of the two values has to fit, also when one is below zero and the sum of
// both is small.
TEST(BacktestAmountBounds, AValueBelowZeroDoesNotMakeUpForOnePastTheRange)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "a long" : "a short");
    const auto add = [side](double quantity)
    {
      Books b(fixedFee(0.0));
      b.fill(side, 40.0, -BN);
      b.fill(side, quantity, BN);
      return b.result.openPositions().at(0).entryPrice;
    };
    EXPECT_EQ(add(60.0), Price::fromDouble(0.2 * BN));  // (6e10 - 4e10) / 100
    expectNamed(overflowOf([&]
                           { add(100.0); }),
                {"the value of a position"});

    // A turn leaves 100 at a billion.
    expectNamed(overflowOf(
                    [side]
                    {
                      Books b(fixedFee(0.0));
                      b.fill(side == Side::BUY ? Side::SELL : Side::BUY, 1.0, BN);
                      b.fill(side, 101.0, BN);
                      b.fill(side, 40.0, -BN);
                    }),
                {"the value of a position"});
  }
}

// From a price below zero to one above it: both fit, the way between them may
// not. The size is a half, so the PnL of the longest way is half the range.
TEST(BacktestAmountBounds, ThePriceMoveOfAPosition)
{
  constexpr int64_t half = kLastUnit / 2;
  constexpr int64_t ninety = 90 * 1'000'000'000LL * Price::Scale;
  struct Move
  {
    int64_t entry;
    int64_t exit;
    bool fits;
  };
  const Move moves[] = {{-half, half, true}, {-half, half + 1, false}, {-ninety, ninety, false}};
  const Quantity size = Quantity::fromDouble(0.5);
  for (const Move& move : moves)
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      for (const int up : {1, -1})
      {
        for (const bool closed : {true, false})
        {
          SCOPED_TRACE(std::string(side == Side::BUY ? "long" : "short") + ", from " +
                       std::to_string(up * move.entry) + " to " + std::to_string(up * move.exit) +
                       (closed ? ", closed" : ", open"));
          const Price exit = Price::fromRaw(up * move.exit);
          Books b(fixedFee(0.0));
          b.record(side, size, Price::fromRaw(up * move.entry));
          int64_t pnl = 0;
          const std::string text = overflowOf(
              [&]
              {
                if (closed)
                {
                  b.record(side == Side::BUY ? Side::SELL : Side::BUY, size, exit);
                  pnl = b.result.trades().at(0).pnl.raw();
                  return;
                }
                b.result.markPrice(BTC, exit);
                pnl = b.result.openPositions().at(0).unrealizedPnl.raw();
              });
          if (move.fits)
          {
            EXPECT_EQ(text, "");
            EXPECT_EQ(pnl, (side == Side::BUY ? up : -up) * half);
          }
          else
          {
            expectNamed(text, {"the price move of a position"});
          }
        }
      }
    }
  }
}

// The way from the average to the price of a fill that adds. The value of the
// position is small, and past 64 bits its average would be wrong.
TEST(BacktestAmountBounds, ThePriceMoveOfAFillThatAdds)
{
  constexpr int64_t half = kLastUnit / 2;
  constexpr int64_t ninety = 90 * 1'000'000'000LL * Price::Scale;
  const Quantity held = Quantity::fromDouble(0.5);
  const Quantity added = Quantity::fromDouble(0.2);
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const int up : {1, -1})
    {
      SCOPED_TRACE(std::string(side == Side::BUY ? "long" : "short") + (up > 0 ? ", up" : ", down"));
      for (const int64_t from : {half, ninety})
      {
        SCOPED_TRACE(from);
        Books b(fixedFee(0.0));
        b.record(side, held, Price::fromRaw(-up * from));
        expectNamed(overflowOf([&]
                               { b.record(side, added, Price::fromRaw(up * (from + 1))); }),
                    {"the price move of a position"});
      }

      Books b(fixedFee(0.0));
      b.record(side, held, Price::fromRaw(-up * half));
      ASSERT_EQ(overflowOf([&]
                           { b.record(side, added, Price::fromRaw(up * half)); }),
                "");
      // 3/7 of `half`, rounded down.
      EXPECT_EQ(b.result.openPositions().at(0).entryPrice.raw(),
                up > 0 ? -1'976'436'865'028'571'429 : 1'976'436'865'028'571'428);

      // 0.7 coins at 1 dollar, and the cost is 0.3 of `half`.
      b.record(side == Side::BUY ? Side::SELL : Side::BUY, Quantity::fromDouble(0.7),
               Price::fromDouble(1.0));
      EXPECT_EQ(b.result.trades().at(0).pnl.raw(),
                (side == Side::BUY ? 1 : -1) * (70'000'000 + up * 1'383'505'805'520'000'000));
    }
  }
}

// The way from the price of a closed position to that of the next one is 1e11,
// and nothing is held on it.
TEST(BacktestAmountBounds, APositionMayOpenFarFromTheOneClosedBefore)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    Books b(fixedFee(0.0));
    b.fill(side, 1.0, 50 * BN);
    b.fill(side == Side::BUY ? Side::SELL : Side::BUY, 1.0, 50 * BN);
    ASSERT_TRUE(b.result.openPositions().empty());

    EXPECT_EQ(overflowOf([&]
                         { b.fill(side, 1.0, -50 * BN); }),
              "");
    const auto open = b.result.openPositions();
    ASSERT_EQ(open.size(), 1u);
    EXPECT_EQ(open[0].side, side);
    EXPECT_EQ(open[0].quantity, Quantity::fromDouble(1.0));
    EXPECT_EQ(open[0].entryPrice.raw(), -5'000'000'000'000'000'000);
  }
}

// The average of 30 coins at 1e9 and 7 at 1.5e9 is not a whole number of raws,
// and the next fill is at a third price.
TEST(BacktestAmountBounds, TheValueOfAPositionAddedToAtAnotherPrice)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    SCOPED_TRACE(side == Side::BUY ? "long" : "short");
    const Side back = side == Side::BUY ? Side::SELL : Side::BUY;
    const int64_t sign = side == Side::BUY ? 1 : -1;
    const auto held = [side]
    {
      Books b(fixedFee(0.0));
      b.fill(side, 30.0, BN);
      b.fill(side, 7.0, 1.5 * BN);
      return b;
    };

    // 4.05e10 + 32 * 1616678761.75 = 92233720376
    Books past = held();
    EXPECT_EQ(past.result.openPositions().at(0).entryPrice.raw(), 109'459'459'459'459'459);
    expectNamed(overflowOf([&]
                           { past.fill(side, 32.0, 1'616'678'761.75); }),
                {"the value of a position"});

    // 4.05e10 + 32 * 1616678761.25 = 92233720360
    Books inside = held();
    inside.fill(side, 32.0, 1'616'678'761.25);
    const auto open = inside.result.openPositions();
    ASSERT_EQ(open.size(), 1u);
    EXPECT_EQ(open[0].quantity, Quantity::fromDouble(69.0));
    EXPECT_EQ(open[0].entryPrice.raw(), 133'672'058'492'753'623);

    // 69 * 2e9 - 92233720360
    inside.fill(back, 69.0, 2.0 * BN);
    ASSERT_EQ(inside.result.trades().size(), 1u);
    EXPECT_EQ(inside.result.trades()[0].pnl.raw(), sign * 4'576'627'964'000'000'000);
    EXPECT_EQ(inside.result.computeStats().totalPnl, static_cast<double>(sign) * 45'766'279'640.0);
  }
}

TEST(BacktestAmountBounds, ARefusedFillLeavesThePositionAsItWas)
{
  using Lots = std::vector<std::pair<double, double>>;  // quantity, price
  struct Refused
  {
    const char* words;
    Lots held;
    std::pair<double, double> added;
    double quantity;
    int64_t entry;
  };
  const Refused fills[] = {
      // 4.05e10 / 37, and the value would be 92233720376.
      {"the value of a position", {{30.0, BN}, {7.0, 1.5 * BN}}, {32.0, 1'616'678'761.75}, 37.0, 109'459'459'459'459'459},
      {"the size of a position", {{50 * BN, 0.01}}, {50 * BN, 0.02}, 50 * BN, 1'000'000},
      {"the price move of a position", {{0.5, -50 * BN}}, {0.2, 50 * BN}, 0.5, -5'000'000'000'000'000'000},
  };
  for (const Refused& refused : fills)
  {
    for (const Side side : {Side::BUY, Side::SELL})
    {
      SCOPED_TRACE(std::string(refused.words) + (side == Side::BUY ? ", long" : ", short"));
      Books b(fixedFee(0.0));
      for (const auto& [quantity, price] : refused.held)
      {
        b.fill(side, quantity, price);
      }
      // Without a mark the position is valued at the price of the last fill,
      // the refused one too.
      b.result.markPrice(BTC, Price::fromRaw(refused.entry));
      expectNamed(overflowOf([&]
                             { b.fill(side, refused.added.first, refused.added.second); }),
                  {refused.words});

      const auto open = b.result.openPositions();
      ASSERT_EQ(open.size(), 1u);
      EXPECT_EQ(open[0].side, side);
      EXPECT_EQ(open[0].quantity, Quantity::fromDouble(refused.quantity));
      EXPECT_EQ(open[0].entryPrice.raw(), refused.entry);
    }
  }
}

// A number is taken up to the last unit and refused one unit past it.
TEST(BacktestAmountBounds, TheLastUnit)
{
  constexpr double unit = 1e-8;
  constexpr double most = 90 * BN;
  constexpr double rest = 2'233'720'368.0;
  constexpr int64_t mostUnits = 90 * 1'000'000'000LL * Volume::Scale;
  constexpr int64_t restUnits = kLastUnit - mostUnits;
  const Quantity one = Quantity::fromDouble(1.0);
  const Price tiny = Price::fromRaw(1);

  struct Edge
  {
    const char* name;
    const char* words;
    BacktestConfig config;
    std::function<void(Books&, int sign)> upToIt;
    std::function<void(Books&, int sign)> oneMore;
  };
  const auto sideOf = [](int sign)
  { return sign > 0 ? Side::BUY : Side::SELL; };
  for (const int sign : {1, -1})
  {
    const Edge edges[] = {
        {"the equity, by funding", "the equity", fixedFee(sign * most), [&](Books& b, int s)
         {
           b.funding(s * rest);
           EXPECT_EQ(b.result.computeStats().finalCapital, s * 92'233'720'368.0); },
         [&](Books& b, int s)
         { b.funding(s * unit); }},
        {"the equity, by a trade", "the equity", fixedFee(sign * most), [&](Books& b, int s)
         { b.tradeUnits(s * restUnits); },
         [&](Books& b, int s)
         { b.tradeUnits(s); }},
        {"the size of a position", "the size of a position", fixedFee(0.0), [&](Books& b, int s)
         {
           b.record(sideOf(s), Quantity::fromRaw(kLastUnit - Quantity::Scale), tiny);
           b.record(sideOf(s), one, tiny);
           EXPECT_EQ(b.result.openPositions().at(0).quantity.raw(), kLastUnit);
           EXPECT_EQ(b.result.openPositions().at(0).side, sideOf(s)); },
         [&](Books& b, int s)
         { b.record(sideOf(s), Quantity::fromRaw(1), tiny); }},
        {"the value of a position", "the value of a position", fixedFee(0.0), [&](Books& b, int s)
         { b.record(sideOf(s), Quantity::fromDouble(2.0), Price::fromRaw(kLastUnit / 2)); },
         [&](Books& b, int s)
         { b.record(sideOf(s), one, tiny); }},
        {"the gross profit or loss", sign > 0 ? "the gross profit" : "the gross loss", fixedFee(0.0), [&](Books& b, int s)
         {
           b.tradeUnits(s * mostUnits);
           b.tradeUnits(-s * mostUnits);
           b.tradeUnits(s * restUnits); },
         [&](Books& b, int s)
         { b.tradeUnits(s); }},
        {"the net PnL", "the net pnl", fixedFee(-sign * rest), [&](Books& b, int s)
         {
           b.tradeUnits(s * mostUnits);
           b.funding(s * rest); },
         [&](Books& b, int s)
         { b.funding(s * unit); }},
        {"the balance", "the balance", fixedFee(sign * most, -sign * unit), [&](Books& b, int s)
         { b.funding(s * rest); },
         [&](Books& b, int)
         { b.buy(1.0, 1.0); }},
        {"the unrealized PnL", "the unrealized pnl", fixedFee(0.0), [&](Books& b, int s)
         {
           b.hold(s * most, BTC);
           b.record(sideOf(s), one, tiny, ETH);
           b.result.markPrice(ETH, Price::fromRaw(1 + restUnits)); },
         [&](Books& b, int)
         { b.result.markPrice(ETH, Price::fromRaw(2 + restUnits)); }},
    };
    for (const Edge& edge : edges)
    {
      SCOPED_TRACE(std::string(edge.name) + (sign > 0 ? ", up" : ", down"));
      Books b(edge.config);
      EXPECT_EQ(overflowOf(
                    [&]
                    {
                      edge.upToIt(b, sign);
                      b.result.computeStats();
                    }),
                "");
      expectNamed(overflowOf(
                      [&]
                      {
                        edge.oneMore(b, sign);
                        b.result.computeStats();
                      }),
                  {edge.words});
    }
  }
}

namespace
{
// Books that are inside the range at their end.
struct Run
{
  const char* name;
  BacktestConfig config;
  std::function<void(Books&)> steps;
  Money expected;
};

void expectTaken(const std::vector<Run>& runs)
{
  for (const Run& run : runs)
  {
    SCOPED_TRACE(run.name);
    Books b(run.config);
    EXPECT_EQ(overflowOf(
                  [&]
                  {
                    run.steps(b);
                    const BacktestStats stats = b.result.computeStats();
                    expectMoney(stats, run.expected);
                    const Money& e = run.expected;
                    EXPECT_EQ(stats.netPnl, e.pnl - e.fees + e.funding + e.covered);
                  }),
              "");
  }
}
}  // namespace

// Every number of these books is inside the range. Added up in some order, a
// sum on the way is not.
TEST(BacktestAmountBounds, ASumOnTheWayMayBePastTheRange)
{
  expectTaken({
      {"capital and PnL, without the funding", fixedFee(50 * BN), [](Books& b)
       {
         b.funding(-50 * BN);
         b.trade(60 * BN);
       },
       {.pnl = 60 * BN, .funding = -50 * BN, .finalCapital = 60 * BN, .grossProfit = 60 * BN, .finalEquity = 60 * BN}},
      // The PnL minus the fee of the trade is 1e11, which is reported nowhere.
      {"a gain and its rebate", fixedFee(-80 * BN, -20 * BN), [](Books& b)
       {
         b.funding(-10 * BN);
         b.trade(60 * BN);
         EXPECT_EQ(b.result.equityCurve().back().equity, 10 * BN);
       },
       {.pnl = 60 * BN, .fees = -40 * BN, .funding = -10 * BN, .finalCapital = 10 * BN, .grossProfit = 60 * BN, .finalEquity = 10 * BN}},
      {"a loss and its fee", fixedFee(80 * BN, 20 * BN), [](Books& b)
       {
         b.funding(10 * BN);
         b.trade(-60 * BN);
         EXPECT_EQ(b.result.equityCurve().back().equity, -10 * BN);
       },
       {.pnl = -60 * BN, .fees = 40 * BN, .funding = 10 * BN, .finalCapital = -10 * BN, .grossLoss = 60 * BN, .drawdown = 90 * BN, .finalEquity = -10 * BN}},
      {"two open gains, without the loss", fixedFee(0.0), [](Books& b)
       {
         b.hold(50 * BN, BTC);
         b.hold(50 * BN, ETH);
         b.hold(-50 * BN, SOL);
       },
       {.unrealized = 50 * BN, .finalEquity = 50 * BN}},
      {"two open losses, without the gain", fixedFee(0.0), [](Books& b)
       {
         b.hold(-50 * BN, BTC);
         b.hold(-50 * BN, ETH);
         b.hold(50 * BN, SOL);
       },
       {.unrealized = -50 * BN, .finalEquity = -50 * BN}},
  });
}

// 90 billion is past 2^53 units: in double the unit is lost.
TEST(BacktestAmountBounds, ATotalIsExactToTheLastUnit)
{
  expectTaken({
      {"the balance", fixedFee(90 * BN), [](Books& b)
       {
         b.funding(-90 * BN);
         b.funding(1e-8);
       },
       {.funding = -90 * BN, .finalCapital = 1e-8, .finalEquity = 1e-8}},
      {"the equity after a trade", fixedFee(90 * BN), [](Books& b)
       { b.tradeUnits(-1); },
       {.pnl = -1e-8, .finalCapital = 90 * BN, .grossLoss = 1e-8, .drawdown = 1e-8, .finalEquity = 90 * BN}},
      {"the unrealized PnL", fixedFee(0.0), [](Books& b)
       {
         b.hold(90 * BN, BTC);
         b.buy(1.0, 1.0, ETH);
         b.result.markPrice(ETH, 1.00000001);
         b.hold(-90 * BN, SOL);
       },
       {.unrealized = 1e-8, .finalEquity = 1e-8}},
      {"the total PnL", fixedFee(0.0), [](Books& b)
       {
         b.trade(90 * BN);
         b.tradeUnits(1);
         b.trade(-90 * BN);
       },
       {.pnl = 1e-8, .finalCapital = 1e-8, .grossProfit = 90 * BN, .grossLoss = 90 * BN, .drawdown = 90 * BN, .finalEquity = 1e-8}},
      {"the total of the fees", rebateRate(1.0), [](Books& b)
       {
         b.buy(90.0, BN);
         b.buy(1.0, 1e-8, ETH);
         b.make(Side::BUY, 90.0, BN, SOL);
       },
       {.fees = 1e-8, .finalCapital = -1e-8, .finalEquity = -1e-8}},
      {"the covered loss", fixedFee(-90 * BN), [](Books& b)
       {
         b.cover(90 * BN);
         b.cover(1e-8);
       },
       {.finalCapital = 1e-8, .finalEquity = 1e-8, .covered = 90 * BN}},
  });
}

// An amount is rounded to the nearest unit, a fee from a rate is cut to it.
TEST(BacktestAmountBounds, APartOfAUnit)
{
  constexpr double part = 1.75e-8;
  for (const double sign : {1.0, -1.0})
  {
    SCOPED_TRACE(sign);
    const auto feeOf = [](const BacktestConfig& config, const FeeSchedule& fees)
    {
      Books b(config);
      b.result.setFeeSchedule(fees);
      b.buy(1.0, 1.0);
      return b.result.computeStats().totalFees;
    };
    EXPECT_EQ(feeOf(fixedFee(0.0, sign * part), {}), sign * 2e-8);
    EXPECT_EQ(feeOf(rateFee(0.0, 0.0), ladder(sign * part * 1e4)), sign * 2e-8);
    EXPECT_EQ(feeOf(rateFee(0.0, sign * part), {}), sign * 1e-8);

    Books b(fixedFee(0.0));
    b.funding(sign * part);
    EXPECT_EQ(b.result.computeStats().totalFunding, sign * 2e-8);
  }
}

TEST(BacktestAmountBounds, AGridSearchHandsTheErrorOver)
{
  struct Sweep
  {
    const char* name;
    std::vector<std::string> words;
    std::function<BacktestResult(double)> run;
  };
  const Sweep sweeps[] = {
      {"from the run", {"initial capital"}, [](double x)
       { return BacktestResult(fixedFee(x)); }},
      {"from its stats", {"gross profit"}, [](double x)
       {
         Books b(fixedFee(0.0));
         b.trade(x / 2);
         b.trade(-x / 2);
         b.trade(x / 2);
         return std::move(b.result);
       }},
  };
  for (const Sweep& sweep : sweeps)
  {
    for (const size_t threads : {1, 3})
    {
      SCOPED_TRACE(std::string(sweep.name) + ", threads " + std::to_string(threads));
      const auto search = [&](std::vector<double> axis)
      {
        GridSearch grid;
        grid.addAxis(std::move(axis));
        grid.setFactory([&](const std::vector<double>& params)
                        { return sweep.run(params[0]); });
        return grid.run(threads);
      };
      expectNamed(overflowOf([&]
                             { search({1 * BN, 2 * BN, 100 * BN, 3 * BN}); }),
                  sweep.words);
      EXPECT_EQ(search({1 * BN, 2 * BN, 90 * BN, 3 * BN}).size(), 4u);
    }
  }
}

// The text after the name is the same for all of them.
TEST(BacktestAmountBounds, TheErrorSaysWhatToDo)
{
  for (const Case& c : cases())
  {
    SCOPED_TRACE(c.name);
    Books books(c.config(c.past));
    const std::string text = overflowOf(
        [&]
        {
          c.steps(books, c.past);
          books.result.computeStats();
        });
    const std::string before = "error: backtest: ";
    const std::string after =
        " does not fit: the largest number is 92233720368. Count money or quantity in a larger "
        "unit, such as thousands";
    ASSERT_GT(text.size(), before.size() + after.size());
    EXPECT_EQ(text.substr(0, before.size()), before);
    EXPECT_EQ(text.substr(text.size() - after.size()), after);
  }
}

// What a closed trade adds to, up to the last unit and one unit past it.
TEST(BacktestAmountBounds, TheLastUnitOfATrade)
{
  for (const int sign : {1, -1})
  {
    SCOPED_TRACE(sign);
    Books total(fixedFee(0.0));
    total.tradeUnits(sign * (kLastUnit - 5));
    total.tradeUnits(sign * 5);
    EXPECT_EQ(total.result.computeStats().totalPnl, sign * 92'233'720'368.0);
    expectNamed(overflowOf([&]
                           { total.tradeUnits(sign); }),
                {"backtest: the total pnl does not fit"});
  }

  Books fallen(fixedFee(1.0));
  fallen.funding(-50 * BN);
  fallen.tradeUnits(50 * 1'000'000'000LL * Volume::Scale - kLastUnit);
  EXPECT_EQ(fallen.result.computeStats().maxDrawdown, 92'233'720'368.0);
  expectNamed(overflowOf([&]
                         { fallen.tradeUnits(-1); }),
              {"backtest: the drawdown does not fit"});
}

// No number of the last trade passes 2.3e10, and the drawdown is made of five.
TEST(BacktestAmountBounds, ADrawdownOfFiveNumbersThatFitApart)
{
  BacktestConfig config = rateFee(0.0, 0.5);
  config.makerFeeRate = 0.0;
  Books b(config);
  b.make(Side::BUY, 10.0, 2.3 * BN, BTC);
  b.make(Side::SELL, 10.0, 4.6 * BN, BTC);  // the peak, 2.3e10
  b.funding(-46 * BN);                      // leaves -2.3e10
  b.buy(10.0, 4.6 * BN);                    // a fee of 2.3e10, paid when it is closed
  // -2.3e10 - 2.3e10 - 2.3e10 - 1.15e10 = -8.05e10, which is 10.35e10 below the
  // peak.
  expectNamed(overflowOf([&]
                         { b.sell(10.0, 2.3 * BN); }),
              {"backtest: the drawdown does not fit"});
}

// The exact checks begin at 2^60 units of a total. The numbers are brought back
// to a few units at the end, where a double shows each of them.
TEST(BacktestAmountBounds, TotalsAroundTheExactChecks)
{
  constexpr int64_t bound = int64_t{1} << 60;
  const std::vector<std::vector<int64_t>> runs = {
      {bound - 1, 1, 1, -bound + 2},
      {bound, -1, -bound + 4},
      {bound + 1, bound - 1, -bound - 1, -bound + 4},
      {bound - 1, bound - 1, bound - 1, bound - 1, -4 * bound + 7},
      {3, -bound, bound - 1, 1},
  };
  for (const auto& run : runs)
  {
    for (const int sign : {1, -1})
    {
      SCOPED_TRACE(std::to_string(sign) + " x " + std::to_string(run.front()) + ", " +
                   std::to_string(run.size()) + " trades");
      Books b(fixedFee(0.0));
      int64_t equity = 0;
      int64_t peak = 0;
      int64_t drawdown = 0;
      for (const int64_t pnl : run)
      {
        b.tradeUnits(sign * pnl);
        ASSERT_EQ(b.result.trades().back().pnl.raw(), sign * pnl);
        equity += sign * pnl;
        peak = std::max(peak, equity);
        drawdown = std::max(drawdown, peak - equity);
        EXPECT_EQ(b.result.equityCurve().back().equity, Volume::fromRaw(equity).toDouble());
      }
      ASSERT_LT(std::abs(equity), 10);
      const BacktestStats stats = b.result.computeStats();
      EXPECT_EQ(stats.totalPnl, Volume::fromRaw(equity).toDouble());
      EXPECT_EQ(stats.finalCapital, Volume::fromRaw(equity).toDouble());
      EXPECT_EQ(stats.maxDrawdown, Volume::fromRaw(drawdown).toDouble());
    }
  }
}

// 2^60 units are 11529215046.07.
TEST(BacktestAmountBounds, FeesAroundTheExactChecks)
{
  for (const double fee : {11'529'215'046.0, 11'529'215'047.0, -11'529'215'046.0, -11'529'215'047.0})
  {
    SCOPED_TRACE(fee);
    const int64_t units = static_cast<int64_t>(fee) * Volume::Scale;
    Books b(fixedFee(0.0, fee));
    for (int trip = 1; trip <= 2; ++trip)
    {
      b.buy(1.0, 1.0);
      b.sell(1.0, 1.0);
      EXPECT_EQ(b.result.trades().back().fee.raw(), 2 * units);
      EXPECT_EQ(b.result.equityCurve().back().equity, -2.0 * trip * fee);
    }
    // Brings back the four fees paid and the two of its own, and seven units.
    b.tradeUnits(6 * units + 7);
    EXPECT_EQ(b.result.equityCurve().back().equity, 7e-8);
    const BacktestStats stats = b.result.computeStats();
    EXPECT_EQ(stats.totalFees, 6.0 * fee);
    EXPECT_EQ(stats.maxDrawdown, 4.0 * std::abs(fee));
  }
}

namespace
{
struct FlipFees
{
  int64_t closed;
  int64_t opened;
};

// The fee of a fill that closes `held` and opens the rest of its size: what the
// closed trade pays for it, and what the next one does.
FlipFees flipFees(Side side, int64_t fee, int64_t held, int64_t size)
{
  const Side back = side == Side::BUY ? Side::SELL : Side::BUY;
  const Price one = Price::fromDouble(1.0);
  Books b(fixedFee(0.0, static_cast<double>(fee) / static_cast<double>(Volume::Scale)));
  b.record(side, Quantity::fromRaw(held), one);
  b.record(back, Quantity::fromRaw(size), one);
  b.record(side, Quantity::fromRaw(size - held), one);
  return {b.result.trades().at(0).fee.raw() - fee, b.result.trades().at(1).fee.raw() - fee};
}
}  // namespace

// The closed part pays for its quantity, rounded toward zero, the opened one the
// rest.
TEST(BacktestAmountBounds, AFlipSharesItsFeeByQuantity)
{
  std::mt19937_64 rng(5);
  int even = 0;
  for (int round = 0; round < 10'000; ++round)
  {
    const int bits = 2 + static_cast<int>(rng() % 28);
    const int64_t size = 2 + static_cast<int64_t>(rng() >> (64 - bits));
    const int64_t held = 1 + static_cast<int64_t>(rng() % static_cast<uint64_t>(size - 1));
    const int64_t fee = static_cast<int64_t>(rng() >> 34) - (int64_t{1} << 29);
    SCOPED_TRACE("fee " + std::to_string(fee) + ", " + std::to_string(held) + " of " +
                 std::to_string(size));
    const FlipFees got = flipFees(round % 2 == 0 ? Side::BUY : Side::SELL, fee, held, size);
    ASSERT_EQ(got.closed, fee * held / size);
    ASSERT_EQ(got.opened, fee - fee * held / size);
    even += fee * held % size == 0 ? 1 : 0;
  }
  EXPECT_GT(even, 100);
}

TEST(BacktestAmountBounds, TheTwoPartsOfAFlipPayItsWholeFee)
{
  for (const Side side : {Side::BUY, Side::SELL})
  {
    for (const int64_t fee : {9, -9, 10, -10, 11, -11})
    {
      const FlipFees got = flipFees(side, fee, 1, 3);
      EXPECT_EQ(got.closed + got.opened, fee)
          << got.closed << " and " << got.opened << (side == Side::BUY ? ", a long" : ", a short");
    }
  }
}

TEST(BacktestAmountBounds, ATradeThatClosesNothingPaysNoFee)
{
  for (const bool isLong : {true, false})
  {
    SCOPED_TRACE(isLong ? "a long" : "a short");
    Books b(fixedFee(0.0, 1.0));
    b.fill(isLong ? Side::BUY : Side::SELL, 1.0, 1.0);
    b.fill(isLong ? Side::SELL : Side::BUY, 0.0, 1.0);
    ASSERT_EQ(b.result.trades().size(), 1u);
    EXPECT_EQ(b.result.trades().front().fee.raw(), 0);
  }
}

// A fill of 3e10 is taken without the exact checks, one of 3.2e10 is not.
TEST(BacktestAmountBounds, TheRateOfAFillOnBothSidesOfTheExactChecks)
{
  constexpr double bps = 1e4 * kRate;
  BacktestConfig sides = rateFee(0.0, 5 * kRate);
  sides.makerFeeRate = -kRate;
  sides.takerFeeRate = 3 * kRate;
  const std::vector<FeeTier> tiers = {{0.0, 2 * bps, 4 * bps}, {1e10, -2 * bps, bps}};
  struct Rate
  {
    const char* name;
    BacktestConfig config;
    std::vector<FeeTier> tiers;
    // In units of kRate: of the first fill and of the second.
    std::pair<double, double> maker;
    std::pair<double, double> taker;
  };
  const Rate rates[] = {
      {"flat", rateFee(0.0, 5 * kRate), {}, {5, 5}, {5, 5}},
      {"a rate for each side", sides, {}, {-1, -1}, {3, 3}},
      {"one side has its own", sideRate(true, 0.0, 5 * kRate), {}, {0, 0}, {5, 5}},
      {"a ladder", rateFee(0.0, 0.0), tiers, {2, -2}, {4, 1}},
      {"a ladder before the rates", sides, tiers, {2, -2}, {4, 1}},
  };
  for (const Rate& rate : rates)
  {
    for (const bool maker : {true, false})
    {
      for (const double quantity : {30.0, 32.0})
      {
        for (const Side side : {Side::BUY, Side::SELL})
        {
          SCOPED_TRACE(std::string(rate.name) + (maker ? ", a maker, " : ", a taker, ") +
                       std::to_string(quantity) + (side == Side::BUY ? ", a long" : ", a short"));
          Books b(rate.config);
          b.result.setFeeSchedule(ladder(rate.tiers));
          const double unit = quantity * BN * kRate;
          const auto& [first, second] = maker ? rate.maker : rate.taker;
          b.fill(side, quantity, BN, BTC, maker);
          EXPECT_EQ(b.result.computeStats().totalFees, first * unit);
          b.fill(side == Side::BUY ? Side::SELL : Side::BUY, quantity, BN, BTC, maker);
          EXPECT_EQ(b.result.computeStats().totalFees, (first + second) * unit);
          EXPECT_EQ(b.result.trades().at(0).fee.toDouble(), (first + second) * unit);
        }
      }
    }
  }
}

#if LRVX_HAS_NATIVE_INT128

// === Fills around the sizes where the exact checks begin ===

namespace
{
using test_cost::Wide;

// The books of one symbol with a fixed fee, next to the same in 128 bits.
struct ExactBooks
{
  Books books;
  int64_t fee;
  test_cost::PositionCost position;
  Wide entryFees{0};
  Wide pnl{0};
  Wide fees{0};
  Wide equity{0};
  Wide peak{0};
  Wide drawdown{0};
  size_t trades{0};

  explicit ExactBooks(int64_t feeUnits)
      : books(fixedFee(0.0, static_cast<double>(feeUnits) / static_cast<double>(Volume::Scale))),
        fee(feeUnits)
  {
  }

  static double money(Wide raw) { return Volume::fromRaw(static_cast<int64_t>(raw)).toDouble(); }

  void fill(Side side, int64_t price, int64_t quantity)
  {
    SCOPED_TRACE("fill " + std::to_string(books.now + 1) + (side == Side::BUY ? ", buy " : ", sell ") +
                 std::to_string(quantity) + " at " + std::to_string(price) + ", held " +
                 std::to_string(position.position()));
    const int64_t held = position.lot.held;
    const int64_t entry = position.average();
    const bool closes = held != 0 && position.isLong != (side == Side::BUY);
    const int64_t won = position.fill(side, price, quantity);
    ASSERT_EQ(overflowOf([&]
                         { books.record(side, Quantity::fromRaw(quantity), Price::fromRaw(price)); }),
              "");
    fees += fee;
    if (!closes)
    {
      entryFees += fee;
    }
    else
    {
      const int64_t closed = std::min(held, quantity);
      const Wide entryShare = entryFees * closed / held;
      const Wide exitShare = static_cast<Wide>(fee) * closed / quantity;
      const Wide paid = entryShare + exitShare;
      entryFees += fee - exitShare - entryShare;
      pnl += won;
      equity += won - paid;
      peak = std::max(peak, equity);
      drawdown = std::max(drawdown, peak - equity);
      ++trades;

      ASSERT_EQ(books.result.trades().size(), trades);
      const TradeRecord& trade = books.result.trades().back();
      ASSERT_EQ(trade.pnl.raw(), won);
      ASSERT_EQ(trade.fee.raw(), static_cast<int64_t>(paid));
      ASSERT_EQ(trade.quantity.raw(), closed);
      ASSERT_EQ(trade.entryPrice.raw(), entry);
      ASSERT_EQ(trade.exitPrice.raw(), price);
      ASSERT_EQ(books.result.equityCurve().back().equity, money(equity));
    }
    ASSERT_EQ(books.result.trades().size(), trades);

    // At its own average a position is worth what it cost.
    books.result.markPrice(BTC, Price::fromRaw(position.average()));
    const auto open = books.result.openPositions();
    ASSERT_EQ(open.size(), position.lot.held == 0 ? 0u : 1u);
    if (!open.empty())
    {
      ASSERT_EQ(open[0].side, position.isLong ? Side::BUY : Side::SELL);
      ASSERT_EQ(open[0].quantity.raw(), position.lot.held);
      ASSERT_EQ(open[0].entryPrice.raw(), position.average());
    }
  }

  void expectTotals()
  {
    const BacktestStats stats = books.result.computeStats();
    EXPECT_EQ(stats.totalPnl, money(pnl));
    EXPECT_EQ(stats.totalFees, money(fees));
    EXPECT_EQ(stats.maxDrawdown, money(drawdown));
  }
};

struct Edge
{
  const char* name;
  int64_t price;
  int64_t quantity;
  int64_t away;  // how far a later price is from the first, at most
};

constexpr Edge kEdges[] = {
    {"a price of 2^61", int64_t{1} << 61, 1'234'567, int64_t{1} << 61},
    {"a size of 2^61", 1'000, int64_t{1} << 61, 7},
    {"a value of 2^88, both alike", int64_t{1} << 44, int64_t{1} << 44, int64_t{1} << 30},
    {"a value of 2^88, a large price", int64_t{1} << 60, int64_t{1} << 28, int64_t{1} << 40},
    {"a value of 2^88, a large size", int64_t{1} << 28, int64_t{1} << 60, 1'000},
};
}  // namespace

TEST(BacktestAmountBounds, AFillAroundTheExactChecksIsExact)
{
  for (const Edge& edge : kEdges)
  {
    for (const int64_t dPrice : {-1, 0, 1})
    {
      for (const int64_t dSize : {-1, 0, 1})
      {
        for (const int sign : {1, -1})
        {
          for (const Side side : {Side::BUY, Side::SELL})
          {
            SCOPED_TRACE(std::string(edge.name) + ", price " + std::to_string(dPrice) + ", size " +
                         std::to_string(dSize) + (sign > 0 ? "" : ", below zero") +
                         (side == Side::BUY ? ", a long" : ", a short"));
            const Side back = side == Side::BUY ? Side::SELL : Side::BUY;
            const int64_t price = sign * (edge.price + dPrice);
            const int64_t size = edge.quantity + dSize;
            ExactBooks b(1'000'003);
            b.fill(side, price, size);
            b.fill(side, price + 1, size);
            b.fill(back, price + 3, size / 2 + 1);
            b.fill(back, price - 2, b.position.lot.held + size);
            b.fill(side, price - edge.away / 2, size / 3);
            b.fill(side, price, b.position.lot.held);
            b.expectTotals();
            ASSERT_FALSE(HasFailure());
          }
        }
      }
    }
  }
}

TEST(BacktestAmountBounds, RandomFillsAroundTheExactChecksAreExact)
{
  constexpr Wide most = 9'000'000'000'000'000'000;
  for (const Edge& edge : kEdges)
  {
    int exact = 0;
    int ordinary = 0;
    for (uint64_t seed = 1; seed <= 100; ++seed)
    {
      SCOPED_TRACE(std::string(edge.name) + ", seed " + std::to_string(seed));
      std::mt19937_64 rng(seed);
      const auto around = [&rng](int64_t middle, int64_t away)
      {
        const int64_t step = test_cost::someUpTo(rng, away) - 1;
        return rng() % 2 == 0 ? middle + step : middle - step;
      };
      const int64_t sign = rng() % 2 == 0 ? 1 : -1;
      ExactBooks b(around(0, 1'000'000'000));
      for (int step = 0; step < 30; ++step)
      {
        const int64_t held = b.position.lot.held;
        const int64_t price = sign * around(edge.price, edge.away);
        int64_t quantity = around(edge.quantity, edge.quantity / 4);
        Side side = rng() % 2 == 0 ? Side::BUY : Side::SELL;
        const Wide value = (static_cast<Wide>(std::abs(b.position.average())) * held +
                            static_cast<Wide>(std::abs(price)) * quantity) /
                           Volume::Scale;
        if (static_cast<Wide>(held) + quantity > most || value > most)
        {
          side = b.position.isLong ? Side::SELL : Side::BUY;
        }
        if (held != 0 && b.position.isLong != (side == Side::BUY))
        {
          const uint64_t what = rng() % 4;
          quantity = what == 0 ? held : what == 1 ? test_cost::someUpTo(rng, held)
                                                  : quantity;
        }
        const double product = std::abs(static_cast<double>(price)) * static_cast<double>(quantity);
        (std::abs(price) >= int64_t{1} << 61 || quantity >= int64_t{1} << 61 || product >= 0x1p88
             ? exact
             : ordinary) += 1;
        b.fill(side, price, quantity);
        ASSERT_FALSE(HasFailure());
      }
      b.expectTotals();
    }
    EXPECT_GT(exact, 300) << edge.name;
    EXPECT_GT(ordinary, 300) << edge.name;
  }
}

#endif  // LRVX_HAS_NATIVE_INT128

// === Random books against a model in double ===

namespace
{
// Keeps the same numbers and notes when one of them leaves the range. Within
// one unit of the end a double does not tell, such a run is left out.
struct Model
{
  static constexpr double kEnd = 92'233'720'368.0;

  BacktestConfig config;
  bool past{false};
  bool unclear{false};
  double pnl{0.0};
  double fees{0.0};
  double funding{0.0};
  double grossProfit{0.0};
  double grossLoss{0.0};
  double equity;
  double peak;
  double drawdown{0.0};
  struct Position
  {
    double quantity{0.0};
    double entry{0.0};
    double entryFees{0.0};
    double mark{0.0};
  };
  std::map<SymbolId, Position> positions;

  explicit Model(const BacktestConfig& c)
      : config(c), equity(c.initialCapital), peak(c.initialCapital)
  {
  }

  double checked(double value)
  {
    past = past || std::abs(value) > kEnd + 1.0;
    unclear = unclear || std::abs(std::abs(value) - kEnd) <= 1.0;
    return value;
  }

  void fill(Side side, double quantity, double price, SymbolId symbol)
  {
    Position& p = positions[symbol];
    const double sign = side == Side::BUY ? 1.0 : -1.0;
    const double held = std::abs(p.quantity);
    const double closed = p.quantity * sign < 0.0 ? std::min(held, quantity) : 0.0;
    const double opened = quantity - closed;
    const double value = quantity * price;
    if ((config.usePercentageFee && config.feeRate != 0.0) || closed == 0.0)
    {
      checked(value);
    }
    else if (opened > 0.0 && std::abs(value) > kEnd - 1.0)
    {
      unclear = true;  // closes and opens: which part counts is not settled
    }
    const double fee =
        checked(config.usePercentageFee ? value * config.feeRate : config.fixedFeePerTrade);
    fees = checked(fees + fee);
    if (closed > 0.0)
    {
      const double gain = checked(closed * (p.quantity > 0 ? price - p.entry : p.entry - price));
      pnl = checked(pnl + gain);
      (gain > 0 ? grossProfit : grossLoss) += std::abs(gain);
      const double entryFees = p.entryFees * closed / held;
      p.entryFees -= entryFees;
      equity = checked(equity + gain - entryFees - fee * closed / quantity);
      peak = std::max(peak, equity);
      drawdown = std::max(drawdown, checked(peak - equity));
    }
    if (opened > 0.0)
    {
      const double left = held - closed;
      const double total = checked(left * p.entry + opened * price);
      p.entry = total / checked(left + opened);
      p.entryFees += fee * opened / quantity;
    }
    p.quantity += sign * quantity;
    p.mark = price;
  }

  void pay(double amount)
  {
    funding = checked(funding + checked(amount));
    equity = checked(equity + amount);
  }

  Money stats()
  {
    Money m{.pnl = pnl,
            .fees = fees,
            .funding = funding,
            .finalCapital = checked(config.initialCapital + pnl - fees + funding),
            .grossProfit = checked(grossProfit),
            .grossLoss = checked(grossLoss),
            .drawdown = drawdown};
    checked(m.finalCapital - config.initialCapital);
    for (const auto& [symbol, p] : positions)
    {
      m.unrealized += checked(p.quantity * (p.mark - p.entry));
    }
    m.finalEquity = checked(m.finalCapital + checked(m.unrealized));
    return m;
  }
};
}  // namespace

TEST(BacktestAmountBounds, RandomBooksMatchTheModel)
{
  std::mt19937 rng(11);
  const auto between = [&rng](int64_t low, int64_t high)
  { return low + static_cast<int64_t>(rng() % static_cast<uint64_t>(high - low + 1)); };
  size_t refusedWhileRecorded = 0;
  size_t refusedByStats = 0;
  size_t finished = 0;
  for (int run = 0; run < 20'000; ++run)
  {
    SCOPED_TRACE("run " + std::to_string(run));
    const double amount = static_cast<double>(between(-3, 9)) * 10 * BN;
    const BacktestConfig config =
        between(0, 1) == 0
            ? fixedFee(amount, static_cast<double>(between(-4, 4)) * 0.5 * BN)
            : rateFee(amount, static_cast<double>(between(-20, 20)) * 0.001);
    Books books(config);
    Model model(config);
    std::string text;
    for (int64_t left = between(1, 14); left > 0 && text.empty() && !model.past; --left)
    {
      const SymbolId symbol = between(0, 2) == 0 ? SOL : BTC;
      if (between(0, 5) == 0)
      {
        const double paid = static_cast<double>(between(-6'000, 6'000)) * 1e7;
        model.pay(paid);
        text = overflowOf([&]
                          { books.funding(paid); });
        continue;
      }
      const Side side = between(0, 1) == 0 ? Side::BUY : Side::SELL;
      const double held = std::abs(model.positions[symbol].quantity);
      const double quantity =
          held > 0.0 && between(0, 1) == 0 ? held : static_cast<double>(between(1, 160)) * 0.25;
      const double price = static_cast<double>(between(50, 300)) * 1e7 + 0.25;
      model.fill(side, quantity, price, symbol);
      text = overflowOf([&]
                        { books.fill(side, quantity, price, symbol); });
    }
    if (model.unclear)
    {
      continue;
    }
    ASSERT_EQ(!text.empty(), model.past) << text;
    if (model.past)
    {
      ++refusedWhileRecorded;
      continue;
    }

    const Money want = model.stats();
    if (model.unclear)
    {
      continue;
    }
    BacktestStats got;
    text = overflowOf([&]
                      { got = books.result.computeStats(); });
    ASSERT_EQ(!text.empty(), model.past) << text;
    if (model.past)
    {
      ++refusedByStats;
      continue;
    }
    ++finished;
    const std::pair<double, double> pairs[] = {
        {got.totalPnl, want.pnl},
        {got.totalFees, want.fees},
        {got.totalFunding, want.funding},
        {got.finalCapital, want.finalCapital},
        {got.netPnl, want.finalCapital - amount},
        {got.grossProfit, want.grossProfit},
        {got.grossLoss, want.grossLoss},
        {got.maxDrawdown, want.drawdown},
        {got.unrealizedPnl, want.unrealized},
        {got.finalEquity, want.finalEquity},
    };
    for (size_t i = 0; i < std::size(pairs); ++i)
    {
      ASSERT_NEAR(pairs[i].first, pairs[i].second, 0.001) << "number " << i;
    }
  }
  EXPECT_GT(refusedWhileRecorded, 2'000u);
  EXPECT_GT(refusedByStats, 200u);
  EXPECT_GT(finished, 2'000u);
}
