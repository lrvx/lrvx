/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * Differential test: drive NLevelOrderBook and two std::map with the same random
 * updates and require every reader to agree after each of them. The book keeps
 * the levels near the best price in a flat array and the rest beside it, and the
 * bookkeeping that this takes is where its defects live. The maps have neither a
 * window nor an index, so what they hold is what the feed said.
 */

#include "lrvx/book/events/book_update_event.h"
#include "lrvx/book/nlevel_order_book.h"
#include "lrvx/common.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <memory_resource>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

constexpr int64_t kMaxRaw = std::numeric_limits<int64_t>::max();

using ModelSide = std::map<int64_t, int64_t>;             // tick -> raw quantity
using Ladder = std::vector<std::pair<int64_t, int64_t>>;  // the same, best first

// What the feed said, and nothing else: one map for each side.
class Reference
{
 public:
  explicit Reference(int64_t tickRaw) : _tickRaw(tickRaw) {}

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
    if (up.type == BookUpdateType::SNAPSHOT)
    {
      clear();
    }
    for (const bool ask : {false, true})
    {
      for (const auto& [price, qty] : ask ? up.asks : up.bids)
      {
        const int64_t tick = tickOf(price.raw(), ask);
        if (qty.isZero())
        {
          _sides[ask].erase(tick);
        }
        else
        {
          _sides[ask][tick] = qty.raw();
        }
      }
    }
  }

  void clear()
  {
    _sides[0].clear();
    _sides[1].clear();
  }

  int64_t tickRaw() const { return _tickRaw; }
  const ModelSide& side(bool ask) const { return _sides[ask]; }

  int64_t at(int64_t tick, bool ask) const
  {
    const auto it = _sides[ask].find(tick);
    return it == _sides[ask].end() ? 0 : it->second;
  }

  std::optional<int64_t> best(bool ask) const
  {
    if (_sides[ask].empty())
    {
      return std::nullopt;
    }
    return ask ? _sides[ask].begin()->first : _sides[ask].rbegin()->first;
  }

  Ladder ladder(bool ask) const
  {
    return ask ? Ladder(_sides[ask].begin(), _sides[ask].end())
               : Ladder(_sides[ask].rbegin(), _sides[ask].rend());
  }

 private:
  int64_t _tickRaw;
  ModelSide _sides[2];  // bids, asks
};

struct Random
{
  explicit Random(uint64_t seed) : engine(seed) {}

  int64_t below(int64_t n) { return static_cast<int64_t>(engine() % static_cast<uint64_t>(n)); }
  bool percent(int64_t p) { return below(100) < p; }

  template <size_t N>
  int64_t oneOf(const int64_t (&values)[N])
  {
    return values[static_cast<size_t>(below(static_cast<int64_t>(N)))];
  }

  std::mt19937_64 engine;
};

bool sumFits(int64_t a, int64_t b)
{
  return b > 0 ? a <= kMaxRaw - b : a >= -kMaxRaw - b;
}

int64_t saturatingAdd(int64_t a, int64_t b)
{
  return sumFits(a, b) ? a + b : b > 0 ? kMaxRaw
                                       : -kMaxRaw;
}

// The first tick of the window of each side, as far as the book lets one see it.
using WindowStarts = int64_t[2];

// Updates of a market that rests, walks, jumps and comes back. Its depth, its
// spread and its pace change from one stretch of the feed to the next, from a
// part of the window to many windows.
class Feed
{
 public:
  Feed(uint64_t seed, int64_t window, int64_t tickRaw, int64_t start)
      : _random(seed),
        _window(window),
        _tickRaw(tickRaw),
        _maxTick(kMaxRaw / tickRaw),
        _market(onTheScale(start)),
        _home(_market)
  {
  }

  void next(BookUpdate& up, const Reference& book, const WindowStarts& starts)
  {
    if (_stepsLeft-- == 0)
    {
      changePace();
    }
    move();
    up.bids.clear();
    up.asks.clear();
    const bool full = book.side(false).size() > kMostLevels || book.side(true).size() > kMostLevels;
    if (full || _random.percent(6))
    {
      up.type = BookUpdateType::SNAPSHOT;
      snapshot(up);
    }
    else
    {
      up.type = BookUpdateType::DELTA;
      delta(up, book, starts);
    }
    if (_random.percent(6))
    {
      repeatAPrice(up);
    }
    if (_random.percent(1))
    {
      up.type = BookUpdateType::TOP_OF_BOOK;
    }
  }

 private:
  static constexpr size_t kMostLevels = 700;

  int64_t onTheScale(int64_t tick) const { return std::clamp(tick, -_maxTick, _maxTick); }

  // `distance` ticks behind the touch of a side; in front of it when negative.
  int64_t behind(bool ask, int64_t distance) const
  {
    const int64_t touch = ask ? saturatingAdd(_market, _spread) : _market;
    return onTheScale(saturatingAdd(touch, ask ? distance : -distance));
  }

