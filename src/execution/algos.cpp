/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/execution/algos.h"

#include "lrvx/common.h"
#include "lrvx/util/base/scale_check.h"

#include <cmath>
#include <cstdlib>
#include <limits>

namespace lrvx::execution
{

namespace
{
void requireFinite(double v, const char* name)
{
  if (!std::isfinite(v))
  {
    throw std::invalid_argument(std::string(name) + " must be a finite number");
  }
}

void requirePositive(double v, const char* name)
{
  requireFinite(v, name);
  if (v <= 0.0)
  {
    throw std::invalid_argument(std::string(name) + " must be positive");
  }
}

void requireNonNegative(double v, const char* name)
{
  requireFinite(v, name);
  if (v < 0.0)
  {
    throw std::invalid_argument(std::string(name) + " must be non-negative");
  }
}

// The nearest whole number of 1e-8, or the largest one for what does not fit.
int64_t nearestRaw(double qty)
{
  const double raw = qty * static_cast<double>(Quantity::Scale);
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  return raw >= static_cast<double>(kMax) ? kMax : std::llround(raw);
}

int64_t toRaw(double qty, const char* name)
{
  const int64_t raw = nearestRaw(qty);
  if (raw == std::numeric_limits<int64_t>::max())
  {
    throw std::invalid_argument(std::string(name) + " is too large");
  }
  return raw;
}

double toQty(int64_t raw) { return Quantity::fromRaw(raw).toDouble(); }

int64_t sumRaw(int64_t a, int64_t b, const char* name)
{
  if (b > std::numeric_limits<int64_t>::max() - a)
  {
    throw std::invalid_argument(std::string(name) + " is too large");
  }
  return a + b;
}

int64_t lotRaw(double lot_size)
{
  requireNonNegative(lot_size, "lot_size");
  return std::max<int64_t>(1, toRaw(lot_size, "lot_size"));
}

// `raw` in whole lots, rounded down.
int64_t wholeLots(int64_t raw, int64_t lot_raw) { return raw - raw % lot_raw; }

// How far a quantity of this size may be off after it has gone out as a double
// and come back as one. Below 2^51 it comes back exact.
int64_t doubleError(int64_t raw) { return raw >> 51; }

// As toRaw, but a quantity that is a whole number of lots stays one.
int64_t toRawInLots(double qty, int64_t lot_raw, const char* name)
{
  const int64_t raw = toRaw(qty, name);
  const int64_t over = raw % lot_raw;
  if (over <= doubleError(raw))
  {
    return raw - over;
  }
  const int64_t under = lot_raw - over;
  return under <= doubleError(raw) ? sumRaw(raw, under, name) : raw;
}

void requireALot(int64_t raw, int64_t lot_raw, const char* name)
{
  if (raw < lot_raw)
  {
    throw std::invalid_argument(std::string(name) + " is less than one lot");
  }
}
}  // namespace

ExecutionAlgo::ExecutionAlgo(double target_qty, Side side, uint32_t symbol,
                             OrderType type, double limit_price, uint64_t first_order_id,
                             double lot_size)
    : _target_qty(target_qty),
      _side(side),
      _symbol(symbol),
      _type(type),
      _limit_price(limit_price),
      _next_order_id(first_order_id)
{
  requirePositive(target_qty, "target_qty");
  if (first_order_id == 0)
  {
    throw std::invalid_argument("first_order_id must be positive");
  }
  requireFinite(limit_price, "price");
  if (type == OrderType::Limit)
  {
    requirePositive(limit_price, "price");
  }
  _lot_raw = lotRaw(lot_size);
  _target_raw = toRawInLots(target_qty, _lot_raw, "target_qty");
  requireALot(_target_raw, _lot_raw, "target_qty");
  _goal_raw = wholeLots(_target_raw, _lot_raw);
}

double ExecutionAlgo::submittedQty() const { return toQty(_submitted_raw); }

double ExecutionAlgo::filledQty() const { return toQty(_filled_raw); }

double ExecutionAlgo::remainingQty() const
{
  return toQty(std::max<int64_t>(0, _target_raw - _submitted_raw));
}

bool ExecutionAlgo::isDone() const { return _goal_raw - _submitted_raw < _lot_raw; }

void ExecutionAlgo::reportFill(double qty)
{
  requireNonNegative(qty, "fill qty");
  const int64_t filled = sumRaw(_filled_raw, toRawInLots(qty, _lot_raw, "fill qty"), "fill qty");
  const bool all = std::abs(filled - _submitted_raw) <= doubleError(_target_raw);
  _filled_raw = all ? _submitted_raw : filled;
  _submitted_raw = std::max(_submitted_raw, _filled_raw);
}

void ExecutionAlgo::reportLateFill(double qty)
{
  requireNonNegative(qty, "late fill qty");
  const int64_t raw = toRawInLots(qty, _lot_raw, "late fill qty");
  const int64_t error = doubleError(_target_raw);
  if (raw - _unfilled_raw > error)
  {
    throw std::invalid_argument("late fill qty is more than what was reported unfilled");
  }
  const int64_t late = _unfilled_raw - raw <= error ? _unfilled_raw : raw;
  _submitted_raw = sumRaw(_submitted_raw, late, "late fill qty");
  _filled_raw += late;
  _unfilled_raw -= late;
}

void ExecutionAlgo::reportUnfilled(double qty)
{
  requireNonNegative(qty, "unfilled qty");
  const int64_t raw = toRawInLots(qty, _lot_raw, "unfilled qty");
  const int64_t open = _submitted_raw - _filled_raw;
  const int64_t error = doubleError(_target_raw);
  if (raw - open > error)
  {
    throw std::invalid_argument("unfilled qty is more than what is submitted and not filled");
  }
  const int64_t unfilled = open - raw <= error ? open : raw;
  _submitted_raw -= unfilled;
  // The number of rejected children has no limit.
  _unfilled_raw += std::min(unfilled, std::numeric_limits<int64_t>::max() - _unfilled_raw);
}

ChildOrder& ExecutionAlgo::submit(double qty, int64_t now_ns,
                                  OrderType type, double price)
{
  requireNonNegative(qty, "child qty");
  const int64_t raw = toRawInLots(qty, _lot_raw, "child qty");
  requireALot(raw, _lot_raw, "child qty");
  return submitRaw(wholeLots(raw, _lot_raw), now_ns, type, price);
}

void ExecutionAlgo::submitUpTo(int64_t planned_raw, int64_t now_ns)
{
  const int64_t raw = wholeLots(planned_raw - _submitted_raw, _lot_raw);
  if (raw > 0)
  {
    submitRaw(raw, now_ns, _type, _limit_price);
  }
}

ChildOrder& ExecutionAlgo::submitRaw(int64_t raw, int64_t now_ns, OrderType type, double price)
{
  _submitted_raw = sumRaw(_submitted_raw, raw, "submitted qty");
  ChildOrder rec;
  rec.order_id = _next_order_id++;
  rec.timestamp_ns = now_ns;
  rec.qty = toQty(raw);
  rec.price = price;
  rec.type = type;
  rec.side = _side;
  rec.symbol = _symbol;
  _pending.push_back(rec);
  return _pending.back();
}

// ── TWAP ─────────────────────────────────────────────────────────

TWAPExecutor::TWAPExecutor(double target_qty, Side side, uint32_t symbol,
                           OrderType type, double limit_price,
                           int64_t duration_ns, uint32_t slice_count,
                           int64_t start_time_ns, uint64_t first_order_id, double lot_size)
    : ExecutionAlgo(target_qty, side, symbol, type, limit_price, first_order_id, lot_size),
      _duration_ns(duration_ns),
      _slice_count(slice_count),
      _start_time_ns(start_time_ns != 0 ? std::optional(start_time_ns) : std::nullopt)
{
  if (slice_count == 0)
  {
    throw std::invalid_argument("slice_count must be > 0");
  }
  if (duration_ns <= 0)
  {
    throw std::invalid_argument("duration_ns must be > 0");
  }
}

void TWAPExecutor::step(int64_t now_ns)
{
  if (!_start_time_ns)
  {
    _start_time_ns = now_ns;
  }
  if (now_ns < *_start_time_ns)
  {
    return;
  }
  const uint64_t elapsed = static_cast<uint64_t>(now_ns) - static_cast<uint64_t>(*_start_time_ns);
  const auto interval = static_cast<uint64_t>(sliceIntervalNs());
  while (_next_slice_idx < _slice_count && elapsed >= _next_slice_idx * interval)
  {
    ++_next_slice_idx;
    submitUpTo(mulDivI64(_goal_raw, _next_slice_idx, _slice_count), now_ns);
  }
  if (_next_slice_idx == _slice_count)
  {
    submitUpTo(_goal_raw, now_ns);  // what was reported unfilled since the last slice
  }
}

// ── VWAP ─────────────────────────────────────────────────────────

VWAPExecutor::VWAPExecutor(double target_qty, Side side, uint32_t symbol,
                           OrderType type, double limit_price,
                           std::vector<std::pair<int64_t, double>> volume_curve,
                           uint64_t first_order_id, double lot_size)
    : ExecutionAlgo(target_qty, side, symbol, type, limit_price, first_order_id, lot_size),
      _curve(std::move(volume_curve))
{
  if (_curve.empty())
  {
    throw std::invalid_argument("VWAPExecutor needs a non-empty volume_curve");
  }
  int64_t last_ts = _curve.front().first;
  for (const auto& [ts, vol] : _curve)
  {
    requireNonNegative(vol, "volume_curve volume");
    if (ts < last_ts)
    {
      throw std::invalid_argument("volume_curve times must not decrease");
    }
    last_ts = ts;
    _total_volume += vol;
  }
  requirePositive(_total_volume, "volume_curve total volume");
}

void VWAPExecutor::step(int64_t now_ns)
{
  while (_bar_idx < _curve.size())
  {
    const auto [bar_ts, bar_vol] = _curve[_bar_idx];
    if (now_ns < bar_ts)
    {
      break;
    }
    ++_bar_idx;
    if (bar_vol <= 0.0)
    {
      continue;
    }
    _passed_volume += bar_vol;
    if (_passed_volume < _total_volume)
    {
      const double share = _passed_volume / _total_volume;
      const int64_t planned = std::llround(static_cast<double>(_goal_raw) * share);
      submitUpTo(std::min(planned, _goal_raw), now_ns);
    }
    else
    {
      submitUpTo(_goal_raw, now_ns);
    }
  }
  if (_passed_volume >= _total_volume)
  {
    submitUpTo(_goal_raw, now_ns);  // what was reported unfilled since the last slice
  }
}

// ── Iceberg ──────────────────────────────────────────────────────

IcebergExecutor::IcebergExecutor(double target_qty, Side side, uint32_t symbol,
                                 OrderType type, double limit_price,
                                 double visible_qty, uint64_t first_order_id, double lot_size)
    : ExecutionAlgo(target_qty, side, symbol, type, limit_price, first_order_id, lot_size)
{
  requirePositive(visible_qty, "visible_qty");
  if (visible_qty > target_qty)
  {
    throw std::invalid_argument("visible_qty must not exceed target_qty");
  }
  _visible_raw = toRawInLots(visible_qty, _lot_raw, "visible_qty");
  requireALot(_visible_raw, _lot_raw, "visible_qty");
}

void IcebergExecutor::step(int64_t now_ns)
{
  if (isDone() || _submitted_raw - _filled_raw >= _lot_raw)
  {
    return;
  }
  submitUpTo(_submitted_raw + std::min(_visible_raw, _goal_raw - _submitted_raw), now_ns);
}

// ── POV ──────────────────────────────────────────────────────────

POVExecutor::POVExecutor(double target_qty, Side side, uint32_t symbol,
                         OrderType type, double limit_price,
                         double participation_rate, double min_slice_qty,
                         uint64_t first_order_id, double lot_size)
    : ExecutionAlgo(target_qty, side, symbol, type, limit_price, first_order_id, lot_size),
      _participation_rate(participation_rate)
{
  if (!(participation_rate > 0.0 && participation_rate <= 1.0))
  {
    throw std::invalid_argument("participation_rate must be in (0, 1]");
  }
  requireNonNegative(min_slice_qty, "min_slice_qty");
  _min_slice_raw = toRaw(min_slice_qty, "min_slice_qty");
}

void POVExecutor::observeVolume(double qty)
{
  requireNonNegative(qty, "observed volume");
  _observed_volume += qty;
}

void POVExecutor::step(int64_t now_ns)
{
  const int64_t planned = nearestRaw(_participation_rate * _observed_volume);
  if (wholeLots(planned - _submitted_raw, _lot_raw) < _min_slice_raw)
  {
    return;
  }
  submitUpTo(std::min(planned, _goal_raw), now_ns);
}

}  // namespace lrvx::execution
