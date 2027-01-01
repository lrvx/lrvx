/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/merged_tape_reader.h"

#include "lrvx/error/lrvx_error.h"
#include "lrvx/log/log.h"
#include "lrvx/replay/aggregator.h"
#include "lrvx/replay/readers/binary_log_reader.h"
#include "segment_bounds.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <numeric>
#include <queue>
#include <sstream>
#include <unordered_map>

namespace lrvx::replay
{

namespace
{

ReaderConfig makeReaderConfig(const std::filesystem::path& dir,
                              const std::optional<int64_t>& from_ns,
                              const std::optional<int64_t>& to_ns)
{
  ReaderConfig rc{};
  rc.data_dir = dir;
  rc.from_ns = from_ns;
  rc.to_ns = to_ns;
  return rc;
}

// Reads the whole tape. BinaryLogReader stops at a segment it cannot open.
template <typename Visit>
void readTape(const ReaderConfig& config, Visit visit)
{
  const bool whole = BinaryLogReader(config).forEach(
      [&visit](const ReplayEvent& ev)
      {
        visit(ev);
        return true;
      });
  if (!whole)
  {
    throw LrvxError("E_IO_001", "Cannot read every segment of " + config.data_dir.string() +
                                    ": the log names the one that did not open.");
  }
}

}  // namespace

MergedTapeReader::MergedTapeReader(MergedTapeReaderConfig config)
    : _config(std::move(config))
{
  if (_config.tape_dirs.empty())
  {
    throw lrvx::LrvxError("E_INPUT_001",
                          "MergedTapeReader: paths list is empty");
  }
  if (_config.reorder_window_ns < 0)
  {
    throw lrvx::LrvxError("E_VAL_002", "MergedTapeReader: reorder_window_ns is negative: " +
                                           std::to_string(_config.reorder_window_ns));
  }
  loadManifests();
  detectBookOverlap();
}

void MergedTapeReader::loadManifests()
{
  _manifests.reserve(_config.tape_dirs.size());
  _local_to_global.resize(_config.tape_dirs.size());
  _per_tape_stats.reserve(_config.tape_dirs.size());
  _inspect_total_events.reserve(_config.tape_dirs.size());

  std::unordered_map<std::string, uint32_t> key_to_global;
  auto canon_key = [](const std::string& exchange, const std::string& name)
  {
    return exchange + "\x1f" + name;  // unit-separator, can't appear in either
  };

  uint32_t next_global = 1;
  int64_t agg_first = 0;
  int64_t agg_last = 0;
  bool any_seen = false;

  for (size_t i = 0; i < _config.tape_dirs.size(); ++i)
  {
    const auto& dir = _config.tape_dirs[i];
    auto meta_path = RecordingMetadata::metadataPath(dir);
    auto loaded = RecordingMetadata::load(meta_path);
    if (!loaded)
    {
      throw lrvx::LrvxError(
          "E_INPUT_002",
          "MergedTapeReader: cannot load metadata.json from " + dir.string());
    }
    _manifests.push_back(*std::move(loaded));
    const auto& meta = _manifests.back();

    // Build local→global rekey table. Local ids may be sparse, so size to
    // max+1 and use -1 sentinel.
    uint32_t max_local = 0;
    for (const auto& s : meta.symbols)
    {
      max_local = std::max(max_local, s.symbol_id);
    }
    auto& table = _local_to_global[i];
    table.assign(static_cast<size_t>(max_local) + 1, -1);

    for (const auto& s : meta.symbols)
    {
      auto key = canon_key(meta.exchange, s.name);
      auto it = key_to_global.find(key);
      uint32_t global_id;
      if (it == key_to_global.end())
      {
        global_id = next_global++;
        key_to_global[key] = global_id;
        MergedSymbol sym{};
        sym.global_id = global_id;
        sym.exchange = meta.exchange;
        sym.name = s.name;
        sym.price_precision = s.price_precision;
        sym.qty_precision = s.qty_precision;
        _symbols.push_back(std::move(sym));
      }
      else
      {
        global_id = it->second;
        // Precision conflict on same (exchange, name) — data quality issue.
        auto& existing = _symbols[global_id - 1];
        if (existing.price_precision != s.price_precision ||
            existing.qty_precision != s.qty_precision)
        {
          std::ostringstream oss;
          oss << "MergedTapeReader: precision mismatch for (" << meta.exchange
              << ", " << s.name << "): tape "
              << _config.tape_dirs[i].string() << " has price_precision="
              << int(s.price_precision) << " qty_precision="
              << int(s.qty_precision) << " but global registry has "
              << "price_precision=" << int(existing.price_precision)
              << " qty_precision=" << int(existing.qty_precision);
          throw lrvx::LrvxError("E_INPUT_003", oss.str());
        }
      }
      table[s.symbol_id] = global_id;
    }

    // Stat the tape for time range + counts via a summary scan.
    auto summary = BinaryLogReader::inspect(dir);
    PerTapeStats st{};
    st.path = dir;
    st.first_event_ns = summary.first_event_ns;
    st.last_event_ns = summary.last_event_ns;
    // Manifest carries trade / book-update counts written by
    // `BinaryLogWriter::close()`. Legacy tapes (recorded before the
    // counts were added) report 0 here — `summary()` falls back to
    // `BinaryLogReader::inspect`'s lumped `total_events` so the
    // aggregate stays meaningful.
    st.trades = meta.total_trades;
    st.books = meta.total_book_updates;
    _per_tape_stats.push_back(st);
    _inspect_total_events.push_back(summary.total_events);

    if (summary.total_events > 0)
    {
      if (!any_seen)
      {
        agg_first = summary.first_event_ns;
        agg_last = summary.last_event_ns;
        any_seen = true;
      }
      else
      {
        agg_first = std::min(agg_first, summary.first_event_ns);
        agg_last = std::max(agg_last, summary.last_event_ns);
      }
    }
  }
  _time_range = {agg_first, agg_last};
}

void MergedTapeReader::detectBookOverlap()
{
  // For each global symbol that appears in more than one tape, if both
  // tapes carry books, their time ranges must not overlap. Trades are
  // permitted to overlap (faithful replay of what each writer saw).
  //
  // Heuristic: use the manifest's has_book_snapshots/deltas flag + the
  // tape's overall first/last event range. Per-symbol per-tape range
  // would need to scan, but tape-level coarse bound is enough to flag
  // the common case (two captures of the same venue/symbol).
  struct Slice
  {
    uint32_t tape_index;
    int64_t first;
    int64_t last;
    bool has_book;
  };
  std::unordered_map<uint32_t, std::vector<Slice>> per_global;
  for (size_t i = 0; i < _manifests.size(); ++i)
  {
    const auto& meta = _manifests[i];
    const bool has_book = meta.has_book_snapshots || meta.has_book_deltas || meta.has_book_tops;
    const auto& stats = _per_tape_stats[i];
    for (const auto& s : meta.symbols)
    {
      auto gid = globalIdForLocal(static_cast<uint32_t>(i), s.symbol_id);
      if (gid == 0)
      {
        continue;
      }
      per_global[gid].push_back(
          Slice{static_cast<uint32_t>(i), stats.first_event_ns,
                stats.last_event_ns, has_book});
    }
  }
  for (auto& [gid, slices] : per_global)
  {
    if (slices.size() < 2)
    {
      continue;
    }
    int n_book = 0;
    for (const auto& sl : slices)
    {
      if (sl.has_book)
      {
        ++n_book;
      }
    }
    if (n_book < 2)
    {
      continue;
    }
    // Check pairwise overlap among book-carrying slices.
    std::vector<Slice> book_slices;
    for (const auto& sl : slices)
    {
      if (sl.has_book)
      {
        book_slices.push_back(sl);
      }
    }
    std::sort(book_slices.begin(), book_slices.end(),
              [](const Slice& a, const Slice& b)
              { return a.first < b.first; });
    for (size_t i = 1; i < book_slices.size(); ++i)
    {
      if (book_slices[i].first <= book_slices[i - 1].last)
      {
        std::ostringstream oss;
        oss << "MergedTapeReader: overlapping book streams for global "
            << "symbol_id=" << gid << " (\""
            << _symbols[gid - 1].exchange << "/"
            << _symbols[gid - 1].name << "\"): tape "
            << _config.tape_dirs[book_slices[i - 1].tape_index].string()
            << " ["
            << book_slices[i - 1].first << ", "
            << book_slices[i - 1].last << "] overlaps tape "
            << _config.tape_dirs[book_slices[i].tape_index].string() << " ["
            << book_slices[i].first << ", " << book_slices[i].last << "]";
        throw OverlappingBookStreamError(oss.str());
      }
    }
  }
}

uint32_t MergedTapeReader::globalIdForLocal(uint32_t tape_index,
                                            uint32_t local_id) const
{
  const auto& table = _local_to_global[tape_index];
  if (local_id >= table.size())
  {
    return 0;
  }
  auto v = table[local_id];
  return v < 0 ? 0 : static_cast<uint32_t>(v);
}

bool MergedTapeReader::symbolPassesFilter(uint32_t global_id) const
{
  if (_config.symbol_filter.empty())
  {
    return true;
  }
  return std::find(_config.symbol_filter.begin(),
                   _config.symbol_filter.end(), global_id) !=
         _config.symbol_filter.end();
}

uint32_t MergedTapeReader::globalIdToRead(uint32_t tape_index, uint32_t local_id)
{
  const uint32_t gid = globalIdForLocal(tape_index, local_id);
  if (gid == 0 && _unnamed.emplace(tape_index, local_id).second)
  {
    LRVX_LOG_WARN("No symbol " << local_id << " in "
                               << RecordingMetadata::metadataPath(_config.tape_dirs[tape_index]).string()
                               << ": MergedTapeReader leaves its events out");
  }
  return gid != 0 && symbolPassesFilter(gid) ? gid : 0;
}

std::vector<MergedTradeRow> MergedTapeReader::readTrades()
{
  std::vector<MergedTradeRow> rows;
  for (size_t i = 0; i < _config.tape_dirs.size(); ++i)
  {
    readTape(
        makeReaderConfig(_config.tape_dirs[i], _config.from_ns, _config.to_ns),
        [&](const ReplayEvent& ev)
        {
          if (ev.type != EventType::Trade)
          {
            return;
          }
          const uint32_t gid = globalIdToRead(static_cast<uint32_t>(i), ev.trade.symbol_id);
          if (gid == 0)
          {
            return;
          }
          MergedTradeRow row{};
          row.exchange_ts_ns = ev.trade.exchange_ts_ns;
          row.recv_ts_ns = ev.trade.recv_ts_ns;
          row.price_raw = ev.trade.price_raw;
          row.qty_raw = ev.trade.qty_raw;
          row.trade_id = ev.trade.trade_id;
          row.global_symbol_id = gid;
          row.tape_index = static_cast<uint32_t>(i);
          row.side = ev.trade.side;
          rows.push_back(row);
        });
  }
  // (exchange_ts_ns, tape_index, recorded order). A trade record carries no
  // sequence number, so the order it was recorded in is the only thing left to
  // break a tie with -- and rows were collected one tape at a time in read
  // order, so a stable sort is what preserves it. std::sort does not: it
  // permutes equal keys once a tie group is wide enough to reach the quicksort
  // partition, and a batched venue print puts hundreds of trades on one
  // nanosecond.
  std::stable_sort(rows.begin(), rows.end(),
                   [](const MergedTradeRow& a, const MergedTradeRow& b)
                   {
                     if (a.exchange_ts_ns != b.exchange_ts_ns)
                     {
                       return a.exchange_ts_ns < b.exchange_ts_ns;
                     }
                     return a.tape_index < b.tape_index;
                   });
  return rows;
}

std::pair<std::vector<MergedBookRow>, std::vector<BookLevel>>
MergedTapeReader::readBooks()
{
  // First collect per-tape book events with their bid/ask vectors,
  // then sort, then materialize the flat level array in sorted order.
  struct Pending
  {
    MergedBookRow row;
    std::vector<BookLevel> bids;
    std::vector<BookLevel> asks;
  };
  std::vector<Pending> pending;

  for (size_t i = 0; i < _config.tape_dirs.size(); ++i)
  {
    readTape(
        makeReaderConfig(_config.tape_dirs[i], _config.from_ns, _config.to_ns),
        [&](const ReplayEvent& ev)
        {
          if (ev.type != EventType::BookSnapshot &&
              ev.type != EventType::BookDelta && ev.type != EventType::BookTop)
          {
            return;
          }
          const uint32_t gid =
              globalIdToRead(static_cast<uint32_t>(i), ev.book_header.symbol_id);
          if (gid == 0)
          {
            return;
          }
          Pending p{};
          p.row.exchange_ts_ns = ev.book_header.exchange_ts_ns;
          p.row.recv_ts_ns = ev.book_header.recv_ts_ns;
          p.row.seq = ev.book_header.seq;
          p.row.global_symbol_id = gid;
          p.row.tape_index = static_cast<uint32_t>(i);
          p.row.bid_count = ev.book_header.bid_count;
          p.row.ask_count = ev.book_header.ask_count;
          // The frame type (2 snapshot, 3 delta, 6 top), not the record
          // byte (0, 1, 2) that DataReader.read_book_updates returns.
          // Rows from here need mapping before DataWriter.write_books.
          p.row.event_type = (ev.type == EventType::BookSnapshot) ? 2
                             : (ev.type == EventType::BookTop)    ? 6
                                                                  : 3;
          p.bids = ev.bids;
          p.asks = ev.asks;
          pending.push_back(std::move(p));
        });
  }

  // (exchange_ts_ns, tape_index, seq). Unlike a trade, a book record carries
  // the venue's own sequence number, and that is the authority on the order
  // two updates stamped with the same nanosecond happened in -- a venue that
  // batches a book update commonly emits them seq-ascending under one
  // timestamp, and nothing guarantees the recorder wrote them in that order.
  // The sort stays stable so records that also tie on seq (seq == 0 when the
  // venue publishes none) keep the order they were recorded in.
  std::stable_sort(pending.begin(), pending.end(),
                   [](const Pending& a, const Pending& b)
                   {
                     if (a.row.exchange_ts_ns != b.row.exchange_ts_ns)
                     {
                       return a.row.exchange_ts_ns < b.row.exchange_ts_ns;
                     }
                     if (a.row.tape_index != b.row.tape_index)
                     {
                       return a.row.tape_index < b.row.tape_index;
                     }
                     return a.row.seq < b.row.seq;
                   });

  std::vector<MergedBookRow> rows;
  std::vector<BookLevel> levels;
  rows.reserve(pending.size());
  uint64_t offset = 0;
  for (auto& p : pending)
  {
    p.row.level_offset = offset;
    for (const auto& b : p.bids)
    {
      levels.push_back(b);
    }
    for (const auto& a : p.asks)
    {
      levels.push_back(a);
    }
    offset += p.bids.size() + p.asks.size();
    rows.push_back(p.row);
  }
  return {std::move(rows), std::move(levels)};
}

namespace
{

// One open segment and, while it waits in SegmentWalker::_open, the next event
// it will deliver.
struct OpenSegment
{
  explicit OpenSegment(const SegmentInfo& segment) : iter(segment.path), path(segment.path) {}

