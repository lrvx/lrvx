/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/book/book_update.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/common.h"
#include "lrvx/engine/abstract_market_data_subscriber.h"
#include "lrvx/strategy/symbol_state_map.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <vector>

namespace lrvx
{

// The best quote of every exchange, side by side. The depth of each book is
// kept so that a DELTA that ends the best level leaves the next one on top.
// One thread writes the books of an exchange, any thread reads the quotes.
template <size_t MaxExchanges = 4>
class CompositeBookMatrix : public IMarketDataSubscriber
{
 public:
  struct BestQuote
  {
    int64_t priceRaw{0};
    int64_t qtyRaw{0};
    ExchangeId exchange{InvalidExchangeId};
    bool valid{false};
  };

  SubscriberId id() const override { return _subscriberId; }
  void setId(SubscriberId id) { _subscriberId = id; }

  void onBookUpdate(const BookUpdateEvent& ev) override
  {
    ExchangeId ex = ev.sourceExchange;
    if (ex >= MaxExchanges) [[unlikely]]
    {
      return;
    }

    auto& state = _books[ev.update.symbol];
    if (!_books.contains(ev.update.symbol)) [[unlikely]]
    {
      return;  // past the table, in a slot that nobody reads
    }
    auto& exState = state.byExchange[ex];

    if (!exState.depth)
    {
      exState.depth = std::make_unique<Depth>();
    }
    if (exState.depth->bids.apply(ev.update.bids, ev.update.type))
    {
      const Level best = exState.depth->bids.best();
      exState.bidPrice.store(best.priceRaw, std::memory_order_release);
      exState.bidQty.store(best.qtyRaw, std::memory_order_release);
    }
    if (exState.depth->asks.apply(ev.update.asks, ev.update.type))
    {
      const Level best = exState.depth->asks.best();
      exState.askPrice.store(best.priceRaw, std::memory_order_release);
      exState.askQty.store(best.qtyRaw, std::memory_order_release);
    }
    exState.lastUpdateNs.store(static_cast<int64_t>(ev.recvNs.raw()), std::memory_order_release);
    exState.stale.store(false, std::memory_order_release);
  }

  BestQuote bestBid(SymbolId symbol) const
  {
    const auto* state = _books.tryGet(symbol);
    if (!state)
    {
      return BestQuote{};
    }

    BestQuote best{};
    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      const auto& exState = state->byExchange[ex];
      if (exState.stale.load(std::memory_order_acquire))
      {
        continue;
      }

      int64_t price = exState.bidPrice.load(std::memory_order_acquire);
      if (price > best.priceRaw)
      {
        const int64_t qty = exState.bidQty.load(std::memory_order_acquire);
        if (qty == 0)
        {
          continue;  // the writer is between the two
        }
        best.priceRaw = price;
        best.qtyRaw = qty;
        best.exchange = static_cast<ExchangeId>(ex);
        best.valid = true;
      }
    }
    return best;
  }

  BestQuote bestAsk(SymbolId symbol) const
  {
    const auto* state = _books.tryGet(symbol);
    if (!state)
    {
      return BestQuote{};
    }

    BestQuote best{};
    best.priceRaw = std::numeric_limits<int64_t>::max();

    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      const auto& exState = state->byExchange[ex];
      if (exState.stale.load(std::memory_order_acquire))
      {
        continue;
      }

      int64_t price = exState.askPrice.load(std::memory_order_acquire);
      if (price > 0 && price < best.priceRaw)
      {
        const int64_t qty = exState.askQty.load(std::memory_order_acquire);
        if (qty == 0)
        {
          continue;  // the writer is between the two
        }
        best.priceRaw = price;
        best.qtyRaw = qty;
        best.exchange = static_cast<ExchangeId>(ex);
        best.valid = true;
      }
    }

