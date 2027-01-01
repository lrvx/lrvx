/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What a full or failing disk does to a program that writes files, on demand:
 * a write that is refused part-way, an fsync that fails, a file that cannot be
 * opened. And a time limit for a test that would wait for ever if the program
 * did not take it well.
 *
 * All of it is POSIX. On Windows the tools do nothing and a test that needs
 * them begins with LRVX_SKIP_WITHOUT_POSIX_FILES().
 */
#pragma once

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <csignal>
#endif

#ifdef _WIN32
#define LRVX_SKIP_WITHOUT_POSIX_FILES() GTEST_SKIP() << "file failures are made with POSIX calls"
#else
#define LRVX_SKIP_WITHOUT_POSIX_FILES() static_cast<void>(0)
#endif

namespace lrvx::venue::test
{

#ifndef _WIN32

// While it lives no file can grow past `bytes`: a write that would is cut
// short there, and the next one fails. The limit is the whole process's, a
// captured stderr included, so nothing said under it can be relied on.
class FileSizeCap
{
 public:
  explicit FileSizeCap(uint64_t bytes, void (*onRefusal)(int) = SIG_IGN)
  {
    oldHandler_ = std::signal(SIGXFSZ, onRefusal);
    getrlimit(RLIMIT_FSIZE, &old_);
    rlimit capped = old_;
    capped.rlim_cur = static_cast<rlim_t>(bytes);
    EXPECT_EQ(setrlimit(RLIMIT_FSIZE, &capped), 0);
  }
  ~FileSizeCap()
  {
    setrlimit(RLIMIT_FSIZE, &old_);
    std::signal(SIGXFSZ, oldHandler_);
    // Redirected to a file past the limit, they were refused too, and a stream
    // that has failed once drops what is printed later.
    std::clearerr(stdout);
    std::clearerr(stderr);
  }
  FileSizeCap(const FileSizeCap&) = delete;
  FileSizeCap& operator=(const FileSizeCap&) = delete;

 private:
  rlimit old_{};
  void (*oldHandler_)(int){SIG_DFL};
};

// While it lives no file can be opened; the ones already open go on working.
class NoMoreDescriptors
{
 public:
  NoMoreDescriptors()
  {
    getrlimit(RLIMIT_NOFILE, &old_);
    const int next = ::open("/dev/null", O_RDONLY);
    EXPECT_GE(next, 0);
    ::close(next);
    rlimit capped = old_;
    capped.rlim_cur = static_cast<rlim_t>(next);
    EXPECT_EQ(setrlimit(RLIMIT_NOFILE, &capped), 0);
  }
  ~NoMoreDescriptors() { setrlimit(RLIMIT_NOFILE, &old_); }
  NoMoreDescriptors(const NoMoreDescriptors&) = delete;
  NoMoreDescriptors& operator=(const NoMoreDescriptors&) = delete;

 private:
  rlimit old_{};
};

// The descriptor this process has open on `path`, or -1.
inline int descriptorOf(const std::string& path)
{
  struct stat wanted
  {
  };
  if (::stat(path.c_str(), &wanted) != 0)
  {
    return -1;
  }
  for (int fd = 0; fd < 1024; ++fd)
  {
    struct stat st
    {
    };
    if (::fstat(fd, &st) == 0 && st.st_dev == wanted.st_dev && st.st_ino == wanted.st_ino)
    {
      return fd;
    }
  }
  return -1;
}

// How many descriptors this process has open.
inline int openDescriptors()
{
  int n = 0;
  for (int fd = 0; fd < 1024; ++fd)
  {
    n += ::fcntl(fd, F_GETFD) >= 0 ? 1 : 0;
  }
  return n;
}

// Puts a pipe where a file was open: writes go through, to nowhere, and fsync
// and ftruncate fail. giveBack() puts the file back.
class UnsyncableFile
{
 public:
  explicit UnsyncableFile(const std::string& path) : fd_(descriptorOf(path))
  {
    int ends[2] = {-1, -1};
    if (fd_ < 0 || ::pipe(ends) != 0)
    {
      ADD_FAILURE() << "no descriptor to break for " << path;
      return;
    }
    file_ = ::dup(fd_);
    ::dup2(ends[1], fd_);
    ::close(ends[1]);
    reader_ = ends[0];
  }
  ~UnsyncableFile() { giveBack(); }
  UnsyncableFile(const UnsyncableFile&) = delete;
  UnsyncableFile& operator=(const UnsyncableFile&) = delete;

