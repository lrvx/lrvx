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

#include <sstream>
#include <stdexcept>

namespace lrvx
{

class VolumeBarPolicy
{
 public:
  static constexpr BarType kBarType = BarType::Volume;

  // threshold is in raw volume units (scaled by Volume::Scale)
  explicit constexpr VolumeBarPolicy(int64_t thresholdRaw) noexcept
      : _thresholdRaw(thresholdRaw)
  {
  }

  // Convenience: threshold from double
  static VolumeBarPolicy fromDouble(double threshold) noexcept
  {
    return VolumeBarPolicy(Volume::fromDouble(threshold).raw());
  }

  // The same for a threshold that comes from a caller of the library, which
  // must be at least one raw volume unit: below that, shouldClose() holds on
  // every trade. The raw value is what is checked, so a positive threshold that
  // rounds to zero is refused too.
  static VolumeBarPolicy fromCallerDouble(double threshold)
  {
    const auto policy = fromDouble(threshold);
    if (policy._thresholdRaw <= 0)
    {
      std::ostringstream message;
      message << "volume_threshold must be at least " << Volume::fromRaw(1).toDouble() << ", got "
              << threshold;
      throw std::invalid_argument(message.str());
    }
    return policy;
  }

  constexpr uint64_t param() const noexcept
  {
    // The raw fixed-point threshold (Volume::Scale, 1e-8 units), which is
    // what TimeframeId::volume(threshold) gives too. BarAggregator and
    // BarMatrix must agree on it, or a matrix never finds the bars this
    // policy emits. It used to be the threshold in whole units, so 0.5 and
    // 0.2 both got 0.
    return static_cast<uint64_t>(_thresholdRaw);
  }

  [[nodiscard]] bool shouldClose(const TradeEvent& /*trade*/, const Bar& bar) const noexcept
  {
    return bar.volume.raw() >= _thresholdRaw;
  }

  void update(const TradeEvent& trade, Bar& bar) noexcept
  {
    updateOHLCV(trade, bar);
  }

  void initBar(const TradeEvent& trade, Bar& bar) noexcept
  {
    initBarFromTrade(trade, bar);
  }

 private:
  int64_t _thresholdRaw;
};

static_assert(BarPolicy<VolumeBarPolicy>, "VolumeBarPolicy must satisfy BarPolicy concept");

}  // namespace lrvx
