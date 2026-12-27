/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// C API functions that are handed a path or a symbol name: when the file
// cannot be read or the name is not registered, the failure value comes with
// a reason in lrvx_last_error_message.

#include "lrvx/capi/lrvx_capi.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace
{

constexpr int64_t kSec = 1'000'000'000;

class CapiPathErrors : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    _root = std::filesystem::temp_directory_path() /
            (std::string("lrvx_capi_path_errors_") +
             ::testing::UnitTest::GetInstance()->current_test_info()->name() + "_" +
             std::to_string(std::random_device{}()));
    std::filesystem::remove_all(_root);
    std::filesystem::create_directories(_root);
    _missing = (_root / "no_such_thing").string();
    _registry = lrvx_registry_create();
    _symbol = lrvx_registry_add_symbol(_registry, "test", "BTCUSDT", 0.01);
    lrvx_clear_last_error();
  }

  void TearDown() override
  {
    lrvx_registry_destroy(_registry);
    std::filesystem::remove_all(_root);
  }

  std::string writeCsv(const std::string& name, const std::string& body) const
  {
    const auto path = _root / name;
    std::ofstream(path) << body;
    return path.string();
  }

  static std::string lastError() { return lrvx_last_error_message(); }

  static void expectReason(const std::string& needle)
  {
    EXPECT_NE(lrvx_last_error_code(), 0);
    EXPECT_NE(lastError().find(needle), std::string::npos)
        << "the reason should mention '" << needle << "', got '" << lastError() << "'";
  }

  std::filesystem::path _root;
  std::string _missing;
  LrvxRegistryHandle _registry{nullptr};
  uint32_t _symbol{0};
};

int g_factoryCalls = 0;

LrvxStrategyHandle countingFactory(void*, uint64_t)
{
  ++g_factoryCalls;
  return nullptr;
}

LrvxWalkForwardConfig foldConfig()
{
  LrvxWalkForwardConfig cfg{};
  cfg.mode = 1;
  cfg.train_size = 2;
  cfg.test_size = 2;
  cfg.step = 2;
  return cfg;
}

TEST_F(CapiPathErrors, WalkForwardSaysWhichCsvItCouldNotOpen)
{
  const LrvxWalkForwardConfig cfg = foldConfig();
  g_factoryCalls = 0;
  const uint32_t n = lrvx_walk_forward_run_csv(_registry, _missing.c_str(), "BTCUSDT", 0.0, 1000.0,
                                               &cfg, countingFactory, nullptr, nullptr, 0);
  EXPECT_EQ(n, 0u);
  expectReason(_missing);
  EXPECT_EQ(g_factoryCalls, 0);
}

TEST_F(CapiPathErrors, WalkForwardSaysWhichRowItCouldNotParse)
{
  const std::string csv =
      writeCsv("bad.csv", "timestamp,open,high,low,close,volume\n1,1,1,1,100,1\nnot-a-row\n");
  const LrvxWalkForwardConfig cfg = foldConfig();
  const uint32_t n = lrvx_walk_forward_run_csv(_registry, csv.c_str(), "BTCUSDT", 0.0, 1000.0, &cfg,
                                               countingFactory, nullptr, nullptr, 0);
  EXPECT_EQ(n, 0u);
  expectReason("line 3");
  expectReason("not-a-row");
}

TEST_F(CapiPathErrors, WalkForwardTooFewBarsIsNotAnError)
{
  const std::string csv =
      writeCsv("short.csv", "timestamp,open,high,low,close,volume\n1,1,1,1,100,1\n");
  const LrvxWalkForwardConfig cfg = foldConfig();
  const uint32_t n = lrvx_walk_forward_run_csv(_registry, csv.c_str(), "BTCUSDT", 0.0, 1000.0, &cfg,
                                               countingFactory, nullptr, nullptr, 0);
  EXPECT_EQ(n, 0u);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
}

TEST_F(CapiPathErrors, WalkForwardRefusesAnUnknownSymbol)
{
  std::string body = "timestamp,open,high,low,close,volume\n";
  for (int i = 1; i <= 8; ++i)
  {
    body += std::to_string(i) + ",1,1,1,100,1\n";
  }
  const std::string csv = writeCsv("ok.csv", body);
  const LrvxWalkForwardConfig cfg = foldConfig();
  g_factoryCalls = 0;
  std::vector<LrvxWalkForwardFold> folds(8);
  const uint32_t n = lrvx_walk_forward_run_csv(_registry, csv.c_str(), "NOPE", 0.0, 1000.0, &cfg,
                                               countingFactory, nullptr, folds.data(), 8);
  EXPECT_EQ(n, 0u);
  expectReason("NOPE");
  EXPECT_EQ(g_factoryCalls, 0);
}

