/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/backtest/backtest_optimizer.h"

#include "lrvx/log/log.h"
#include "lrvx/stats/resampling.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <random>
#include <sstream>
#include <vector>

namespace lrvx
{

namespace detail
{
inline double mean(const std::vector<double>& data)
{
  if (data.empty())
  {
    return 0.0;
  }
  return std::accumulate(data.begin(), data.end(), 0.0) / static_cast<double>(data.size());
}

inline double variance(const std::vector<double>& data)
{
  if (data.size() < 2)
  {
    return 0.0;
  }
  double m = mean(data);
  double sum = 0.0;
  for (double v : data)
  {
    double diff = v - m;
    sum += diff * diff;
  }
  return sum / static_cast<double>(data.size() - 1);
}

inline double stddev(const std::vector<double>& data)
{
  return std::sqrt(variance(data));
}
}  // namespace detail

template <typename ParamsT>
inline std::vector<double> extractMetric(
    const std::vector<OptimizationResult<ParamsT>>& results,
    RankMetric metric)
{
  std::vector<double> values;
  values.reserve(results.size());

  for (const auto& res : results)
  {
    double val = 0.0;
    switch (metric)
    {
      case RankMetric::SharpeRatio:
        val = res.sharpeRatio();
        break;
      case RankMetric::SortinoRatio:
        val = res.sortinoRatio();
        break;
      case RankMetric::CalmarRatio:
        val = res.calmarRatio();
        break;
      case RankMetric::TotalReturn:
        val = res.totalReturn();
        break;
      case RankMetric::MaxDrawdown:
        val = res.maxDrawdown();
        break;
      case RankMetric::WinRate:
        val = res.winRate();
        break;
      case RankMetric::ProfitFactor:
        val = res.profitFactor();
        break;
    }
    values.push_back(val);
  }
  return values;
}

template <typename ParamsT, typename GridT>
class OptimizationStatistics
{
 public:
  struct ConfidenceInterval
  {
    double lower;
    double median;
    double upper;
  };

  // `seed` defaults to a fixed value (matching
  // `lrvx::stats::whitesRealityCheck`) so the same data always produces the
  // same p-value. Pass an explicit seed only when independent resamples across
  // repeated calls are actually wanted.
  //
  // The p-value is (count + 1) / (numPermutations + 1). A NaN in either group,
  // an empty group or numPermutations == 0 gives NaN. See
  // lrvx/stats/resampling.h, which the bindings call too.
  static double permutationTest(
      const std::vector<double>& group1,
      const std::vector<double>& group2,
      size_t numPermutations = 10000,
      std::uint64_t seed = 42u)
  {
    return stats::permutationTest(group1.data(), group1.size(), group2.data(), group2.size(),
                                  numPermutations, seed);
  }

  static double correlation(const std::vector<double>& x, const std::vector<double>& y)
  {
    if (x.size() != y.size() || x.size() < 2)
    {
      return 0.0;
    }

    double meanX = detail::mean(x);
    double meanY = detail::mean(y);

    double num = 0.0, denX = 0.0, denY = 0.0;
    for (size_t i = 0; i < x.size(); ++i)
    {
      double dx = x[i] - meanX;
      double dy = y[i] - meanY;
      num += dx * dy;
      denX += dx * dx;
      denY += dy * dy;
    }

    if (denX == 0.0 || denY == 0.0)
    {
      return 0.0;
    }
    return num / std::sqrt(denX * denY);
  }

  // `seed` defaults to a fixed value for the same reason as `permutationTest`
  // above: reproducible resampling by default, override to vary it. A NaN in
  // the data, no data or numSamples == 0 gives NaN for all three numbers.
  static ConfidenceInterval bootstrapCI(
      const std::vector<double>& data,
      double confidenceLevel = 0.95,
      size_t numSamples = 10000,
      std::uint64_t seed = 42u)
  {
    const auto ci = stats::bootstrapCI(data.data(), data.size(), confidenceLevel, numSamples, seed);
    return {ci[0], ci[1], ci[2]};
  }

  static void printSummary(const std::vector<OptimizationResult<ParamsT>>& results)
  {
    if (results.empty())
    {
      LRVX_LOG_WARN("No results to summarize");
      return;
    }

    auto metricValues = extractMetric(results, RankMetric::SharpeRatio);

    auto best = std::max_element(results.begin(), results.end(),
                                 [](const auto& a, const auto& b)
                                 { return a.sharpeRatio() < b.sharpeRatio(); });

    LRVX_LOG_INFO("=== Optimization Summary ===");
    LRVX_LOG_INFO("Total combinations: " << results.size()
                                         << ", Mean Sharpe: " << detail::mean(metricValues)
                                         << ", StdDev: " << detail::stddev(metricValues));
    LRVX_LOG_INFO("Best: Sharpe=" << best->sharpeRatio()
                                  << " Sortino=" << best->sortinoRatio()
                                  << " Calmar=" << best->calmarRatio()
                                  << " Return=" << best->totalReturn()
                                  << " DD=" << best->maxDrawdownPct() << "%"
                                  << " WinRate=" << (best->winRate() * 100) << "%"
                                  << " Trades=" << best->totalTrades()
                                  << " Params=" << best->parameters.toString());
  }

  // Returns whether the report was actually written. Failure to open
  // `outputPath` (e.g. a nonexistent directory) already logged an error, but
  // the old `void` return gave callers no way to tell success from a lost
  // report short of parsing the log stream.
  static bool generateReport(
      const std::vector<OptimizationResult<ParamsT>>& results,
      const std::filesystem::path& outputPath)
  {
    std::ofstream file(outputPath);
    if (!file.is_open())
    {
      LRVX_LOG_ERROR("Failed to open report file: " << outputPath.string());
      return false;
    }

    file << "# Optimization Report\n\n";
    file << "Total combinations: " << results.size() << "\n\n";

    file << "## Top 10 Results\n\n";
    file << "| Rank | Sharpe | Sortino | Calmar | Return | Drawdown | Win Rate | Trades | Parameters |\n";
    file << "|------|--------|---------|--------|--------|----------|----------|--------|------------|\n";

    auto sorted = BacktestOptimizer<ParamsT, GridT>::rankResults(results, RankMetric::SharpeRatio);

    for (size_t i = 0; i < std::min(size_t(10), sorted.size()); ++i)
    {
      const auto& res = sorted[i];
      file << "| " << (i + 1) << " | "
           << std::fixed << std::setprecision(2) << res.sharpeRatio() << " | "
           << res.sortinoRatio() << " | "
           << res.calmarRatio() << " | "
           << res.totalReturn() << " | "
           << res.maxDrawdownPct() << "% | "
           << (res.winRate() * 100) << "% | "
           << res.totalTrades() << " | "
           << res.parameters.toString() << " |\n";
    }

    file << "\n## Statistics\n\n";
    auto metricValues = extractMetric(results, RankMetric::SharpeRatio);
    file << "- Mean Sharpe: " << detail::mean(metricValues) << "\n";
    file << "- Std Dev Sharpe: " << detail::stddev(metricValues) << "\n";

    LRVX_LOG_INFO("Report generated: " << outputPath.string());
    return true;
  }
};

}  // namespace lrvx