    if (best.priceRaw == std::numeric_limits<int64_t>::max())
    {
      best.valid = false;
      best.priceRaw = 0;
    }
    return best;
  }

  bool hasArbitrageOpportunity(SymbolId symbol) const
  {
    auto bid = bestBid(symbol);
    auto ask = bestAsk(symbol);
    return bid.valid && ask.valid && bid.exchange != ask.exchange && bid.priceRaw > ask.priceRaw;
  }

  int64_t spreadRaw(SymbolId symbol) const
  {
    auto bid = bestBid(symbol);
    auto ask = bestAsk(symbol);
    if (!bid.valid || !ask.valid)
    {
      return 0;
    }
    return ask.priceRaw - bid.priceRaw;
  }

  void markStale(ExchangeId exchange, SymbolId symbol)
  {
    if (auto* state = _books.tryGet(symbol))
    {
      if (exchange < MaxExchanges)
      {
        state->byExchange[exchange].stale.store(true, std::memory_order_release);
      }
    }
  }

  void markExchangeStale(ExchangeId exchange)
  {
    if (exchange >= MaxExchanges)
    {
      return;
    }

    for (auto&& [sym, state] : _books)
    {
      state.byExchange[exchange].stale.store(true, std::memory_order_release);
    }
  }

  void checkStaleness(int64_t nowNs, int64_t thresholdNs)
  {
    for (auto&& [sym, state] : _books)
    {
      for (size_t ex = 0; ex < MaxExchanges; ++ex)
      {
        int64_t lastUpdate = state.byExchange[ex].lastUpdateNs.load(std::memory_order_acquire);
        if (lastUpdate > 0 && nowNs - lastUpdate > thresholdNs)
        {
          state.byExchange[ex].stale.store(true, std::memory_order_release);
        }
      }
    }
  }

  BestQuote bidForExchange(SymbolId symbol, ExchangeId exchange) const
  {
    if (exchange >= MaxExchanges)
    {
      return {};
    }

    const auto* state = _books.tryGet(symbol);
    if (!state)
    {
      return {};
    }

    const auto& exState = state->byExchange[exchange];
    if (exState.stale.load(std::memory_order_acquire))
    {
      return {};
    }

    const int64_t price = exState.bidPrice.load(std::memory_order_acquire);
    const int64_t qty = exState.bidQty.load(std::memory_order_acquire);
    if (price == 0 || qty == 0)
    {
      // Symmetric with askForExchange: a zero price means "no bid known",
      // not "a bid at price zero". Previously only the ask side checked
      // this, so a bid-side price of zero (e.g. after a delete-only delta
      // left no bid level) was reported as a valid $0.00 quote.
      return {};
    }

    BestQuote result{};
    result.priceRaw = price;
    result.qtyRaw = qty;
    result.exchange = exchange;
    result.valid = true;
    return result;
  }

  BestQuote askForExchange(SymbolId symbol, ExchangeId exchange) const
  {
    if (exchange >= MaxExchanges)
    {
      return {};
    }

    const auto* state = _books.tryGet(symbol);
    if (!state)
    {
      return {};
    }

    const auto& exState = state->byExchange[exchange];
    if (exState.stale.load(std::memory_order_acquire))
    {
      return {};
    }

    const int64_t price = exState.askPrice.load(std::memory_order_acquire);
    const int64_t qty = exState.askQty.load(std::memory_order_acquire);
    if (price == 0 || qty == 0)
    {
      return {};
    }

    BestQuote result{};
    result.priceRaw = price;
    result.qtyRaw = qty;
    result.exchange = exchange;
    result.valid = true;
    return result;
  }

 private:
  struct Level
  {
    int64_t priceRaw{0};
    int64_t qtyRaw{0};
  };

  // One side of one exchange's book, the best level last: most updates are near
  // the touch and move few levels there.
  template <Side S>
  class DepthSide
  {
   public:
    // Returns whether the best level may have changed. A SNAPSHOT is the whole
    // side and a TOP_OF_BOOK the whole touch, so an empty one empties the side.
    // A DELTA lists the levels that changed.
    bool apply(std::span<const BookLevel> levels, BookUpdateType type)
    {
      if (type == BookUpdateType::DELTA)
      {
        for (const BookLevel& level : levels)
        {
          set(level);
        }
        return !levels.empty();
      }
      if (type == BookUpdateType::TOP_OF_BOOK)
      {
        showTouch(levels);
        return true;
      }
      replace(levels);
      return true;
    }

    // The price is zero when the side is empty.
    Level best() const { return _levels.empty() ? Level{} : _levels.back(); }

   private:
    static bool isBetter(int64_t a, int64_t b) { return S == Side::BUY ? a > b : a < b; }

    void replace(std::span<const BookLevel> levels)
    {
      _levels.clear();
      _touchOnly = 0;
      bool bestFirst = true;
      bool worstFirst = true;
      for (const BookLevel& level : levels)
      {
        const int64_t price = level.price.raw();
        if (price <= 0)
        {
          continue;
        }
        if (!_levels.empty())
        {
          bestFirst &= isBetter(_levels.back().priceRaw, price);
          worstFirst &= isBetter(price, _levels.back().priceRaw);
        }
        _levels.push_back(Level{price, level.quantity.raw()});
      }
      if (!worstFirst && bestFirst)
      {
        std::ranges::reverse(_levels);
      }
      else if (!worstFirst)
      {
        std::ranges::stable_sort(_levels, [](int64_t a, int64_t b)
                                 { return isBetter(b, a); }, &Level::priceRaw);
        // Of several mentions of a price the last one counts, as in a DELTA.
        const auto repeats = std::ranges::unique(std::views::reverse(_levels), {}, &Level::priceRaw);
        _levels.erase(_levels.begin(), repeats.begin().base());
      }
      std::erase_if(_levels, [](const Level& level)
                    { return level.qtyRaw <= 0; });
    }

    void set(const BookLevel& level)
    {
      const int64_t price = level.price.raw();
      if (price <= 0)
      {
        return;
      }
      if (price == _touchOnly)
      {
        _touchOnly = 0;
      }
      const auto it = find(price);
      const bool known = it != _levels.end() && it->priceRaw == price;
      if (level.quantity.raw() <= 0)
      {
        if (known)
        {
          _levels.erase(it);
        }
      }
      else if (known)
      {
        it->qtyRaw = level.quantity.raw();
      }
      else
      {
        _levels.insert(it, Level{price, level.quantity.raw()});
      }
    }

    // Levels better than the touch are gone, deeper ones stay. The touch itself
    // stays only until the next one, unless the depth feed speaks of it: a
    // throttled depth feed never reports the end of a level it did not show.
    void showTouch(std::span<const BookLevel> levels)
    {
      const BookLevel* touch = nullptr;
      for (const BookLevel& level : levels)
      {
        if (level.price.raw() > 0 && level.quantity.raw() > 0 &&
            (!touch || isBetter(level.price.raw(), touch->price.raw())))
        {
          touch = &level;
        }
      }
      if (!touch)
      {
        _levels.clear();
        _touchOnly = 0;
        return;
      }
      const int64_t price = touch->price.raw();
      if (_touchOnly != 0 && _touchOnly != price)
      {
        _levels.erase(find(_touchOnly));
        _touchOnly = 0;
      }
      while (!_levels.empty() && isBetter(_levels.back().priceRaw, price))
      {
        _levels.pop_back();
      }
      if (_levels.empty() || _levels.back().priceRaw != price)
      {
        _levels.push_back(Level{price, 0});
        _touchOnly = price;
      }
      _levels.back().qtyRaw = touch->quantity.raw();
    }

    // The first level that is not worse than `price`.
    auto find(int64_t price)
    {
      if (_levels.empty() || isBetter(price, _levels.back().priceRaw))
      {
        return _levels.end();
      }
      return std::ranges::lower_bound(_levels, price, [](int64_t a, int64_t b)
                                      { return isBetter(b, a); }, &Level::priceRaw);
    }

    std::vector<Level> _levels;
    int64_t _touchOnly{0};  // the price of a level only a TOP_OF_BOOK spoke of
  };

  struct Depth
  {
    DepthSide<Side::BUY> bids;
    DepthSide<Side::SELL> asks;
  };

  struct alignas(64) ExchangeBookState
  {
    std::atomic<int64_t> bidPrice{0};
    std::atomic<int64_t> bidQty{0};
    std::atomic<int64_t> askPrice{0};
    std::atomic<int64_t> askQty{0};
    std::atomic<int64_t> lastUpdateNs{0};
    std::atomic<bool> stale{true};
    std::unique_ptr<Depth> depth;  // the writer's own
  };
  static_assert(sizeof(ExchangeBookState) == 64);

  struct SymbolBooks
  {
    std::array<ExchangeBookState, MaxExchanges> byExchange{};
  };

  SymbolStateMap<SymbolBooks> _books;
  SubscriberId _subscriberId{0};
};

}  // namespace lrvx