TEST_F(CapiPathErrors, WalkForwardCountRefusesTheSizesARunRefuses)
{
  std::string body = "timestamp,open,high,low,close,volume\n";
  const std::string empty = writeCsv("empty.csv", body);
  for (int i = 1; i <= 100; ++i)
  {
    body += std::to_string(i) + ",1,1,1,100,1\n";
  }
  const std::string csv = writeCsv("ok.csv", body);

  struct Case
  {
    const char* what;
    const char* reason;
    LrvxWalkForwardConfig cfg;
  };
  std::vector<Case> cases;
  const auto add = [&](const char* what, const char* reason, uint8_t mode, auto field, int64_t value)
  {
    LrvxWalkForwardConfig cfg = foldConfig();
    cfg.mode = mode;
    cfg.*field = static_cast<uint64_t>(value);
    cases.push_back({what, reason, cfg});
  };
  add("test 0", "testSize must be a whole number above zero; got 0", 1,
      &LrvxWalkForwardConfig::test_size, 0);
  add("test -5", "testSize must be a whole number above zero; got -5", 1,
      &LrvxWalkForwardConfig::test_size, -5);
  add("train -5", "trainSize must be a whole number above zero; got -5", 1,
      &LrvxWalkForwardConfig::train_size, -5);
  add("train 0", "trainSize must be a whole number above zero; got 0", 1,
      &LrvxWalkForwardConfig::train_size, 0);
  add("anchored train -5", "trainSize must be a whole number, zero or more; got -5", 0,
      &LrvxWalkForwardConfig::train_size, -5);
  add("step -1", "step must be a whole number, zero or more; got -1", 1,
      &LrvxWalkForwardConfig::step, -1);
  add("min train -3", "minTrainSize must be a whole number, zero or more; got -3", 0,
      &LrvxWalkForwardConfig::min_train_size, -3);

  std::vector<LrvxWalkForwardFold> folds(8);
  for (const Case& c : cases)
  {
    for (const std::string& path : {csv, empty})
    {
      SCOPED_TRACE(std::string(c.what) + " " + path);
      lrvx_clear_last_error();
      EXPECT_EQ(lrvx_walk_forward_run_csv(_registry, path.c_str(), "BTCUSDT", 0.0, 1000.0, &c.cfg,
                                          countingFactory, nullptr, nullptr, 0),
                0u);
      expectReason(c.reason);
      lrvx_clear_last_error();
      EXPECT_EQ(lrvx_walk_forward_run_csv(_registry, path.c_str(), "BTCUSDT", 0.0, 1000.0, &c.cfg,
                                          countingFactory, nullptr, folds.data(), 8),
                0u);
      expectReason(c.reason);
    }
  }
}

TEST_F(CapiPathErrors, WalkForwardNamesAMissingArgument)
{
  const uint32_t n = lrvx_walk_forward_run_csv(_registry, _missing.c_str(), "BTCUSDT", 0.0, 1000.0,
                                               nullptr, countingFactory, nullptr, nullptr, 0);
  EXPECT_EQ(n, 0u);
  expectReason("cfg");
}

TEST_F(CapiPathErrors, RunReaderSaysWhatItCouldNotOpen)
{
  EXPECT_EQ(lrvx_run_reader_open(_missing.c_str()), nullptr);
  expectReason(_missing);
}

TEST_F(CapiPathErrors, RunRecorderSaysWhatItCouldNotCreate)
{
  // A regular file where the trace directory should go.
  const std::string blocker = writeCsv("blocker", "x");
  const std::string under = blocker + "/trace";
  EXPECT_EQ(lrvx_run_recorder_create(under.c_str(), "s", "h", 0), nullptr);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_FALSE(lastError().empty());
}

TEST_F(CapiPathErrors, TapeDiffSaysWhichSideIsNotADirectory)
{
  const std::string left = (_root / "left").string();
  std::filesystem::create_directories(left);
  EXPECT_EQ(lrvx_tape_diff_create(left.c_str(), _missing.c_str(), 16, 0), nullptr);
  expectReason(_missing);
}

TEST_F(CapiPathErrors, MergedTapeReaderSaysWhyItDidNotOpen)
{
  const char* paths[] = {_missing.c_str()};
  EXPECT_EQ(lrvx_merged_tape_reader_create(paths, 1, -1, -1, nullptr, 0), nullptr);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_FALSE(lastError().empty());

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_merged_tape_reader_create(nullptr, 0, -1, -1, nullptr, 0), nullptr);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_FALSE(lastError().empty());
}

TEST_F(CapiPathErrors, FundingScheduleSaysWhichTapeItCouldNotOpen)
{
  LrvxFundingScheduleHandle fs = lrvx_funding_schedule_create();
  ASSERT_NE(fs, nullptr);
  EXPECT_EQ(lrvx_funding_schedule_load_tape(fs, _missing.c_str()), 0);
  expectReason(_missing);
  lrvx_funding_schedule_destroy(fs);
}

TEST_F(CapiPathErrors, SegmentOpsSayWhyTheyFailed)
{
  const std::string out = (_root / "out").string();
  const LrvxSplitResult split = lrvx_segment_split(_missing.c_str(), out.c_str(), 0, kSec, 0);
  EXPECT_EQ(split.success, 0);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_FALSE(lastError().empty());

  lrvx_clear_last_error();
  const LrvxExportResult exported =
      lrvx_segment_export(_missing.c_str(), (out + ".csv").c_str(), 0, 0, 0, nullptr, 0);
  EXPECT_EQ(exported.success, 0);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_FALSE(lastError().empty());
}

// recompress and the two extracts returned a bare 0 for an input they could
// not open, the same value an extract that matches nothing returns.
TEST_F(CapiPathErrors, RecompressAndExtractSayWhatTheyCouldNotOpen)
{
  const std::string out = (_root / "out.lrvx").string();

  EXPECT_EQ(lrvx_segment_recompress(_missing.c_str(), out.c_str(), 1), 0);
  expectReason(_missing);
  expectReason("lrvx_segment_recompress");

  lrvx_clear_last_error();
  const uint32_t symbols[1] = {1};
  EXPECT_EQ(lrvx_segment_extract_symbols(_missing.c_str(), out.c_str(), symbols, 1), 0u);
  expectReason(_missing);
  expectReason("lrvx_segment_extract_symbols");

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_segment_extract_time_range(_missing.c_str(), out.c_str(), 0, kSec), 0u);
  expectReason(_missing);
  expectReason("lrvx_segment_extract_time_range");
}

