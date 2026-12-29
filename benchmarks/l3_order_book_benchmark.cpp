/*
  * lrvx Engine
  * Developed by lrvx contributors (https://github.com/lrvx)
  *
  * Copyright (c) 2025 lrvx contributors
  * Licensed under the MIT License. See LICENSE file in the project root for full
  * license information.
  */

#include "lrvx/book/l3/l3_order_book.h"
#include "lrvx/common.h"

#include <benchmark/benchmark.h>

using namespace lrvx;

static void BM_L3_AddOrder_NewLevel(benchmark::State& state)
{
  constexpr size_t N = 8192;
  L3OrderBook<N> book;

  const Quantity qty = Quantity::fromDouble(1.0);
  const Price px = Price::fromDouble(100.0);
  const OrderId id{1};

  for (auto _ : state)
  {
    // Add to non-existing level (forces level creation)
    benchmark::DoNotOptimize(book.addOrder(id, px, qty, Side::BUY));

    state.PauseTiming();
    // Remove immediately so next iteration is identical
    book.removeOrder(id);
    state.ResumeTiming();
  }
}
BENCHMARK(BM_L3_AddOrder_NewLevel)->Unit(benchmark::kNanosecond);

static void BM_L3_RemoveOrder_DeleteLevel(benchmark::State& state)
{
  constexpr size_t N = 8192;
  L3OrderBook<N> book;

  const Quantity qty = Quantity::fromDouble(1.0);
  const Price px = Price::fromDouble(100.0);
  const OrderId id{1};
  const Side side{Side::BUY};

  book.addOrder(id, px, qty, side);

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.removeOrder(id));

    state.PauseTiming();
    book.addOrder(id, px, qty, side);
    state.ResumeTiming();
  }
}
BENCHMARK(BM_L3_RemoveOrder_DeleteLevel)->Unit(benchmark::kNanosecond);

static void BM_L3_AddOrder_ExistingLevel(benchmark::State& state)
{
  constexpr size_t N = 8192;
  L3OrderBook<N> book;

  const Price px = Price::fromDouble(100.0);
  const Quantity qty = Quantity::fromDouble(1.0);

  // Create the price level once
  book.addOrder(OrderId{2}, px, qty, Side::BUY);

  const OrderId id{1};  // IMPORTANT: reuse same ID every iteration

  for (auto _ : state)
  {
    const auto st = book.addOrder(id, px, qty, Side::BUY);
    benchmark::DoNotOptimize(book);

    state.PauseTiming();
    book.removeOrder(id);
    state.ResumeTiming();
  }
}
BENCHMARK(BM_L3_AddOrder_ExistingLevel)->Unit(benchmark::kNanosecond);

static void BM_L3_RemoveOrder_KeepLevel(benchmark::State& state)
{
  constexpr size_t N = 8192;
  L3OrderBook<N> book;

  const Quantity qty = Quantity::fromDouble(1.0);
  const Price px = Price::fromDouble(100.0);
  const OrderId id{1};
  const Side side{Side::BUY};

  book.addOrder(id, px, qty, side);
  book.addOrder(OrderId{2}, px, qty, side);

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.removeOrder(id));

    state.PauseTiming();
    book.addOrder(id, px, qty, side);
    state.ResumeTiming();
  }
}
BENCHMARK(BM_L3_RemoveOrder_KeepLevel)->Unit(benchmark::kNanosecond);

static void BM_L3_ModifyOrder(benchmark::State& state)
{
  constexpr size_t N = 8192;
  L3OrderBook<N> book;

  const Price px = Price::fromDouble(100.0);
  const Quantity qty = Quantity::fromDouble(1.0);

  // Create the price level once
  book.addOrder(OrderId{2}, px, qty, Side::BUY);

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.modifyOrder(OrderId{2}, Quantity::fromDouble(qty.toDouble() + 2.0)));
  }
}
BENCHMARK(BM_L3_ModifyOrder)->Unit(benchmark::kNanosecond);

// A feed that never repeats an order id: the cost must not depend on how many
// orders the book has already seen.
static void BM_L3_AddRemove_RisingIds(benchmark::State& state)
{
  constexpr size_t N = 8192;
  L3OrderBook<N> book;

  const Price px = Price::fromDouble(100.0);
  const Quantity qty = Quantity::fromDouble(1.0);

  book.addOrder(OrderId{1}, px, qty, Side::BUY);

  OrderId id{2};

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.addOrder(id, px, qty, Side::BUY));
    book.removeOrder(id);
    ++id;
  }
}
BENCHMARK(BM_L3_AddRemove_RisingIds)->Unit(benchmark::kNanosecond);

static void BM_L3_BestBid(benchmark::State& state)
{
  constexpr std::size_t N = 8192;
  L3OrderBook<N> book;
  Price px = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::BUY;

  for (std::uint64_t i = 0; i < 1000; ++i)
  {
    book.addOrder(OrderId{123 + i}, Price::fromDouble(px.toDouble() + 1.0), qty, side);
  }

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.bestBid());
  }
}
BENCHMARK(BM_L3_BestBid)->Unit(benchmark::kNanosecond);

static void BM_L3_BestAsk(benchmark::State& state)
{
  constexpr std::size_t N = 8192;
  L3OrderBook<N> book;
  Price px = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::SELL;

  for (std::uint64_t i = 0; i < 1000; ++i)
  {
    book.addOrder(OrderId{123 + i}, Price::fromDouble(px.toDouble() + 1.0), qty, side);
  }

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.bestAsk());
  }
}
BENCHMARK(BM_L3_BestAsk)->Unit(benchmark::kNanosecond);

static void BM_L3_BestBid_WorstCase(benchmark::State& state)
{
  constexpr std::size_t N = 8192;
  L3OrderBook<N> book;
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::BUY;
  book.addOrder(OrderId{1}, Price::fromDouble(100.0), qty, side);

  for (auto _ : state)
  {
    state.PauseTiming();
    book.addOrder(OrderId{2}, Price::fromDouble(101.0), qty, side);
    book.removeOrder(OrderId{2});  // invalidate the cached max bid
    state.ResumeTiming();

    benchmark::DoNotOptimize(book.bestBid());  // falls back to O(N) scan
  }
}
BENCHMARK(BM_L3_BestBid_WorstCase)->Unit(benchmark::kNanosecond);

static void BM_L3_BidAtPrice(benchmark::State& state)
{
  constexpr std::size_t N = 5000;
  L3OrderBook<N> book;
  Price px = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::BUY;

  for (std::uint64_t i = 0; i < 50; ++i)
  {
    book.addOrder(OrderId{1 + i}, px, qty, side);
  }

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.bidAtPrice(px));
  }
}
BENCHMARK(BM_L3_BidAtPrice)->Unit(benchmark::kNanosecond);

static void BM_L3_AskAtPrice(benchmark::State& state)
{
  constexpr std::size_t N = 5000;
  L3OrderBook<N> book;
  Price px = Price::fromDouble(100.0);
  Quantity qty = Quantity::fromDouble(5.0);
  Side side = Side::SELL;

  for (std::uint64_t i = 0; i < 50; ++i)
  {
    book.addOrder(OrderId{1 + i}, px, qty, side);
  }

  for (auto _ : state)
  {
    benchmark::DoNotOptimize(book.askAtPrice(px));
  }
}
BENCHMARK(BM_L3_AskAtPrice)->Unit(benchmark::kNanosecond);

BENCHMARK_MAIN();
