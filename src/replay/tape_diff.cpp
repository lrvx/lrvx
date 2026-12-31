/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/tape_diff.h"

#include "lrvx/error/lrvx_error.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/util/concurrency/jthread.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

namespace lrvx::replay
{

const char* tapeEventKindName(uint8_t kind) noexcept
{
  switch (static_cast<EventType>(kind))
  {
    case EventType::Trade:
      return "trade";
    case EventType::BookSnapshot:
      return "book_snapshot";
    case EventType::BookDelta:
      return "book_delta";
    case EventType::BookTop:
      return "book_top";
    case EventType::OptionQuote:
      return "option_quote";
    case EventType::PoolState:
      return "pool_state";
  }
  return "missing";
}

namespace
{

void requireTapeDirectory(const std::filesystem::path& dir)
{
  if (!std::filesystem::is_directory(dir))
  {
    throw lrvx::LrvxError("E_IO_001", "'" + dir.string() + "' is not a tape directory");
  }
}

void forEachEvent(const std::filesystem::path& dir, bool buffered, BinaryLogReader::EventCallback callback)
{
  ReaderConfig config{};
  config.data_dir = dir;
  config.strict_ordering = true;
  BinaryLogReader reader(config);
  const bool complete = buffered ? reader.forEach(std::move(callback))
                                 : reader.streamForEach(std::move(callback));
  if (!complete)
  {
    throw lrvx::LrvxError("E_IO_001", "Could not read tape '" + dir.string() + "'");
  }
}

template <typename Read>
auto withLateEventFallback(Read read)
{
  try
  {
    return read(/*buffered=*/false);
  }
  catch (const lrvx::LrvxError& error)
  {
    if (error.code() != "E_DATA_002")
    {
      throw;
    }
  }
  // The first walk has unwound. Restart with fresh readers and result state.
  return read(/*buffered=*/true);
}

// Adapt one tape's callback reader to pull events in lockstep with the other.
// The reader retains its normal segment ordering; this queue adds only a
// fixed number of events, even when one side is much longer than the other.
class TapeEventStream
{
 public:
  TapeEventStream(const std::filesystem::path& dir, bool buffered)
      : _worker([this, dir, buffered]
                {
                  try
                  {
                    forEachEvent(dir, buffered, [this](const ReplayEvent& event)
                                 {
                                   std::unique_lock lock(_mutex);
                                   _ready.wait(lock, [this] { return _stopped || _events.size() < kBufferSize; });
                                   if (_stopped)
                                   {
                                     return false;
                                   }
                                   _events.push_back(event);
                                   _ready.notify_one();
                                   return true;
                                 });
                  }
                  catch (...)
                  {
                    std::lock_guard lock(_mutex);
                    _failure = std::current_exception();
                  }
                  std::lock_guard lock(_mutex);
                  _done = true;
                  _ready.notify_one(); })
  {
  }

  ~TapeEventStream()
  {
    std::lock_guard lock(_mutex);
    _stopped = true;
    _ready.notify_one();
  }

  bool next(ReplayEvent& event)
  {
    std::unique_lock lock(_mutex);
    _ready.wait(lock, [this]
                { return _done || !_events.empty(); });
    if (_events.empty())
    {
      if (_failure)
      {
        std::rethrow_exception(_failure);
      }
      return false;
    }
    event = std::move(_events.front());
    _events.pop_front();
    _ready.notify_one();
    return true;
  }

