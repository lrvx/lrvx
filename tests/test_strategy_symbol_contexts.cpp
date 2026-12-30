/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// The per-symbol contexts of a Strategy: what they cost, how long a reference
// to one lives, and that no symbol sees another one's state. Ids below 256 and
// ids from 256 up are stored differently, so most cases run on both.
//
// This binary replaces the global operator new with a counter, which is why it
// is a separate executable.

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/events/trade_event.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/execution/events/order_event.h"
#include "lrvx/position/position_tracker.h"
#include "lrvx/strategy/strategy.h"
#include "lrvx/strategy/symbol_context.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>  // _aligned_malloc / _aligned_free
#endif

namespace
{

std::atomic<size_t> g_bytesRequested{0};
std::atomic<long long> g_liveBlocks{0};

// Lets a test hold one thread inside its next allocation, or inside a later one.
std::atomic<std::thread::id> g_threadToHold{};
std::atomic<int> g_allocationsToSkip{0};
std::atomic<bool> g_held{false};
std::atomic<bool> g_letGo{false};

void holdIfAsked() noexcept
{
  if (g_threadToHold.load(std::memory_order_relaxed) != std::this_thread::get_id())
  {
    return;
  }
  if (const int skip = g_allocationsToSkip.load(std::memory_order_relaxed); skip > 0)
  {
    g_allocationsToSkip.store(skip - 1, std::memory_order_relaxed);
    return;
  }
  g_threadToHold.store(std::thread::id{}, std::memory_order_relaxed);
  g_held.store(true, std::memory_order_release);
  while (!g_letGo.load(std::memory_order_acquire))
  {
    std::this_thread::yield();
  }
}

void* countedAlloc(size_t bytes) noexcept
{
  holdIfAsked();
  void* p = std::malloc(bytes ? bytes : 1);
  if (p)
  {
    g_bytesRequested.fetch_add(bytes, std::memory_order_relaxed);
    g_liveBlocks.fetch_add(1, std::memory_order_relaxed);
  }
  return p;
}

void* countedAlloc(size_t bytes, std::align_val_t alignment) noexcept
{
  holdIfAsked();
  const size_t align = static_cast<size_t>(alignment);
#if defined(_MSC_VER)
  void* p = _aligned_malloc(bytes ? bytes : 1, align);
#else
  void* p = std::aligned_alloc(align, (std::max<size_t>(bytes, 1) + align - 1) / align * align);
#endif
  if (p)
  {
    g_bytesRequested.fetch_add(bytes, std::memory_order_relaxed);
    g_liveBlocks.fetch_add(1, std::memory_order_relaxed);
  }
  return p;
}

void* orThrow(void* p)
{
  if (!p)
  {
    throw std::bad_alloc();
  }
  return p;
}

void countedFree(void* p) noexcept
{
  if (p)
  {
    g_liveBlocks.fetch_sub(1, std::memory_order_relaxed);
    std::free(p);
  }
}

void countedAlignedFree(void* p) noexcept
{
  if (p)
  {
    g_liveBlocks.fetch_sub(1, std::memory_order_relaxed);
#if defined(_MSC_VER)
    _aligned_free(p);
#else
    std::free(p);
#endif
  }
}

}  // namespace

