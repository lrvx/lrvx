/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/ledger.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/reject_reason.h"
#include "lrvx-venue/shard_events.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <unordered_map>

namespace lrvx::venue
{

class LatencyHistogram
{
 public:
  static constexpr int kBuckets = 64;  // bucket b covers [2^(b-1), 2^b) ns

  void record(uint64_t ns) noexcept
  {
    int b = (ns == 0) ? 0 : (64 - __builtin_clzll(ns));
    if (b >= kBuckets)
    {
      b = kBuckets - 1;
    }
    ++buckets_[static_cast<size_t>(b)];
    ++count_;
    sumNs_ += ns;
    if (ns > maxNs_)
    {
      maxNs_ = ns;
    }
  }

  uint64_t count() const noexcept { return count_; }
  uint64_t maxNs() const noexcept { return maxNs_; }
  double meanNs() const noexcept { return count_ ? static_cast<double>(sumNs_) / count_ : 0.0; }

  // Upper-bound (ns) of the bucket holding the p-th percentile [0,1].
  uint64_t percentileNs(double p) const noexcept
  {
    if (count_ == 0)
    {
      return 0;
    }
    const uint64_t target = static_cast<uint64_t>(static_cast<double>(count_) * p);
    uint64_t cum = 0;
    for (int b = 0; b < kBuckets; ++b)
    {
      cum += buckets_[static_cast<size_t>(b)];
      if (cum >= target && buckets_[static_cast<size_t>(b)] > 0)
      {
        return (b == 0) ? 1 : (1ULL << b);
      }
    }
    return maxNs_;
  }

 private:
  std::array<uint64_t, kBuckets> buckets_{};
  uint64_t count_{0};
  uint64_t sumNs_{0};
  uint64_t maxNs_{0};
};

struct Metrics
{
  // Fed by observe(const EngineEventMsg&) from the envelope stamps -- the
  // caller passes the message through and never computes an interval itself.
  // Passing only the naked OutboundEvent leaves all three empty, which is what
  // this looked like before the envelopes carried stamps at all: the
  // fme_submit_latency_ns line exported zeros unless a caller hand-fed the
  // histogram, and no caller outside the tests did.
  //
  // submitLatency   ingress -> observed by this consumer (end to end)
  // wireToIngress   off the wire -> enqueued (decode + admission; needs a
  //                 producer that passes recvMonoNs to submit)
  // applyToDeliver  engine publish -> observed (outbound bus residency)
  LatencyHistogram submitLatency;
  LatencyHistogram wireToIngress;
  LatencyHistogram applyToDeliver;
  uint64_t accepted{0};
  uint64_t trades{0};
  uint64_t cancels{0};
  uint64_t rejects{0};
  uint64_t modifies{0};
  uint64_t liquidations{0};
  uint64_t holds{0};
  __int128 volumeRaw{0};  // cumulative traded notional (quote raw, kMoneyScale)
  // Derived from the enum's last value rather than counted by hand. A reason
  // appended past this array is not a smaller number on a dashboard -- the
  // per-reason counter drops it entirely (see observe), so the rejects still
  // show up in the total and nowhere else. test_venue_reject_reasons pins the
  // two together by asking toString whether anything past the end has a name.
  static constexpr size_t kReasons =
      static_cast<size_t>(RejectReason::PegRequiresTick) + 1;
  std::array<uint64_t, kReasons> rejectsByReason{};  // indexed by RejectReason

  // Symbols with a non-default scale must be registered so trade notional is
  // normalized to kMoneyScale; unregistered symbols use the default 1e8.
  void setSymbolScales(SymbolId s, int64_t priceScale, int64_t qtyScale)
  {
    scales_[s] = {priceScale, qtyScale};
  }

  void observe(const OutboundEvent& e) noexcept;

  // The overload deployments should call from their outbound listener: counts
  // the event AND resolves the envelope stamps into the latency histograms.
  // Safe on a single listener thread, like every other member here.
  void observe(const EngineEventMsg& m) noexcept;