TEST_F(CapiPathErrors, AnExtractThatMatchesNothingIsNotAnError)
{
  const auto dir = _root / "tape";
  LrvxDataWriterHandle w = lrvx_data_writer_create(dir.string().c_str(), 16, 1);
  ASSERT_NE(w, nullptr);
  for (int i = 0; i < 5; ++i)
  {
    ASSERT_EQ(lrvx_data_writer_write_trade(w, (10 + i) * kSec, (10 + i) * kSec, 100.0 + i, 1.0,
                                           static_cast<uint64_t>(i + 1), 1, 0),
              1);
  }
  lrvx_data_writer_close(w);
  lrvx_data_writer_destroy(w);
  std::string segment;
  for (const auto& entry : std::filesystem::directory_iterator(dir))
  {
    if (entry.path().extension() != ".idx")
    {
      segment = entry.path().string();
    }
  }
  ASSERT_FALSE(segment.empty());
  lrvx_clear_last_error();

  const uint32_t absent[1] = {99};
  EXPECT_EQ(lrvx_segment_extract_symbols(segment.c_str(), (_root / "none.lrvx").string().c_str(),
                                         absent, 1),
            0u);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  EXPECT_EQ(lrvx_segment_extract_time_range(segment.c_str(),
                                            (_root / "none2.lrvx").string().c_str(), 500 * kSec,
                                            600 * kSec),
            0u);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();

  const uint32_t present[1] = {1};
  EXPECT_EQ(lrvx_segment_extract_symbols(segment.c_str(), (_root / "all.lrvx").string().c_str(),
                                         present, 1),
            5u);
  EXPECT_EQ(lrvx_segment_recompress(segment.c_str(), (_root / "lz4.lrvx").string().c_str(), 1), 1);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();

  // An output that cannot be written: the path is a directory.
  const auto taken = _root / "taken.lrvx";
  std::filesystem::create_directories(taken);
  EXPECT_EQ(lrvx_segment_recompress(segment.c_str(), taken.string().c_str(), 0), 0);
  expectReason("Cannot write output file");
  expectReason("taken.lrvx");
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_segment_extract_symbols(segment.c_str(), taken.string().c_str(), present, 1), 0u);
  expectReason("taken.lrvx");
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_segment_extract_time_range(segment.c_str(), taken.string().c_str(), 0,
                                            100 * kSec),
            0u);
  expectReason("taken.lrvx");
}

// validate and merge returned a bare 0: a file that is not there read the
// same as a segment that failed its checks, and a merge that found nothing to
// merge the same as one that could not write.
TEST_F(CapiPathErrors, ValidateSaysWhenItCouldNotReadTheFile)
{
  EXPECT_EQ(lrvx_segment_validate(_missing.c_str()), 0);
  expectReason(_missing);
  expectReason("lrvx_segment_validate");

  lrvx_clear_last_error();
  const LrvxSegmentValidation full = lrvx_segment_validate_full(_missing.c_str(), 1, 1);
  EXPECT_EQ(full.valid, 0);
  expectReason(_missing);
  expectReason("lrvx_segment_validate_full");
}

TEST_F(CapiPathErrors, AnInvalidSegmentIsAnAnswerNotAnError)
{
  const std::string garbage = writeCsv("garbage.lrvx", std::string(256, 'x'));
  EXPECT_EQ(lrvx_segment_validate(garbage.c_str()), 0);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  const LrvxSegmentValidation full = lrvx_segment_validate_full(garbage.c_str(), 1, 1);
  EXPECT_EQ(full.valid, 0);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
}

TEST_F(CapiPathErrors, MergeSaysWhyNothingWasMerged)
{
  const std::string out = (_root / "merged").string();

  EXPECT_EQ(lrvx_segment_merge(_missing.c_str(), out.c_str()), 0);
  expectReason(_missing);
  expectReason("lrvx_segment_merge");

  lrvx_clear_last_error();
  const auto empty = _root / "empty";
  std::filesystem::create_directories(empty);
  EXPECT_EQ(lrvx_segment_merge(empty.string().c_str(), out.c_str()), 0);
  expectReason(empty.string());

  lrvx_clear_last_error();
  const auto unreadable = _root / "unreadable";
  std::filesystem::create_directories(unreadable);
  for (const char* name : {"a.lrvx", "b.lrvx"})
  {
    std::ofstream(unreadable / name) << "not a segment";
  }
  EXPECT_EQ(lrvx_segment_merge(unreadable.string().c_str(), out.c_str()), 0);
  expectReason((unreadable / "a.lrvx").string());
  expectReason((unreadable / "b.lrvx").string());
}

TEST_F(CapiPathErrors, AMergeThatWorkedLeavesNoError)
{
  const auto dir = _root / "tape";
  LrvxDataWriterHandle w = lrvx_data_writer_create(dir.string().c_str(), 16, 1);
  ASSERT_NE(w, nullptr);
  for (int i = 0; i < 5; ++i)
  {
    ASSERT_EQ(lrvx_data_writer_write_trade(w, (10 + i) * kSec, (10 + i) * kSec, 100.0 + i, 1.0,
                                           static_cast<uint64_t>(i + 1), 1, 0),
              1);
  }
  lrvx_data_writer_close(w);
  lrvx_data_writer_destroy(w);
  lrvx_clear_last_error();

  EXPECT_EQ(lrvx_segment_merge(dir.string().c_str(), (_root / "merged").string().c_str()), 1);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  for (const auto& entry : std::filesystem::directory_iterator(dir))
  {
    if (entry.path().extension() != ".idx")
    {
      EXPECT_EQ(lrvx_segment_validate(entry.path().string().c_str()), 1);
      EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
    }
  }
}

TEST_F(CapiPathErrors, PartitionerNeedsADirectoryArgument)
{
  EXPECT_EQ(lrvx_partitioner_create(nullptr), nullptr);
  expectReason("data_dir");
}

// An unknown symbol name used to resolve to id 0 and the run went ahead
// against it.
struct Counter
{
  int trades{0};
  int bars{0};
};

void countTrade(void* ud, const LrvxSymbolContext*, const LrvxTradeData*)
{
  ++static_cast<Counter*>(ud)->trades;
}

void countBar(void* ud, const LrvxSymbolContext*, const LrvxBarData*)
{
  ++static_cast<Counter*>(ud)->bars;
}