// Every form is replaced, the array and nothrow ones too. The sanitizers bring
// their own version of each, and a block allocated by one of theirs and freed
// by one of these would be reported as a mismatch.
void* operator new(size_t n) { return orThrow(countedAlloc(n)); }
void* operator new[](size_t n) { return orThrow(countedAlloc(n)); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return countedAlloc(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return countedAlloc(n); }
void* operator new(size_t n, std::align_val_t a) { return orThrow(countedAlloc(n, a)); }
void* operator new[](size_t n, std::align_val_t a) { return orThrow(countedAlloc(n, a)); }
void* operator new(size_t n, std::align_val_t a, const std::nothrow_t&) noexcept
{
  return countedAlloc(n, a);
}
void* operator new[](size_t n, std::align_val_t a, const std::nothrow_t&) noexcept
{
  return countedAlloc(n, a);
}

void operator delete(void* p) noexcept { countedFree(p); }
void operator delete[](void* p) noexcept { countedFree(p); }
void operator delete(void* p, size_t) noexcept { countedFree(p); }
void operator delete[](void* p, size_t) noexcept { countedFree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { countedFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { countedFree(p); }
void operator delete(void* p, std::align_val_t) noexcept { countedAlignedFree(p); }
void operator delete[](void* p, std::align_val_t) noexcept { countedAlignedFree(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { countedAlignedFree(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { countedAlignedFree(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept
{
  countedAlignedFree(p);
}
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept
{
  countedAlignedFree(p);
}

using namespace lrvx;

namespace
{

using Book = NLevelOrderBook<SymbolContext::kDefaultBookLevels>;

constexpr SymbolId kMaxId = std::numeric_limits<SymbolId>::max();

Price px(double v) { return Price::fromDouble(v); }
Quantity qty(double v) { return Quantity::fromDouble(v); }

// The registry issues ids from 1 up, so `count` symbols are ids 1..count. The
// tick is left undeclared, so that a venue tick can be applied later.
std::unique_ptr<SymbolRegistry> registryOf(SymbolId count)
{
  auto registry = std::make_unique<SymbolRegistry>();
  for (SymbolId id = 1; id <= count; ++id)
  {
    SymbolInfo info;
    info.exchange = "TEST";
    info.symbol = "SYM" + std::to_string(id);
    if (registry->registerSymbol(info) != id)
    {
      throw std::logic_error("the registry no longer issues ids from 1 up");
    }
  }
  return registry;
}

std::vector<SymbolId> idRange(SymbolId first, SymbolId count)
{
  std::vector<SymbolId> ids;
  for (SymbolId i = 0; i < count; ++i)
  {
    ids.push_back(first + i);
  }
  return ids;
}

class ProbeStrategy : public Strategy
{
 public:
  ProbeStrategy(std::vector<SymbolId> syms, const SymbolRegistry& registry)
      : Strategy(1, std::move(syms), registry)
  {
  }

  using Strategy::ctx;
  using Strategy::getOrderStatus;
  using Strategy::symbols;
  const SymbolContext& constCtx(SymbolId sym) const { return ctx(sym); }
  const SymbolContext& constCtx() const { return ctx(); }

  std::function<void(SymbolContext&, const TradeEvent&)> tradeHook;
  int hookCalls{0};

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    ++hookCalls;
    if (tradeHook)
    {
      tradeHook(c, ev);
    }
  }
  void onSymbolBook(SymbolContext&, const BookUpdateEvent&) override { ++hookCalls; }
  void onSymbolTouch(SymbolContext&, const BookUpdateEvent&) override { ++hookCalls; }
  void onSymbolBar(SymbolContext&, const BarEvent&) override { ++hookCalls; }
  void onSymbolFill(SymbolContext&, const OrderEvent&) override { ++hookCalls; }
  void onSymbolOrderUpdate(SymbolContext&, const OrderEvent&) override { ++hookCalls; }
};

void sendTrade(Strategy& s, SymbolId sym, Price price)
{
  TradeEvent ev;
  ev.trade.symbol = sym;
  ev.trade.price = price;
  ev.trade.quantity = qty(1.0);
  ev.trade.exchangeTsNs = UnixNanos(1'000);
  s.onTrade(ev);
}

void sendBookFrame(Strategy& s, SymbolId sym, BookUpdateType type, Price bid, Price ask)
{
  std::pmr::monotonic_buffer_resource arena;
  BookUpdateEvent ev(&arena);
  ev.update.symbol = sym;
  ev.update.type = type;
  ev.update.exchangeTsNs = UnixNanos(2'000);
  ev.update.bids.emplace_back(bid, qty(1.0));
  ev.update.asks.emplace_back(ask, qty(1.0));
  s.onBookUpdate(ev);
}

void sendDepth(Strategy& s, SymbolId sym, Price bid, Price ask)
{
  sendBookFrame(s, sym, BookUpdateType::SNAPSHOT, bid, ask);
}

void sendTouch(Strategy& s, SymbolId sym, Price bid, Price ask)
{
  sendBookFrame(s, sym, BookUpdateType::TOP_OF_BOOK, bid, ask);
}

void sendBar(Strategy& s, SymbolId sym, Price close)
{
  BarEvent ev{};
  ev.symbol = sym;
  ev.barType = BarType::Time;
  ev.barTypeParam = 60;
  ev.bar.close = close;
  ev.bar.endTime = TimePoint{std::chrono::nanoseconds{3'000}};
  s.onBar(ev);
}

void sendCancel(Strategy& s, SymbolId sym)
{
  OrderEvent ev;
  ev.status = OrderEventStatus::CANCELED;
  ev.order.symbol = sym;
  s.onOrderEvent(ev);
}

// The position manager sees a fill before the strategy does, as in a runner.
void sendFill(Strategy& s, PositionTracker& positions, SymbolId sym, Side side, Quantity size,
              Price price)
{
  OrderEvent ev;
  ev.status = OrderEventStatus::FILLED;
  ev.order.id = 1;
  ev.order.symbol = sym;
  ev.order.side = side;
  ev.order.quantity = size;
  ev.fillQty = size;
  ev.fillPrice = price;
  positions.onOrderFilled(ev.order, size, price);
  s.onOrderEvent(ev);
}

// One of each kind of event a strategy takes.
void sendOneOfEach(Strategy& s, SymbolId sym, Price bid, Price ask)
{
  sendTrade(s, sym, bid);
  sendDepth(s, sym, bid, ask);
  sendTouch(s, sym, bid, ask);
  sendBar(s, sym, ask);
  sendCancel(s, sym);
}

void expectNothingSeen(const SymbolContext& c)
{
  EXPECT_FALSE(c.book.bestBid().has_value());
  EXPECT_FALSE(c.book.bestAsk().has_value());
  EXPECT_FALSE(c.touchBid.has_value());
  EXPECT_FALSE(c.touchAsk.has_value());
  EXPECT_EQ(c.lastTouchNs, 0);
  EXPECT_TRUE(c.isFlat());
  EXPECT_FALSE(c.avgEntryPrice.has_value());
  EXPECT_FALSE(c.entryPrice.has_value());
  EXPECT_EQ(c.barsInPosition, 0u);
  EXPECT_EQ(c.lastTradePrice.raw(), 0);
  EXPECT_EQ(c.lastUpdateNs, 0);
}

void expectUntouched(const SymbolContext& c, SymbolId sym)
{
  SCOPED_TRACE("symbol " + std::to_string(sym));
  EXPECT_EQ(c.symbolId, 0u);
  EXPECT_EQ(c.book.tickSize().raw(), px(0.01).raw());
  expectNothingSeen(c);
}

// Lets a group of threads start each round together.
class RoundGate
{
 public:
  explicit RoundGate(int threads) : _threads(threads) {}

  void wait()
  {
    const int round = _round.load(std::memory_order_acquire);
    if (_arrived.fetch_add(1, std::memory_order_acq_rel) + 1 == _threads)
    {
      _arrived.store(0, std::memory_order_relaxed);
      _round.store(round + 1, std::memory_order_release);
      _round.notify_all();
      return;
    }
    // Spinning lets the threads leave together; sleeping after that keeps the
    // rounds short on a busy machine.
    for (int spins = 0; spins < 2'000; ++spins)
    {
      if (_round.load(std::memory_order_acquire) != round)
      {
        return;
      }
    }
    _round.wait(round, std::memory_order_acquire);
  }

 private:
  const int _threads;
  std::atomic<int> _arrived{0};
  std::atomic<int> _round{0};
};

size_t bytesToBuild(const std::vector<SymbolId>& syms, const SymbolRegistry& registry)
{
  std::vector<SymbolId> arg = syms;
  const size_t before = g_bytesRequested.load();
  auto strategy = std::make_unique<ProbeStrategy>(std::move(arg), registry);
  return g_bytesRequested.load() - before;
}

}  // namespace

// ---------------------------------------------------------------- memory

TEST(StrategySymbolContextMemory, AStrategyOnOneSymbolStaysUnder64KB)
{
  auto registry = registryOf(300);
  for (SymbolId sym : {1u, 255u, 256u, 300u})
  {
    const size_t bytes = bytesToBuild({sym}, *registry);
    EXPECT_GE(bytes, sizeof(SymbolContext)) << "the counter missed the context of symbol " << sym;
    EXPECT_LT(bytes, size_t{64} * 1024) << "symbol " << sym;
    // The slot table, one context, and little else.
    EXPECT_LT(bytes, size_t{256} * 64 + sizeof(SymbolContext) + 4096) << "symbol " << sym;
  }
}

TEST(StrategySymbolContextMemory, EachFurtherSymbolAddsAboutOneContext)
{
  constexpr SymbolId kExtra = 40;
  auto registry = registryOf(400);
  const size_t one = bytesToBuild({1}, *registry);

  for (SymbolId first : {2u, 256u})
  {
    std::vector<SymbolId> syms = idRange(first, kExtra);
    syms.insert(syms.begin(), 1);
    const size_t perSymbol = (bytesToBuild(syms, *registry) - one) / kExtra;
    EXPECT_GE(perSymbol, sizeof(SymbolContext)) << "ids from " << first;
    EXPECT_LT(perSymbol, sizeof(SymbolContext) * 3 / 2) << "ids from " << first;
  }
}

TEST(StrategySymbolContextMemory, ASymbolListedTwiceIsPaidForOnce)
{
  auto registry = registryOf(300);
  for (SymbolId sym : {1u, 300u})
  {
    EXPECT_LT(bytesToBuild({sym, sym}, *registry),
              bytesToBuild({sym}, *registry) + sizeof(SymbolContext) / 2)
        << "symbol " << sym;
  }
}

TEST(StrategySymbolContextMemory, AnUnsubscribedSymbolIsPaidForOnFirstUseOnly)
{
  auto registry = registryOf(1);
  ProbeStrategy strategy({1}, *registry);
  for (SymbolId sym : {7u, 255u, 256u, 5000u})
  {
    const size_t before = g_bytesRequested.load();
    strategy.ctx(sym).lastUpdateNs = 1;
    const size_t first = g_bytesRequested.load() - before;
    strategy.ctx(sym).lastUpdateNs = 2;
    (void)strategy.constCtx(sym);
    const size_t again = g_bytesRequested.load() - before - first;

    EXPECT_GE(first, sizeof(SymbolContext)) << "symbol " << sym;
    EXPECT_LT(first, sizeof(SymbolContext) * 3 / 2) << "symbol " << sym;
    EXPECT_EQ(again, 0u) << "symbol " << sym;
  }
}

TEST(StrategySymbolContextMemory, TheFirstEventOfASubscribedSymbolAllocatesNothing)
{
  auto registry = registryOf(300);
  ProbeStrategy strategy({1, 255, 256, 300}, *registry);
  for (SymbolId sym : {1u, 255u, 256u, 300u})
  {
    const size_t before = g_bytesRequested.load();
    sendTrade(strategy, sym, px(100.0));
    EXPECT_EQ(g_bytesRequested.load() - before, 0u) << "symbol " << sym;
  }
  EXPECT_EQ(strategy.hookCalls, 4);
}

// ----------------------------------------------------------- destruction

TEST(StrategySymbolContexts, DestructionReleasesEveryContext)
{
  auto registry = registryOf(300);
  // The first read of a symbol from 256 up that has no position makes the flat
  // state every such read returns. It is made once and kept, and holds a
  // std::deque, which allocates when it is empty in libstdc++ and MSVC.
  (void)PositionTracker{1}.positionSnapshot(kMaxId);

  const long long before = g_liveBlocks.load();
  {
    PositionTracker positions{1};
    ProbeStrategy strategy({1, 2, 255, 256, 257, 300}, *registry);
    strategy.setPositionManager(&positions);
    for (SymbolId sym : {1u, 255u, 256u, 300u})
    {
      sendOneOfEach(strategy, sym, px(100.0), px(101.0));
      sendFill(strategy, positions, sym, Side::BUY, qty(1.0), px(100.0));
    }
    for (SymbolId sym : {0u, 3u, 254u, 258u, 1000u, kMaxId})
    {
      strategy.ctx(sym).lastUpdateNs = 1;
    }
    EXPECT_GT(g_liveBlocks.load(), before);
  }
  EXPECT_EQ(g_liveBlocks.load(), before);
}

TEST(StrategySymbolContexts, AConstructorThatThrowsReleasesTheContextsItMade)
{
  const auto blocksLeftBy = [](const auto& fails)
  {
    const long long before = g_liveBlocks.load();
    EXPECT_THROW(fails(), std::invalid_argument);
    return g_liveBlocks.load() - before;
  };
  // libc++ on Linux frees the text of an exception past the operator delete
  // above, so the exception itself can count as one block left.
  const long long ofTheText = blocksLeftBy(
      []
      { throw std::invalid_argument("Symbol 9999 not found in registry"); });

  auto registry = registryOf(300);
  EXPECT_EQ(blocksLeftBy([&]
                         { ProbeStrategy({1, 300, 301}, *registry); }),
            ofTheText);
  EXPECT_EQ(blocksLeftBy([&]
                         { ProbeStrategy({1, 300, 2, 9999}, *registry); }),
            ofTheText);
}

// ------------------------------------------------- references and identity

TEST(StrategySymbolContexts, AReferenceStaysGoodWhileOtherContextsAppear)
{
  auto registry = registryOf(300);
  ProbeStrategy strategy({1, 255, 256, 300}, *registry);

  // Subscribed and not, below 256 and above.
  const std::vector<SymbolId> held = {1, 255, 256, 300, 2, 200, 257, 4000};
  std::vector<SymbolContext*> refs;
  for (SymbolId sym : held)
  {
    refs.push_back(&strategy.ctx(sym));
    refs.back()->lastUpdateNs = 10'000 + static_cast<int64_t>(sym);
  }

  for (SymbolId sym = 0; sym < 1000; ++sym)
  {
    if (std::find(held.begin(), held.end(), sym) == held.end())
    {
      strategy.ctx(sym).lastUpdateNs = -1;
    }
  }

  for (size_t i = 0; i < held.size(); ++i)
  {
    EXPECT_EQ(&strategy.ctx(held[i]), refs[i]) << "symbol " << held[i];
    EXPECT_EQ(refs[i]->lastUpdateNs, 10'000 + static_cast<int64_t>(held[i]))
        << "symbol " << held[i];
  }

  // The events write to the same objects.
  for (SymbolId sym : {1u, 255u, 256u, 300u})
  {
    sendTrade(strategy, sym, Price::fromRaw(1'000'000 + sym));
  }
  for (size_t i = 0; i < 4; ++i)
  {
    EXPECT_EQ(refs[i]->lastTradePrice.raw(), 1'000'000 + static_cast<int64_t>(held[i]));
  }
}

TEST(StrategySymbolContexts, AnUnsubscribedSymbolStartsWithADefaultContext)
{
  auto registry = std::make_unique<SymbolRegistry>();
  for (int i = 1; i <= 300; ++i)
  {
    SymbolInfo info;
    info.exchange = "TEST";
    info.symbol = "SYM" + std::to_string(i);
    info.tickSize = px(0.5);
    registry->registerSymbol(info);
  }
  ProbeStrategy strategy({1, 300}, *registry);
  ASSERT_EQ(strategy.ctx(1).book.tickSize().raw(), px(0.5).raw());

  // The registry knows some of these with another tick; the context of a
  // symbol the strategy is not subscribed to does not take it.
  for (SymbolId sym : {0u, 2u, 255u, 256u, 299u, 301u, 100'000u, kMaxId})
  {
    expectUntouched(strategy.ctx(sym), sym);
  }
  // The const form may be the first to name a symbol.
  for (SymbolId sym : {3u, 257u})
  {
    expectUntouched(strategy.constCtx(sym), sym);
  }
}

TEST(StrategySymbolContexts, EachUnsubscribedSymbolKeepsItsOwnWrites)
{
  auto registry = registryOf(1);
  ProbeStrategy strategy({1}, *registry);
  std::vector<SymbolId> ids = idRange(2, 400);
  ids.insert(ids.end(), {100'000u, kMaxId});

  std::set<const SymbolContext*> objects;
  for (SymbolId sym : ids)
  {
    SymbolContext& c = strategy.ctx(sym);
    c.position = Quantity::fromRaw(static_cast<int64_t>(sym));
    c.lastTradePrice = Price::fromRaw(2 * static_cast<int64_t>(sym));
    objects.insert(&c);
  }
  EXPECT_EQ(objects.size(), ids.size());

  for (SymbolId sym : ids)
  {
    const SymbolContext& c = strategy.constCtx(sym);
    ASSERT_EQ(&c, &strategy.ctx(sym)) << "symbol " << sym;
    ASSERT_EQ(c.position.raw(), static_cast<int64_t>(sym));
    ASSERT_EQ(c.lastTradePrice.raw(), 2 * static_cast<int64_t>(sym));
  }
}

TEST(StrategySymbolContexts, ConstAccessThatComesFirstNamesTheSameObject)
{
  auto registry = registryOf(1);
  ProbeStrategy strategy({1}, *registry);
  for (SymbolId sym : {1u, 9u, 255u, 256u, 4000u})
  {
    const SymbolContext& seen = strategy.constCtx(sym);
    strategy.ctx(sym).lastUpdateNs = 77;
    EXPECT_EQ(&seen, &strategy.ctx(sym)) << "symbol " << sym;
    EXPECT_EQ(seen.lastUpdateNs, 77) << "symbol " << sym;
  }
}

TEST(StrategySymbolContexts, CtxWithoutASymbolIsTheFirstSubscribedOne)
{
  auto registry = registryOf(300);
  for (const auto& syms : {std::vector<SymbolId>{2, 1, 300}, std::vector<SymbolId>{300, 1, 2}})
  {
    ProbeStrategy strategy(syms, *registry);
    EXPECT_EQ(&strategy.ctx(), &strategy.ctx(syms[0]));
    EXPECT_EQ(&strategy.constCtx(), &strategy.ctx(syms[0]));
    EXPECT_EQ(strategy.ctx().symbolId, syms[0]);
  }
}

TEST(StrategySymbolContexts, EventsForAnUnsubscribedSymbolLeaveItsContextAlone)
{
  auto registry = registryOf(300);
  PositionTracker positions{1};
  ProbeStrategy strategy({1, 300}, *registry);
  strategy.setPositionManager(&positions);

  for (SymbolId sym : {2u, 299u})
  {
    strategy.ctx(sym).barsInPosition = 5;
    ASSERT_EQ(registry->applyVenueTick(sym, px(0.5)).outcome, VenueTickOutcome::Applied);
    sendOneOfEach(strategy, sym, px(100.0), px(101.0));
    sendFill(strategy, positions, sym, Side::BUY, qty(1.0), px(100.0));

    EXPECT_EQ(strategy.ctx(sym).barsInPosition, 5u) << "symbol " << sym;
    strategy.ctx(sym).barsInPosition = 0;
    expectUntouched(strategy.ctx(sym), sym);
    EXPECT_FALSE(strategy.lastClosedBar(sym, BarType::Time, 60).has_value()) << "symbol " << sym;
  }
  EXPECT_EQ(strategy.hookCalls, 0);
}

// --------------------------------------------------------------- threads

namespace
{

constexpr int kThreads = 4;
constexpr SymbolId kFirstNew = 100;
constexpr int kRounds = 150;

// Every hook names the symbol given by the trade's price, which nobody has
// used before that round.
class FirstUseStrategy : public Strategy
{
 public:
  explicit FirstUseStrategy(const SymbolRegistry& registry)
      : Strategy(1, idRange(1, kThreads), registry)
  {
  }

  std::array<std::array<const SymbolContext*, kRounds>, kThreads> seen{};
  std::atomic<bool> unfinished{false};

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    const auto round = static_cast<size_t>(ev.trade.price.raw());
    const SymbolContext& fresh = ctx(kFirstNew + static_cast<SymbolId>(round));
    // Read here, not after the threads are joined: under ThreadSanitizer this
    // is what checks that the context was published to the thread that finds it.
    if (fresh.book.tickSize().raw() != px(0.01).raw())
    {
      unfinished.store(true);
    }
    seen[c.symbolId - 1][round] = &fresh;
  }
};

std::unique_ptr<FirstUseStrategy> raceOnFirstUse(const SymbolRegistry& registry)
{
  auto strategy = std::make_unique<FirstUseStrategy>(registry);
  RoundGate gate(kThreads);
  std::vector<std::thread> threads;
  for (SymbolId sym = 1; sym <= kThreads; ++sym)
  {
    threads.emplace_back(
        [&, sym]
        {
          for (int round = 0; round < kRounds; ++round)
          {
            gate.wait();
            sendTrade(*strategy, sym, Price::fromRaw(round));
          }
        });
  }
  for (auto& t : threads)
  {
    t.join();
  }
  return strategy;
}

}  // namespace

TEST(StrategySymbolContexts, FirstUseFromManyThreadsGivesThemOneContext)
{
  static_assert(kFirstNew + kRounds <= 256);
  auto registry = registryOf(kThreads);
  // Whether two threads meet in one round is up to the scheduler, so there are
  // many rounds.
  for (int run = 0; run < 20; ++run)
  {
    auto strategy = raceOnFirstUse(*registry);
    ASSERT_FALSE(strategy->unfinished.load());
    std::set<const SymbolContext*> objects;
    for (int round = 0; round < kRounds; ++round)
    {
      const SymbolContext* c = strategy->seen[0][round];
      ASSERT_NE(c, nullptr);
      expectUntouched(*c, kFirstNew + round);
      for (int t = 1; t < kThreads; ++t)
      {
        ASSERT_EQ(strategy->seen[t][round], c) << "thread " << t << ", round " << round;
      }
      objects.insert(c);
    }
    ASSERT_EQ(objects.size(), static_cast<size_t>(kRounds));
  }
}

TEST(StrategySymbolContexts, FirstUseFromManyThreadsLeavesNothingBehind)
{
  auto registry = registryOf(kThreads);
  // The first run pays for whatever the runtime allocates once.
  raceOnFirstUse(*registry);
  const long long before = g_liveBlocks.load();
  raceOnFirstUse(*registry);
  EXPECT_EQ(g_liveBlocks.load(), before);
}

namespace
{

// Symbols from 256 up share one lock, so their hooks may share plain state.
class HighIdStrategy : public Strategy
{
 public:
  HighIdStrategy(std::vector<SymbolId> syms, const SymbolRegistry& registry)
      : Strategy(1, std::move(syms), registry)
  {
  }

  using Strategy::ctx;

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    SymbolContext& other = ctx(1000 + static_cast<SymbolId>(ev.trade.price.raw()));
    ++other.lastUpdateNs;
    ++c.barsInPosition;
  }
};

}  // namespace

TEST(StrategySymbolContexts, HooksOfHighIdsMayCreateHighContextsFromDifferentThreads)
{
  constexpr int kHighThreads = 4;
  constexpr int kNew = 300;
  auto registry = registryOf(300);
  HighIdStrategy strategy(idRange(256, kHighThreads), *registry);

  std::vector<std::thread> threads;
  for (SymbolId sym : idRange(256, kHighThreads))
  {
    threads.emplace_back(
        [&, sym]
        {
          for (int i = 0; i < kNew; ++i)
          {
            sendTrade(strategy, sym, Price::fromRaw(i));
          }
        });
  }
  for (auto& t : threads)
  {
    t.join();
  }

  for (int i = 0; i < kNew; ++i)
  {
    ASSERT_EQ(strategy.ctx(1000 + i).lastUpdateNs, kHighThreads) << "symbol " << 1000 + i;
  }
  for (SymbolId sym : idRange(256, kHighThreads))
  {
    EXPECT_EQ(strategy.ctx(sym).barsInPosition, static_cast<uint32_t>(kNew)) << "symbol " << sym;
  }
}

namespace
{

// What every hook of a symbol must find in its context, counted in plain
// integers: the symbol's lock is what orders them.
class LedgerStrategy : public Strategy
{
 public:
  LedgerStrategy(std::vector<SymbolId> syms, const SymbolRegistry& registry)
      : Strategy(1, std::move(syms), registry)
  {
  }

  struct Tally
  {
    int trades{0};
    int books{0};
    int bars{0};
    int wrong{0};
  };
  std::array<Tally, 301> tally{};

  using Strategy::ctx;

  static Price bidOf(SymbolId sym) { return px(10.0 * sym); }
  static Price askOf(SymbolId sym) { return px(10.0 * sym + 1.0); }

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    ++tally[ev.trade.symbol].trades;
    check(c, ev.trade.symbol, c.lastTradePrice == ev.trade.price);
  }
  void onSymbolBook(SymbolContext& c, const BookUpdateEvent& ev) override
  {
    const SymbolId sym = ev.update.symbol;
    ++tally[sym].books;
    check(c, sym, c.book.bestBid() == bidOf(sym) && c.book.bestAsk() == askOf(sym));
  }
  void onSymbolBar(SymbolContext& c, const BarEvent& ev) override
  {
    Tally& t = tally[ev.symbol];
    ++t.bars;
    check(c, ev.symbol, c.barsInPosition == static_cast<uint32_t>(t.bars));
  }

 private:
  void check(SymbolContext& c, SymbolId sym, bool ok)
  {
    if (!ok || c.symbolId != sym || &c != &ctx(sym) || c.position != qty(sym))
    {
      ++tally[sym].wrong;
    }
  }
};

}  // namespace

TEST(StrategySymbolContexts, EventsOfDifferentSymbolsOnDifferentThreadsDoNotMix)
{
  constexpr int kEvents = 2000;
  const std::vector<SymbolId> syms = {1, 2, 254, 255, 256, 257, 300};
  auto registry = registryOf(300);
  PositionTracker positions{1};
  LedgerStrategy strategy(syms, *registry);
  strategy.setPositionManager(&positions);
  for (SymbolId sym : syms)
  {
    sendFill(strategy, positions, sym, Side::BUY, qty(sym), px(sym));
  }

  std::vector<std::thread> threads;
  for (SymbolId sym : syms)
  {
    threads.emplace_back(
        [&, sym]
        {
          for (int i = 0; i < kEvents; ++i)
          {
            const Price price = Price::fromRaw(1'000'000LL * sym + i);
            sendTrade(strategy, sym, price);
            sendDepth(strategy, sym, LedgerStrategy::bidOf(sym), LedgerStrategy::askOf(sym));
            sendBar(strategy, sym, price);
          }
        });
  }
  for (auto& t : threads)
  {
    t.join();
  }

  for (SymbolId sym : syms)
  {
    SCOPED_TRACE("symbol " + std::to_string(sym));
    const auto& t = strategy.tally[sym];
    EXPECT_EQ(t.trades, kEvents);
    EXPECT_EQ(t.books, kEvents);
    EXPECT_EQ(t.bars, kEvents);
    EXPECT_EQ(t.wrong, 0);
    const SymbolContext& c = strategy.ctx(sym);
    EXPECT_EQ(c.barsInPosition, static_cast<uint32_t>(kEvents));
    ASSERT_TRUE(c.entryPrice.has_value());
    EXPECT_EQ(c.entryPrice->raw(), px(sym).raw());
  }
}

namespace
{

// The hook of symbol 1 looks up symbol 300, whose context exists since the
// constructor. The hook of symbol 300 names a new id from 1000 up each time.
class HighLookupStrategy : public Strategy
{
 public:
  explicit HighLookupStrategy(const SymbolRegistry& registry)
      : Strategy(1, std::vector<SymbolId>{1, 300}, registry), expected(&ctx(300))
  {
  }

  using Strategy::ctx;
  const SymbolContext* const expected;
  std::atomic<bool> wrong{false};

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    if (c.symbolId == 300)
    {
      ctx(1000 + static_cast<SymbolId>(ev.trade.price.raw())).lastUpdateNs = 1;
    }
    else if (&ctx(300) != expected)
    {
      wrong.store(true);
    }
  }
};

}  // namespace

TEST(StrategySymbolContexts, AHookFindsASubscribedHighContextWhileAnotherThreadAddsMore)
{
  auto registry = registryOf(300);
  HighLookupStrategy strategy(*registry);
  std::vector<std::thread> threads;
  for (SymbolId sym : {1u, 300u})
  {
    threads.emplace_back(
        [&, sym]
        {
          for (int i = 0; i < 3000 && !strategy.wrong.load(); ++i)
          {
            sendTrade(strategy, sym, Price::fromRaw(i));
          }
        });
  }
  for (auto& t : threads)
  {
    t.join();
  }

  EXPECT_FALSE(strategy.wrong.load()) << "ctx(300) named another object inside a hook";
  EXPECT_EQ(&strategy.ctx(300), strategy.expected);
}

namespace
{

constexpr int kNewRounds = 400;
constexpr SymbolId kSharedNew = 10'000;
constexpr SymbolId kOwnNew = 20'000;
constexpr int kOwnPerRound = 3;

// The hooks of symbols 1 and 2 hold different locks. In each round both name
// one new id in common and a few of their own.
class LowHooksStrategy : public Strategy
{
 public:
  explicit LowHooksStrategy(const SymbolRegistry& registry)
      : Strategy(1, std::vector<SymbolId>{1, 2, 300}, registry)
  {
  }

  using Strategy::ctx;

  static SymbolId sharedId(int round) { return kSharedNew + round; }
  static SymbolId ownId(int thread, int round, int i)
  {
    return kOwnNew + 2 * (kOwnPerRound * round + i) + thread;
  }

  struct Named
  {
    std::array<SymbolContext*, kNewRounds> shared{};
    std::array<std::array<SymbolContext*, kOwnPerRound>, kNewRounds> own{};
  };
  std::array<Named, 2> named{};

 protected:
  void onSymbolTrade(SymbolContext& c, const TradeEvent& ev) override
  {
    const int thread = static_cast<int>(c.symbolId) - 1;
    const int round = static_cast<int>(ev.trade.price.raw());
    SymbolContext& both = ctx(sharedId(round));
    named[thread].shared[round] = &both;
    // Each thread writes a field of its own.
    (thread == 0 ? both.lastUpdateNs : both.lastTouchNs) = round + 1;
    for (int i = 0; i < kOwnPerRound; ++i)
    {
      const SymbolId id = ownId(thread, round, i);
      SymbolContext& mine = ctx(id);
      named[thread].own[round][i] = &mine;
      mine.lastUpdateNs = id;
    }
  }
};

}  // namespace

TEST(StrategySymbolContexts, HooksOfLowIdsMayNameNewHighIdsAtOnce)
{
  auto registry = registryOf(300);
  LowHooksStrategy strategy(*registry);

  // Subscribed or not, taken before the threads start.
  const std::vector<SymbolId> earlier = {1, 200, 300, 301, 5000};
  std::vector<SymbolContext*> refs;
  for (SymbolId sym : earlier)
  {
    refs.push_back(&strategy.ctx(sym));
    refs.back()->lastTouchNs = 7'000 + static_cast<int64_t>(sym);
  }

  RoundGate gate(2);
  std::vector<std::thread> threads;
  for (SymbolId sym : {1u, 2u})
  {
    threads.emplace_back(
        [&, sym]
        {
          for (int round = 0; round < kNewRounds; ++round)
          {
            gate.wait();
            sendTrade(strategy, sym, Price::fromRaw(round));
          }
        });
  }
  for (auto& t : threads)
  {
    t.join();
  }

  std::set<const SymbolContext*> objects;
  for (int round = 0; round < kNewRounds; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    SymbolContext& both = strategy.ctx(LowHooksStrategy::sharedId(round));
    objects.insert(&both);
    ASSERT_EQ(strategy.named[0].shared[round], &both);
    ASSERT_EQ(strategy.named[1].shared[round], &both);
    ASSERT_EQ(both.lastUpdateNs, round + 1);
    ASSERT_EQ(both.lastTouchNs, round + 1);
    for (int thread = 0; thread < 2; ++thread)
    {
      for (int i = 0; i < kOwnPerRound; ++i)
      {
        const SymbolId id = LowHooksStrategy::ownId(thread, round, i);
        SymbolContext& own = strategy.ctx(id);
        objects.insert(&own);
        ASSERT_EQ(strategy.named[thread].own[round][i], &own) << "symbol " << id;
        ASSERT_EQ(own.lastUpdateNs, static_cast<int64_t>(id));
      }
    }
  }
  EXPECT_EQ(objects.size(), static_cast<size_t>(kNewRounds * (1 + 2 * kOwnPerRound)));

  for (size_t i = 0; i < earlier.size(); ++i)
  {
    EXPECT_EQ(&strategy.ctx(earlier[i]), refs[i]) << "symbol " << earlier[i];
    EXPECT_EQ(refs[i]->lastTouchNs, 7'000 + static_cast<int64_t>(earlier[i]));
  }
}

// One thread is held inside an allocation its hook makes for new high ids.
// The subscribed high symbols still get their events. If they had to wait for
// that thread, this would hang.
TEST(StrategySymbolContexts, SubscribedHighSymbolsDoNotWaitForAnotherThreadsFirstUse)
{
  auto registry = registryOf(300);
  ProbeStrategy strategy({1, 256, 300}, *registry);
  strategy.tradeHook = [&](SymbolContext& c, const TradeEvent&)
  {
    if (c.symbolId == 1)
    {
      g_threadToHold.store(std::this_thread::get_id(), std::memory_order_relaxed);
      // Enough of them that some allocation is certain.
      for (SymbolId sym = 1000; sym < 1040; ++sym)
      {
        strategy.ctx(sym).lastUpdateNs = sym;
      }
      g_threadToHold.store(std::thread::id{}, std::memory_order_relaxed);
    }
  };
  g_held.store(false);
  g_letGo.store(false);
  std::atomic<bool> finished{false};
  std::thread other(
      [&]
      {
        sendTrade(strategy, 1, px(1.0));
        finished.store(true, std::memory_order_release);
      });
  while (!g_held.load(std::memory_order_acquire) && !finished.load(std::memory_order_acquire))
  {
    std::this_thread::yield();
  }
  EXPECT_FALSE(finished.load()) << "naming new symbols allocated nothing";

  for (SymbolId sym : {256u, 300u})
  {
    sendDepth(strategy, sym, px(100.0), px(101.0));
    sendBar(strategy, sym, px(100.0 + sym));
    EXPECT_EQ(strategy.ctx(sym).lastTradePrice.raw(), px(100.0 + sym).raw()) << "symbol " << sym;
  }
  g_letGo.store(true, std::memory_order_release);
  other.join();
  for (SymbolId sym = 1000; sym < 1040; ++sym)
  {
    EXPECT_EQ(strategy.ctx(sym).lastUpdateNs, static_cast<int64_t>(sym));
  }
}

// ----------------------------------------------------------- venue ticks

TEST(StrategySymbolContexts, AVenueTickAppliedLaterReachesItsOwnSymbolsBook)
{
  auto registry = registryOf(300);
  const std::vector<std::pair<SymbolId, double>> ticks = {
      {2, 0.5}, {255, 0.25}, {256, 0.1}, {300, 0.05}};
  ProbeStrategy strategy({1, 2, 255, 256, 299, 300}, *registry);
  for (const auto& [sym, tick] : ticks)
  {
    ASSERT_EQ(registry->applyVenueTick(sym, px(tick)).outcome, VenueTickOutcome::Applied);
  }

  // One symbol's event does not use up the tick of another.
  for (const auto& [sym, tick] : ticks)
  {
    EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.01).raw()) << "symbol " << sym;
    sendTrade(strategy, sym, px(100.0));
    EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(tick).raw()) << "symbol " << sym;
  }
  for (SymbolId sym : {1u, 299u})
  {
    sendTrade(strategy, sym, px(100.0));
    EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.01).raw()) << "symbol " << sym;
  }
}

TEST(StrategySymbolContexts, EveryKindOfEventBringsTheVenueTickToTheBook)
{
  const std::vector<std::pair<const char*, std::function<void(Strategy&, SymbolId)>>> kinds = {
      {"trade", [](Strategy& s, SymbolId sym)
       { sendTrade(s, sym, px(100.0)); }},
      {"depth", [](Strategy& s, SymbolId sym)
       { sendDepth(s, sym, px(100.0), px(101.0)); }},
      {"touch", [](Strategy& s, SymbolId sym)
       { sendTouch(s, sym, px(100.0), px(101.0)); }},
      {"bar", [](Strategy& s, SymbolId sym)
       { sendBar(s, sym, px(100.0)); }},
      {"order", [](Strategy& s, SymbolId sym)
       { sendCancel(s, sym); }}};
  for (const auto& [name, send] : kinds)
  {
    auto registry = registryOf(300);
    ProbeStrategy strategy({1, 300}, *registry);
    for (SymbolId sym : {1u, 300u})
    {
      registry->applyVenueTick(sym, px(0.5));
      send(strategy, sym);
      EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.5).raw())
          << name << ", symbol " << sym;
    }
  }
}

TEST(StrategySymbolContexts, TheBookKeepsItsLevelsOnceTheVenueTickIsIn)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> syms = {1, 255, 256, 300};
  ProbeStrategy strategy(syms, *registry);
  for (SymbolId sym : syms)
  {
    registry->applyVenueTick(sym, px(0.5));
    sendDepth(strategy, sym, px(100.0 + sym), px(101.0 + sym));
  }

  for (SymbolId sym : syms)
  {
    sendTrade(strategy, sym, px(100.0));
    sendTouch(strategy, sym, px(100.0), px(101.0));
    sendBar(strategy, sym, px(100.0));
    sendCancel(strategy, sym);
  }
  // A tick for one symbol makes the others look again, and keep their books.
  registry->applyVenueTick(2, px(0.25));
  for (SymbolId sym : syms)
  {
    sendTrade(strategy, sym, px(100.0));
  }

  for (SymbolId sym : syms)
  {
    const auto& book = strategy.ctx(sym).book;
    EXPECT_EQ(book.tickSize().raw(), px(0.5).raw()) << "symbol " << sym;
    ASSERT_TRUE(book.bestBid().has_value()) << "symbol " << sym;
    EXPECT_EQ(book.bestBid()->raw(), px(100.0 + sym).raw()) << "symbol " << sym;
    EXPECT_EQ(book.bestAsk()->raw(), px(101.0 + sym).raw()) << "symbol " << sym;
  }
}

// A strategy may put a book of its own into the context. An applied tick
// replaces the book on one event only, so the strategy's book stays.
TEST(StrategySymbolContexts, AVenueTickIsAppliedToTheBookOnce)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> syms = {1, 255, 256, 300};
  registry->applyVenueTick(255, px(0.5));
  registry->applyVenueTick(256, px(0.5));
  ProbeStrategy strategy(syms, *registry);
  // The constructor has already read the ticks applied before it.
  for (SymbolId sym : {255u, 256u})
  {
    ASSERT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.5).raw());
    strategy.ctx(sym).book = Book(px(0.02));
    sendTrade(strategy, sym, px(100.0));
    EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.02).raw()) << "symbol " << sym;
  }

  registry->applyVenueTick(1, px(0.5));
  registry->applyVenueTick(300, px(0.5));
  for (SymbolId sym : {1u, 300u})
  {
    sendTrade(strategy, sym, px(100.0));
    ASSERT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.5).raw());
    strategy.ctx(sym).book = Book(px(0.02));
  }
  for (SymbolId sym : {1u, 300u})
  {
    sendOneOfEach(strategy, sym, px(100.0), px(101.0));
    EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.02).raw()) << "symbol " << sym;
  }
}

