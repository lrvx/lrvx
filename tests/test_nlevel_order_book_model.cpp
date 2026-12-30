/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Differential test: drive NLevelOrderBook and a std::map reference model with
 * the same random delta stream and require every reader to agree. The book
 * trades a flat tick-indexed array for O(1) lookups, and the bookkeeping that
 * buys is where its defects live, so a model that cannot have index bugs is the
 * cheapest guard against a regression in the core.
 */

#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/nlevel_order_book.h"
#include "lrvx/common.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <memory_resource>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr size_t kLevels = 512;
constexpr int64_t kTickRaw = 1000000;  // 0.01 at a price scale of 1e8
constexpr int64_t kMidTick = 1000000;  // 10000.00
constexpr int64_t kSpan = 200;         // stay inside the anchored window
constexpr int kDeltas = 300000;

using ModelSide = std::map<int64_t, int64_t>;  // tick index -> raw quantity

int64_t modelBest(const ModelSide& side, bool highest)
{
  if (side.empty())
  {
    return -1;
  }
  return highest ? side.rbegin()->first : side.begin()->first;
}

struct Consumed
{
  int64_t filledRaw{0};
  int64_t notionalRaw{0};
};

Consumed modelConsume(const ModelSide& side, int64_t needRaw, bool fromLowest)
{
  Consumed out;
#if defined(__SIZEOF_INT128__) && !defined(_MSC_VER)
  __int128_t notional = 0;
#endif
  int64_t rem = needRaw;

  auto take = [&](int64_t tick, int64_t qty)
  {
    if (rem <= 0)
    {
      return;
    }
    const int64_t t = (qty < rem) ? qty : rem;
#if defined(__SIZEOF_INT128__) && !defined(_MSC_VER)
    notional += static_cast<__int128_t>(t) * static_cast<__int128_t>(kTickRaw * tick);
#endif
    rem -= t;
  };

  if (fromLowest)
  {
    for (auto it = side.begin(); it != side.end(); ++it)
    {
      take(it->first, it->second);
    }
  }
  else
  {
    for (auto it = side.rbegin(); it != side.rend(); ++it)
    {
      take(it->first, it->second);
    }
  }

  out.filledRaw = needRaw - rem;
#if defined(__SIZEOF_INT128__) && !defined(_MSC_VER)
  out.notionalRaw = static_cast<int64_t>(notional / Volume::Scale);
#endif
  return out;
}

int64_t depthRaw(const ModelSide& side)
{
  int64_t total = 0;
  for (const auto& [tick, qty] : side)
  {
    total += qty;
  }
  return total;
}

// The book as two maps from tick to quantity, with the window rules of the
// class written over whole ticks and the language's own division.
template <size_t Levels>
class WindowModel
{
 public:
  static constexpr int64_t kSize = static_cast<int64_t>(Levels);

  explicit WindowModel(int64_t tickRaw) : _tickRaw(tickRaw) {}

  // A bid between two ticks belongs to the lower one, an ask to the higher.
  int64_t tickOf(int64_t priceRaw, bool ask) const
  {
    const int64_t whole = priceRaw / _tickRaw;
    const int64_t rem = priceRaw % _tickRaw;
    if (ask)
    {
      return rem > 0 ? whole + 1 : whole;
    }
    return rem < 0 ? whole - 1 : whole;
  }

