/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The executor driven by hand against BacktestRunner over the same bars.
//
// BacktestRunner::runBars walks every bar open -> low -> high -> close, holds
// whatever the bar callback submits, and releases it at the next bar's open.
// A caller that drives SimulatedExecutor itself has to get the same fills out
// of onBar(open, high, low, close) and BarCallbackScope.

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/engine/symbol_registry.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

using namespace lrvx;

namespace
{

constexpr int64_t kMinuteNs = 60'000'000'000LL;
constexpr uint32_t kSym = 1;

// The tape both paths are given.
//
// Bar 0 closes at 105, and bar 1 opens at 106 -- a price that appears nowhere
// in bar 0, so a fill at the open is distinguishable from a fill at anything
// the bar-0 callback was shown. Bar 1 runs its high up to 109.5, above the
// resting sell at 109 and above its own close of 107, so a fill there can only
// come from the intrabar extreme.
struct BarRow
{
  double open;
  double high;
  double low;
  double close;
  int64_t endNs;
};

const std::vector<BarRow>& tape()
{
  static const std::vector<BarRow> rows = {
      {100.0, 110.0, 90.0, 105.0, kMinuteNs},
      {106.0, 109.5, 104.0, 107.0, 2 * kMinuteNs},
      {103.0, 104.0, 102.0, 103.5, 3 * kMinuteNs},
  };
  return rows;
}

// What both paths have to produce, as a comparable record. Order id, side,
// price and quantity only: the two paths run separate clocks, and the fill
// timestamp is asserted on its own where it matters.
struct FillRow
{
  uint64_t orderId;
  uint8_t side;  // 0 = buy, 1 = sell
  double price;
  double quantity;

  bool operator==(const FillRow& other) const
  {
    return orderId == other.orderId && side == other.side &&
           price == other.price && quantity == other.quantity;
  }
};

std::string describe(const std::vector<FillRow>& fills)
{
  std::string out;
  for (const auto& f : fills)
  {
    out += "\n  id=" + std::to_string(f.orderId) +
           (f.side == 0 ? " buy " : " sell ") + std::to_string(f.price) +
           " x " + std::to_string(f.quantity);
  }
  return out.empty() ? std::string("\n  (none)") : out;
}

SymbolId addSymbol(SymbolRegistry& reg, const std::string& spelling)
{
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = spelling;
  info.type = InstrumentType::Spot;
  info.tickSize = Price::fromDouble(0.01);
  return reg.registerSymbol(info);
}

BarEvent makeBar(SymbolId sym, const BarRow& row)
{
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
  ev.bar.open = Price::fromDouble(row.open);
  ev.bar.high = Price::fromDouble(row.high);
  ev.bar.low = Price::fromDouble(row.low);
  ev.bar.close = Price::fromDouble(row.close);
  ev.bar.volume = Volume::fromDouble(1000.0);
  ev.bar.startTime = TimePoint{std::chrono::nanoseconds{row.endNs - kMinuteNs}};
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{row.endNs}};
  ev.bar.reason = BarCloseReason::Threshold;
  return ev;
}

// The two orders both paths send, from the callback of bar 0:
//   id 1 -- market buy, which can only fill at the next bar's open;
//   id 2 -- limit sell at 109, which rests through the release at 106 and can
//           only fill against bar 1's high of 109.5.
Order marketBuy(SymbolId sym)
{
  Order o{};
  o.id = 1;
  o.symbol = sym;
  o.side = Side::BUY;
  o.type = OrderType::MARKET;
  o.quantity = Quantity::fromDouble(1.0);
  return o;
}

Order limitSell(SymbolId sym)
{
  Order o{};
  o.id = 2;
  o.symbol = sym;
  o.side = Side::SELL;
  o.type = OrderType::LIMIT;
  o.price = Price::fromDouble(109.0);
  o.quantity = Quantity::fromDouble(1.0);
  return o;
}

// Sends both orders from the bar-0 callback, so the runner holds them exactly
// as it holds a strategy's own orders.
class BarZeroSubmitter : public IMarketDataSubscriber
{
 public:
  explicit BarZeroSubmitter(SimulatedExecutor& exec) : _exec(exec) {}

  SubscriberId id() const override { return 0xB1B1u; }

  void onBar(const BarEvent& ev) override
  {
    if (_sent)
    {
      return;
    }
    _sent = true;
    _exec.submitOrder(marketBuy(ev.symbol));
    _exec.submitOrder(limitSell(ev.symbol));
  }

  void rearm() { _sent = false; }

 private:
  SimulatedExecutor& _exec;
  bool _sent{false};
};

