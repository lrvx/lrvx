/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/clearing/leveraged_position.h"
#include "lrvx/common.h"
#include "lrvx/util/base/int64_fits.h"
#include "lrvx/util/base/scale_check.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lrvx
{

// Margin mode for an Account. Real venues let traders pick per
// position; for backtest purposes we treat it as an account-level
// switch.
//   Cross    — equity is shared across all positions on the account.
//              A profitable BTC short backs a losing ETH long. MM
//              checks evaluate `equity + sum_upnl` vs
//              `sum_notional × mm_tier(sum_notional)`.
//   Isolated — equity is posted per position (the existing
//              LeveragedPosition.equity field carries it). Each
//              position liquidates independently.
enum class MarginMode : uint8_t
{
  Cross = 0,
  Isolated = 1,
};

// Account-level state shared across the venue-stack subsystems. Owns positions,
// shared equity, per-symbol marks, and a 30-day rolling notional
// counter that FeeSchedule can consume in place of its own internal
// counter via bindAccount.
//
// The class is non-owning from the engine's perspective: callers
// build an Account, then attach it to LiquidationEngine and/or
// FeeSchedule. Lifetime is the caller's responsibility.
class Account
{
 public:
  static constexpr int64_t kThirtyDaysNs = 30LL * 24LL * 3600LL * 1'000'000'000LL;

  Account() = default;
  Account(uint64_t accountId, Volume equity)
      : _accountId(accountId), _equity(equity)
  {
  }
  // The double-taking forms are the boundary adapters the Python binding and
  // configuration files come in through: they quantise
  // to the 1e-8 scale once, here, instead of leaving a double to travel
  // through the margin arithmetic. Prefer the fixed-point overloads in engine
  // code.
  Account(uint64_t accountId, double equity)
      : _accountId(accountId), _equity(Volume::fromDouble(equity))
  {
  }

  uint64_t accountId() const noexcept { return _accountId; }

  Volume equity() const noexcept { return _equity; }
  void setEquity(Volume e) noexcept
  {
    _equity = e;
    _beforeRun.reset();
  }
  void setEquity(double e) noexcept { setEquity(Volume::fromDouble(e)); }
  void addEquity(Volume delta) noexcept
  {
    setEquity(Volume::fromRaw(checkedAddI64(_equity.raw(), delta.raw())));
  }
  void addEquity(double delta) noexcept { addEquity(Volume::fromDouble(delta)); }

  MarginMode marginMode() const noexcept { return _mode; }
  void setMarginMode(MarginMode mode) noexcept { _mode = mode; }
  // Accepts "cross" / "isolated" (case-insensitive). Unknown names
  // are ignored.
  void setMarginModeByName(const std::string& name);

  // Open a position. Side encoded in signed `quantity`. The
  // `isolatedEquity` slice is the margin posted backing this
  // position when the account runs in MarginMode::Isolated; it is
  // ignored in Cross mode (shared account equity is used instead).
  // Default 0.0 keeps backwards-compatible call sites; isolated-
  // mode callers MUST pass the slice or the position survives any
  // mark move (no equity backing → trivially solvent).
  // contractMultiplier scales this leg's notional / uPnL (options 100, ES 50;
  // perp 1.0 — the default keeps existing call sites unchanged). isLongOption
  // marks a premium-paid long option: it is carved out of the cross-margin
  // requirement (max loss is the premium already paid, so it cannot be
  // liquidated). Wire these from SymbolInfo.contractMultiplier / optionType /
  // side at the position-open path.
  void openPosition(SymbolId symbol, Quantity quantity, Price entryPrice,
                    Volume isolatedEquity = Volume{},
                    Quantity contractMultiplier = Quantity::fromRaw(Quantity::Scale),
                    bool isLongOption = false);
  void openPosition(SymbolId symbol, double quantity, double entryPrice,
                    double isolatedEquity = 0.0, double contractMultiplier = 1.0,
                    bool isLongOption = false);
  // Close every leg on `symbol`, realising each one's PnL at the current mark
  // into account equity first: `quantity * (mark - entryPrice) *
  // contractMultiplier`, the same expression totalUnrealisedPnl() reports, so
  // what the account showed as unrealised is exactly what the close books. A
  // leg on a symbol with no mark is valued at entry and realises nothing,
  // which is how it was already valued everywhere else.
  //
  // This used to erase the legs and leave equity untouched, so a backtest or a
  // venue ledger that opened and closed positions all day reported the equity
  // it started with, and every gain or loss went missing unless the caller
  // remembered to post it by hand through addEquity.
  void closePosition(SymbolId symbol);
  const std::vector<LeveragedPosition>& positions() const noexcept { return _positions; }
  std::vector<LeveragedPosition>& positionsMut() noexcept { return _positions; }
  size_t positionCount() const noexcept { return _positions.size(); }

  // Per-symbol mark prices. Used for cross-margin MM evaluation; the
  // attached LiquidationEngine updates the mark for the current
  // symbol before walking the account. Positions on symbols without
  // a mark are valued at entry price (zero uPnL).
  //
  // `tsNs` records the timestamp of the mark update; callers using
  // the stale-mark guard must pass a real timestamp. The
  // default 0 keeps backwards compatibility with callers that don't
  // care about staleness checks.
  //
  // A price that is not a number, is infinite or is not above zero is no
  // mark: the last mark and its timestamp stay.
  void setMark(SymbolId symbol, Price price, int64_t tsNs = 0);
  void setMark(SymbolId symbol, double price, int64_t tsNs = 0);
  Price markFor(SymbolId symbol) const;
  // Last timestamp any setMark was called for `symbol`. Returns
  // INT64_MIN when the symbol has never been marked. Used by the
  // stale-mark guard.
  int64_t markTsFor(SymbolId symbol) const;

  // Stale-mark guard. Returns true when any position in the
  // account is for a symbol whose last mark is older than
  // `budgetNs` relative to `nowNs`, or when the symbol has never
  // been marked. Use this BEFORE invoking onMark / onMarks if the
  // backtest must refuse to walk under stale data.
  bool hasStaleMarks(int64_t nowNs, int64_t budgetNs) const;

  // 30-day rolling notional counter. recordFill pushes a fill into
  // the window; rollingNotional30d returns the current sum. Used by
  // FeeSchedule when bound. `symbol` (default 0, "unknown") lets the
  // caller break down rolling notional by symbol for venue tier
  // overrides or analytics; FeeSchedule still reads the aggregate.
  void recordFill(int64_t tsNs, Volume notional, SymbolId symbol = 0);
  void recordFill(int64_t tsNs, double notional, SymbolId symbol = 0);
  // The window's sum is exact, so there is nothing left for a clamp to hide:
  // the total used to be a double accumulated with += and -=, where one large
  // fill swallowed every small one beside it and the subtraction that evicted
  // the large one took the total negative, at which point it was rewritten as
  // zero and every fill still inside the window was gone.
  Volume rollingNotional30d() const noexcept { return _rollingTotal; }
  // The same sum as it stands at `nowNs`, without dropping anything.
  Volume rollingNotional30dAt(int64_t nowNs) const;
  // Per-symbol rolling notional within the current 30d window.
  // Symbols never seen by recordFill (or whose fills have all been
  // evicted) are absent from the result. The fallback `symbol = 0`
  // bucket carries fills recorded without an explicit symbol.
  std::vector<std::pair<SymbolId, Volume>> rollingNotionalBySymbol30d() const;
  void resetRolling() noexcept
  {
    _rolling.clear();
    _rollingTotal = Volume{};
  }

  // Full state reset: clears every open position, every recorded mark,
  // and the 30-day rolling-notional window, then sets equity to
  // `equity`. Margin mode is left untouched (it is a venue property,
  // not episode state).
  //
  // Exists for callers that reuse one Account across repeated backtest
  // or RL-training episodes on the same tape. Without it, a position
  // and its equity delta from episode N survive into episode N + 1 --
  // openPosition()/closePosition() only ever append to or filter
  // `_positions`, nothing clears it on its own between runs.
  void reset(Volume equity) noexcept
  {
    _positions.clear();
    _marks.clear();
    setEquity(equity);
    resetRolling();
  }
  void reset(double equity) noexcept { reset(Volume::fromDouble(equity)); }

  // Aggregate views over the position book. All scale each leg by its
  // contractMultiplier, so a 100-multiplier option counts 100x a perp of the
  // same quantity and price. A sum past the range of a Volume reads as the
  // nearest Volume.
  Volume totalNotional() const;
  Volume totalUnrealisedPnl() const;
  // Margin-bearing subset: the same aggregates but excluding premium-paid long
  // options, which post no maintenance margin (max loss = premium already
  // paid). For an account with no long options these equal the totals.
  Volume marginNotional() const;
  Volume marginUnrealisedPnl() const;
  // Account-level cross-margin equity headroom: equity + margin-bearing uPnL
  // minus the maintenance margin required at the given tier on the
  // margin-bearing notional. Negative = account is underwater and should be
  // liquidated. Long options never push this negative on their own.
  // `tierFraction` is a maintenance-margin fraction (0.005 for 0.5%); it is
  // quantised to the 1e-8 scale before it multiplies the notional, so the
  // requirement is a fixed-point product like every other number here. When a
  // number on the way is past the range of a Volume, the headroom is counted in
  // doubles, from the full notional and PnL.
  Volume crossHeadroom(double tierFraction) const;

 private:
  friend class BacktestRunner;
  friend class LiquidationEngine;

  void evictExpired(int64_t nowNs);

  // One leg's marked PnL, as closePosition() books it. The aggregates round it
  // at the same two steps.
  static int64_t legUnrealisedPnlRaw(const LeveragedPosition& p, Price mark);
  // One leg's notional. False when it does not fit into a raw.
  static bool legNotional(const LeveragedPosition& p, Price price, int64_t& raw);

  enum class Legs
  {
    All,
    MarginBearing,
  };
  // The sums over the legs: false when a number on the way does not fit into a
  // raw, and the same sums in doubles for that case.
  bool addNotional(Legs legs, int64_t& sum) const;
  bool addUnrealisedPnl(Legs legs, int64_t& sum) const;
  double wideNotional(Legs legs) const;
  double wideUnrealisedPnl(Legs legs) const;
  Price priceOf(const LeveragedPosition& p) const;

  uint64_t _accountId{0};
  Volume _equity{};
  // The equity the last backtest run that keeps its books here started from:
  // the next run starts from it again. Gone once the caller writes equity or
  // closes a position.
  std::optional<Volume> _beforeRun;
  MarginMode _mode{MarginMode::Cross};
  std::vector<LeveragedPosition> _positions;
  // Marks are stored as (symbol, price, last-update ts). ts is
  // INT64_MIN when unset; callers that don't pass a ts to setMark
  // keep ts at 0 and the stale-mark guard treats them as fresh.
  struct Mark
  {
    SymbolId symbol;
    Price price;
    int64_t tsNs;
  };
  std::vector<Mark> _marks;
  struct RollingFill
  {
    int64_t tsNs;
    Volume notional;
    SymbolId symbol;
  };
  std::deque<RollingFill> _rolling;
  Volume _rollingTotal{};
};

}  // namespace lrvx
