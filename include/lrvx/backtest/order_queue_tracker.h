/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/backtest/backtest_config.h"
#include "lrvx/book/book_update.h"
#include "lrvx/common.h"

#include <compare>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lrvx
{

struct QueueEntry
{
  OrderId orderId{};
  Quantity remaining{};       // order qty left to fill
  Quantity aheadRemaining{};  // market volume in front of this order
  Quantity aheadAtArrival{};  // the same when it joined, or when it became known
  Quantity aheadReported{};   // the same when takeMoved() last returned it
};

struct QueueSnapshot
{
  OrderId orderId{};
  Quantity ahead{};
  Quantity total{};
  Quantity aheadAtArrival{};
  Quantity remaining{};
  // Whether the data has said what rests at the level. While it has not,
  // `ahead` and `total` are zero and mean nothing.
  bool known{true};
};

// Where our resting limit orders stand at their price levels, and what of a
// trade at a level is theirs. A level holds the market volume the data reports
// and, in the order they joined, our own orders; each knows how much of the
// market volume is in front of it.
//
// TOB and FULL match alike: one pass along the queue. `depth` is reserved and
// changes nothing.
class OrderQueueTracker
{
 public:
  static constexpr size_t kMaxSymbols = 256;

  OrderQueueTracker() = default;
  // The index points into the levels.
  OrderQueueTracker(const OrderQueueTracker&) = delete;
  OrderQueueTracker& operator=(const OrderQueueTracker&) = delete;
  OrderQueueTracker(OrderQueueTracker&&) = default;
  OrderQueueTracker& operator=(OrderQueueTracker&&) = default;

  void setModel(QueueModel model, size_t depth);

  // For PRO_RATA_WITH_FIFO mode: the first N of our orders at a level trade
  // first, in turn, while no market volume is ahead of them; what is left is
  // split pro-rata. Ignored in the other modes.
  void setFifoTopN(size_t n) noexcept { _fifoTopN = n; }
  size_t fifoTopN() const noexcept { return _fifoTopN; }

  // TOP_PRO_LMM: fraction of each incoming trade reserved for the
  // order at the front of the queue (capped by that order's remaining
  // size). It is ours only when no market volume is ahead of our first order.
  // Default 0.40 (40%, matches CME Globex options).
  void setTopPriorityShare(double s) noexcept { _topPriorityShare = s; }
  double topPriorityShare() const noexcept { return _topPriorityShare; }

  // TOP_PRO_LMM: mark these order ids as Lead Market Makers. LMM
  // orders carry an implicit priority multiplier during the pro-rata
  // remainder distribution (default LMM bonus 1.5x; override via
  // setLmmBonusMultiplier). Replaces any prior LMM set.
  void setLmmOrders(const std::vector<OrderId>& ids)
  {
    _lmmOrderIds.clear();
    for (OrderId id : ids)
    {
      _lmmOrderIds.insert(id);
    }
  }
  void setLmmBonusMultiplier(double m) noexcept { _lmmBonusMultiplier = m; }
  double lmmBonusMultiplier() const noexcept { return _lmmBonusMultiplier; }
  bool isLmm(OrderId id) const { return _lmmOrderIds.count(id) > 0; }

  // PRO_RATA_WITH_PRIORITY / TOP_PRO_LMM: per-order priority
  // multiplier. Effective allocation weight in pro-rata distribution
  // = remaining × priorityMultiplier. Default 1.0 for any order
  // without a set value.
  void setOrderPriorityMultiplier(OrderId id, double multiplier)
  {
    _priorityMultiplier[id] = multiplier;
  }
  double orderPriorityMultiplier(OrderId id) const
  {
    auto it = _priorityMultiplier.find(id);
    return it == _priorityMultiplier.end() ? 1.0 : it->second;
  }

  // Puts an order behind everything that rests at its level. `levelQtyNow` is
  // the market volume there now, empty when the data has not said: the order
  // then waits until onBook() or onLevelUpdate() reports the level, and all of
  // what is reported counts as ahead of it.
  void addOrder(SymbolId symbol, Side side, Price levelPrice, OrderId orderId,
                Quantity qty, std::optional<Quantity> levelQtyNow);

  // Remove a cancelled order (no-op if unknown).
  void removeOrder(OrderId orderId);

  // Sets how much of an order is still available to trade when that is less
  // than before. At zero the order keeps its place, for refreshOrder(), until
  // removeOrder(). No-op if the order is not tracked.
  void resizeOrder(OrderId orderId, Quantity newRemaining);

  // The order goes on under another id in the same place.
  void renameOrder(OrderId from, OrderId to);

  // Re-expose a hidden iceberg tranche at the order's level. `toBack` puts the
  // tranche behind everything currently resting there, our own orders
  // included, which is how most crypto venues treat a refresh; otherwise it
  // keeps the place the consumed tranche held. The level's own quantity is
  // left alone -- the book feed owns it.
  void refreshOrder(SymbolId symbol, Side side, Price levelPrice,
                    OrderId orderId, Quantity qty, bool toBack);

  // Trade at a price level. Only resting orders on the side opposite the
  // aggressor can be on the other side of a print, so `aggressorSide` selects
  // which side of the level book is consumed: a buy aggressor lifts resting
  // asks, a sell aggressor hits resting bids. Appends (orderId, fillQty) pairs
  // to `filled`; together with the market volume eaten they never exceed the
  // trade. Nothing trades at a level whose volume is not known.
  void onTrade(SymbolId symbol, Price price, Quantity tradeQty,
               Side aggressorSide,
               std::vector<std::pair<OrderId, Quantity>>& filled);

  // Same, for a feed that does not report which side was the aggressor. Both
  // sides of the level are then eligible, which over-fills a two-sided quote;
  // pass the aggressor whenever it is known. Live venue feeds that omit the
  // flag are the reason this form exists.
  void onTradeAggressorUnknown(SymbolId symbol, Price price, Quantity tradeQty,
                               std::vector<std::pair<OrderId, Quantity>>& filled);

  // The price went through the level of the order: no market volume is left.
  void onLevelSwept(OrderId orderId);

  // Forget every level and every resting order, keeping the configured model
  // and its tuning. Used when a run ends and the next one must not inherit the
  // previous run's queue.
  void clear();

  // The market volume at a price level changed. When it shrinks, every order
  // there loses the same share of the volume ahead of it (the trade-ahead
  // heuristic: the cancels were spread evenly). Growth adds only behind us.
  void onLevelUpdate(SymbolId symbol, Side side, Price price, Quantity newQty);

  // One side of the book as an update shows it, best level first. A level of
  // ours that the update does not list is empty when a deeper one is listed or
  // none is; a level deeper than the update reaches stays as it was.
  void onBook(SymbolId symbol, Side side, std::span<const BookLevel> levels);

  // Where `orderId` stands, or std::nullopt if the order is not tracked. One
  // that traded in full is tracked until removeOrder(), with nothing remaining.
  std::optional<QueueSnapshot> snapshot(OrderId orderId) const;
  bool tracks(OrderId orderId) const { return _enabled && _places.contains(orderId); }

  // The market volume at a level where an order of ours waits; empty when none
  // does or the volume is not known.
  std::optional<Quantity> levelVolume(SymbolId symbol, Side side, Price price) const;

  // Whether the volume ahead of any order changed since clearMoved().
  bool anyMoved() const noexcept { return _anyMoved; }
  void clearMoved() noexcept { _anyMoved = false; }
  // Where `orderId` stands if the volume ahead of it changed, by at least
  // `minFraction` of what it was on arrival, since this last returned it.
  std::optional<QueueSnapshot> takeMoved(OrderId orderId, double minFraction);

  bool enabled() const { return _enabled; }

 private:
  struct LevelKey
  {
    SymbolId symbol{};
    Side side{};
    int64_t priceRaw{0};

    auto operator<=>(const LevelKey&) const = default;
  };

  struct Level
  {
    Quantity market{};  // what the data reports, less the trades since
    bool known{false};
    std::list<QueueEntry> entries;
  };
  using Levels = std::map<LevelKey, Level>;

  struct Place
  {
    Levels::iterator level;
    std::list<QueueEntry>::iterator entry;
  };

  using Fills = std::vector<std::pair<OrderId, Quantity>>;

  void setMarket(Level& level, Quantity market);
  void setAhead(QueueEntry& entry, int64_t aheadRaw);
  void matchTrade(const LevelKey& key, Quantity tradeQty, Fills& filled);
  void passAlongQueue(Level& level, int64_t tradeRaw, Fills& filled);
  void splitBySize(Level& level, int64_t tradeRaw, Fills& filled);
  // The share an order has in a pro-rata split. Market volume has its size.
  int64_t weightRaw(const QueueEntry& entry) const;

  bool _enabled{false};
  size_t _depth{1};
  QueueModel _model{QueueModel::NONE};
  size_t _fifoTopN{0};

  // TOP_PRO_LMM / PRO_RATA_WITH_PRIORITY configuration.
  double _topPriorityShare{0.40};
  std::unordered_set<OrderId> _lmmOrderIds;
  double _lmmBonusMultiplier{1.5};
  std::unordered_map<OrderId, double> _priorityMultiplier;

  // Ordered, so that the levels of one side of a symbol are together. A level
  // lives while an order of ours is at it.
  Levels _levels;
  std::unordered_map<OrderId, Place> _places;
  bool _anyMoved{false};
};

}  // namespace lrvx
