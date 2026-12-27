/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/replay/ops/manifest.h"

#include <cstdint>
#include <functional>
#include <set>
#include <vector>

namespace lrvx::replay
{

struct Partition
{
  uint32_t partition_id{0};

  int64_t from_ns{0};
  int64_t to_ns{0};  // the last nanosecond that belongs to the partition
  int64_t warmup_from_ns{0};

  std::vector<SegmentInfo> segments;
  std::set<uint32_t> symbols;

  // Each overlapping segment's events, shared out by the part of its time
  // range the partition covers. At least 1 per segment with events that the
  // partition overlaps, and exact for a segment it covers whole.
  uint64_t estimated_events{0};
  uint64_t estimated_bytes{0};

  int64_t warmupDuration() const { return from_ns - warmup_from_ns; }
  int64_t processingDuration() const { return to_ns - from_ns; }
  int64_t totalDuration() const { return to_ns - warmup_from_ns; }

  bool hasWarmup() const { return warmup_from_ns < from_ns; }
  bool hasSymbolFilter() const { return !symbols.empty(); }
};

// Every event of the tape is in exactly one of the partitions that a
// partition*() call returns.
class Partitioner
{
 public:
  explicit Partitioner(const SegmentManifest& manifest);
  explicit Partitioner(const std::filesystem::path& data_dir);

  std::vector<Partition> partitionByTime(uint32_t num_partitions, int64_t warmup_ns = 0) const;

  std::vector<Partition> partitionByDuration(int64_t slice_duration_ns, int64_t warmup_ns = 0) const;

  enum class CalendarUnit
  {
    Hour,
    Day,
    Week,
    Month
  };
  // Borders are at UTC. A week starts on Monday. The first and the last
  // partition can be shorter than the unit.
  std::vector<Partition> partitionByCalendar(CalendarUnit unit, int64_t warmup_ns = 0) const;

  std::vector<Partition> partitionBySymbol(uint32_t num_partitions) const;
  std::vector<Partition> partitionPerSymbol() const;

  std::vector<Partition> partitionByEventCount(uint32_t num_partitions) const;

  Partition createPartition(int64_t from_ns, int64_t to_ns, int64_t warmup_ns = 0,
                            const std::set<uint32_t>& symbols = {}) const;

  const SegmentManifest& manifest() const { return _manifest; }
  uint64_t estimateEventsInRange(int64_t from_ns, int64_t to_ns) const;
  int64_t totalDuration() const { return _manifest.lastTimestamp() - _manifest.firstTimestamp(); }

 private:
  SegmentManifest _manifest;

  // next_border(from_ns) returns the start of the partition after the one that
  // starts at from_ns.
  std::vector<Partition> partitionAtBorders(const std::function<int64_t(int64_t)>& next_border,
                                            int64_t warmup_ns) const;
  void assignSegmentsToPartition(Partition& partition) const;
  void estimatePartitionStats(Partition& partition) const;
};

inline std::vector<Partition> partitionByTime(const std::filesystem::path& data_dir,
                                              uint32_t num_partitions, int64_t warmup_ns = 0)
{
  Partitioner partitioner(data_dir);
  return partitioner.partitionByTime(num_partitions, warmup_ns);
}

inline std::vector<Partition> partitionBySymbol(const std::filesystem::path& data_dir,
                                                uint32_t num_partitions)
{
  Partitioner partitioner(data_dir);
  return partitioner.partitionBySymbol(num_partitions);
}

std::vector<std::byte> serializePartition(const Partition& partition);
std::optional<Partition> deserializePartition(const std::vector<std::byte>& data);
std::string partitionToJson(const Partition& partition);

}  // namespace lrvx::replay
