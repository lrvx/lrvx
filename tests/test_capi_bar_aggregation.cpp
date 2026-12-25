/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// lrvx_aggregate_renko_bars() is the one bar-aggregation C function that can
// close more than one bar per input trade: a trade that gaps past several
// brick widths closes the brick that was forming and also synthesizes the
// bricks in between. Every binding that calls it (Node, QuickJS) used to
// size its output buffer to the trade count, matching what every other
// aggregate_* function needs -- a safe assumption for them, since they never
// emit more than one bar per trade, but not for Renko once gap synthesis
// landed. This pins the contract the bindings now rely on: the function
// reports the true bar count even when it exceeds `max_bars`, and writes
// only as many bars as fit, so a caller comparing the return value against
// its buffer size knows to retry with more room instead of reading (or, as
// in Node's case, walking off the end of) a buffer that was too small.

#include "lrvx/aggregator/bar.h"
#include "lrvx/capi/lrvx_capi.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace
{

// A trade sequence with a single gap from 100 to 155 at a brick size of 10:
// 5.5 brick-widths, so 5 complete bricks close (the real one plus 4
// synthesized) and a new bar is left open at 155.
struct GapTape
{
  std::vector<int64_t> ts{0, 1'000'000'000};
  std::vector<double> px{100.0, 155.0};
  std::vector<double> qty{1.0, 1.0};
  std::vector<uint8_t> isBuy{1, 1};
};

}  // namespace

// Sizing bars_out to the trade count -- the assumption every other
// aggregate_* function makes safe -- undercounts Renko once a gap spans
// several bricks. The call must not overrun bars_out (bounds-checked
// inside doAggregateC), but it must still report the true total so the
// caller can tell the result was truncated.
TEST(CapiBarAggregationTest, RenkoReportsTrueCountEvenWhenBufferIsTooSmall)
{
  GapTape tape;
  const auto n = static_cast<uint32_t>(tape.ts.size());

  std::vector<LrvxBar> bars(n);  // sized the way every non-Renko caller does
  const uint32_t count = lrvx_aggregate_renko_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                                   tape.isBuy.data(), tape.ts.size(), 10.0, bars.data(), n);

  EXPECT_GT(count, n) << "the 5.5-brick gap should report more bars than there were trades (2)";
  EXPECT_EQ(count, 5u) << "1 real brick + 4 synthesized bricks";
}

// Retrying with a buffer sized to the reported count -- the fix applied to
// the Node and QuickJS bindings -- recovers every bar, in the right order
// and with the right prices.
TEST(CapiBarAggregationTest, RenkoRetryWithReportedCountRecoversAllBars)
{
  GapTape tape;
  const auto n = static_cast<uint32_t>(tape.ts.size());

  std::vector<LrvxBar> firstPass(n);
  uint32_t count = lrvx_aggregate_renko_bars(tape.ts.data(), tape.px.data(), tape.qty.data(), tape.isBuy.data(),
                                             tape.ts.size(), 10.0, firstPass.data(), n);
  ASSERT_GT(count, n);

  std::vector<LrvxBar> bars(count);
  const uint32_t recount = lrvx_aggregate_renko_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                                     tape.isBuy.data(), tape.ts.size(), 10.0, bars.data(), count);

  ASSERT_EQ(recount, count);
  ASSERT_EQ(bars.size(), 5u);

  static constexpr double kScale = 1e8;
  // The brick that was forming closes at the boundary the gapping trade
  // crossed (110), not at the price it held before that trade was applied.
  EXPECT_DOUBLE_EQ(bars[0].open_raw / kScale, 100.0);
  EXPECT_DOUBLE_EQ(bars[0].close_raw / kScale, 110.0);

  const double expectedOpens[] = {110.0, 120.0, 130.0, 140.0};
  const double expectedCloses[] = {120.0, 130.0, 140.0, 150.0};
  for (int i = 0; i < 4; ++i)
  {
    EXPECT_DOUBLE_EQ(bars[i + 1].open_raw / kScale, expectedOpens[i]) << "brick " << i;
    EXPECT_DOUBLE_EQ(bars[i + 1].close_raw / kScale, expectedCloses[i]) << "brick " << i;
  }
}

