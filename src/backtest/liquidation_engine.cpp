/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/liquidation_engine.h"

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/execution/order.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <limits>
#include <utility>

namespace lrvx
{

namespace
{
// A LeveragedPosition carries fixed point now; the ranking, slippage and
// partial-fill arithmetic in this file still works in double. These are the
// one place the two meet, so the conversion is spelled once and every reader
// can see where it happens.
inline double qtyOf(const LeveragedPosition& p) { return p.quantity.toDouble(); }
inline double absQtyOf(const LeveragedPosition& p) { return std::abs(p.quantity.toDouble()); }
inline double entryOf(const LeveragedPosition& p) { return p.entryPrice.toDouble(); }
inline double equityOf(const LeveragedPosition& p) { return p.equity.toDouble(); }
inline double multOf(const LeveragedPosition& p) { return p.contractMultiplier.toDouble(); }
inline bool isLong(const LeveragedPosition& p) { return p.quantity.raw() > 0; }
inline double pnlAt(const LeveragedPosition& p, double price)
{
  return qtyOf(p) * (price - entryOf(p)) * multOf(p);
}
inline Side closingSide(const LeveragedPosition& p) { return isLong(p) ? Side::SELL : Side::BUY; }
// A premium-paid long option is never closed: its loss is already paid.
inline bool canBeClosed(const LeveragedPosition& p)
{
  return !p.isLongOption && !p.quantity.isZero();
}
inline double markOf(const Account& account, const LeveragedPosition& p)
{
  const double mark = account.markFor(p.symbol).toDouble();
  return mark > 0.0 ? mark : entryOf(p);
}

// What Account::setMark takes for a mark.
bool isMark(double price)
{
  return std::isfinite(price) && Price::fromDouble(price).raw() > 0;
}

// Marks a position to be erased when the walk is over; until then indexes stay
// valid.
constexpr OrderId kClosed = std::numeric_limits<OrderId>::max();
void markClosed(LeveragedPosition& p)
{
  p.quantity = Quantity{};
  p.liquidationOrderId = kClosed;
}
void eraseClosed(std::vector<LeveragedPosition>& book)
{
  std::erase_if(book, [](const LeveragedPosition& p)
                { return p.liquidationOrderId == kClosed; });
}

void append(LiquidationOutcome& to, const LiquidationOutcome& part)
{
  to.liquidated.insert(to.liquidated.end(), part.liquidated.begin(), part.liquidated.end());
  to.adlClosedOut.insert(to.adlClosedOut.end(), part.adlClosedOut.begin(),
                         part.adlClosedOut.end());
  to.insuranceFundDelta += part.insuranceFundDelta;
  to.liquidationsCount += part.liquidationsCount;
  to.insurancePaymentsCount += part.insurancePaymentsCount;
  to.adlCloseoutsCount += part.adlCloseoutsCount;
}
}  // namespace

namespace
{
// Allocate synthetic order IDs for liquidation orders out of the
// top half of the OrderId space so they don't collide with
// strategy-issued IDs.
std::atomic<uint64_t> g_liquidationOrderIdCounter{1ULL << 62};
OrderId nextLiquidationOrderId()
{
  return g_liquidationOrderIdCounter.fetch_add(1, std::memory_order_relaxed);
}

Order closingOrder(const LeveragedPosition& p, double markPrice)
{
  Order order;
  order.id = nextLiquidationOrderId();
  order.symbol = p.symbol;
  order.side = closingSide(p);
  order.type = OrderType::MARKET;
  order.quantity = Quantity::fromRaw(std::abs(p.quantity.raw()));
  order.price = Price::fromDouble(markPrice);
  return order;
}
}  // namespace

namespace
{
std::string toLower(const std::string& s)
{
  std::string lower;
  lower.reserve(s.size());
  for (char c : s)
  {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return lower;
}
}  // namespace

void LiquidationEngine::setMarkImpactModelByName(const std::string& name, double weight)
{
  const std::string lower = toLower(name);
  if (lower == "none")
  {
    _markImpactModel = MarkImpactModel::None;
  }
  else if (lower == "book_anchored" || lower == "bookanchored" || lower == "anchored")
  {
    _markImpactModel = MarkImpactModel::BookAnchored;
  }
  else if (lower == "book_only" || lower == "bookonly")
  {
    _markImpactModel = MarkImpactModel::BookOnly;
  }
  else
  {
    return;
  }
  _markImpactWeight = weight;
}

void LiquidationEngine::attachAccount(Account* account)
{
  if (account == nullptr)
  {
    return;
  }
  for (Account* a : _accounts)
  {
    if (a == account)
    {
      return;  // already attached
    }
  }
  _accounts.push_back(account);
}

void LiquidationEngine::detachAccount(uint64_t accountId)
{
  std::erase_if(_closedLegs, [&](const auto& entry)
                { return entry.first->accountId() == accountId; });
  _accounts.erase(
      std::remove_if(_accounts.begin(), _accounts.end(),
                     [&](const Account* a)
                     { return a != nullptr && a->accountId() == accountId; }),
      _accounts.end());
}

void LiquidationEngine::setAdlRankingByName(const std::string& name)
{
  std::string lower;
  lower.reserve(name.size());
  for (char c : name)
  {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower == "pnl_ratio" || lower == "pnlratio")
  {
    _adlRanking = AdlRanking::PnlRatio;
  }
  else if (lower == "binance")
  {
    _adlRanking = AdlRanking::Binance;
  }
  else if (lower == "bybit")
  {
    _adlRanking = AdlRanking::Bybit;
  }
  else if (lower == "position_size" || lower == "positionsize")
  {
    _adlRanking = AdlRanking::PositionSize;
  }
}

double LiquidationEngine::mmFractionFor(double notional) const
{
  if (_tiers.empty())
  {
    return 0.0;
  }
  double mm = _tiers.front().mmFraction;
  for (const auto& t : _tiers)
  {
    if (notional >= t.minNotional)
    {
      mm = t.mmFraction;
    }
    else
    {
      break;
    }
  }
  return mm;
}

void LiquidationEngine::resetStats() noexcept
{
  _statLiquidations = 0;
  _statInsurancePayments = 0;
  _statAdlCloseouts = 0;
  _deficitsPaidByFund.clear();
  _deficitsPaidByAdl.clear();
  _cascadeSizesPerTick.clear();
  _fundBalanceHistory.clear();
  _firstAdlTickIdx = UINT64_MAX;
  _onMarkTickCounter = 0;
}

LiquidationOutcome LiquidationEngine::onMarks(
    const std::vector<std::pair<SymbolId, double>>& marks, int64_t tsNs)
{
  // Phase 1: atomically update every attached account's mark for
  // every (symbol, price) pair. This is the headline fix —
  // cross-margin walks below see ALL fresh marks instead of being
  // run with one fresh symbol and the rest stale.
  for (Account* acct : _accounts)
  {
    if (acct == nullptr)
    {
      continue;
    }
    for (const auto& [sym, px] : marks)
    {
      acct->setMark(sym, px, tsNs);
    }
  }

  // Phase 2: drive the liquidation walk once per symbol. Aggregate
  // outcomes across walks; cascade behaviour for each symbol is
  // preserved as it would be under per-symbol onMark.
  LiquidationOutcome aggregated;
  for (const auto& [sym, px] : marks)
  {
    append(aggregated, onMark(sym, px));
  }
  return aggregated;
}

LiquidationOutcome LiquidationEngine::onMark(SymbolId symbol, double markPrice)
{
  LiquidationOutcome aggregated;
  if (!isMark(markPrice))
  {
    return aggregated;
  }
  const uint64_t tickIdx = _onMarkTickCounter++;
  dropStrayOrders();

  double mark = markPrice;
  const uint32_t maxRounds =
      (_markImpactModel == MarkImpactModel::None || _executor == nullptr)
          ? 1u
          : (_maxCascadeDepth == 0u ? 1u : (_maxCascadeDepth + 1u));

  for (uint32_t round = 0; round < maxRounds; ++round)
  {
    const LiquidationOutcome pass = onMarkOnce(symbol, mark, tickIdx);
    append(aggregated, pass);
    // Stop conditions: no fills this pass, no impact model, or no
    // executor (book mid unavailable).
    if (pass.liquidationsCount == 0)
    {
      break;
    }
    if (_markImpactModel == MarkImpactModel::None || _executor == nullptr)
    {
      break;
    }
    // Recompute the mark from the post-cascade book.
    const Price midPx = _executor->bookMidPrice(symbol);
    if (midPx.raw() <= 0)
    {
      break;  // book mid unavailable; fall back to current mark.
    }
    const double bookMid = midPx.toDouble();
    double nextMark = mark;
    if (_markImpactModel == MarkImpactModel::BookAnchored)
    {
      const double w = std::clamp(_markImpactWeight, 0.0, 1.0);
      nextMark = (1.0 - w) * markPrice + w * bookMid;
    }
    else if (_markImpactModel == MarkImpactModel::BookOnly)
    {
      nextMark = bookMid;
    }
    if (!isMark(nextMark) || std::abs(nextMark - mark) < 1e-12)
    {
      break;  // mark didn't move; no point retrying.
    }
    mark = nextMark;
  }
  if (aggregated.liquidationsCount > 0)
  {
    dropStrayOrders();
  }
  return aggregated;
}

LiquidationOutcome LiquidationEngine::onMarkOnce(SymbolId symbol, double markPrice,
                                                 uint64_t tickIdx)
{
  LiquidationOutcome out;
  std::vector<Deficit> deficits;
  // Account walk: cross-margin accounts evaluate the account-level
  // MM check and close worst-PnL legs first. Isolated accounts let
  // each position liquidate independently.
  for (Account* acct : _accounts)
  {
    if (acct == nullptr)
    {
      continue;
    }
    // Preserve a ts already stamped by an outer onMarks(...) call;
    // bare onMark callers default ts=0 (treated as fresh by the
    // stale-mark guard).
    const int64_t existingTs = acct->markTsFor(symbol);
    if (existingTs > INT64_MIN)
    {
      acct->setMark(symbol, markPrice, existingTs);
    }
    else
    {
      acct->setMark(symbol, markPrice);
    }
    if (acct == _runAccount)
    {
      walkRunAccount(out, deficits);
    }
    else if (acct->marginMode() == MarginMode::Cross)
    {
      walkCrossAccount(*acct, out, deficits);
    }
    else
    {
      walkSeparatePositions(acct->positionsMut(), acct, symbol, markPrice, out, deficits);
    }
  }
  walkSeparatePositions(_positions, nullptr, symbol, markPrice, out, deficits);

  if (out.liquidationsCount > 0)
  {
    _cascadeSizesPerTick.push_back(static_cast<uint32_t>(out.liquidationsCount));
  }
  settle(deficits, tickIdx, out);
  return out;
}

void LiquidationEngine::countLiquidation(uint64_t accountId, LiquidationOutcome& out)
{
  out.liquidated.push_back(accountId);
  ++out.liquidationsCount;
  ++_statLiquidations;
}

void LiquidationEngine::addDeficit(std::vector<Deficit>& deficits, const Deficit& deficit)
{
  const auto it = std::ranges::find_if(
      deficits, [&](const Deficit& d)
      { return d.symbol == deficit.symbol && d.longs == deficit.longs; });
  if (it != deficits.end())
  {
    it->amount += deficit.amount;
    return;
  }
  deficits.push_back(deficit);
}

void LiquidationEngine::settle(std::vector<Deficit>& deficits, uint64_t tickIdx,
                               LiquidationOutcome& out)
{
  double total = 0.0;
  for (const Deficit& deficit : deficits)
  {
    total += deficit.amount;
  }
  if (total <= 0.0)
  {
    return;
  }
  const double payment = std::min(total, _insuranceFund);
  if (payment > 0.0)
  {
    _insuranceFund -= payment;
    out.insuranceFundDelta -= payment;
    ++_statInsurancePayments;
    ++out.insurancePaymentsCount;
    _deficitsPaidByFund.push_back(payment);
    _fundBalanceHistory.push_back(_insuranceFund);
  }
  if (payment >= total || !_adlEnabled)
  {
    return;
  }
  for (Deficit& deficit : deficits)
  {
    if (payment > 0.0)
    {
      deficit.amount -= payment * (deficit.amount / total);
    }
    autoDeleverage(deficit, tickIdx, out);
  }
}

void LiquidationEngine::autoDeleverage(const Deficit& deficit, uint64_t tickIdx,
                                       LiquidationOutcome& out)
{
  const double markPrice = deficit.markPrice;
  struct AdlCandidate
  {
    Account* owner;  // nullptr → orphan position
    size_t idx;
    double score;
    double upnl;
    uint64_t accountId;  // stable tie-break key (see the sort below)
  };
  std::vector<AdlCandidate> candidates;

  // Leverage-based rankings (PnlRatio, Binance, Bybit) need the equity
  // actually backing the position. For an orphan or an isolated-mode leg that
  // is `equityOf(p)` (the posted margin slice); for a cross-margin leg
  // `equityOf(p)` is unconditionally 0.0 by construction (Account::openPosition:
  // "Cross mode ignores per-position equity"), so leverage/ratio would
  // divide by zero and every cross candidate would tie at score 0, falling
  // through to the accountId tie-break -- inverting the venue's real ADL
  // order. Cross legs use the account's shared equity instead.
  auto scorePosition = [this, markPrice](const LeveragedPosition& p,
                                         double upnl, double equity) -> double
  {
    switch (_adlRanking)
    {
      case AdlRanking::PnlRatio:
        return (equity > 0.0) ? (upnl / equity) : upnl;
      case AdlRanking::Binance:
      case AdlRanking::Bybit:
      {
        const double notional = absQtyOf(p) * markPrice * multOf(p);
        const double leverage =
            (equity > 0.0) ? (notional / equity) : 0.0;
        return upnl * leverage;
      }
      case AdlRanking::PositionSize:
        return absQtyOf(p);
    }
    return upnl;
  };

  const auto addCandidates = [&](Account* owner, const std::vector<LeveragedPosition>& book)
  {
    for (size_t i = 0; i < book.size(); ++i)
    {
      const auto& p = book[i];
      if (p.symbol != deficit.symbol || p.quantity.isZero() || isLong(p) == deficit.longs)
      {
        continue;
      }
      const double upnl = pnlAt(p, markPrice);
      if (upnl > 0.0)
      {
        const bool shared = owner != nullptr && owner->marginMode() == MarginMode::Cross;
        const double equity = shared ? owner->equity().toDouble() : equityOf(p);
        candidates.push_back({owner, i, scorePosition(p, upnl, equity), upnl, p.accountId});
      }
    }
  };
  addCandidates(nullptr, _positions);
  for (Account* acct : _accounts)
  {
    if (acct != nullptr)
    {
      addCandidates(acct, acct->positions());
    }
  }

  // Deterministic total order: rank by ADL score, then break ties on a stable
  // key (accountId, position index) so the closeout queue does not depend on
  // the sort's handling of equal scores across STL/build versions -- required
  // for backtest reproducibility / live-parity when several opposite-side
  // winners share the same score. An orphan position can carry the id of an
  // attached account; those stay in the order they were added.
  std::stable_sort(candidates.begin(), candidates.end(),
                   [](const AdlCandidate& a, const AdlCandidate& b)
                   {
                     if (a.score != b.score)
                     {
                       return a.score > b.score;
                     }
                     if (a.accountId != b.accountId)
                     {
                       return a.accountId < b.accountId;
                     }
                     return a.idx < b.idx;
                   });

  double remaining = deficit.amount;
  for (const auto& c : candidates)
  {
    if (remaining <= 0.0)
    {
      break;
    }
    // ADL closes the winner at the bankruptcy price (spec: liquidation-and-adl):
    // it forgoes only the gain needed to absorb the remaining deficit (capped at
    // its own uPnl) and keeps any excess. Crediting the FULL mark uPnl while
    // decrementing the deficit -- as before -- leaves the deficit unfunded, i.e.
    // creates money against a conservation-exact ledger (the winner is made whole
    // AND the bankrupt's loss vanishes). Confiscate exactly `absorbed`.
    const double absorbed = std::min(remaining, c.upnl);
    const double realized = c.upnl - absorbed;  // gain above the bankruptcy price
    auto& p = (c.owner == nullptr ? _positions : c.owner->positionsMut())[c.idx];
    if (c.owner != nullptr)
    {
      // The leg is about to be erased, so both its retained gain and, on an
      // isolated account, the margin posted for it go to the free balance now,
      // exactly as closing the position normally would.
      const bool shared = c.owner->marginMode() == MarginMode::Cross;
      c.owner->addEquity(shared ? realized : equityOf(p) + realized);
    }
    out.adlClosedOut.push_back(p.accountId);
    markClosed(p);
    remaining -= absorbed;
    ++_statAdlCloseouts;
    ++out.adlCloseoutsCount;
    _deficitsPaidByAdl.push_back(absorbed);
    if (_firstAdlTickIdx == UINT64_MAX)
    {
      _firstAdlTickIdx = tickIdx;
    }
  }
  eraseClosed(_positions);
  for (Account* acct : _accounts)
  {
    if (acct != nullptr)
    {
      eraseClosed(acct->positionsMut());
    }
  }
}

void LiquidationEngine::noteClosedLeg(const Account& account, SymbolId symbol, bool longs,
                                      double pnl)
{
  auto& legs = _closedLegs[&account];
  auto leg = std::ranges::find_if(legs, [&](const ClosedLegs& l)
                                  { return l.symbol == symbol && l.longs == longs; });
  if (leg == legs.end())
  {
    leg = legs.insert(leg, {.symbol = symbol, .longs = longs});
  }
  leg->pnl += pnl;
  std::rotate(leg, leg + 1, legs.end());
}

size_t LiquidationEngine::worstLeg(const Account& account)
{
  // Pick the worst-PnL position (most negative uPnL). If tied,
  // pick the one with the largest absolute notional.
  const auto& book = account.positions();
  size_t worst = book.size();
  double worstUpnl = 0.0;
  double worstNotional = 0.0;
  for (size_t i = 0; i < book.size(); ++i)
  {
    const auto& p = book[i];
    if (!canBeClosed(p))
    {
      continue;
    }
    const double px = markOf(account, p);
    const double upnl = pnlAt(p, px);
    const double n = absQtyOf(p) * px * multOf(p);
    if (worst == book.size() || upnl < worstUpnl ||
        (upnl == worstUpnl && n > worstNotional))
    {
      worst = i;
      worstUpnl = upnl;
      worstNotional = n;
    }
  }
  return worst;
}

void LiquidationEngine::addDebt(const Account& account, double owed,
                                std::vector<Deficit>& deficits)
{
  const std::vector<ClosedLegs> legs = std::move(_closedLegs[&account]);
  _closedLegs.erase(&account);
  double lost = 0.0;
  for (const ClosedLegs& leg : legs)
  {
    lost += std::max(0.0, -leg.pnl);
  }
  for (const ClosedLegs& leg : legs)
  {
    const double share = lost > 0.0 ? std::max(0.0, -leg.pnl) / lost
                                    : (&leg == &legs.back() ? 1.0 : 0.0);
    if (share > 0.0)
    {
      addDeficit(deficits, {.symbol = leg.symbol,
                            .longs = leg.longs,
                            .amount = owed * share,
                            .markPrice = account.markFor(leg.symbol).toDouble()});
    }
  }
}

void LiquidationEngine::followRunOrder(LiquidationOutcome& out)
{
  if (_executor == nullptr || _executor->_runClosing == 0)
  {
    return;
  }
  const OrderId id = _executor->_runClosing;
  auto& fills = _executor->_liquidationFills;
  if (const auto it = fills.find(id); it != fills.end())
  {
    if (std::exchange(it->second, {}).quantityRaw > 0 && !std::exchange(_runOrderTraded, true))
    {
      countLiquidation(_runAccount->accountId(), out);
      ++_runLiquidations;
    }
    if (_executor->orderAsRequested(id))
    {
      return;
    }
    fills.erase(it);
  }
  _executor->_runClosing = 0;
  for (LeveragedPosition& p : _runAccount->positionsMut())
  {
    if (p.liquidationOrderId == id)
    {
      p.liquidationOrderId = 0;
    }
  }
}

void LiquidationEngine::walkRunAccount(LiquidationOutcome& out, std::vector<Deficit>& deficits)
{
  Account& account = *_runAccount;
  const auto sinks = [&]
  { return account.crossHeadroom(mmFractionFor(account.marginNotional().toDouble())).raw() < 0; };
  // Before each closing order, also one that follows another: the strategy may
  // have sent orders since. Its answers to the cancels change the legs.
  const auto cancelItsOrders = [&]
  {
    if (_executor != nullptr && _executor->_runClosing == 0 && account.positionCount() != 0 &&
        sinks())
    {
      _executor->inRun([&]
                       { _executor->cancelEveryOrder(); });
    }
  };
  // A callback may have started the next run, which this account is not part of.
  const auto isOver = [&, run = _executor != nullptr ? _executor->_run : 0]
  { return _executor != nullptr && _executor->_run != run; };
  followRunOrder(out);
  cancelItsOrders();
  // A strategy can open a position again each time it hears of a close. No more
  // orders go out in one call than there were legs; the next mark goes on.
  for (size_t turns = account.positionCount();; --turns)
  {
    if (isOver())
    {
      return;
    }
    if (!sinks())
    {
      _closedLegs.erase(&account);
      return;
    }
    const size_t worst = worstLeg(account);
    if (_executor == nullptr || _executor->_runClosing != 0 || turns == 0 ||
        worst == account.positionCount())
    {
      break;
    }
    // The events of the order change the legs, so none is used after it is sent.
    LeveragedPosition& p = account.positionsMut()[worst];
    Order order = closingOrder(p, markOf(account, p));
    // It may wait for a price while an order of the strategy closes the leg.
    order.flags.reduceOnly = 1;
    p.liquidationOrderId = order.id;
    _ordersAtWork.push_back({.id = order.id, .side = order.side});
    _executor->_liquidationFills.try_emplace(order.id);
    _executor->_runClosing = order.id;
    _runOrderTraded = false;
    _executor->submitOrder(order);
    if (isOver())
    {
      return;
    }
    followRunOrder(out);
    cancelItsOrders();
  }
  // A leg in profit may cover a balance below zero.
  if (account.positionCount() != 0)
  {
    return;
  }
  const Volume owed = Volume::fromRaw(-account._equity.raw());
  account._equity = Volume{};
  _runDebt += owed;
  addDebt(account, owed.toDouble(), deficits);
}

void LiquidationEngine::walkCrossAccount(Account& account, LiquidationOutcome& out,
                                         std::vector<Deficit>& deficits)
{
  auto& book = account.positionsMut();
  bool closedAny = false;
  bool orderAtWork = false;
  const auto bookClose = [&](size_t idx, const Close& closed)
  {
    auto& p = book[idx];
    const double share = closed.quantity.toDouble() / absQtyOf(p);
    const double realized = pnlAt(p, closed.price) * share;
    account.addEquity(realized);
    countLiquidation(account.accountId(), out);
    closedAny = true;
    noteClosedLeg(account, p.symbol, isLong(p), realized);

    const int64_t left = std::abs(p.quantity.raw()) - closed.quantity.raw();
    if (left == 0)
    {
      markClosed(p);
      return;
    }
    p.quantity = Quantity::fromRaw(isLong(p) ? left : -left);
  };

  for (size_t i = 0; i < book.size(); ++i)
  {
    if (const Close closed = takeTrades(book[i]); !closed.quantity.isZero())
    {
      bookClose(i, closed);
    }
    else if (!book[i].quantity.isZero() && book[i].liquidationOrderId != 0)
    {
      orderAtWork = true;
    }
  }

  // While the account is underwater (cross-headroom < 0 at the total-notional
  // tier), close the position with the most negative uPnL first; recheck.
  while (true)
  {
    const double mm = mmFractionFor(account.marginNotional().toDouble());
    if (account.crossHeadroom(mm).toDouble() >= 0.0)
    {
      _closedLegs.erase(&account);
      break;
    }
    if (orderAtWork)
    {
      break;
    }

    const size_t worst = worstLeg(account);
    if (worst == book.size())
    {
      break;
    }
    const Close closed = close(book, worst, markOf(account, book[worst]));
    if (closed.quantity.isZero())
    {
      break;
    }
    bookClose(worst, closed);
    orderAtWork = !book[worst].quantity.isZero() && book[worst].liquidationOrderId != 0;
  }
  eraseClosed(book);

  // Nobody pays for a balance below zero while the account still holds
  // something: a leg in profit may cover it.
  const double owed = -account.equity().toDouble();
  if (!closedAny || owed <= 0.0 || std::ranges::any_of(book, canBeClosed))
  {
    return;
  }
  account.setEquity(0.0);
  addDebt(account, owed, deficits);
}

void LiquidationEngine::walkSeparatePositions(std::vector<LeveragedPosition>& book,
                                              Account* owner, SymbolId symbol,
                                              double markPrice, LiquidationOutcome& out,
                                              std::vector<Deficit>& deficits)
{
  const auto isUnderwater = [&](const LeveragedPosition& p)
  {
    const double notional = absQtyOf(p) * markPrice * multOf(p);
    return equityOf(p) + pnlAt(p, markPrice) < notional * mmFractionFor(notional);
  };
  for (size_t i = 0; i < book.size(); ++i)
  {
    if (book[i].symbol != symbol || book[i].quantity.isZero())
    {
      continue;
    }
    Close closed = takeTrades(book[i]);
    if (closed.quantity.isZero())
    {
      if (book[i].liquidationOrderId != 0 || !isUnderwater(book[i]))
      {
        continue;
      }
      closed = close(book, i, markPrice);
      if (closed.quantity.isZero())
      {
        continue;
      }
    }

    auto& p = book[i];
    // Equity attributed to the closed portion (proportional).
    const double share = closed.quantity.toDouble() / absQtyOf(p);
    const double margin = equityOf(p) * share;
    const double residual = margin + pnlAt(p, closed.price) * share;
    countLiquidation(p.accountId, out);
    if (residual < 0.0)
    {
      addDeficit(deficits, {.symbol = symbol,
                            .longs = isLong(p),
                            .amount = -residual,
                            .markPrice = markPrice});
    }
    else if (owner != nullptr)
    {
      // Isolated margin is a ring-fenced slice, not a forfeit: liquidation
      // takes the position and what the close cost, and the rest of the posted
      // margin is still the account's money, so it goes back to the free
      // balance. The engine's own positions carry an account id but no Account
      // object: there is no balance to return a remainder to.
      owner->addEquity(residual);
    }
    const int64_t left = std::abs(p.quantity.raw()) - closed.quantity.raw();
    if (left == 0)
    {
      markClosed(p);
      continue;
    }
    p.quantity = Quantity::fromRaw(isLong(p) ? left : -left);
    p.equity = Volume::fromDouble(equityOf(p) - margin);
  }
  eraseClosed(book);
}

LiquidationEngine::Close LiquidationEngine::close(std::vector<LeveragedPosition>& book,
                                                  size_t idx, double markPrice)
{
  auto& p = book[idx];
  if (_executor == nullptr)
  {
    const double slip = _slippageBps / 10000.0;
    return {.quantity = Quantity::fromRaw(std::abs(p.quantity.raw())),
            .price = markPrice * (1.0 - (isLong(p) ? slip : -slip))};
  }
  const Order order = closingOrder(p, markPrice);
  p.liquidationOrderId = order.id;
  _ordersAtWork.push_back({.id = order.id, .side = order.side});
  _executor->_liquidationFills.try_emplace(order.id);
  _executor->submitOrder(order);
  // The events of the order may have changed the positions.
  if (idx >= book.size() || book[idx].liquidationOrderId != order.id)
  {
    return {};
  }
  return takeTrades(book[idx]);
}

LiquidationEngine::Close LiquidationEngine::takeTrades(LeveragedPosition& p)
{
  if (p.liquidationOrderId == 0)
  {
    return {};
  }
  if (_executor == nullptr || !_executor->_liquidationFills.contains(p.liquidationOrderId))
  {
    p.liquidationOrderId = 0;
    return {};
  }
  const auto traded = std::exchange(_executor->_liquidationFills[p.liquidationOrderId], {});
  if (!_executor->orderAsRequested(p.liquidationOrderId))
  {
    _executor->_liquidationFills.erase(p.liquidationOrderId);
    p.liquidationOrderId = 0;
  }
  if (traded.quantityRaw == 0)
  {
    return {};
  }
  // The caller may have taken a part of the position off meanwhile.
  return {.quantity = Quantity::fromRaw(
              std::min(traded.quantityRaw, std::abs(p.quantity.raw()))),
          .price = traded.notional / Quantity::fromRaw(traded.quantityRaw).toDouble()};
}

void LiquidationEngine::dropStrayOrders()
{
  if (_executor == nullptr)
  {
    _ordersAtWork.clear();
  }
  if (_ordersAtWork.empty())
  {
    return;
  }
  const auto claim = [&](const std::vector<LeveragedPosition>& book)
  {
    for (const LeveragedPosition& p : book)
    {
      const auto it = std::ranges::lower_bound(_ordersAtWork, p.liquidationOrderId, {},
                                               &OrderAtWork::id);
      if (it != _ordersAtWork.end() && it->id == p.liquidationOrderId)
      {
        it->hasPosition = !p.quantity.isZero() && closingSide(p) == it->side;
      }
    }
  };
  claim(_positions);
  for (const Account* acct : _accounts)
  {
    if (acct != nullptr)
    {
      claim(acct->positions());
    }
  }
  std::vector<OrderId> strays;
  std::erase_if(_ordersAtWork,
                [&](OrderAtWork& order)
                {
                  if (!_executor->_liquidationFills.contains(order.id))
                  {
                    return true;
                  }
                  if (std::exchange(order.hasPosition, false))
                  {
                    return false;
                  }
                  strays.push_back(order.id);
                  return true;
                });
  for (const OrderId id : strays)
  {
    // Canceled first: until it is forgotten its events tell whose it is.
    _executor->inRun([&]
                     { _executor->cancelLinked({&id, 1}); });
    if (id != _executor->_runClosing)
    {
      _executor->_liquidationFills.erase(id);
    }
  }
}

LiquidationEngine LiquidationEngine::binance_um_futures()
{
  LiquidationEngine e;
  // Binance UM USDT-margined futures, BTCUSDT bracket ladder (sampled).
  e.addTier(0.0, 0.004);
  e.addTier(50'000.0, 0.005);
  e.addTier(250'000.0, 0.01);
  e.addTier(1'000'000.0, 0.025);
  e.addTier(10'000'000.0, 0.05);
  e.addTier(20'000'000.0, 0.10);
  e.setInsuranceFundCapital(900'000'000.0);  // approximate Binance fund
  e.setLiquidationSlippageBps(15.0);
  e.setAdlEnabled(true);
  e.setAdlRanking(AdlRanking::Binance);
  return e;
}

LiquidationEngine LiquidationEngine::bybit_linear()
{
  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.addTier(100'000.0, 0.01);
  e.addTier(500'000.0, 0.025);
  e.addTier(2'500'000.0, 0.05);
  e.setInsuranceFundCapital(100'000'000.0);
  e.setLiquidationSlippageBps(20.0);
  e.setAdlEnabled(true);
  e.setAdlRanking(AdlRanking::Bybit);
  return e;
}

LiquidationEngine LiquidationEngine::okx_swap()
{
  LiquidationEngine e;
  e.addTier(0.0, 0.005);
  e.addTier(50'000.0, 0.0075);
  e.addTier(500'000.0, 0.02);
  e.setInsuranceFundCapital(150'000'000.0);
  e.setLiquidationSlippageBps(20.0);
  e.setAdlEnabled(true);
  e.setAdlRanking(AdlRanking::PnlRatio);
  return e;
}

}  // namespace lrvx
