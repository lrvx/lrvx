/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/replay_connector.h"

#include "lrvx/log/log.h"
#include "lrvx/util/base/time.h"
#include "lrvx/util/concurrency/thread_body.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <thread>

namespace lrvx
{

ReplayConnector::ReplayConnector(ReplayConnectorConfig config)
    : _config(std::move(config)), _speed_multiplier(_config.speed.multiplier)
{
  _pmr_resource = std::make_unique<std::pmr::monotonic_buffer_resource>(1024 * 1024);
}

ReplayConnector::~ReplayConnector() { stop(); }

std::unique_ptr<replay::BinaryLogReader> ReplayConnector::openReader() const
{
  return std::make_unique<replay::BinaryLogReader>(replay::ReaderConfig{
      .data_dir = _config.data_dir,
      .from_ns = _config.from_ns,
      .to_ns = _config.to_ns,
      .symbols = _config.symbols,
  });
}

void ReplayConnector::start()
{
  std::unique_ptr<replay::BinaryLogReader> reader;
  try
  {
    // Throws when the directory does not exist, before anything has started.
    reader = openReader();
  }
  catch (const std::exception& error)
  {
    LRVX_LOG_ERROR("ReplayConnector: cannot start: " << error.what());
    if (!_running.load())
    {
      _finished.store(true);
    }
    throw;
  }
  {
    std::lock_guard lock(_mutex);
    if (_running.exchange(true))
    {
      return;
    }
    _stopped = false;
    _finished.store(false);
    _reader = std::move(reader);
  }

  _replay_thread = makeThread("lrvx.replay.connector", [this]
                              { replayLoop(); });
}

void ReplayConnector::stop()
{
  {
    std::lock_guard lock(_mutex);
    _running.store(false);
    _stopped = true;
    _seek_target.store(-1);
  }
  _wake.notify_all();
  if (_replay_thread.joinable())
  {
    _replay_thread.join();
  }
  std::lock_guard lock(_mutex);
  _reader.reset();
}

bool ReplayConnector::interrupted() const
{
  return !_running.load(std::memory_order_relaxed) ||
         _seek_target.load(std::memory_order_relaxed) >= 0;
}

// Waits until the event at `ts` is due. `last_ts` is the event before it.
// Returns false when a stop or a seek came first.
bool ReplayConnector::waitUntilDue(int64_t ts, int64_t last_ts, Pace& pace)
{
  using Clock = std::chrono::steady_clock;
  constexpr double kShortestWaitNs = 1e6;
  constexpr double kLongestWaitNs = 3.6e12;  // an hour; the loop then waits again

  while (true)
  {
    const double speed = _speed_multiplier.load(std::memory_order_relaxed);
    const auto now = Clock::now();
    if (speed != pace.speed)
    {
      // Count from here: the point the old speed had reached between the two
      // events. From max() that is the last event.
      const double elapsed_ns = std::chrono::duration<double, std::nano>(now - pace.wall).count();
      const double left = static_cast<double>(ts - pace.ts) - elapsed_ns * pace.speed;
      const int64_t reached = pace.speed <= 0.0 ? last_ts
                              : left <= 0.0     ? ts
                                                : ts - static_cast<int64_t>(left);
      pace = {speed, std::min(std::max(reached, last_ts), ts), now};
    }
    if (!(speed > 0.0))
    {
      return true;
    }

    const double wait_ns =
        static_cast<double>(ts - pace.ts) / speed -
        std::chrono::duration<double, std::nano>(now - pace.wall).count();
    if (wait_ns <= kShortestWaitNs)
    {
      return true;
    }

    std::unique_lock lock(_mutex);
    _wake.wait_for(lock,
                   std::chrono::nanoseconds(
                       static_cast<int64_t>(std::min(wait_ns, kLongestWaitNs))),
                   [&]
                   { return interrupted() ||
                            _speed_multiplier.load(std::memory_order_relaxed) != speed; });
    if (interrupted())
    {
      return false;
    }
  }
}

void ReplayConnector::replayLoop()
{
  bool reopen = false;
  std::unique_lock lock(_mutex);
  while (_running.load())
  {
    const int64_t from_ts = _seek_target.exchange(-1);
    lock.unlock();
    try
    {
      if (reopen)
      {
        auto reader = openReader();
        std::lock_guard guard(_mutex);
        _reader = std::move(reader);
      }
      reopen = true;
      replayFrom(from_ts);
    }
    catch (const std::exception& error)
    {
      LRVX_LOG_ERROR("ReplayConnector: the replay ended early: " << error.what());
    }
    lock.lock();

    if (!interrupted())
    {
      _finished.store(true);
      _wake.wait(lock, [this]
                 { return interrupted(); });
    }
  }
  _finished.store(true);
}

void ReplayConnector::replayFrom(int64_t from_ts)
{
  std::optional<int64_t> last_event_ts;
  Pace pace;

  auto callback = [&](const replay::ReplayEvent& event) -> bool
  {
    if (interrupted())
    {
      return false;
    }

    _current_pos.store(event.timestamp_ns, std::memory_order_relaxed);

    if ((_speed_multiplier.load(std::memory_order_relaxed) > 0.0 || pace.speed > 0.0) &&
        !waitUntilDue(event.timestamp_ns, last_event_ts.value_or(event.timestamp_ns), pace))
    {
      return false;
    }
    last_event_ts = event.timestamp_ns;

    // Dispatch on the frame's own type. "Trade, else book" turned every
    // side-channel frame into a book update: the reader parses an
    // OptionQuote or a PoolState into its own member and leaves
    // book_header holding the previous book event, so what went out was
    // that book's symbol and timestamp with both sides emptied -- a
    // wipe of a book nobody had touched. The format is additive, so a
    // frame type this build does not publish is skipped, not guessed at.
    switch (event.type)
    {
      case replay::EventType::Trade:
        emitTradeFromRecord(event.trade);
        break;
      case replay::EventType::BookSnapshot:
      case replay::EventType::BookDelta:
      case replay::EventType::BookTop:
        emitBookFromRecord(event.book_header, event.bids, event.asks);
        break;
      case replay::EventType::OptionQuote:
      case replay::EventType::PoolState:
        break;
    }

    return true;
  };

  const bool completed = from_ts > 0 ? _reader->forEachFrom(from_ts, callback)
                                     : _reader->forEach(callback);
  if (!completed && !interrupted())
  {
    LRVX_LOG_ERROR("ReplayConnector: the recording in " << _config.data_dir.string()
                                                        << " could not be read to its end");
  }
}

void ReplayConnector::emitTradeFromRecord(const replay::TradeRecord& record)
{
  TradeEvent event{};
  event.trade.symbol = record.symbol_id;
  event.trade.instrument = static_cast<InstrumentType>(record.instrument);
  event.trade.price = Price::fromRaw(record.price_raw);
  event.trade.quantity = Quantity::fromRaw(record.qty_raw);
  event.trade.isBuy = (record.side == 0);
  event.trade.exchangeTsNs = UnixNanos::fromRaw(record.exchange_ts_ns);

  event.trade_id = record.trade_id;
  // A tape's recv_ts is a wall-clock recording; the live field is monotonic.
  // Replay reuses the field as "position on the recorded timeline", which is
  // the one place the domains legitimately meet -- and now it is explicit.
  event.recvNs = MonoNanos::fromRaw(static_cast<uint64_t>(record.recv_ts_ns));
  event.exchangeMsgTsNs = UnixNanos::fromRaw(record.exchange_ts_ns);
  event.sourceExchange = record.exchange_id;

  emitTrade(event);
}

void ReplayConnector::emitBookFromRecord(const replay::BookRecordHeader& header,
                                         const std::vector<replay::BookLevel>& bids,
                                         const std::vector<replay::BookLevel>& asks)
{
  _pmr_resource->release();

  BookUpdateEvent event(_pmr_resource.get());

  event.update.symbol = header.symbol_id;
  event.update.instrument = static_cast<InstrumentType>(header.instrument);
  event.update.type = (header.type == 0)   ? BookUpdateType::SNAPSHOT
                      : (header.type == 2) ? BookUpdateType::TOP_OF_BOOK
                                           : BookUpdateType::DELTA;
  event.update.exchangeTsNs = UnixNanos::fromRaw(header.exchange_ts_ns);

  event.seq = header.seq;
  event.recvNs = static_cast<MonoNanos>(header.recv_ts_ns);
  event.sourceExchange = header.exchange_id;

  event.update.bids.reserve(bids.size());
  for (const auto& level : bids)
  {
    event.update.bids.emplace_back(Price::fromRaw(level.price_raw),
                                   Quantity::fromRaw(level.qty_raw));
  }

  event.update.asks.reserve(asks.size());
  for (const auto& level : asks)
  {
    event.update.asks.emplace_back(Price::fromRaw(level.price_raw),
                                   Quantity::fromRaw(level.qty_raw));
  }

  emitBookUpdate(event);
}

std::optional<TimeRange> ReplayConnector::dataRange() const
{
  std::lock_guard lock(_mutex);
  if (!_reader)
  {
    return std::nullopt;
  }

  auto range = _reader->timeRange();
  if (!range)
  {
    return std::nullopt;
  }

  return TimeRange{range->first, range->second};
}

void ReplayConnector::setSpeed(ReplaySpeed speed)
{
  {
    std::lock_guard lock(_mutex);
    _speed_multiplier.store(speed.multiplier, std::memory_order_relaxed);
  }
  _wake.notify_all();
}

bool ReplayConnector::seekTo(int64_t timestamp_ns)
{
  if (timestamp_ns < 0)
  {
    return false;
  }

  {
    std::lock_guard lock(_mutex);
    if (_stopped)
    {
      return false;
    }
    _seek_target.store(timestamp_ns);
    if (_running.load())
    {
      _finished.store(false);
    }
  }
  _wake.notify_all();
  return true;
}

bool ReplayConnector::isFinished() const { return _finished.load(std::memory_order_relaxed); }

int64_t ReplayConnector::currentPosition() const
{
  return _current_pos.load(std::memory_order_relaxed);
}

}  // namespace lrvx
