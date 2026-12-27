/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/venue_availability.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>

namespace lrvx
{

namespace
{

constexpr int64_t kNsPerDay = static_cast<int64_t>(86400) * 1'000'000'000LL;

// A random outage lasts at most this many mean durations (one in 8e13 would
// be longer), so that it is known how far back an active one can start.
constexpr double kMaxMeanDurations = 32.0;

int64_t utcDay(int64_t ns)
{
  const int64_t day = ns / kNsPerDay;
  return ns % kNsPerDay < 0 ? day - 1 : day;
}

int64_t saturatingAdd(int64_t a, int64_t b)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  return a > 0 && b > kMax - a ? kMax : a + b;
}

double uniform(std::mt19937_64& rng)
{
  return static_cast<double>(rng() >> 11) * 0x1.0p-53;
}

// Exponential with mean 1, by von Neumann's method. It only compares uniform
// numbers, so one seed gives the same outages on every platform; std::log
// may differ in the last bit between two of them.
double exponential(std::mt19937_64& rng)
{
  for (double whole = 0.0;; whole += 1.0)
  {
    const double first = uniform(rng);
    double last = first;
    bool accept = true;
    for (double next = uniform(rng); next < last; next = uniform(rng))
    {
      last = next;
      accept = !accept;
    }
    if (accept)
    {
      return whole + first;
    }
  }
}

}  // namespace

VenueAvailability& VenueAvailability::scheduleOutage(int64_t startNs, int64_t durationNs,
                                                     OnOutage policy, int64_t gtcTtlNs)
{
  return scheduleOutageEx(startNs, durationNs, OutageType::Total, policy, gtcTtlNs);
}

VenueAvailability& VenueAvailability::scheduleOutageEx(int64_t startNs, int64_t durationNs,
                                                       OutageType outageType,
                                                       OnOutage policy, int64_t gtcTtlNs,
                                                       double degradationLatencyMultiplier,
                                                       double wrongSideRecoveryBps)
{
  if (durationNs > 0)
  {
    insert(Outage{.startNs = startNs,
                  .endNs = saturatingAdd(startNs, durationNs),
                  .policy = policy,
                  .gtcTtlNs = gtcTtlNs,
                  .outageType = outageType,
                  .degradationLatencyMultiplier = degradationLatencyMultiplier,
                  .wrongSideRecoveryBps = wrongSideRecoveryBps});
  }
  return *this;
}

VenueAvailability& VenueAvailability::autoRandomOutages(double perDay,
                                                        int64_t meanDurationNs,
                                                        OnOutage policy, uint64_t seed)
{
  const bool valid = perDay > 0.0 && std::isfinite(perDay) && meanDurationNs > 0;
  _perDay = valid ? perDay : 0.0;
  _meanDurationNs = meanDurationNs;
  _randomPolicy = policy;
  _seed = seed;
  _drawnDays.clear();
  _currentDay.reset();

  std::vector<Outage> all;
  all.swap(_outages);
  _latestEnd.clear();
  for (const Outage& o : all)
  {
    if (!o.random)
    {
      insert(o);
    }
  }
  return *this;
}

void VenueAvailability::insert(const Outage& outage)
{
  const auto at = std::upper_bound(_outages.begin(), _outages.end(), outage.startNs,
                                   [](int64_t startNs, const Outage& o)
                                   { return startNs < o.startNs; });
  const size_t index = static_cast<size_t>(at - _outages.begin());
  _outages.insert(at, outage);
  _latestEnd.resize(_outages.size());
  for (size_t i = index; i < _outages.size(); ++i)
  {
    _latestEnd[i] = i == 0 ? _outages[i].endNs : std::max(_latestEnd[i - 1], _outages[i].endNs);
  }
}

void VenueAvailability::drawDay(int64_t day)
{
  const auto at = std::lower_bound(_drawnDays.begin(), _drawnDays.end(), day);
  if (at != _drawnDays.end() && *at == day)
  {
    return;
  }
  _drawnDays.insert(at, day);

  const auto low = [](uint64_t v)
  { return static_cast<uint32_t>(v); };
  const auto high = [](uint64_t v)
  { return static_cast<uint32_t>(v >> 32); };
  const uint64_t dayBits = static_cast<uint64_t>(day);
  std::seed_seq sequence{low(_seed), high(_seed), low(dayBits), high(dayBits)};
  std::mt19937_64 rng(sequence);

  const double meanGapNs = static_cast<double>(kNsPerDay) / _perDay;
  const double meanDurationNs = static_cast<double>(_meanDurationNs);
  double offsetNs = 0.0;
  while (true)
  {
    // At least 1 ns apart, so that a huge rate cannot stand still.
    offsetNs += std::max(1.0, exponential(rng) * meanGapNs);
    if (offsetNs >= static_cast<double>(kNsPerDay))
    {
      return;
    }
    const double lasts = std::min(exponential(rng), kMaxMeanDurations) * meanDurationNs;
    if (lasts >= 1.0)
    {
      const int64_t startNs = day * kNsPerDay + static_cast<int64_t>(offsetNs);
      const int64_t durationNs = lasts < 0x1.0p62 ? static_cast<int64_t>(lasts) : int64_t{1} << 62;
      insert(Outage{.startNs = startNs,
                    .endNs = saturatingAdd(startNs, durationNs),
                    .policy = _randomPolicy,
                    .random = true});
    }
  }
}