// The other five aggregators never emit more than one bar per trade, so
// sizing bars_out to the trade count must remain exactly enough for them --
// this is the invariant the bindings still lean on for everything but Renko.
TEST(CapiBarAggregationTest, NonRenkoAggregatorsNeverExceedTradeCount)
{
  GapTape tape;
  const auto n = static_cast<uint32_t>(tape.ts.size());
  std::vector<LrvxBar> bars(n);

  EXPECT_LE(lrvx_aggregate_time_bars(tape.ts.data(), tape.px.data(), tape.qty.data(), tape.isBuy.data(),
                                     tape.ts.size(), 1.0, bars.data(), n),
            n);
  EXPECT_LE(lrvx_aggregate_volume_bars(tape.ts.data(), tape.px.data(), tape.qty.data(), tape.isBuy.data(),
                                       tape.ts.size(), 0.5, bars.data(), n),
            n);
  EXPECT_LE(lrvx_aggregate_range_bars(tape.ts.data(), tape.px.data(), tape.qty.data(), tape.isBuy.data(),
                                      tape.ts.size(), 10.0, bars.data(), n),
            n);
}

// The C path runs its own copy of the close logic (doAggregateC), so the brick
// geometry has to be pinned here as well: brick size 10 over 100, 95, 111
// closes one brick, 100 -> 110, pointing up. The C aggregator emitted the bar
// before applying the crossing trade, so it reported 100 -> 95.
TEST(CapiBarAggregationTest, RenkoBrickClosesAtTheBrickBoundary)
{
  const std::vector<int64_t> ts{0, 1'000'000'000, 2'000'000'000};
  const std::vector<double> px{100.0, 95.0, 111.0};
  const std::vector<double> qty{1.0, 1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1, 1};

  std::vector<LrvxBar> bars(8);
  const uint32_t count = lrvx_aggregate_renko_bars(ts.data(), px.data(), qty.data(), isBuy.data(),
                                                   ts.size(), 10.0, bars.data(), 8);

  ASSERT_EQ(count, 1u);
  static constexpr double kScale = 1e8;
  EXPECT_DOUBLE_EQ(bars[0].open_raw / kScale, 100.0);
  EXPECT_DOUBLE_EQ(bars[0].close_raw / kScale, 110.0);
  EXPECT_GT(bars[0].close_raw, bars[0].open_raw) << "the move was up";
  EXPECT_EQ(bars[0].trade_count, 3u) << "the crossing trade belongs to the brick it completed";
  // The high is the boundary the brick closed on, not the 111 the crossing
  // trade printed; the low is the retracement that really traded.
  EXPECT_DOUBLE_EQ(bars[0].high_raw / kScale, 110.0);
  EXPECT_DOUBLE_EQ(bars[0].low_raw / kScale, 95.0);
}

// Two trades, brick size 0.01, a jump from 1.00 to 1000.00: 99,900 brick
// widths. doAggregateC bounds what it *writes* to bars_out, but the bricks are
// still all materialized -- gapBricks() builds a vector of them first -- so the
// work done by one call still scales with how far the price moved. The count
// the function reports is the number of bricks it produced, and it must be
// bounded by a constant.
TEST(CapiBarAggregationTest, RenkoGapIsBounded)
{
  const std::vector<int64_t> ts{0, 1'000'000'000};
  const std::vector<double> px{1.0, 1000.0};
  const std::vector<double> qty{1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1};

  std::vector<LrvxBar> bars(4);
  const uint32_t count = lrvx_aggregate_renko_bars(ts.data(), px.data(), qty.data(), isBuy.data(),
                                                   ts.size(), 0.01, bars.data(), 4);

  EXPECT_LE(count, 1024u) << "one trade produced " << count << " bricks";
}

// closeAndReopen divides by the raw brick size. A size below one raw price unit
// rounds to zero on the way there, and a negative one closes a bar on every
// trade, so all three are refused before a trade is read.
TEST(CapiBarAggregationTest, RenkoRefusesABrickSizeBelowOneRawPriceUnit)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);

  const std::pair<double, const char*> sizes[] = {{0.0, "got 0"}, {-10.0, "got -10"}, {4e-9, "got 4e-09"}};
  for (const auto& [size, got] : sizes)
  {
    lrvx_clear_last_error();
    EXPECT_EQ(lrvx_aggregate_renko_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                        tape.isBuy.data(), tape.ts.size(), size, bars.data(), 8),
              0u)
        << size;
    const std::string message = lrvx_last_error_message();
    EXPECT_NE(message.find("brick_size"), std::string::npos) << message;
    EXPECT_NE(message.find(got), std::string::npos) << message;
  }
}