class CapiRunnerUnknownSymbol : public CapiPathErrors
{
 protected:
  void SetUp() override
  {
    CapiPathErrors::SetUp();
    LrvxStrategyCallbacks cb{};
    cb.on_trade = countTrade;
    cb.on_bar = countBar;
    cb.user_data = &_counter;
    uint32_t syms[] = {_symbol};
    _strategy = lrvx_strategy_create(1, syms, 1, _registry, cb);
    _runner = lrvx_backtest_runner_create(_registry, 0.0, 1000.0);
    lrvx_backtest_runner_set_strategy(_runner, _strategy);
    lrvx_clear_last_error();
  }

  void TearDown() override
  {
    lrvx_backtest_runner_destroy(_runner);
    lrvx_strategy_destroy(_strategy);
    CapiPathErrors::TearDown();
  }

  void expectRefused(int ok) const
  {
    EXPECT_EQ(ok, 0);
    expectReason("NOPE");
    expectReason("not registered");
    EXPECT_EQ(_counter.trades, 0);
    EXPECT_EQ(_counter.bars, 0);
  }

  Counter _counter;
  LrvxStrategyHandle _strategy{nullptr};
  LrvxBacktestRunnerHandle _runner{nullptr};
};

// No name means the first symbol registered, whatever order the registry's
// map walks its entries in.
TEST(CapiRunnerDefaultSymbol, IsTheFirstRegistered)
{
  LrvxRegistryHandle registry = lrvx_registry_create();
  std::vector<uint32_t> ids;
  for (const char* name : {"AAA", "BBB", "CCC", "DDD", "EEE", "FFF", "GGG"})
  {
    ids.push_back(lrvx_registry_add_symbol(registry, "test", name, 0.01));
  }
  struct Seen
  {
    std::vector<uint32_t> symbols;
  } seen;
  LrvxStrategyCallbacks scb{};
  scb.user_data = &seen;
  scb.on_trade = +[](void* ud, const LrvxSymbolContext*, const LrvxTradeData* t)
  {
    static_cast<Seen*>(ud)->symbols.push_back(t->symbol);
  };
  LrvxStrategyHandle strategy = lrvx_strategy_create(
      1, ids.data(), static_cast<uint32_t>(ids.size()), registry, scb);
  LrvxBacktestRunnerHandle runner = lrvx_backtest_runner_create(registry, 0.0, 10000.0);
  lrvx_backtest_runner_set_strategy(runner, strategy);

  const int64_t ts[3] = {kSec, 2 * kSec, 3 * kSec};
  const double close[3] = {100.0, 101.0, 102.0};
  LrvxBacktestStats stats{};
  for (const char* symbol : {static_cast<const char*>(nullptr), ""})
  {
    seen.symbols.clear();
    ASSERT_EQ(lrvx_backtest_runner_run_ohlcv(runner, ts, close, 3, symbol, &stats), 1)
        << lrvx_last_error_message();
    ASSERT_EQ(seen.symbols.size(), 3u);
    for (uint32_t s : seen.symbols)
    {
      EXPECT_EQ(s, ids.front());
    }
  }

  lrvx_backtest_runner_destroy(runner);
  lrvx_strategy_destroy(strategy);
  lrvx_registry_destroy(registry);
}

TEST_F(CapiRunnerUnknownSymbol, RunCsv)
{
  const std::string csv =
      writeCsv("ok.csv", "timestamp,open,high,low,close,volume\n1,1,1,1,100,1\n2,1,1,1,101,1\n");
  LrvxBacktestStats stats{};
  expectRefused(lrvx_backtest_runner_run_csv(_runner, csv.c_str(), "NOPE", &stats));

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_backtest_runner_run_csv(_runner, csv.c_str(), "BTCUSDT", &stats), 1);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  EXPECT_EQ(_counter.trades, 2);
}

TEST_F(CapiRunnerUnknownSymbol, RunOhlcv)
{
  const int64_t ts[] = {1 * kSec, 2 * kSec};
  const double close[] = {100.0, 101.0};
  LrvxBacktestStats stats{};
  expectRefused(lrvx_backtest_runner_run_ohlcv(_runner, ts, close, 2, "NOPE", &stats));

  // No name still means the registry's first symbol.
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_backtest_runner_run_ohlcv(_runner, ts, close, 2, "", &stats), 1);
  EXPECT_EQ(_counter.trades, 2);
}

TEST_F(CapiRunnerUnknownSymbol, RunBars)
{
  const int64_t start[] = {1 * kSec, 2 * kSec};
  const int64_t end[] = {2 * kSec, 3 * kSec};
  const double px[] = {100.0, 101.0};
  LrvxBacktestStats stats{};
  expectRefused(lrvx_backtest_runner_run_bars(_runner, start, end, px, px, px, px, nullptr, 2,
                                              "NOPE", 0, 0, &stats));

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_backtest_runner_run_bars(_runner, start, end, px, px, px, px, nullptr, 2,
                                          "BTCUSDT", 0, 0, &stats),
            1);
  EXPECT_EQ(_counter.bars, 2);
}

}  // namespace

namespace
{

// A tape of `n` trades in `dir`; the segment files it wrote.
std::vector<std::string> writeTape(const std::filesystem::path& dir, int n = 5)
{
  LrvxDataWriterHandle w = lrvx_data_writer_create(dir.string().c_str(), 16, 1);
  if (w == nullptr)
  {
    return {};
  }
  for (int i = 0; i < n; ++i)
  {
    lrvx_data_writer_write_trade(w, (10 + i) * kSec, (10 + i) * kSec, 100.0 + i, 1.0,
                                 static_cast<uint64_t>(i + 1), 1, 0);
  }
  lrvx_data_writer_close(w);
  lrvx_data_writer_destroy(w);
  std::vector<std::string> segments;
  for (const auto& entry : std::filesystem::directory_iterator(dir))
  {
    if (entry.path().extension() != ".idx")
    {
      segments.push_back(entry.path().string());
    }
  }
  return segments;
}

// A file with a segment's extension that is not a segment.
std::string writeGarbageSegment(const std::filesystem::path& dir, const std::string& name)
{
  const auto path = dir / name;
  std::ofstream(path, std::ios::binary) << std::string(256, 'x');
  return path.string();
}

}  // namespace

