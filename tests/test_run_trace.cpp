/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/run/trace_reader.h"
#include "lrvx/run/trace_recorder.h"

#include "lrvx/replay/binary_format_v1.h"
#include "lrvx/run/run_format_v1.h"
#include "support/captured_log.h"
#include "support/file_size_cap.h"

#include <gtest/gtest.h>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{

std::filesystem::path makeTmp(const std::string& tag)
{
  auto p = std::filesystem::temp_directory_path() / ("lrvx_run_test_" + tag);
  std::filesystem::remove_all(p);
  return p;
}

// Whether each segment of the trace says that its records are in time order.
std::map<lrvx::run::RecordKind, bool> sortedSegmentsOf(const std::filesystem::path& root)
{
  std::map<lrvx::run::RecordKind, bool> sorted;
  const lrvx::run::TraceReader reader(root.string());
  for (const auto& segment : reader.manifest().segments)
  {
    lrvx::run::RunSegmentHeader header;
    std::ifstream in(root / segment.name, std::ios::binary);
    in.read(reinterpret_cast<char*>(&header), sizeof(header));
    EXPECT_TRUE(in.good()) << segment.name;
    sorted[segment.record_kind] = header.isSorted();
  }
  return sorted;
}

}  // namespace

TEST(RunTrace, RoundTripsSignalsOrdersFills)
{
  using namespace lrvx::run;
  auto tmp = makeTmp("roundtrip");

  TraceRecorderOptions opts;
  opts.strategy_id = "smoke";
  opts.strategy_hash = "sha256:test";
  opts.run_started_ns = 1'700'000'000'000'000'000LL;
  TapeRef tref;
  tref.path = "BTCUSDT.lrvx";
  tref.content_hash = "sha256:abc";
  tref.first_event_ns = 1'700'000'000'000'000'000LL;
  tref.last_event_ns = 1'700'000'000'500'000'000LL;
  opts.tape_refs.push_back(tref);

  {
    TraceRecorder rec(tmp.string(), opts);
    TapeRef added;
    added.path = "ETHUSDT.lrvx";
    rec.addTapeRef(added);

    SignalView s;
    s.run_ts_ns = 1'700'000'000'100'000'000LL;
    s.feed_ts_ns = 1'700'000'000'099'000'000LL;
    s.signal_id = 42;
    s.flags = SignalFlags::Enter;
    s.strength_raw = 75'000'000;
    s.name = "ratio-cross";
    s.symbol_ids = {1u, 2u};
    std::string payload = "{\"src\":\"ETH\",\"dst\":\"BTC\"}";
    s.payload = payload;
    rec.writeSignal(s);

    OrderEventView e;
    e.run_ts_ns = 1'700'000'000'200'000'000LL;
    e.feed_ts_ns = 1'700'000'000'099'000'000LL;
    e.order_id = 7;
    e.parent_signal_id = 42;
    e.price_raw = 50'000'00000000LL;
    e.qty_raw = 100'000'000LL;
    e.symbol_id = 1;
    e.event_kind = OrderEventKind::Submit;
    e.side = 0;
    e.order_type = 1;
    e.flags = OrderEventFlags::PostOnly;
    rec.writeOrderEvent(e);

    FillView f;
    f.run_ts_ns = 1'700'000'000'300'000'000LL;
    f.feed_ts_ns = 1'700'000'000'250'000'000LL;
    f.order_id = 7;
    f.fill_id = 12345;
    f.price_raw = 50'000'00000000LL;
    f.qty_raw = 100'000'000LL;
    f.fee_raw = 50'000LL;
    f.symbol_id = 1;
    f.side = 0;
    f.liquidity = FillLiquidity::Maker;
    rec.writeFill(f);

    rec.setRunEndedNs(1'700'000'000'400'000'000LL);
    rec.close();
  }

  TraceReader reader(tmp.string());
  const auto& m = reader.manifest();
  EXPECT_EQ(m.format_version, 1u);
  EXPECT_EQ(m.strategy_id, "smoke");
  ASSERT_EQ(m.tape_refs.size(), 2u);
  EXPECT_EQ(m.tape_refs[0].path, "BTCUSDT.lrvx");
  EXPECT_EQ(m.tape_refs[1].path, "ETHUSDT.lrvx");
  EXPECT_EQ(m.run_ended_ns, 1'700'000'000'400'000'000LL);

  auto sigs = reader.readAllSignals();
  ASSERT_EQ(sigs.size(), 1u);
  EXPECT_EQ(sigs[0].signal_id, 42u);
  EXPECT_EQ(sigs[0].name, "ratio-cross");
  ASSERT_EQ(sigs[0].symbol_ids.size(), 2u);
  EXPECT_EQ(sigs[0].symbol_ids[0], 1u);
  EXPECT_EQ(sigs[0].symbol_ids[1], 2u);
  EXPECT_EQ(std::string(sigs[0].payload.begin(), sigs[0].payload.end()),
            "{\"src\":\"ETH\",\"dst\":\"BTC\"}");
  EXPECT_EQ(sigs[0].flags, lrvx::run::SignalFlags::Enter);

  auto orders = reader.readAllOrderEvents();
  ASSERT_EQ(orders.size(), 1u);
  EXPECT_EQ(orders[0].order_id, 7u);
  EXPECT_EQ(orders[0].parent_signal_id, 42u);
  EXPECT_EQ(orders[0].event_kind, OrderEventKind::Submit);
  EXPECT_EQ(orders[0].flags, lrvx::run::OrderEventFlags::PostOnly);

  auto fills = reader.readAllFills();
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].order_id, 7u);
  EXPECT_EQ(fills[0].fill_id, 12345u);
  EXPECT_EQ(fills[0].liquidity, static_cast<uint8_t>(FillLiquidity::Maker));

  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, EmptySegmentsAreOmitted)
{
  using namespace lrvx::run;
  auto tmp = makeTmp("empty");
  TraceRecorderOptions opts;
  opts.strategy_id = "empty";
  opts.run_started_ns = 1'700'000'000'000'000'000LL;
  {
    TraceRecorder rec(tmp.string(), opts);
    rec.close();
  }
  TraceReader reader(tmp.string());
  EXPECT_TRUE(reader.manifest().segments.empty());
  EXPECT_TRUE(reader.readAllSignals().empty());
  EXPECT_TRUE(reader.readAllOrderEvents().empty());
  EXPECT_TRUE(reader.readAllFills().empty());
  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, MultipleSignalsPreserveOrder)
{
  using namespace lrvx::run;
  auto tmp = makeTmp("order");
  TraceRecorderOptions opts;
  opts.strategy_id = "ord";
  opts.run_started_ns = 1'000'000'000LL;
  {
    TraceRecorder rec(tmp.string(), opts);
    for (uint32_t i = 0; i < 32; ++i)
    {
      SignalView s;
      s.run_ts_ns = 1'000'000'000LL + i * 1000;
      s.signal_id = i;
      s.name = "tick";
      s.symbol_ids = {i};
      rec.writeSignal(s);
    }
    rec.close();
  }
  TraceReader reader(tmp.string());
  auto sigs = reader.readAllSignals();
  ASSERT_EQ(sigs.size(), 32u);
  for (uint32_t i = 0; i < 32; ++i)
  {
    EXPECT_EQ(sigs[i].signal_id, i);
    ASSERT_EQ(sigs[i].symbol_ids.size(), 1u);
    EXPECT_EQ(sigs[i].symbol_ids[0], i);
  }
  std::filesystem::remove_all(tmp);
}