  void changePace()
  {
    const int64_t w = _window;
    _stepsLeft = 20 + _random.below(80);
    _depth = 1 + _random.oneOf({w / 4, w / 2, w - 1, w, w + 1, 2 * w, 5 * w, 40 * w});
    _spread = _random.oneOf({-w / 2 - 1, -1, 0, 1, 1, 2, 3, w / 2, w - 1, w, w + 1, 2 * w, 10 * w});
    _pace = _random.oneOf({0, 0, 1, -1, 3, -3, w / 8 + 1, -w / 8 - 1, w + 1, -w - 1});
    _removePercent = _random.oneOf({10, 20, 40, 80});
    _leavesDepthBehind = _random.percent(40);
    _absent = _random.percent(92) ? -1 : static_cast<int>(_random.below(2));
  }

  void move()
  {
    if (_random.percent(80))
    {
      _market = onTheScale(saturatingAdd(_market, _pace));
    }
    if (_random.percent(3))
    {
      const int64_t jump = _random.oneOf({_window / 2 + 1, _window, 3 * _window, 100 * _window});
      _market = _random.percent(50)
                    ? _home
                    : onTheScale(saturatingAdd(_market, _random.percent(50) ? jump : -jump));
    }
  }

  void snapshot(BookUpdate& up)
  {
    for (const bool ask : {false, true})
    {
      if (_absent == static_cast<int>(ask) || _random.percent(4))
      {
        continue;
      }
      std::vector<int64_t> distances;
      const int64_t count =
          _random.percent(75) ? 1 + _random.below(12) : 1 + _random.below(std::min<int64_t>(3 * _window, 640));
      const int64_t step = _random.oneOf({0, 0, 1, 1, 2, _window / 8 + 1, _window});
      for (int64_t i = 0; i < count; ++i)
      {
        distances.push_back(step == 0 ? _random.below(_depth) : i * step);
      }
      if (_random.percent(50))
      {
        std::shuffle(distances.begin(), distances.end(), _random.engine);
      }
      else if (_random.percent(50))
      {
        std::reverse(distances.begin(), distances.end());
      }
      for (const int64_t distance : distances)
      {
        push(up, ask, behind(ask, distance), _random.percent(4));
      }
    }
  }

  void delta(BookUpdate& up, const Reference& book, const WindowStarts& starts)
  {
    for (const bool ask : {false, true})
    {
      const Ladder held = book.ladder(ask);
      size_t gone = 0;  // levels removed from the best one on
      if (!_leavesDepthBehind)
      {
        const int64_t touch = behind(ask, 0);
        while (gone < held.size() && (ask ? held[gone].first < touch : held[gone].first > touch))
        {
          ++gone;
        }
      }
      if (_absent == static_cast<int>(ask) || _random.percent(2))
      {
        gone = held.size();
      }
      else if (_random.percent(6))
      {
        gone = std::min(held.size(), gone + 1 + static_cast<size_t>(_random.below(4)));
      }
      else if (_random.percent(3))
      {
        // All that a window from the best level on can hold.
        while (gone < held.size() && within(held[0].first, held[gone].first, _window))
        {
          ++gone;
        }
      }
      for (size_t i = 0; i < gone; ++i)
      {
        push(up, ask, held[i].first, true);
      }
      if (gone == held.size() && _absent != static_cast<int>(ask) && _random.percent(75))
      {
        for (int64_t left = 1 + _random.below(10); left > 0; --left)
        {
          push(up, ask, behind(ask, _random.below(_depth)), false);
        }
      }
      if (_outlier[ask] && _random.percent(25))
      {
        push(up, ask, *_outlier[ask], true);
        _outlier[ask].reset();
      }
      else if (!_outlier[ask] && _random.percent(3))
      {
        _outlier[ask] = behind(ask, -_window / 2 - _random.below(20 * _window));
        push(up, ask, *_outlier[ask], false);
      }
    }

    const int64_t count = _random.percent(95)
                              ? _random.below(6)
                              : _random.below(std::min<int64_t>(2 * _window, 200)) + 1;
    for (int64_t i = 0; i < count; ++i)
    {
      const bool ask = _absent < 0 ? _random.percent(50) : _absent == 0;
      push(up, ask, tickOfInterest(book, ask, starts[ask]), _random.percent(_removePercent));
    }
  }

  static bool within(int64_t a, int64_t b, int64_t distance)
  {
    return std::max(a, b) <= saturatingAdd(std::min(a, b), distance);
  }

  int64_t tickOfInterest(const Reference& book, bool ask, int64_t start)
  {
    const std::optional<int64_t> best = book.best(ask);
    const int64_t w = _window;
    switch (_random.below(12))
    {
      case 0:
      case 1:
        return behind(ask, _random.below(_depth));
      case 2:
      case 3:
      case 4:
      {
        if (!best)
        {
          break;
        }
        const ModelSide& side = book.side(ask);
        const auto held = side.lower_bound(behind(ask, _random.below(_depth)));
        return held == side.end() ? side.begin()->first : held->first;
      }
      case 5:
        // Both ends of the window and one tick past them.
        return onTheScale(saturatingAdd(start, _random.oneOf({-1, 0, w - 1, w})));
      case 6:
        if (!best)
        {
          break;
        }
        return onTheScale(saturatingAdd(
            *best, _random.oneOf({-w - 1, -w, 1 - w, -w / 2, -w / 4, -1, 1, w / 4, w / 2, w - 1, w,
                                  w + 1})));
      case 7:
        if (_random.percent(80))
        {
          break;
        }
        return _random.oneOf({_maxTick, -_maxTick, 0, _maxTick - _random.below(_maxTick),
                              _random.below(_maxTick) - _maxTick});
      default:
        break;
    }
    return behind(ask, _random.below(8) - 1);
  }