// -------------------------------------------------------- position facts

TEST(StrategySymbolContexts, EntryPriceAndBarsInPositionAreKeptPerSymbol)
{
  const std::vector<SymbolId> syms = {1, 2, 255, 256, 257, 300};
  auto registry = registryOf(300);
  PositionTracker positions{1};
  ProbeStrategy strategy(syms, *registry);
  strategy.setPositionManager(&positions);

  // Each symbol has its own price level and its own number of bars, and every
  // second one is short where the others are long.
  auto base = [](size_t i)
  { return 1000.0 * static_cast<double>(i + 1); };
  auto fillAll = [&](bool adds, double size, double offset)
  {
    for (size_t i = 0; i < syms.size(); ++i)
    {
      const Side side = (i % 2 == 0) == adds ? Side::BUY : Side::SELL;
      sendFill(strategy, positions, syms[i], side, qty(size), px(base(i) + offset));
    }
  };
  auto barsAll = [&]
  {
    for (size_t i = 0; i < syms.size(); ++i)
    {
      for (size_t n = 0; n <= i; ++n)
      {
        sendBar(strategy, syms[i], px(base(i)));
      }
    }
  };
  // `size` is the position of the symbols that start long.
  auto expectAll = [&](const char* when, double size, double entryOffset, uint32_t barRounds)
  {
    for (size_t i = 0; i < syms.size(); ++i)
    {
      SCOPED_TRACE(std::string(when) + ", symbol " + std::to_string(syms[i]));
      const SymbolContext& c = strategy.ctx(syms[i]);
      EXPECT_EQ(c.position.raw(), qty(i % 2 == 0 ? size : -size).raw());
      EXPECT_EQ(c.barsInPosition, barRounds * static_cast<uint32_t>(i + 1));
      if (size == 0.0)
      {
        EXPECT_FALSE(c.entryPrice.has_value());
        continue;
      }
      ASSERT_TRUE(c.entryPrice.has_value());
      EXPECT_EQ(c.entryPrice->raw(), px(base(i) + entryOffset).raw());
    }
  };

  barsAll();
  expectAll("flat", 0.0, 0.0, 0);

  fillAll(true, 1.0, 20.0);
  expectAll("open", 1.0, 20.0, 0);
  barsAll();
  expectAll("open, after bars", 1.0, 20.0, 1);

  fillAll(true, 1.0, 40.0);
  barsAll();
  expectAll("add", 2.0, 30.0, 2);

  // The tracker's FIFO cost basis moves to 40 here; the entry price does not.
  fillAll(false, 1.0, 60.0);
  barsAll();
  expectAll("partial close", 1.0, 30.0, 3);

  fillAll(false, 3.0, 80.0);
  expectAll("flip", -2.0, 80.0, 0);
  barsAll();
  expectAll("flip, after bars", -2.0, 80.0, 1);

  fillAll(true, 2.0, 90.0);
  barsAll();
  expectAll("close", 0.0, 0.0, 0);
}