// ============================================================================
// Hostile bundles
// ============================================================================
//
// A .lrvxrun bundle travels: it is the artifact you hand someone to reproduce
// a run. The reader used to take the record's own length fields at their
// word, and those fields sit inside the bytes the CRC is taken over, so a
// doctored file checksums clean. A 124-byte segment could ask for 60,000
// bytes of name, 262,140 bytes of symbol ids or -- reason_len and payload_len
// being 32-bit -- up to 4 GB of payload, and the reader would copy whatever
// was next in the heap into the signal and carry it on into the report.

namespace
{

struct HostileBundle
{
  std::filesystem::path root;
  std::filesystem::path segment;
};

// A one-signal bundle with correct magic, frame size and CRC. `mutate` gets
// the record before the CRC is computed, so whatever it writes is covered by
// a checksum that matches.
template <typename Mutate>
HostileBundle writeSignalBundle(const std::string& tag, Mutate&& mutate,
                                const std::string& segmentName = "signals.seg")
{
  using namespace lrvx::run;

  auto root = makeTmp(tag);
  std::filesystem::create_directories(root);

  RunSegmentHeader hdr{};
  hdr.record_kind = static_cast<uint8_t>(RecordKind::Signal);
  hdr.event_count = 1;

  SignalRecord rec{};
  rec.run_ts_ns = 1;
  rec.feed_ts_ns = 1;
  rec.signal_id = 1;
  mutate(rec);

  lrvx::replay::FrameHeader fh{};
  fh.size = sizeof(rec);
  fh.type = static_cast<uint8_t>(FrameType::Signal);
  fh.crc32 = lrvx::replay::Crc32::compute(reinterpret_cast<const uint8_t*>(&rec), sizeof(rec));

  auto segPath = root / segmentName;
  {
    std::ofstream out(segPath, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&rec), sizeof(rec));
  }