  void repeatAPrice(BookUpdate& up)
  {
    auto& levels = _random.percent(50) ? up.asks : up.bids;
    if (levels.empty())
    {
      return;
    }
    const auto at = static_cast<size_t>(_random.below(static_cast<int64_t>(levels.size())));
    const BookLevel again{levels[at].price, quantity(_random.percent(50))};
    levels.insert(_random.percent(50) ? levels.begin() : levels.end(), again);
  }

  Quantity quantity(bool remove)
  {
    if (remove)
    {
      return Quantity{};
    }
    const int64_t size = _random.percent(5) ? 1000000000000 - _random.below(900)
                                            : _random.below(900) + 1;
    return Quantity::fromRaw(_random.percent(3) ? -size : size);
  }

  void push(BookUpdate& up, bool ask, int64_t tick, bool remove)
  {
    // On the tick, or anywhere between it and the next one in front of a side.
    int64_t off = _random.percent(70) ? 0 : _random.oneOf({_tickRaw - 1, _random.below(_tickRaw)});
    if (tick == (ask ? -_maxTick : _maxTick))
    {
      off = 0;
    }
    (ask ? up.asks : up.bids)
        .push_back({Price::fromRaw(tick * _tickRaw + (ask ? -off : off)), quantity(remove)});
  }

  Random _random;
  int64_t _window;
  int64_t _tickRaw;
  int64_t _maxTick;
  int64_t _market;  // the tick of the best bid
  int64_t _home;    // where the market comes back to after a jump
  int64_t _spread{1};
  int64_t _depth{1};
  int64_t _pace{0};
  int64_t _removePercent{50};
  int64_t _stepsLeft{0};
  bool _leavesDepthBehind{false};
  int _absent{-1};  // the side that the feed does not quote
  std::optional<int64_t> _outlier[2];
};

template <typename... Parts>
std::string text(const Parts&... parts)
{
  std::ostringstream out;
  (out << ... << parts);
  return out.str();
}

// Where to look up a quantity: levels of the book, their neighbours, what the
// last update named, and the ends of the window.
struct Lookups
{
  std::vector<int64_t> prices[2];

  void collect(const Reference& book, const BookUpdate& up, const WindowStarts& starts,
               int64_t window, Random& random)
  {
    const int64_t maxTick = kMaxRaw / book.tickRaw();
    for (const bool ask : {false, true})
    {
      prices[ask].clear();
      const auto add = [&](int64_t tick)
      {
        if (tick >= -maxTick && tick <= maxTick)
        {
          prices[ask].push_back(tick * book.tickRaw());
        }
      };
      const ModelSide& side = book.side(ask);
      const auto step = static_cast<int64_t>(1 + side.size() / 24);
      int64_t skip = random.below(step);
      for (auto it = side.begin(); it != side.end(); ++it)
      {
        if (skip-- == 0)
        {
          add(saturatingAdd(it->first, -1));
          add(it->first);
          add(saturatingAdd(it->first, 1));
          skip = step - 1;
        }
      }
      for (const auto& level : ask ? up.asks : up.bids)
      {
        prices[ask].push_back(level.price.raw());
        // The other side can hold the same tick.
        if (prices[!ask].size() < 200)
        {
          prices[!ask].push_back(level.price.raw());
        }
      }
      for (const int64_t offset : {int64_t{-1}, int64_t{0}, window - 1, window})
      {
        add(saturatingAdd(starts[ask], offset));
      }
      add(random.below(maxTick));
      add(-random.below(maxTick));
    }
  }
};

struct Consumed
{
  int64_t filledRaw{0};
  int64_t notionalRaw{0};
  bool fits{true};  // the notional is within int64_t
};

Consumed consume(const Ladder& ladder, int64_t tickRaw, int64_t needRaw)
{
  Consumed out;
  int64_t rem = needRaw;
#if LRVX_HAS_NATIVE_INT128
  __int128_t notional = 0;
#endif
  for (const auto& [tick, qty] : ladder)
  {
    if (rem <= 0)
    {
      break;
    }
    const int64_t take = std::min(qty, rem);
#if LRVX_HAS_NATIVE_INT128
    notional += static_cast<__int128_t>(take) * (tick * tickRaw);
#endif
    rem -= take;
  }
  out.filledRaw = needRaw - rem;
#if LRVX_HAS_NATIVE_INT128
  notional /= Volume::Scale;
  const __int128_t lowest = std::numeric_limits<int64_t>::min();
  out.fits = notional >= lowest && notional <= kMaxRaw;
  out.notionalRaw = static_cast<int64_t>(std::clamp<__int128_t>(notional, lowest, kMaxRaw));
#else
  (void)tickRaw;
#endif
  return out;
}

