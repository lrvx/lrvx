/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/order_queue_tracker.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <limits>

namespace lrvx
{

namespace
{
int64_t addSaturating(int64_t a, int64_t b)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  return a > kMax - b ? kMax : a + b;
}
}  // namespace

void OrderQueueTracker::setModel(QueueModel model, size_t depth)
{
  _enabled = (model != QueueModel::NONE);
  _model = model;
  _depth = (model == QueueModel::FULL) ? std::max<size_t>(depth, 1) : 1;
}

void OrderQueueTracker::setAhead(QueueEntry& entry, int64_t aheadRaw)
{
  if (entry.aheadRemaining.raw() != aheadRaw)
  {
    entry.aheadRemaining = Quantity::fromRaw(aheadRaw);
    _anyMoved = true;
  }
}

void OrderQueueTracker::setMarket(Level& level, Quantity market)
{
  const int64_t newRaw = std::max<int64_t>(market.raw(), 0);
  const int64_t oldRaw = level.market.raw();
  for (QueueEntry& entry : level.entries)
  {
    if (!level.known)
    {
      setAhead(entry, newRaw);
      entry.aheadAtArrival = Quantity::fromRaw(newRaw);
    }
    else if (newRaw == 0)
    {
      setAhead(entry, 0);
    }
    else if (newRaw < oldRaw)
    {
      setAhead(entry, mulDivI64(entry.aheadRemaining.raw(), newRaw, oldRaw));
    }
  }
  level.market = Quantity::fromRaw(newRaw);
  level.known = true;
}

void OrderQueueTracker::addOrder(SymbolId symbol, Side side, Price levelPrice,
                                 OrderId orderId, Quantity qty,
                                 std::optional<Quantity> levelQtyNow)
{
  if (!_enabled)
  {
    return;
  }
  removeOrder(orderId);

  const auto level = _levels.try_emplace({symbol, side, levelPrice.raw()}).first;
  if (levelQtyNow)
  {
    setMarket(level->second, *levelQtyNow);
  }
  const Quantity ahead = level->second.market;
  auto& entries = level->second.entries;
  entries.push_back(QueueEntry{.orderId = orderId,
                               .remaining = qty,
                               .aheadRemaining = ahead,
                               .aheadAtArrival = ahead,
                               .aheadReported = ahead});
  _places.insert_or_assign(orderId, Place{level, std::prev(entries.end())});
}

void OrderQueueTracker::removeOrder(OrderId orderId)
{
  const auto place = _places.find(orderId);
  if (place == _places.end())
  {
    return;
  }
  const auto [level, entry] = place->second;
  _places.erase(place);
  level->second.entries.erase(entry);
  if (level->second.entries.empty())
  {
    _levels.erase(level);
  }
}

void OrderQueueTracker::resizeOrder(OrderId orderId, Quantity newRemaining)
{
  const auto place = _places.find(orderId);
  if (place != _places.end())
  {
    Quantity& remaining = place->second.entry->remaining;
    remaining = std::clamp(newRemaining, Quantity{}, remaining);
  }
}

void OrderQueueTracker::renameOrder(OrderId from, OrderId to)
{
  if (from == to || !_places.contains(from))
  {
    return;
  }
  removeOrder(to);
  auto place = _places.extract(from);
  place.key() = to;
  place.mapped().entry->orderId = to;
  _places.insert(std::move(place));
}

void OrderQueueTracker::refreshOrder(SymbolId symbol, Side side, Price levelPrice,
                                     OrderId orderId, Quantity qty, bool toBack)
{
  if (!_enabled || qty.raw() <= 0)
  {
    return;
  }
  const auto place = _places.find(orderId);
  if (place == _places.end())
  {
    addOrder(symbol, side, levelPrice, orderId, qty, std::nullopt);
    return;
  }
  const auto [at, entry] = place->second;
  Level& level = at->second;
  entry->remaining = qty;
  if (toBack)
  {
    level.entries.splice(level.entries.end(), level.entries, entry);
    entry->aheadRemaining = level.market;
    entry->aheadAtArrival = level.market;
  }
  _anyMoved = true;
}

void OrderQueueTracker::onTrade(SymbolId symbol, Price price, Quantity tradeQty,
                                Side aggressorSide, Fills& filled)
{
  // A print has one aggressor and one resting counterparty. A buyer who lifts
  // the offer trades against resting asks, a seller who hits the bid trades
  // against resting bids. Matching a print against both sides of a level would
  // let a two-sided quote trade with itself.
  const Side restingSide = (aggressorSide == Side::BUY) ? Side::SELL : Side::BUY;
  matchTrade({symbol, restingSide, price.raw()}, tradeQty, filled);
}