  void apply(const BookUpdate& up)
  {
    if (up.type == BookUpdateType::TOP_OF_BOOK)
    {
      return;
    }
    const bool snapshot = up.type == BookUpdateType::SNAPSHOT;
    if (snapshot)
    {
      _bids.clear();
      _asks.clear();
    }

    int64_t lo = std::numeric_limits<int64_t>::max();
    int64_t hi = std::numeric_limits<int64_t>::min();
    bool outside = false;
    bool inside = false;
    // Sides that had levels and the ends of them, sides that the delta leaves new levels on.
    const bool had[] = {!_bids.empty(), !_asks.empty()};
    int64_t heldLo = std::numeric_limits<int64_t>::max();
    int64_t heldHi = std::numeric_limits<int64_t>::min();
    for (const ModelSide* side : {&_bids, &_asks})
    {
      if (!side->empty())
      {
        heldLo = std::min(heldLo, side->begin()->first);
        heldHi = std::max(heldHi, side->rbegin()->first);
      }
    }
    bool quoted[] = {false, false};
    for (const bool ask : {false, true})
    {
      const auto& levels = ask ? up.asks : up.bids;
      for (auto it = levels.begin(); it != levels.end(); ++it)
      {
        const int64_t tick = tickOf(it->price.raw(), ask);
        // Added and removed again by the same delta.
        const bool gone = std::any_of(it, levels.end(),
                                      [&](const auto& later)
                                      {
                                        return later.quantity.isZero() &&
                                               tickOf(later.price.raw(), ask) == tick;
                                      });
        if (snapshot || !gone)
        {
          lo = std::min(lo, tick);
          hi = std::max(hi, tick);
          outside |= !holds(tick);
          inside |= holds(tick);
          quoted[ask] = true;
        }
      }
    }

    if (lo > hi)
    {
      _base = snapshot ? 0 : _base;
    }
    else if (snapshot)
    {
      if (lo < _base + 8 || hi > _base + kSize - 1 - 8)
      {
        _base = baseFor(lo, hi);
      }
    }
    else if (outside)
    {
      // What the delta removes does not hold the window.
      for (const bool ask : {false, true})
      {
        for (const auto& [price, qty] : ask ? up.asks : up.bids)
        {
          if (qty.isZero())
          {
            (ask ? _asks : _bids).erase(tickOf(price.raw(), ask));
          }
        }
      }
      const bool emptied = _bids.empty() && _asks.empty() && !inside;
      for (const ModelSide* side : {&_bids, &_asks})
      {
        if (!side->empty())
        {
          lo = std::min(lo, side->begin()->first);
          hi = std::max(hi, side->rbegin()->first);
        }
      }
      // The book is gone, one of its sides is not quoted again, and what is new is
      // too far from what there was: stay.
      const bool lost = emptied && ((had[0] && !quoted[0]) || (had[1] && !quoted[1])) &&
                        std::max(hi, heldHi) - std::min(lo, heldLo) >= kSize;
      if (hi - lo < kSize && !lost)
      {
        _base = baseFor(lo, hi);
      }
    }

    store(up.bids, false);
    store(up.asks, true);
  }

  void clear()
  {
    _bids.clear();
    _asks.clear();
    _base = 0;
  }

  bool holds(int64_t tick) const { return tick >= _base && tick - _base < kSize; }
  int64_t tickRaw() const { return _tickRaw; }
  int64_t base() const { return _base; }
  const ModelSide& side(bool ask) const { return ask ? _asks : _bids; }

 private:
  static int64_t baseFor(int64_t lo, int64_t hi)
  {
    return hi - lo + 1 >= kSize ? lo : lo + (hi - lo) / 2 - kSize / 2;
  }

  void store(const std::pmr::vector<BookLevel>& levels, bool ask)
  {
    ModelSide& side = ask ? _asks : _bids;
    for (const auto& [price, qty] : levels)
    {
      const int64_t tick = tickOf(price.raw(), ask);
      if (!holds(tick))
      {
        continue;
      }
      if (qty.isZero())
      {
        side.erase(tick);
      }
      else
      {
        side[tick] = qty.raw();
      }
    }
  }

  int64_t _tickRaw;
  int64_t _base{0};
  ModelSide _bids;
  ModelSide _asks;
};

// Reads every slot of the window and one tick past each end, on both sides, so
// a level that no cursor of the book reaches any more still counts.
template <size_t Levels>
::testing::AssertionResult sameSlots(const NLevelOrderBook<Levels>& book,
                                     const WindowModel<Levels>& model)
{
  const int64_t tickRaw = model.tickRaw();
  const int64_t limit = std::numeric_limits<int64_t>::max() / tickRaw;
  const int64_t from = std::max(model.base() - 1, -limit);
  const int64_t to = std::min(model.base() + WindowModel<Levels>::kSize, limit);
  for (const bool ask : {false, true})
  {
    const ModelSide& side = model.side(ask);
    auto next = side.begin();
    for (int64_t tick = from; tick <= to; ++tick)
    {
      int64_t want = 0;
      if (next != side.end() && next->first == tick)
      {
        want = next->second;
        ++next;
      }
      const Price price = Price::fromRaw(tick * tickRaw);
      const int64_t got = (ask ? book.askAtPrice(price) : book.bidAtPrice(price)).raw();
      if (got != want)
      {
        return ::testing::AssertionFailure()
               << (ask ? "ask" : "bid") << " tick " << tick << " (slot " << tick - model.base()
               << "): book " << got << ", model " << want;
      }
    }
    if (next != side.end())
    {
      return ::testing::AssertionFailure() << "model holds tick " << next->first
                                           << " outside its window";
    }
  }
  return ::testing::AssertionSuccess();
}

