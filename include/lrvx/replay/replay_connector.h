/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/replay/abstract_replay_source.h"
#include "lrvx/replay/readers/binary_log_reader.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <thread>

namespace lrvx
{

struct ReplayConnectorConfig
{
  std::filesystem::path data_dir;
  ReplaySpeed speed{ReplaySpeed::max()};
  std::optional<int64_t> from_ns;
  std::optional<int64_t> to_ns;
  std::set<uint32_t> symbols;
};

class ReplayConnector : public IReplaySource
{
 public:
  explicit ReplayConnector(ReplayConnectorConfig config);
  ~ReplayConnector() override;

  void start() override;
  void stop() override;

  std::string exchangeId() const override { return "replay"; }

  std::optional<TimeRange> dataRange() const override;
  void setSpeed(ReplaySpeed speed) override;
  bool seekTo(int64_t timestamp_ns) override;
  bool isFinished() const override;
  int64_t currentPosition() const override;

 private:
  // Where the pace is counted from: `ts` in the recording was reached at
  // `wall`, and since then the recording moves at `speed`.
  struct Pace
  {
    double speed{0.0};
    int64_t ts{0};
    std::chrono::steady_clock::time_point wall;
  };

  std::unique_ptr<replay::BinaryLogReader> openReader() const;
  void replayLoop();
  void replayFrom(int64_t from_ts);
  bool interrupted() const;
  bool waitUntilDue(int64_t ts, int64_t last_ts, Pace& pace);
  void emitTradeFromRecord(const replay::TradeRecord& record);
  void emitBookFromRecord(const replay::BookRecordHeader& header,
                          const std::vector<replay::BookLevel>& bids,
                          const std::vector<replay::BookLevel>& asks);

  ReplayConnectorConfig _config;
  std::unique_ptr<replay::BinaryLogReader> _reader;

  std::thread _replay_thread;
  std::atomic<bool> _running{false};
  std::atomic<bool> _finished{false};
  std::atomic<int64_t> _current_pos{0};
  std::atomic<double> _speed_multiplier{0.0};

  std::atomic<int64_t> _seek_target{-1};

  // The replay thread waits on _wake, for the next event or, after the last
  // one, for a seek. _running, _seek_target and _speed_multiplier change under
  // _mutex, so that no change is missed; the replay reads them without it.
  // _reader is replaced under _mutex too, because dataRange() reads it on the
  // caller's thread.
  mutable std::mutex _mutex;
  std::condition_variable _wake;
  bool _stopped{false};

  // Keeps the memory of the last book event for the next one. Blocks above the
  // limit go to the system every time, and libstdc++ puts it at 4 KiB by itself,
  // which is 256 levels.
  std::pmr::unsynchronized_pool_resource _book_memory{
      std::pmr::pool_options{.max_blocks_per_chunk = 0, .largest_required_pool_block = 1024 * 1024}};
};

}  // namespace lrvx