// --------------------------------------------------------- symbol lists

TEST(StrategySymbolContexts, ASymbolListedTwiceHasOneContextAndOneHookCallPerEvent)
{
  auto registry = registryOf(300);
  PositionTracker positions{1};
  const std::vector<SymbolId> syms = {2, 300, 2, 1, 300};
  ProbeStrategy strategy(syms, *registry);
  strategy.setPositionManager(&positions);

  EXPECT_EQ(strategy.symbols(), syms);
  const auto infos = strategy.symbolInfos();
  ASSERT_EQ(infos.size(), syms.size());
  for (size_t i = 0; i < syms.size(); ++i)
  {
    EXPECT_EQ(infos[i].id, syms[i]);
  }

  for (SymbolId sym : {2u, 300u})
  {
    SCOPED_TRACE("symbol " + std::to_string(sym));
    registry->applyVenueTick(sym, px(0.5));
    strategy.hookCalls = 0;
    sendTrade(strategy, sym, px(100.0 + sym));
    sendFill(strategy, positions, sym, Side::BUY, qty(1.0), px(50.0));
    sendBar(strategy, sym, px(100.0 + sym));
    EXPECT_EQ(strategy.hookCalls, 3);

    const SymbolContext& c = strategy.ctx(sym);
    EXPECT_EQ(c.symbolId, sym);
    EXPECT_EQ(c.lastTradePrice.raw(), px(100.0 + sym).raw());
    EXPECT_EQ(c.book.tickSize().raw(), px(0.5).raw());
    EXPECT_EQ(c.barsInPosition, 1u);
  }
}

