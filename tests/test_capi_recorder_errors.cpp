// tests/test_capi_recorder_errors.cpp
//
// What the C API says about a recording that cannot begin in a directory, and
// about events that did not reach the disk: the reason is in
// lrvx_last_error_message, and the recorder counts them in
// lrvx_binary_log_recorder_hook_errors.

#include "lrvx/capi/lrvx_capi.h"
#include "support/recordings.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

using namespace lrvx::replay;
using namespace lrvx::test_segments;

namespace
{

std::string lastError() { return lrvx_last_error_message(); }

class CapiRecorderErrors : public SegmentFilesTest
{
 protected:
  void SetUp() override
  {
    SegmentFilesTest::SetUp();
    lrvx_clear_last_error();
  }

  // Four trades of BTCUSDT on bybit, perpetual.
  fs::path earlier() const
  {
    const fs::path dir = fresh("tape");
    writeSegment(dir / "earlier.lrvx", {trade(0), trade(1), trade(2), trade(3)});
    EXPECT_TRUE(bybitPerpetual({kBtc}).save(metadataOf(dir)));
    return dir;
  }

  // Makes the call without an error of an earlier one, and expects that it
  // leaves one with this text.
  static void expectReason(const std::function<void()>& call, const std::string& text)
  {
    lrvx_clear_last_error();
    call();
    EXPECT_NE(lrvx_last_error_code(), 0);
    EXPECT_TRUE(contains(lastError(), text)) << '"' << lastError() << "\" does not say " << text;
  }

  static void expectNoError(const std::function<void()>& call)
  {
    lrvx_clear_last_error();
    call();
    EXPECT_EQ(lrvx_last_error_code(), 0) << lastError();
  }
};

bool writeTrade(LrvxDataWriterHandle writer, int i)
{
  const auto t = trade(i).trade;
  return lrvx_data_writer_write_trade(writer, t.exchange_ts_ns, t.recv_ts_ns, 100.0 + i, 1.0,
                                      t.trade_id, t.symbol_id, 0) == 1;
}

// A recorder and the runner that feeds, starts and stops it.
class Recorded
{
 public:
  explicit Recorded(LrvxBinaryLogRecorderHookHandle hook)
      : _hook(hook),
        _registry(lrvx_registry_create()),
        _symbol(lrvx_registry_add_symbol(_registry, "bybit", "BTCUSDT", 0.01)),
        _runner(lrvx_runner_create(_registry, [](void*, const LrvxSignal*) {}, nullptr))
  {
    lrvx_runner_set_market_data_recorder(_runner, lrvx_binary_log_recorder_hook_as_recorder(hook));
  }
  ~Recorded()
  {
    lrvx_runner_destroy(_runner);
    lrvx_registry_destroy(_registry);
    lrvx_binary_log_recorder_hook_destroy(_hook);
  }
  Recorded(const Recorded&) = delete;
  Recorded& operator=(const Recorded&) = delete;

  uint32_t symbol() const { return _symbol; }
  void start() { lrvx_runner_start(_runner); }
  void stop() { lrvx_runner_stop(_runner); }
  void trades(int first, int count)
  {
    for (int i = first; i < first + count; ++i)
    {
      lrvx_runner_on_trade(_runner, _symbol, 100.0 + i, 1.0, 1, trade(i).trade.exchange_ts_ns);
    }
  }

