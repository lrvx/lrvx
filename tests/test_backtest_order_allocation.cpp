/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// An order in a backtest takes no memory of its own: the history of a run is
// let grow, one allocation for every order is not.
//
// This binary replaces the global operator new with a counter.

#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/strategy/strategy.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>  // _aligned_malloc / _aligned_free
#endif

// The sanitizers have an operator new of their own.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LRVX_TEST_UNDER_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LRVX_TEST_UNDER_SANITIZER 1
#endif
#endif

#ifndef LRVX_TEST_UNDER_SANITIZER
#define LRVX_TEST_UNDER_SANITIZER 0
#endif

#if LRVX_TEST_UNDER_SANITIZER
#define SKIP_UNDER_SANITIZER() GTEST_SKIP() << "the sanitizer has its own operator new"
#else
#define SKIP_UNDER_SANITIZER() ((void)0)
#endif

namespace
{

std::atomic<long> g_allocations{0};
std::atomic<bool> g_counting{false};

struct CountingScope
{
  CountingScope()
  {
    g_allocations.store(0, std::memory_order_relaxed);
    g_counting.store(true, std::memory_order_relaxed);
  }
  ~CountingScope() { g_counting.store(false, std::memory_order_relaxed); }
  long count() const { return g_allocations.load(std::memory_order_relaxed); }
};

}  // namespace

#if !LRVX_TEST_UNDER_SANITIZER

void* operator new(size_t bytes)
{
  if (g_counting.load(std::memory_order_relaxed))
  {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
  }
  void* p = std::malloc(bytes);
  if (!p)
  {
    throw std::bad_alloc();
  }
  return p;
}

namespace
{

// MSVC's CRT has no std::aligned_alloc, and memory from _aligned_malloc must
// go back through _aligned_free rather than free().
void* alignedAlloc(size_t bytes, size_t align)
{
#if defined(_MSC_VER)
  return _aligned_malloc(bytes, align);
#else
  const size_t rounded = ((bytes + align - 1) / align) * align;
  return std::aligned_alloc(align, rounded);
#endif
}

void alignedFree(void* p) noexcept
{
#if defined(_MSC_VER)
  _aligned_free(p);
#else
  std::free(p);
#endif
}

}  // namespace