TEST(StrategySymbolContexts, HundredsOfSymbolsEachKeepTheirOwnState)
{
  constexpr SymbolId kCount = 600;
  auto tickOf = [](SymbolId sym)
  { return Price::fromRaw(1'000'000LL * (sym + 1)); };

  SymbolRegistry registry;
  for (SymbolId id = 1; id <= kCount; ++id)
  {
    SymbolInfo info;
    info.exchange = "TEST";
    info.symbol = "SYM" + std::to_string(id);
    info.tickSize = tickOf(id);
    ASSERT_EQ(registry.registerSymbol(info), id);
  }
  // Last to first, so the ids from 256 up get their contexts before the rest.
  std::vector<SymbolId> syms = idRange(1, kCount);
  std::reverse(syms.begin(), syms.end());
  ProbeStrategy strategy(syms, registry);

  for (SymbolId sym : syms)
  {
    const Price tick = tickOf(sym);
    sendTrade(strategy, sym, Price::fromRaw(sym));
    sendDepth(strategy, sym, Price::fromRaw(tick.raw() * 1000), Price::fromRaw(tick.raw() * 1002));
  }

  std::set<const SymbolContext*> objects;
  for (SymbolId sym : syms)
  {
    SCOPED_TRACE("symbol " + std::to_string(sym));
    const SymbolContext& c = strategy.ctx(sym);
    objects.insert(&c);
    ASSERT_EQ(c.symbolId, sym);
    ASSERT_EQ(c.book.tickSize().raw(), tickOf(sym).raw());
    ASSERT_EQ(c.lastTradePrice.raw(), static_cast<int64_t>(sym));
    ASSERT_TRUE(c.mid().has_value());
    ASSERT_EQ(c.mid()->raw(), tickOf(sym).raw() * 1001);
  }
  EXPECT_EQ(objects.size(), syms.size());
  EXPECT_EQ(&strategy.ctx(), &strategy.ctx(kCount));
}