// A merge that wrote the segments it could open and skipped the rest is not a
// success, for lrvx_segment_merge as for the result of every other merge
// call: the output is short. The inputs it skipped are in the last error.
// lrvx_segment_merge used to return 1 here while merge_dir said success = 0.
TEST_F(CapiPathErrors, APartialMergeIsNotASuccessAndNamesWhatItSkipped)
{
  const auto dir = _root / "tape";
  const auto segments = writeTape(dir);
  ASSERT_FALSE(segments.empty());
  const std::string ext = std::filesystem::path(segments.front()).extension().string();
  const std::string bad1 = writeGarbageSegment(dir, "zz_bad_one" + ext);
  const std::string bad2 = writeGarbageSegment(dir, "zz_bad_two" + ext);
  lrvx_clear_last_error();

  const auto out = _root / "merged";
  EXPECT_EQ(lrvx_segment_merge(dir.string().c_str(), out.string().c_str()), 0);
  expectReason("lrvx_segment_merge");
  expectReason("merged " + std::to_string(segments.size()) + " segment(s)");
  expectReason(bad1);
  expectReason(bad2);
  EXPECT_EQ(lastError().find(segments.front()), std::string::npos)
      << "a segment that was merged is not listed: " << lastError();
  EXPECT_TRUE(std::filesystem::exists(out) && !std::filesystem::is_empty(out))
      << "the segments that opened are still written";

  // The struct-returning calls and the report say the same.
  lrvx_clear_last_error();
  const LrvxMergeResult plain =
      lrvx_segment_merge_dir(dir.string().c_str(), (_root / "merged2").string().c_str());
  EXPECT_EQ(plain.success, 0);
  EXPECT_EQ(plain.segments_merged, segments.size());
  EXPECT_EQ(plain.events_written, 5u);
  expectReason(bad1);

  LrvxMergeResult reported{};
  EXPECT_EQ(lrvx_segment_merge_dir_report(dir.string().c_str(),
                                          (_root / "merged3").string().c_str(), &reported,
                                          nullptr, 0, nullptr, 0),
            0);
  EXPECT_EQ(reported.success, 0);
  EXPECT_EQ(reported.events_written, 5u);
}

// An explicit 0 MB was passed on as a bound of 0 bytes: one segment per event.
TEST_F(CapiPathErrors, ADataWriterWithZeroSegmentSizeUsesTheDefault)
{
  const auto dir = _root / "zero";
  LrvxDataWriterHandle w = lrvx_data_writer_create(dir.string().c_str(), 0, 1);
  ASSERT_NE(w, nullptr) << lastError();
  for (int i = 0; i < 5; ++i)
  {
    lrvx_data_writer_write_trade(w, (10 + i) * kSec, (10 + i) * kSec, 100.0 + i, 1.0,
                                 static_cast<uint64_t>(i + 1), 1, 0);
  }
  lrvx_data_writer_close(w);
  lrvx_data_writer_destroy(w);

  const LrvxDatasetValidation v = lrvx_dataset_validate(dir.string().c_str());
  EXPECT_EQ(v.total_segments, 1u);
  EXPECT_EQ(v.total_events, 5u);
}

TEST_F(CapiPathErrors, ARecorderHookWithZeroSegmentSizeUsesTheDefault)
{
  const auto dir = _root / "hook_zero";
  LrvxBinaryLogRecorderHookHandle hook =
      lrvx_binary_log_recorder_hook_create(dir.string().c_str(), 0, 1, 0);
  ASSERT_NE(hook, nullptr) << lastError();
  LrvxMarketDataRecorderHandle recorder = lrvx_binary_log_recorder_hook_as_recorder(hook);
  ASSERT_NE(recorder, nullptr);
  LrvxRunnerHandle runner = lrvx_runner_create(
      _registry, [](void*, const LrvxSignal*) {}, nullptr);
  lrvx_runner_set_market_data_recorder(runner, recorder);
  lrvx_runner_start(runner);
  for (int i = 0; i < 5; ++i)
  {
    lrvx_runner_on_trade(runner, _symbol, 100.0 + i, 1.0, 1, (10 + i) * kSec);
  }
  lrvx_runner_stop(runner);
  lrvx_runner_destroy(runner);
  lrvx_binary_log_recorder_hook_flush(hook);
  lrvx_binary_log_recorder_hook_destroy(hook);

  const LrvxDatasetValidation v = lrvx_dataset_validate(dir.string().c_str());
  EXPECT_EQ(v.total_segments, 1u);
  EXPECT_EQ(v.total_events, 5u);
}