template <size_t Levels>
void expectSameBook(const NLevelOrderBook<Levels>& book, const WindowModel<Levels>& model,
                    NLevelOrderBook<Levels>& scratch)
{
  ASSERT_TRUE(sameSlots(book, model));

  for (const bool ask : {false, true})
  {
    const ModelSide& side = model.side(ask);
    const auto best = ask ? book.bestAsk() : book.bestBid();
    const auto slot = ask ? book.bestAskIndex() : book.bestBidIndex();
    ASSERT_EQ(best.has_value(), !side.empty()) << (ask ? "ask" : "bid");
    ASSERT_EQ(slot.has_value(), !side.empty()) << (ask ? "ask" : "bid");
    if (!side.empty())
    {
      const int64_t tick = modelBest(side, /*highest=*/!ask);
      ASSERT_EQ(best->raw(), tick * model.tickRaw()) << (ask ? "ask" : "bid");
      ASSERT_EQ(static_cast<int64_t>(*slot), tick - model.base()) << (ask ? "ask" : "bid");
    }

    // Consuming the whole side walks from the best level to the far bound.
    const int64_t depth = depthRaw(side);
    const Quantity all = Quantity::fromRaw(depth + 1);
    ASSERT_EQ((ask ? book.consumeAsks(all) : book.consumeBids(all)).first.raw(), depth)
        << (ask ? "ask" : "bid");
  }

  // clear() and a snapshot empty only what lies between the bounds of a side,
  // so after any update a cleared copy has to be empty in every slot.
  scratch = book;
  scratch.clear();
  ASSERT_TRUE(sameSlots(scratch, WindowModel<Levels>{model.tickRaw()})) << "after clear()";
}

// Random updates that keep returning to the places where the bookkeeping can go
// wrong: both ends of the window, one tick past them, the best levels, prices
// between ticks, a side emptied and filled again.
template <size_t Levels>
class UpdateMaker
{
 public:
  using Model = WindowModel<Levels>;

  UpdateMaker(uint64_t seed, int64_t tickRaw, int64_t maxPriceRaw)
      : _rng(seed), _tickRaw(tickRaw), _maxTick(std::min(maxPriceRaw / tickRaw, kMaxTick))
  {
  }

  int64_t below(int64_t n) { return static_cast<int64_t>(_rng() % static_cast<uint64_t>(n)); }
  bool percent(int64_t p) { return below(100) < p; }

  void snapshot(BookUpdate& up, const Model& model)
  {
    reset(up, BookUpdateType::SNAPSHOT);
    const int64_t centre = percent(50) ? model.base() + below(Model::kSize) : farTick();
    const int64_t reach = std::max<int64_t>(1, (Model::kSize * 2) >> below(6));
    for (auto* levels : {&up.bids, &up.asks})
    {
      const int64_t count = percent(20) ? 0 : below(percent(80) ? 12 : Model::kSize * 3 / 2) + 1;
      for (int64_t i = 0; i < count; ++i)
      {
        const int64_t tick = centre - reach / 2 + below(reach);
        const int64_t price = percent(10) && i > 0
                                  ? (*levels)[static_cast<size_t>(below(i))].price.raw()
                                  : priceNear(tick);
        push(*levels, price, percent(15));
      }
    }
  }

  void delta(BookUpdate& up, const Model& model)
  {
    reset(up, BookUpdateType::DELTA);
    if (below(48) == 0)
    {
      _removePercent = 10 + 40 * below(3);
    }
    if (percent(4))
    {
      emptySides(up, model);
    }
    const int64_t count = percent(97) ? below(6) : below(Model::kSize + 1);
    for (int64_t i = 0; i < count; ++i)
    {
      const bool ask = percent(50);
      push(ask ? up.asks : up.bids, priceNear(deltaTick(model, ask)), percent(_removePercent));
    }
  }

 private:
  static void reset(BookUpdate& up, BookUpdateType type)
  {
    up.type = type;
    up.bids.clear();
    up.asks.clear();
  }