  {
    std::ofstream out(root / "manifest.json", std::ios::trunc);
    out << "{\n"
        << "  \"schema_version\": 1,\n"
        << "  \"format_version\": 1,\n"
        << "  \"strategy_id\": \"hostile\",\n"
        << "  \"strategy_hash\": \"sha256:0\",\n"
        << "  \"run_started_ns\": 1,\n"
        << "  \"run_ended_ns\": 2,\n"
        << "  \"tape_refs\": [],\n"
        << "  \"segments\": [\n"
        << "    {\"name\": \"" << segmentName << "\", \"record_kind\": \"signals\", "
        << "\"size_bytes\": 124, \"first_event_ns\": 1, \"last_event_ns\": 1, "
        << "\"event_count\": 1}\n"
        << "  ]\n}\n";
  }

  return {root, segPath};
}

}  // namespace

TEST(RunTraceHostile, OversizedNameLengthIsRejected)
{
  auto bundle = writeSignalBundle("name_len", [](lrvx::run::SignalRecord& r)
                                  { r.name_len = 60000; });

  lrvx::run::TraceReader reader(bundle.root.string());
  EXPECT_THROW(reader.readAllSignals(), std::runtime_error);

  std::filesystem::remove_all(bundle.root);
}

TEST(RunTraceHostile, OversizedSymbolCountIsRejected)
{
  auto bundle = writeSignalBundle("symbol_count", [](lrvx::run::SignalRecord& r)
                                  { r.symbol_count = 65535; });

  lrvx::run::TraceReader reader(bundle.root.string());
  EXPECT_THROW(reader.readAllSignals(), std::runtime_error);

  std::filesystem::remove_all(bundle.root);
}

