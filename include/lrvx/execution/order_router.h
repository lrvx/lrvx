/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/book/composite_book_matrix.h"
#include "lrvx/common.h"
#include "lrvx/engine/abstract_subsystem.h"
#include "lrvx/execution/routable_executor.h"
#include "lrvx/util/sync/exchange_clock_sync.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <limits>

namespace lrvx
{

enum class RoutingStrategy : uint8_t
{
  BestPrice,      // Route to exchange with best price
  LowestLatency,  // Route to exchange with lowest latency
  LargestSize,    // Route to exchange with largest size at its own best price
  RoundRobin      // Round-robin across enabled exchanges
  // (No "Explicit" strategy: route() carries no per-order exchange. To target a
  //  specific venue use routeTo(exchange, ...), which is the explicit API.)
};

enum class FailoverPolicy : uint8_t
{
  Reject,         // One exchange is asked, and its refusal is the answer
  FailoverToBest  // The strategy picks again among the exchanges not asked yet
  // (No "Notify" policy: there is no callback member to notify through. A
  //  caller that wants notify-and-wait builds it around Reject.)
};

enum class RoutingError : uint8_t
{
  Success = 0,
  NoExecutor,
  ExchangeDisabled,
  NotSent  // the executor answered false: the action never left
};

template <size_t MaxExchanges = 4>
class OrderRouter : public ISubsystem
{
 public:
  void registerExecutor(ExchangeId exchange, IRoutableExecutor* executor)
  {
    if (exchange < MaxExchanges)
    {
      // Release: a routing thread that acquires the pointer also sees the
      // executor the control thread finished constructing.
      _executors[exchange].store(executor, std::memory_order_release);
      _enabled[exchange].store(executor != nullptr, std::memory_order_release);
    }
  }

  void setEnabled(ExchangeId exchange, bool enabled)
  {
    if (exchange < MaxExchanges)
    {
      const bool hasExecutor = _executors[exchange].load(std::memory_order_acquire) != nullptr;
      _enabled[exchange].store(enabled && hasExecutor, std::memory_order_release);
    }
  }

  bool isEnabled(ExchangeId exchange) const
  {
    return exchange < MaxExchanges && _enabled[exchange].load(std::memory_order_acquire);
  }

  void setCompositeBook(CompositeBookMatrix<MaxExchanges>* book) { _book.store(book, std::memory_order_release); }

  void setClockSync(ExchangeClockSync<MaxExchanges>* clockSync) { _clockSync.store(clockSync, std::memory_order_release); }

  void setRoutingStrategy(RoutingStrategy strategy) { _strategy.store(strategy, std::memory_order_relaxed); }

  void setFailoverPolicy(FailoverPolicy policy) { _failoverPolicy.store(policy, std::memory_order_relaxed); }

  RoutingError route(SymbolId symbol,
                     Side side,
                     Price price,
                     Quantity quantity,
                     OrderId orderId,
                     ExchangeId* outExchange = nullptr)
  {
    const bool isFailover =
        _failoverPolicy.load(std::memory_order_relaxed) == FailoverPolicy::FailoverToBest;
    Asked asked{};
    RoutingError answer = RoutingError::NoExecutor;
    for (ExchangeId target = select(symbol, side, asked); target != InvalidExchangeId;
         target = select(symbol, side, asked))
    {
      const RoutingError err = routeTo(target, symbol, side, price, quantity, orderId);
      if (err == RoutingError::Success)
      {
        if (outExchange)
        {
          *outExchange = target;
        }
        return err;
      }
      // An exchange switched off after it was picked does not hide a refusal.
      if (answer != RoutingError::NotSent)
      {
        answer = err;
      }
      if (!isFailover)
      {
        break;
      }
      asked[target] = true;
    }
    return answer;
  }

  RoutingError routeTo(ExchangeId exchange,
                       SymbolId symbol,
                       Side side,
                       Price price,
                       Quantity quantity,
                       OrderId orderId)
  {
    if (exchange >= MaxExchanges)
    {
      return RoutingError::NoExecutor;
    }
    auto* targetExecutor = executor(exchange);
    if (!targetExecutor)
    {
      return RoutingError::NoExecutor;
    }
    if (!_enabled[exchange].load(std::memory_order_acquire))
    {
      return RoutingError::ExchangeDisabled;
    }

    return targetExecutor->submit(symbol, side, price, quantity, orderId) ? RoutingError::Success
                                                                          : RoutingError::NotSent;
  }

  RoutingError cancelOn(ExchangeId exchange, OrderId orderId)
  {
    if (exchange >= MaxExchanges)
    {
      return RoutingError::NoExecutor;
    }
    auto* targetExecutor = executor(exchange);
    if (!targetExecutor)
    {
      return RoutingError::NoExecutor;
    }

    return targetExecutor->cancel(orderId) ? RoutingError::Success : RoutingError::NotSent;
  }

  ExchangeId selectExchange(SymbolId symbol, Side side) const
  {
    return select(symbol, side, Asked{});
  }

  size_t enabledCount() const
  {
    size_t count = 0;
    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      if (_enabled[ex].load(std::memory_order_acquire))
      {
        ++count;
      }
    }
    return count;
  }

 private:
  IRoutableExecutor* executor(ExchangeId exchange) const
  {
    return _executors[exchange].load(std::memory_order_acquire);
  }

  // The exchanges that one route() has asked already.
  using Asked = std::array<bool, MaxExchanges>;

