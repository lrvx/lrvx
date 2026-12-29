/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The ABI-version handshake the Python module runs at load.
//
// lrvx_capi.h tells a caller to "compare LRVX_CAPI_ABI_VERSION against
// lrvx_capi_abi_version() once at startup and refuse the mismatch" --
// the structs on that boundary have no reserved tail, so a header from
// one version used against a library from another produces wrong numbers
// rather than a failed load.
//
// The comparison lives in lrvx/capi/abi_check.hpp, and this is its test: it accepts the version it was compiled against, it refuses
// any other one, and the refusal message names both numbers so the person
// reading a crash report can tell which half is stale.

#include "lrvx/capi/lrvx_capi.h"

#include <gtest/gtest.h>

#include <string>

#if __has_include("lrvx/capi/abi_check.hpp")
#include "lrvx/capi/abi_check.hpp"
#define LRVX_TEST_HAS_ABI_CHECK 1
#endif

// A stand-in for the library's own lrvx_capi_abi_version.
//
// The handshake this file tests only ever does anything when the binding
// and the library it loaded disagree, and a single build tree cannot
// produce that: one header, one compiler, one number. The executable's own
// definition of the symbol satisfies the reference liblrvx_capi leaves
// undefined here, so the version "the library reports" becomes something
// a test can set -- which is what makes the refusal path reachable at all,
// and what tells a check that reads lrvx_capi_abi_version() apart from one
// that reads the LRVX_CAPI_ABI_VERSION macro and calls it the same thing.
namespace
{
uint32_t g_reportedAbiVersion = LRVX_CAPI_ABI_VERSION;

// Sets what the library reports for the duration of a test.
class ReportedAbiVersion
{
 public:
  explicit ReportedAbiVersion(uint32_t version) : _saved(g_reportedAbiVersion)
  {
    g_reportedAbiVersion = version;
  }
  ~ReportedAbiVersion() { g_reportedAbiVersion = _saved; }

  ReportedAbiVersion(const ReportedAbiVersion&) = delete;
  ReportedAbiVersion& operator=(const ReportedAbiVersion&) = delete;

 private:
  uint32_t _saved;
};
}  // namespace

extern "C" uint32_t lrvx_capi_abi_version(void)
{
  return g_reportedAbiVersion;
}

namespace
{

constexpr const char* kMissing =
    "include/lrvx/capi/abi_check.hpp is missing: no binding can share the "
    "header's startup check without it. Expected "
    "bool lrvx::capi::checkAbiVersion(uint32_t compiledVersion, "
    "std::string* message).";

}  // namespace

TEST(CapiAbiCheckTest, TheSharedCheckExists)
{
#ifndef LRVX_TEST_HAS_ABI_CHECK
  FAIL() << kMissing;
#else
  SUCCEED();
#endif
}

#ifdef LRVX_TEST_HAS_ABI_CHECK

// The library and the header in this build tree are the same version by
// construction, so the check has to pass here -- a check that fails on a
// matched pair would take every binding down on a correct install.
TEST(CapiAbiCheckTest, AcceptsTheVersionItWasCompiledAgainst)
{
  std::string message = "untouched";
  EXPECT_TRUE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION, &message));
  EXPECT_TRUE(message.empty()) << message;
}

// The half a test can fake: a caller compiled against a different header.
TEST(CapiAbiCheckTest, RefusesAVersionTheLibraryDoesNotReport)
{
  std::string message;
  EXPECT_FALSE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION + 1, &message));
  EXPECT_FALSE(message.empty()) << "a refusal with no message";

  // Both numbers, so the message says which half is stale.
  const std::string compiled = std::to_string(LRVX_CAPI_ABI_VERSION + 1);
  const std::string runtime = std::to_string(lrvx_capi_abi_version());
  EXPECT_NE(message.find(compiled), std::string::npos)
      << "message does not name the compiled-against version: " << message;
  EXPECT_NE(message.find(runtime), std::string::npos)
      << "message does not name the runtime version: " << message;
}

TEST(CapiAbiCheckTest, RefusesAVersionBelowTheLibrarysToo)
{
  std::string message;
  EXPECT_FALSE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION - 1, &message));
  EXPECT_FALSE(message.empty());
}

// A binding that has nowhere to put the text still gets an answer.
TEST(CapiAbiCheckTest, ANullMessagePointerIsNotAnError)
{
  EXPECT_TRUE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION, nullptr));
  EXPECT_FALSE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION + 1, nullptr));
}

// ── What the check reads, and what it says ────────────────────────────

// The double has to actually be the symbol the check calls, or every test
// below it proves nothing.
TEST(CapiAbiCheckTest, TheReportedVersionIsWhatTheCheckReads)
{
  EXPECT_EQ(lrvx_capi_abi_version(), static_cast<uint32_t>(LRVX_CAPI_ABI_VERSION));
  {
    ReportedAbiVersion reported(LRVX_CAPI_ABI_VERSION + 7);
    EXPECT_EQ(lrvx_capi_abi_version(), static_cast<uint32_t>(LRVX_CAPI_ABI_VERSION + 7));
  }
  EXPECT_EQ(lrvx_capi_abi_version(), static_cast<uint32_t>(LRVX_CAPI_ABI_VERSION));
}