TEST(RunTraceHostile, OversizedPayloadLengthIsRejected)
{
  auto bundle = writeSignalBundle("payload_len", [](lrvx::run::SignalRecord& r)
                                  { r.payload_len = 2'000'000'000u; });

  lrvx::run::TraceReader reader(bundle.root.string());
  EXPECT_THROW(reader.readAllSignals(), std::runtime_error);

  std::filesystem::remove_all(bundle.root);
}

// A record whose declared lengths fit exactly is still read. The frame here
// carries no trailing bytes, so every length is zero and the signal comes
// back empty rather than throwing.
TEST(RunTraceHostile, ZeroLengthsStillRead)
{
  auto bundle = writeSignalBundle("zero_len", [](lrvx::run::SignalRecord&) {});

  lrvx::run::TraceReader reader(bundle.root.string());
  auto signals = reader.readAllSignals();
  ASSERT_EQ(signals.size(), 1u);
  EXPECT_TRUE(signals[0].name.empty());
  EXPECT_TRUE(signals[0].symbol_ids.empty());
  EXPECT_TRUE(signals[0].payload.empty());

  std::filesystem::remove_all(bundle.root);
}

// A segment name out of the manifest is appended to the bundle root. Taken
// unchecked, an absolute path replaced the root outright and "../" climbed
// out of it.
TEST(RunTraceHostile, SegmentNameCannotEscapeTheBundle)
{
  auto bundle = writeSignalBundle("escape_abs", [](lrvx::run::SignalRecord&) {}, "/etc/hosts");
  {
    lrvx::run::TraceReader reader(bundle.root.string());
    EXPECT_THROW(reader.readAllSignals(), std::runtime_error);
  }
  std::filesystem::remove_all(bundle.root);

  auto climb = writeSignalBundle("escape_rel", [](lrvx::run::SignalRecord&) {}, "../../etc/hosts");
  {
    lrvx::run::TraceReader reader(climb.root.string());
    EXPECT_THROW(reader.readAllSignals(), std::runtime_error);
  }
  std::filesystem::remove_all(climb.root);
}

// The 64-bit accessors over a record whose id does not fit 32 bits, and over
// one that does.
TEST(RunTrace, SignalIdsReadBackWhole)
{
  auto tmp = makeTmp("signal_id64");
  const uint64_t wide = (uint64_t{0x1F'FFFE} << 32) + 9;
  {
    lrvx::run::TraceRecorderOptions opts;
    opts.strategy_id = "id64";
    lrvx::run::TraceRecorder rec(tmp.string(), std::move(opts));
    lrvx::run::SignalView s;
    s.run_ts_ns = 1;
    s.name = "limit";
    s.symbol_ids = {1};
    s.signal_id = wide;
    rec.writeSignal(s);
    s.run_ts_ns = 2;
    s.signal_id = 42;
    rec.writeSignal(s);
    rec.close();
  }

  {
    lrvx::run::TraceReader reader(tmp.string());
    const auto sigs = reader.readAllSignals();
    ASSERT_EQ(sigs.size(), 2u);
    EXPECT_EQ(sigs[0].signal_id, 9u);
    EXPECT_EQ(sigs[0].signalId64(), wide);
    EXPECT_EQ(sigs[1].signal_id, 42u);
    EXPECT_EQ(sigs[1].signalId64(), 42u);
  }

  std::filesystem::remove_all(tmp);
}

// A record written before the high half existed has zeros there and reads
// back as the id it always was.
TEST(RunTrace, ARecordFromBeforeTheHighHalfReadsItsLowHalf)
{
  lrvx::run::SignalRecord rec{};
  rec.signal_id = 77;
  EXPECT_EQ(rec.signalId64(), 77u);
  EXPECT_EQ(sizeof(lrvx::run::SignalRecord), 48u);
  EXPECT_EQ(offsetof(lrvx::run::SignalRecord, signal_id), 16u);
  EXPECT_EQ(offsetof(lrvx::run::SignalRecord, signal_id_hi), 40u);
}

// The records have parts of different lengths, so one written into another
// would not read back, and the reader checks the sum of each.
TEST(RunTrace, RecordsWrittenFromSeveralThreadsAreAllThereOnce)
{
  using namespace lrvx::run;
  constexpr uint64_t kThreads = 4;
  constexpr uint64_t kEach = 500;
  const auto tmp = makeTmp("threads");
  const auto nameOf = [](uint64_t id)
  { return "signal-" + std::string(id % 7, 'x') + std::to_string(id); };
  {
    TraceRecorder rec(tmp.string(), {});
    std::atomic<uint64_t> ready{0};
    std::vector<std::thread> threads;
    for (uint64_t t = 0; t < kThreads; ++t)
    {
      threads.emplace_back(
          [&, t]
          {
            ready.fetch_add(1);
            while (ready.load() < kThreads)
            {
            }
            for (uint64_t id = t * kEach + 1; id <= (t + 1) * kEach; ++id)
            {
              const std::string name = nameOf(id);
              SignalView signal;
              signal.run_ts_ns = static_cast<int64_t>(id);
              signal.signal_id = id;
              signal.name = name;
              signal.symbol_ids.assign(id % 3, static_cast<uint32_t>(id));
              rec.writeSignal(signal);
              OrderEventView order;
              order.run_ts_ns = static_cast<int64_t>(id);
              order.order_id = id;
              order.reason = name;
              rec.writeOrderEvent(order);
              FillView fill;
              fill.run_ts_ns = static_cast<int64_t>(id);
              fill.fill_id = id;
              rec.writeFill(fill);
            }
            rec.addTapeRef({.path = "tape-" + std::to_string(t)});
          });
    }
    for (auto& thread : threads)
    {
      thread.join();
    }
    rec.close();
  }

  std::set<uint64_t> everyId;
  for (uint64_t id = 1; id <= kThreads * kEach; ++id)
  {
    everyId.insert(id);
  }
  TraceReader reader(tmp.string());
  EXPECT_EQ(reader.manifest().tape_refs.size(), kThreads);
  EXPECT_EQ(reader.manifest().segments.size(), 3u);
  for (const auto& segment : reader.manifest().segments)
  {
    EXPECT_EQ(segment.event_count, everyId.size()) << segment.name;
  }

  std::set<uint64_t> ids;
  const auto signals = reader.readAllSignals();
  for (const auto& signal : signals)
  {
    ids.insert(signal.signal_id);
    EXPECT_EQ(signal.name, nameOf(signal.signal_id));
    EXPECT_EQ(signal.symbol_ids,
              std::vector<uint32_t>(signal.signal_id % 3, signal.signal_id));
  }
  EXPECT_EQ(signals.size(), everyId.size());
  EXPECT_EQ(ids, everyId);

  ids.clear();
  const auto orders = reader.readAllOrderEvents();
  for (const auto& order : orders)
  {
    ids.insert(order.order_id);
    EXPECT_EQ(order.reason, nameOf(order.order_id));
  }
  EXPECT_EQ(orders.size(), everyId.size());
  EXPECT_EQ(ids, everyId);

  ids.clear();
  const auto fills = reader.readAllFills();
  for (const auto& fill : fills)
  {
    ids.insert(fill.fill_id);
  }
  EXPECT_EQ(fills.size(), everyId.size());
  EXPECT_EQ(ids, everyId);
  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, ASegmentIsMarkedSortedOnlyWhenItsTimesNeverWentBack)
{
  using namespace lrvx::run;
  struct Case
  {
    std::vector<int64_t> times;
    bool sorted;
  };
  for (const auto& [times, sorted] : {Case{{10}, true}, Case{{-5, 10}, true},
                                      Case{{10, 10, 11}, true}, Case{{10, 9}, false},
                                      Case{{10, 30, 20, 40, 50}, false}})
  {
    SCOPED_TRACE(testing::PrintToString(times));
    const auto tmp = makeTmp("sorted");
    {
      TraceRecorder rec(tmp.string(), {});
      for (const int64_t time : times)
      {
        SignalView signal;
        signal.run_ts_ns = time;
        rec.writeSignal(signal);
      }
    }
    EXPECT_EQ(sortedSegmentsOf(tmp), (std::map<RecordKind, bool>{{RecordKind::Signal, sorted}}));
    std::filesystem::remove_all(tmp);
  }
}

// Each kind of record has a segment of its own, and its times are compared
// with each other only.
TEST(RunTrace, EachSegmentIsMarkedByItsOwnTimes)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("sorted_each");
  {
    TraceRecorder rec(tmp.string(), {});
    for (const int64_t time : {30, 20})
    {
      SignalView signal;
      signal.run_ts_ns = time;
      rec.writeSignal(signal);
    }
    for (const int64_t time : {1, 2})
    {
      OrderEventView order;
      order.run_ts_ns = time;
      rec.writeOrderEvent(order);
    }
    FillView fill;
    fill.run_ts_ns = 1;
    rec.writeFill(fill);
  }
  EXPECT_EQ(sortedSegmentsOf(tmp),
            (std::map<RecordKind, bool>{{RecordKind::Signal, false},
                                        {RecordKind::OrderEvent, true},
                                        {RecordKind::Fill, true}}));
  std::filesystem::remove_all(tmp);
}

namespace
{

std::string errorOf(const std::function<void()>& call)
{
  try
  {
    call();
  }
  catch (const std::runtime_error& error)
  {
    return error.what();
  }
  return {};
}

}  // namespace

TEST(RunTrace, AnExistingTraceIsLeftAlone)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("existing");
  std::filesystem::create_directories(tmp);
  for (const auto* name : {"manifest.json", "signals-000000.bin", "orders-000000.bin", "fills-000000.bin"})
  {
    SCOPED_TRACE(name);
    std::ofstream(tmp / name) << "original";
    const auto error = errorOf([&]
                               { TraceRecorder rec(tmp.string(), {}); });
    EXPECT_NE(error.find(tmp.string()), std::string::npos);
    EXPECT_NE(error.find("overwrite"), std::string::npos);
    std::string contents;
    std::ifstream(tmp / name) >> contents;
    EXPECT_EQ(contents, "original");
    std::filesystem::remove(tmp / name);
  }
  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, OverwriteRemovesOnlyThePreviousTrace)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("overwrite");
  TraceRecorder old(tmp.string(), {});
  old.writeSignal({});
  old.writeOrderEvent({});
  old.writeFill({});
  old.close();
  std::ofstream(tmp / "other.bin") << "keep";
  TraceRecorder next(tmp.string(), {.strategy_id = "new", .overwrite = true});
  TraceReader empty(tmp.string());
  EXPECT_EQ(empty.manifest().strategy_id, "new");
  EXPECT_TRUE(empty.manifest().segments.empty());
  EXPECT_FALSE(std::filesystem::exists(tmp / "signals-000000.bin"));
  EXPECT_FALSE(std::filesystem::exists(tmp / "orders-000000.bin"));
  EXPECT_FALSE(std::filesystem::exists(tmp / "fills-000000.bin"));
  EXPECT_EQ(std::filesystem::file_size(tmp / "other.bin"), 4u);
  next.close();
  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, OnlyAnUnfinishedSegmentCanEndInAPartialFrame)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("interrupted");
  const auto copy = makeTmp("copy");
  std::filesystem::create_directories(copy);
  TraceRecorder rec(tmp.string(), {});
  for (uint64_t id = 1; id <= 3; ++id)
  {
    rec.writeSignal({.signal_id = id, .name = "entry", .symbol_ids = {1, 2}});
    rec.writeOrderEvent({.order_id = id, .reason = "sent"});
    rec.writeFill({.fill_id = id});
  }

  const auto check = [&](const char* name, auto read)
  {
    SCOPED_TRACE(name);
    const auto path = copy / name;
    std::filesystem::copy_file(tmp / name, path);
    TraceReader reader(copy.string());
    const auto size = std::filesystem::file_size(path);
    ASSERT_GT(size, sizeof(RunSegmentHeader));
    const auto frame = (size - sizeof(RunSegmentHeader)) / 3;
    ASSERT_GT(frame, 0u);
    for (auto cut = size;; --cut)
    {
      std::filesystem::resize_file(path, cut);
      const auto count = cut < sizeof(RunSegmentHeader) ? 0u : (cut - sizeof(RunSegmentHeader)) / frame;
      EXPECT_EQ((reader.*read)().size(), count) << cut;
      if (cut == 0)
      {
        break;
      }
    }
    std::filesystem::remove(path);
  };
  check("signals-000000.bin", &TraceReader::readAllSignals);
  check("orders-000000.bin", &TraceReader::readAllOrderEvents);
  check("fills-000000.bin", &TraceReader::readAllFills);

  const auto fills = tmp / "fills-000000.bin";
  const auto path = copy / "fills-000000.bin";
  std::filesystem::copy_file(fills, path);
  {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(-1, std::ios::end);
    f.put(1);
  }
  EXPECT_THROW(TraceReader(copy.string()).readAllFills(), std::runtime_error);
  rec.close();
  std::filesystem::resize_file(fills, std::filesystem::file_size(fills) - 1);
  EXPECT_THROW(TraceReader(tmp.string()).readAllFills(), std::runtime_error);
  std::filesystem::remove_all(copy);
  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, SegmentsCanBeReadWithoutTheManifest)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("no_manifest");
  TraceRecorder rec(tmp.string(), {.strategy_id = "old"});
  rec.writeSignal({.signal_id = 1});
  rec.writeOrderEvent({.order_id = 2});
  rec.writeFill({.fill_id = 3});
  rec.close();
  std::filesystem::remove(tmp / "manifest.json");
  TraceReader reader(tmp.string());
  EXPECT_TRUE(reader.manifest().strategy_id.empty());
  EXPECT_EQ(reader.readAllSignals().at(0).signal_id, 1u);
  EXPECT_EQ(reader.readAllOrderEvents().at(0).order_id, 2u);
  EXPECT_EQ(reader.readAllFills().at(0).fill_id, 3u);
  std::filesystem::remove_all(tmp);
}

