/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The C API's CSV reader (lrvx_backtest_runner_run_csv, and runCsv in Node on
// top of it) under a comma locale: a program that called
// setlocale(LC_ALL, "") for a German or French user got "100.75" read as 100,
// so orders filled at other prices. The closes now reach the strategy exactly.

#include "lrvx/capi/lrvx_capi.h"
#include "lrvx/testing/comma_locale.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace
{

void recordPrice(void* ud, const LrvxSymbolContext*, const LrvxTradeData* t)
{
  static_cast<std::vector<int64_t>*>(ud)->push_back(t->price_raw);
}

std::vector<int64_t> closesSeenByTheStrategy(const std::string& csv)
{
  LrvxRegistryHandle reg = lrvx_registry_create();
  EXPECT_EQ(lrvx_registry_add_symbol(reg, "test", "AAA", 0.0001), 1u);
  LrvxBacktestRunnerHandle btr = lrvx_backtest_runner_create(reg, 0.0, 10'000.0);
  std::vector<int64_t> prices;
  LrvxStrategyCallbacks cb{};
  cb.on_trade = recordPrice;
  cb.user_data = &prices;
  uint32_t syms[] = {1};
  LrvxStrategyHandle strategy = lrvx_strategy_create(1, syms, 1, reg, cb);
  lrvx_backtest_runner_set_strategy(btr, strategy);
  lrvx_clear_last_error();
  LrvxBacktestStats stats{};
  EXPECT_EQ(lrvx_backtest_runner_run_csv(btr, csv.c_str(), "AAA", &stats), 1)
      << lrvx_last_error_message();
  lrvx_backtest_runner_destroy(btr);
  lrvx_strategy_destroy(strategy);
  lrvx_registry_destroy(reg);
  return prices;
}

}  // namespace

TEST(CapiDecimalLocale, RunCsvReadsClosesUnderACommaLocale)
{
  const auto dir = std::filesystem::temp_directory_path() /
                   ("lrvx_capi_decimal_locale_" + std::to_string(std::random_device{}()));
  std::filesystem::create_directories(dir);
  const std::string csv = (dir / "bars.csv").string();
  {
    std::ofstream f(csv);
    f << "timestamp,open,high,low,close,volume\n"
      << "1767225600,100.5,101.75,99.25,100.75,1.5\n"
      << "1767225660,100.75,102.5,100.25,101.25,2.25\n"
      << "1767225720,101.25,101.5,100.0,1.0e2,3\n";
  }

  lrvx::testing::ScopedCommaLocale comma;
  LRVX_REQUIRE_COMMA_LOCALE(comma);
  const std::vector<int64_t> want = {10'075'000'000, 10'125'000'000, 10'000'000'000};
  EXPECT_EQ(closesSeenByTheStrategy(csv), want);
  std::filesystem::remove_all(dir);
}