  BinaryLogIterator iter;
  std::filesystem::path path;
  size_t file_index{0};
  bool in_run{false};
  uint32_t symbol_id{0};  // of the event read last, as the file has it
  ReplayEvent head;
};

// Walks one tape's segments with BinaryLogIterator, the way
// BinaryLogReader::walk does: a run of segments with a proven lower bound is
// merged by time, so segments that cover the same hours come out interleaved,
// and any other segment is read on its own where its file name puts it.
// `keep` drops the events of symbols that were not asked for and gives the
// others the id they are delivered under.
template <typename Keep>
class SegmentWalker
{
 public:
  SegmentWalker(const std::vector<SegmentInfo>& read_order, std::optional<int64_t> from_ns,
                std::optional<int64_t> to_ns, Keep keep)
      : _from_ns(from_ns.value_or(std::numeric_limits<int64_t>::min())),
        _to_ns(to_ns.value_or(std::numeric_limits<int64_t>::max())),
        _keep(std::move(keep))
  {
    // A segment with no events when the tape was scanned has nothing to place.
    // Its writer may still be adding some; they are left out like the segments
    // that appear after the scan, since nothing says where they belong.
    for (const SegmentInfo& info : read_order)
    {
      if (info.event_count == 0)
      {
        continue;
      }
      const auto min = detail::provenMin(info);
      _segments.push_back(Segment{.info = info,
                                  .key = min.value_or(std::numeric_limits<int64_t>::min()),
                                  .in_run = min.has_value()});
      _ordered = _ordered && min;
    }
    std::vector<size_t> by_name(_segments.size());
    std::iota(by_name.begin(), by_name.end(), size_t{0});
    std::ranges::sort(by_name, {}, [&](size_t i) -> const auto&
                      { return _segments[i].info.path; });
    for (size_t name = 0; name < by_name.size(); ++name)
    {
      _segments[by_name[name]].file_index = name;
    }
  }