#ifndef _WIN32

TEST(RunTrace, AProcessCanExitBeforeClose)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("stopped");
  const auto child = fork();
  ASSERT_NE(child, -1);
  if (child == 0)
  {
    TraceRecorder rec(tmp.string(), {.strategy_id = "live"});
    rec.writeSignal({.signal_id = 9});
    rec.writeOrderEvent({.order_id = 10});
    rec.writeFill({.fill_id = 11});
    rec.addTapeRef({.path = "input.lrvx"});
    _exit(0);
  }
  int status;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);
  TraceReader reader(tmp.string());
  EXPECT_EQ(reader.manifest().strategy_id, "live");
  EXPECT_EQ(reader.manifest().tape_refs.at(0).path, "input.lrvx");
  EXPECT_EQ(reader.readAllSignals().at(0).signal_id, 9u);
  EXPECT_EQ(reader.readAllOrderEvents().at(0).order_id, 10u);
  EXPECT_EQ(reader.readAllFills().at(0).fill_id, 11u);
  std::filesystem::remove_all(tmp);
}

#endif

TEST(RunTrace, ARecorderSaysWhichDirectoryItCannotCreate)
{
  const auto tmp = makeTmp("blocked");
  std::filesystem::create_directories(tmp);
  std::ofstream(tmp / "file") << "not a directory";
  const std::string inside = (tmp / "file" / "trace").string();
  const std::string error = errorOf([&inside]
                                    { lrvx::run::TraceRecorder recorder(inside, {}); });
  EXPECT_NE(error.find(inside), std::string::npos) << error;
  std::filesystem::remove_all(tmp);
}