template <size_t Levels>
std::string differenceInConsume(const NLevelOrderBook<Levels>& book, const Ladder& ladder,
                                int64_t tickRaw, bool ask, Random& random)
{
  int64_t depth = 0;
  for (const auto& [tick, qty] : ladder)
  {
    depth += std::max<int64_t>(qty, 0);
  }
  for (const int64_t need : {int64_t{0}, int64_t{1}, random.below(depth + 1), depth, depth + 1})
  {
    const Consumed want = consume(ladder, tickRaw, need);
#if LRVX_SCALE_CHECKS
    if (!want.fits)
    {
      continue;  // asserts instead of saturating
    }
#endif
    const Quantity quantity = Quantity::fromRaw(need);
    const auto [filled, notional] = ask ? book.consumeAsks(quantity) : book.consumeBids(quantity);
    if (filled.raw() != want.filledRaw)
    {
      return text("consume ", need, ": filled ", filled.raw(), ", want ", want.filledRaw);
    }
#if LRVX_HAS_NATIVE_INT128
    if (notional.raw() != want.notionalRaw)
    {
      return text("consume ", need, ": notional ", notional.raw(), ", want ", want.notionalRaw);
    }
#endif
  }
  return {};
}

template <size_t Levels>
std::string differenceInLevels(const NLevelOrderBook<Levels>& book, const Ladder& ladder,
                               int64_t tickRaw, bool ask, Random& random)
{
  const auto held = static_cast<int64_t>(ladder.size());
  for (const int64_t n : {int64_t{0}, int64_t{1}, random.below(held + 2), held + 3})
  {
    const auto count = static_cast<size_t>(n);
    const auto got = ask ? book.getAskLevels(count) : book.getBidLevels(count);
    const size_t want = std::min(count, ladder.size());
    if (got.size() != want)
    {
      return text("best ", n, " levels: ", got.size(), ", want ", want);
    }
    for (size_t i = 0; i < want; ++i)
    {
      if (got[i].price.raw() != ladder[i].first * tickRaw ||
          got[i].quantity.raw() != ladder[i].second)
      {
        return text("level ", i, " of the best ", n, ": ", got[i].quantity.raw(), " at ",
                    got[i].price.raw(), ", want ", ladder[i].second, " at ",
                    ladder[i].first * tickRaw);
      }
    }
  }
  return {};
}

// Everything that a reader of the book can ask, and the first answer that is not
// the one of the reference. Empty when there is none.
template <size_t Levels>
std::string difference(const NLevelOrderBook<Levels>& book, const Reference& reference,
                       const Lookups& lookups, Random& random)
{
  const int64_t tickRaw = reference.tickRaw();
  for (const bool ask : {false, true})
  {
    const char* name = ask ? "asks: " : "bids: ";
    const auto want = reference.best(ask);
    const auto best = ask ? book.bestAsk() : book.bestBid();
    const auto slot = ask ? book.bestAskIndex() : book.bestBidIndex();
    if (best.has_value() != want.has_value() || (best && best->raw() != *want * tickRaw))
    {
      return text(name, "best ", best ? text(best->raw()) : "none", ", want ",
                  want ? text(*want * tickRaw) : "none");
    }
    if (slot.has_value() != want.has_value())
    {
      return text(name, "slot of the best ", slot ? text(*slot) : "none", " of ", Levels);
    }
    for (const int64_t price : lookups.prices[ask])
    {
      const Price at = Price::fromRaw(price);
      const int64_t got = (ask ? book.askAtPrice(at) : book.bidAtPrice(at)).raw();
      const int64_t held = reference.at(reference.tickOf(price, ask), ask);
      if (got != held)
      {
        return text(name, got, " at price ", price, ", want ", held);
      }
    }
    const Ladder ladder = reference.ladder(ask);
    std::string found = differenceInLevels(book, ladder, tickRaw, ask, random);
    if (found.empty())
    {
      found = differenceInConsume(book, ladder, tickRaw, ask, random);
    }
    if (!found.empty())
    {
      return name + found;
    }
  }

  const auto bid = reference.best(false);
  const auto ask = reference.best(true);
  if (book.isCrossed() != (bid && ask && *bid >= *ask))
  {
    return text("isCrossed ", book.isCrossed());
  }
  if (!bid || !ask)
  {
    return book.spread() || book.mid() ? "spread or mid of a book without both sides" : "";
  }
  const int64_t bidRaw = *bid * tickRaw;
  const int64_t askRaw = *ask * tickRaw;
  // A difference or a sum past the ends of int64_t is no value to compare with.
  if (sumFits(askRaw, -bidRaw))
  {
    const auto spread = book.spread();
    if (!spread || spread->raw() != askRaw - bidRaw)
    {
      return text("spread ", spread ? text(spread->raw()) : "none", ", want ", askRaw - bidRaw);
    }
  }
  if (sumFits(*bid, *ask))
  {
    // Exact, and a half of a raw unit goes towards zero.
    const bool bidNearer = std::abs(bidRaw) < std::abs(askRaw);
    const int64_t want = std::midpoint(bidNearer ? bidRaw : askRaw, bidNearer ? askRaw : bidRaw);
    const auto mid = book.mid();
    if (!mid || mid->raw() != want)
    {
      return text("mid ", mid ? text(mid->raw()) : "none", ", want ", want);
    }
  }
  return {};
}

std::vector<std::string> words(const std::string& line)
{
  std::istringstream in(line);
  return {std::istream_iterator<std::string>(in), std::istream_iterator<std::string>()};
}

