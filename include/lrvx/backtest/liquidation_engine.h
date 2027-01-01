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

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lrvx
{

class SimulatedExecutor;
class Account;

// One maintenance-margin tier. `minNotional` is the lower bound of
// the bracket (inclusive); `mmFraction` is the maintenance-margin
// rate at that bracket (e.g. 0.005 = 0.5%).
struct MarginTier
{
  double minNotional{0.0};
  double mmFraction{0.0};
};

// ADL ranking strategy. Real venues compute the closeout queue
// differently; pick the one that matches the venue being modeled.
//   PnlRatio    — `upnl / equity`. Cheap, leverage-agnostic. Default.
//   Binance     — `upnl × leverage` where `leverage = notional / equity`.
//                 High-leverage profitable positions get ADL'd ahead of
//                 low-leverage positions with the same PnL.
//   Bybit       — alias for Binance (same formula).
//   PositionSize — `|quantity|`. Biggest profitable position first,
//                 regardless of leverage or PnL ratio.
enum class AdlRanking : uint8_t
{
  PnlRatio = 0,
  Binance = 1,
  Bybit = 2,
  PositionSize = 3,
};

// Outcome of the engine's check at a given (mark, tick) snapshot.
struct LiquidationOutcome
{
  std::vector<uint64_t> liquidated;    // accounts the engine force-closed
  std::vector<uint64_t> adlClosedOut;  // accounts ADL hit on the opposite side
  double insuranceFundDelta{0.0};      // signed: + payments in, - payments out
  uint64_t liquidationsCount{0};
  uint64_t insurancePaymentsCount{0};
  uint64_t adlCloseoutsCount{0};
};

// Liquidation + insurance-fund + auto-deleverage engine. Holds the
// venue-wide state (margin tiers, fund balance, ADL toggle) and
// the live position book. `onMark` walks every position against
// the new mark price, fires liquidations / ADL where required, and
// returns the resulting actions plus running stats.
//
// Without an executor a liquidation closes the position in the same call, at
// the mark less `liquidationSlippageBps`. With one (`setExecutor`) it is a
// market order there, see below.
class LiquidationEngine
{
 public:
  LiquidationEngine() = default;

  // Tier configuration. Tiers are sorted ascending by minNotional
  // on each addTier call.
  LiquidationEngine& addTier(double minNotional, double mmFraction)
  {
    _tiers.push_back({minNotional, mmFraction});
    std::sort(_tiers.begin(), _tiers.end(),
              [](const MarginTier& a, const MarginTier& b)
              { return a.minNotional < b.minNotional; });
    return *this;
  }
  const std::vector<MarginTier>& tiers() const { return _tiers; }

  // Insurance fund balance. Force-close losses exceeding the
  // trader's equity are paid from this balance until depleted.
  void setInsuranceFundCapital(double capital) noexcept
  {
    _insuranceFund = capital;
    _fundBeforeRun.reset();
  }
  double insuranceFundBalance() const noexcept { return _insuranceFund; }

  // ADL toggle. When true and the insurance fund cannot cover a
  // liquidation deficit, the engine force-closes profitable
  // opposite-side positions ranked by PnL until the deficit is
  // absorbed.
  void setAdlEnabled(bool enabled) noexcept { _adlEnabled = enabled; }
  bool adlEnabled() const noexcept { return _adlEnabled; }

  // ADL ranking strategy: how the engine orders the closeout queue
  // when the insurance fund is exhausted. See `AdlRanking` for the
  // formulas. Default is `PnlRatio`.
  void setAdlRanking(AdlRanking ranking) noexcept { _adlRanking = ranking; }
  AdlRanking adlRanking() const noexcept { return _adlRanking; }
  // String form for the Python module. Accepts "pnl_ratio", "binance",
  // "bybit", "position_size" (case-insensitive). Unknown values are
  // ignored and the prior ranking remains in effect.
  void setAdlRankingByName(const std::string& name);

  // Liquidation slippage in basis points applied to the bankruptcy
  // close when no executor is attached. Default 25 bps.
  void setLiquidationSlippageBps(double bps) noexcept
  {
    _slippageBps = bps;
  }
  double liquidationSlippageBps() const noexcept { return _slippageBps; }

  // Optional integration: when an executor is attached, liquidation
  // orders route through it as real market orders, consuming book
  // liquidity, paying fees, and sampling latency. When detached
  // (nullptr / never set), the engine falls back to flat-bps
  // slippage close at the mark price.
  //
  // A position has one such order at a time, and a cross account has one for
  // all its legs. While it waits (for its latency, for a market, for the end of
  // an outage) no other is sent. What it traded is booked, at the prices it
  // traded at, by the next onMark that walks the position, even if the position
  // is above its margin by then; without a latency that is the call that sent
  // it. When the order ended and left a part of the position, the next onMark
  // that finds the rest under water sends another. When the position is gone the
  // order is canceled. A reset of the executor, or another one, starts afresh.
  //
  // The executor is non-owning; caller manages lifetime. Detach by
  // passing nullptr.
  void setExecutor(SimulatedExecutor* executor) noexcept
  {
    _executor = executor;
  }
  SimulatedExecutor* executor() const noexcept { return _executor; }

  // Mark-impact feedback. After liquidation fills, real venues
  // recompute the mark from the post-cascade book and may trigger
  // second-order liquidations within the same tick.
  //   None          — mark stays at the tape input.
  //   BookAnchored  — mark = (1 - weight) * tape_mark + weight * book_mid.
  //                   weight in [0, 1]; matches Binance's blend.
  //   BookOnly      — mark = book_mid post-liquidation (when book mid
  //                   is available; otherwise falls back to tape).
  enum class MarkImpactModel : uint8_t
  {
    None = 0,
    BookAnchored = 1,
    BookOnly = 2,
  };
  void setMarkImpactModel(MarkImpactModel model, double weight = 0.3) noexcept
  {
    _markImpactModel = model;
    _markImpactWeight = weight;
  }
  void setMarkImpactModelByName(const std::string& name, double weight = 0.3);
  MarkImpactModel markImpactModel() const noexcept { return _markImpactModel; }
  double markImpactWeight() const noexcept { return _markImpactWeight; }
  // Bound on second-order cascade depth within a single onMark call.
  // Default 5; set to 0 to disable cascading altogether.
  void setMaxCascadeDepth(uint32_t depth) noexcept { _maxCascadeDepth = depth; }
  uint32_t maxCascadeDepth() const noexcept { return _maxCascadeDepth; }

  // Attach an account whose positions participate in cross-margin
  // MM checks. Multiple accounts may be attached; the engine walks
  // all of them on each onMark call. Lifetime is the caller's
  // responsibility. Detach by passing the same accountId to
  // `detachAccount`.
  void attachAccount(Account* account);
  void detachAccount(uint64_t accountId);
  const std::vector<Account*>& accounts() const noexcept { return _accounts; }

  // Open a new position the engine should track.
  void openPosition(const LeveragedPosition& position)
  {
    _positions.push_back(position);
    _positions.back().liquidationOrderId = 0;
  }
  // Forcefully forget a position (caller closed it cleanly).
  void closePosition(uint64_t accountId, SymbolId symbol)
  {
    _positions.erase(
        std::remove_if(_positions.begin(), _positions.end(),
                       [&](const LeveragedPosition& p)
                       { return p.accountId == accountId && p.symbol == symbol; }),
        _positions.end());
  }
  const std::vector<LeveragedPosition>& positions() const { return _positions; }

  // Walk every position against `markPrice` for `symbol`. Returns
  // the actions taken on this tick. Positions that fall below
  // maintenance margin are liquidated, through the executor when there is one,
  // otherwise at `markPrice * (1 - sign(qty) * slippageBps/10000)`.
  //
  // Deficits hit the insurance fund, then ADL. They are kept by contract and
  // side: ADL closes winners on the opposite side of the contract the deficit
  // comes from, and the fund, when it is short, pays all of them in
  // proportion. A cross account has a deficit when its last leg is closed and
  // the balance is below zero; it is shared by the contracts whose closing
  // lost money since the account was last above its margin.
  //
  // When a non-`None` MarkImpactModel is configured and an executor
  // is attached, the mark is recomputed from the post-fill book mid
  // after each liquidation pass. If the recomputed mark forces more
  // positions underwater, the engine cascades within the same call
  // up to `maxCascadeDepth` rounds.
  //
  // A price that is not a number, is infinite or is not above zero is no mark:
  // nothing is walked, and the accounts keep the mark they have. onMarks skips
  // such a pair and takes the others.
  LiquidationOutcome onMark(SymbolId symbol, double markPrice);

  // Multi-symbol atomic mark update. Updates every attached
  // account's mark for each (symbol, price) pair, then runs the
  // liquidation walk once per symbol in the order provided.
  // Returns the aggregated outcome across all walks. This is the
  // recommended entry point for multi-position cross-margin
  // accounts; it prevents the silent-footgun where forgetting to
  // update one symbol's mark leaves cross-margin walks evaluating
  // against stale data.
  //
  // `tsNs` is recorded on each mark for the stale-mark guard
  // (Account::hasStaleMarks). Pass 0 if the backtest does not use
  // staleness checks.
  LiquidationOutcome onMarks(
      const std::vector<std::pair<SymbolId, double>>& marks, int64_t tsNs = 0);

  // Cumulative stats across all onMark calls since construction.
  uint64_t liquidationsCount() const noexcept { return _statLiquidations; }
  uint64_t insurancePaymentsCount() const noexcept { return _statInsurancePayments; }
  uint64_t adlCloseoutsCount() const noexcept { return _statAdlCloseouts; }

  // Distribution-level cascade statistics. Cumulative counters tell
  // you *how many*; these tell you *what they looked like*.
  const std::vector<double>& deficitsPaidByFund() const noexcept { return _deficitsPaidByFund; }
  const std::vector<double>& deficitsPaidByAdl() const noexcept { return _deficitsPaidByAdl; }
  const std::vector<uint32_t>& cascadeSizesPerTick() const noexcept { return _cascadeSizesPerTick; }
  // Ordinal of the onMark call that fired the first ADL closeout;
  // UINT64_MAX (no ADL yet).
  uint64_t ticksToFirstAdl() const noexcept { return _firstAdlTickIdx; }
  // Snapshot of insurance fund balance after each onMark tick that
  // touched the fund.
  const std::vector<double>& fundBalanceHistory() const noexcept { return _fundBalanceHistory; }
  // Reset all stats (cumulative counters + distribution vectors).
  // Position book + tier config preserved.
  void resetStats() noexcept;

  // Resolve the maintenance-margin fraction for a given notional.
  // Walks the tier list and returns the rate for the highest tier
  // whose minNotional <= notional. Returns 0 if no tiers configured.
  double mmFractionFor(double notional) const;

  // Canned profiles: realistic tier ladders + insurance balances.
  static LiquidationEngine binance_um_futures();
  static LiquidationEngine bybit_linear();
  static LiquidationEngine okx_swap();

 private:
  friend class BacktestRunner;

  std::vector<MarginTier> _tiers;
  std::vector<LeveragedPosition> _positions;
  double _insuranceFund{0.0};
  bool _adlEnabled{true};
  AdlRanking _adlRanking{AdlRanking::PnlRatio};
  double _slippageBps{25.0};

  uint64_t _statLiquidations{0};
  uint64_t _statInsurancePayments{0};
  uint64_t _statAdlCloseouts{0};

  SimulatedExecutor* _executor{nullptr};

  // Distribution-level cascade stats.
  std::vector<double> _deficitsPaidByFund;
  std::vector<double> _deficitsPaidByAdl;
  std::vector<uint32_t> _cascadeSizesPerTick;
  std::vector<double> _fundBalanceHistory;
  uint64_t _firstAdlTickIdx{UINT64_MAX};
  uint64_t _onMarkTickCounter{0};

  MarkImpactModel _markImpactModel{MarkImpactModel::None};
  double _markImpactWeight{0.3};
  uint32_t _maxCascadeDepth{5};

  std::vector<Account*> _accounts;

  // A liquidation order whose trades are not all booked yet, in the order they
  // were sent.
  struct OrderAtWork
  {
    OrderId id{};
    Side side{};
    bool hasPosition{false};
  };
  std::vector<OrderAtWork> _ordersAtWork;

  // What closing a position, or a part of it, came to.
  struct Close
  {
    Quantity quantity{};
    double price{0.0};
  };
  // Sends an order for the position, or closes it at the flat slippage when
  // there is no executor. Empty when nothing traded yet.
  Close close(std::vector<LeveragedPosition>& book, size_t idx, double markPrice);
  // What the order of the position traded since this was last asked. Forgets
  // the order when it ended.
  Close takeTrades(LeveragedPosition& p);
  // Cancels the orders whose position is gone and forgets those the executor
  // does not know.
  void dropStrayOrders();

  // A side of a contract. The positions on it that went bankrupt are paid for
  // by the winners on the other one.
  struct Deficit
  {
    SymbolId symbol{};
    bool longs{false};
    double amount{0.0};
    double markPrice{0.0};
  };
  static void addDeficit(std::vector<Deficit>& deficits, const Deficit& deficit);

  // What an account under its cross margin made on the legs that were closed,
  // the contract closed last at the end.
  struct ClosedLegs
  {
    SymbolId symbol{};
    bool longs{false};
    double pnl{0.0};
  };
  std::unordered_map<const Account*, std::vector<ClosedLegs>> _closedLegs;
  void noteClosedLeg(const Account& account, SymbolId symbol, bool longs, double pnl);
  // Shares what the account owes by the legs that lost it.
  void addDebt(const Account& account, double owed, std::vector<Deficit>& deficits);
  // The leg to close first, or the number of legs when none can be closed.
  static size_t worstLeg(const Account& account);

  // The account a BacktestRunner keeps right now. The runner books its fills,
  // also those of the closing orders; the engine sends the orders, counts them
  // and pays what the account owes in the end.
  Account* _runAccount{nullptr};
  bool _runOrderTraded{false};
  size_t _runLiquidations{0};
  Volume _runDebt{};
  // The fund the last such run started from, for the next one. Gone once the
  // caller sets the fund.
  std::optional<double> _fundBeforeRun;
  void walkRunAccount(LiquidationOutcome& out, std::vector<Deficit>& deficits);
  // Counts the closing order at its first trade and forgets it when it ended.
  void followRunOrder(LiquidationOutcome& out);

  // One pass of the underwater-detect + liquidate + insurance/ADL
  // pipeline. The mark-impact feedback loop in `onMark` calls this
  // repeatedly, each time recomputing the mark from the post-fill
  // book before re-checking maintenance margin.
  LiquidationOutcome onMarkOnce(SymbolId symbol, double markPrice, uint64_t tickIdx);
  void countLiquidation(uint64_t accountId, LiquidationOutcome& out);

  // Cross-margin walk for one attached account: the worst leg is closed first,
  // until the account is above its margin again.
  void walkCrossAccount(Account& account, LiquidationOutcome& out,
                        std::vector<Deficit>& deficits);
  // Each position on its own margin: the engine's own positions, for which
  // `owner` is null, or the legs of an isolated account.
  void walkSeparatePositions(std::vector<LeveragedPosition>& book, Account* owner,
                             SymbolId symbol, double markPrice, LiquidationOutcome& out,
                             std::vector<Deficit>& deficits);

  // The insurance fund covers what it can of all the deficits, ADL the rest of
  // each.
  void settle(std::vector<Deficit>& deficits, uint64_t tickIdx, LiquidationOutcome& out);
  // Closes profitable positions of the other side, the engine's own and those
  // of every attached account. Positions of an account credit its equity.
  void autoDeleverage(const Deficit& deficit, uint64_t tickIdx, LiquidationOutcome& out);
};

}  // namespace lrvx
