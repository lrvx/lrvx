/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The reason a bar closed separates a bar the threshold closed from one a
// flush forced out. It reaches LrvxBar by two separate writers: the batch
// aggregation, and the ring a strategy reads its closed bars back from.

#include "lrvx/capi/lrvx_capi.h"

#include "lrvx/aggregator/events/bar_event.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>

using namespace lrvx;

namespace
{
constexpr int64_t kMinuteNs = 60'000'000'000LL;
}  // namespace

TEST(CapiBarCloseReason, AggregatedBarsCarryIt)
{
  const int64_t ts[] = {0, 30'000'000'000LL, 61'000'000'000LL, 91'000'000'000LL,
                        121'000'000'000LL};
  const double px[] = {100.0, 101.0, 102.0, 103.0, 104.0};
  const double qty[] = {1.0, 1.0, 1.0, 1.0, 1.0};
  const uint8_t isBuy[] = {1, 1, 1, 1, 1};

  // Poisoned, so "never written" reads differently from "written as Threshold".
  LrvxBar bars[8];
  std::memset(bars, 0xFF, sizeof(bars));
  const uint32_t n = lrvx_aggregate_time_bars(ts, px, qty, isBuy, 5, 60.0, bars, 8);
  ASSERT_GE(n, 1u);
  for (uint32_t i = 0; i < n; ++i)
  {
    EXPECT_EQ(bars[i].close_reason, static_cast<uint8_t>(BarCloseReason::Threshold))
        << "bar " << i << " reports a close reason the aggregator never set";
  }
}

TEST(CapiTimeBars, ATradeFromAClosedBucketIsDropped)
{
  // The third trade belongs to the bucket the second one closed.
  const int64_t ts[] = {10'000'000'000LL, 61'000'000'000LL, 30'000'000'000LL, 121'000'000'000LL};
  const double px[] = {100.0, 102.0, 500.0, 104.0};
  const double qty[] = {1.0, 1.0, 1.0, 1.0};
  const uint8_t isBuy[] = {1, 1, 1, 1};

  LrvxBar bars[4]{};
  ASSERT_EQ(lrvx_aggregate_time_bars(ts, px, qty, isBuy, 4, 60.0, bars, 4), 2u);
  EXPECT_EQ(bars[1].start_time_ns, kMinuteNs);
  EXPECT_EQ(bars[1].trade_count, 1u) << "the late trade was folded into the live bar";
  EXPECT_EQ(bars[1].high_raw, Price::fromDouble(102.0).raw());
}

TEST(CapiBarCloseReason, AClosedBarReadBackCarriesIt)
{
  LrvxRegistryHandle registry = lrvx_registry_create();
  ASSERT_NE(registry, nullptr);
  const uint32_t symbol = lrvx_registry_add_symbol(registry, "test", "BTCUSDT", 0.01);

  LrvxStrategyCallbacks callbacks{};
  const uint32_t symbols[] = {symbol};
  LrvxStrategyHandle strategy = lrvx_strategy_create(1, symbols, 1, registry, callbacks);
  ASSERT_NE(strategy, nullptr);

  LrvxRunnerHandle runner = lrvx_runner_create(registry, nullptr, nullptr);
  ASSERT_NE(runner, nullptr);
  lrvx_runner_add_strategy(runner, strategy);
  lrvx_runner_start(runner);

  // 2 = Forced, the reason a flush gives a bar. Deliberately not 0
  // (Threshold), which a struct nobody wrote also reports.
  const uint8_t kForced = static_cast<uint8_t>(BarCloseReason::Forced);
  const uint64_t param = static_cast<uint64_t>(kMinuteNs);
  lrvx_runner_on_bar(runner, symbol, /*bar_type=time=*/0, param, 100.0, 101.0, 99.0, 100.5,
                     10.0, 6.0, 0, kMinuteNs, kForced);

  // Poisoned, so "never written" reads differently from "written as Threshold".
  LrvxBar last;
  std::memset(&last, 0xFF, sizeof(last));
  ASSERT_EQ(lrvx_strategy_last_closed_bar(strategy, symbol, 0, param, &last), 1u)
      << "the bar never reached the strategy's ring";
  EXPECT_EQ(last.close_raw, Price::fromDouble(100.5).raw()) << "wrong bar came back";
  EXPECT_EQ(last.close_reason, kForced)
      << "lrvx_strategy_last_closed_bar hands back a bar whose close_reason it "
         "never wrote (0xFF is the caller's own poison, 0 is Threshold)";

  LrvxBar ring[4];
  std::memset(ring, 0xFF, sizeof(ring));
  const uint32_t n = lrvx_strategy_last_n_closed_bars(strategy, symbol, 0, param, ring, 4);
  ASSERT_EQ(n, 1u);
  EXPECT_EQ(ring[0].close_reason, kForced)
      << "lrvx_strategy_last_n_closed_bars drops the reason its single-bar sibling carries";

  lrvx_runner_stop(runner);
  lrvx_runner_destroy(runner);
  lrvx_strategy_destroy(strategy);
  lrvx_registry_destroy(registry);
}
