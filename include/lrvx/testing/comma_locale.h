/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <clocale>
#include <cstring>
#include <string>

namespace lrvx::testing
{

// For tests only: library code never includes this, and never calls
// setlocale. Puts the process in the first locale this machine has that writes
// a comma as the decimal separator, the way a program does with
// setlocale(LC_ALL, "") for a German or French user, and puts the old locale
// back when it goes out of scope. found() is false when the machine has none;
// a test then skips itself.
class ScopedCommaLocale
{
 public:
  ScopedCommaLocale()
  {
    const char* prev = std::setlocale(LC_ALL, nullptr);
    _prev = prev != nullptr ? prev : "C";
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8",
                             "ru_RU.UTF-8", "ru_RU.utf8", "it_IT.UTF-8", "es_ES.UTF-8",
                             "pt_BR.UTF-8", "German_Germany.1252", "French_France.1252"})
    {
      if (std::setlocale(LC_ALL, name) == nullptr)
      {
        continue;
      }
      const std::lconv* lc = std::localeconv();
      if (lc != nullptr && std::strcmp(lc->decimal_point, ",") == 0)
      {
        _name = name;
        return;
      }
    }
    std::setlocale(LC_ALL, _prev.c_str());
  }

  ~ScopedCommaLocale() { std::setlocale(LC_ALL, _prev.c_str()); }

  ScopedCommaLocale(const ScopedCommaLocale&) = delete;
  ScopedCommaLocale& operator=(const ScopedCommaLocale&) = delete;

  bool found() const { return !_name.empty(); }
  const std::string& name() const { return _name; }

 private:
  std::string _prev;
  std::string _name;
};

}  // namespace lrvx::testing

// Skips the current GoogleTest test when the machine has no comma locale.
#define LRVX_REQUIRE_COMMA_LOCALE(scope)                                            \
  do                                                                                \
  {                                                                                 \
    if (!(scope).found())                                                           \
    {                                                                               \
      GTEST_SKIP() << "no locale with a decimal comma (de_DE, fr_FR, ...) on this " \
                      "machine";                                                    \
    }                                                                               \
  } while (0)