  void push(std::pmr::vector<BookLevel>& levels, int64_t priceRaw, bool remove)
  {
    levels.push_back({Price::fromRaw(priceRaw), Quantity::fromRaw(remove ? 0 : below(900) + 1)});
  }

  void emptySides(BookUpdate& up, const Model& model)
  {
    const int64_t which = below(3);
    for (const bool ask : {false, true})
    {
      if (which == 2 || (which == 1) == ask)
      {
        for (const auto& [tick, qty] : model.side(ask))
        {
          push(ask ? up.asks : up.bids, tick * _tickRaw, true);
        }
      }
    }
  }

  // Near zero, near either end of the price range, or anywhere in it.
  int64_t farTick()
  {
    const int64_t sign = percent(50) ? 1 : -1;
    switch (below(3))
    {
      case 0:
        return sign * below(Model::kSize);
      case 1:
        return sign * (_maxTick - below(std::min(Model::kSize, _maxTick)));
      default:
        return sign * below(_maxTick);
    }
  }

  int64_t deltaTick(const Model& model, bool ask)
  {
    const int64_t first = model.base();
    const int64_t last = first + Model::kSize - 1;
    const ModelSide& side = model.side(ask);
    switch (below(12))
    {
      case 0:
        return first;
      case 1:
        return last;
      case 2:
        return first - 1;
      case 3:
        return last + 1;
      case 4:
        return first - Model::kSize + below(3 * Model::kSize);
      case 5:
        return farTick();
      case 6:
      case 7:
        return side.empty() ? first : modelBest(side, percent(50)) + below(5) - 2;
      case 8:
      case 9:
      {
        const auto held = side.lower_bound(first + below(Model::kSize));
        return held == side.end() ? last : held->first;
      }
      default:
        return first + below(Model::kSize);
    }
  }

  // On the tick, one raw unit off it, one raw unit short of the next tick, or
  // anywhere between the two. The snapped price always fits an int64_t.
  int64_t priceNear(int64_t tick)
  {
    tick = std::clamp(tick, -_maxTick, _maxTick);
    int64_t off = 0;
    switch (below(6))
    {
      case 0:
        off = 1;
        break;
      case 1:
        off = _tickRaw - 1;
        break;
      case 2:
        off = below(_tickRaw);
        break;
      default:
        break;
    }
    off = off == _tickRaw ? 0 : off;
    if (tick == _maxTick || (tick != -_maxTick && percent(50)))
    {
      off = -off;
    }
    return tick * _tickRaw + off;
  }

  // The window rules add and subtract two ticks in an int64_t.
  static constexpr int64_t kMaxTick = int64_t{1} << 60;

  std::mt19937_64 _rng;
  int64_t _tickRaw;
  int64_t _maxTick;
  int64_t _removePercent{50};
};

constexpr int64_t kHalfPriceRange = int64_t{1} << 62;

template <size_t Levels>
void runAgainstModel(int64_t tickRaw, int steps, int64_t maxPriceRaw = kHalfPriceRange)
{
  const auto book = std::make_unique<NLevelOrderBook<Levels>>(Price::fromRaw(tickRaw));
  const auto scratch = std::make_unique<NLevelOrderBook<Levels>>(Price::fromRaw(tickRaw));
  WindowModel<Levels> model{tickRaw};
  UpdateMaker<Levels> make(0xB00C5EEDull + Levels, tickRaw, maxPriceRaw);
  BookUpdateEvent ev(std::pmr::get_default_resource());

  for (int step = 0; step < steps; ++step)
  {
    const int64_t what = make.below(100);
    if (what < 2)
    {
      book->clear();
      model.clear();
    }
    else
    {
      if (what < 12)
      {
        make.snapshot(ev.update, model);
      }
      else
      {
        make.delta(ev.update, model);
      }
      if (what == 99)
      {
        ev.update.type = BookUpdateType::TOP_OF_BOOK;
      }
      book->applyBookUpdate(ev);
      model.apply(ev.update);
    }
    ASSERT_NO_FATAL_FAILURE(expectSameBook(*book, model, *scratch))
        << "levels " << Levels << ", raw tick " << tickRaw << ", step " << step;
  }
}

// 1, a power of two, an odd raw tick, 0.01, 0.25 and 0.1.
constexpr int64_t kTickSizes[] = {1, 2, 4096, 7, 1000000, 25000000, 10000000};

}  // namespace

