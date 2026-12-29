// tests/support/captured_log.h
//
// The lines the library logs while a test runs.

#pragma once

#include "lrvx/log/log_stream.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace lrvx::test_support
{

// Takes the place of the global logger while it lives. Any thread may log.
class CapturedLog : public lrvx::ILogger
{
 public:
  CapturedLog() { lrvx::setGlobalLogger(this); }
  ~CapturedLog() override { lrvx::setGlobalLogger(nullptr); }
  CapturedLog(const CapturedLog&) = delete;
  CapturedLog& operator=(const CapturedLog&) = delete;

  void info(std::string_view) override {}
  void warn(std::string_view msg) override { keep(_warnings, msg); }
  void error(std::string_view msg) override { keep(_errors, msg); }

  std::vector<std::string> warnings() const { return copyOf(_warnings); }
  std::vector<std::string> errors() const { return copyOf(_errors); }

  static size_t mentioning(const std::vector<std::string>& lines, const std::string& what)
  {
    return static_cast<size_t>(std::count_if(lines.begin(), lines.end(), [&](const auto& line)
                                             { return line.find(what) != std::string::npos; }));
  }

 private:
  void keep(std::vector<std::string>& lines, std::string_view msg)
  {
    const std::lock_guard lock(*_mutex);
    lines.emplace_back(msg);
  }
  std::vector<std::string> copyOf(const std::vector<std::string>& lines) const
  {
    const std::lock_guard lock(*_mutex);
    return lines;
  }

  // Not on the stack: ThreadSanitizer knows a lock by its address, and takes
  // this one for the lock of a writer that an earlier test had there.
  const std::unique_ptr<std::mutex> _mutex = std::make_unique<std::mutex>();
  std::vector<std::string> _warnings;
  std::vector<std::string> _errors;
};

}  // namespace lrvx::test_support
