/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/run/trace_recorder.h"

#include "../replay/staged_file.h"
#include "lrvx/log/log.h"
#include "lrvx/replay/binary_format_v1.h"
#include "trace_files.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace lrvx::run
{

namespace
{

int64_t nowNs()
{
  using namespace std::chrono;
  return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
}

void appendPadding(std::vector<uint8_t>& buf, size_t aligned_size)
{
  if (buf.size() < aligned_size)
  {
    buf.resize(aligned_size, 0);
  }
}

std::string jsonEscape(std::string_view s)
{
  std::string out;
  out.reserve(s.size() + 2);
  for (char c : s)
  {
    switch (c)
    {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<uint8_t>(c) < 0x20)
        {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<uint8_t>(c));
          out += buf;
        }
        else
        {
          out += c;
        }
    }
  }
  return out;
}

}  // namespace

TraceRecorder::TraceRecorder(const std::string& path, TraceRecorderOptions options)
    : _root(path), _options(std::move(options))
{
  namespace fs = std::filesystem;
  fs::create_directories(_root);
  const auto prepare = [&](const char* name)
  {
    const auto file = fs::path(_root) / name;
    const auto status = fs::symlink_status(file);
    if (!fs::exists(status))
    {
      return;
    }
    if (!_options.overwrite)
    {
      throw std::runtime_error("trace recorder: trace already exists in " + _root +
                               ". Choose a new directory or set overwrite=true.");
    }
    if (!fs::is_regular_file(status) && !fs::is_symlink(status))
    {
      throw std::runtime_error("trace recorder: cannot replace " + file.string());
    }
    fs::remove(file);
  };
  prepare("manifest.json");
  for (const auto kind : detail::kSegmentKinds)
  {
    prepare(detail::segmentName(kind));
  }
  if (_options.run_started_ns == 0)
  {
    _options.run_started_ns = nowNs();
  }
  writeManifest();
}

void TraceRecorder::addTapeRef(TapeRef ref)
{
  const std::scoped_lock lock(_mutex);
  if (_closed)
  {
    throw std::runtime_error("trace recorder: addTapeRef after close");
  }
  _options.tape_refs.push_back(std::move(ref));
  try
  {
    writeManifest();
  }
  catch (...)
  {
    _options.tape_refs.pop_back();
    throw;
  }
}

void TraceRecorder::setRunEndedNs(int64_t ns)
{
  const std::scoped_lock lock(_mutex);
  _run_ended_ns = ns;
}

TraceRecorder::~TraceRecorder()
{
  try
  {
    close();
  }
  catch (const std::exception& error)
  {
    LRVX_LOG_ERROR(error.what());
  }
}

TraceRecorder::SegmentWriter& TraceRecorder::openSegment(RecordKind kind)
{
  std::unique_ptr<SegmentWriter>* slot = nullptr;
  switch (kind)
  {
    case RecordKind::Signal:
      slot = &_signals;
      break;
    case RecordKind::OrderEvent:
      slot = &_orders;
      break;
    case RecordKind::Fill:
      slot = &_fills;
      break;
    default:
      throw std::invalid_argument("openSegment: invalid kind");
  }
  if (*slot)
  {
    requireWritten(**slot);
    return **slot;
  }
  auto seg = std::make_unique<SegmentWriter>();
  seg->filename = detail::segmentName(kind);
  std::filesystem::path full = std::filesystem::path(_root) / seg->filename;
  seg->stream.open(full, std::ios::binary | std::ios::trunc);
  if (!seg->stream)
  {
    throw std::runtime_error("trace recorder: cannot open " + full.string());
  }
  seg->header.record_kind = static_cast<uint8_t>(kind);
  seg->header.created_ns = nowNs();
  // Reserve space for the header; we patch it in finalizeSegment().
  RunSegmentHeader placeholder{};
  placeholder.record_kind = static_cast<uint8_t>(kind);
  seg->stream.write(reinterpret_cast<const char*>(&placeholder), sizeof(placeholder));
  seg->size_bytes = sizeof(placeholder);
  *slot = std::move(seg);
  try
  {
    writeManifest();
  }
  catch (...)
  {
    // The first record was lost. Report it on later writes and at close
    // even if there is room for the manifest again by then.
    (*slot)->lost_records = true;
    throw;
  }
  return **slot;
}

