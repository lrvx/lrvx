/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Every SignalType has to arrive at the C boundary as itself.
//
// The switch that fills LrvxSignal.order_type covered ten of the thirteen;
// OCO and the two liquidity signals fell into its default and came out as
// LRVX_SIGNAL_TYPE_MARKET with price 0 and quantity 0. A Python strategy can
// emit a liquidity signal, so a pre-trade gate filtering on notional waved
// them through and had nothing to tell them apart from a real market order by.
//
// The strategy side goes through BridgeStrategy directly because the C ABI
// has no emitter for these three; that is the same path
// python/strategy_bindings.h takes.

#include "lrvx/capi/bridge_strategy.h"
#include "lrvx/capi/lrvx_capi.h"
#include "lrvx/capi/order_type_names.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace
{

struct Seen
{
  std::vector<uint8_t> types;
  std::vector<double> prices;
  std::vector<double> quantities;
  std::vector<double> rangeLowers;
  std::vector<double> rangeUppers;
  std::vector<double> liquidities;
  std::vector<int> timesInForce;
  std::vector<int> flags;
};

void onSignal(void* ud, const LrvxSignal* s)
{
  auto* seen = static_cast<Seen*>(ud);
  seen->types.push_back(s->order_type);
  seen->prices.push_back(s->price);
  seen->quantities.push_back(s->quantity);
  seen->rangeLowers.push_back(s->range_lower);
  seen->rangeUppers.push_back(s->range_upper);
  seen->liquidities.push_back(s->liquidity);
  seen->timesInForce.push_back(s->time_in_force);
  seen->flags.push_back(s->flags);
}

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

void makeRunner(RunnerCtx& ctx, Seen& seen)
{
  ctx.registry = lrvx_registry_create();
  ASSERT_NE(ctx.registry, nullptr);
  ctx.symbol = lrvx_registry_add_symbol(ctx.registry, "test", "ETH-USDC", 0.01);

  LrvxStrategyCallbacks cb{};
  uint32_t syms[] = {ctx.symbol};
  ctx.strategy = lrvx_strategy_create(/*id=*/1, syms, 1, ctx.registry, cb);
  ASSERT_NE(ctx.strategy, nullptr);

  ctx.runner = lrvx_runner_create(ctx.registry, onSignal, &seen);
  ASSERT_NE(ctx.runner, nullptr);
  lrvx_runner_add_strategy(ctx.runner, ctx.strategy);
  lrvx_runner_start(ctx.runner);
}

lrvx::BridgeStrategy* bridge(LrvxStrategyHandle h)
{
  return static_cast<lrvx::BridgeStrategy*>(h);
}

}  // namespace

TEST(CapiSignalCodesTest, ProvideLiquidityIsNotReportedAsAMarketOrder)
{
  Seen seen;
  RunnerCtx ctx;
  makeRunner(ctx, seen);

  bridge(ctx.strategy)
      ->publicEmitProvideLiquidity(ctx.symbol, lrvx::Price::fromDouble(1800.0),
                                   lrvx::Price::fromDouble(2200.0),
                                   lrvx::Quantity::fromDouble(5.0));

  ASSERT_EQ(seen.types.size(), 1u);
  EXPECT_EQ(seen.types[0], LRVX_SIGNAL_TYPE_PROVIDE_LIQUIDITY);
  EXPECT_NE(seen.types[0], LRVX_SIGNAL_TYPE_MARKET);
}

TEST(CapiSignalCodesTest, WithdrawLiquidityIsNotReportedAsAMarketOrder)
{
  Seen seen;
  RunnerCtx ctx;
  makeRunner(ctx, seen);

  bridge(ctx.strategy)->publicEmitWithdrawLiquidity(ctx.symbol, lrvx::Quantity::fromDouble(5.0));

  ASSERT_EQ(seen.types.size(), 1u);
  EXPECT_EQ(seen.types[0], LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY);
}