  // Whether next() never goes back in time.
  bool ordered() const noexcept { return _ordered; }

  bool next(ReplayEvent& out)
  {
    // The segment that gave the previous event usually gives this one too.
    if (_last && !read(*_last, out))
    {
      _last.reset();
    }
    if (_last)
    {
      if (!opensBefore(*_last, out.timestamp_ns) &&
          (_open.empty() || !later(out.timestamp_ns, _last->file_index, *_open.front())))
      {
        return true;
      }
      std::swap(_last->head, out);
      push(std::move(_last));
    }
    openDue();
    if (_open.empty())
    {
      return false;
    }
    std::ranges::pop_heap(_open, Later{});
    _last = std::move(_open.back());
    _open.pop_back();
    std::swap(_last->head, out);
    return true;
  }

  // The segment of the event next() returned last.
  const OpenSegment& source() const { return *_last; }

 private:
  struct Segment
  {
    SegmentInfo info;
    int64_t key{0};  // no event of the segment is earlier
    size_t file_index{0};
    bool in_run{false};
  };

  // (timestamp, file order); each segment is read front to back.
  static bool later(int64_t ts_ns, size_t file_index, const OpenSegment& other) noexcept
  {
    return ts_ns != other.head.timestamp_ns ? ts_ns > other.head.timestamp_ns
                                            : file_index > other.file_index;
  }
  struct Later
  {
    bool operator()(const std::unique_ptr<OpenSegment>& a,
                    const std::unique_ptr<OpenSegment>& b) const noexcept
    {
      return later(a->head.timestamp_ns, a->file_index, *b);
    }
  };