// The table that dump() prints, word by word: a title with the spread and the
// middle, the heads of the columns, and a row for every rank of the two sides.
template <size_t Levels>
std::string differenceInDump(const NLevelOrderBook<Levels>& book, const Reference& reference,
                             size_t rows)
{
  constexpr int kPrecision = 8;
  const auto number = [](double value)
  {
    char out[64];
    std::snprintf(out, sizeof(out), "%.*f", kPrecision, value);
    return std::string(out);
  };
  const auto price = [&](int64_t tick)
  { return Price::fromRaw(tick * reference.tickRaw()).toDouble(); };

  std::vector<std::string> want = {"tick=" + number(price(1)), "baseIndex="};
  const auto bid = reference.best(false);
  const auto ask = reference.best(true);
  if (bid && ask)
  {
    want.push_back("spread=" + number(price(*ask) - price(*bid)));
    want.push_back("mid=" + number((price(*ask) + price(*bid)) * 0.5));
  }
  for (const char* head : {"ASK_QTY", "ASK_PX", "\xe2\x94\x82", "BID_PX", "BID_QTY"})
  {
    want.push_back(head);
  }
  const Ladder asks = reference.ladder(true);
  const Ladder bids = reference.ladder(false);
  for (size_t i = 0; i < std::min(rows, std::max(asks.size(), bids.size())); ++i)
  {
    const auto quantityOf = [&](const Ladder& side)
    { return i < side.size() ? number(Quantity::fromRaw(side[i].second).toDouble()) : "-"; };
    const auto priceOf = [&](const Ladder& side)
    { return i < side.size() ? number(price(side[i].first)) : "-"; };
    for (const auto& word : {quantityOf(asks), priceOf(asks), std::string("\xe2\x94\x82"),
                             priceOf(bids), quantityOf(bids)})
    {
      want.push_back(word);
    }
  }

  std::ostringstream out;
  book.dump(out, rows, kPrecision, kPrecision);
  std::vector<std::string> got = words(out.str());
  if (got.size() > 1)
  {
    got[1].resize(std::min(got[1].size(), want[1].size()));  // the number is the book's own
  }
  if (got == want)
  {
    return {};
  }
  const auto [g, w] = std::mismatch(got.begin(), got.end(), want.begin(), want.end());
  return text("dump of ", rows, " rows: word ", g - got.begin(), " is ",
              g == got.end() ? "missing" : *g, ", want ", w == want.end() ? "none" : *w);
}

// Runs one feed through a book of `Levels` slots and through the reference.
template <size_t Levels>
void followFeed(int64_t tickRaw, int64_t startTick, int steps, uint64_t seed = 1)
{
  using Book = NLevelOrderBook<Levels>;
  constexpr auto kWindow = static_cast<int64_t>(Levels);
  // Copies of a book this large would take most of the time.
  constexpr int kClearEvery = Levels > 1000 ? 8 : 1;

  auto book = std::make_unique<Book>(Price::fromRaw(tickRaw));
  auto copy = std::make_unique<Book>(Price::fromRaw(tickRaw));
  const auto cleared = std::make_unique<Book>(Price::fromRaw(tickRaw));
  Reference reference{tickRaw};
  const Reference empty{tickRaw};
  Feed feed(seed * 1000003 + Levels, kWindow, tickRaw, startTick);
  Random random(seed);
  BookUpdateEvent ev(std::pmr::get_default_resource());
  Lookups lookups;
  WindowStarts starts = {startTick, startTick};

  for (int step = 0; step < steps; ++step)
  {
    const auto where = [&]
    {
      return text("window ", Levels, ", raw tick ", tickRaw, ", start ", startTick, ", seed ", seed,
                  ", step ", step);
    };

    feed.next(ev.update, reference, starts);
    if (random.percent(1))
    {
      book->clear();
      reference.clear();
    }
    else
    {
      book->applyBookUpdate(ev);
      reference.apply(ev.update);
    }
    for (const bool ask : {false, true})
    {
      const auto slot = ask ? book->bestAskIndex() : book->bestBidIndex();
      if (const auto best = reference.best(ask); best && slot && *slot < Levels)
      {
        starts[ask] = saturatingAdd(*best, -static_cast<int64_t>(*slot));
      }
    }
    lookups.collect(reference, ev.update, starts, kWindow, random);
    ASSERT_EQ(difference(*book, reference, lookups, random), "") << where();

    if (step % kClearEvery == 0)
    {
      *cleared = *book;
      cleared->clear();
      ASSERT_EQ(difference(*cleared, empty, lookups, random), "") << "after clear(), " << where();
    }
    if (step % 16 == 0)
    {
      for (const size_t rows : {size_t{1}, size_t{20}, size_t{512}})
      {
        ASSERT_EQ(differenceInDump(*book, reference, rows), "") << where();
      }
    }
    if (step % 8 == 0)
    {
      // A copy goes its own way, and either of the two can be the book from here.
      *copy = *book;
      Reference copied = reference;
      feed.next(ev.update, copied, starts);
      copy->applyBookUpdate(ev);
      copied.apply(ev.update);
      ASSERT_EQ(difference(*book, reference, lookups, random), "") << "after a copy, " << where();
      lookups.collect(copied, ev.update, starts, kWindow, random);
      ASSERT_EQ(difference(*copy, copied, lookups, random), "") << "in a copy, " << where();
      if (random.percent(50))
      {
        std::swap(book, copy);
        reference = std::move(copied);
      }
    }
  }
}

