/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

// Exit rules for bar strategies: an ATR stop, a Chandelier exit, a
// break-even trail, a percent stop, a take-profit and a time stop. Each one
// tracks one open position and answers, bar by bar, where the stop is and
// whether the bar reached it. The strategy owns
// the entry, the ATR (an indicator::ATR fed with the same bars) and the exit
// order; these classes own the arithmetic of the level.
//
// One shape for the three ATR rules:
//   arm(side, entryPrice, atr)   when the position opens, with the fill
//                                price and the ATR of that bar
//   update(high, low, atr)       once per closed bar from the fill bar on;
//                                true when the bar's range reached the stop
//   stop() / armed() / disarm()
//
// update() tests the bar against the stop that was resting before the bar
// (the level the previous update left), then moves the stop with the bar.
// A bar cannot be stopped out by a level its own high raised, and a resting
// stop order at stop() would have filled on the same bar the test reports.
// A long is stopped when low <= stop, a short when high >= stop. A hit does
// not disarm: the strategy exits and disarms, and the same hit is reported
// again until it does.
//
// PercentStop and TakeProfit take no ATR: arm(side, entryPrice) and
// update(high, low), with the level at entryPrice * (1 -/+ pct / 100).
// Like the ATR rules, update() reports whether this bar reached the level;
// a hit leaves the rule armed and the level where it was. TimeStop takes no
// prices at all: arm() and update(), true from the maxBars-th update on.
//
// The python package carries the same classes in lrvx.exits with the same
// arithmetic; tests on both sides pin one scenario to the same levels.

#include "lrvx/common.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <limits>
#include <stdexcept>
#include <string>

namespace lrvx::exits
{

namespace detail
{

inline bool reached(Side side, double high, double low, double stop)
{
  return side == Side::BUY ? low <= stop : high >= stop;
}

inline double requirePositivePct(double pct, const char* rule)
{
  if (!(pct > 0.0))
  {
    throw std::invalid_argument(std::string(rule) + ": pct must be > 0");
  }
  return pct;
}

inline double requirePositiveFinite(double value, const char* rule, const char* name)
{
  if (!std::isfinite(value) || !(value > 0.0))
  {
    throw std::invalid_argument(std::string(rule) + ": " + name + " must be finite and > 0");
  }
  return value;
}

inline double requireNonNegativeFinite(double value, const char* rule, const char* name)
{
  if (!std::isfinite(value) || !(value >= 0.0))
  {
    throw std::invalid_argument(std::string(rule) + ": " + name + " must be finite and >= 0");
  }
  return value;
}

}  // namespace detail

// A stop a fixed number of ATRs from the entry, frozen there.
class AtrStop
{
 public:
  explicit AtrStop(double atrMultiple)
      : _multiple(detail::requirePositiveFinite(atrMultiple, "AtrStop", "atrMultiple"))
  {
  }

  void arm(Side side, double entryPrice, double atr)
  {
    detail::requirePositiveFinite(entryPrice, "AtrStop", "entryPrice");
    detail::requireNonNegativeFinite(atr, "AtrStop", "atr");
    _side = side;
    _stop = side == Side::BUY ? entryPrice - _multiple * atr : entryPrice + _multiple * atr;
    _armed = true;
  }

  bool update(double high, double low, double /*atr*/) noexcept
  {
    if (!_armed)
    {
      return false;
    }
    return detail::reached(_side, high, low, _stop);
  }

  double stop() const noexcept { return _stop; }
  bool armed() const noexcept { return _armed; }
  void disarm() noexcept
  {
    _armed = false;
    _stop = std::numeric_limits<double>::quiet_NaN();
  }
  double atrMultiple() const noexcept { return _multiple; }

 private:
  double _multiple;
  Side _side{Side::BUY};
  double _stop{std::numeric_limits<double>::quiet_NaN()};
  bool _armed{false};
};

// The Chandelier exit: the stop hangs a number of ATRs below the highest
// high since the entry (above the lowest low, for a short), looking back at
// most `lookback` bars; 0 looks back to the entry. The stop only moves in
// the position's favour, and starts at the entry price minus (plus) the same
// number of ATRs, so the position is protected from the first bar.
//
// A bar without a price (NaN) counts as a bar of the window and takes no part
// in the extreme; a NaN ATR leaves the stop where it is on that bar.
class ChandelierExit
{
 public:
  ChandelierExit(std::size_t lookback, double atrMultiple)
      : _lookback(lookback),
        _multiple(detail::requirePositiveFinite(atrMultiple, "ChandelierExit", "atrMultiple"))
  {
  }

