/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Linked into every test program: `temp_directory_path()` answers a directory of this process.
// Tests call their files after themselves, so two programs that run one test at the same time, out
// of two build trees for instance, would delete each other's files.

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{

class OwnTempDir
{
 public:
  OwnTempDir()
      : _pid(currentPid()),
        _path(std::filesystem::temp_directory_path() / ("lrvx_" + std::to_string(_pid)))
  {
    std::filesystem::remove_all(_path);  // a crashed program with the same pid may have left one
    std::filesystem::create_directories(_path);
#if defined(_WIN32)
    ::_putenv_s("TMP", _path.string().c_str());
#else
    ::setenv("TMPDIR", _path.c_str(), 1);
#endif
  }

  ~OwnTempDir()
  {
    if (currentPid() == _pid)  // not in a forked child that exits
    {
      std::error_code ignored;
      std::filesystem::remove_all(_path, ignored);
    }
  }

  OwnTempDir(const OwnTempDir&) = delete;
  OwnTempDir& operator=(const OwnTempDir&) = delete;

 private:
  static int currentPid()
  {
#if defined(_WIN32)
    return ::_getpid();
#else
    return static_cast<int>(::getpid());
#endif
  }

  int _pid;
  std::filesystem::path _path;
};

const OwnTempDir ownTempDir;

}  // namespace
