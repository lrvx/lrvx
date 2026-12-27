/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/replay/binary_format_v1.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace lrvx::replay
{

// One trade-record snapshot used for both sides of a diff. Holds the
// fields the diff actually compares; the rest of TradeRecord (recv_ts,
// trade_id) is excluded because it differs across recorders even for
// byte-equal input streams.
struct TapeDiffTrade
{
  int64_t exchange_ts_ns{0};
  int64_t price_raw{0};
  int64_t qty_raw{0};
  uint32_t symbol_id{0};
  uint8_t side{0};
};

// One pair of records that did not match.
struct TapeDiffMismatch
{
  uint64_t index{0};
  TapeDiffTrade left{};
  TapeDiffTrade right{};
  // Zero represents the missing side when one tape ends first.
  uint8_t left_kind{0};
  uint8_t right_kind{0};
};

struct TapeDiffOptions
{
  // Maximum mismatches to record. Beyond this, the diff still walks
  // both tapes but stops appending. 0 keeps all mismatches.
  uint32_t max_mismatches{16};

  // Allowed symmetric tolerance on exchange_ts_ns. Useful when
  // comparing live captures whose record-side wallclock drifts.
  int64_t field_tolerance_ns{0};
};

// Indexed by the existing tape frame type. Index zero is unused.
using TapeEventCounts = std::array<uint64_t, static_cast<std::size_t>(EventType::BookTop) + 1>;

const char* tapeEventKindName(uint8_t kind) noexcept;

struct TapeDiffResult
{
  std::string left_path;
  std::string right_path;
  uint64_t left_count{0};
  uint64_t right_count{0};
  std::optional<uint64_t> first_divergence_index{};
  std::vector<TapeDiffMismatch> mismatches{};
  bool equal{false};
  TapeEventCounts left_events{};
  TapeEventCounts right_events{};
};

// Compare two .lrvx directories in the reader's timestamp order. The
// legacy left_count/right_count fields count trades. The divergence index
// counts all events, including books and option quotes. Missing directories
// are errors. Late events trigger a new walk with the buffered reader.
TapeDiffResult diffTapes(const std::filesystem::path& left,
                         const std::filesystem::path& right,
                         const TapeDiffOptions& opts = {});

struct TapeSummary
{
  TapeEventCounts events{};
  int64_t first_ts_ns{0};
  int64_t last_ts_ns{0};
  std::vector<uint32_t> trade_symbol_ids{};
};

TapeSummary inspectTape(const std::filesystem::path& dir);

}  // namespace lrvx::replay