  // Whether the next segment can hold an event that goes before the one `open`
  // has at `ts_ns`.
  bool opensBefore(const OpenSegment& open, int64_t ts_ns) const
  {
    if (_next == _segments.size())
    {
      return false;
    }
    const Segment& segment = _segments[_next];
    return segment.in_run && open.in_run &&
           (segment.key < ts_ns || (segment.key == ts_ns && segment.file_index < open.file_index));
  }

  void openDue()
  {
    while (_next < _segments.size() &&
           (_open.empty() || opensBefore(*_open.front(), _open.front()->head.timestamp_ns)))
    {
      const Segment& segment = _segments[_next++];
      // The header's first/last_event_ns are arrival order on a compressed or
      // unsorted segment and prove nothing there.
      if (detail::provenOutside(segment.info, _from_ns, _to_ns))
      {
        continue;
      }
      auto open = std::make_unique<OpenSegment>(segment.info);
      if (!open->iter.isValid())
      {
        throw LrvxError("E_IO_001", "Cannot open segment " + segment.info.path.string() +
                                        " with " + std::to_string(_open.size()) +
                                        " more of its tape open.");
      }
      open->file_index = segment.file_index;
      open->in_run = segment.in_run;
      const auto min = detail::provenMin(segment.info);
      if (open->iter.hasIndex() && (!min || *min < _from_ns))
      {
        // Moves only within a Sorted segment, to the last index entry below
        // `from`; anything else is walked from its first event.
        open->iter.seekToTimestamp(_from_ns);
      }
      if (read(*open, open->head))
      {
        push(std::move(open));
      }
    }
  }