// The gate that made the old behaviour dangerous: reject anything whose
// notional is above a limit. A liquidity signal carries no price and no
// quantity, so it passes -- but only a gate that can see the code knows
// that it should be looking at the range instead.
TEST(CapiSignalCodesTest, ALiquiditySignalIsDistinguishableFromZeroNotionalMarket)
{
  Seen seen;
  RunnerCtx ctx;
  makeRunner(ctx, seen);

  bridge(ctx.strategy)
      ->publicEmitProvideLiquidity(ctx.symbol, lrvx::Price::fromDouble(1800.0),
                                   lrvx::Price::fromDouble(2200.0),
                                   lrvx::Quantity::fromDouble(5.0));
  lrvx_emit_market_buy(ctx.strategy, ctx.symbol, lrvx_quantity_from_double(1.0));

  ASSERT_EQ(seen.types.size(), 2u);
  EXPECT_NE(seen.types[0], seen.types[1]);
  EXPECT_EQ(seen.types[1], LRVX_SIGNAL_TYPE_MARKET);
  EXPECT_NEAR(seen.quantities[1], 1.0, 1e-9);
}

// The code told a gate this wasn't a market order; it still couldn't see
// the range or the size, because LrvxSignal.price / .quantity carry
// nothing for these two types and nothing else crossed the boundary.
TEST(CapiSignalCodesTest, ProvideLiquidityCarriesRangeAndAmountAcrossTheBoundary)
{
  Seen seen;
  RunnerCtx ctx;
  makeRunner(ctx, seen);

  bridge(ctx.strategy)
      ->publicEmitProvideLiquidity(ctx.symbol, lrvx::Price::fromDouble(1800.0),
                                   lrvx::Price::fromDouble(2200.0),
                                   lrvx::Quantity::fromDouble(5.0));

  ASSERT_EQ(seen.types.size(), 1u);
  EXPECT_EQ(seen.types[0], LRVX_SIGNAL_TYPE_PROVIDE_LIQUIDITY);
  EXPECT_NEAR(seen.rangeLowers[0], 1800.0, 1e-9);
  EXPECT_NEAR(seen.rangeUppers[0], 2200.0, 1e-9);
  EXPECT_NEAR(seen.liquidities[0], 5.0, 1e-9);
}

TEST(CapiSignalCodesTest, WithdrawLiquidityCarriesAmountAcrossTheBoundary)
{
  Seen seen;
  RunnerCtx ctx;
  makeRunner(ctx, seen);

  bridge(ctx.strategy)->publicEmitWithdrawLiquidity(ctx.symbol, lrvx::Quantity::fromDouble(5.0));

  ASSERT_EQ(seen.types.size(), 1u);
  EXPECT_EQ(seen.types[0], LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY);
  EXPECT_NEAR(seen.liquidities[0], 5.0, 1e-9);
  // Withdraw has no upper bound; both C++ Signal and the wire struct leave
  // it at zero.
  EXPECT_NEAR(seen.rangeUppers[0], 0.0, 1e-9);
}