#ifndef _WIN32

TEST(RunTrace, AFailedFirstManifestUpdateStillReportsTheLostRecordAtClose)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("full_disk_open");
  TraceRecorder rec(tmp.string(), {});
  {
    const lrvx::test_support::FileSizeCap full(sizeof(RunSegmentHeader));
    ASSERT_TRUE(full.set());
    const auto error = errorOf([&]
                               { rec.writeFill({.fill_id = 1}); });
    EXPECT_NE(error.find("cannot write manifest"), std::string::npos) << error;
  }

  EXPECT_TRUE(TraceReader(tmp.string()).manifest().segments.empty());
  const auto error = errorOf([&]
                             { rec.writeFill({.fill_id = 2}); });
  EXPECT_NE(error.find("fills-000000.bin"), std::string::npos) << error;
  rec.writeOrderEvent({.order_id = 3});
  const auto closeError = errorOf([&]
                                  { rec.close(); });
  EXPECT_NE(closeError.find("fills-000000.bin"), std::string::npos) << closeError;
  TraceReader reader(tmp.string());
  EXPECT_TRUE(reader.readAllFills().empty());
  EXPECT_EQ(reader.readAllOrderEvents().at(0).order_id, 3u);
  std::filesystem::remove_all(tmp);
}

TEST(RunTrace, AFullDiskIsReportedByTheWritesAndByClose)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("full_disk");
  TraceRecorder rec(tmp.string(), {});
  OrderEventView order;
  order.order_id = 7;
  rec.writeOrderEvent(order);
  const auto write = [&rec]
  { rec.writeSignal({.run_ts_ns = 1, .name = "limit"}); };
  std::string error;
  size_t accepted = 0;
  {
    const lrvx::test_support::FileSizeCap full(4096);
    ASSERT_TRUE(full.set());
    for (; accepted < 10'000 && error.empty(); ++accepted)
    {
      error = errorOf(write);
    }
    EXPECT_NE(error.find("signals-000000.bin"), std::string::npos) << error;
    EXPECT_EQ(errorOf(write), error) << "the next record is lost as well";
  }

  EXPECT_EQ(errorOf([&rec]
                    { rec.close(); }),
            error);

  TraceReader reader(tmp.string());
  const auto orders = reader.readAllOrderEvents();
  ASSERT_EQ(orders.size(), 1u) << "the other files are complete";
  EXPECT_EQ(orders[0].order_id, 7u);
  const size_t frame = sizeof(lrvx::replay::FrameHeader) + signalFrameSize(5, 0, 0);
  const size_t fits = (4096 - sizeof(RunSegmentHeader)) / frame;
  ASSERT_LT(fits, accepted);
  EXPECT_EQ(reader.readAllSignals().size(), fits);
  std::filesystem::remove_all(tmp);
}

