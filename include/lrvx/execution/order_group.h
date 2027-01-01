/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace lrvx
{

enum class OrderGroupPolicy : uint8_t
{
  BestEffort = 0,    // submit every leg, observe independently
  AllOrNothing = 1,  // any leg cancelled or failed → cancel every open leg, revert every fill
  OneSided = 2,      // first leg to fill is kept → cancel every other open leg
};

// Per-group risk limits checked before any leg is submitted. Each
// field is a hard cap; zero means "no limit on this dimension".
//
// `maxGrossNotional` is the absolute notional sum across legs
// (price * qty). `maxConcentrationPct` is the basket gross notional
// expressed as a fraction of the equity passed into the precheck —
// e.g. 0.05 means "no leg basket bigger than 5% of equity". Legs
// with `orderType == 1` (MARKET) need a reference price supplied
// by the caller; the precheck call accepts a per-leg fallback price
// vector for that.
struct GroupRiskLimits
{
  Quantity maxGrossNotional{};    // absolute notional cap (zero = off)
  double maxConcentrationPct{0};  // fraction of equity (zero = off)
  Quantity maxLegQty{};           // per-leg qty cap (zero = off)
};

struct GroupRiskBreach
{
  bool denied = false;
  std::string rule;
  std::string detail;
};

// Decision returned by `pairLatencyDecision`: should the strategy
// submit the follower leg (leader acked in time), cancel the leader
// leg (leader timed out), or wait (decision is still pending —
// neither submitted nor acked yet)?
enum class PairLatencyDecision : uint8_t
{
  Wait = 0,            // budget not yet evaluated / no decision needed
  SubmitFollower = 1,  // leader acked within budget — go ahead with leg B
  CancelLeader = 2,    // leader timed out — pull the open leg, abort basket
};

enum class LegState : uint8_t
{
  Pending = 0,
  Submitted = 1,
  PartiallyFilled = 2,
  Filled = 3,
  Cancelled = 4,
  Failed = 5,
};

enum class OrderGroupState : uint8_t
{
  Pending = 0,          // not all legs submitted yet
  Submitted = 1,        // all legs submitted, none terminal
  PartiallyFilled = 2,  // some terminal (filled), not all
  Filled = 3,           // all legs filled
  Cancelled = 4,        // user-driven cancel ran
  Reverting = 5,        // AllOrNothing: a leg failed or was cancelled; the rest is being undone
  Failed = 6,           // every leg in a non-fill terminal state
};

struct OrderGroupLeg
{
  SymbolId symbol{};
  uint8_t side = 0;  // 0 = BUY, 1 = SELL
  Quantity targetQty{};
  uint8_t orderType = 1;  // 0 = LIMIT, 1 = MARKET
  Price limitPrice{};     // valid when orderType == 0
  OrderId orderId = 0;
  Quantity filledQty{};
  LegState state = LegState::Pending;
  // Set by `markActionDispatched`, so that an action is fired once however
  // often `recommendedActions()` is read.
  bool cancelDispatched = false;  // for the order in `orderId`
  Quantity revertedQty{};         // the part of `filledQty` covered by dispatched reverts
};

// Recommended action surfaced by the state machine. The binding /
// strategy is responsible for issuing the action through its
// executor — `OrderGroup` itself does no I/O.
struct OrderGroupAction
{
  enum class Kind : uint8_t
  {
    CancelLeg = 0,  // cancel the existing order on this leg (AllOrNothing, OneSided)
    RevertLeg = 1,  // submit an opposite-side market order to undo a fill (AllOrNothing)
  };

  Kind kind{Kind::CancelLeg};
  size_t legIndex = 0;
  OrderId orderId = 0;  // for CancelLeg
  SymbolId symbol{};    // for RevertLeg
  uint8_t side = 0;     // for RevertLeg (opposite side of the original fill)
  Quantity qty{};       // for RevertLeg (filled qty not reverted yet)
};

// `OrderGroup` is a passive state machine: callers feed it leg
// definitions and order/fill events; the group reports the aggregate
// state and the actions the strategy *should* run next. It owns no
// executor reference and performs no I/O.
class OrderGroup
{
 public:
  OrderGroup(uint64_t parentSignalId, OrderGroupPolicy policy)
      : _parentSignalId(parentSignalId), _policy(policy)
  {
  }

  uint64_t parentSignalId() const noexcept { return _parentSignalId; }
  OrderGroupPolicy policy() const noexcept { return _policy; }

  // Risk limits applied across the basket. Zeroed by default — call
  // setRiskLimits to enable any of the three caps. A maxConcentrationPct
  // that is negative or NaN throws std::invalid_argument and leaves the
  // limits as they were.
  void setRiskLimits(const GroupRiskLimits& limits)
  {
    if (!(limits.maxConcentrationPct >= 0))
    {
      throw std::invalid_argument("maxConcentrationPct is " +
                                  std::to_string(limits.maxConcentrationPct) +
                                  "; it has to be zero (no limit) or a positive number");
    }
    _limits = limits;
  }
  const GroupRiskLimits& riskLimits() const noexcept { return _limits; }

  // OneSided pair latency budget. After the leader leg submits, the
  // strategy waits up to `budgetNs` for the leader's exchange ack
  // before sending the follower leg. If the ack lands within budget
  // the call to `pairLatencyDecision` returns SubmitFollower; if the
  // ack timestamp exceeds the budget (or the strategy passes a "now"
  // past the budget without an ack), CancelLeader.
  //
  // Use feed-time timestamps (deterministic under replay), not wall
  // clock. Zero `budgetNs` disables the gate.
  void setPairLatencyBudgetNs(int64_t budgetNs) noexcept { _pairBudgetNs = budgetNs; }
  int64_t pairLatencyBudgetNs() const noexcept { return _pairBudgetNs; }

  // Returns the decision the strategy should act on. Pass the leader's
  // submit timestamp and either the ack timestamp (if it has landed)
  // or the current feed time (treated as "still no ack"). The leg
  // index is the leader leg — typically 0 for OneSided pairs.
  PairLatencyDecision pairLatencyDecision(int64_t leaderSubmitTsNs,
                                          int64_t leaderAckTsNs,
                                          bool ackReceived) const noexcept
  {
    if (_pairBudgetNs <= 0)
    {
      return PairLatencyDecision::Wait;
    }
    if (ackReceived)
    {
      const int64_t latency = leaderAckTsNs - leaderSubmitTsNs;
      if (latency <= _pairBudgetNs)
      {
        return PairLatencyDecision::SubmitFollower;
      }
      return PairLatencyDecision::CancelLeader;
    }
    // No ack yet — caller passed current feed-time as `leaderAckTsNs`.
    const int64_t elapsed = leaderAckTsNs - leaderSubmitTsNs;
    if (elapsed > _pairBudgetNs)
    {
      return PairLatencyDecision::CancelLeader;
    }
    return PairLatencyDecision::Wait;
  }

  // Run the configured limits against the current legs. Each leg
  // contributes `referencePrice * targetQty` to gross notional;
  // for limit legs the leg's stored limitPrice is used, for market
  // legs the caller supplies a reference price via marketRefPrices:
  // one entry per leg in the order the legs were added, limit legs
  // included. The entry of a limit leg is not read; zero is no price.
  // `equity` is the strategy's current equity; only consulted when
  // maxConcentrationPct > 0. Returns a breach record; .denied=false
  // means submit is allowed.
  //
  // A limit that the priced legs exceed is reported first. Otherwise a
  // market leg without a price, or an equity that is not a positive
  // finite number, is denied as `missingReference` if a limit needs it.
  GroupRiskBreach precheckSubmission(double equity = 0.0,
                                     const std::vector<Price>& marketRefPrices = {}) const
  {
    GroupRiskBreach out;
    if (_legs.empty() ||
        (_limits.maxGrossNotional.raw() == 0 && _limits.maxConcentrationPct == 0 &&
         _limits.maxLegQty.raw() == 0))
    {
      return out;
    }

    double grossNotional = 0.0;
    std::optional<size_t> unpricedLeg;  // the first market leg without a price
    for (size_t i = 0; i < _legs.size(); ++i)
    {
      const auto& l = _legs[i];

      if (_limits.maxLegQty.raw() != 0 && l.targetQty.raw() > _limits.maxLegQty.raw())
      {
        out.denied = true;
        out.rule = "maxLegQty";
        out.detail = "leg " + std::to_string(i) + " qty exceeds per-leg cap";
        return out;
      }

      double price = 0.0;
      if (l.orderType == 0)
      {
        price = l.limitPrice.toDouble();
      }
      else if (i < marketRefPrices.size() && marketRefPrices[i].raw() != 0)
      {
        price = marketRefPrices[i].toDouble();
      }
      else if (!unpricedLeg)
      {
        unpricedLeg = i;
      }
      grossNotional += std::abs(price * l.targetQty.toDouble());
    }

    if (_limits.maxGrossNotional.raw() != 0 &&
        grossNotional > _limits.maxGrossNotional.toDouble())
    {
      out.denied = true;
      out.rule = "maxGrossNotional";
      out.detail = "basket gross notional exceeds cap";
      return out;
    }

    if (_limits.maxConcentrationPct > 0 && equity > 0)
    {
      double frac = grossNotional / equity;
      if (frac > _limits.maxConcentrationPct)
      {
        out.denied = true;
        out.rule = "maxConcentrationPct";
        out.detail =
            "basket gross notional exceeds concentration limit "
            "vs equity";
        return out;
      }
    }

    if (unpricedLeg &&
        (_limits.maxGrossNotional.raw() != 0 || _limits.maxConcentrationPct > 0))
    {
      out.denied = true;
      out.rule = "missingReference";
      out.detail = "market leg " + std::to_string(*unpricedLeg) + " has no reference price";
      if (*unpricedLeg < marketRefPrices.size())
      {
        out.detail += ": its entry is 0 or not a finite number";
      }
      else
      {
        out.detail += " (prices: " + std::to_string(marketRefPrices.size()) +
                      ", legs: " + std::to_string(_legs.size()) +
                      "); the list has one entry per leg, limit legs included";
      }
      return out;
    }

    if (_limits.maxConcentrationPct > 0 && !(equity > 0 && std::isfinite(equity)))
    {
      out.denied = true;
      out.rule = "missingReference";
      out.detail = "equity is " + std::to_string(equity) +
                   "; the concentration limit needs a positive finite number";
    }
    return out;
  }

  size_t addMarketLeg(SymbolId symbol, uint8_t side, Quantity qty)
  {
    OrderGroupLeg leg{};
    leg.symbol = symbol;
    leg.side = side;
    leg.targetQty = qty;
    leg.orderType = 1;
    _legs.push_back(leg);
    return _legs.size() - 1;
  }

  size_t addLimitLeg(SymbolId symbol, uint8_t side, Price price, Quantity qty)
  {
    OrderGroupLeg leg{};
    leg.symbol = symbol;
    leg.side = side;
    leg.targetQty = qty;
    leg.orderType = 0;
    leg.limitPrice = price;
    _legs.push_back(leg);
    return _legs.size() - 1;
  }

  size_t legCount() const noexcept { return _legs.size(); }

  const OrderGroupLeg& leg(size_t idx) const { return _legs.at(idx); }

  // A new order on the leg, also when the previous one is cancelled or
  // failed. Repeating the id of the order that is already open changes
  // nothing. A leg that is PartiallyFilled or Filled keeps its state: the
  // fills of an order can be reported before its id.
  void recordSubmit(size_t legIdx, OrderId orderId)
  {
    auto& l = _legs.at(legIdx);
    if (hasLiveOrder(l) && l.orderId == orderId)
    {
      return;
    }
    l.orderId = orderId;
    l.cancelDispatched = false;
    if (l.state != LegState::PartiallyFilled && l.state != LegState::Filled)
    {
      l.state = LegState::Submitted;
    }
  }

  // qty is the cumulative filled quantity on the leg, not a delta. Zero, or a
  // value below the recorded one, changes nothing. A fill that arrives after
  // the leg was cancelled or failed is counted and leaves the leg in that
  // state, unless it completes the target.
  void recordFill(size_t legIdx, Quantity cumulativeQty)
  {
    auto& l = _legs.at(legIdx);
    if (cumulativeQty.raw() <= 0 || cumulativeQty < l.filledQty)
    {
      return;
    }
    l.filledQty = cumulativeQty;
    if (!_keptLeg)
    {
      _keptLeg = legIdx;
    }
    if (l.filledQty >= l.targetQty)
    {
      l.state = LegState::Filled;
    }
    else if (!isDead(l))
    {
      l.state = LegState::PartiallyFilled;
    }
  }

  void recordCancel(size_t legIdx)
  {
    _legs.at(legIdx).state = LegState::Cancelled;
  }

  void recordFailure(size_t legIdx)
  {
    _legs.at(legIdx).state = LegState::Failed;
  }

  // Replace-ack landed. Swap in the new exchange order id; the leg
  // keeps its current LegState (Submitted / PartiallyFilled) so the
  // policy state machine continues to track the same leg slot. A cancel
  // dispatched for the former order does not count for the new one.
  void recordReplaceAccepted(size_t legIdx, OrderId newOrderId)
  {
    auto& l = _legs.at(legIdx);
    if (hasLiveOrder(l) && l.orderId != newOrderId)
    {
      l.orderId = newOrderId;
      l.cancelDispatched = false;
    }
  }

  // Replace was rejected (late-replace race, post-only crossed, etc.).
  // The existing order on the leg stays live; no state change. Kept
  // as a no-op for API symmetry and as a hook for future telemetry.
  void recordReplaceRejected(size_t /*legIdx*/) noexcept {}

  // Map an exchange order id back to a leg slot. Returns nullopt if
  // no leg owns this id, and for 0, which means a leg has no order yet.
  // Used by strategies routing an executor replace event back to the
  // OrderGroup.
  std::optional<size_t> findLegByOrderId(OrderId orderId) const noexcept
  {
    for (size_t i = 0; i < _legs.size(); ++i)
    {
      if (orderId != 0 && _legs[i].orderId == orderId)
      {
        return i;
      }
    }
    return std::nullopt;
  }

  OrderGroupState state() const noexcept
  {
    if (_legs.empty())
    {
      return OrderGroupState::Pending;
    }
    bool anyPending = false;
    bool anyFilled = false;
    bool anyFilledQty = false;
    bool allFilled = true;
    bool anyFailed = false;
    bool anyCancelled = false;
    bool allTerminal = true;
    bool anyNonFilledTerminal = false;
    for (const auto& l : _legs)
    {
      anyFilledQty = anyFilledQty || l.filledQty.raw() > 0;
      switch (l.state)
      {
        case LegState::Pending:
          anyPending = true;
          allTerminal = false;
          allFilled = false;
          break;
        case LegState::Submitted:
        case LegState::PartiallyFilled:
          allTerminal = false;
          allFilled = false;
          break;
        case LegState::Filled:
          anyFilled = true;
          break;
        case LegState::Cancelled:
          anyCancelled = true;
          allFilled = false;
          anyNonFilledTerminal = true;
          break;
        case LegState::Failed:
          anyFailed = true;
          allFilled = false;
          anyNonFilledTerminal = true;
          break;
      }
    }

    if (_policy == OrderGroupPolicy::AllOrNothing)
    {
      const bool closedWithoutFills = allTerminal && !anyFilledQty;
      if (anyFailed || ((anyCancelled || _unwinding) && !closedWithoutFills))
      {
        return OrderGroupState::Reverting;
      }
    }
    if (anyPending)
    {
      return OrderGroupState::Pending;
    }
    if (allFilled)
    {
      return OrderGroupState::Filled;
    }
    if (_policy == OrderGroupPolicy::OneSided && anyFilled && !allFilled)
    {
      return OrderGroupState::PartiallyFilled;
    }
    if (allTerminal && !anyFilled)
    {
      return anyCancelled ? OrderGroupState::Cancelled : OrderGroupState::Failed;
    }
    if (anyFilled || anyNonFilledTerminal)
    {
      return OrderGroupState::PartiallyFilled;
    }
    return OrderGroupState::Submitted;
  }

  // Mark a leg's action as dispatched so it is not surfaced again by
  // recommendedActions(). It covers what the latest list offered for the leg:
  // a fill recorded since then stays outstanding, and the cancel of an order
  // replaced since then does not count for the new order. An action that is not
  // in that list is not marked. If the list was never read, the action
  // outstanding now is marked.
  //
  // An AllOrNothing group with a dispatched action goes on unwinding until
  // nothing is open or unreverted, whatever the legs' states become.
  void markActionDispatched(size_t legIdx, OrderGroupAction::Kind kind)
  {
    _legs.at(legIdx);  // throws for an unknown leg
    const auto list = _offered ? *_offered : outstandingActions();
    const auto it = std::find_if(list.begin(), list.end(),
                                 [&](const OrderGroupAction& a)
                                 { return a.legIndex == legIdx && a.kind == kind; });
    if (it != list.end())
    {
      markActionDispatched(*it);
    }
  }

  // Mark exactly the given action, an entry of a list read earlier, whatever
  // was recorded or read since. Call it once per action sent. The latest list
  // no longer offers it, so marking the leg by kind next covers only the rest.
  void markActionDispatched(const OrderGroupAction& action)
  {
    auto& l = _legs.at(action.legIndex);
    if (action.kind == OrderGroupAction::Kind::RevertLeg)
    {
      l.revertedQty = std::min(l.revertedQty + action.qty, l.filledQty);
    }
    else if (l.orderId == action.orderId)
    {
      l.cancelDispatched = true;
    }
    _unwinding = true;
    if (!_offered)
    {
      return;
    }
    const auto it = std::find_if(_offered->begin(), _offered->end(),
                                 [&](const OrderGroupAction& a)
                                 {
                                   return a.legIndex == action.legIndex &&
                                          a.kind == action.kind && a.orderId == action.orderId;
                                 });
    if (it == _offered->end())
    {
      return;
    }
    it->qty = it->qty - action.qty;
    if (it->qty.raw() <= 0)
    {
      _offered->erase(it);
    }
  }

  // Recommended next actions given the current legs / policy: first the
  // cancels, then the reverts, each in leg order, at most one of each per leg.
  // Empty if nothing needs to happen. Actions already marked dispatched (via
  // `markActionDispatched`) are filtered out. The list, cut to its first
  // maxActions entries, is remembered as the offer that the next
  // `markActionDispatched(legIdx, kind)` refers to.
  std::vector<OrderGroupAction> recommendedActions(
      size_t maxActions = std::numeric_limits<size_t>::max())
  {
    _offered = outstandingActions();
    if (_offered->size() > maxActions)
    {
      _offered->resize(maxActions);
    }
    return *_offered;
  }

 private:
  static bool hasLiveOrder(const OrderGroupLeg& l) noexcept
  {
    return l.state == LegState::Submitted || l.state == LegState::PartiallyFilled;
  }

  static bool isDead(const OrderGroupLeg& l) noexcept
  {
    return l.state == LegState::Cancelled || l.state == LegState::Failed;
  }

  std::vector<OrderGroupAction> outstandingActions() const
  {
    std::vector<OrderGroupAction> out;
    const bool unwind = _policy == OrderGroupPolicy::AllOrNothing &&
                        (_unwinding || std::any_of(_legs.begin(), _legs.end(), isDead));
    const bool keepOne = _policy == OrderGroupPolicy::OneSided && _keptLeg.has_value();
    if (!unwind && !keepOne)
    {
      return out;
    }

    // Cancels go first: a market revert could otherwise trade against the
    // resting remainder of the leg it undoes.
    for (size_t i = 0; i < _legs.size(); ++i)
    {
      const auto& l = _legs[i];
      const bool open = hasLiveOrder(l) || l.state == LegState::Pending;
      if (open && !l.cancelDispatched && !(keepOne && i == *_keptLeg))
      {
        OrderGroupAction a{};
        a.kind = OrderGroupAction::Kind::CancelLeg;
        a.legIndex = i;
        a.orderId = l.orderId;
        out.push_back(a);
      }
    }
    if (!unwind)
    {
      return out;
    }
    for (size_t i = 0; i < _legs.size(); ++i)
    {
      const auto& l = _legs[i];
      if (l.filledQty > l.revertedQty)
      {
        OrderGroupAction a{};
        a.kind = OrderGroupAction::Kind::RevertLeg;
        a.legIndex = i;
        a.symbol = l.symbol;
        a.side = (l.side == 0) ? 1 : 0;  // opposite side
        a.qty = l.filledQty - l.revertedQty;
        out.push_back(a);
      }
    }
    return out;
  }

  uint64_t _parentSignalId;
  OrderGroupPolicy _policy;
  std::vector<OrderGroupLeg> _legs;
  GroupRiskLimits _limits{};
  int64_t _pairBudgetNs = 0;
  std::optional<size_t> _keptLeg;                         // OneSided: the first leg to fill
  bool _unwinding = false;                                // an action was marked dispatched
  std::optional<std::vector<OrderGroupAction>> _offered;  // the latest list, less what was marked
};

}  // namespace lrvx