void OrderQueueTracker::onTradeAggressorUnknown(SymbolId symbol, Price price,
                                                Quantity tradeQty, Fills& filled)
{
  matchTrade({symbol, Side::BUY, price.raw()}, tradeQty, filled);
  matchTrade({symbol, Side::SELL, price.raw()}, tradeQty, filled);
}

void OrderQueueTracker::matchTrade(const LevelKey& key, Quantity tradeQty, Fills& filled)
{
  if (!_enabled || tradeQty.raw() <= 0)
  {
    return;
  }
  const auto found = _levels.find(key);
  if (found == _levels.end() || !found->second.known)
  {
    return;
  }
  Level& level = found->second;
  const int64_t tradeRaw = tradeQty.raw();
  switch (_model)
  {
    case QueueModel::PRO_RATA:
    case QueueModel::PRO_RATA_WITH_FIFO:
    case QueueModel::TOP_PRO_LMM:
    case QueueModel::PRO_RATA_WITH_PRIORITY:
      splitBySize(level, tradeRaw, filled);
      break;
    default:
      passAlongQueue(level, tradeRaw, filled);
      break;
  }
  level.market = Quantity::fromRaw(std::max<int64_t>(level.market.raw() - tradeRaw, 0));
}

void OrderQueueTracker::passAlongQueue(Level& level, int64_t tradeRaw, Fills& filled)
{
  int64_t left = tradeRaw;
  int64_t eaten = 0;  // market volume in front of the order at hand that traded
  for (QueueEntry& entry : level.entries)
  {
    const int64_t aheadRaw = entry.aheadRemaining.raw();
    const int64_t step = std::min(std::max<int64_t>(aheadRaw - eaten, 0), left);
    eaten += step;
    left -= step;
    setAhead(entry, std::max<int64_t>(aheadRaw - eaten, 0));

    const int64_t fillRaw = std::min(entry.remaining.raw(), left);
    if (fillRaw > 0)
    {
      entry.remaining = Quantity::fromRaw(entry.remaining.raw() - fillRaw);
      left -= fillRaw;
      filled.emplace_back(entry.orderId, Quantity::fromRaw(fillRaw));
    }
  }
}

int64_t OrderQueueTracker::weightRaw(const QueueEntry& entry) const
{
  double multiplier = 1.0;
  if (_model == QueueModel::TOP_PRO_LMM || _model == QueueModel::PRO_RATA_WITH_PRIORITY)
  {
    multiplier = orderPriorityMultiplier(entry.orderId);
  }
  if (_model == QueueModel::TOP_PRO_LMM && isLmm(entry.orderId))
  {
    multiplier *= _lmmBonusMultiplier;
  }
  if (multiplier == 1.0)
  {
    return entry.remaining.raw();
  }
  constexpr double kMaxWeight = 1e18;
  const double weight = static_cast<double>(entry.remaining.raw()) * multiplier;
  return weight > 0.0 ? static_cast<int64_t>(std::min(weight, kMaxWeight)) : 0;
}

void OrderQueueTracker::splitBySize(Level& level, int64_t tradeRaw, Fills& filled)
{
  const int64_t marketRaw = level.market.raw();
  int64_t left = tradeRaw;
  int64_t filledRaw = 0;
  const auto fill = [&](QueueEntry& entry, int64_t shareRaw)
  {
    const int64_t fillRaw = std::min({shareRaw, entry.remaining.raw(), left});
    if (fillRaw > 0)
    {
      entry.remaining = Quantity::fromRaw(entry.remaining.raw() - fillRaw);
      left -= fillRaw;
      filledRaw += fillRaw;
      filled.emplace_back(entry.orderId, Quantity::fromRaw(fillRaw));
    }
  };

  int64_t levelRaw = marketRaw;
  for (const QueueEntry& entry : level.entries)
  {
    levelRaw = addSaturating(levelRaw, entry.remaining.raw());
  }
  if (tradeRaw >= levelRaw)
  {
    for (QueueEntry& entry : level.entries)
    {
      fill(entry, entry.remaining.raw());
    }
  }
  else
  {
    const QueueEntry* served = nullptr;  // took the share of the top order
    if (_model == QueueModel::PRO_RATA_WITH_FIFO)
    {
      size_t turns = _fifoTopN;
      for (QueueEntry& entry : level.entries)
      {
        if (turns == 0 || entry.aheadRemaining.raw() > 0)
        {
          break;
        }
        if (entry.remaining.raw() > 0)
        {
          fill(entry, entry.remaining.raw());
          --turns;
        }
      }
    }
    else if (_model == QueueModel::TOP_PRO_LMM)
    {
      const auto top = std::ranges::find_if(level.entries, [](const QueueEntry& entry)
                                            { return entry.remaining.raw() > 0; });
      const auto shareRaw = static_cast<int64_t>(
          static_cast<double>(tradeRaw) * std::clamp(_topPriorityShare, 0.0, 1.0));
      if (top != level.entries.end() && top->aheadRemaining.raw() == 0)
      {
        fill(*top, shareRaw);
        served = &*top;
      }
      else
      {
        // It belongs to the market order at the front.
        left -= std::min(shareRaw, left);
      }
    }

    const int64_t splitRaw = left;
    int64_t weights = marketRaw;
    for (const QueueEntry& entry : level.entries)
    {
      weights = &entry == served ? weights : addSaturating(weights, weightRaw(entry));
    }
    for (QueueEntry& entry : level.entries)
    {
      if (&entry != served && weights > 0)
      {
        fill(entry, mulDivI64(splitRaw, weightRaw(entry), weights));
      }
    }
  }

  if (marketRaw > 0)
  {
    const int64_t restRaw = marketRaw - std::min(marketRaw, tradeRaw - filledRaw);
    for (QueueEntry& entry : level.entries)
    {
      setAhead(entry, mulDivI64(entry.aheadRemaining.raw(), restRaw, marketRaw));
    }
  }
}