// Every record that is whole in the file is read back, wherever the disk ran
// out, and nothing of the record that was cut.
TEST(RunTrace, WhatWasWrittenBeforeTheDiskWasFullCanBeRead)
{
  using namespace lrvx::run;
  constexpr uint64_t kFrame = sizeof(lrvx::replay::FrameHeader) + sizeof(FillRecord);
  constexpr uint64_t kHeader = sizeof(RunSegmentHeader);
  constexpr uint64_t kRecords = 3'000;
  // With a full buffer behind the first records, and without one.
  for (const uint64_t whole : {uint64_t{0}, uint64_t{1}, uint64_t{5}, uint64_t{1'500}})
  {
    for (const uint64_t rest : {uint64_t{0}, uint64_t{1}, uint64_t{12}, uint64_t{20}, kFrame - 1})
    {
      const uint64_t room = kHeader + whole * kFrame + rest;
      SCOPED_TRACE(room);
      const auto tmp = makeTmp("full_disk_room");
      // Publish the first manifest before limiting the size of every file,
      // but leave the first record in the stream buffer.
      TraceRecorder rec(tmp.string(), {.flush_every = 0});
      rec.writeFill({.run_ts_ns = 1001, .fill_id = 1});
      std::string error;
      {
        const lrvx::test_support::FileSizeCap full(room);
        ASSERT_TRUE(full.set());
        for (uint64_t id = 2; id <= kRecords; ++id)
        {
          errorOf([&]
                  { rec.writeFill({.run_ts_ns = static_cast<int64_t>(1000 + id), .fill_id = id}); });
        }
        error = errorOf([&rec]
                        { rec.close(); });
      }
      EXPECT_FALSE(error.empty());
      // The second call has the manifest to write, if it did not fit before.
      const bool noManifest = error.find("cannot write manifest") != std::string::npos;
      EXPECT_EQ(errorOf([&rec]
                        { rec.close(); })
                        .find("fills-000000.bin") != std::string::npos,
                noManifest);
      EXPECT_EQ(std::filesystem::file_size(tmp / "manifest.json") > room, noManifest);
      EXPECT_EQ(errorOf([&rec]
                        { rec.close(); }),
                "");

      TraceReader reader(tmp.string());
      const auto fills = reader.readAllFills();
      ASSERT_EQ(fills.size(), whole);
      for (uint64_t i = 0; i < whole; ++i)
      {
        ASSERT_EQ(fills[i].fill_id, i + 1);
      }
      ASSERT_EQ(reader.manifest().segments.size(), 1u);
      const auto& segment = reader.manifest().segments[0];
      EXPECT_EQ(segment.event_count, whole);
      EXPECT_EQ(segment.first_event_ns, whole == 0 ? 0 : 1001);
      EXPECT_EQ(segment.last_event_ns, whole == 0 ? 0 : static_cast<int64_t>(1000 + whole));
      EXPECT_EQ(segment.size_bytes, kHeader + whole * kFrame);
      EXPECT_EQ(std::filesystem::file_size(tmp / segment.name), segment.size_bytes);
      std::filesystem::remove_all(tmp);
    }
  }
}

// The records are still in the buffer of the file when the writes return.
TEST(RunTrace, RecordsLostFromTheBufferAreReportedByClose)
{
  using namespace lrvx::run;
  const auto tmp = makeTmp("full_disk_at_close");
  TraceRecorder rec(tmp.string(), {.flush_every = 0});
  for (uint64_t id = 1; id <= 20; ++id)
  {
    rec.writeFill({.run_ts_ns = id == 20 ? 0 : 1, .fill_id = id});
  }

  std::string error;
  {
    const lrvx::test_support::FileSizeCap full(1000);
    ASSERT_TRUE(full.set());
    error = errorOf([&rec]
                    { rec.close(); });
  }

  EXPECT_NE(error.find("fills-000000.bin"), std::string::npos) << error;
  EXPECT_LT(std::filesystem::file_size(tmp / "manifest.json"), 1000u);
  EXPECT_EQ(TraceReader(tmp.string()).readAllFills().size(),
            (1000 - sizeof(RunSegmentHeader)) /
                (sizeof(lrvx::replay::FrameHeader) + sizeof(FillRecord)));
  EXPECT_EQ(sortedSegmentsOf(tmp), (std::map<RecordKind, bool>{{RecordKind::Fill, true}}))
      << "the record that was out of order is lost";
  std::filesystem::remove_all(tmp);
}

// Everything that was accepted is whole in the file. When the file cannot be
// opened at first, the next close() finishes it.
TEST(RunTrace, ARecordLostAloneIsReportedByCloseUntilTheFileIsFinished)
{
  using namespace lrvx::run;
  const std::string reason(100'000, 'x');
  for (const bool away : {false, true})
  {
    SCOPED_TRACE(away);
    const auto tmp = makeTmp("full_disk_one_record");
    TraceRecorder rec(tmp.string(), {});
    rec.writeOrderEvent({.order_id = 1});
    std::string error;
    {
      const lrvx::test_support::FileSizeCap full(1000);
      ASSERT_TRUE(full.set());
      error = errorOf([&]
                      { rec.writeOrderEvent({.order_id = 2, .reason = reason}); });
    }
    ASSERT_FALSE(error.empty());
    const auto close = [&rec]
    { rec.close(); };

    if (away)
    {
      const auto file = tmp / "orders-000000.bin";
      std::filesystem::rename(file, tmp / "away");
      EXPECT_EQ(errorOf(close), error);
      std::filesystem::rename(tmp / "away", file);
    }
    EXPECT_EQ(errorOf(close), error);
    EXPECT_EQ(errorOf(close), "");

    const auto orders = TraceReader(tmp.string()).readAllOrderEvents();
    ASSERT_EQ(orders.size(), 1u);
    EXPECT_EQ(orders[0].order_id, 1u);
    std::filesystem::remove_all(tmp);
  }
}

TEST(RunTrace, AManifestThatIsNotWrittenIsAnErrorAndTheDestructorLogsIt)
{
  using lrvx::test_support::CapturedLog;
  using lrvx::test_support::FileSizeCap;
  using namespace lrvx::run;
  const auto tmp = makeTmp("full_disk_manifest");
  const CapturedLog log;
  {
    TraceRecorder closed((tmp / "closed").string(), {});
    auto dropped = std::make_unique<TraceRecorder>((tmp / "dropped").string(),
                                                   TraceRecorderOptions{});
    const FileSizeCap full(10);
    ASSERT_TRUE(full.set());
    EXPECT_NE(errorOf([&closed]
                      { closed.close(); })
                  .find("cannot write manifest"),
              std::string::npos);
    dropped.reset();
  }

  EXPECT_NO_THROW(TraceReader((tmp / "dropped").string())) << "the first manifest survived";
  EXPECT_NO_THROW(TraceReader((tmp / "closed").string())) << "the destructor tried again";
  const auto errors = log.errors();
  EXPECT_EQ(CapturedLog::mentioning(errors, "cannot write manifest"), 1u);
  EXPECT_EQ(CapturedLog::mentioning(errors, "dropped"), 1u);
  std::filesystem::remove_all(tmp);
}

#endif