// The path and the errors, which LrvxMergeResult has no room for.
TEST_F(CapiPathErrors, MergeDirReportGivesThePathAndEveryError)
{
  const auto dir = _root / "tape";
  const auto segments = writeTape(dir);
  ASSERT_FALSE(segments.empty());
  const auto out = _root / "merged";
  lrvx_clear_last_error();

  LrvxMergeResult result{};
  char path[1024] = {};
  char errors[4096] = "untouched";
  EXPECT_EQ(lrvx_segment_merge_dir_report(dir.string().c_str(), out.string().c_str(), &result,
                                          path, sizeof path, errors, sizeof errors),
            1);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  EXPECT_EQ(result.success, 1);
  EXPECT_EQ(result.segments_merged, segments.size());
  EXPECT_EQ(result.events_written, 5u);
  EXPECT_STREQ(errors, "") << "no error, so an empty string";
  ASSERT_NE(std::string(path), "");
  EXPECT_TRUE(std::filesystem::exists(path)) << path;
  EXPECT_EQ(std::string(path).find(out.string()), 0u) << path;

  // The struct-returning call agrees on the counts.
  const LrvxMergeResult plain =
      lrvx_segment_merge_dir(dir.string().c_str(), (_root / "merged2").string().c_str());
  EXPECT_EQ(plain.success, result.success);
  EXPECT_EQ(plain.segments_merged, result.segments_merged);
  EXPECT_EQ(plain.events_written, result.events_written);

  // Two inputs that do not open: two error lines, and the merge of the rest
  // is reported as the struct reports it.
  const std::string ext = std::filesystem::path(segments.front()).extension().string();
  const std::string bad1 = writeGarbageSegment(dir, "zz_bad_one" + ext);
  const std::string bad2 = writeGarbageSegment(dir, "zz_bad_two" + ext);
  lrvx_clear_last_error();
  result = {};
  const uint8_t ok = lrvx_segment_merge_dir_report(
      dir.string().c_str(), (_root / "merged3").string().c_str(), &result, path, sizeof path,
      errors, sizeof errors);
  EXPECT_EQ(ok, result.success);
  EXPECT_EQ(result.segments_merged, segments.size());
  const std::string listed = errors;
  EXPECT_NE(listed.find("Cannot open: " + bad1), std::string::npos) << listed;
  EXPECT_NE(listed.find("Cannot open: " + bad2), std::string::npos) << listed;
  EXPECT_EQ(std::count(listed.begin(), listed.end(), '\n'), 1) << listed;

  // Every output is optional, and a short buffer is filled and terminated.
  char tiny[8];
  EXPECT_EQ(lrvx_segment_merge_dir_report(dir.string().c_str(),
                                          (_root / "merged4").string().c_str(), nullptr, nullptr,
                                          0, tiny, sizeof tiny),
            ok);
  EXPECT_EQ(std::string(tiny), listed.substr(0, sizeof tiny - 1));

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_segment_merge_dir_report(_missing.c_str(), out.string().c_str(), &result, path,
                                          sizeof path, errors, sizeof errors),
            0);
  EXPECT_EQ(result.success, 0);
  EXPECT_NE(lrvx_last_error_code(), 0);
  EXPECT_STRNE(errors, "");
}

// A missing directory validated as "not valid" and nothing else, the same as
// a directory of corrupt segments; a path that is a file threw out of the
// directory walk with the standard library's wording.
TEST_F(CapiPathErrors, DatasetValidateSaysWhyItCouldNotReadTheDirectory)
{
  LrvxDatasetValidation v = lrvx_dataset_validate(_missing.c_str());
  EXPECT_EQ(v.valid, 0);
  EXPECT_EQ(v.total_segments, 0u);
  expectReason("lrvx_dataset_validate");
  expectReason("Directory not found");
  expectReason(_missing);

  lrvx_clear_last_error();
  const std::string file = writeCsv("a_file.txt", "not a directory");
  v = lrvx_dataset_validate(file.c_str());
  EXPECT_EQ(v.valid, 0);
  expectReason("Cannot read directory");
  expectReason(file);

  // A directory that is there says nothing, valid or not.
  lrvx_clear_last_error();
  const auto dir = _root / "tape";
  ASSERT_FALSE(writeTape(dir).empty());
  v = lrvx_dataset_validate(dir.string().c_str());
  EXPECT_EQ(v.valid, 1);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  writeGarbageSegment(dir, "zz_bad.lrvx");
  v = lrvx_dataset_validate(dir.string().c_str());
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
}

// NULL came back with nothing in the last error.
TEST_F(CapiPathErrors, StrategyCreateSaysWhyItReturnedNull)
{
  LrvxStrategyCallbacks cb{};
  const uint32_t unknown[1] = {_symbol + 1000};
  EXPECT_EQ(lrvx_strategy_create(1, unknown, 1, _registry, cb), nullptr);
  expectReason("lrvx_strategy_create");
  expectReason(std::to_string(_symbol + 1000));

  lrvx_clear_last_error();
  const uint32_t known[1] = {_symbol};
  EXPECT_EQ(lrvx_strategy_create(0xFFFF'FFFFu, known, 1, _registry, cb), nullptr);
  expectReason("4294967295");

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_strategy_create(1, nullptr, 1, _registry, cb), nullptr);
  expectReason("symbols");

  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_strategy_create_p(1, unknown, 1, _registry, &cb), nullptr);
  expectReason(std::to_string(_symbol + 1000));

  lrvx_clear_last_error();
  LrvxStrategyHandle ok = lrvx_strategy_create(1, known, 1, _registry, cb);
  EXPECT_NE(ok, nullptr);
  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  lrvx_strategy_destroy(ok);
  // No symbols at all is a strategy, as it was.
  ok = lrvx_strategy_create(2, nullptr, 0, _registry, cb);
  EXPECT_NE(ok, nullptr);
  lrvx_strategy_destroy(ok);
}

// The path of a file that cannot be read is in the message once.
TEST_F(CapiPathErrors, ValidateNamesTheFileOnce)
{
  EXPECT_EQ(lrvx_segment_validate(_missing.c_str()), 0);
  const std::string why = lastError();
  const size_t first = why.find(_missing);
  ASSERT_NE(first, std::string::npos) << why;
  EXPECT_EQ(why.find(_missing, first + 1), std::string::npos) << "named twice: " << why;
}

// "Cannot open file for reading" did not say which file; the C API appended
// the path. The validator's own message names it now, once.
TEST_F(CapiPathErrors, ValidateNamesAFileItCannotOpen)
{
  const std::string path = writeCsv("locked.lrvx", std::string(256, 'x'));
  std::filesystem::permissions(path, std::filesystem::perms::none);
  if (std::FILE* f = std::fopen(path.c_str(), "rb"))
  {
    std::fclose(f);
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    GTEST_SKIP() << "this user can read a file with no permission bits";
  }
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_segment_validate(path.c_str()), 0);
  const std::string why = lastError();
  std::filesystem::permissions(path, std::filesystem::perms::owner_all);

  const std::string expected = "Cannot open file for reading: " + path;
  const size_t at = why.find(expected);
  ASSERT_NE(at, std::string::npos) << why;
  EXPECT_EQ(why.find(path, at + expected.size()), std::string::npos) << "named twice: " << why;
}