// The limit of that rule: one raw price unit is a brick like any other.
TEST(CapiBarAggregationTest, RenkoTakesABrickSizeOfOneRawPriceUnit)
{
  const std::vector<int64_t> ts{0, 1'000'000'000};
  const std::vector<double> px{1.0, 1.00000002};
  const std::vector<double> qty{1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1};

  std::vector<LrvxBar> bars(4);
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_aggregate_renko_bars(ts.data(), px.data(), qty.data(), isBuy.data(), ts.size(),
                                      1e-8, bars.data(), 4),
            2u);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lrvx_last_error_message();
}

// A tick count, a volume threshold or a range size of zero makes the close test
// hold on every trade, so each trade after the first would close a bar. The
// raw size is what is checked, as for Renko.
TEST(CapiBarAggregationTest, TickRefusesACountOfZero)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_aggregate_tick_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                     tape.isBuy.data(), tape.ts.size(), 0, bars.data(), 8),
            0u);
  const std::string message = lrvx_last_error_message();
  EXPECT_NE(message.find("tick_count"), std::string::npos) << message;
  EXPECT_NE(message.find("got 0"), std::string::npos) << message;
}

TEST(CapiBarAggregationTest, VolumeRefusesAThresholdBelowOneRawUnit)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);

  const std::pair<double, const char*> sizes[] = {{0.0, "got 0"}, {-5.0, "got -5"}, {4e-9, "got 4e-09"}};
  for (const auto& [size, got] : sizes)
  {
    lrvx_clear_last_error();
    EXPECT_EQ(lrvx_aggregate_volume_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                         tape.isBuy.data(), tape.ts.size(), size, bars.data(), 8),
              0u)
        << size;
    const std::string message = lrvx_last_error_message();
    EXPECT_NE(message.find("volume_threshold"), std::string::npos) << message;
    EXPECT_NE(message.find(got), std::string::npos) << message;
  }
}

TEST(CapiBarAggregationTest, RangeRefusesASizeBelowOneRawPriceUnit)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);

  const std::pair<double, const char*> sizes[] = {{0.0, "got 0"}, {-1.0, "got -1"}, {4e-9, "got 4e-09"}};
  for (const auto& [size, got] : sizes)
  {
    lrvx_clear_last_error();
    EXPECT_EQ(lrvx_aggregate_range_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                        tape.isBuy.data(), tape.ts.size(), size, bars.data(), 8),
              0u)
        << size;
    const std::string message = lrvx_last_error_message();
    EXPECT_NE(message.find("range_size"), std::string::npos) << message;
    EXPECT_NE(message.find(got), std::string::npos) << message;
  }
}

// The limit of that rule: the smallest size of each policy still makes bars.
TEST(CapiBarAggregationTest, TickVolumeAndRangeTakeTheSmallestSize)
{
  const std::vector<int64_t> ts{0, 1'000'000'000, 2'000'000'000};
  const std::vector<double> px{1.0, 1.00000001, 1.00000002};
  const std::vector<double> qty{1.0, 1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1, 1};

  std::vector<LrvxBar> bars(4);
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_aggregate_tick_bars(ts.data(), px.data(), qty.data(), isBuy.data(), ts.size(), 1,
                                     bars.data(), 4),
            2u);
  EXPECT_EQ(lrvx_aggregate_volume_bars(ts.data(), px.data(), qty.data(), isBuy.data(), ts.size(),
                                       1e-8, bars.data(), 4),
            2u);
  // The first bar needs its second trade to span one raw price unit.
  EXPECT_EQ(lrvx_aggregate_range_bars(ts.data(), px.data(), qty.data(), isBuy.data(), ts.size(),
                                      1e-8, bars.data(), 4),
            1u);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lrvx_last_error_message();
}