// ------------------------------------------------------------- re-entry

namespace
{

// The symbol whose hook sends an event, and the symbol of that event.
const std::vector<std::pair<SymbolId, SymbolId>> kReentryPairs = {
    {1, 1}, {1, 255}, {1, 300}, {300, 1}, {256, 256}, {256, 300}};

// The locks taken inside a hook must all be free after it: another thread
// can get through. If one is not, this hangs.
void tradeFromAnotherThread(Strategy& s, SymbolId a, SymbolId b)
{
  std::thread other(
      [&]
      {
        sendTrade(s, a, px(7.0));
        sendTrade(s, b, px(7.0));
      });
  other.join();
}

}  // namespace

TEST(StrategySymbolContexts, AnEventSentFromAHookUpdatesItsOwnSymbolOnly)
{
  auto registry = registryOf(300);
  for (const auto& [outer, inner] : kReentryPairs)
  {
    SCOPED_TRACE("from " + std::to_string(outer) + " to " + std::to_string(inner));
    ProbeStrategy strategy({1, 255, 256, 300}, *registry);
    int depth = 0;
    std::vector<int64_t> pricesAfter;
    strategy.tradeHook = [&, inner = inner](SymbolContext& c, const TradeEvent& ev)
    {
      EXPECT_EQ(c.symbolId, ev.trade.symbol);
      EXPECT_EQ(&c, &strategy.ctx(ev.trade.symbol));
      EXPECT_EQ(c.lastTradePrice.raw(), ev.trade.price.raw());
      if (depth == 2)
      {
        // New contexts while two hooks up the stack hold references to theirs.
        for (SymbolId sym = 400; sym < 700; ++sym)
        {
          strategy.ctx(sym).lastUpdateNs = 1;
        }
        return;
      }
      ++depth;
      sendTrade(strategy, inner, px(100.0 + depth));
      pricesAfter.push_back(c.lastTradePrice.raw());
    };
    sendTrade(strategy, outer, px(100.0));

    EXPECT_EQ(strategy.hookCalls, 3);
    const int64_t last = px(102.0).raw();
    const int64_t outerPrice = outer == inner ? last : px(100.0).raw();
    EXPECT_EQ(pricesAfter, (std::vector<int64_t>{last, outerPrice}));
    EXPECT_EQ(strategy.ctx(outer).lastTradePrice.raw(), outerPrice);
    EXPECT_EQ(strategy.ctx(inner).lastTradePrice.raw(), last);

    strategy.tradeHook = nullptr;
    tradeFromAnotherThread(strategy, outer, inner);
    EXPECT_EQ(strategy.hookCalls, 5);
  }
}

namespace
{

// Fills every order at once, at 50 for a buy and 60 for a sell, on the thread
// that sent it.
class InstantFills : public ISignalHandler
{
 public:
  InstantFills(Strategy& strategy, PositionTracker& positions)
      : _strategy(strategy), _positions(positions)
  {
  }

  void onSignal(const Signal& signal) override
  {
    sendFill(_strategy, _positions, signal.symbol, signal.side, signal.quantity,
             px(signal.side == Side::BUY ? 50.0 : 60.0));
  }

 private:
  Strategy& _strategy;
  PositionTracker& _positions;
};

}  // namespace

TEST(StrategySymbolContexts, AFillInsideAHookShowsInTheContextOfItsSymbol)
{
  auto registry = registryOf(300);
  for (const auto& [outer, inner] : kReentryPairs)
  {
    SCOPED_TRACE("from " + std::to_string(outer) + " to " + std::to_string(inner));
    ProbeStrategy strategy({1, 255, 256, 300}, *registry);
    PositionTracker positions{1};
    InstantFills executor(strategy, positions);
    strategy.setPositionManager(&positions);
    strategy.setSignalHandler(&executor);

    strategy.tradeHook = [&, inner = inner](SymbolContext& c, const TradeEvent& ev)
    {
      strategy.emitMarketBuy(ev.trade.symbol, qty(1.0));
      EXPECT_EQ(c.position.raw(), qty(1.0).raw());
      ASSERT_TRUE(c.entryPrice.has_value());
      EXPECT_EQ(c.entryPrice->raw(), px(50.0).raw());

      // Closes and turns short when it is the same symbol, opens otherwise.
      strategy.emitMarketSell(inner, qty(3.0));
    };
    sendTrade(strategy, outer, px(100.0));
    strategy.tradeHook = nullptr;

    const SymbolContext& in = strategy.ctx(inner);
    EXPECT_EQ(in.position.raw(), qty(outer == inner ? -2.0 : -3.0).raw());
    ASSERT_TRUE(in.entryPrice.has_value());
    EXPECT_EQ(in.entryPrice->raw(), px(60.0).raw());
    if (outer != inner)
    {
      const SymbolContext& out = strategy.ctx(outer);
      EXPECT_EQ(out.position.raw(), qty(1.0).raw());
      ASSERT_TRUE(out.entryPrice.has_value());
      EXPECT_EQ(out.entryPrice->raw(), px(50.0).raw());
    }
    tradeFromAnotherThread(strategy, outer, inner);
  }
}

// ---------------------------------- what a hook or an event may not wait for

namespace
{

bool waitFor(const std::function<bool()>& done)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!done())
  {
    if (std::chrono::steady_clock::now() > deadline)
    {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

// The hook of each symbol waits until the hook of the other one has started.
class MeetingStrategy : public Strategy
{
 public:
  MeetingStrategy(SymbolId a, SymbolId b, const SymbolRegistry& registry)
      : Strategy(1, std::vector<SymbolId>{a, b}, registry), _a(a)
  {
  }

  std::atomic<int> met{0};

 protected:
  void onSymbolTrade(SymbolContext&, const TradeEvent& ev) override
  {
    const int me = ev.trade.symbol == _a ? 0 : 1;
    _inside[me].store(true);
    if (waitFor([&]
                { return _inside[1 - me].load(); }))
    {
      met.fetch_add(1);
    }
  }

 private:
  const SymbolId _a;
  std::array<std::atomic<bool>, 2> _inside{};
};

}  // namespace

// One lock per id below 256, and one more for all the ids above.
TEST(StrategySymbolContexts, HooksOfTwoSymbolsRunAtTheSameTime)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> syms = {1, 2, 3, 127, 128, 129, 254, 255, 300};
  for (size_t i = 0; i < syms.size(); ++i)
  {
    for (size_t j = i + 1; j < syms.size(); ++j)
    {
      MeetingStrategy strategy(syms[i], syms[j], *registry);
      std::thread first([&]
                        { sendTrade(strategy, syms[i], px(1.0)); });
      std::thread second([&]
                         { sendTrade(strategy, syms[j], px(1.0)); });
      first.join();
      second.join();
      ASSERT_EQ(strategy.met.load(), 2) << "symbols " << syms[i] << " and " << syms[j];
    }
  }
}