std::vector<FillRow> toRows(const std::vector<Fill>& fills)
{
  std::vector<FillRow> rows;
  rows.reserve(fills.size());
  for (const auto& f : fills)
  {
    rows.push_back({f.orderId, static_cast<uint8_t>(f.side == Side::BUY ? 0 : 1),
                    f.price.toDouble(), f.quantity.toDouble()});
  }
  return rows;
}

// The reference: the fills BacktestRunner::runBars produces over `tape()`.
std::vector<FillRow> runnerFills()
{
  SymbolRegistry reg;
  const SymbolId sym = addSymbol(reg, "BTCUSDT");

  BacktestRunner runner;
  BarZeroSubmitter sub(runner.executor());
  runner.addMarketDataSubscriber(&sub);

  std::vector<BarEvent> bars;
  for (const auto& row : tape())
  {
    bars.push_back(makeBar(sym, row));
  }
  runner.runBars(bars);

  return toRows(runner.executor().fills());
}

// ── the bracket tape: which intrabar extreme the walk reaches first ────────
//
// One resting order is not enough to say which price was handed in as the high
// and which as the low: a bar whose range straddles it touches it either way
// round. Two resting orders on opposite sides of the same bar do say it, as
// long as only one of them can survive -- a bracket, where the first child to
// fill cancels the other. The engine walks low before high (the pessimistic
// order for a long: its protective stop is tested before its target), so the
// stop at 94 has to be the one that fills and the take-profit at 106 has to be
// the one that is cancelled. Swap the two prices on the way in and the bar is
// walked 108 first: the take-profit fills instead, and the bracket ends in the
// other terminal state.
constexpr uint64_t kBracketId = 7;
constexpr double kTakeProfitPrice = 106.0;
constexpr double kStopTriggerPrice = 94.0;

const std::vector<BarRow>& bracketTape()
{
  static const std::vector<BarRow> rows = {
      // Flat bar: its callback arms the bracket, which is then held.
      {100.0, 100.0, 100.0, 100.0, kMinuteNs},
      // The entry is released at this open; the range then straddles both
      // children, so the walk order alone decides which one fills.
      {100.0, 108.0, 92.0, 100.0, 2 * kMinuteNs},
  };
  return rows;
}

BracketOrder bracket(SymbolId sym)
{
  BracketOrder b{};
  b.bracketId = kBracketId;
  b.symbol = sym;
  b.entry.side = Side::BUY;
  b.entry.type = OrderType::MARKET;
  b.entry.quantity = Quantity::fromDouble(1.0);
  b.takeProfit.side = Side::SELL;
  b.takeProfit.type = OrderType::LIMIT;
  b.takeProfit.price = Price::fromDouble(kTakeProfitPrice);
  b.takeProfit.quantity = Quantity::fromDouble(1.0);
  b.stop.side = Side::SELL;
  b.stop.type = OrderType::STOP_MARKET;
  b.stop.triggerPrice = Price::fromDouble(kStopTriggerPrice);
  b.stop.quantity = Quantity::fromDouble(1.0);
  return b;
}

class BracketSubmitter : public IMarketDataSubscriber
{
 public:
  explicit BracketSubmitter(SimulatedExecutor& exec) : _exec(exec) {}

  SubscriberId id() const override { return 0xB2B2u; }

  void onBar(const BarEvent& ev) override
  {
    if (_sent)
    {
      return;
    }
    _sent = true;
    _exec.submitBracket(bracket(ev.symbol));
  }

 private:
  SimulatedExecutor& _exec;
  bool _sent{false};
};

struct BracketOutcome
{
  std::vector<FillRow> fills;
  uint8_t state{};

  bool operator==(const BracketOutcome& o) const
  {
    return fills == o.fills && state == o.state;
  }
};

// The reference: the same bracket over the same tape, through the runner.
BracketOutcome runnerBracketRun()
{
  SymbolRegistry reg;
  const SymbolId sym = addSymbol(reg, "BTCUSDT");

  BacktestRunner runner;
  BracketSubmitter sub(runner.executor());
  runner.addMarketDataSubscriber(&sub);

  std::vector<BarEvent> bars;
  for (const auto& row : bracketTape())
  {
    bars.push_back(makeBar(sym, row));
  }
  runner.runBars(bars);

  return {toRows(runner.executor().fills()),
          static_cast<uint8_t>(runner.executor().bracketStatus(kBracketId).state)};
}

