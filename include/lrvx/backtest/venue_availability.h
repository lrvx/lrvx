/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <vector>

namespace lrvx
{

// Venue behaviour for orders that are open when an outage begins. Applies to
// the outages that take the whole venue down (Total, WrongSideRecovery); a
// partial outage leaves the open orders alone.
enum class OnOutage : uint8_t
{
  CANCEL_ALL = 0,        // all open orders cancel at outage start
  HOLD = 1,              // orders stay; no events during outage
  EXPIRE_GTC_AFTER = 2,  // drop orders past their venue TTL during outage
};

// Outage pathology. The default `Total` mode is everything
// dropped/buffered. Real venues exhibit finer modes:
//
//   SubmitOnlyDown    — cancels still work, submits buffered. Common
//                       during venue-side rolling restarts.
//   CancelOnlyDown    — submits still work, cancels buffered. Same
//                       failure mode in the opposite direction.
//   SlowDegradation   — every submit/cancel/replace ack latency is
//                       multiplied by `degradationLatencyMultiplier`.
//                       Market data still flows.
//   StaleBook         — onBookUpdate is dropped during the window;
//                       trades continue to fire. Orders match against
//                       the last book snapshot, modelling the
//                       "frozen book" Binance / Bybit pathology.
//   WrongSideRecovery — on recovery, the first mark feed-through is
//                       offset by `wrongSideRecoveryBps` (signed)
//                       basis points to model the venue catching up
//                       internally while it was down.
enum class OutageType : uint8_t
{
  Total = 0,
  SubmitOnlyDown = 1,
  CancelOnlyDown = 2,
  SlowDegradation = 3,
  StaleBook = 4,
  WrongSideRecovery = 5,
};

// Models venue downtime: scheduled maintenance windows and random
// disconnects. SimulatedExecutor consults `isUp(nowNs)` before
// processing submit/cancel/replace; requests issued during an outage
// are buffered and flushed at the recovery edge in arrival order.
//
// Market data callbacks fed into the simulator are silently dropped
// during an outage so that the strategy sees a feed gap. Recovery
// emits queued requests in FIFO order, subject to any attached rate
// limiter.
//
// Outages may overlap: an action or a feed is allowed when every active
// outage allows it.
class VenueAvailability
{
 public:
  struct Outage
  {
    int64_t startNs{0};
    int64_t endNs{0};
    OnOutage policy{OnOutage::CANCEL_ALL};
    int64_t gtcTtlNs{0};  // EXPIRE_GTC_AFTER only; 0 means no expiry
    OutageType outageType{OutageType::Total};
    // SlowDegradation: multiply submit/cancel/replace ack latency by
    // this factor during the window. Other outage types ignore it.
    double degradationLatencyMultiplier{1.0};
    // WrongSideRecovery: signed bps offset to apply to the first mark
    // feed-through after the outage ends. Positive == mark drifts up;
    // negative == mark drifts down.
    double wrongSideRecoveryBps{0.0};
    // Drawn by autoRandomOutages, not scheduled by the caller.
    bool random{false};

    bool takesVenueDown() const
    {
      return outageType == OutageType::Total || outageType == OutageType::WrongSideRecovery;
    }
  };

  // One end of an outage.
  struct Transition
  {
    int64_t atNs{0};
    bool starts{false};
    Outage outage;
  };

  VenueAvailability() = default;

  VenueAvailability& scheduleOutage(int64_t startNs, int64_t durationNs,
                                    OnOutage policy = OnOutage::CANCEL_ALL,
                                    int64_t gtcTtlNs = 0);

  // Extended schedule with pathology selection. `outageType` controls which
  // actions and feeds are degraded. `policy` is what happens to the open
  // orders at the start of an outage that takes the whole venue down.
  VenueAvailability& scheduleOutageEx(int64_t startNs, int64_t durationNs,
                                      OutageType outageType,
                                      OnOutage policy = OnOutage::CANCEL_ALL,
                                      int64_t gtcTtlNs = 0,
                                      double degradationLatencyMultiplier = 1.0,
                                      double wrongSideRecoveryBps = 0.0);

  // Random outages drawn from a Poisson process with mean rate
  // `perDay` outages per UTC day; durations exponentially distributed
  // with mean `meanDurationNs`. The outages of a day depend on `seed` and
  // on the day only, not on when or how often the venue is asked. They are
  // drawn when a day is first asked about. A second call replaces the
  // random outages of the first.
  VenueAvailability& autoRandomOutages(double perDay, int64_t meanDurationNs,
                                       OnOutage policy = OnOutage::CANCEL_ALL,
                                       uint64_t seed = 0xC0FFEEULL);

  // False while an outage that takes the whole venue down is active.
  bool isUp(int64_t nowNs);

  // The outage active at `nowNs`, or nullptr. When several are, one that
  // takes the whole venue down comes first, then the earliest. Valid until
  // the next call that asks about another time or adds an outage.
  const Outage* activeOutage(int64_t nowNs);

  // Every start and end of an outage in (afterNs, untilNs], in the order of
  // time; at the same time the ends come first.
  std::vector<Transition> transitions(int64_t afterNs, int64_t untilNs);

  // Per-action / per-feed gates. For Total-mode outages they all
  // return false; partial outages return true for the feeds they
  // don't degrade. SlowDegradation lets every action through; the
  // caller multiplies latency by `latencyMultiplier(now)`.
  bool submitsAllowed(int64_t nowNs);
  bool cancelsAllowed(int64_t nowNs);
  bool bookUpdatesAllowed(int64_t nowNs);
  bool tradesAllowed(int64_t nowNs);
  // Effective latency multiplier at nowNs: the largest of the active
  // degradations, 1.0 when there is none.
  double latencyMultiplier(int64_t nowNs);

  // Tells the venue what time it is, so that it can account for the outages
  // that ended since the last call. The first call only sets the time. The
  // simulator does this on every event of the market.
  void observe(int64_t nowNs);

  // Sum of the wrong-side-recovery offsets of the outages that ended while
  // the venue was observed, since the last call of this function.
  double consumeWrongSideRecoveryBps();

  // Observes `nowNs`. True exactly once after the venue comes back from an
  // outage that took it down, also when the whole outage passed between two
  // calls.
  bool consumeRecoveryEdge(int64_t nowNs);

  // Forgets the observed time and what was accumulated from it. The outages
  // stay, so a run repeated after this meets the same ones.
  void resetObservation();

  const std::vector<Outage>& outages() const { return _outages; }

 private:
  void insert(const Outage& outage);
  void drawDay(int64_t day);
  void drawDaysTouching(int64_t fromNs, int64_t untilNs);
  // Calls f with each outage active at nowNs, the earliest first.
  template <typename F>
  void forEachActive(int64_t nowNs, F&& f);
  bool closedBy(int64_t nowNs, std::initializer_list<OutageType> types);

  std::vector<Outage> _outages;     // sorted by startNs
  std::vector<int64_t> _latestEnd;  // [i]: the largest endNs of _outages[0..i]

  double _perDay{0.0};  // 0 means no random outages
  int64_t _meanDurationNs{0};
  OnOutage _randomPolicy{OnOutage::CANCEL_ALL};
  uint64_t _seed{0};
  std::vector<int64_t> _drawnDays;     // sorted
  std::optional<int64_t> _currentDay;  // the days that can touch it are drawn

  std::optional<int64_t> _observedNs;
  double _pendingWrongSideRecoveryBps{0.0};
  bool _wentDown{false};  // an outage that took the venue down has ended
};

}  // namespace lrvx