// A full disk shows up here when the buffer of the stream runs over, or in
// finalizeSegment.
void TraceRecorder::requireWritten(const SegmentWriter& seg) const
{
  if (seg.lost_records || !seg.stream)
  {
    throw std::runtime_error("trace recorder: cannot write " +
                             (std::filesystem::path(_root) / seg.filename).string() +
                             "; the trace is incomplete");
  }
}

void TraceRecorder::SegmentWriter::addRecord(uint64_t bytes, int64_t ts)
{
  size_bytes += bytes;
  sorted = sorted && (event_count == 0 || ts >= last_ts_ns);
  last_ts_ns = ts;
  if (event_count == 0 || ts < first_event_ns)
  {
    first_event_ns = ts;
  }
  if (ts > last_event_ns)
  {
    last_event_ns = ts;
  }
  ++event_count;
}

void TraceRecorder::writeFrameBlob(SegmentWriter& seg, FrameType type,
                                   const void* payload, uint32_t size, int64_t ts)
{
  lrvx::replay::FrameHeader fh;
  fh.size = size;
  fh.crc32 = lrvx::replay::Crc32::compute(payload, size);
  fh.type = static_cast<uint8_t>(type);
  fh.rec_version = 1;
  fh.flags = 0;
  seg.stream.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
  seg.stream.write(reinterpret_cast<const char*>(payload), size);
  if (_options.flush_every != 0 && (seg.event_count + 1) % _options.flush_every == 0)
  {
    seg.stream.flush();
  }
  seg.lost_records = seg.lost_records || !seg.stream;
  requireWritten(seg);
  seg.addRecord(sizeof(fh) + size, ts);
  if (ts > _run_ended_ns)
  {
    _run_ended_ns = ts;
  }
}

void TraceRecorder::writeSignal(const SignalView& s)
{
  const std::scoped_lock lock(_mutex);
  if (_closed)
  {
    throw std::runtime_error("trace recorder: writeSignal after close");
  }
  if (s.name.size() > UINT16_MAX || s.symbol_ids.size() > UINT16_MAX)
  {
    throw std::invalid_argument("trace recorder: signal name/symbol_ids exceed uint16 cap");
  }
  SignalRecord rec{};
  rec.run_ts_ns = s.run_ts_ns;
  rec.feed_ts_ns = s.feed_ts_ns;
  rec.signal_id = static_cast<uint32_t>(s.signal_id);
  rec.signal_id_hi = static_cast<uint32_t>(s.signal_id >> 32);
  rec.name_len = static_cast<uint16_t>(s.name.size());
  rec.symbol_count = static_cast<uint16_t>(s.symbol_ids.size());
  rec.payload_len = static_cast<uint32_t>(s.payload.size());
  rec.flags = s.flags;
  rec.strength_raw = s.strength_raw;
  size_t aligned = signalFrameSize(rec.name_len, rec.symbol_count, rec.payload_len);
  std::vector<uint8_t> buf;
  buf.reserve(aligned);
  buf.resize(sizeof(rec));
  std::memcpy(buf.data(), &rec, sizeof(rec));
  buf.insert(buf.end(), s.name.begin(), s.name.end());
  for (uint32_t sid : s.symbol_ids)
  {
    buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(&sid),
               reinterpret_cast<const uint8_t*>(&sid) + sizeof(sid));
  }
  buf.insert(buf.end(), s.payload.begin(), s.payload.end());
  appendPadding(buf, aligned);
  auto& seg = openSegment(RecordKind::Signal);
  writeFrameBlob(seg, FrameType::Signal, buf.data(), static_cast<uint32_t>(buf.size()), s.run_ts_ns);
}