  bool read(OpenSegment& open, ReplayEvent& out)
  {
    while (open.iter.next(out))
    {
      if (out.timestamp_ns > _to_ns)
      {
        // An unsorted segment can hold earlier events further on.
        if (open.iter.header().isSorted())
        {
          return false;
        }
        continue;
      }
      if (out.timestamp_ns < _from_ns)
      {
        continue;
      }
      open.symbol_id = out.symbolId();
      if (_keep(out))
      {
        return true;
      }
    }
    return false;
  }

  void push(std::unique_ptr<OpenSegment> open)
  {
    _open.push_back(std::move(open));
    std::ranges::push_heap(_open, Later{});
  }

  std::vector<Segment> _segments;
  size_t _next{0};
  std::vector<std::unique_ptr<OpenSegment>> _open;  // min-heap by head
  std::unique_ptr<OpenSegment> _last;               // gave the last event, not in _open
  bool _ordered{true};
  int64_t _from_ns;
  int64_t _to_ns;
  Keep _keep;
};

// One tape in time order. When every segment of it is proven sorted the walk
// is in order already. Otherwise the events pass through a bounded reorder
// buffer, as in BinaryLogReader::streamForEach.
template <typename Keep>
class ReorderingWalker
{
 public:
  ReorderingWalker(const std::vector<SegmentInfo>& read_order, std::optional<int64_t> from_ns,
                   std::optional<int64_t> to_ns, int64_t reorder_window_ns, Keep keep)
      : _inner(read_order, from_ns, to_ns, std::move(keep)), _window_ns(reorder_window_ns)
  {
  }

