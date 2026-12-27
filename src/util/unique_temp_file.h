/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The temporary file a save writes before renaming it over its target. Not
// installed.

#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace lrvx::util
{

// A file of a name nothing else has, beside `path`, opened for writing: the
// path, this process, a counter and ".tmp". The "x" mode refuses a name that
// exists, so two saves never write through one name, in this process or
// across processes. Beside a file name that leaves no room for more, "lrvx"
// stands in its place.
inline std::FILE* openUniqueTemp(const std::filesystem::path& path, std::filesystem::path& tmp)
{
  static std::atomic<uint64_t> counter{0};
#if defined(_WIN32)
  const auto pid = static_cast<unsigned long long>(_getpid());
#else
  const auto pid = static_cast<unsigned long long>(::getpid());
#endif
  std::filesystem::path base = path;
  for (int attempt = 0; attempt < 64; ++attempt)
  {
    tmp = base;
    tmp += "." + std::to_string(pid) + "." +
           std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    errno = 0;
    if (std::FILE* f = std::fopen(tmp.string().c_str(), "wbx"))
    {
      return f;
    }
    if (errno == ENAMETOOLONG && base == path)
    {
      base = path.parent_path() / "lrvx";
    }
    else if (errno != EEXIST)
    {
      return nullptr;
    }
  }
  return nullptr;
}

}  // namespace lrvx::util