namespace
{

// A segment of `n` trades under `name` in `dir`, alternating between symbols 1
// and 2, one second apart from `first_id` seconds on.
std::string writeTwoSymbolSegment(const std::filesystem::path& dir, const std::string& name,
                                  int first_id, int n)
{
  const auto spool = dir / "spool";
  LrvxDataWriterHandle w = lrvx_data_writer_create(spool.string().c_str(), 16, 1);
  if (w == nullptr)
  {
    return {};
  }
  for (int i = first_id; i < first_id + n; ++i)
  {
    lrvx_data_writer_write_trade(w, i * kSec, i * kSec, 100.0 + i % 50, 1.0,
                                 static_cast<uint64_t>(i), i % 2 == 0 ? 2 : 1, 0);
  }
  lrvx_data_writer_close(w);
  lrvx_data_writer_destroy(w);
  const auto path = dir / name;
  for (const auto& entry : std::filesystem::directory_iterator(spool))
  {
    if (entry.path().extension() == ".lrvx")
    {
      std::filesystem::rename(entry.path(), path);
      break;
    }
  }
  std::filesystem::remove_all(spool);
  return path.string();
}

// The ids of the trades in the one segment `path`, in the order they are read.
std::vector<uint64_t> tradeIds(const std::string& path)
{
  const auto alone = std::filesystem::path(path).parent_path() / "read_back";
  std::filesystem::remove_all(alone);
  std::filesystem::create_directories(alone);
  std::filesystem::copy_file(path, alone / "segment.lrvx");
  std::vector<uint64_t> ids;
  if (LrvxDataReaderHandle r = lrvx_data_reader_create(alone.string().c_str()))
  {
    std::vector<LrvxTradeRecord> out(20'000);
    out.resize(lrvx_data_reader_read_trades(r, out.data(), out.size()));
    for (const LrvxTradeRecord& t : out)
    {
      ids.push_back(t.trade_id);
    }
    lrvx_data_reader_destroy(r);
  }
  std::filesystem::remove_all(alone);
  return ids;
}

std::vector<uint64_t> idsFrom(uint64_t first, uint64_t last, uint64_t step = 1)
{
  std::vector<uint64_t> ids;
  for (uint64_t id = first; id <= last; id += step)
  {
    ids.push_back(id);
  }
  return ids;
}

std::string bytesOf(const std::string& path)
{
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<std::string> namesIn(const std::filesystem::path& dir)
{
  std::vector<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(dir))
  {
    names.push_back(entry.path().filename().string());
  }
  std::sort(names.begin(), names.end());
  return names;
}

// Inverts one byte in the middle of the file, past anything a header says.
void damage(const std::string& path)
{
  std::string bytes = bytesOf(path);
  ASSERT_GT(bytes.size(), 1000u);
  bytes[bytes.size() / 2] = static_cast<char>(~bytes[bytes.size() / 2]);
  std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

constexpr int kTape = 6000;

}  // namespace

// A segment rewritten under its own name holds what the same call writes to
// another path.
TEST_F(CapiPathErrors, SegmentsRewrittenInPlaceKeepTheirEvents)
{
  const std::string tape = writeTwoSymbolSegment(_root, "tape.lrvx", 1, kTape);
  ASSERT_EQ(tradeIds(tape), idsFrom(1, kTape));
  lrvx_clear_last_error();

  EXPECT_EQ(lrvx_segment_recompress(tape.c_str(), tape.c_str(), 1), 1) << lastError();
  EXPECT_EQ(tradeIds(tape), idsFrom(1, kTape)) << "after recompress to LZ4";
  EXPECT_EQ(lrvx_segment_recompress(tape.c_str(), tape.c_str(), 0), 1) << lastError();
  EXPECT_EQ(tradeIds(tape), idsFrom(1, kTape)) << "after recompress to none";

  const uint32_t both[2] = {1, 2};
  const LrvxExportResult copied =
      lrvx_segment_export(tape.c_str(), tape.c_str(), 3, 0, 0, both, 2);
  EXPECT_EQ(copied.success, 1) << lastError();
  EXPECT_EQ(copied.events_exported, static_cast<uint64_t>(kTape));
  EXPECT_EQ(tradeIds(tape), idsFrom(1, kTape)) << "after a binary export";

  const uint32_t odd[1] = {1};
  EXPECT_EQ(lrvx_segment_extract_symbols(tape.c_str(), tape.c_str(), odd, 1),
            static_cast<uint64_t>(kTape / 2));
  EXPECT_EQ(tradeIds(tape), idsFrom(1, kTape - 1, 2)) << "after extract_symbols";

  EXPECT_EQ(lrvx_segment_extract_time_range(tape.c_str(), tape.c_str(), 1001 * kSec, 4999 * kSec),
            2000u);
  EXPECT_EQ(tradeIds(tape), idsFrom(1001, 4999, 2)) << "after extract_time_range";

  EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  EXPECT_EQ(namesIn(_root), std::vector<std::string>{"tape.lrvx"});
}

TEST_F(CapiPathErrors, AMergeIntoOneOfItsInputsKeepsBoth)
{
  for (const uint8_t sort : {uint8_t{1}, uint8_t{0}})
  {
    SCOPED_TRACE(sort != 0 ? "sorted" : "unsorted");
    const std::string first = writeTwoSymbolSegment(_root, "first.lrvx", 1, kTape);
    const std::string second = writeTwoSymbolSegment(_root, "second.lrvx", kTape + 1, kTape);
    const std::string paths = first + '\0' + second + '\0';
    lrvx_clear_last_error();

    const LrvxMergeResult r =
        lrvx_segment_merge_full(paths.data(), 2, _root.string().c_str(), "first.lrvx", sort);
    EXPECT_EQ(r.success, 1) << lastError();
    EXPECT_EQ(r.segments_merged, 2u);
    EXPECT_EQ(r.events_written, static_cast<uint64_t>(2 * kTape));
    EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
    EXPECT_EQ(tradeIds(first), idsFrom(1, 2 * kTape));
    EXPECT_EQ(tradeIds(second), idsFrom(kTape + 1, 2 * kTape));
    EXPECT_EQ(namesIn(_root), (std::vector<std::string>{"first.lrvx", "second.lrvx"}));
  }
}

// A text export of a segment over the segment itself would leave neither.
TEST_F(CapiPathErrors, ATextExportOverItsOwnInputIsRefused)
{
  const std::string tape = writeTwoSymbolSegment(_root, "tape.lrvx", 1, 500);
  const std::string before = bytesOf(tape);
  for (const uint8_t format : {uint8_t{0}, uint8_t{1}, uint8_t{2}})
  {
    SCOPED_TRACE("format " + std::to_string(format));
    lrvx_clear_last_error();
    const LrvxExportResult r =
        lrvx_segment_export(tape.c_str(), tape.c_str(), format, 0, 0, nullptr, 0);
    EXPECT_EQ(r.success, 0);
    EXPECT_EQ(r.events_exported, 0u);
    expectReason("lrvx_segment_export");
    expectReason(tape);
    EXPECT_TRUE(bytesOf(tape) == before) << "the segment changed";
  }
  EXPECT_EQ(namesIn(_root), std::vector<std::string>{"tape.lrvx"});
}

// What could be read of a damaged segment is not the segment: every call that
// would have written it fails, says which file, and writes nothing.
TEST_F(CapiPathErrors, ADamagedSegmentIsAnErrorThatNamesItAndWritesNothing)
{
  const std::string tape = writeTwoSymbolSegment(_root, "tape.lrvx", 1, kTape);
  damage(tape);
  const std::string damaged = bytesOf(tape);
  const std::string old = writeTwoSymbolSegment(_root, "old.lrvx", 1, 5);
  const std::string old_bytes = bytesOf(old);
  const uint32_t both[2] = {1, 2};

  for (const std::string& out : {tape, old, (_root / "free.lrvx").string()})
  {
    SCOPED_TRACE("output " + out);
    const auto nothingWritten = [&](const char* function)
    {
      expectReason(function);
      expectReason(tape);
      EXPECT_TRUE(bytesOf(tape) == damaged) << function << " changed its input";
      EXPECT_TRUE(bytesOf(old) == old_bytes) << function << " changed the older output";
      EXPECT_EQ(namesIn(_root), (std::vector<std::string>{"old.lrvx", "tape.lrvx"})) << function;
      std::ofstream(tape, std::ios::binary | std::ios::trunc) << damaged;
      std::ofstream(old, std::ios::binary | std::ios::trunc) << old_bytes;
      std::filesystem::remove(_root / "free.lrvx");
      lrvx_clear_last_error();
    };
    lrvx_clear_last_error();

    EXPECT_EQ(lrvx_segment_recompress(tape.c_str(), out.c_str(), 1), 0);
    nothingWritten("lrvx_segment_recompress");

    EXPECT_EQ(lrvx_segment_extract_symbols(tape.c_str(), out.c_str(), both, 2), 0u);
    nothingWritten("lrvx_segment_extract_symbols");

    EXPECT_EQ(lrvx_segment_extract_time_range(tape.c_str(), out.c_str(), kSec, kTape * kSec), 0u);
    nothingWritten("lrvx_segment_extract_time_range");

    const LrvxExportResult r = lrvx_segment_export(tape.c_str(), out.c_str(), 3, 0, 0, nullptr, 0);
    EXPECT_EQ(r.success, 0);
    EXPECT_EQ(r.events_exported, 0u);
    EXPECT_EQ(r.bytes_written, 0u);
    nothingWritten("lrvx_segment_export");
  }

  const auto parts = _root / "parts";
  const LrvxSplitResult split =
      lrvx_segment_split(tape.c_str(), parts.string().c_str(), 1, 0, 1000);
  EXPECT_EQ(split.success, 0);
  EXPECT_EQ(split.segments_created, 0u);
  EXPECT_EQ(split.events_written, 0u);
  expectReason("lrvx_segment_split");
  expectReason(tape);
  EXPECT_TRUE(!std::filesystem::exists(parts) || std::filesystem::is_empty(parts));
}

// With a damaged segment among the inputs a merge is short, so it does not
// replace a file that is already at the output.
TEST_F(CapiPathErrors, AMergeWithADamagedSegmentLeavesTheOldOutput)
{
  const std::string good = writeTwoSymbolSegment(_root, "good.lrvx", 1, 100);
  const std::string bad = writeTwoSymbolSegment(_root, "bad.lrvx", 101, kTape);
  damage(bad);
  const std::string good_bytes = bytesOf(good);
  const std::string bad_bytes = bytesOf(bad);
  const std::string paths = good + '\0' + bad + '\0';
  lrvx_clear_last_error();

  const LrvxMergeResult r =
      lrvx_segment_merge_full(paths.data(), 2, _root.string().c_str(), "good.lrvx", 1);
  EXPECT_EQ(r.success, 0);
  EXPECT_EQ(r.events_written, 0u);
  EXPECT_EQ(r.bytes_written, 0u);
  expectReason("lrvx_segment_merge_full");
  expectReason(bad);
  expectReason(good);
  EXPECT_TRUE(bytesOf(good) == good_bytes) << "the output that was there changed";
  EXPECT_TRUE(bytesOf(bad) == bad_bytes) << "the damaged input changed";
  EXPECT_EQ(namesIn(_root), (std::vector<std::string>{"bad.lrvx", "good.lrvx"}));
}