TEST(NLevelOrderBookModel, MatchesReferenceModelOverRandomDeltas)
{
  NLevelOrderBook<kLevels> book{Price::fromRaw(kTickRaw)};
  ModelSide bidModel;
  ModelSide askModel;

  std::byte buf[8192];
  std::pmr::monotonic_buffer_resource res(buf, sizeof(buf));
  BookUpdateEvent ev(&res);

  // Anchor the window with a snapshot, exactly as a live feed does on connect.
  ev.update.type = BookUpdateType::SNAPSHOT;
  for (int64_t k = 0; k < 5; ++k)
  {
    const int64_t bidTick = kMidTick - 1 - k;
    const int64_t askTick = kMidTick + 1 + k;
    const int64_t qty = Quantity::fromDouble(1.0 + static_cast<double>(k)).raw();
    ev.update.bids.push_back({Price::fromRaw(bidTick * kTickRaw), Quantity::fromRaw(qty)});
    ev.update.asks.push_back({Price::fromRaw(askTick * kTickRaw), Quantity::fromRaw(qty)});
    bidModel[bidTick] = qty;
    askModel[askTick] = qty;
  }
  book.applyBookUpdate(ev);

  std::mt19937_64 rng(0x5EEDB05Full);
  std::uniform_int_distribution<int> sideDist(0, 1);
  std::uniform_int_distribution<int> countDist(1, 3);
  std::uniform_int_distribution<int64_t> offsetDist(1, kSpan);
  std::uniform_int_distribution<int> removeDist(0, 3);         // one delta level in four removes
  std::uniform_int_distribution<int64_t> qtyDist(1, 5000000);  // raw quantity
  std::uniform_int_distribution<int> consumeDist(0, 63);

  for (int step = 0; step < kDeltas; ++step)
  {
    ev.update.type = BookUpdateType::DELTA;
    ev.update.bids.clear();
    ev.update.asks.clear();

    const int levels = countDist(rng);
    for (int i = 0; i < levels; ++i)
    {
      const bool isBid = sideDist(rng) == 0;
      ModelSide& model = isBid ? bidModel : askModel;
      const int64_t tick = isBid ? (kMidTick - offsetDist(rng)) : (kMidTick + offsetDist(rng));
      const bool remove = removeDist(rng) == 0;
      int64_t qty = remove ? 0 : qtyDist(rng);

      // Both sides stay populated: an empty side is its own scenario, covered
      // by the targeted cases in test_nlevel_order_book_window.cpp.
      if (qty == 0 && model.size() == 1 && model.count(tick) == 1)
      {
        qty = 1000000;
      }

      if (qty == 0)
      {
        model.erase(tick);
      }
      else
      {
        model[tick] = qty;
      }

      const BookLevel level{Price::fromRaw(tick * kTickRaw), Quantity::fromRaw(qty)};
      if (isBid)
      {
        ev.update.bids.push_back(level);
      }
      else
      {
        ev.update.asks.push_back(level);
      }
    }

    book.applyBookUpdate(ev);

    const int64_t wantBid = modelBest(bidModel, /*highest=*/true);
    const int64_t wantAsk = modelBest(askModel, /*highest=*/false);

    const auto gotBid = book.bestBid();
    const auto gotAsk = book.bestAsk();
    ASSERT_TRUE(gotBid.has_value()) << "step " << step;
    ASSERT_TRUE(gotAsk.has_value()) << "step " << step;
    ASSERT_EQ(gotBid->raw(), wantBid * kTickRaw) << "step " << step;
    ASSERT_EQ(gotAsk->raw(), wantAsk * kTickRaw) << "step " << step;
    ASSERT_EQ(book.spread()->raw(), (wantAsk - wantBid) * kTickRaw) << "step " << step;
    ASSERT_EQ(book.mid()->raw(), (wantBid + wantAsk) * kTickRaw / 2) << "step " << step;
    ASSERT_FALSE(book.isCrossed()) << "step " << step;

    if (consumeDist(rng) == 0)
    {
      const int64_t askDepth = depthRaw(askModel);
      const int64_t bidDepth = depthRaw(bidModel);
      const int64_t wantQty = askDepth / 2;
      const auto [filled, notional] = book.consumeAsks(Quantity::fromRaw(wantQty));
      const auto want = modelConsume(askModel, wantQty, /*fromLowest=*/true);
      ASSERT_EQ(filled.raw(), want.filledRaw) << "step " << step;
#if defined(__SIZEOF_INT128__) && !defined(_MSC_VER)
      ASSERT_EQ(notional.raw(), want.notionalRaw) << "step " << step;
#else
      (void)notional;
#endif

      const int64_t wantBidQty = bidDepth / 2;
      const auto [bfilled, bnotional] = book.consumeBids(Quantity::fromRaw(wantBidQty));
      const auto bwant = modelConsume(bidModel, wantBidQty, /*fromLowest=*/false);
      ASSERT_EQ(bfilled.raw(), bwant.filledRaw) << "step " << step;
#if defined(__SIZEOF_INT128__) && !defined(_MSC_VER)
      ASSERT_EQ(bnotional.raw(), bwant.notionalRaw) << "step " << step;
#else
      (void)bnotional;
#endif

      const int64_t probe = kMidTick - offsetDist(rng);
      const auto it = bidModel.find(probe);
      const int64_t wantAt = (it == bidModel.end()) ? 0 : it->second;
      ASSERT_EQ(book.bidAtPrice(Price::fromRaw(probe * kTickRaw)).raw(), wantAt) << "step " << step;
    }
  }
}