// doAggregateC is the third copy of the close path and the one every binding
// beyond Python goes through, so the late-trade rule has to hold here too:
// the [60,120) bar must not take its close from a trade stamped inside
// [0,60). Same tape as TimeBarLateTradeTest in test_bar_aggregator_semantics.
//
// The C entry points return bar values only -- there is no late-trade counter
// in this ABI (LrvxBar carries none and no lrvx_aggregate_* function reports
// one) -- so the drop is asserted through the bar it would otherwise corrupt,
// not through a count.
TEST(CapiBarAggregationTest, TimeBarDropsATradeFromAClosedBucket)
{
  const std::vector<int64_t> ts{60'000'000'000, 90'000'000'000, 30'000'000'000, 120'000'000'000};
  const std::vector<double> px{100.0, 105.0, 90.0, 106.0};
  const std::vector<double> qty{1.0, 1.0, 1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1, 1, 1};

  std::vector<LrvxBar> bars(8);
  const uint32_t count = lrvx_aggregate_time_bars(ts.data(), px.data(), qty.data(), isBuy.data(),
                                                  ts.size(), 60.0, bars.data(), 8);

  ASSERT_EQ(count, 1u);
  static constexpr double kScale = 1e8;
  EXPECT_EQ(bars[0].start_time_ns, 60'000'000'000);
  EXPECT_DOUBLE_EQ(bars[0].close_raw / kScale, 105.0) << "the late 90 must not become the close";
  EXPECT_DOUBLE_EQ(bars[0].high_raw / kScale, 105.0);
  EXPECT_DOUBLE_EQ(bars[0].low_raw / kScale, 100.0);
  EXPECT_EQ(bars[0].trade_count, 2u);
  EXPECT_DOUBLE_EQ(bars[0].volume_raw / kScale, 100.0 + 105.0);
}

// The limit of that rule, through the same path: a trade that arrives out of
// order but still belongs to the live bucket is ordinary data.
TEST(CapiBarAggregationTest, TimeBarFoldsAnOutOfOrderTradeFromTheLiveBucket)
{
  const std::vector<int64_t> ts{60'000'000'000, 90'000'000'000, 65'000'000'000, 120'000'000'000};
  const std::vector<double> px{100.0, 105.0, 103.0, 106.0};
  const std::vector<double> qty{1.0, 1.0, 1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1, 1, 1};

  std::vector<LrvxBar> bars(8);
  const uint32_t count = lrvx_aggregate_time_bars(ts.data(), px.data(), qty.data(), isBuy.data(),
                                                  ts.size(), 60.0, bars.data(), 8);

  ASSERT_EQ(count, 1u);
  static constexpr double kScale = 1e8;
  EXPECT_DOUBLE_EQ(bars[0].close_raw / kScale, 103.0);
  EXPECT_EQ(bars[0].trade_count, 3u);
}

// alignToUnixInterval divides by the interval in nanoseconds. An interval below
// one nanosecond is zero by then, a negative one gives bars that mean nothing,
// and NaN, infinity or an interval past int64_t nanoseconds cannot be converted
// at all, so all six are refused before a trade is read.
TEST(CapiBarAggregationTest, TimeBarsRefuseAnIntervalBelowOneNanosecond)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);

  const std::pair<double, const char*> intervals[] = {{0.0, "got 0"},
                                                      {-60.0, "got -60"},
                                                      {1e-10, "got 1e-10"},
                                                      {std::numeric_limits<double>::quiet_NaN(), "got nan"},
                                                      {std::numeric_limits<double>::infinity(), "got inf"},
                                                      {1e10, "got 1e+10"}};
  for (const auto& [interval, got] : intervals)
  {
    lrvx_clear_last_error();
    EXPECT_EQ(lrvx_aggregate_time_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                       tape.isBuy.data(), tape.ts.size(), interval, bars.data(), 8),
              0u)
        << interval;
    const std::string message = lrvx_last_error_message();
    EXPECT_NE(message.find("interval_seconds"), std::string::npos) << message;
    EXPECT_NE(message.find(got), std::string::npos) << message;
  }
}