void TraceRecorder::writeOrderEvent(const OrderEventView& e)
{
  const std::scoped_lock lock(_mutex);
  if (_closed)
  {
    throw std::runtime_error("trace recorder: writeOrderEvent after close");
  }
  if (e.reason.size() > UINT32_MAX)
  {
    throw std::invalid_argument("trace recorder: reason too long");
  }
  OrderEventRecord rec{};
  rec.run_ts_ns = e.run_ts_ns;
  rec.feed_ts_ns = e.feed_ts_ns;
  rec.order_id = e.order_id;
  rec.parent_signal_id = e.parent_signal_id;
  rec.price_raw = e.price_raw;
  rec.qty_raw = e.qty_raw;
  rec.symbol_id = e.symbol_id;
  rec.event_kind = static_cast<uint8_t>(e.event_kind);
  rec.side = e.side;
  rec.order_type = e.order_type;
  rec.reason_len = static_cast<uint32_t>(e.reason.size());
  rec.flags = e.flags;
  size_t aligned = orderEventFrameSize(rec.reason_len);
  std::vector<uint8_t> buf;
  buf.reserve(aligned);
  buf.resize(sizeof(rec));
  std::memcpy(buf.data(), &rec, sizeof(rec));
  buf.insert(buf.end(), e.reason.begin(), e.reason.end());
  appendPadding(buf, aligned);
  auto& seg = openSegment(RecordKind::OrderEvent);
  writeFrameBlob(seg, FrameType::OrderEvent, buf.data(), static_cast<uint32_t>(buf.size()), e.run_ts_ns);
}

void TraceRecorder::writeFill(const FillView& f)
{
  const std::scoped_lock lock(_mutex);
  if (_closed)
  {
    throw std::runtime_error("trace recorder: writeFill after close");
  }
  FillRecord rec{};
  rec.run_ts_ns = f.run_ts_ns;
  rec.feed_ts_ns = f.feed_ts_ns;
  rec.order_id = f.order_id;
  rec.fill_id = f.fill_id;
  rec.price_raw = f.price_raw;
  rec.qty_raw = f.qty_raw;
  rec.fee_raw = f.fee_raw;
  rec.symbol_id = f.symbol_id;
  rec.side = f.side;
  rec.liquidity = static_cast<uint8_t>(f.liquidity);
  auto& seg = openSegment(RecordKind::Fill);
  writeFrameBlob(seg, FrameType::Fill, &rec, sizeof(rec), f.run_ts_ns);
}

// After a failed write the file ends somewhere inside a record, and the counts
// include the records that never left the buffer. Cuts the file after its last
// whole record and counts again, so that a reader gets what was written.
void TraceRecorder::keepWholeRecords(SegmentWriter& seg) const
{
  const auto path = std::filesystem::path(_root) / seg.filename;
  std::error_code error;
  const uint64_t written = std::filesystem::file_size(path, error);
  // Closing a stream that failed can write its buffer once more, after the
  // part that is in the file already.
  seg.stream.close();

  SegmentWriter kept;
  kept.size_bytes = sizeof(RunSegmentHeader);
  std::ifstream in(path, std::ios::binary);
  in.seekg(sizeof(RunSegmentHeader));
  lrvx::replay::FrameHeader fh;
  int64_t ts = 0;  // the first field of every record
  while (in.read(reinterpret_cast<char*>(&fh), sizeof(fh)) &&
         in.read(reinterpret_cast<char*>(&ts), sizeof(ts)) &&
         kept.size_bytes + sizeof(fh) + fh.size <= written)
  {
    kept.addRecord(sizeof(fh) + fh.size, ts);
    in.ignore(fh.size - sizeof(ts));
  }
  in.close();
  std::filesystem::resize_file(path, kept.size_bytes, error);

  seg.lost_records = seg.lost_records || kept.event_count != seg.event_count;
  seg.size_bytes = kept.size_bytes;
  seg.event_count = kept.event_count;
  seg.first_event_ns = kept.first_event_ns;
  seg.last_event_ns = kept.last_event_ns;
  seg.sorted = kept.sorted;
}

void TraceRecorder::finalizeSegment(SegmentWriter& seg)
{
  if (seg.finalized)
  {
    return;
  }
  if (seg.stream)
  {
    seg.stream.flush();
  }
  if (!seg.stream)
  {
    keepWholeRecords(seg);
    seg.stream.clear();
    seg.stream.open(std::filesystem::path(_root) / seg.filename,
                    std::ios::binary | std::ios::in | std::ios::out);
  }
  RunSegmentHeader patched{};
  patched.magic = kRunSegmentMagic;
  patched.version = kRunFormatVersion;
  patched.flags = seg.sorted ? RunSegmentFlags::Sorted : 0;
  patched.record_kind = seg.header.record_kind;
  patched.created_ns = seg.header.created_ns;
  patched.first_event_ns = seg.first_event_ns;
  patched.last_event_ns = seg.last_event_ns;
  patched.event_count = seg.event_count;
  patched.compression = 0;
  seg.stream.seekp(0);
  seg.stream.write(reinterpret_cast<const char*>(&patched), sizeof(patched));
  seg.stream.close();
  seg.finalized = static_cast<bool>(seg.stream);
}