// What runBars does per bar, by hand.
void driveTape(SimulatedClock& clock, SimulatedExecutor& exec)
{
  bool sent = false;
  for (const auto& row : tape())
  {
    clock.advanceTo(UnixNanos::fromRaw(row.endNs));
    exec.onBar(kSym, Price::fromDouble(row.open), Price::fromDouble(row.high),
               Price::fromDouble(row.low), Price::fromDouble(row.close));

    SimulatedExecutor::BarCallbackScope window(exec);
    if (!sent)
    {
      sent = true;
      exec.submitOrder(marketBuy(kSym));
      exec.submitOrder(limitSell(kSym));
    }
  }
}

}  // namespace

TEST(ExecutorBarOhlc, TheHandDriveMatchesTheRunner)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);
  driveTape(clock, exec);

  const std::vector<FillRow> actual = toRows(exec.fills());
  const std::vector<FillRow> expected = runnerFills();
  ASSERT_EQ(actual, expected) << "runner:" << describe(expected)
                              << "\nby hand:" << describe(actual);

  ASSERT_EQ(actual.size(), 2u) << describe(actual);
  EXPECT_DOUBLE_EQ(actual[0].price, 106.0) << "the market buy did not fill at the open";
  EXPECT_DOUBLE_EQ(actual[1].price, 109.0) << "the resting sell did not fill at its price";
}

// Without the window the order is not held at all: it matches inside the bar
// it was submitted from, at a price the caller only knows because that bar has
// closed. Naming it separately keeps "the window is wired" from hiding behind
// "the fills match".
TEST(ExecutorBarOhlc, WithoutTheWindowTheOrderIsNotHeld)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);

  const BarRow& bar0 = tape()[0];
  clock.advanceTo(UnixNanos::fromRaw(bar0.endNs));
  exec.onBar(kSym, Price::fromDouble(bar0.open), Price::fromDouble(bar0.high),
             Price::fromDouble(bar0.low), Price::fromDouble(bar0.close));
  exec.submitOrder(marketBuy(kSym));

  const std::vector<FillRow> fills = toRows(exec.fills());
  ASSERT_EQ(fills.size(), 1u) << "an order submitted outside the window was held";
  EXPECT_DOUBLE_EQ(fills[0].price, bar0.close)
      << "outside the window the market has been walked to the close";
}

// reset() is what makes a second hand-driven run report that run. Without it
// a caller replaying two parameter sets through one executor reads the sum.
TEST(ExecutorBarOhlc, ResetMakesASecondRunReportThatRun)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);

  driveTape(clock, exec);
  const std::vector<FillRow> first = toRows(exec.fills());
  ASSERT_EQ(first.size(), 2u) << describe(first);

  exec.reset();
  EXPECT_TRUE(exec.fills().empty()) << "reset left the previous run's fills behind";

  clock.reset();
  driveTape(clock, exec);
  EXPECT_EQ(toRows(exec.fills()), first) << "the second run did not repeat the first";
}

// Low is walked before high, so the stop fills and the take-profit does not.
TEST(ExecutorBarOhlc, TheBracketHandDriveMatchesTheRunner)
{
  SimulatedClock clock;
  SimulatedExecutor exec(clock);

  bool sent = false;
  for (const auto& row : bracketTape())
  {
    clock.advanceTo(UnixNanos::fromRaw(row.endNs));
    exec.onBar(kSym, Price::fromDouble(row.open), Price::fromDouble(row.high),
               Price::fromDouble(row.low), Price::fromDouble(row.close));

    SimulatedExecutor::BarCallbackScope window(exec);
    if (!sent)
    {
      sent = true;
      exec.submitBracket(bracket(kSym));
    }
  }

  const BracketOutcome actual{toRows(exec.fills()),
                              static_cast<uint8_t>(exec.bracketStatus(kBracketId).state)};
  const BracketOutcome expected = runnerBracketRun();
  ASSERT_TRUE(actual == expected)
      << "runner:" << describe(expected.fills) << " state=" << int(expected.state)
      << "\nby hand:" << describe(actual.fills) << " state=" << int(actual.state);

  EXPECT_EQ(actual.state, static_cast<uint8_t>(BracketState::STOP_FILLED))
      << "the take-profit above the bar was reached before the stop below it";
  ASSERT_EQ(actual.fills.size(), 2u) << describe(actual.fills);
  EXPECT_DOUBLE_EQ(actual.fills[0].price, 100.0) << "the entry did not fill at the open";
  EXPECT_DOUBLE_EQ(actual.fills[1].price, 92.0)
      << "the stop did not print where the walk was when it triggered";
  EXPECT_NE(actual.fills[1].price, kTakeProfitPrice);
}