// Around zero, an ordinary market, one of negative prices, both ends of the scale.
std::vector<int64_t> startsFor(int64_t tickRaw)
{
  const int64_t maxTick = kMaxRaw / tickRaw;
  return {0, std::min<int64_t>(600000, maxTick / 2), -std::min<int64_t>(600000, maxTick / 2),
          maxTick, -maxTick};
}

// 1 and 3 raw units, 0.01 and 0.1.
constexpr int64_t kTickSizes[] = {1, 3, 1000000, 10000000};

template <size_t Levels>
void followFeeds(int steps)
{
  uint64_t seed = 0;
  for (const int64_t tickRaw : kTickSizes)
  {
    for (const int64_t start : startsFor(tickRaw))
    {
      ASSERT_NO_FATAL_FAILURE(followFeed<Levels>(tickRaw, start, steps, ++seed));
    }
  }
}

// A book of tens of thousands of levels on each side, spread over several times the
// widest window, so that most of them are beside it. The feeds above hold some
// hundreds of levels.
template <size_t Levels>
class DeepBook
{
 public:
  enum class Order
  {
    BestFirst,
    WorstFirst,
    Shuffled
  };

  DeepBook(int64_t tickRaw, int64_t bid, int64_t ask, uint64_t seed)
      : _tickRaw(tickRaw),
        _touch{bid, ask},
        _book(Price::fromRaw(tickRaw)),
        _reference(tickRaw),
        _random(seed)
  {
  }

  // `count` levels of each side, up to 9 ticks apart.
  void snapshot(int64_t count, Order order)
  {
    for (const bool ask : {false, true})
    {
      for (const int64_t distance : distances(count, order))
      {
        push(ask, behind(ask, distance), quantity());
      }
    }
    send(BookUpdateType::SNAPSHOT);
  }

  // The same in deltas of 500 levels a side.
  void addByDeltas(int64_t count, Order order)
  {
    const std::vector<int64_t> all = distances(count, order);
    for (size_t i = 0; i < all.size(); ++i)
    {
      for (const bool ask : {false, true})
      {
        push(ask, behind(ask, all[i]), quantity());
      }
      if (i % 500 == 499 || i + 1 == all.size())
      {
        ASSERT_NO_FATAL_FAILURE(send(BookUpdateType::DELTA));
      }
    }
  }

  // Sets and removals over the whole depth.
  void change(int64_t count)
  {
    for (int64_t i = 0; i < count; ++i)
    {
      const bool ask = _random.percent(50);
      const ModelSide& side = _reference.side(ask);
      const int64_t tick = behind(ask, _random.below(_depth));
      const auto held = side.lower_bound(tick);
      const bool known = held != side.end() && _random.percent(70);
      push(ask, known ? held->first : tick, _random.percent(50) ? quantity() : 0);
    }
    send(BookUpdateType::DELTA);
  }

  // A side gets a level `distance` ticks in front of its best one, or loses all
  // that are less than that far behind it.
  void moveTouch(bool ask, int64_t distance, bool rises)
  {
    const std::optional<int64_t> best = _reference.best(ask);
    if (!best)
    {
      return;
    }
    if (rises)
    {
      push(ask, saturatingAdd(*best, ask ? -distance : distance), quantity());
    }
    else
    {
      for (const auto& [tick, qty] : _reference.ladder(ask))
      {
        if ((ask ? tick - *best : *best - tick) >= distance)
        {
          break;
        }
        push(ask, tick, 0);
      }
    }
    send(BookUpdateType::DELTA);
  }

  // In deltas of 700 levels, in no order.
  void removeAll()
  {
    for (const bool ask : {false, true})
    {
      Ladder left = _reference.ladder(ask);
      std::shuffle(left.begin(), left.end(), _random.engine);
      for (size_t i = 0; i < left.size(); ++i)
      {
        push(ask, left[i].first, 0);
        if (i % 700 == 699 || i + 1 == left.size())
        {
          ASSERT_NO_FATAL_FAILURE(send(BookUpdateType::DELTA));
        }
      }
    }
  }

  // Every level, and everything else that a reader can ask.
  void expectEqual(const std::string& where)
  {
    Lookups lookups;
    lookups.collect(_reference, _ev.update, _touch, 32768, _random);
    ASSERT_EQ(difference(_book, _reference, lookups, _random), "") << where;
    for (const bool ask : {false, true})
    {
      for (const auto& [tick, qty] : _reference.side(ask))
      {
        ASSERT_EQ(at(ask, tick), qty) << where << ", " << nameOf(ask) << " at tick " << tick;
      }
    }
  }

  size_t levels(bool ask) const { return _reference.side(ask).size(); }

 private:
  static const char* nameOf(bool ask) { return ask ? "ask" : "bid"; }

  std::vector<int64_t> distances(int64_t count, Order order)
  {
    std::vector<int64_t> out;
    _depth = 0;
    for (int64_t i = 0; i < count; ++i)
    {
      out.push_back(_depth);
      _depth += 1 + _random.below(9);
    }
    if (order == Order::WorstFirst)
    {
      std::reverse(out.begin(), out.end());
    }
    else if (order == Order::Shuffled)
    {
      std::shuffle(out.begin(), out.end(), _random.engine);
    }
    return out;
  }

  int64_t behind(bool ask, int64_t distance) const
  {
    return saturatingAdd(_touch[ask], ask ? distance : -distance);
  }