void OrderQueueTracker::onLevelSwept(OrderId orderId)
{
  const auto place = _places.find(orderId);
  if (place == _places.end())
  {
    return;
  }
  Level& level = place->second.level->second;
  if (!level.known || !level.market.isZero() || !place->second.entry->aheadRemaining.isZero())
  {
    setMarket(level, Quantity{});
  }
}

void OrderQueueTracker::clear()
{
  _places.clear();
  _levels.clear();
  _anyMoved = false;
}

void OrderQueueTracker::onLevelUpdate(SymbolId symbol, Side side, Price price,
                                      Quantity newQty)
{
  if (const auto level = _levels.find({symbol, side, price.raw()}); level != _levels.end())
  {
    setMarket(level->second, newQty);
  }
}

void OrderQueueTracker::onBook(SymbolId symbol, Side side, std::span<const BookLevel> levels)
{
  if (_levels.empty())
  {
    return;
  }
  const auto first = _levels.lower_bound({symbol, side, std::numeric_limits<int64_t>::min()});
  const auto last = _levels.upper_bound({symbol, side, std::numeric_limits<int64_t>::max()});

  // Both go from the best price to the deepest.
  const auto apply = [&](auto ours, auto end, auto deeper)
  {
    auto shown = levels.begin();
    for (; ours != end; ++ours)
    {
      const int64_t priceRaw = ours->first.priceRaw;
      while (shown != levels.end() && deeper(priceRaw, shown->price.raw()))
      {
        ++shown;
      }
      if (shown == levels.end() && !levels.empty())
      {
        return;
      }
      const bool listed = shown != levels.end() && shown->price.raw() == priceRaw;
      setMarket(ours->second, listed ? shown->quantity : Quantity{});
    }
  };
  if (side == Side::BUY)
  {
    apply(std::make_reverse_iterator(last), std::make_reverse_iterator(first), std::less<>{});
  }
  else
  {
    apply(first, last, std::greater<>{});
  }
}

std::optional<QueueSnapshot> OrderQueueTracker::snapshot(OrderId orderId) const
{
  const auto place = _places.find(orderId);
  if (!_enabled || place == _places.end())
  {
    return std::nullopt;
  }
  const Level& level = place->second.level->second;
  const QueueEntry& entry = *place->second.entry;
  return QueueSnapshot{.orderId = orderId,
                       .ahead = entry.aheadRemaining,
                       .total = level.market,
                       .aheadAtArrival = entry.aheadAtArrival,
                       .remaining = entry.remaining,
                       .known = level.known};
}

std::optional<Quantity> OrderQueueTracker::levelVolume(SymbolId symbol, Side side,
                                                       Price price) const
{
  const auto level = _levels.find({symbol, side, price.raw()});
  if (level == _levels.end() || !level->second.known)
  {
    return std::nullopt;
  }
  return level->second.market;
}

std::optional<QueueSnapshot> OrderQueueTracker::takeMoved(OrderId orderId, double minFraction)
{
  const auto place = _places.find(orderId);
  if (place == _places.end())
  {
    return std::nullopt;
  }
  QueueEntry& entry = *place->second.entry;
  const int64_t change =
      std::abs(entry.aheadRemaining.raw() - entry.aheadReported.raw());
  const double arrival =
      static_cast<double>(std::max<int64_t>(entry.aheadAtArrival.raw(), 1));
  if (change == 0 || entry.remaining.raw() <= 0 ||
      static_cast<double>(change) < minFraction * arrival)
  {
    return std::nullopt;
  }
  entry.aheadReported = entry.aheadRemaining;
  return snapshot(orderId);
}

}  // namespace lrvx
