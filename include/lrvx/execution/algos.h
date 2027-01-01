/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::execution
{

// The Python module translates both to and from strings.
enum class Side : uint8_t
{
  Buy = 0,
  Sell = 1,
};

enum class OrderType : uint8_t
{
  Market = 0,
  Limit = 1,
};

struct ChildOrder
{
  uint64_t order_id{0};
  int64_t timestamp_ns{0};
  double qty{0.0};
  double price{0.0};
  OrderType type{OrderType::Market};
  Side side{Side::Buy};
  uint32_t symbol{0};
};

// Abstract base. Subclasses keep state, accumulate child orders into
// `_pending` from `step(now_ns)`. The binding caller reads `pending`,
// dispatches to its own executor, then calls `clearPending()` before
// the next step.
//
// Child orders are numbered from `first_order_id` up, each with an id of its
// own, one that is sent again too. Give every algo on an executor a range that
// no other algo and no order of yours reaches.
//
// Every child is a whole number of `lot_size`, and so is their sum: what a
// child loses to rounding goes into the next one. A target that is not a whole
// number of lots is rounded down to one. A lot of 0 says that the symbol has no
// step: children are whole numbers of 1e-8, the unit of Quantity, and an
// exchange with a larger step rejects them all.
class ExecutionAlgo
{
 public:
  ExecutionAlgo(double target_qty, Side side, uint32_t symbol,
                OrderType type, double limit_price, uint64_t first_order_id,
                double lot_size);
  virtual ~ExecutionAlgo() = default;

  virtual void step(int64_t now_ns) = 0;

  // Optional: the user reports child-order fills back so algos that
  // gate on `filled_qty` (Iceberg) can advance. What is more than the open
  // children have left counts as a late fill.
  void reportFill(double qty);

  // The user reports back what a child will not fill: it was rejected or
  // cancelled, or it expired. The algo sends that quantity again, a TWAP or a
  // VWAP with its next slice. Throws std::invalid_argument when `qty` is more
  // than what has been submitted and not filled.
  void reportUnfilled(double qty);

  // A fill of a child whose quantity was already reported unfilled. The algo
  // submits that much less. In reportFill it would count for a child that is
  // still open, and the algo would submit more than the target. Throws
  // std::invalid_argument when `qty` is more than what was reported unfilled.
  void reportLateFill(double qty);

  // POV-only entry point. No-op on other algos.
  virtual void observeVolume(double /*qty*/) {}

  // Pending child orders since the last `clearPending()`.
  const std::vector<ChildOrder>& pending() const { return _pending; }
  void clearPending() { _pending.clear(); }

  double targetQty() const { return _target_qty; }
  // Without what was reported unfilled.
  double submittedQty() const;
  double filledQty() const;
  // What is left to submit, with the part of the target that is less than a lot.
  double remainingQty() const;
  // Nothing is left to submit. The children may still be filling.
  bool isDone() const;

 protected:
  // One child of `qty`, rounded down to whole lots. Throws
  // std::invalid_argument when that is less than one lot.
  ChildOrder& submit(double qty, int64_t now_ns,
                     OrderType type, double price);

  // One child, in whole lots, that brings the submitted quantity up to
  // `planned_raw`. None when that is less than a lot away.
  void submitUpTo(int64_t planned_raw, int64_t now_ns);

  double _target_qty;
  Side _side;
  uint32_t _symbol;
  OrderType _type;
  double _limit_price;
  uint64_t _next_order_id;
  // Quantities as whole numbers of 1e-8.
  int64_t _target_raw;
  int64_t _lot_raw;
  int64_t _goal_raw;  // the target in whole lots
  int64_t _submitted_raw{0};
  int64_t _filled_raw{0};  // never more than submitted
  int64_t _unfilled_raw{0};
  std::vector<ChildOrder> _pending;

 private:
  ChildOrder& submitRaw(int64_t raw, int64_t now_ns, OrderType type, double price);
};

// Equal slices, one per `duration_ns / slice_count`, the first at
// `start_time_ns`. A step that comes late submits every slice due by then. A
// start time of 0 means the `now_ns` of the first step.
class TWAPExecutor final : public ExecutionAlgo
{
 public:
  TWAPExecutor(double target_qty, Side side, uint32_t symbol,
               OrderType type, double limit_price,
               int64_t duration_ns, uint32_t slice_count,
               int64_t start_time_ns, uint64_t first_order_id,
               double lot_size);

  void step(int64_t now_ns) override;

  int64_t sliceIntervalNs() const
  {
    return _slice_count > 0 ? _duration_ns / static_cast<int64_t>(_slice_count) : 0;
  }
  // The average slice: slices differ by up to a lot.
  double sliceSize() const
  {
    return _slice_count > 0 ? _target_qty / static_cast<double>(_slice_count) : 0.0;
  }

 private:
  int64_t _duration_ns;
  uint32_t _slice_count;
  std::optional<int64_t> _start_time_ns;  // unset until the first step when given as 0
  uint32_t _next_slice_idx{0};
};

// Slices in proportion to the volume of the curve, each at the time of its bar.
// The times must not decrease.
class VWAPExecutor final : public ExecutionAlgo
{
 public:
  VWAPExecutor(double target_qty, Side side, uint32_t symbol,
               OrderType type, double limit_price,
               std::vector<std::pair<int64_t, double>> volume_curve,
               uint64_t first_order_id, double lot_size);

  void step(int64_t now_ns) override;

 private:
  std::vector<std::pair<int64_t, double>> _curve;
  double _total_volume{0.0};
  double _passed_volume{0.0};
  size_t _bar_idx{0};
};

class IcebergExecutor final : public ExecutionAlgo
{
 public:
  IcebergExecutor(double target_qty, Side side, uint32_t symbol,
                  OrderType type, double limit_price,
                  double visible_qty, uint64_t first_order_id,
                  double lot_size);

  void step(int64_t now_ns) override;

 private:
  int64_t _visible_raw;
};

class POVExecutor final : public ExecutionAlgo
{
 public:
  POVExecutor(double target_qty, Side side, uint32_t symbol,
              OrderType type, double limit_price,
              double participation_rate, double min_slice_qty,
              uint64_t first_order_id, double lot_size);

  void step(int64_t now_ns) override;
  void observeVolume(double qty) override;

 private:
  double _participation_rate;
  int64_t _min_slice_raw;
  double _observed_volume{0.0};
};

}  // namespace lrvx::execution
