/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The metadata.json of the directory a recording is written to, which can hold
// the segments of earlier ones. Not installed.

#pragma once

#include "lrvx/replay/recording_metadata.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>

namespace lrvx::replay::detail
{

// Adds what a recording says to the file instead of putting it in its place:
// the events of the other segments would lose the names of their symbols, and
// a reader leaves out the events of a symbol without a name. A file without
// other segments describes nothing and is replaced.
class DirectoryMetadata
{
 public:
  using Names = std::set<std::filesystem::path>;

  // Reads what is there. `own` are the segments of the recording so far;
  // `to_replace` is one that is not yet, but will be written over.
  explicit DirectoryMetadata(std::filesystem::path dir, const Names& own = {},
                             const std::filesystem::path& to_replace = {});

  // Throws LrvxError when `recording` and the file cannot be one: E_INPUT_004,
  // or E_INPUT_002 when the file cannot be read.
  void check(const RecordingMetadata& recording) const;

  // Adds the symbol to `recording`. Throws as check() does, and leaves
  // `recording` alone, when its id stands for another instrument there or in
  // the file.
  void addSymbol(RecordingMetadata& recording, const SymbolInfo& symbol) const;

  // Writes the file. The counts and the end of the recording are in it once
  // that is `closed`. Returns why it could not be written, empty when it was.
  // `warning` is set to what the caller has to log about it, if anything.
  std::string save(const RecordingMetadata& recording, const Names& own, bool closed,
                   std::string& warning);

 private:
  Names otherSegments(const Names& own) const;
  void checkReadable() const;
  std::string write(const RecordingMetadata& recording, const Names& own, bool closed);

  std::filesystem::path _dir;
  std::filesystem::path _path;
  Names _segments_before;
  // What describes the other segments: the file without what save() added.
  std::optional<RecordingMetadata> _others;
  std::optional<RecordingMetadata> _saved;
  std::string _unreadable;
  std::optional<uint64_t> _trades_before;  // nullopt when not known
  std::optional<uint64_t> _books_before;
  bool _others_unnamed{false};
};

// "Cannot write /tapes/a/1.lrvx: No space left on device", by an errno; 0
// gives no reason.
std::string cannotWrite(const std::filesystem::path& path, int error);

}  // namespace lrvx::replay::detail
