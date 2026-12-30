// tests/support/file_size_cap.h
//
// What a write meets on a full disk, for the tests of what is written to files.

#pragma once

#ifndef _WIN32

#include <sys/resource.h>

#include <csignal>
#include <cstdint>

namespace lrvx::test_support
{

// Makes every write past `bytes` of a file fail while it lives. The limit is
// the whole process's, so nothing is printed, a failure that is logged
// included, and nothing else is written under it.
class FileSizeCap
{
 public:
  explicit FileSizeCap(uint64_t bytes)
  {
    _oldHandler = std::signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &_old);
    rlimit capped = _old;
    capped.rlim_cur = static_cast<rlim_t>(bytes);
    _set = setrlimit(RLIMIT_FSIZE, &capped) == 0;
  }
  ~FileSizeCap()
  {
    setrlimit(RLIMIT_FSIZE, &_old);
    std::signal(SIGXFSZ, _oldHandler);
  }
  FileSizeCap(const FileSizeCap&) = delete;
  FileSizeCap& operator=(const FileSizeCap&) = delete;
  bool set() const { return _set; }

 private:
  rlimit _old{};
  void (*_oldHandler)(int){SIG_DFL};
  bool _set{false};
};

}  // namespace lrvx::test_support

#endif