 private:
  static constexpr std::size_t kBufferSize = 64;
  std::mutex _mutex;
  std::condition_variable _ready;
  std::deque<ReplayEvent> _events;
  std::exception_ptr _failure;
  bool _done{false};
  bool _stopped{false};
  // Destroy the worker before the queue and its synchronization members.
  jthread _worker;
};

bool sameLevel(const BookLevel& a, const BookLevel& b)
{
  return a.price_raw == b.price_raw && a.qty_raw == b.qty_raw;
}

bool isBook(EventType type)
{
  return type == EventType::BookSnapshot || type == EventType::BookDelta || type == EventType::BookTop;
}

auto optionFields(const OptionQuoteRecord& q)
{
  return std::tie(q.mark_price_raw, q.index_price_raw, q.underlying_price_raw,
                  q.iv_raw, q.bid_price_raw, q.ask_price_raw, q.bid_size_raw,
                  q.ask_size_raw, q.bid_iv_raw, q.ask_iv_raw, q.open_interest_raw,
                  q.instrument, q.exchange_id);
}

bool sameEvent(const ReplayEvent& a, const ReplayEvent& b, int64_t tolerance)
{
  const auto earlier = static_cast<uint64_t>(std::min(a.timestamp_ns, b.timestamp_ns));
  const auto later = static_cast<uint64_t>(std::max(a.timestamp_ns, b.timestamp_ns));
  if (a.type != b.type || a.symbolId() != b.symbolId() || tolerance < 0 ||
      later - earlier > static_cast<uint64_t>(tolerance))
  {
    return false;
  }
  switch (a.type)
  {
    case EventType::Trade:
      return std::tie(a.trade.price_raw, a.trade.qty_raw, a.trade.side,
                      a.trade.instrument, a.trade.exchange_id) ==
             std::tie(b.trade.price_raw, b.trade.qty_raw, b.trade.side,
                      b.trade.instrument, b.trade.exchange_id);
    case EventType::BookSnapshot:
    case EventType::BookDelta:
    case EventType::BookTop:
      return std::tie(a.book_header.instrument, a.book_header.exchange_id) ==
                 std::tie(b.book_header.instrument, b.book_header.exchange_id) &&
             std::ranges::equal(a.bids, b.bids, sameLevel) &&
             std::ranges::equal(a.asks, b.asks, sameLevel);
    case EventType::OptionQuote:
      return optionFields(a.option_quote) == optionFields(b.option_quote);
    case EventType::PoolState:
      return std::tie(a.pool_state_header.sub_type, a.pool_state_header.venue, a.pool_state_header.exchange_id) ==
                 std::tie(b.pool_state_header.sub_type, b.pool_state_header.venue, b.pool_state_header.exchange_id) &&
             a.pool_state_payload == b.pool_state_payload;
  }
  return false;
}

TapeDiffTrade describe(const ReplayEvent* event)
{
  if (event == nullptr)
  {
    return {};
  }
  TapeDiffTrade side{.exchange_ts_ns = event->timestamp_ns, .symbol_id = event->symbolId()};
  if (event->type == EventType::Trade)
  {
    side.price_raw = event->trade.price_raw;
    side.qty_raw = event->trade.qty_raw;
    side.side = event->trade.side;
  }
  return side;
}

bool describeLevel(const std::vector<BookLevel>& left, const std::vector<BookLevel>& right,
                   uint8_t side, TapeDiffMismatch& mismatch)
{
  const auto [a, b] = std::ranges::mismatch(left, right, sameLevel);
  if (a == left.end() && b == right.end())
  {
    return false;
  }
  mismatch.left.side = side;
  mismatch.right.side = side;
  if (a != left.end())
  {
    mismatch.left.price_raw = a->price_raw;
    mismatch.left.qty_raw = a->qty_raw;
  }
  if (b != right.end())
  {
    mismatch.right.price_raw = b->price_raw;
    mismatch.right.qty_raw = b->qty_raw;
  }
  return true;
}

void comparePair(const ReplayEvent* left, const ReplayEvent* right, uint64_t index,
                 const TapeDiffOptions& opts, TapeDiffResult& result)
{
  if (left != nullptr)
  {
    ++result.left_events.at(static_cast<uint8_t>(left->type));
  }
  if (right != nullptr)
  {
    ++result.right_events.at(static_cast<uint8_t>(right->type));
  }
  if (left != nullptr && right != nullptr && sameEvent(*left, *right, opts.field_tolerance_ns))
  {
    return;
  }
  if (!result.first_divergence_index.has_value())
  {
    result.first_divergence_index = index;
  }
  if (opts.max_mismatches != 0 && result.mismatches.size() >= opts.max_mismatches)
  {
    return;
  }
  TapeDiffMismatch mismatch{index, describe(left), describe(right),
                            left ? static_cast<uint8_t>(left->type) : uint8_t{0},
                            right ? static_cast<uint8_t>(right->type) : uint8_t{0}};
  if (left != nullptr && right != nullptr && isBook(left->type) && isBook(right->type) &&
      !describeLevel(left->bids, right->bids, 0, mismatch))
  {
    describeLevel(left->asks, right->asks, 1, mismatch);
  }
  result.mismatches.push_back(mismatch);
}

TapeDiffResult compareTapes(const std::filesystem::path& left,
                            const std::filesystem::path& right,
                            const TapeDiffOptions& opts, bool buffered)
{
  TapeDiffResult result;
  result.left_path = left.string();
  result.right_path = right.string();
  TapeEventStream other(right, buffered);
  ReplayEvent rhs;
  uint64_t index = 0;
  forEachEvent(left, buffered, [&](const ReplayEvent& lhs)
               {
                 comparePair(&lhs, other.next(rhs) ? &rhs : nullptr, index++, opts, result);
                 return true; });
  while (other.next(rhs))
  {
    comparePair(nullptr, &rhs, index++, opts, result);
  }
  result.left_count = result.left_events[static_cast<uint8_t>(EventType::Trade)];
  result.right_count = result.right_events[static_cast<uint8_t>(EventType::Trade)];
  result.equal = !result.first_divergence_index.has_value();
  return result;
}

TapeSummary summarizeTape(const std::filesystem::path& dir, bool buffered)
{
  TapeSummary summary;
  bool first = true;
  std::set<uint32_t> symbols;
  forEachEvent(dir, buffered, [&](const ReplayEvent& event)
               {
                 ++summary.events.at(static_cast<uint8_t>(event.type));
                 if (first)
                 {
                   summary.first_ts_ns = event.timestamp_ns;
                   summary.last_ts_ns = event.timestamp_ns;
                   first = false;
                 }
                 summary.first_ts_ns = std::min(summary.first_ts_ns, event.timestamp_ns);
                 summary.last_ts_ns = std::max(summary.last_ts_ns, event.timestamp_ns);
                 if (event.type == EventType::Trade)
                 {
                   symbols.insert(event.trade.symbol_id);
                 }
                 return true; });
  summary.trade_symbol_ids.assign(symbols.begin(), symbols.end());
  return summary;
}

}  // namespace

TapeDiffResult diffTapes(const std::filesystem::path& left,
                         const std::filesystem::path& right,
                         const TapeDiffOptions& opts)
{
  requireTapeDirectory(left);
  requireTapeDirectory(right);
  return withLateEventFallback([&](bool buffered)
                               { return compareTapes(left, right, opts, buffered); });
}

TapeSummary inspectTape(const std::filesystem::path& dir)
{
  requireTapeDirectory(dir);
  return withLateEventFallback([&](bool buffered)
                               { return summarizeTape(dir, buffered); });
}

}  // namespace lrvx::replay
