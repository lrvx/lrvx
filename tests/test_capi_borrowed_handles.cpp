/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// lrvx_binary_log_recorder_hook_as_recorder hands back a pointer the hook
// still owns, so a caller that wraps it in a finaliser destroys the hook's
// member and then the hook destroys it again.

#include "lrvx/capi/lrvx_capi.h"

#include <gtest/gtest.h>

#include <filesystem>

TEST(CapiBorrowedHandles, DestroyingTheRecorderViewOfAHookIsANoOp)
{
  auto dir = std::filesystem::temp_directory_path() / "lrvx_capi_recorder_view";
  std::filesystem::create_directories(dir);

  LrvxBinaryLogRecorderHookHandle hook =
      lrvx_binary_log_recorder_hook_create(dir.string().c_str(), 16, 0, 0);
  ASSERT_NE(hook, nullptr);

  LrvxMarketDataRecorderHandle view = lrvx_binary_log_recorder_hook_as_recorder(hook);
  ASSERT_NE(view, nullptr);

  lrvx_market_data_recorder_destroy(view);

  // The hook still owns it, and destroying the hook must not double free.
  EXPECT_EQ(lrvx_binary_log_recorder_hook_as_recorder(hook), view);
  lrvx_binary_log_recorder_hook_destroy(hook);

  std::filesystem::remove_all(dir);
}
