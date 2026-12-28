/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/aggregator/aggregation_policy.h"
#include "lrvx/aggregator/bar.h"
#include "lrvx/aggregator/bus/bar_bus.h"
#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/aggregator/open_bar.h"
#include "lrvx/aggregator/policies/tick_bar_policy.h"
#include "lrvx/aggregator/policies/time_bar_policy.h"
#include "lrvx/aggregator/policies/volume_bar_policy.h"
#include "lrvx/aggregator/timeframe.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/common.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/engine/abstract_subsystem.h"
#include "lrvx/strategy/symbol_state_map.h"
#include "lrvx/util/performance/force_inline.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace lrvx
{

template <size_t MaxTimeframes = 8>
class MultiTimeframeAggregator : public ISubsystem, public IMarketDataSubscriber
{
 public:
  static constexpr size_t kMaxTimeframes = MaxTimeframes;

  explicit MultiTimeframeAggregator(BarBus* bus)
      : _slots(std::make_unique<SlotsArray>()), _bus(bus)
  {
  }

 private:
  enum class PolicyTag : uint8_t
  {
    Time,
    Tick,
    Volume
  };

  union PolicyStorage
  {
    TimeBarPolicy time;
    TickBarPolicy tick;
    VolumeBarPolicy volume;

    PolicyStorage() : time(std::chrono::seconds(60)) {}
    ~PolicyStorage() {}
  };

  struct Slot
  {
    PolicyStorage storage{};
    PolicyTag tag = PolicyTag::Time;
    TimeframeId timeframeId{};
    SymbolStateMap<OpenBar> state{};
  };

  using SlotsArray = std::array<Slot, MaxTimeframes>;

  LRVX_FORCE_INLINE SlotsArray& slots() noexcept { return *_slots; }
  LRVX_FORCE_INLINE const SlotsArray& slots() const noexcept { return *_slots; }

 public:
  // Each add...Interval checks its value the way the single-timeframe
  // policies do for a caller, before it takes a slot: a time interval of zero
  // divides by zero on the first trade, and a tick count or volume of zero
  // closes a bar on every trade. A refused value throws std::invalid_argument
  // and leaves the table as it was.
  size_t addTimeInterval(std::chrono::seconds interval)
  {
    const TimeBarPolicy policy = TimeBarPolicy::fromCallerSeconds(static_cast<double>(interval.count()));
    return addTimePolicy(policy, interval);
  }

  // The same, with how far ahead of the open bar a trade may be before it is
  // held as a possible wrong timestamp (TimeBarPolicy::setFarAheadLimit).
  size_t addTimeInterval(std::chrono::seconds interval, std::chrono::nanoseconds farAheadLimit)
  {
    TimeBarPolicy policy = TimeBarPolicy::fromCallerSeconds(static_cast<double>(interval.count()));
    policy.setFarAheadLimit(farAheadLimit);
    return addTimePolicy(policy, interval);
  }

 private:
  size_t addTimePolicy(const TimeBarPolicy& policy, std::chrono::seconds interval)
  {
    if (_numSlots >= MaxTimeframes)
    {
      return MaxTimeframes;
    }

    const size_t idx = _numSlots++;
    auto& slot = slots()[idx];
    slot.tag = PolicyTag::Time;
    new (&slot.storage.time) TimeBarPolicy(policy);
    slot.timeframeId = TimeframeId::time(interval);
    return idx;
  }

 public:
  size_t addTickInterval(uint32_t tickCount)
  {
    const TickBarPolicy policy = TickBarPolicy::fromCaller(tickCount);
    if (_numSlots >= MaxTimeframes)
    {
      return MaxTimeframes;
    }

    const size_t idx = _numSlots++;
    auto& slot = slots()[idx];
    slot.tag = PolicyTag::Tick;
    new (&slot.storage.tick) TickBarPolicy(policy);
    slot.timeframeId = TimeframeId::tick(tickCount);
    return idx;
  }

  size_t addVolumeInterval(double volumeThreshold)
  {
    if (!std::isfinite(volumeThreshold))
    {
      std::ostringstream message;
      message << "volume_threshold must be finite, got " << volumeThreshold;
      throw std::invalid_argument(message.str());
    }
    const VolumeBarPolicy policy = VolumeBarPolicy::fromCallerDouble(volumeThreshold);
    if (_numSlots >= MaxTimeframes)
    {
      return MaxTimeframes;
    }

    const size_t idx = _numSlots++;
    auto& slot = slots()[idx];
    slot.tag = PolicyTag::Volume;
    new (&slot.storage.volume) VolumeBarPolicy(policy);
    // Derive the TimeframeId from the policy's own param() rather than
    // recomputing it independently from volumeThreshold: that mismatch was
    // exactly this kind of drift (BarAggregator<VolumeBarPolicy> and
    // MultiTimeframeAggregator disagreeing on what param a given threshold
    // maps to, so a BarMatrix configured against one producer silently
    // dropped every bar from the other).
    slot.timeframeId = TimeframeId(BarType::Volume, policy.param());
    return idx;
  }

  void start() override
  {
    for (size_t i = 0; i < _numSlots; ++i)
    {
      slots()[i].state.clear();
    }
  }

  void stop() override
  {
    for (size_t slotIdx = 0; slotIdx < _numSlots; ++slotIdx)
    {
      auto& slot = slots()[slotIdx];
      slot.state.forEach(
          [this, &slot, slotIdx](SymbolId symbol, OpenBar& state)
          {
            // A trade still held as far ahead is applied first.
            if (slot.tag == PolicyTag::Time)
            {
              state.finish(slot.storage.time, _dropped, publisher(slotIdx, symbol));
            }
            if (state.isOpen())
            {
              state.bar().reason = BarCloseReason::Forced;
              publishBar(slotIdx, symbol, state.instrument(), state.bar());
            }
            state.reset();
          });
      slot.state.clear();
    }
  }

  SubscriberId id() const override { return reinterpret_cast<SubscriberId>(this); }

  // Trades dropped because they belonged to a bar that was already gone,
  // summed over every slot. See BarAggregator::lateTradeCount.
  std::uint64_t lateTradeCount() const noexcept { return _dropped.late; }

  // Trades dropped as wrong timestamps far ahead of the open bar, summed over
  // every slot. See BarAggregator::farAheadTradeCount.
  std::uint64_t farAheadTradeCount() const noexcept { return _dropped.farAhead; }

  void onTrade(const TradeEvent& trade) override
  {
    for (size_t i = 0; i < _numSlots; ++i)
    {
      processSlot(i, trade);
    }
  }

  std::array<TimeframeId, MaxTimeframes> timeframes() const noexcept
  {
    std::array<TimeframeId, MaxTimeframes> result{};
    for (size_t i = 0; i < _numSlots; ++i)
    {
      result[i] = slots()[i].timeframeId;
    }
    return result;
  }

  size_t numTimeframes() const noexcept { return _numSlots; }

 private:
  LRVX_FORCE_INLINE void processSlot(size_t slotIdx, const TradeEvent& trade)
  {
    auto& slot = slots()[slotIdx];
    auto& state = slot.state[trade.trade.symbol];

    switch (slot.tag)
    {
      case PolicyTag::Time:
        processPolicy(slot.storage.time, slot, slotIdx, trade, state);
        break;
      case PolicyTag::Tick:
        processPolicy(slot.storage.tick, slot, slotIdx, trade, state);
        break;
      case PolicyTag::Volume:
        processPolicy(slot.storage.volume, slot, slotIdx, trade, state);
        break;
    }
  }

  // The steps are in OpenBar::add, shared with BarAggregator and the batch
  // functions.
  template <typename Policy>
  LRVX_FORCE_INLINE void processPolicy(Policy& policy, Slot& /*slot*/, size_t slotIdx,
                                       const TradeEvent& trade, OpenBar& state)
  {
    state.add(policy, trade, _dropped, publisher(slotIdx, trade.trade.symbol));
  }

  auto publisher(size_t slotIdx, SymbolId symbol)
  {
    return [this, slotIdx, symbol](const Bar& bar, InstrumentType instrument)
    { publishBar(slotIdx, symbol, instrument, bar); };
  }

  void publishBar(size_t slotIdx, SymbolId symbol, InstrumentType instrument, const Bar& bar)
  {
    const auto& slot = slots()[slotIdx];
    BarEvent ev{.symbol = symbol,
                .instrument = instrument,
                .barType = slot.timeframeId.type,
                .barTypeParam = slot.timeframeId.param,
                .bar = bar};

    if (_bus) [[likely]]
    {
      _bus->publish(ev);
    }
  }

  std::unique_ptr<SlotsArray> _slots;
  size_t _numSlots = 0;
  BarBus* _bus;
  DroppedTradeCounts _dropped;
};

}  // namespace lrvx
