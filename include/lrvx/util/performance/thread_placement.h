/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <cstdint>
#include <optional>

#include "lrvx/util/performance/busy_backoff.h"
#include "lrvx/util/performance/rt_spin_guard.h"

namespace lrvx::performance
{

enum class PlacementOutcome : uint8_t
{
  NOT_REQUESTED,
  APPLIED,
  NOT_APPLIED  ///< Asked for, and the thread runs without it
};

struct ThreadPlacementRequest
{
  std::optional<int> core{};  ///< Empty when the assignment has no core for the thread
  bool coreIsolated{false};
  std::optional<int> realTimePriority{};  ///< Empty when real-time scheduling is off
  int isolatedCoreBoost{0};               ///< Added to the priority on an isolated core
  BackoffMode backoffMode{BackoffMode::ADAPTIVE};
  RtSpinPolicy rtSpinPolicy{RtSpinPolicy::DOWNGRADE};
};

struct ThreadPlacement
{
  PlacementOutcome pinning{PlacementOutcome::NOT_REQUESTED};
  PlacementOutcome realTime{PlacementOutcome::NOT_REQUESTED};
  int core{-1};             ///< Core asked for, -1 if there was none to ask for
  int realTimePriority{0};  ///< Priority asked for, boost included
  BackoffMode backoffMode{BackoffMode::ADAPTIVE};
  bool spinGuardTriggered{false};

  bool complete() const noexcept
  {
    return pinning != PlacementOutcome::NOT_APPLIED && realTime != PlacementOutcome::NOT_APPLIED;
  }
};

// Pins the calling thread and raises its priority, and says what came of it.
// The system is free to refuse either one, and a thread that was refused looks
// exactly like one that was not, only slower. A template so that the outcomes
// are testable without real cores and privileges.
template <typename Affinity>
ThreadPlacement placeCurrentThread(Affinity& affinity, const ThreadPlacementRequest& request)
{
  ThreadPlacement placement;
  placement.backoffMode = request.backoffMode;
  placement.realTimePriority = request.realTimePriority.value_or(0);

  if (!request.core)
  {
    placement.pinning = PlacementOutcome::NOT_APPLIED;
    if (request.realTimePriority)
    {
      placement.realTime = PlacementOutcome::NOT_APPLIED;
    }
    return placement;
  }

  placement.core = *request.core;
  const bool pinned = affinity.pinToCore(*request.core);
  placement.pinning = pinned ? PlacementOutcome::APPLIED : PlacementOutcome::NOT_APPLIED;

  const bool isolated = pinned && request.coreIsolated;
  const auto guard = resolveRtSpinGuard(request.realTimePriority.has_value(), isolated,
                                        request.backoffMode, request.rtSpinPolicy);
  placement.backoffMode = guard.backoffMode;
  placement.spinGuardTriggered = guard.guardTriggered;

  if (request.realTimePriority)
  {
    if (isolated)
    {
      placement.realTimePriority += request.isolatedCoreBoost;
    }
    const bool raised =
        guard.applyRtPriority && affinity.setRealTimePriority(placement.realTimePriority);
    placement.realTime = raised ? PlacementOutcome::APPLIED : PlacementOutcome::NOT_APPLIED;
  }
  return placement;
}

}  // namespace lrvx::performance
