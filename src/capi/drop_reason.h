/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/backtest/backtest_runner.h"

// Leaves the reason a pre-trade gate dropped a signal of a backtest in the C
// API's last error of the calling thread. Defined in lrvx_capi.cpp. Code that
// drives a lrvx::BacktestRunner itself, without the C API's runner handle,
// installs it as that runner's drop handler so its drops read the same.
void lrvxCapiNoteBacktestDrop(const lrvx::BacktestRunner::SignalDrop& drop) noexcept;