// The whole point of the handshake: the number on the other side comes
// from the library that was actually loaded, not from the macro the
// binding was compiled with. A check that compares the macro against
// itself agrees with the correct one in every same-tree build and is
// silent in the one case the handshake exists for.
TEST(CapiAbiCheckTest, ReadsTheLibrarysVersionRatherThanItsOwnMacro)
{
  ReportedAbiVersion reported(LRVX_CAPI_ABI_VERSION + 7);

  std::string message;
  EXPECT_FALSE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION, &message))
      << "the check agreed with a library reporting a different version, so it "
         "is not reading lrvx_capi_abi_version()";
  EXPECT_NE(message.find(std::to_string(LRVX_CAPI_ABI_VERSION + 7)), std::string::npos)
      << "the message does not carry the version the library reported: " << message;
}

// Both numbers appear in the refusal either way round; which is which is
// the entire content of the message. Assert the labels, not the digits.
TEST(CapiAbiCheckTest, RefusalMessageSaysWhichNumberIsWhich)
{
  const std::string compiled = std::to_string(LRVX_CAPI_ABI_VERSION + 1);
  const std::string runtime = std::to_string(LRVX_CAPI_ABI_VERSION);

  std::string message;
  ASSERT_FALSE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION + 1, &message));
  EXPECT_NE(message.find("built against version " + compiled), std::string::npos)
      << "the compiled-against version is not the one labelled as such: " << message;
  EXPECT_NE(message.find("reports version " + runtime), std::string::npos)
      << "the library's version is not the one labelled as such: " << message;
}

// The same message, with the two numbers the other way round: a swap that
// reads plausibly in either direction is only caught by pinning both.
TEST(CapiAbiCheckTest, RefusalMessageKeepsTheLabelsWhenTheSkewIsTheOtherWay)
{
  ReportedAbiVersion reported(LRVX_CAPI_ABI_VERSION + 5);

  std::string message;
  ASSERT_FALSE(lrvx::capi::checkAbiVersion(LRVX_CAPI_ABI_VERSION, &message));
  EXPECT_NE(message.find("built against version " + std::to_string(LRVX_CAPI_ABI_VERSION)),
            std::string::npos)
      << message;
  EXPECT_NE(message.find("reports version " + std::to_string(LRVX_CAPI_ABI_VERSION + 5)),
            std::string::npos)
      << message;
}

// abiVersionMismatchMessage is what a binding hands its host on refusal;
// it goes through the same comparison and must see the same skew.
TEST(CapiAbiCheckTest, TheConvenienceMessageSeesTheSameSkew)
{
  ReportedAbiVersion reported(LRVX_CAPI_ABI_VERSION + 3);

  const std::string message = lrvx::capi::abiVersionMismatchMessage(LRVX_CAPI_ABI_VERSION);
  EXPECT_FALSE(message.empty()) << "a mismatch produced no message";
  EXPECT_NE(message.find("reports version " + std::to_string(LRVX_CAPI_ABI_VERSION + 3)),
            std::string::npos)
      << message;
}

#endif  // LRVX_TEST_HAS_ABI_CHECK

// Comparing the macro with the function the same header compiled is true
// whatever the number says. Anchoring it to a shape the header itself declares
// makes the number falsifiable: LrvxBar gained close_reason at 3, so a header
// that has the field and calls itself 2 is describing a struct it does not
// have. LrvxBookSnapshot gained has_bid and has_ask at 4, by the same rule.
template <typename T>
concept LrvxBarCarriesCloseReason = requires(T bar) { bar.close_reason; };

template <typename T>
concept LrvxBookSnapshotCarriesPresence = requires(T snap) {
  snap.has_bid;
  snap.has_ask;
};

TEST(CapiAbiVersion, TheNumberMovedWithTheStructShape)
{
  EXPECT_EQ(lrvx_capi_abi_version(), LRVX_CAPI_ABI_VERSION);
  EXPECT_GT(lrvx_capi_abi_version(), 0u);

  if constexpr (LrvxBarCarriesCloseReason<LrvxBar>)
  {
    EXPECT_GE(lrvx_capi_abi_version(), 3u)
        << "LrvxBar carries close_reason, which is the change ABI 3 names; a "
           "library reporting "
        << lrvx_capi_abi_version()
        << " tells a consumer to read the struct it had before the field existed";
  }
  else
  {
    EXPECT_LT(lrvx_capi_abi_version(), 3u)
        << "the header claims ABI 3 or later but LrvxBar has no close_reason";
  }

  if constexpr (LrvxBookSnapshotCarriesPresence<LrvxBookSnapshot>)
  {
    EXPECT_GE(lrvx_capi_abi_version(), 4u)
        << "LrvxBookSnapshot carries has_bid and has_ask, which is the change ABI 4 "
           "names; a library reporting "
        << lrvx_capi_abi_version()
        << " tells a consumer to read the struct it had before the flags existed";
  }
  else
  {
    EXPECT_LT(lrvx_capi_abi_version(), 4u)
        << "the header claims ABI 4 or later but LrvxBookSnapshot has no presence flags";
  }
}
