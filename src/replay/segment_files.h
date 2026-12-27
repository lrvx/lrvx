/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Which files of a directory are segments. Not installed.

#pragma once

#include "lrvx/replay/binary_format_v1.h"

#include <filesystem>

namespace lrvx::replay::detail
{

// By the name alone. On a volume that has no place for file attributes (exFAT,
// FAT, some network shares) macOS keeps those of tape.lrvx in a second file,
// ._tape.lrvx.
inline bool isSegmentFile(const std::filesystem::path& path)
{
  const auto name = path.filename();
  const auto& text = name.native();
  const bool attributes = text.size() > 1 && text[0] == '.' && text[1] == '_';
  return !attributes && isSegmentExtension(name.extension().string());
}

}  // namespace lrvx::replay::detail