  void giveBack()
  {
    if (file_ < 0)
    {
      return;
    }
    // The owner may have closed the pipe, and the number may be another
    // file's by now.
    struct stat st
    {
    };
    if (::fstat(fd_, &st) == 0 && S_ISFIFO(st.st_mode))
    {
      ::dup2(file_, fd_);
    }
    ::close(file_);
    ::close(reader_);
    file_ = -1;
  }

 private:
  int fd_{-1};
  int file_{-1};
  int reader_{-1};
};

// The process's limits as they were, for when their owner is stuck.
class SavedLimits
{
 public:
  SavedLimits()
  {
    getrlimit(RLIMIT_FSIZE, &size_);
    getrlimit(RLIMIT_NOFILE, &files_);
  }
  void restore() const
  {
    setrlimit(RLIMIT_FSIZE, &size_);
    setrlimit(RLIMIT_NOFILE, &files_);
  }

 private:
  rlimit size_{};
  rlimit files_{};
};

#else

struct FileSizeCap
{
  explicit FileSizeCap(uint64_t) {}
  ~FileSizeCap() {}
};
struct NoMoreDescriptors
{
  NoMoreDescriptors() {}
  ~NoMoreDescriptors() {}
};
struct UnsyncableFile
{
  explicit UnsyncableFile(const std::string&) {}
  ~UnsyncableFile() {}
  void giveBack() {}
};
struct SavedLimits
{
  void restore() const {}
};

#endif

// stderr, until taken. It lets go of the capture by itself, so a failed
// assertion in between does not leave the next test without a stderr.
class CapturedStderr
{
 public:
  CapturedStderr()
  {
    ::testing::internal::CaptureStderr();
    active().store(true);
  }
  ~CapturedStderr() { (void)take(); }
  CapturedStderr(const CapturedStderr&) = delete;
  CapturedStderr& operator=(const CapturedStderr&) = delete;

  static std::string take()
  {
    return active().exchange(false) ? ::testing::internal::GetCapturedStderr() : std::string{};
  }

 private:
  static std::atomic<bool>& active()
  {
    static std::atomic<bool> on{false};
    return on;
  }
};

// Runs `body` on a thread of its own and fails the test if it is not through
// in time. The thread cannot be stopped, so it is left behind with everything
// it uses: `body` must hold what it needs by value.
inline void withTimeLimit(std::function<void()> body,
                          std::chrono::seconds limit = std::chrono::seconds(10))
{
  struct Shared
  {
    std::mutex mx;
    std::condition_variable cv;
    bool done{false};
  };
  const SavedLimits limits;
  auto shared = std::make_shared<Shared>();
  std::thread worker(
      [shared, body = std::move(body)]
      {
        try
        {
          body();
        }
        catch (const std::exception& e)
        {
          ADD_FAILURE() << "the test threw: " << e.what();
        }
        catch (...)
        {
          ADD_FAILURE() << "the test threw";
        }
        std::lock_guard<std::mutex> lk(shared->mx);
        shared->done = true;
        shared->cv.notify_all();
      });
  std::unique_lock<std::mutex> lk(shared->mx);
  if (shared->cv.wait_for(lk, limit, [&]
                          { return shared->done; }))
  {
    lk.unlock();
    worker.join();
    return;
  }
  lk.unlock();
  worker.detach();
  limits.restore();
  const std::string said = CapturedStderr::take();
  FAIL() << "not through in " << limit.count() << " s: something waits for ever. stderr: " << said;
}

}  // namespace lrvx::venue::test