// Small windows reach every state of the bounds within a few updates.
TEST(NLevelOrderBookModel, EverySlotMatchesInSmallWindows)
{
  for (const int64_t tickRaw : kTickSizes)
  {
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<1>(tickRaw, 1500));
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<2>(tickRaw, 3000));
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<5>(tickRaw, 5000));
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<16>(tickRaw, 5000));
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<33>(tickRaw, 5000));
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<64>(tickRaw, 5000));
  }
}

TEST(NLevelOrderBookModel, EverySlotMatchesInLargeWindows)
{
  for (const int64_t tickRaw : kTickSizes)
  {
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<512>(tickRaw, 2000));
  }
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<8192>(kTickRaw, 300));
}

// From the largest tick whose window still fits the range of a price, through
// the first one whose window does not, to the largest tick there is.
TEST(NLevelOrderBookModel, EverySlotMatchesWithHugeTicks)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  for (const int64_t tickRaw : {kMax / 512 - 1, kMax / 512, kMax / 512 + 1, kMax / 512 + 2,
                                int64_t{1} << 53, int64_t{1} << 54, kMax / 300, int64_t{1} << 55,
                                (int64_t{1} << 61) + 1, int64_t{1} << 62})
  {
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<512>(tickRaw, 1000));
  }
  for (const int64_t tickRaw : {kMax / 5, kMax / 5 + 1, int64_t{1} << 61, kMax / 3, kMax / 2,
                                kMax / 2 + 1})
  {
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<5>(tickRaw, 3000));
  }
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<5>(kMax - 1, 3000, kMax));
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<5>(kMax, 3000, kMax));
}

// The whole range of a price: a window near one end of it reaches past the end.
TEST(NLevelOrderBookModel, EverySlotMatchesAtTheEndsOfThePriceRange)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  for (const int64_t tickRaw : {int64_t{1000000}, int64_t{1} << 20, int64_t{1} << 53, kMax / 64,
                                kMax / 64 + 1})
  {
    ASSERT_NO_FATAL_FAILURE(runAgainstModel<64>(tickRaw, 5000, kMax));
  }
}

// Ticks whose window is wider than the range of a price by less than one slot:
// a price at the other end of the range can share a window with the book then.
TEST(NLevelOrderBookModel, EverySlotMatchesWhenTheWindowIsWiderByLessThanASlot)
{
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<2>(kMax, 3000, kMax));
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<3>(kMax / 2, 3000, kMax));
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<5>(kMax / 4, 3000, kMax));
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<16>(kMax / 15, 3000, kMax));
  ASSERT_NO_FATAL_FAILURE(runAgainstModel<64>(kMax / 63, 3000, kMax));
}

namespace
{

// The rule of a delta, without a word about where the window is: if the levels
// that are left after it (what stays plus what is new) fit in the window, the
// book holds all of them. If they do not, it holds some of them, as they are.
template <size_t Levels>
class DeltaRule
{
 public:
  // `twice`: a delta may name a price more than once, and the last quantity counts.
  DeltaRule(uint64_t seed, int64_t tickRaw, int64_t market, bool twice)
      : _rng(seed),
        _tickRaw(tickRaw),
        _market(market),
        _twice(twice),
        _book(Price::fromRaw(tickRaw))
  {
  }

