/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/latency_model.h"
#include "lrvx/backtest/runner_fill_settings.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx;

TEST(RunnerFillSettings, EveryLatencyReachesItsOwnConfigField)
{
  RunnerFillSettings s;
  s.submitAckLatencyNs = 1;
  s.submitAckJitterNs = 2;
  s.cancelAckLatencyNs = 3;
  s.cancelAckJitterNs = 4;
  s.cancelAckSeed = 5;
  s.replaceAckLatencyNs = 6;
  s.replaceAckJitterNs = 7;
  s.latency = std::make_shared<ConstantLatency>(8, 9, 10);

  BacktestConfig cfg;
  s.applyTo(cfg);

  EXPECT_EQ(cfg.submitAckLatencyNs, 1);
  EXPECT_EQ(cfg.submitAckJitterNs, 2);
  EXPECT_EQ(cfg.cancelAckLatencyNs, 3);
  EXPECT_EQ(cfg.cancelAckJitterNs, 4);
  EXPECT_EQ(cfg.cancelAckSeed, 5u);
  EXPECT_EQ(cfg.replaceAckLatencyNs, 6);
  EXPECT_EQ(cfg.replaceAckJitterNs, 7);
  EXPECT_EQ(cfg.latency, s.latency);
}

TEST(RunnerFillSettings, EachSlippageModelWritesItsOwnParameters)
{
  RunnerFillSettings ticks;
  ticks.slippageModel = SlippageModel::FIXED_TICKS;
  ticks.slippageTicks = 3;
  ticks.slippageTickSize = 0.5;
  BacktestConfig cfg;
  ticks.applyTo(cfg);
  EXPECT_EQ(cfg.defaultSlippage.model, SlippageModel::FIXED_TICKS);
  EXPECT_EQ(cfg.defaultSlippage.ticks, 3);
  EXPECT_EQ(cfg.defaultSlippage.tickSize, Price::fromDouble(0.5));

  RunnerFillSettings bps;
  bps.slippageModel = SlippageModel::FIXED_BPS;
  bps.slippageBps = 2.5;
  bps.applyTo(cfg);
  EXPECT_EQ(cfg.defaultSlippage.model, SlippageModel::FIXED_BPS);
  EXPECT_EQ(cfg.defaultSlippage.bps, 2.5);
  EXPECT_EQ(cfg.defaultSlippage.ticks, 0);

  RunnerFillSettings impact;
  impact.slippageModel = SlippageModel::VOLUME_IMPACT;
  impact.slippageImpactCoeff = 0.25;
  impact.applyTo(cfg);
  EXPECT_EQ(cfg.defaultSlippage.model, SlippageModel::VOLUME_IMPACT);
  EXPECT_EQ(cfg.defaultSlippage.impactCoeff, 0.25);
  EXPECT_EQ(cfg.defaultSlippage.bps, 0.0);
}

TEST(RunnerFillSettings, ACheckedProfileNamesTheFieldsAsTheCallerSpellsThem)
{
  const SlippageProfile bps =
      checkedSlippageProfile(SlippageModel::FIXED_BPS, 0, 0.0, 2.5, 0.0);
  EXPECT_EQ(bps.model, SlippageModel::FIXED_BPS);
  EXPECT_EQ(bps.bps, 2.5);
  EXPECT_EQ(checkedSlippageProfile(SlippageModel::NONE, 0, 0.0, 0.0, 0.0).model,
            SlippageModel::NONE);

  const auto refusal = [](SlippageModel model, int32_t ticks, double tickSize, double bps,
                          double impact, const std::string& prefix) -> std::string
  {
    try
    {
      checkedSlippageProfile(model, ticks, tickSize, bps, impact, prefix);
    }
    catch (const std::invalid_argument& e)
    {
      return e.what();
    }
    return "accepted";
  };
  EXPECT_EQ(refusal(SlippageModel::FIXED_BPS, 5, 0.0, 1.0, 0.0, ""),
            "ticks has no effect with model='fixed_bps'; leave it at 0 or pick the model that "
            "reads it");
  EXPECT_EQ(refusal(SlippageModel::FIXED_TICKS, 0, 0.5, 0.0, 0.0, "slippage_"),
            "slippage_ticks must be positive with slippage_model='fixed_ticks', got 0");
  EXPECT_EQ(refusal(SlippageModel::VOLUME_IMPACT, 0, 0.0, 0.0, 0.0, "").substr(0, 13),
            "impact_coeff ");
}