  bool next(ReplayEvent& out)
  {
    if (_inner.ordered())
    {
      return _inner.next(out);
    }
    while (_heap.empty() || _heap.front().event.timestamp_ns >= safeBelow())
    {
      ReplayEvent ev;
      if (!_inner.next(ev))
      {
        break;
      }
      if (ev.timestamp_ns < safeBelow())
      {
        const OpenSegment& source = _inner.source();
        ev.setSymbolId(source.symbol_id);  // the message names the file
        throw LrvxError("E_DATA_002",
                        detail::lateEventMessage(ev, _watermark - ev.timestamp_ns, _window_ns,
                                                 source.path, source.iter.lastEventOffset()) +
                            " Pass a larger reorder_window_ns or pre-sort the tape.");
      }
      _watermark = std::max(_watermark, ev.timestamp_ns);
      _heap.push_back(Pending{std::move(ev), _arrivals++});
      std::ranges::push_heap(_heap, Later{});
    }
    if (_heap.empty())
    {
      return false;
    }
    std::ranges::pop_heap(_heap, Later{});
    out = std::move(_heap.back().event);
    _heap.pop_back();
    return true;
  }

 private:
  // Arrival number breaks timestamp ties, so events sharing a nanosecond
  // leave in the order the tape holds them.
  struct Pending
  {
    ReplayEvent event;
    uint64_t arrival;
  };
  struct Later
  {
    bool operator()(const Pending& a, const Pending& b) const noexcept
    {
      if (a.event.timestamp_ns != b.event.timestamp_ns)
      {
        return a.event.timestamp_ns > b.event.timestamp_ns;
      }
      return a.arrival > b.arrival;
    }
  };

  // Everything earlier has been read.
  int64_t safeBelow() const noexcept { return detail::windowStart(_watermark, _window_ns); }