  void arm(Side side, double entryPrice, double atr)
  {
    detail::requirePositiveFinite(entryPrice, "ChandelierExit", "entryPrice");
    detail::requireNonNegativeFinite(atr, "ChandelierExit", "atr");
    _side = side;
    _stop = side == Side::BUY ? entryPrice - _multiple * atr : entryPrice + _multiple * atr;
    clearWindow();
    _armed = true;
  }

  bool update(double high, double low, double atr)
  {
    if (!_armed)
    {
      return false;
    }
    const bool hit = detail::reached(_side, high, low, _stop);

    push(_side == Side::BUY ? high : low);
    if (_window.empty())
    {
      return hit;
    }
    const double anchor = _window.front().price;
    const double candidate = _side == Side::BUY ? anchor - _multiple * atr : anchor + _multiple * atr;
    // std::max and std::min keep _stop when the candidate is NaN.
    _stop = _side == Side::BUY ? std::max(_stop, candidate) : std::min(_stop, candidate);
    return hit;
  }

  double stop() const noexcept { return _stop; }
  bool armed() const noexcept { return _armed; }
  void disarm() noexcept
  {
    _armed = false;
    _stop = std::numeric_limits<double>::quiet_NaN();
    clearWindow();
  }
  std::size_t lookback() const noexcept { return _lookback; }
  double atrMultiple() const noexcept { return _multiple; }
  // How many bars the exit remembers: never more than one with a lookback of 0.
  std::size_t barsKept() const noexcept { return _window.size(); }

 private:
  struct Extreme
  {
    std::size_t bar;
    double price;
  };

  void clearWindow() noexcept
  {
    _window.clear();
    _bar = 0;
  }

  // Keeps the prices that can still become the extreme of the window, the best
  // one in front. A price that is not better than a later one never can. With no
  // window nothing expires, so the best one is enough.
  void push(double price)
  {
    const std::size_t bar = _bar++;
    if (_lookback > 0 && !_window.empty() && bar - _window.front().bar >= _lookback)
    {
      _window.pop_front();
    }
    if (std::isnan(price))
    {
      return;
    }
    const auto better = [this](double a, double b)
    { return _side == Side::BUY ? a > b : a < b; };
    if (_lookback == 0 && !_window.empty() && !better(price, _window.front().price))
    {
      return;
    }
    while (!_window.empty() && !better(_window.back().price, price))
    {
      _window.pop_back();
    }
    _window.push_back({bar, price});
  }

  std::size_t _lookback;
  double _multiple;
  Side _side{Side::BUY};
  double _stop{std::numeric_limits<double>::quiet_NaN()};
  std::deque<Extreme> _window;
  std::size_t _bar{0};
  bool _armed{false};
};

// A hard stop at `hardStopAtr` ATRs from the entry; once the position has
// moved `breakEvenAtr` ATRs (measured with the ATR at arm time) in its
// favour, the stop moves to the entry price and from then on trails the
// best price seen at `trailAtr` ATRs (measured with the current bar's ATR).
// The stop only moves in the position's favour.
class BreakEvenTrail
{
 public:
  BreakEvenTrail(double hardStopAtr, double breakEvenAtr, double trailAtr)
      : _hard(detail::requirePositiveFinite(hardStopAtr, "BreakEvenTrail", "hardStopAtr")),
        _trigger(detail::requirePositiveFinite(breakEvenAtr, "BreakEvenTrail", "breakEvenAtr")),
        _trail(detail::requirePositiveFinite(trailAtr, "BreakEvenTrail", "trailAtr"))
  {
  }

  void arm(Side side, double entryPrice, double atr)
  {
    detail::requirePositiveFinite(entryPrice, "BreakEvenTrail", "entryPrice");
    detail::requireNonNegativeFinite(atr, "BreakEvenTrail", "atr");
    _side = side;
    _entry = entryPrice;
    _triggerDistance = _trigger * atr;
    _stop = side == Side::BUY ? entryPrice - _hard * atr : entryPrice + _hard * atr;
    _best = entryPrice;
    _breakEven = false;
    _armed = true;
  }

  bool update(double high, double low, double atr) noexcept
  {
    if (!_armed)
    {
      return false;
    }
    const bool hit = detail::reached(_side, high, low, _stop);

    if (_side == Side::BUY)
    {
      _best = std::max(_best, high);
      if (!_breakEven && _best - _entry >= _triggerDistance)
      {
        _breakEven = true;
      }
      if (_breakEven)
      {
        _stop = std::max(_stop, std::max(_entry, _best - _trail * atr));
      }
    }
    else
    {
      _best = std::min(_best, low);
      if (!_breakEven && _entry - _best >= _triggerDistance)
      {
        _breakEven = true;
      }
      if (_breakEven)
      {
        _stop = std::min(_stop, std::min(_entry, _best + _trail * atr));
      }
    }
    return hit;
  }