// A hook is held inside the first allocation it makes for a new symbol: the
// context itself below 256, the slot from 256 up. No subscribed symbol, low or
// high, waits for it.
TEST(StrategySymbolContexts, NoSubscribedSymbolWaitsWhileAHookMakesAContext)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> others = {2, 255, 256, 300};
  for (SymbolId fresh : {50u, 1000u})
  {
    ProbeStrategy strategy({1, 2, 255, 256, 300}, *registry);
    strategy.tradeHook = [&](SymbolContext& c, const TradeEvent&)
    {
      if (c.symbolId == 1)
      {
        g_threadToHold.store(std::this_thread::get_id(), std::memory_order_relaxed);
        strategy.ctx(fresh).lastUpdateNs = 1;
        g_threadToHold.store(std::thread::id{}, std::memory_order_relaxed);
      }
    };
    g_held.store(false);
    g_letGo.store(false);
    std::thread holder([&]
                       { sendTrade(strategy, 1, px(1.0)); });
    EXPECT_TRUE(waitFor([]
                        { return g_held.load(std::memory_order_acquire); }));

    std::atomic<size_t> through{0};
    std::thread events(
        [&]
        {
          for (SymbolId sym : others)
          {
            sendTrade(strategy, sym, px(2.0));
            through.fetch_add(1);
          }
        });
    EXPECT_TRUE(waitFor([&]
                        { return through.load() == others.size(); }))
        << "an event waited while a hook was making the context of symbol " << fresh;
    g_letGo.store(true, std::memory_order_release);
    holder.join();
    events.join();
  }
}

TEST(StrategySymbolContexts, TwoStrategiesOnTheSameSymbolsShareNothing)
{
  auto registry = registryOf(300);
  ProbeStrategy a({1, 300}, *registry);
  ProbeStrategy b({1, 300}, *registry);
  for (SymbolId sym : {1u, 50u, 300u, 299u, 5000u})
  {
    a.ctx(sym).lastUpdateNs = 1;
    b.ctx(sym).lastUpdateNs = 2;
    EXPECT_NE(&a.ctx(sym), &b.ctx(sym)) << "symbol " << sym;
    EXPECT_EQ(a.ctx(sym).lastUpdateNs, 1) << "symbol " << sym;
  }
  // Nor does a strategy find what an earlier one left.
  for (SymbolId sym : {50u, 5000u})
  {
    std::make_unique<ProbeStrategy>(std::vector<SymbolId>{1}, *registry)->ctx(sym).lastUpdateNs = 3;
    ProbeStrategy later({1}, *registry);
    expectUntouched(later.ctx(sym), sym);
  }
}

TEST(StrategySymbolContextMemory, TheConstructorMakesNoContextForASymbolNotListed)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> syms = {1, 128, 255, 256, 300};
  ProbeStrategy strategy(syms, *registry);
  for (SymbolId sym = 0; sym < 310; ++sym)
  {
    if (std::find(syms.begin(), syms.end(), sym) == syms.end())
    {
      const size_t before = g_bytesRequested.load();
      strategy.ctx(sym).lastUpdateNs = 1;
      EXPECT_GE(g_bytesRequested.load() - before, sizeof(SymbolContext)) << "symbol " << sym;
    }
  }
}

// The revision a symbol has followed moves on although the tick that moved it
// was another symbol's, so later events do not look the tick up again.
TEST(StrategySymbolContexts, ATickOfAnotherSymbolIsLookedAtOnce)
{
  auto registry = registryOf(300);
  registry->applyVenueTick(1, px(0.5));
  registry->applyVenueTick(300, px(0.5));
  ProbeStrategy strategy({1, 2, 300}, *registry);
  registry->applyVenueTick(2, px(0.25));
  for (SymbolId sym : {1u, 300u})
  {
    sendTrade(strategy, sym, px(100.0));
    strategy.ctx(sym).book = Book(px(0.02));
    sendTrade(strategy, sym, px(100.0));
    EXPECT_EQ(strategy.ctx(sym).book.tickSize().raw(), px(0.02).raw()) << "symbol " << sym;
  }
}

// The constructor is stopped at each of its allocations in turn, and the venue
// ticks are applied there.
TEST(StrategySymbolContexts, AVenueTickAppliedDuringConstructionReachesTheBook)
{
  const std::vector<SymbolId> syms = {1, 255, 256, 300};
  int stops = 0;
  for (bool stopped = true; stopped; ++stops)
  {
    auto registry = registryOf(300);
    std::unique_ptr<ProbeStrategy> strategy;
    std::atomic<bool> finished{false};
    g_held.store(false);
    g_letGo.store(false);
    std::thread builder(
        [&]
        {
          std::vector<SymbolId> arg = syms;
          g_allocationsToSkip.store(stops, std::memory_order_relaxed);
          g_threadToHold.store(std::this_thread::get_id(), std::memory_order_relaxed);
          strategy = std::make_unique<ProbeStrategy>(std::move(arg), *registry);
          g_threadToHold.store(std::thread::id{}, std::memory_order_relaxed);
          finished.store(true, std::memory_order_release);
        });
    while (!g_held.load(std::memory_order_acquire) && !finished.load(std::memory_order_acquire))
    {
      std::this_thread::yield();
    }
    stopped = g_held.load(std::memory_order_acquire);
    if (stopped)
    {
      for (SymbolId sym : syms)
      {
        registry->applyVenueTick(sym, px(0.5));
      }
    }
    g_letGo.store(true, std::memory_order_release);
    builder.join();
    g_allocationsToSkip.store(0, std::memory_order_relaxed);
    for (SymbolId sym : syms)
    {
      sendTrade(*strategy, sym, px(100.0));
      EXPECT_EQ(strategy->ctx(sym).book.tickSize().raw(), px(stopped ? 0.5 : 0.01).raw())
          << "symbol " << sym << ", stopped at allocation " << stops;
    }
  }
  EXPECT_GT(stops, static_cast<int>(syms.size()));
}

TEST(StrategySymbolContexts, AVenueTickReplacesTheBookAndNothingElse)
{
  auto registry = registryOf(300);
  PositionTracker positions{1};
  const std::vector<SymbolId> syms = {1, 300};
  ProbeStrategy strategy(syms, *registry);
  strategy.setPositionManager(&positions);
  for (SymbolId sym : syms)
  {
    sendFill(strategy, positions, sym, Side::BUY, qty(1.0), px(20.0));
    sendFill(strategy, positions, sym, Side::BUY, qty(1.0), px(40.0));
    sendFill(strategy, positions, sym, Side::SELL, qty(1.0), px(60.0));
    sendBar(strategy, sym, px(50.0));
    ASSERT_EQ(registry->applyVenueTick(sym, px(0.5)).outcome, VenueTickOutcome::Applied);
    sendBar(strategy, sym, px(50.0));

    const SymbolContext& c = strategy.ctx(sym);
    EXPECT_EQ(c.book.tickSize().raw(), px(0.5).raw());
    EXPECT_EQ(c.barsInPosition, 2u) << "symbol " << sym;
    ASSERT_TRUE(c.entryPrice.has_value());
    EXPECT_EQ(c.entryPrice->raw(), px(30.0).raw()) << "symbol " << sym;
  }
}

// On both sides of the border between the two kinds of storage.
TEST(StrategySymbolContexts, ASubscribedSymbolCarriesItsRegisteredNameForGood)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> syms = {300, 1, 255, 256};
  ProbeStrategy strategy(syms, *registry);
  const auto expectNames = [&](const std::string& when)
  {
    for (SymbolId sym : syms)
    {
      EXPECT_EQ(strategy.ctx(sym).symbolName, "SYM" + std::to_string(sym)) << when;
    }
  };
  expectNames("from the start");

  for (SymbolId sym : syms)
  {
    ASSERT_EQ(registry->applyVenueTick(sym, px(0.5)).outcome, VenueTickOutcome::Applied);
    sendOneOfEach(strategy, sym, px(100.0), px(101.0));
  }
  expectNames("after events and a venue tick");

  strategy.resetMarketState();
  expectNames("after a reset of the strategy");

  for (SymbolId sym : syms)
  {
    strategy.ctx(sym).reset();
  }
  expectNames("after a reset of the contexts");
}

TEST(StrategySymbolContexts, AnUnsubscribedSymbolHasNoNameInItsContext)
{
  auto registry = registryOf(300);
  ProbeStrategy strategy({1}, *registry);
  for (SymbolId sym : {2u, 300u})
  {
    EXPECT_EQ(strategy.ctx(sym).symbolName, "") << "symbol " << sym;
  }
}

// ------------------------------------------------------------------ reset

namespace
{

// Knows how much is held and not what was paid for it.
class PositionsWithoutCost : public IPositionManager
{
 public:
  PositionsWithoutCost() : IPositionManager(1) {}
  SubscriberId id() const override { return 1; }
  Quantity getPosition(SymbolId) const override { return held; }

  Quantity held{};
};

class SignalLog : public ISignalHandler
{
 public:
  void onSignal(const Signal& signal) override { ids.push_back(signal.orderId); }

  std::vector<OrderId> ids;
};

}  // namespace