void TraceRecorder::writeManifest()
{
  std::filesystem::path manifest_path = std::filesystem::path(_root) / "manifest.json";
  lrvx::replay::detail::StagedFile file(manifest_path);
  if (!file.isStaged())
  {
    throw std::runtime_error("trace recorder: cannot write manifest " + manifest_path.string());
  }
  std::ofstream out(file.path(), std::ios::trunc);
  if (!out)
  {
    throw std::runtime_error("trace recorder: cannot write manifest " + manifest_path.string());
  }
  auto runEnded = _run_ended_ns != 0 ? _run_ended_ns : _options.run_started_ns;
  out << "{\n";
  out << "  \"schema_version\": 1,\n";
  out << "  \"format_version\": " << kRunFormatVersion << ",\n";
  out << "  \"strategy_id\": \"" << jsonEscape(_options.strategy_id) << "\",\n";
  out << "  \"strategy_hash\": \"" << jsonEscape(_options.strategy_hash) << "\",\n";
  out << "  \"run_started_ns\": " << _options.run_started_ns << ",\n";
  out << "  \"run_ended_ns\": " << runEnded << ",\n";
  out << "  \"tape_refs\": [";
  for (size_t i = 0; i < _options.tape_refs.size(); ++i)
  {
    const auto& t = _options.tape_refs[i];
    out << (i == 0 ? "\n" : ",\n");
    out << "    {\"path\": \"" << jsonEscape(t.path) << "\", "
        << "\"content_hash\": \"" << jsonEscape(t.content_hash) << "\", "
        << "\"first_event_ns\": " << t.first_event_ns << ", "
        << "\"last_event_ns\": " << t.last_event_ns << "}";
  }
  if (!_options.tape_refs.empty())
  {
    out << "\n  ";
  }
  out << "],\n";
  out << "  \"segments\": [";
  bool first = true;
  auto emitSegment = [&](const SegmentWriter* seg, const char* kind)
  {
    if (!seg)
    {
      return;
    }
    out << (first ? "\n" : ",\n");
    first = false;
    out << "    {\"name\": \"" << jsonEscape(seg->filename) << "\", "
        << "\"record_kind\": \"" << kind << "\", "
        << "\"size_bytes\": " << seg->size_bytes << ", "
        << "\"first_event_ns\": " << seg->first_event_ns << ", "
        << "\"last_event_ns\": " << seg->last_event_ns << ", "
        << "\"event_count\": " << seg->event_count << "}";
  };
  emitSegment(_signals.get(), "signals");
  emitSegment(_orders.get(), "orders");
  emitSegment(_fills.get(), "fills");
  if (!first)
  {
    out << "\n  ";
  }
  out << "]\n}\n";
  out.close();
  lrvx::replay::detail::StagedFile* const files[] = {&file};
  if (!out || lrvx::replay::detail::placeAll(files))
  {
    throw std::runtime_error("trace recorder: cannot write manifest " + manifest_path.string());
  }
}

void TraceRecorder::close()
{
  const std::scoped_lock lock(_mutex);
  if (_complete)
  {
    return;
  }
  _closed = true;
  bool finalized = true;
  for (SegmentWriter* seg : {_signals.get(), _orders.get(), _fills.get()})
  {
    if (seg != nullptr)
    {
      finalizeSegment(*seg);
      finalized = finalized && seg->finalized;
    }
  }
  writeManifest();
  _complete = finalized;
  // Last, so that one file that failed does not cost the others.
  for (const SegmentWriter* seg : {_signals.get(), _orders.get(), _fills.get()})
  {
    if (seg != nullptr)
    {
      requireWritten(*seg);
    }
  }
}

}  // namespace lrvx::run