  double stop() const noexcept { return _stop; }
  bool armed() const noexcept { return _armed; }
  // True once the stop has reached the entry price.
  bool atBreakEven() const noexcept { return _breakEven; }
  void disarm() noexcept
  {
    _armed = false;
    _breakEven = false;
    _stop = std::numeric_limits<double>::quiet_NaN();
  }

 private:
  double _hard;
  double _trigger;
  double _trail;
  Side _side{Side::BUY};
  double _entry{0.0};
  double _triggerDistance{0.0};
  double _stop{std::numeric_limits<double>::quiet_NaN()};
  double _best{0.0};
  bool _breakEven{false};
  bool _armed{false};
};

// A stop `pct` percent from the entry, frozen there: entry * (1 - pct / 100)
// for a long, entry * (1 + pct / 100) for a short. Throws
// std::invalid_argument unless pct > 0.
class PercentStop
{
 public:
  explicit PercentStop(double pct) : _pct(detail::requirePositivePct(pct, "PercentStop")) {}

  void arm(Side side, double entryPrice)
  {
    detail::requirePositiveFinite(entryPrice, "PercentStop", "entryPrice");
    _side = side;
    _stop = side == Side::BUY ? entryPrice * (1.0 - _pct / 100.0)
                              : entryPrice * (1.0 + _pct / 100.0);
    _armed = true;
  }

  // Whether this bar's range reached the stop.
  bool update(double high, double low) const noexcept
  {
    return _armed && detail::reached(_side, high, low, _stop);
  }

  double stop() const noexcept { return _stop; }
  bool armed() const noexcept { return _armed; }
  void disarm() noexcept
  {
    _armed = false;
    _stop = std::numeric_limits<double>::quiet_NaN();
  }
  double pct() const noexcept { return _pct; }

 private:
  double _pct;
  Side _side{Side::BUY};
  double _stop{std::numeric_limits<double>::quiet_NaN()};
  bool _armed{false};
};

// A profit target `pct` percent from the entry: entry * (1 + pct / 100) for a
// long, reached when high >= target; entry * (1 - pct / 100) for a short,
// reached when low <= target. Throws std::invalid_argument unless pct > 0.
class TakeProfit
{
 public:
  explicit TakeProfit(double pct) : _pct(detail::requirePositivePct(pct, "TakeProfit")) {}

  void arm(Side side, double entryPrice)
  {
    detail::requirePositiveFinite(entryPrice, "TakeProfit", "entryPrice");
    _side = side;
    _target = side == Side::BUY ? entryPrice * (1.0 + _pct / 100.0)
                                : entryPrice * (1.0 - _pct / 100.0);
    _armed = true;
  }

  // Whether this bar's range reached the target.
  bool update(double high, double low) const noexcept
  {
    if (!_armed)
    {
      return false;
    }
    return _side == Side::BUY ? high >= _target : low <= _target;
  }

  double target() const noexcept { return _target; }
  bool armed() const noexcept { return _armed; }
  void disarm() noexcept
  {
    _armed = false;
    _target = std::numeric_limits<double>::quiet_NaN();
  }
  double pct() const noexcept { return _pct; }

 private:
  double _pct;
  Side _side{Side::BUY};
  double _target{std::numeric_limits<double>::quiet_NaN()};
  bool _armed{false};
};

// Exit after a number of bars: update() counts the bars since arm() and is
// true from the maxBars-th one on. Throws std::invalid_argument for 0 bars.
class TimeStop
{
 public:
  explicit TimeStop(std::size_t maxBars) : _maxBars(maxBars)
  {
    if (maxBars < 1)
    {
      throw std::invalid_argument("TimeStop: maxBars must be >= 1");
    }
  }

  void arm() noexcept
  {
    _bars = 0;
    _armed = true;
  }

  bool update() noexcept
  {
    if (!_armed)
    {
      return false;
    }
    ++_bars;
    return _bars >= _maxBars;
  }

  std::size_t bars() const noexcept { return _bars; }
  std::size_t maxBars() const noexcept { return _maxBars; }
  bool armed() const noexcept { return _armed; }
  void disarm() noexcept
  {
    _armed = false;
    _bars = 0;
  }

 private:
  std::size_t _maxBars;
  std::size_t _bars{0};
  bool _armed{false};
};

}  // namespace lrvx::exits