TEST(RunnerFillSettings, AnyOneSettingMakesThemCustomized)
{
  EXPECT_FALSE(RunnerFillSettings{}.customized());

  // The seed draws nothing without a jittered latency.
  RunnerFillSettings seed;
  seed.cancelAckSeed = 7;
  EXPECT_FALSE(seed.customized());

  const std::vector<std::pair<std::string, std::function<void(RunnerFillSettings&)>>> settings = {
      {"slippageModel", [](auto& s)
       { s.slippageModel = SlippageModel::FIXED_BPS; }},
      {"slippageTicks", [](auto& s)
       { s.slippageTicks = 1; }},
      {"slippageTickSize", [](auto& s)
       { s.slippageTickSize = 0.1; }},
      {"slippageBps", [](auto& s)
       { s.slippageBps = 1.0; }},
      {"slippageImpactCoeff", [](auto& s)
       { s.slippageImpactCoeff = 0.1; }},
      {"submitAckLatencyNs", [](auto& s)
       { s.submitAckLatencyNs = 1; }},
      {"submitAckJitterNs", [](auto& s)
       { s.submitAckJitterNs = 1; }},
      {"cancelAckLatencyNs", [](auto& s)
       { s.cancelAckLatencyNs = 1; }},
      {"cancelAckJitterNs", [](auto& s)
       { s.cancelAckJitterNs = 1; }},
      {"replaceAckLatencyNs", [](auto& s)
       { s.replaceAckLatencyNs = 1; }},
      {"replaceAckJitterNs", [](auto& s)
       { s.replaceAckJitterNs = 1; }},
      {"latency", [](auto& s)
       { s.latency = std::make_shared<ConstantLatency>(1, 1, 1); }},
  };
  for (const auto& [name, set] : settings)
  {
    RunnerFillSettings s;
    set(s);
    EXPECT_TRUE(s.customized()) << name;
  }
}

TEST(RunnerFillSettings, ARefusedSettingIsNamedAndLeavesTheConfigUntouched)
{
  const std::vector<std::pair<std::string, int64_t RunnerFillSettings::*>> fields = {
      {"submit_ack_latency_ns", &RunnerFillSettings::submitAckLatencyNs},
      {"submit_ack_jitter_ns", &RunnerFillSettings::submitAckJitterNs},
      {"cancel_ack_latency_ns", &RunnerFillSettings::cancelAckLatencyNs},
      {"cancel_ack_jitter_ns", &RunnerFillSettings::cancelAckJitterNs},
      {"replace_ack_latency_ns", &RunnerFillSettings::replaceAckLatencyNs},
      {"replace_ack_jitter_ns", &RunnerFillSettings::replaceAckJitterNs},
  };
  for (const auto& [name, field] : fields)
  {
    RunnerFillSettings s;
    s.slippageModel = SlippageModel::FIXED_BPS;
    s.slippageBps = 1.0;
    s.*field = -1;
    BacktestConfig cfg;
    try
    {
      s.applyTo(cfg);
      ADD_FAILURE() << name << " = -1 was accepted";
    }
    catch (const std::invalid_argument& e)
    {
      EXPECT_NE(std::string(e.what()).find(name), std::string::npos) << e.what();
    }
    EXPECT_EQ(cfg.defaultSlippage.model, SlippageModel::NONE) << name;
  }
}
