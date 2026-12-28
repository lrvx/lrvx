/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The metadata.json of the directory a segment operation writes to. Not
// installed.

#pragma once

#include "lrvx/replay/readers/binary_log_reader.h"
#include "lrvx/replay/recording_metadata.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace lrvx::replay::detail
{

// What the events written say about themselves.
class WrittenEvents
{
 public:
  // Whether this is the first event of its symbol.
  bool add(const ReplayEvent& event);
  void add(const WrittenEvents& other);

  bool has(EventType type) const { return (_types >> static_cast<unsigned>(type) & 1u) != 0; }
  const std::set<uint32_t>& symbols() const { return _symbols; }
  uint64_t trades() const { return _trades; }
  uint64_t bookUpdates() const { return _book_updates; }
  int64_t firstNs() const { return _first_ns; }  // 0 without a timestamp
  int64_t lastNs() const { return _last_ns; }

 private:
  uint32_t _types{0};
  std::set<uint32_t> _symbols;
  std::array<uint64_t, 64> _seen{};  // symbol + 1, at symbol % 64: most of them without a search
  uint64_t _trades{0};
  uint64_t _book_updates{0};
  int64_t _first_ns{0};
  int64_t _last_ns{0};
};

// Joins the metadata.json files of the inputs into the one of the output. It
// is written only when it can name every symbol: a reader of the directory
// leaves out the events of a symbol the file does not have, without a word,
// while a missing file is an error it reports.
class OutputMetadata
{
 public:
  // Before anything is written to `output_dir`.
  OutputMetadata(std::span<const std::filesystem::path> inputs,
                 const std::filesystem::path& output_dir);

  // Why events of this symbol cannot go into one segment: its id stands for
  // two instruments. nullptr when they can.
  const std::string* conflict(uint32_t symbol) const;

  struct Conflict
  {
    uint32_t symbol{0};
    std::string why;
  };

  // The file to put at path() with the `outputs`, which hold the `written`
  // events; nullopt when it stays as it is. With a `conflict` the outputs must
  // not be put in place.
  std::optional<RecordingMetadata> describe(const WrittenEvents& written,
                                            std::span<const std::filesystem::path> outputs,
                                            Conflict& conflict) const;

  const std::filesystem::path& path() const { return _path; }

 private:
  struct Source
  {
    std::filesystem::path path;
    RecordingMetadata metadata;
  };

  void join(const Source& next);

  std::filesystem::path _path;
  std::vector<std::filesystem::path> _segments_before;
  std::optional<RecordingMetadata> _joined;
  std::map<uint32_t, std::string> _named_by;  // where _joined has a symbol from
  std::map<uint32_t, std::string> _conflicts;
  std::string _why_not;  // why _joined does not describe the inputs
};

}  // namespace lrvx::replay::detail