  void step()
  {
    makeDelta();
    ModelSide want[2] = {_held[0], _held[1]};
    for (const bool ask : {false, true})
    {
      for (const auto& [tick, qty] : _delta[ask])
      {
        if (qty == 0)
        {
          want[ask].erase(tick);
        }
        else
        {
          want[ask][tick] = qty;
        }
      }
    }
    _book.applyBookUpdate(_ev);

    ModelSide got[2];
    readBook(want, got);
    // A delta that empties the book and does not quote both sides again may leave
    // it empty when what it brings does not fit beside what it has removed: that
    // can be a quote far from the market.
    ModelSide both[2] = {want[0], want[1]};
    both[0].insert(_held[0].begin(), _held[0].end());
    both[1].insert(_held[1].begin(), _held[1].end());
    const bool waits = got[0].empty() && got[1].empty() &&
                       ((want[0].empty() && !_held[0].empty()) ||
                        (want[1].empty() && !_held[1].empty())) &&
                       span(both) > static_cast<int64_t>(Levels);
    const bool fits = !waits && span(want) <= static_cast<int64_t>(Levels);
    for (const bool ask : {false, true})
    {
      SCOPED_TRACE(ask ? "asks" : "bids");
      if (fits)
      {
        ASSERT_EQ(got[ask], want[ask]) << describe();
      }
      ASSERT_TRUE(std::includes(want[ask].begin(), want[ask].end(), got[ask].begin(),
                                got[ask].end()))
          << "held " << ::testing::PrintToString(got[ask]) << " of "
          << ::testing::PrintToString(want[ask]) << describe();

      const auto best = ask ? _book.bestAsk() : _book.bestBid();
      ASSERT_EQ(best.has_value(), !got[ask].empty()) << describe();
      if (best)
      {
        ASSERT_EQ(best->raw(), modelBest(got[ask], /*highest=*/!ask) * _tickRaw) << describe();
      }
      // Walks from the best level to the far bound of the side.
      const int64_t depth = depthRaw(got[ask]);
      const Quantity all = Quantity::fromRaw(depth + 1);
      ASSERT_EQ((ask ? _book.consumeAsks(all) : _book.consumeBids(all)).first.raw(), depth)
          << describe();
    }
    _held[0] = std::move(got[0]);
    _held[1] = std::move(got[1]);
  }

 private:
  static constexpr int64_t kSize = static_cast<int64_t>(Levels);

  int64_t below(int64_t n) { return static_cast<int64_t>(_rng() % static_cast<uint64_t>(n)); }
  bool percent(int64_t p) { return below(100) < p; }

  static int64_t span(const ModelSide (&sides)[2])
  {
    int64_t lo = std::numeric_limits<int64_t>::max();
    int64_t hi = std::numeric_limits<int64_t>::min();
    for (const ModelSide& side : sides)
    {
      if (!side.empty())
      {
        lo = std::min(lo, side.begin()->first);
        hi = std::max(hi, side.rbegin()->first);
      }
    }
    return lo > hi ? 0 : hi - lo + 1;
  }

  void makeDelta()
  {
    // From one tick to several windows.
    if (percent(40))
    {
      const int64_t jump = 1 + below(percent(60) ? 3 : percent(50) ? kSize
                                                                   : 4 * kSize);
      _market += percent(50) ? jump : -jump;
    }

    constexpr int64_t kRemovePercent[] = {0, 0, 10, 50, 90, 100};
    for (const bool ask : {false, true})
    {
      _delta[ask].clear();
      const int64_t removePercent = kRemovePercent[below(std::size(kRemovePercent))];
      for (const auto& [tick, qty] : _held[ask])
      {
        if (percent(removePercent))
        {
          _delta[ask].push_back({tick, 0});
        }
      }
      const int64_t reach = 1 + below(percent(70) ? kSize / 2 : kSize);
      for (int64_t left = below(4); left > 0; --left)
      {
        add(ask, _market + (ask ? below(reach) : -below(reach)), percent(90));
      }
      if (percent(2))
      {
        const int64_t far = kSize + below(percent(50) ? 4 * kSize : int64_t{1} << 30);
        add(ask, _market + (percent(50) ? far : -far), true);
      }
      for (size_t i = _delta[ask].size(); i > 1; --i)
      {
        std::swap(_delta[ask][i - 1], _delta[ask][static_cast<size_t>(below(i))]);
      }
    }

    _ev.update.type = BookUpdateType::DELTA;
    for (const bool ask : {false, true})
    {
      auto& levels = ask ? _ev.update.asks : _ev.update.bids;
      levels.clear();
      for (const auto& [tick, qty] : _delta[ask])
      {
        // Between two ticks a bid belongs to the lower one, an ask to the higher.
        const int64_t off = percent(80) ? 0 : below(_tickRaw);
        levels.push_back(
            {Price::fromRaw(tick * _tickRaw + (ask ? -off : off)), Quantity::fromRaw(qty)});
      }
    }
  }