 private:
  std::unordered_map<SymbolId, std::pair<int64_t, int64_t>> scales_;
};

// Perimeter (gateway/delivery) counters. Atomics: they are bumped from
// connection reader threads, per-session writer threads and the matching
// thread concurrently, unlike Metrics which lives on the engine thread.
struct GatewayCounters
{
  // Session dropped because its client does not read: the outbound queue
  // overflowed, or no byte was taken for the idle timeout.
  std::atomic<uint64_t> slowConsumerDisconnects{0};
  std::atomic<uint64_t> idleDisconnects{0};  // liveness timeout -> session dropped
  std::atomic<uint64_t> resendServed{0};     // ResendRequest served from the session log
};

// Market-data feed counters. Atomics: sendDrops is bumped on the matching
// thread (publish path), the recovery counters on MdRecoveryServer and
// MdDistributionServer connection threads.
struct MdCounters
{
  std::atomic<uint64_t> sendDrops{0};        // sendto failed/partial: datagram never left the host
  std::atomic<uint64_t> resendServed{0};     // recovery requests answered by ring replay
  std::atomic<uint64_t> snapshotsServed{0};  // recovery requests answered by a full snapshot
  // Unicast distribution (md_distribution.h).
  std::atomic<uint64_t> subscribers{0};              // live distribution sessions (gauge)
  std::atomic<uint64_t> slowConsumerDisconnects{0};  // outbound queue overflow -> subscriber dropped
  std::atomic<uint64_t> idleDisconnects{0};          // no inbound traffic within the idle timeout
  std::atomic<uint64_t> subscribeRejects{0};         // subscribe/resend refused (unknown symbol, ...)
};

// Point-in-time venue state that is NOT derivable from the outbound event
// stream. The library does not sample these itself -- it has no monitoring
// thread -- so a deployment must populate a Gauges from its ledger/risk state
// and feed it to the Prometheus exporter (see the sampler in
// venue/tests for the shape). Left unsampled, every fme_* gauge reads zero.
// Zero is otherwise a valid, meaningful value here.
struct Gauges
{
  __int128 insuranceFundRaw{0};    // venue collateral balance (insurance fund)
  int64_t fundingRateRaw{0};       // last settled funding rate, kFundingRateScale
  __int128 openInterestRaw{0};     // aggregate open position notional (quote raw)
  uint64_t openPositions{0};       // count of open perp positions
  uint64_t restingOrders{0};       // live orders across the book
  int64_t markPriceAgeNs{0};       // age of the current mark/index (feed-lag alert)
  uint64_t liquidationsPaused{0};  // 1 = liquidation circuit breaker engaged
};

// Last-look behaviour, sampled from the engine the same way Gauges are: the
// library runs no monitoring thread, so a deployment reads these off the
// engine and hands them to the exporter.
//
// Unsampled reads as "no maker has ever held a fill", which is indistinguishable
// from a healthy venue with last look switched off -- the same trap Gauges
// carries, and the reason the exporter's test drives a real hold cycle rather
// than a hand-built struct.
struct LastLookSample
{
  // Per maker account. Keyed the way the engine keys it.
  std::unordered_map<uint64_t, LastLookStats> byMaker;
  // Holds the VENUE refused on its own tolerance, whatever the maker answered.
  // Engine-wide: a maker cannot be blamed for these.
  uint64_t toleranceRejectedHolds{0};
  // Pro-rata participants skipped because they were holding rather than firm.
  uint64_t skippedLastLookProRata{0};
};

inline void Metrics::observe(const EngineEventMsg& m) noexcept
{
  observe(m.event);
  const int64_t now = venueMonoNs();
  if (m.causeIngressMonoNs > 0)
  {
    submitLatency.record(static_cast<uint64_t>(now - m.causeIngressMonoNs));
    if (m.causeRecvMonoNs > 0 && m.causeIngressMonoNs >= m.causeRecvMonoNs)
    {
      wireToIngress.record(static_cast<uint64_t>(m.causeIngressMonoNs - m.causeRecvMonoNs));
    }
  }
  if (m.publishMonoNs > 0)
  {
    applyToDeliver.record(static_cast<uint64_t>(now - m.publishMonoNs));
  }
}

inline void Metrics::observe(const OutboundEvent& e) noexcept
{
  if (const auto* t = std::get_if<Trade>(&e))
  {
    ++trades;
    auto it = scales_.find(t->symbol);
    const auto [pS, qS] = it == scales_.end()
                              ? std::pair<int64_t, int64_t>{Price::Scale, Quantity::Scale}
                              : it->second;
    volumeRaw += notionalRaw(t->price.raw(), t->quantity.raw(), pS, qS);
  }
  else if (std::get_if<OrderAccepted>(&e))
  {
    ++accepted;
  }
  else if (std::get_if<OrderCanceled>(&e))
  {
    ++cancels;
  }
  else if (const auto* r = std::get_if<OrderRejected>(&e))
  {
    ++rejects;
    const size_t idx = static_cast<size_t>(r->reason);
    if (idx < kReasons)
    {
      ++rejectsByReason[idx];
    }
  }
  else if (const auto* r = std::get_if<CancelRejected>(&e))
  {
    ++rejects;
    const size_t idx = static_cast<size_t>(r->reason);
    if (idx < kReasons)
    {
      ++rejectsByReason[idx];
    }
  }
  else if (std::get_if<OrderModified>(&e))
  {
    ++modifies;
  }
  else if (std::get_if<Liquidation>(&e))
  {
    ++liquidations;
  }
  else if (std::get_if<FillHeld>(&e))
  {
    ++holds;
  }
}

}  // namespace lrvx::venue
