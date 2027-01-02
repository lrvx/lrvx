/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/abstract_subsystem.h"
#include "lrvx/util/base/time.h"

namespace lrvx
{

/// Sees every trade and book update a live host is fed, on the thread that
/// feeds it. Bars are not shown: they are derived from the trades.
///
/// `received` is the wall clock when the host was fed the event: before a
/// strategy saw it and before a wait for room on the bus.
class IMarketDataRecorder : public ISubsystem
{
 public:
  virtual void onTrade(const TradeEvent&, UnixNanos /*received*/) {}
  virtual void onBookUpdate(const BookUpdateEvent&, UnixNanos /*received*/) {}
};

}  // namespace lrvx