  SegmentWalker<Keep> _inner;
  int64_t _window_ns;
  std::vector<Pending> _heap;
  uint64_t _arrivals{0};
  int64_t _watermark{std::numeric_limits<int64_t>::min()};
};

}  // namespace

bool MergedTapeReader::streamEvents(StreamCallback callback)
{
  if (!callback)
  {
    return false;
  }

  const size_t n_tapes = _config.tape_dirs.size();

  // Leaves the symbols that were not asked for out of the reorder buffer, and
  // gives the others their global id.
  const auto rekey = [this](uint32_t tape_index, ReplayEvent& ev)
  {
    const uint32_t gid = globalIdToRead(tape_index, ev.symbolId());
    ev.setSymbolId(gid);
    return gid != 0;
  };
  const auto rekeyTape = [&rekey](uint32_t tape_index)
  {
    return [&rekey, tape_index](ReplayEvent& ev)
    { return rekey(tape_index, ev); };
  };

  std::vector<ReorderingWalker<decltype(rekeyTape(0))>> walkers;
  walkers.reserve(n_tapes);
  std::vector<ReplayEvent> heads(n_tapes);
  std::vector<bool> alive(n_tapes, false);

  for (size_t i = 0; i < n_tapes; ++i)
  {
    const auto tape_index = static_cast<uint32_t>(i);
    // Read order, not file-name order: a tape filled out of order (an
    // archive import of day 3, then day 1) lists its segments out of time.
    const BinaryLogReader reader(
        makeReaderConfig(_config.tape_dirs[i], _config.from_ns, _config.to_ns));
    walkers.emplace_back(reader.segmentsInReadOrder(), _config.from_ns, _config.to_ns,
                         _config.reorder_window_ns, rekeyTape(tape_index));
    alive[i] = walkers[i].next(heads[i]);
  }

  // Min-heap by (timestamp_ns, tape_index). priority_queue is a
  // max-heap, hence the > comparator.
  struct HeapItem
  {
    int64_t ts_ns;
    uint32_t tape_index;
  };
  auto cmp = [](const HeapItem& a, const HeapItem& b)
  {
    if (a.ts_ns != b.ts_ns)
    {
      return a.ts_ns > b.ts_ns;
    }
    return a.tape_index > b.tape_index;
  };
  std::priority_queue<HeapItem, std::vector<HeapItem>, decltype(cmp)> heap(cmp);
  for (size_t i = 0; i < n_tapes; ++i)
  {
    if (alive[i])
    {
      heap.push({heads[i].timestamp_ns, static_cast<uint32_t>(i)});
    }
  }

  while (!heap.empty())
  {
    auto top = heap.top();
    heap.pop();
    const uint32_t ti = top.tape_index;
    ReplayEvent& ev = heads[ti];

    if (!callback(ti, ev))
    {
      return false;  // caller aborted
    }
    if (walkers[ti].next(ev))
    {
      heap.push({ev.timestamp_ns, ti});
    }
  }
  return true;
}

bool MergedTapeReader::run(std::span<IAggregator* const> aggregators)
{
  if (aggregators.empty())
  {
    return true;
  }

  for (auto* agg : aggregators)
  {
    if (agg != nullptr)
    {
      agg->reset();
      agg->beginRun(_config.from_ns.has_value());
    }
  }

  const bool walked = streamEvents(
      [&aggregators](uint32_t /*tape_index*/, const ReplayEvent& ev) -> bool
      {
        for (auto* agg : aggregators)
        {
          if (agg != nullptr)
          {
            agg->onEvent(ev);
          }
        }
        return true;
      });

  for (auto* agg : aggregators)
  {
    if (agg != nullptr)
    {
      agg->finalize();
    }
  }

  return walked;
}

namespace
{

// IMultiSegmentReader view over a MergedTapeReader. Used by
// BacktestRunner::runTapes to plug the merged stream into the
// existing single-reader engine pipeline.
class MergedAsMultiSegmentReader : public IMultiSegmentReader
{
 public:
  explicit MergedAsMultiSegmentReader(MergedTapeReader* parent) : _parent(parent)
  {
  }

  uint64_t forEach(EventCallback callback) override
  {
    uint64_t n = 0;
    _parent->streamEvents(
        [&](uint32_t, const ReplayEvent& ev) -> bool
        {
          ++n;
          return callback(ev);
        });
    return n;
  }

  uint64_t forEachFrom(int64_t /*start_ts_ns*/, EventCallback callback) override
  {
    // The from_ns filter on MergedTapeReader is set at construction;
    // a mid-stream re-seek would require re-opening the underlying
    // readers. For BacktestRunner this isn't exercised — `run` calls
    // `forEach` only.
    return forEach(std::move(callback));
  }

  const std::vector<SegmentInfo>& segments() const override
  {
    return _empty_segments;
  }
  uint64_t totalEvents() const override { return 0; }

 private:
  MergedTapeReader* _parent;
  std::vector<SegmentInfo> _empty_segments;
};

}  // namespace

std::unique_ptr<IMultiSegmentReader>
MergedTapeReader::asMultiSegmentReader()
{
  return std::make_unique<MergedAsMultiSegmentReader>(this);
}

MergedTapeReader::Summary MergedTapeReader::summary() const noexcept
{
  Summary s{};
  s.first_event_ns = _time_range.first;
  s.last_event_ns = _time_range.second;
  s.tape_count = static_cast<uint32_t>(_per_tape_stats.size());
  s.symbol_count = static_cast<uint32_t>(_symbols.size());
  // Prefer manifest-derived per-tape counts. Tapes recorded before
  // `manifest.total_trades` / `total_book_updates` were added report
  // 0 in both fields — for those, fall back to the lumped
  // `BinaryLogReader::inspect` total so legacy captures still have
  // a meaningful event count in the summary.
  uint64_t manifest_total = 0;
  for (const auto& t : _per_tape_stats)
  {
    manifest_total += t.trades + t.books;
  }
  if (manifest_total > 0)
  {
    s.total_events = manifest_total;
  }
  else
  {
    for (auto n : _inspect_total_events)
    {
      s.total_events += n;
    }
  }
  return s;
}

}  // namespace lrvx::replay
