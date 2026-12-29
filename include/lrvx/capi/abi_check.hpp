/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// abi_check.hpp -- the startup handshake lrvx_capi.h asks every caller to
// run.
//
// The structs on the C boundary carry no reserved tail, so a header from
// one version used against a library from another produces wrong numbers
// rather than a failed load. The header's instruction is to "compare
// LRVX_CAPI_ABI_VERSION against lrvx_capi_abi_version() once at startup
// and refuse the mismatch"; the Python module does that here, at load, and
// refuses to come up when the two disagree.
//
// The refusal names both numbers because neither half can be read off a
// crash report otherwise: the compiled-against version is a macro baked
// into the module, the runtime version comes from the lrvx_capi.cpp it was
// linked with.

#pragma once

#include "lrvx/capi/lrvx_capi.h"

#include <cstdint>
#include <string>

namespace lrvx::capi
{

// Pass LRVX_CAPI_ABI_VERSION as seen by the translation unit that builds
// the module. Returns true when it matches the loaded library. On a
// mismatch *message, when given, carries the text for the load error.
inline bool checkAbiVersion(uint32_t compiledVersion, std::string* message)
{
  const uint32_t runtimeVersion = lrvx_capi_abi_version();
  if (compiledVersion == runtimeVersion)
  {
    if (message != nullptr)
    {
      message->clear();
    }
    return true;
  }

  if (message != nullptr)
  {
    *message = "lrvx C ABI version mismatch: this binding was built against version " +
               std::to_string(compiledVersion) + ", the loaded lrvx library reports version " +
               std::to_string(runtimeVersion) +
               ". The structs on that boundary have no reserved tail, so continuing would "
               "read wrong numbers rather than fail. Rebuild the binding against the "
               "library it loads, or install the library the binding was built for.";
  }
  return false;
}

// The message shown when the module refuses to load, for the common case of
// one compiled against the header it ships with.
inline std::string abiVersionMismatchMessage(uint32_t compiledVersion)
{
  std::string message;
  checkAbiVersion(compiledVersion, &message);
  return message;
}

}  // namespace lrvx::capi