// Draws every day whose outages can touch [fromNs, untilNs].
void VenueAvailability::drawDaysTouching(int64_t fromNs, int64_t untilNs)
{
  const int64_t last = utcDay(untilNs);
  if (_perDay <= 0.0 || (_currentDay == last && utcDay(fromNs) == last))
  {
    return;
  }
  const double longestDays =
      kMaxMeanDurations * static_cast<double>(_meanDurationNs) / static_cast<double>(kNsPerDay);
  for (int64_t day = utcDay(fromNs) - 1 - static_cast<int64_t>(longestDays); day <= last; ++day)
  {
    drawDay(day);
  }
  _currentDay = last;
}

template <typename F>
void VenueAvailability::forEachActive(int64_t nowNs, F&& f)
{
  drawDaysTouching(nowNs, nowNs);
  const auto after = std::upper_bound(_outages.begin(), _outages.end(), nowNs,
                                      [](int64_t ns, const Outage& o)
                                      { return ns < o.startNs; });
  const size_t end = static_cast<size_t>(after - _outages.begin());
  size_t begin = end;
  while (begin > 0 && _latestEnd[begin - 1] > nowNs)
  {
    --begin;
  }
  for (size_t i = begin; i < end; ++i)
  {
    if (nowNs < _outages[i].endNs)
    {
      f(_outages[i]);
    }
  }
}

bool VenueAvailability::closedBy(int64_t nowNs, std::initializer_list<OutageType> types)
{
  bool closed = false;
  forEachActive(nowNs, [&](const Outage& o)
                { closed = closed || o.takesVenueDown() ||
                           std::find(types.begin(), types.end(), o.outageType) != types.end(); });
  return closed;
}

const VenueAvailability::Outage* VenueAvailability::activeOutage(int64_t nowNs)
{
  const Outage* active = nullptr;
  forEachActive(nowNs, [&](const Outage& o)
                {
                  if (active == nullptr || (o.takesVenueDown() && !active->takesVenueDown()))
                  {
                    active = &o;
                  } });
  return active;
}

std::vector<VenueAvailability::Transition> VenueAvailability::transitions(int64_t afterNs,
                                                                          int64_t untilNs)
{
  std::vector<Transition> result;
  if (untilNs <= afterNs)
  {
    return result;
  }
  drawDaysTouching(afterNs, untilNs);
  const auto later = std::upper_bound(_outages.begin(), _outages.end(), untilNs,
                                      [](int64_t ns, const Outage& o)
                                      { return ns < o.startNs; });
  for (size_t i = static_cast<size_t>(later - _outages.begin()); i-- > 0;)
  {
    if (_latestEnd[i] <= afterNs)
    {
      break;
    }
    const Outage& o = _outages[i];
    if (o.startNs > afterNs)
    {
      result.push_back({o.startNs, true, o});
    }
    if (o.endNs > afterNs && o.endNs <= untilNs)
    {
      result.push_back({o.endNs, false, o});
    }
  }
  std::reverse(result.begin(), result.end());
  std::stable_sort(result.begin(), result.end(),
                   [](const Transition& a, const Transition& b)
                   { return a.atNs != b.atNs ? a.atNs < b.atNs : !a.starts && b.starts; });
  return result;
}

bool VenueAvailability::isUp(int64_t nowNs)
{
  return !closedBy(nowNs, {});
}

bool VenueAvailability::submitsAllowed(int64_t nowNs)
{
  return !closedBy(nowNs, {OutageType::SubmitOnlyDown});
}

bool VenueAvailability::cancelsAllowed(int64_t nowNs)
{
  return !closedBy(nowNs, {OutageType::CancelOnlyDown});
}

bool VenueAvailability::bookUpdatesAllowed(int64_t nowNs)
{
  return !closedBy(nowNs, {OutageType::StaleBook});
}

bool VenueAvailability::tradesAllowed(int64_t nowNs)
{
  return !closedBy(nowNs, {});
}

double VenueAvailability::latencyMultiplier(int64_t nowNs)
{
  std::optional<double> largest;
  forEachActive(nowNs, [&](const Outage& o)
                {
                  if (o.outageType == OutageType::SlowDegradation)
                  {
                    largest = std::max(largest.value_or(o.degradationLatencyMultiplier),
                                       o.degradationLatencyMultiplier);
                  } });
  return largest.value_or(1.0);
}

void VenueAvailability::observe(int64_t nowNs)
{
  if (!_observedNs)
  {
    _observedNs = nowNs;
    return;
  }
  for (const Transition& t : transitions(*_observedNs, nowNs))
  {
    if (!t.starts && t.outage.takesVenueDown())
    {
      _wentDown = true;
      _pendingWrongSideRecoveryBps += t.outage.outageType == OutageType::WrongSideRecovery
                                          ? t.outage.wrongSideRecoveryBps
                                          : 0.0;
    }
  }
  _observedNs = std::max(*_observedNs, nowNs);
}

double VenueAvailability::consumeWrongSideRecoveryBps()
{
  const double v = _pendingWrongSideRecoveryBps;
  _pendingWrongSideRecoveryBps = 0.0;
  return v;
}

bool VenueAvailability::consumeRecoveryEdge(int64_t nowNs)
{
  observe(nowNs);
  if (!_wentDown || !isUp(nowNs))
  {
    return false;
  }
  _wentDown = false;
  return true;
}

void VenueAvailability::resetObservation()
{
  _observedNs.reset();
  _pendingWrongSideRecoveryBps = 0.0;
  _wentDown = false;
}

}  // namespace lrvx