 private:
  LrvxBinaryLogRecorderHookHandle _hook;
  LrvxRegistryHandle _registry;
  uint32_t _symbol;
  LrvxRunnerHandle _runner;
};

// ---- a recording that cannot begin -----------------------------------------

TEST_F(CapiRecorderErrors, ARecorderOfAnotherVenueIsRefused)
{
  const fs::path dir = earlier();
  const auto before = listing(dir);
  const std::string file = metadataOf(dir).string();
  LrvxBinaryLogRecorderHookHandle hook = nullptr;
  expectReason([&]
               { hook = lrvx_binary_log_recorder_hook_create_ex(dir.string().c_str(), 0, 0, 0,
                                                                "binance", "perpetual"); },
               file);
  EXPECT_EQ(hook, nullptr);
  EXPECT_TRUE(contains(lastError(), "binance")) << lastError();
  expectReason([&]
               { hook = lrvx_binary_log_recorder_hook_create_ex(dir.string().c_str(), 0, 0, 0,
                                                                "bybit", "spot"); },
               file);
  EXPECT_EQ(hook, nullptr);

  spit(metadataOf(dir), "no JSON");
  expectReason([&]
               { hook = lrvx_binary_log_recorder_hook_create_ex(dir.string().c_str(), 0, 0, 0,
                                                                "bybit", "perpetual"); },
               file);
  EXPECT_EQ(hook, nullptr);
  spit(metadataOf(dir), before.at("metadata.json"));
  EXPECT_TRUE(untouched(before, dir));
}

TEST_F(CapiRecorderErrors, ASymbolThatIsRefusedLeavesTheRecordingAsItWas)
{
  const fs::path dir = earlier();
  LrvxBinaryLogRecorderHookHandle hook = nullptr;
  expectNoError([&]
                { hook = lrvx_binary_log_recorder_hook_create_ex(dir.string().c_str(), 0, 0, 0,
                                                                 "bybit", "perpetual"); });
  ASSERT_NE(hook, nullptr);
  {
    Recorded recorded(hook);
    ASSERT_EQ(recorded.symbol(), 1u);
    const auto addEthAsOne = [&]
    { lrvx_binary_log_recorder_hook_add_symbol(hook, 1, "ETHUSDT", "ETH", "USDT", 2, 4); };
    const std::string both = "Symbol 1 is BTCUSDT (bybit perpetual) in " +
                             metadataOf(dir).string() +
                             " and ETHUSDT (bybit perpetual) in this recording";
    expectReason(addEthAsOne, both);
    recorded.start();
    recorded.trades(10, 1);
    expectReason(addEthAsOne, both);
    expectNoError([&]
                  { lrvx_binary_log_recorder_hook_add_symbol(hook, 1, "BTCUSDT", "BTC", "USDT", 2, 5); });
    expectNoError([&]
                  { lrvx_binary_log_recorder_hook_add_symbol(hook, 2, "SOLUSDT", "SOL", "USDT", 3, 2); });
    recorded.trades(11, 1);
    recorded.stop();
    EXPECT_EQ(lrvx_binary_log_recorder_hook_errors(hook), 0u);
    EXPECT_EQ(lrvx_binary_log_recorder_hook_stats(hook).trades_written, 2u);
  }
  EXPECT_EQ(namesOf(fileIn(dir)), (Names{{1, "BTCUSDT"}, {2, "SOLUSDT"}}));
  const auto read = tradesIn(dir);
  ASSERT_EQ(read.count("BTCUSDT"), 1u);
  EXPECT_EQ(read.at("BTCUSDT").size(), 6u);
}

// ---- events that did not reach the disk ------------------------------------

TEST_F(CapiRecorderErrors, FlushAndCloseSayWhatWasLostEveryTime)
{
  const fs::path dir = fresh("tape");
  LrvxDataWriterHandle writer = lrvx_data_writer_create(dir.string().c_str(), 0, 0);
  ASSERT_NE(writer, nullptr);
  fs::remove_all(dir);
  spit(dir, "a file in the place of the directory");
  EXPECT_FALSE(writeTrade(writer, 0));

  const std::string path = (dir / "").string();
  std::vector<std::string> said;
  for (int round = 0; round < 2; ++round)
  {
    expectReason([&]
                 { lrvx_data_writer_flush(writer); },
                 "Cannot write " + path);
    said.push_back(lastError());
    expectReason([&]
                 { lrvx_data_writer_close(writer); },
                 "Cannot write " + path);
    EXPECT_EQ(lrvx_data_writer_stats(writer).trades_written, 0u);
  }
#ifndef _WIN32
  EXPECT_TRUE(contains(said[0], std::generic_category().message(ENOTDIR))) << said[0];
#endif
  EXPECT_EQ(said[0], said[1]);
  lrvx_data_writer_destroy(writer);
}

TEST_F(CapiRecorderErrors, AWriterThatLostNothingHasNoError)
{
  const fs::path dir = fresh("tape");
  LrvxDataWriterHandle writer = lrvx_data_writer_create(dir.string().c_str(), 0, 0);
  ASSERT_NE(writer, nullptr);
  expectNoError([&]
                {
                  EXPECT_TRUE(writeTrade(writer, 0));
                  lrvx_data_writer_flush(writer);
                  EXPECT_TRUE(writeTrade(writer, 1));
                  lrvx_data_writer_close(writer);
                  lrvx_data_writer_close(writer);
                  EXPECT_EQ(lrvx_data_writer_stats(writer).trades_written, 2u);
                  lrvx_data_writer_destroy(writer); });
}

#ifndef _WIN32
TEST_F(CapiRecorderErrors, AFullDiskIsReportedByFlushAndClose)
{
  for (const bool at_close : {false, true})
  {
    SCOPED_TRACE(at_close ? "close" : "flush");
    const fs::path dir = fresh("tape");
    LrvxDataWriterHandle writer = lrvx_data_writer_create(dir.string().c_str(), 0, 0);
    ASSERT_NE(writer, nullptr);
    for (int i = 0; i < 20; ++i)
    {
      EXPECT_TRUE(writeTrade(writer, i));
    }
    lrvx_clear_last_error();
    bool capped = false;
    {
      const FileSizeCap cap(10);
      capped = cap.set();
      if (at_close)
      {
        lrvx_data_writer_close(writer);
      }
      else
      {
        lrvx_data_writer_flush(writer);
      }
    }
    ASSERT_TRUE(capped);
    const std::string first = lastError();
    EXPECT_NE(lrvx_last_error_code(), 0);
    EXPECT_TRUE(contains(first, "Cannot write " + (dir / "").string())) << first;
    EXPECT_TRUE(contains(first, std::generic_category().message(EFBIG))) << first;

    // The disk has room again, and the loss is still said.
    expectReason([&]
                 { lrvx_data_writer_flush(writer); },
                 std::generic_category().message(EFBIG));
    expectReason([&]
                 { lrvx_data_writer_close(writer); },
                 std::generic_category().message(EFBIG));
    EXPECT_EQ(lrvx_data_writer_stats(writer).trades_written, 20u);
    lrvx_data_writer_destroy(writer);
  }
}
#endif

TEST_F(CapiRecorderErrors, TheRecorderCountsTheEventsItLost)
{
  const fs::path dir = fresh("tape");
  LrvxBinaryLogRecorderHookHandle hook =
      lrvx_binary_log_recorder_hook_create_ex(dir.string().c_str(), 0, 0, 0, "bybit", "perpetual");
  ASSERT_NE(hook, nullptr);
  Recorded recorded(hook);
  EXPECT_EQ(lrvx_binary_log_recorder_hook_errors(hook), 0u);
  recorded.start();
  recorded.trades(0, 2);
  recorded.stop();
  EXPECT_EQ(lrvx_binary_log_recorder_hook_errors(hook), 0u);

  recorded.start();
  fs::remove_all(dir);
  spit(dir, "a file in the place of the directory");
  recorded.trades(2, 1);
  const uint64_t one = lrvx_binary_log_recorder_hook_errors(hook);
  EXPECT_GE(one, 1u);
  recorded.trades(3, 2);
  EXPECT_EQ(lrvx_binary_log_recorder_hook_errors(hook), one + 2);
  EXPECT_EQ(lrvx_binary_log_recorder_hook_stats(hook).trades_written, 2u);
  recorded.stop();
  EXPECT_GE(lrvx_binary_log_recorder_hook_errors(hook), one + 2);
}

TEST_F(CapiRecorderErrors, WithoutARecorderThereAreNoErrorsToCount)
{
  lrvx_clear_last_error();
  EXPECT_EQ(lrvx_binary_log_recorder_hook_errors(nullptr), 0u);
  EXPECT_EQ(lrvx_last_error_code(), 1);
}

}  // namespace