// The memory resources of std::pmr allocate through this one.
void* operator new(size_t bytes, std::align_val_t align)
{
  if (g_counting.load(std::memory_order_relaxed))
  {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
  }
  void* p = alignedAlloc(bytes, static_cast<size_t>(align));
  if (!p)
  {
    throw std::bad_alloc();
  }
  return p;
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { alignedFree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { alignedFree(p); }

#endif  // !LRVX_TEST_UNDER_SANITIZER

namespace
{

using namespace lrvx;

// What a run took from the heap, and what became of the orders in it.
struct RunCount
{
  long allocations{0};
  int sent{0};
  int filled{0};
  int canceled{0};
};

enum class EveryBar
{
  Nothing,
  SendAMarketOrder,
  CancelTheLastLimitAndSendAnother,
};

class OneOrderABar : public Strategy
{
 public:
  OneOrderABar(SymbolId symbol, const SymbolRegistry& registry, EveryBar what)
      : Strategy(1, std::vector<SymbolId>{symbol}, registry), _what(what)
  {
  }

  RunCount count;

 protected:
  void onSymbolBar(SymbolContext& ctx, const BarEvent&) override
  {
    if (_what == EveryBar::Nothing)
    {
      return;
    }
    const auto quantity = Quantity::fromDouble(1);
    if (_what == EveryBar::SendAMarketOrder)
    {
      ++count.sent % 2 == 0 ? emitMarketSell(ctx.symbolId, quantity)
                            : emitMarketBuy(ctx.symbolId, quantity);
      return;
    }
    if (_resting != 0)
    {
      emitCancel(_resting);
    }
    _resting = emitLimitBuy(ctx.symbolId, Price::fromDouble(50), quantity);
    ++count.sent;
  }
  void onSymbolFill(SymbolContext&, const OrderEvent&) override { ++count.filled; }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent& ev) override
  {
    count.canceled += ev.status == OrderEventStatus::CANCELED ? 1 : 0;
  }

 private:
  EveryBar _what;
  OrderId _resting{0};
};

RunCount runOver(int bars, EveryBar what)
{
  constexpr int64_t kMinuteNs = 60'000'000'000;
  SymbolInfo info;
  info.exchange = "test";
  info.symbol = "A";
  info.type = InstrumentType::Spot;
  info.tickSize = Price::fromDouble(0.1);
  SymbolRegistry registry;
  const SymbolId symbol = registry.registerSymbol(info);

  std::vector<BarEvent> tape(static_cast<size_t>(bars));
  for (int i = 0; i < bars; ++i)
  {
    BarEvent& ev = tape[static_cast<size_t>(i)];
    ev.symbol = symbol;
    ev.barType = BarType::Time;
    ev.barTypeParam = static_cast<uint64_t>(kMinuteNs);
    const double open = 100 + i % 7;
    ev.bar.open = Price::fromDouble(open);
    ev.bar.high = Price::fromDouble(open + 1);
    ev.bar.low = Price::fromDouble(open - 1);
    ev.bar.close = Price::fromDouble(open + 0.5);
    ev.bar.volume = Volume::fromDouble(1000);
    ev.bar.startTime = TimePoint{std::chrono::nanoseconds{(i + 1) * kMinuteNs}};
    ev.bar.endTime = TimePoint{std::chrono::nanoseconds{(i + 2) * kMinuteNs}};
  }

  OneOrderABar strategy(symbol, registry, what);
  BacktestRunner runner;
  runner.setSymbolRegistry(&registry);
  runner.setStrategy(&strategy);
  {
    CountingScope counting;
    const BacktestResult result = runner.runBars(tape);
    strategy.count.allocations = counting.count();
  }
  return strategy.count;
}

constexpr int kShortRun = 1000;
constexpr int kLongRun = 5000;
// Lists double and queues take a block for some tens of entries, so more orders
// may cost some allocations more. One for every order would be sixteen times this.
constexpr long kMayGrowBy = (kLongRun - kShortRun) / 16;

// The allocations of a run that are there because of its orders. A history of
// bars may take memory of its own, and how much of it depends on the library.
long takenByOrders(const RunCount& run, int bars)
{
  return run.allocations - runOver(bars, EveryBar::Nothing).allocations;
}

}  // namespace

TEST(BacktestRunAllocation, AMarketOrderOnEveryBarTakesNoMemoryOfItsOwn)
{
  SKIP_UNDER_SANITIZER();
  const RunCount shortRun = runOver(kShortRun, EveryBar::SendAMarketOrder);
  const RunCount longRun = runOver(kLongRun, EveryBar::SendAMarketOrder);
  const long few = takenByOrders(shortRun, kShortRun);
  const long many = takenByOrders(longRun, kLongRun);
  EXPECT_LE(many - few, kMayGrowBy)
      << few << " for " << shortRun.sent << " orders, " << many << " for " << longRun.sent;

  // The last order has no bar to fill on.
  EXPECT_GE(shortRun.filled, kShortRun - 1);
  EXPECT_GE(longRun.filled, kLongRun - 1);
}

TEST(BacktestRunAllocation, ALimitPlacedAndCanceledOnEveryBarTakesNoMemoryOfItsOwn)
{
  SKIP_UNDER_SANITIZER();
  const RunCount shortRun = runOver(kShortRun, EveryBar::CancelTheLastLimitAndSendAnother);
  const RunCount longRun = runOver(kLongRun, EveryBar::CancelTheLastLimitAndSendAnother);
  const long few = takenByOrders(shortRun, kShortRun);
  const long many = takenByOrders(longRun, kLongRun);
  EXPECT_LE(many - few, kMayGrowBy)
      << few << " for " << shortRun.sent << " orders, " << many << " for " << longRun.sent;

  // The last order is not canceled by the strategy.
  EXPECT_GE(shortRun.canceled, kShortRun - 1);
  EXPECT_GE(longRun.canceled, kLongRun - 1);
  EXPECT_EQ(longRun.filled, 0);
}