  void add(bool ask, int64_t tick, bool present)
  {
    for (const auto& level : _delta[ask])
    {
      if (level.first == tick && !_twice)
      {
        return;
      }
    }
    if (_twice && percent(20))
    {
      _delta[ask].push_back({tick, percent(50) ? below(900) + 1 : 0});
    }
    _delta[ask].push_back({tick, present ? below(900) + 1 : 0});
  }

  // Every slot of the window, found from the best level. Without one there must
  // be nothing at any price that the book could hold.
  void readBook(const ModelSide (&want)[2], ModelSide (&got)[2]) const
  {
    const auto read = [&](bool ask, int64_t tick)
    {
      const Price price = Price::fromRaw(tick * _tickRaw);
      const int64_t qty = (ask ? _book.askAtPrice(price) : _book.bidAtPrice(price)).raw();
      if (qty != 0)
      {
        got[ask][tick] = qty;
      }
    };
    const bool fromBid = _book.bestBid().has_value();
    if (!fromBid && !_book.bestAsk())
    {
      for (const bool ask : {false, true})
      {
        for (const auto& [tick, qty] : want[ask])
        {
          read(ask, tick);
        }
        for (const auto& [tick, qty] : _held[ask])
        {
          read(ask, tick);
        }
      }
      return;
    }
    const int64_t best = (fromBid ? *_book.bestBid() : *_book.bestAsk()).raw() / _tickRaw;
    const size_t slot = fromBid ? *_book.bestBidIndex() : *_book.bestAskIndex();
    for (int64_t i = 0; i < kSize; ++i)
    {
      read(false, best - static_cast<int64_t>(slot) + i);
      read(true, best - static_cast<int64_t>(slot) + i);
    }
  }

  std::string describe() const
  {
    return "\nbook before: bids " + ::testing::PrintToString(_held[0]) + ", asks " +
           ::testing::PrintToString(_held[1]) + "\ndelta: bids " +
           ::testing::PrintToString(_delta[0]) + ", asks " + ::testing::PrintToString(_delta[1]);
  }

  std::mt19937_64 _rng;
  int64_t _tickRaw;
  int64_t _market;
  bool _twice;
  NLevelOrderBook<Levels> _book;
  ModelSide _held[2];                                  // bids, asks
  std::vector<std::pair<int64_t, int64_t>> _delta[2];  // tick, raw quantity
  BookUpdateEvent _ev{std::pmr::get_default_resource()};
};

template <size_t Levels>
void runDeltaRule(int steps, bool twice = false)
{
  for (const int64_t tickRaw : {int64_t{1}, int64_t{7}, int64_t{10000000}})
  {
    for (const int64_t market : {int64_t{0}, int64_t{-1000000}, int64_t{1000000}})
    {
      DeltaRule<Levels> rule(0xDE17Aull + Levels, tickRaw, market, twice);
      for (int step = 0; step < steps; ++step)
      {
        ASSERT_NO_FATAL_FAILURE(rule.step()) << "levels " << Levels << ", raw tick " << tickRaw
                                             << ", market from " << market << ", step " << step;
      }
    }
  }
}

}  // namespace

TEST(NLevelOrderBookModel, ADeltaKeepsEveryLevelWhenTheyAllFitTheWindow)
{
  ASSERT_NO_FATAL_FAILURE(runDeltaRule<16>(3000));
  ASSERT_NO_FATAL_FAILURE(runDeltaRule<64>(3000));
}

TEST(NLevelOrderBookModel, ADeltaThatNamesAPriceTwiceKeepsEveryLevelThatFits)
{
  ASSERT_NO_FATAL_FAILURE(runDeltaRule<16>(3000, /*twice=*/true));
  ASSERT_NO_FATAL_FAILURE(runDeltaRule<64>(3000, /*twice=*/true));
}
