/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/bar.h"
#include "lrvx/common.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"

namespace lrvx
{

struct BarEvent
{
  using Listener = IMarketDataSubscriber;

  SymbolId symbol{};
  InstrumentType instrument = InstrumentType::Spot;
  BarType barType{};
  // Time: interval in nanoseconds. Tick: trade count. Volume, Renko, Range:
  // the threshold as a raw fixed-point value (1e-8 units, so a range of 0.5
  // is 50000000), the same as TimeframeId::volume/renko/range(threshold).
  uint64_t barTypeParam{};
  Bar bar{};

  uint64_t tickSequence = 0;  // internal, set by bus
};

// Lives here rather than in event_dispatcher.h: an EventBus names the
// dispatcher as a dependent type, so the specialization only has to be
// visible where a bus for THIS event is instantiated, and whoever has that
// bus already has this header.
template <typename T>
struct EventDispatcher;

template <>
struct EventDispatcher<BarEvent>
{
  // Templated on the subscriber so a statically-subscribed concrete type
  // keeps its identity all the way to the handler call (see subscribeStatic).
  template <typename Sub>
  static void dispatch(const BarEvent& ev, Sub& sub)
  {
    sub.onBar(ev);
  }
};

}  // namespace lrvx
