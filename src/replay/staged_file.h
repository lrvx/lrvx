/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An output that takes the place of the file at its path only when it is
// complete. Not installed.

#pragma once

#include "../util/unique_temp_file.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace lrvx::replay::detail
{

struct CloseFile
{
  void operator()(std::FILE* f) const { std::fclose(f); }
};
using FilePtr = std::unique_ptr<std::FILE, CloseFile>;

// A temporary file in the directory of `output`, renamed over it by
// placeAll(). Without that call the destructor removes the temporary file and
// the output is as it was. Whoever writes to path() closes it before either.
//
// A symbolic link at the output stays one and its target is replaced. A file
// that is replaced passes its permission bits on. What is no regular file (a
// pipe, a device) cannot be replaced and is written directly, and so is a
// descriptor of this process (/dev/stdout), whatever it is redirected to.
class StagedFile
{
 public:
  explicit StagedFile(const std::filesystem::path& output) : _output(output)
  {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::file_status status = fs::status(output, ec);
    if (output.empty() || status.type() == fs::file_type::none)
    {
      return;  // a loop of links, a directory that cannot be searched
    }
    const bool exists = fs::exists(status);
    fs::path target = output;
    bool direct = (exists && !fs::is_regular_file(status)) || isDescriptor(target);
    for (int i = 0; i < kMaxLinks && !direct && fs::is_symlink(fs::symlink_status(target, ec)); ++i)
    {
      target = target.parent_path() / fs::read_symlink(target, ec);
      direct = isDescriptor(target);
    }
    if (direct)
    {
      _path = output;
      return;
    }
    // A rename does not ask whether the file it replaces may be written.
    if (exists && !FilePtr(std::fopen(target.string().c_str(), "ab")))
    {
      return;
    }
    fs::path temp;
    if (!FilePtr(util::openUniqueTemp(target, temp)))
    {
      return;
    }
    _path = _temp = std::move(temp);
    _target = std::move(target);
    if (exists)
    {
      // From the start, so that what replaces a private file is not readable
      // by others while it is being written.
      fs::permissions(_temp, status.permissions() | fs::perms::owner_read | fs::perms::owner_write,
                      ec);
    }
  }

  ~StagedFile()
  {
    removeIfNamed(_temp);
    removeIfNamed(_old);
  }

  StagedFile(const StagedFile&) = delete;
  StagedFile& operator=(const StagedFile&) = delete;

  // The output as it was given.
  const std::filesystem::path& output() const { return _output; }

  // Where to write. Empty when this output cannot be written.
  const std::filesystem::path& path() const { return _path; }

  // Whether path() is a temporary file and not the output itself.
  bool isStaged() const { return !_target.empty(); }

  // Whether placeAll() would replace a file that is there now.
  bool replaces() const
  {
    std::error_code ec;
    return isStaged() && std::filesystem::exists(_target, ec);
  }

  friend const StagedFile* placeAll(std::span<StagedFile* const> files);

 private:
  static constexpr int kMaxLinks = 64;

  static bool isDescriptor(const std::filesystem::path& p)
  {
    const std::string dir = p.parent_path().generic_string();
    return dir == "/dev/fd" || (dir.starts_with("/proc/") && dir.ends_with("/fd"));
  }

  static void removeIfNamed(const std::filesystem::path& p)
  {
    if (!p.empty())
    {
      std::error_code ec;
      std::filesystem::remove(p, ec);
    }
  }

  bool place()
  {
    if (!isStaged())
    {
      return true;
    }
    std::error_code ec;
    const auto old = std::filesystem::status(_target, ec);
    if (std::filesystem::exists(old))
    {
      std::filesystem::permissions(_temp, old.permissions(), ec);
    }
    std::filesystem::rename(_temp, _target, ec);
    if (ec)
    {
      return false;
    }
    _temp.clear();
    return true;
  }

  // Gives the file that is about to be replaced a second name, for takeBack().
  // Where the file system has no hard links it is copied.
  bool keepOld()
  {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!replaces())
    {
      return true;
    }
    fs::path name;
    if (!FilePtr(util::openUniqueTemp(_target, name)))
    {
      return false;
    }
    _old = std::move(name);
    fs::remove(_old, ec);
    fs::create_hard_link(_target, _old, ec);
    return !ec || fs::copy_file(_target, _old, fs::copy_options::overwrite_existing, ec);
  }

  void takeBack()
  {
    std::error_code ec;
    if (!_old.empty())
    {
      std::filesystem::rename(_old, _target, ec);
      _old.clear();  // also when that failed: it is the only copy left
    }
    else if (isStaged())
    {
      std::filesystem::remove(_target, ec);
    }
  }

  std::filesystem::path _output;
  std::filesystem::path _path;
  std::filesystem::path _temp;
  std::filesystem::path _target;  // links followed; empty when written directly
  std::filesystem::path _old;
};

// Puts every file in place, or none: when one cannot be renamed, or its place
// is that of another, the ones before it are taken back. Returns that one,
// nullptr when all are in place.
inline const StagedFile* placeAll(std::span<StagedFile* const> files)
{
  // A rename that fails changes nothing, so one file alone needs no way back.
  if (files.size() == 1)
  {
    return files[0]->place() ? nullptr : files[0];
  }
  for (StagedFile* file : files)
  {
    if (!file->keepOld())
    {
      return file;
    }
  }
  // Two names can lead to one place: through links, or because the file system
  // takes them for the same name. So each place is looked up among the files
  // that were just put there. The time only narrows the search.
  std::multimap<std::filesystem::file_time_type, const StagedFile*> inPlace;
  for (size_t placed = 0; placed < files.size(); ++placed)
  {
    StagedFile* file = files[placed];
    std::error_code ec;
    const auto [first, last] = inPlace.equal_range(std::filesystem::last_write_time(file->_target, ec));
    const bool taken = std::any_of(first, last, [&](const auto& other)
                                   { return std::filesystem::equivalent(other.second->_target, file->_target, ec); });
    if (taken || !file->place())
    {
      while (placed > 0)
      {
        files[--placed]->takeBack();
      }
      return file;
    }
    if (file->isStaged())
    {
      inPlace.emplace(std::filesystem::last_write_time(file->_target, ec), file);
    }
  }
  return nullptr;
}

}  // namespace lrvx::replay::detail