  int64_t quantity() { return 1 + _random.below(900); }

  int64_t at(bool ask, int64_t tick) const
  {
    const Price price = Price::fromRaw(tick * _tickRaw);
    return (ask ? _book.askAtPrice(price) : _book.bidAtPrice(price)).raw();
  }

  void push(bool ask, int64_t tick, int64_t qty)
  {
    (ask ? _ev.update.asks : _ev.update.bids)
        .push_back({Price::fromRaw(tick * _tickRaw), Quantity::fromRaw(qty)});
  }

  // Applies what was pushed and compares the best price and every level it names.
  void send(BookUpdateType type)
  {
    BookUpdate& up = _ev.update;
    up.type = type;
    _book.applyBookUpdate(_ev);
    _reference.apply(up);
    for (const bool ask : {false, true})
    {
      const auto best = ask ? _book.bestAsk() : _book.bestBid();
      const auto want = _reference.best(ask);
      ASSERT_EQ(best.has_value(), want.has_value()) << nameOf(ask);
      ASSERT_EQ(best.value_or(Price{}).raw(), want.value_or(0) * _tickRaw) << nameOf(ask);
      for (const auto& [price, qty] : ask ? up.asks : up.bids)
      {
        const int64_t tick = price.raw() / _tickRaw;
        ASSERT_EQ(at(ask, tick), _reference.at(tick, ask)) << nameOf(ask) << " at tick " << tick;
      }
    }
    up.bids.clear();
    up.asks.clear();
  }

  int64_t _tickRaw;
  WindowStarts _touch;  // of the bids and of the asks; they may well be crossed
  int64_t _depth{0};
  NLevelOrderBook<Levels> _book;
  Reference _reference;
  Random _random;
  BookUpdateEvent _ev{std::pmr::get_default_resource()};
};

struct DeepMarket
{
  int64_t tickRaw;
  int64_t bid;
  int64_t ask;
};

// An ordinary market, and sides that begin or end at an end of the price range.
constexpr DeepMarket kDeepMarkets[] = {{1000000, 600000, 600001},
                                       {1, kMaxRaw - 60000, -kMaxRaw + 60000},
                                       {1, -kMaxRaw + 50000, kMaxRaw - 50000}};

}  // namespace

// A long run of small deltas around a market that does not move.
TEST(NLevelOrderBookModel, MatchesReferenceModelOverRandomDeltas)
{
  constexpr int64_t kTickRaw = 1000000;  // 0.01
  constexpr int64_t kMidTick = 1000000;  // 10000.00
  constexpr int64_t kSpan = 200;         // of levels on each side
  constexpr int kDeltas = 300000;

  NLevelOrderBook<512> book{Price::fromRaw(kTickRaw)};
  Reference reference{kTickRaw};

  std::byte buf[8192];
  std::pmr::monotonic_buffer_resource res(buf, sizeof(buf));
  BookUpdateEvent ev(&res);

  ev.update.type = BookUpdateType::SNAPSHOT;
  for (int64_t k = 0; k < 5; ++k)
  {
    const Quantity qty = Quantity::fromDouble(1.0 + static_cast<double>(k));
    ev.update.bids.push_back({Price::fromRaw((kMidTick - 1 - k) * kTickRaw), qty});
    ev.update.asks.push_back({Price::fromRaw((kMidTick + 1 + k) * kTickRaw), qty});
  }
  book.applyBookUpdate(ev);
  reference.apply(ev.update);

  Random random(0x5EEDB05Full);
  for (int step = 0; step < kDeltas; ++step)
  {
    ev.update.type = BookUpdateType::DELTA;
    ev.update.bids.clear();
    ev.update.asks.clear();
    for (int64_t left = 1 + random.below(3); left > 0; --left)
    {
      const bool ask = random.percent(50);
      const int64_t offset = 1 + random.below(kSpan);
      const int64_t qty = random.below(4) == 0 ? 0 : 1 + random.below(5000000);
      (ask ? ev.update.asks : ev.update.bids)
          .push_back({Price::fromRaw((kMidTick + (ask ? offset : -offset)) * kTickRaw),
                      Quantity::fromRaw(qty)});
    }
    book.applyBookUpdate(ev);
    reference.apply(ev.update);

    const auto wantBid = reference.best(false);
    const auto wantAsk = reference.best(true);
    ASSERT_TRUE(wantBid && wantAsk) << "step " << step;
    ASSERT_EQ(book.bestBid().value_or(Price{}).raw(), *wantBid * kTickRaw) << "step " << step;
    ASSERT_EQ(book.bestAsk().value_or(Price{}).raw(), *wantAsk * kTickRaw) << "step " << step;
    ASSERT_EQ(book.spread()->raw(), (*wantAsk - *wantBid) * kTickRaw) << "step " << step;
    ASSERT_EQ(book.mid()->raw(), (*wantBid + *wantAsk) * kTickRaw / 2) << "step " << step;
    ASSERT_FALSE(book.isCrossed()) << "step " << step;

    if (random.below(64) == 0)
    {
      for (const bool ask : {false, true})
      {
        const Ladder ladder = reference.ladder(ask);
        ASSERT_EQ(differenceInConsume(book, ladder, kTickRaw, ask, random), "") << "step " << step;
      }
      const int64_t probe = kMidTick - 1 - random.below(kSpan);
      ASSERT_EQ(book.bidAtPrice(Price::fromRaw(probe * kTickRaw)).raw(), reference.at(probe, false))
          << "step " << step;
    }
  }
}