TEST(StrategySymbolContexts, AResetBlanksEverySymbolAndKeepsItsContextInPlace)
{
  auto registry = registryOf(300);
  PositionTracker positions{1};
  const std::vector<SymbolId> subscribed = {1, 255, 256, 300};
  const std::vector<SymbolId> named = {2, 254, 257, 299};
  ProbeStrategy strategy(subscribed, *registry);
  strategy.setPositionManager(&positions);
  registry->applyVenueTick(255, px(0.5));
  registry->applyVenueTick(300, px(0.5));

  std::vector<const SymbolContext*> places;
  for (SymbolId sym : subscribed)
  {
    sendOneOfEach(strategy, sym, px(99.0), px(101.0));
    sendFill(strategy, positions, sym, Side::BUY, qty(1.0), px(100.0));
    sendBar(strategy, sym, px(100.0));
    ASSERT_EQ(strategy.ctx(sym).barsInPosition, 1u);
    places.push_back(&strategy.ctx(sym));
  }
  for (size_t i = 0; i < named.size(); ++i)
  {
    // A copy of a used context: every field is set.
    strategy.ctx(named[i]) = strategy.ctx(subscribed[i]);
    strategy.ctx(named[i]).symbolId = named[i];
    places.push_back(&strategy.ctx(named[i]));
  }

  strategy.resetMarketState();

  std::vector<SymbolId> all = subscribed;
  all.insert(all.end(), named.begin(), named.end());
  for (size_t i = 0; i < all.size(); ++i)
  {
    SCOPED_TRACE("symbol " + std::to_string(all[i]));
    const SymbolContext& c = strategy.ctx(all[i]);
    EXPECT_EQ(&c, places[i]);
    EXPECT_EQ(c.symbolId, all[i]);
    const bool coarse = i % subscribed.size() == 1 || i % subscribed.size() == 3;
    EXPECT_EQ(c.book.tickSize().raw(), px(coarse ? 0.5 : 0.01).raw());
    expectNothingSeen(c);
    EXPECT_FALSE(strategy.lastClosedBar(all[i], BarType::Time, 60).has_value());
    EXPECT_TRUE(strategy.lastNClosedBars(all[i], BarType::Time, 60, 10).empty());
  }
}

// Nobody holds the symbol: an event sent from another thread reaches it.
void expectFree(ProbeStrategy& strategy, SymbolId sym)
{
  strategy.tradeHook = nullptr;
  std::atomic<bool> through{false};
  std::thread event(
      [&]
      {
        sendTrade(strategy, sym, px(8.0));
        through.store(true, std::memory_order_release);
      });
  if (!waitFor([&]
               { return through.load(std::memory_order_acquire); }))
  {
    ADD_FAILURE() << "symbol " << sym << " is still locked";
    std::abort();
  }
  event.join();
  EXPECT_EQ(strategy.ctx(sym).lastTradePrice.raw(), px(8.0).raw());
}

// For a hook: whether a reset on another thread ends while the hook runs. The
// caller joins the thread after the hook.
bool resetEnds(ProbeStrategy& strategy, std::thread& reset, std::atomic<bool>& done)
{
  reset = std::thread(
      [&]
      {
        strategy.resetMarketState();
        done.store(true, std::memory_order_release);
      });
  return waitFor([&]
                 { return done.load(std::memory_order_acquire); });
}

// A hook may start a run of its own runner on another thread and wait for it,
// so the reset at the start of that run must not wait for the hook.
TEST(StrategySymbolContexts, AResetDoesNotWaitForAHookOnAnotherThread)
{
  auto registry = registryOf(300);
  const std::vector<SymbolId> all = {1, 2, 255, 256, 300};
  for (SymbolId busy : {1u, 255u, 256u, 300u})
  {
    SCOPED_TRACE("hook of symbol " + std::to_string(busy));
    ProbeStrategy strategy(all, *registry);
    for (SymbolId sym : all)
    {
      sendBar(strategy, sym, px(100.0));
    }
    std::thread reset;
    std::atomic<bool> done{false};
    bool endedInTheHook = false;
    strategy.tradeHook = [&](SymbolContext&, const TradeEvent&)
    { endedInTheHook = resetEnds(strategy, reset, done); };
    sendTrade(strategy, busy, px(7.0));
    reset.join();
    ASSERT_TRUE(endedInTheHook);

    for (SymbolId sym : all)
    {
      SCOPED_TRACE("symbol " + std::to_string(sym));
      // The symbols from 256 up share a lock.
      const bool kept = sym == busy || (sym >= 256 && busy >= 256);
      EXPECT_EQ(strategy.lastClosedBar(sym, BarType::Time, 60).has_value(), kept);
      if (!kept)
      {
        expectNothingSeen(strategy.ctx(sym));
      }
    }
    EXPECT_EQ(strategy.ctx(busy).lastTradePrice.raw(), px(7.0).raw());

    // The locks are free again: the next reset reaches every symbol.
    strategy.resetMarketState();
    for (SymbolId sym : all)
    {
      SCOPED_TRACE("symbol " + std::to_string(sym) + " after the hook");
      expectNothingSeen(strategy.ctx(sym));
      EXPECT_FALSE(strategy.lastClosedBar(sym, BarType::Time, 60).has_value());
      expectFree(strategy, sym);
    }
  }
}

TEST(StrategySymbolContexts, AResetFromInsideAHookReachesItsOwnSymbol)
{
  auto registry = registryOf(300);
  for (SymbolId sym : {1u, 300u})
  {
    SCOPED_TRACE("symbol " + std::to_string(sym));
    ProbeStrategy strategy({sym}, *registry);
    sendBar(strategy, sym, px(100.0));
    std::thread reset;
    std::atomic<bool> done{false};
    strategy.tradeHook = [&](SymbolContext& c, const TradeEvent&)
    {
      strategy.resetMarketState();
      expectNothingSeen(c);
      EXPECT_FALSE(strategy.lastClosedBar(sym, BarType::Time, 60).has_value());

      // The hook still holds its symbol: a reset on another thread leaves it.
      c.lastTradePrice = px(9.0);
      EXPECT_TRUE(resetEnds(strategy, reset, done));
      EXPECT_EQ(c.lastTradePrice.raw(), px(9.0).raw());
    };
    sendTrade(strategy, sym, px(7.0));
    reset.join();
    EXPECT_EQ(strategy.ctx(sym).lastTradePrice.raw(), px(9.0).raw());
    expectFree(strategy, sym);
  }
}

TEST(StrategySymbolContextMemory, AResetMakesNoContexts)
{
  auto registry = registryOf(300);
  ProbeStrategy strategy({1, 300}, *registry);
  sendOneOfEach(strategy, 1, px(99.0), px(101.0));
  sendOneOfEach(strategy, 300, px(99.0), px(101.0));

  const size_t before = g_bytesRequested.load();
  strategy.resetMarketState();
  EXPECT_LT(g_bytesRequested.load() - before, sizeof(SymbolContext));
}

TEST(StrategySymbolContexts, AfterAResetTheStrategyGoesOnWithWhatIsAttached)
{
  auto registry = registryOf(300);
  for (SymbolId sym : {1u, 300u})
  {
    SCOPED_TRACE("symbol " + std::to_string(sym));
    PositionTracker positions{1};
    OrderTracker orders;
    SignalLog signals;
    ProbeStrategy strategy({sym}, *registry);
    strategy.setPositionManager(&positions);
    strategy.setOrderTracker(&orders);
    strategy.setSignalHandler(&signals);
    strategy.setBarRingCapacity(3);

    sendFill(strategy, positions, sym, Side::BUY, qty(2.0), px(30.0));
    sendTouch(strategy, sym, px(99.0), px(101.0));
    Order order;
    order.id = strategy.emitMarketBuy(sym, qty(1.0));
    order.symbol = sym;
    order.quantity = qty(1.0);
    ASSERT_TRUE(orders.onSubmitted(order, "venue-1"));

    strategy.resetMarketState();

    EXPECT_EQ(strategy.symbols(), std::vector<SymbolId>{sym});
    EXPECT_TRUE(strategy.getOrderStatus(order.id).has_value());
    strategy.emitMarketBuy(sym, qty(1.0));
    EXPECT_EQ(signals.ids, (std::vector<OrderId>{order.id, order.id + 1}));

    // The quote it had before the reset is news again.
    const int calls = strategy.hookCalls;
    sendTouch(strategy, sym, px(99.0), px(101.0));
    EXPECT_EQ(strategy.hookCalls, calls + 1);
    EXPECT_EQ(strategy.ctx(sym).position.raw(), qty(2.0).raw());
    ASSERT_TRUE(strategy.ctx(sym).entryPrice.has_value());
    EXPECT_EQ(strategy.ctx(sym).entryPrice->raw(), px(30.0).raw());

    EXPECT_EQ(strategy.barRingCapacity(), 3u);
    for (double close : {1.0, 2.0, 3.0, 4.0, 5.0})
    {
      sendBar(strategy, sym, px(close));
    }
    const std::vector<Bar> bars = strategy.lastNClosedBars(sym, BarType::Time, 60, 10);
    ASSERT_EQ(bars.size(), 3u);
    EXPECT_EQ(bars.front().close.raw(), px(3.0).raw());
  }
}

// The entry follows the change in position, so a reset has to forget the old
// position too. Seen with a position manager that has no price to fall back on.
TEST(StrategySymbolContexts, TheFirstFillAfterAResetSetsTheEntryPrice)
{
  auto registry = registryOf(300);
  for (SymbolId sym : {1u, 300u})
  {
    for (double size : {1.0, 2.0, 3.0, -2.0})
    {
      SCOPED_TRACE("symbol " + std::to_string(sym) + ", position " + std::to_string(size));
      PositionsWithoutCost positions;
      ProbeStrategy strategy({sym}, *registry);
      strategy.setPositionManager(&positions);

      OrderEvent fill;
      fill.status = OrderEventStatus::FILLED;
      fill.order.symbol = sym;
      fill.fillPrice = px(20.0);
      positions.held = qty(2.0);
      strategy.onOrderEvent(fill);
      ASSERT_TRUE(strategy.ctx(sym).entryPrice.has_value());

      strategy.resetMarketState();
      fill.fillPrice = px(50.0);
      positions.held = qty(size);
      strategy.onOrderEvent(fill);
      ASSERT_TRUE(strategy.ctx(sym).entryPrice.has_value());
      EXPECT_EQ(strategy.ctx(sym).entryPrice->raw(), px(50.0).raw());
    }
  }
}