  bool isOpen(size_t ex, const Asked& asked) const
  {
    return !asked[ex] && _enabled[ex].load(std::memory_order_acquire);
  }

  ExchangeId select(SymbolId symbol, Side side, const Asked& asked) const
  {
    ExchangeId best = InvalidExchangeId;
    switch (_strategy.load(std::memory_order_relaxed))
    {
      case RoutingStrategy::BestPrice:
        best = selectByBestPrice(symbol, side, asked);
        break;
      case RoutingStrategy::LowestLatency:
        best = selectByLowestLatency(asked);
        break;
      case RoutingStrategy::LargestSize:
        best = selectByLargestSize(symbol, side, asked);
        break;
      case RoutingStrategy::RoundRobin:
        best = selectRoundRobin(asked);
        break;
    }
    return best != InvalidExchangeId ? best : findAnyOpen(asked);
  }

  // What the exchange offers to an order of this side.
  static auto quoteFor(const CompositeBookMatrix<MaxExchanges>& book, SymbolId symbol, Side side, size_t ex)
  {
    const auto exchange = static_cast<ExchangeId>(ex);
    return side == Side::BUY ? book.askForExchange(symbol, exchange) : book.bidForExchange(symbol, exchange);
  }

  ExchangeId selectByBestPrice(SymbolId symbol, Side side, const Asked& asked) const
  {
    auto* book = _book.load(std::memory_order_acquire);
    if (!book)
    {
      return InvalidExchangeId;
    }

    // The best of all exchanges, when it can take the order, needs no search.
    const auto top = side == Side::BUY ? book->bestAsk(symbol) : book->bestBid(symbol);
    if (top.valid && isOpen(top.exchange, asked))
    {
      return top.exchange;
    }

    ExchangeId best = InvalidExchangeId;
    int64_t bestPrice = 0;

    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      if (!isOpen(ex, asked))
      {
        continue;
      }

      const auto quote = quoteFor(*book, symbol, side, ex);
      if (!quote.valid)
      {
        continue;
      }
      const bool isBetter = side == Side::BUY ? quote.priceRaw < bestPrice : quote.priceRaw > bestPrice;
      if (best == InvalidExchangeId || isBetter)
      {
        bestPrice = quote.priceRaw;
        best = static_cast<ExchangeId>(ex);
      }
    }

    return best;
  }

  ExchangeId selectByLowestLatency(const Asked& asked) const
  {
    auto* clockSync = _clockSync.load(std::memory_order_acquire);
    if (!clockSync)
    {
      return InvalidExchangeId;
    }

    ExchangeId best = InvalidExchangeId;
    int64_t bestLatency = std::numeric_limits<int64_t>::max();

    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      if (!isOpen(ex, asked))
      {
        continue;
      }

      auto est = clockSync->estimate(static_cast<ExchangeId>(ex));
      if (est.sampleCount > 0 && est.latencyNs < bestLatency)
      {
        bestLatency = est.latencyNs;
        best = static_cast<ExchangeId>(ex);
      }
    }

    return best;
  }

  ExchangeId selectByLargestSize(SymbolId symbol, Side side, const Asked& asked) const
  {
    auto* book = _book.load(std::memory_order_acquire);
    if (!book)
    {
      return InvalidExchangeId;
    }

    ExchangeId best = InvalidExchangeId;
    int64_t bestSize = 0;

    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      if (!isOpen(ex, asked))
      {
        continue;
      }

      const auto quote = quoteFor(*book, symbol, side, ex);
      if (quote.valid && quote.qtyRaw > bestSize)
      {
        bestSize = quote.qtyRaw;
        best = static_cast<ExchangeId>(ex);
      }
    }

    return best;
  }

  ExchangeId selectRoundRobin(const Asked& asked) const
  {
    // One fetch_add per probe: two routing threads each get their own slot
    // instead of read-modify-writing a plain counter, and neither can hand
    // the same destination to both.
    for (size_t i = 0; i < MaxExchanges; ++i)
    {
      const size_t idx = _rrIndex.fetch_add(1, std::memory_order_relaxed) % MaxExchanges;
      if (isOpen(idx, asked))
      {
        return static_cast<ExchangeId>(idx);
      }
    }
    return InvalidExchangeId;
  }

  ExchangeId findAnyOpen(const Asked& asked) const
  {
    for (size_t ex = 0; ex < MaxExchanges; ++ex)
    {
      if (isOpen(ex, asked))
      {
        return static_cast<ExchangeId>(ex);
      }
    }
    return InvalidExchangeId;
  }

  // Every word route() reads is written by a control thread (registerExecutor,
  // setEnabled, the setters) while a strategy thread routes, and _rrIndex is
  // read-modify-written by the routing threads themselves. All of it is atomic
  // and none of it takes a lock: route() stays on the order path.
  std::array<std::atomic<IRoutableExecutor*>, MaxExchanges> _executors{};
  std::array<std::atomic<bool>, MaxExchanges> _enabled{};
  std::atomic<CompositeBookMatrix<MaxExchanges>*> _book{nullptr};
  std::atomic<ExchangeClockSync<MaxExchanges>*> _clockSync{nullptr};
  std::atomic<RoutingStrategy> _strategy{RoutingStrategy::BestPrice};
  std::atomic<FailoverPolicy> _failoverPolicy{FailoverPolicy::Reject};
  mutable std::atomic<size_t> _rrIndex{0};
};

}  // namespace lrvx