// Every state of so small a window comes up within a few updates.
TEST(NLevelOrderBookModel, FollowsAnyFeedWithWindowsOfOneToThreeTicks)
{
  ASSERT_NO_FATAL_FAILURE(followFeeds<1>(700));
  ASSERT_NO_FATAL_FAILURE(followFeeds<2>(700));
  ASSERT_NO_FATAL_FAILURE(followFeeds<3>(700));
}

TEST(NLevelOrderBookModel, FollowsAnyFeedWithSmallWindows)
{
  ASSERT_NO_FATAL_FAILURE(followFeeds<16>(1000));
  ASSERT_NO_FATAL_FAILURE(followFeeds<64>(1000));
  ASSERT_NO_FATAL_FAILURE(followFeeds<100>(1000));
}

TEST(NLevelOrderBookModel, FollowsAnyFeedWithTheWindowOfASymbolContext)
{
  ASSERT_NO_FATAL_FAILURE(followFeeds<512>(700));
  ASSERT_NO_FATAL_FAILURE(followFeeds<1000>(300));
}

TEST(NLevelOrderBookModel, FollowsAnyFeedWithLargeWindows)
{
  ASSERT_NO_FATAL_FAILURE(followFeeds<8192>(100));
  ASSERT_NO_FATAL_FAILURE(followFeed<100000>(kTickSizes[3], 600000, 100));
  ASSERT_NO_FATAL_FAILURE(followFeed<100000>(kTickSizes[0], kMaxRaw, 100));
}

// From ticks whose window is as wide as the whole scale of a price to the
// largest tick there is, where three prices are left.
TEST(NLevelOrderBookModel, FollowsAnyFeedWithHugeTicks)
{
  uint64_t seed = 0;
  for (const int64_t tickRaw :
       {int64_t{1} << 53, kMaxRaw / 512, kMaxRaw / 512 + 1, kMaxRaw / 63, kMaxRaw / 5, kMaxRaw / 3,
        kMaxRaw / 2, kMaxRaw / 2 + 1, kMaxRaw - 1, kMaxRaw})
  {
    for (const int64_t start : startsFor(tickRaw))
    {
      ++seed;
      ASSERT_NO_FATAL_FAILURE(followFeed<2>(tickRaw, start, 150, seed));
      ASSERT_NO_FATAL_FAILURE(followFeed<3>(tickRaw, start, 150, seed));
      ASSERT_NO_FATAL_FAILURE(followFeed<64>(tickRaw, start, 150, seed));
      ASSERT_NO_FATAL_FAILURE(followFeed<512>(tickRaw, start, 150, seed));
    }
  }
}

// The market falls and rises through a deep book by a tick and by whole windows.
TEST(NLevelOrderBookModel, FollowsADeepFeed)
{
  using Book = DeepBook<512>;
  uint64_t seed = 0;
  for (const auto& [tickRaw, bid, ask] : kDeepMarkets)
  {
    for (const auto order : {Book::Order::BestFirst, Book::Order::WorstFirst, Book::Order::Shuffled})
    {
      SCOPED_TRACE(text("raw tick ", tickRaw, ", bid at ", bid, ", order ", static_cast<int>(order)));
      const auto book = std::make_unique<Book>(tickRaw, bid, ask, ++seed);
      ASSERT_NO_FATAL_FAILURE(book->snapshot(20000, order));
      ASSERT_NO_FATAL_FAILURE(book->expectEqual("after the snapshot"));
      for (const bool rises : {false, true, false})
      {
        for (const int64_t distance : {1, 130, 5000, 1, 20000, 33000})
        {
          for (const bool side : {false, true})
          {
            ASSERT_NO_FATAL_FAILURE(book->moveTouch(side, distance, rises));
          }
          for (const int64_t count : {5, 5, 200})
          {
            ASSERT_NO_FATAL_FAILURE(book->change(count));
          }
        }
        ASSERT_NO_FATAL_FAILURE(book->expectEqual(rises ? "after a rise" : "after a fall"));
      }
    }
  }
}

// Deltas alone build a book of 40000 levels a side, take it apart and build it
// again, so the memory for the levels beside the window grows several times.
TEST(NLevelOrderBookModel, FollowsDeltasThatBuildADeepBook)
{
  using Book = DeepBook<16>;
  uint64_t seed = 0;
  for (const auto& [tickRaw, bid, ask] : kDeepMarkets)
  {
    SCOPED_TRACE(text("raw tick ", tickRaw, ", bid at ", bid));
    const auto book = std::make_unique<Book>(tickRaw, bid, ask, ++seed);
    for (const auto order : {Book::Order::Shuffled, Book::Order::BestFirst, Book::Order::WorstFirst})
    {
      ASSERT_NO_FATAL_FAILURE(book->addByDeltas(40000, order));
      ASSERT_NO_FATAL_FAILURE(book->expectEqual("after all levels were added"));
      ASSERT_NO_FATAL_FAILURE(book->removeAll());
      ASSERT_EQ(book->levels(false) + book->levels(true), size_t{0});
      ASSERT_NO_FATAL_FAILURE(book->expectEqual("after all levels were removed"));
    }
  }
}