// The limit of that rule: one microsecond is an interval like any other.
TEST(CapiBarAggregationTest, TimeBarsTakeAnIntervalOfOneMicrosecond)
{
  const std::vector<int64_t> ts{0, 1'000, 2'000};
  const std::vector<double> px{1.0, 2.0, 3.0};
  const std::vector<double> qty{1.0, 1.0, 1.0};
  const std::vector<uint8_t> isBuy{1, 1, 1};

  std::vector<LrvxBar> bars(4);
  lrvx_clear_last_error();
  ASSERT_EQ(lrvx_aggregate_time_bars(ts.data(), px.data(), qty.data(), isBuy.data(), ts.size(),
                                     1e-6, bars.data(), 4),
            2u);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lrvx_last_error_message();
  EXPECT_EQ(bars[0].start_time_ns, 0);
  EXPECT_EQ(bars[1].start_time_ns, 1'000);
}

// LrvxBarData::close_reason is documented in lrvx_capi.h as 0=Threshold,
// 1=Gap, 2=Forced, 3=Warmup, and the byte crosses the boundary twice: in
// through lrvx_runner_on_bar, out through the on_bar callback, converted to
// lrvx::BarCloseReason and back on the way. Renumbering the enumerator moves
// what a Gap bar looks like on the wire -- and on disk, where MmapBarWriter
// writes the same byte -- without any symbolic comparison noticing.
namespace
{

struct BarSeen
{
  int calls = 0;
  uint8_t closeReason = 255;
};

struct RunnerCtx
{
  LrvxRegistryHandle registry{nullptr};
  LrvxStrategyHandle strategy{nullptr};
  LrvxRunnerHandle runner{nullptr};
  uint32_t symbol{0};

  ~RunnerCtx()
  {
    if (runner != nullptr)
    {
      lrvx_runner_stop(runner);
      lrvx_runner_destroy(runner);
    }
    if (strategy != nullptr)
    {
      lrvx_strategy_destroy(strategy);
    }
    if (registry != nullptr)
    {
      lrvx_registry_destroy(registry);
    }
  }
};

}  // namespace

TEST(CapiBarAggregationTest, GapCloseReasonCrossesTheAbiAsByteOne)
{
  BarSeen seen;

  RunnerCtx ctx;
  ctx.registry = lrvx_registry_create();
  ASSERT_NE(ctx.registry, nullptr);
  ctx.symbol = lrvx_registry_add_symbol(ctx.registry, "test", "BTC-USDT", 0.01);

  LrvxStrategyCallbacks cb{};
  cb.user_data = &seen;
  cb.on_bar = +[](void* ud, const LrvxSymbolContext*, const LrvxBarData* bar)
  {
    auto* st = static_cast<BarSeen*>(ud);
    ++st->calls;
    st->closeReason = bar->close_reason;
  };

  uint32_t syms[] = {ctx.symbol};
  ctx.strategy = lrvx_strategy_create(/*id=*/1, syms, 1, ctx.registry, cb);
  ASSERT_NE(ctx.strategy, nullptr);

  ctx.runner = lrvx_runner_create(ctx.registry, nullptr, nullptr);
  ASSERT_NE(ctx.runner, nullptr);
  lrvx_runner_add_strategy(ctx.runner, ctx.strategy);
  lrvx_runner_start(ctx.runner);

  lrvx_runner_on_bar(ctx.runner, ctx.symbol, /*bar_type=*/3 /* Renko */,
                     /*bar_type_param=*/10, /*open=*/100.0, /*high=*/1000.0, /*low=*/100.0,
                     /*close=*/1000.0, /*volume=*/0.0, /*buy_volume=*/0.0,
                     /*start_time_ns=*/1'000'000'000, /*end_time_ns=*/1'000'000'000,
                     static_cast<uint8_t>(lrvx::BarCloseReason::Gap));

  ASSERT_EQ(seen.calls, 1);
  EXPECT_EQ(seen.closeReason, 1u) << "lrvx_capi.h documents Gap as close_reason 1";
  EXPECT_NE(seen.closeReason, static_cast<uint8_t>(lrvx::BarCloseReason::Forced))
      << "a gap bar must not reach a binding wearing Forced's byte";
}

// An interval that converts to zero nanoseconds would divide by zero when
// the first trade is aligned to its bucket. Non-finite and oversized values
// cannot be converted to an int64_t duration safely either.
TEST(CapiBarAggregationTest, HeikinAshiRefusesInvalidIntervals)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);
  const double intervals[] = {0.0, -60.0, 1e-10, std::nextafter(1e-9, 0.0), 1e10, 0x1p63 / 1e9,
                              std::numeric_limits<double>::quiet_NaN(),
                              std::numeric_limits<double>::infinity(),
                              -std::numeric_limits<double>::infinity()};
  for (const double interval : intervals)
  {
    lrvx_clear_last_error();
    EXPECT_EQ(lrvx_aggregate_heikin_ashi_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                              tape.isBuy.data(), tape.ts.size(), interval, bars.data(), 8),
              0u)
        << interval;
    const std::string message = lrvx_last_error_message();
    EXPECT_NE(message.find("interval_seconds"), std::string::npos) << message;
    const auto pos = message.find("got ");
    EXPECT_NE(pos, std::string::npos) << message;
    if (pos != std::string::npos)
    {
      const double reported = std::stod(message.substr(pos + 4));
      if (std::isnan(interval))
      {
        EXPECT_TRUE(std::isnan(reported));
      }
      else
      {
        EXPECT_EQ(reported, interval);
      }
    }
  }
}

TEST(CapiBarAggregationTest, HeikinAshiAcceptsNanosecondAndMicrosecondIntervals)
{
  const GapTape tape;
  std::vector<LrvxBar> bars(8);
  for (const double interval : {1e-9, 1e-6})
  {
    lrvx_clear_last_error();
    EXPECT_EQ(lrvx_aggregate_heikin_ashi_bars(tape.ts.data(), tape.px.data(), tape.qty.data(),
                                              tape.isBuy.data(), tape.ts.size(), interval, bars.data(), 8),
              1u)
        << interval;
  }
}