// The codes and bits are those of LrvxOrder.
TEST(CapiSignalCodesTest, TimeInForceAndFlagsCrossTheBoundary)
{
  using lrvx::Price;
  using lrvx::Quantity;
  using lrvx::Side;
  using lrvx::Signal;
  using lrvx::TimeInForce;
  constexpr int kReduceOnly = 0x01;
  constexpr int kPostOnly = 0x04;

  Seen seen;
  RunnerCtx ctx;
  makeRunner(ctx, seen);
  const LrvxStrategyHandle s = ctx.strategy;
  const uint32_t symbol = ctx.symbol;
  const int64_t price = lrvx_price_from_double(1900.0);
  const int64_t qty = lrvx_quantity_from_double(2.0);
  const Price limitPrice = Price::fromDouble(1900.0);
  const Quantity two = Quantity::fromDouble(2.0);

  const auto expectLast = [&](uint8_t type, int tif, int flags, const std::string& what)
  {
    ASSERT_FALSE(seen.types.empty()) << what;
    EXPECT_EQ(int{seen.types.back()}, int{type}) << what;
    EXPECT_EQ(seen.timesInForce.back(), tif) << what;
    EXPECT_EQ(seen.flags.back(), flags) << what;
  };

  size_t sent = 0;
  for (const TimeInForce tif : {TimeInForce::GTC, TimeInForce::IOC, TimeInForce::FOK,
                                TimeInForce::GTD, TimeInForce::POST_ONLY})
  {
    const int code = static_cast<int>(tif);
    lrvx_emit_limit_buy_tif(s, symbol, price, qty, static_cast<uint8_t>(tif));
    expectLast(LRVX_SIGNAL_TYPE_LIMIT, code, 0, "buy, time in force " + std::to_string(code));
    lrvx_emit_limit_sell_tif(s, symbol, price, qty, static_cast<uint8_t>(tif));
    expectLast(LRVX_SIGNAL_TYPE_LIMIT, code, 0, "sell, time in force " + std::to_string(code));
    sent += 2;
    ASSERT_EQ(seen.types.size(), sent);

    for (const int flags : {0, kReduceOnly, kPostOnly, kReduceOnly | kPostOnly})
    {
      uint64_t id = 1'000'000;
      const std::pair<Signal, uint8_t> signals[] = {
          {Signal::limitSell(symbol, limitPrice, two, id), LRVX_SIGNAL_TYPE_LIMIT},
          {Signal::marketSell(symbol, two, id), LRVX_SIGNAL_TYPE_MARKET},
          {Signal::stopMarket(symbol, Side::SELL, limitPrice, two, id),
           LRVX_SIGNAL_TYPE_STOP_MARKET},
          {Signal::oco(symbol, Side::SELL, limitPrice, Price::fromDouble(2000.0), two, id),
           LRVX_SIGNAL_TYPE_OCO},
      };
      for (const auto& [plain, type] : signals)
      {
        Signal signal = plain;
        signal.withTimeInForce(tif)
            .withReduceOnly((flags & kReduceOnly) != 0)
            .withPostOnly((flags & kPostOnly) != 0);
        bridge(s)->emit(signal);
        expectLast(type, code, flags,
                   "type " + std::to_string(type) + ", time in force " + std::to_string(code) +
                       ", flags " + std::to_string(flags));
        ++sent;
      }
      ASSERT_EQ(seen.types.size(), sent);
    }
  }

  const uint64_t id = lrvx_emit_limit_buy(s, symbol, price, qty);
  expectLast(LRVX_SIGNAL_TYPE_LIMIT, 0, 0, "a plain limit order");
  lrvx_emit_cancel(s, id);
  expectLast(LRVX_SIGNAL_TYPE_CANCEL, 0, 0, "a cancel");
}

TEST(CapiSignalCodesTest, ClosingAPositionCrossesTheBoundaryAsReduceOnly)
{
  for (const double held : {0.0, 2.0, -3.0})
  {
    SCOPED_TRACE(held);
    Seen seen;
    RunnerCtx ctx;
    makeRunner(ctx, seen);
    ASSERT_EQ(lrvx_runner_seed_position(ctx.runner, ctx.strategy, ctx.symbol,
                                        lrvx_quantity_from_double(held),
                                        lrvx_price_from_double(1900.0)),
              1);

    const uint64_t id = lrvx_emit_close_position(ctx.strategy, ctx.symbol);
    if (held == 0.0)
    {
      EXPECT_EQ(id, 0u);
      EXPECT_TRUE(seen.types.empty());
      continue;
    }
    EXPECT_NE(id, 0u);
    ASSERT_EQ(seen.types.size(), 1u);
    EXPECT_EQ(seen.types[0], LRVX_SIGNAL_TYPE_MARKET);
    EXPECT_NEAR(seen.quantities[0], std::abs(held), 1e-9);
    EXPECT_EQ(seen.flags[0], 0x01);
    EXPECT_EQ(seen.timesInForce[0], 0);
  }
}

TEST(CapiSignalCodesTest, EveryCodeHasAName)
{
  using lrvx::capi::signalTypeName;
  EXPECT_STREQ(signalTypeName(LRVX_SIGNAL_TYPE_ICEBERG), "iceberg");
  EXPECT_STREQ(signalTypeName(LRVX_SIGNAL_TYPE_OCO), "oco");
  EXPECT_STREQ(signalTypeName(LRVX_SIGNAL_TYPE_PROVIDE_LIQUIDITY), "provide_liquidity");
  EXPECT_STREQ(signalTypeName(LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY), "withdraw_liquidity");
  EXPECT_STREQ(signalTypeName(LRVX_SIGNAL_TYPE_WITHDRAW_LIQUIDITY + 1), "unknown");
}

TEST(CapiBarCodes, GapCloseReasonCrossesTheAbiAsByteOne)
{
  struct BarSeen
  {
    int calls = 0;
    uint8_t closeReason = 255;
  };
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
      << "a gap bar must not arrive wearing Forced's byte";
}
