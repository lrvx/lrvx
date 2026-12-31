"""Tests for the OrderGroup state machine.

`lrvx.OrderGroup` is bound from `include/lrvx/execution/order_group.h`.
"""
from __future__ import annotations

import re

import pytest

import lrvx


def test_best_effort_recommends_nothing() -> None:
    g = lrvx.OrderGroup(parent_signal_id=1, policy=lrvx.OrderGroupPolicy.BEST_EFFORT)
    a = g.add_market_leg(symbol=1, side=0, qty=0.1)
    b = g.add_market_leg(symbol=2, side=1, qty=2.0)
    assert g.leg_count() == 2
    assert g.state() == lrvx.OrderGroupState.PENDING
    g.record_submit(a, 100)
    g.record_submit(b, 101)
    assert g.state() == lrvx.OrderGroupState.SUBMITTED
    g.record_fill(a, 0.1)
    g.record_failure(b)
    assert g.state() == lrvx.OrderGroupState.PARTIALLY_FILLED
    assert g.recommended_actions() == []


def test_one_sided_cancels_remaining_on_first_fill() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ONE_SIDED)
    g.add_limit_leg(symbol=1, side=0, price=50000.0, qty=0.1)
    g.add_limit_leg(symbol=2, side=1, price=3000.0, qty=1.5)
    g.record_submit(0, 200)
    g.record_submit(1, 201)
    g.record_fill(0, 0.1)

    actions = g.recommended_actions()
    assert len(actions) == 1
    assert actions[0]["kind"] == "cancel"
    assert actions[0]["leg_index"] == 1
    assert actions[0]["order_id"] == 201


def test_all_or_nothing_reverts_filled_legs_on_failure() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ALL_OR_NOTHING)
    g.add_market_leg(1, 0, 0.1)
    g.add_market_leg(2, 1, 2.0)
    g.record_submit(0, 300)
    g.record_submit(1, 301)
    g.record_fill(0, 0.1)
    g.record_failure(1)

    assert g.state() == lrvx.OrderGroupState.REVERTING
    actions = g.recommended_actions()
    assert len(actions) == 1
    assert actions[0]["kind"] == "revert"
    assert actions[0]["symbol"] == 1
    # Opposite side of the original BUY (0) → SELL (1)
    assert actions[0]["side"] == 1
    assert actions[0]["qty"] == pytest.approx(0.1)


def test_auto_dispatch_fires_actions_through_strategy() -> None:
    """`auto_dispatch(strategy)` walks the recommended actions
    and emits the matching cancel / revert calls through the strategy.
    A second call is a no-op because each action is marked
    dispatched."""

    class FakeStrat:
        def __init__(self) -> None:
            self.cancels: list = []
            self.market_buys: list = []
            self.market_sells: list = []

        def emit_cancel(self, order_id: int) -> None:
            self.cancels.append(order_id)

        def emit_market_buy(self, symbol: int, qty: float) -> None:
            self.market_buys.append((symbol, qty))

        def emit_market_sell(self, symbol: int, qty: float) -> None:
            self.market_sells.append((symbol, qty))

    s = FakeStrat()
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ALL_OR_NOTHING)
    g.add_market_leg(symbol=1, side=0, qty=0.1)  # buy BTC
    g.add_market_leg(symbol=2, side=1, qty=2.0)  # sell ETH
    g.record_submit(0, 100)
    g.record_submit(1, 101)
    g.record_fill(0, 0.1)
    g.record_failure(1)

    fired = g.auto_dispatch(s)
    assert fired == 1
    # Filled BTC buy → revert as a market sell.
    assert s.market_sells == [(1, pytest.approx(0.1))]
    assert s.market_buys == []
    assert s.cancels == []
    # Idempotent — no double-fire.
    assert g.auto_dispatch(s) == 0


def test_risk_gate_denies_basket_over_concentration_cap() -> None:
    """Group-level risk gate: basket gross notional exceeding the
    concentration cap (% of equity) must deny submission."""
    g = lrvx.OrderGroup()
    g.add_market_leg(symbol=1, side=0, qty=0.1)  # BTC
    g.add_market_leg(symbol=2, side=1, qty=2.0)  # ETH
    g.set_risk_limits(max_concentration_pct=0.05)

    # Equity 100k; leg notionals 0.1 * 50k + 2.0 * 3k = 11k → 11% > 5%.
    breach = g.precheck_submission(equity=100_000.0,
                                    market_ref_prices=[50_000.0, 3_000.0])
    assert breach["denied"] is True
    assert breach["rule"] == "maxConcentrationPct"

    # Smaller basket: 0.001 * 50k + 0.001 * 3k = 53 → well under 5%.
    g2 = lrvx.OrderGroup()
    g2.add_market_leg(symbol=1, side=0, qty=0.001)
    g2.add_market_leg(symbol=2, side=1, qty=0.001)
    g2.set_risk_limits(max_concentration_pct=0.05)
    assert g2.precheck_submission(equity=100_000.0,
                                   market_ref_prices=[50_000.0, 3_000.0])["denied"] is False


def test_risk_gate_per_leg_cap_denies_oversized_leg() -> None:
    g = lrvx.OrderGroup()
    g.add_market_leg(symbol=1, side=0, qty=10.0)
    g.set_risk_limits(max_leg_qty=1.0)
    breach = g.precheck_submission()
    assert breach["denied"] is True
    assert breach["rule"] == "maxLegQty"


NAN = float("nan")
INF = float("inf")

# Each limit that needs prices, far from being reached by the baskets below.
WIDE_LIMITS = {
    "gross": {"max_gross_notional": 500_000.0},
    "concentration": {"max_concentration_pct": 0.5},
}


def _basket(kinds: str, **limits: float) -> lrvx.OrderGroup:
    """One leg of quantity 1 per letter: L is a limit leg at 1000, M a market leg."""
    g = lrvx.OrderGroup()
    for i, kind in enumerate(kinds):
        if kind == "L":
            g.add_limit_leg(symbol=i + 1, side=0, price=1_000.0, qty=1.0)
        else:
            g.add_market_leg(symbol=i + 1, side=0, qty=1.0)
    g.set_risk_limits(**limits)
    return g


def _assert_allowed(breach: dict) -> None:
    assert breach == {"denied": False, "rule": "", "detail": ""}


def _assert_no_price(breach: dict, *numbers: int) -> None:
    assert (breach["denied"], breach["rule"]) == (True, "missingReference")
    written = {int(n) for n in re.findall(r"\d+", breach["detail"])}
    assert set(numbers) <= written, breach["detail"]


def _assert_no_equity(breach: dict) -> None:
    assert (breach["denied"], breach["rule"]) == (True, "missingReference")
    assert "equity" in breach["detail"]


@pytest.mark.parametrize("limits", WIDE_LIMITS.values(), ids=WIDE_LIMITS)
def test_precheck_refuses_a_market_leg_beyond_the_price_list(limits) -> None:
    g = _basket("LLLML", **limits)
    _assert_no_price(g.precheck_submission(equity=1e6), 3, 0, 5)
    _assert_no_price(g.precheck_submission(equity=1e6, market_ref_prices=[5.0]), 3, 1, 5)
    _assert_no_price(g.precheck_submission(1e6, [5.0, 5.0]), 3, 2, 5)
    _assert_allowed(g.precheck_submission(1e6, [5.0, 5.0, 5.0, 5.0]))
    # One price for the one market leg is not a list with an entry per leg.
    _assert_no_price(_basket("LM", **limits).precheck_submission(1e6, [2_000.0]), 1, 2)


@pytest.mark.parametrize("bad", [0.0, -0.0, NAN, INF, -INF])
@pytest.mark.parametrize("limits", WIDE_LIMITS.values(), ids=WIDE_LIMITS)
def test_precheck_refuses_a_market_leg_without_a_usable_price(limits, bad) -> None:
    _assert_no_price(_basket("M", **limits).precheck_submission(1e6, [bad]), 0)
    _assert_no_price(_basket("MLM", **limits).precheck_submission(1e6, [5.0, 5.0, bad]), 2)
    _assert_no_price(_basket("MMMM", **limits).precheck_submission(1e6, [5.0, bad, 5.0, 5.0]), 1)
    # The entry of a limit leg and an entry beyond the last leg are not read.
    _assert_allowed(_basket("LM", **limits).precheck_submission(1e6, [bad, 2_000.0]))
    _assert_allowed(_basket("ML", **limits).precheck_submission(1e6, [2_000.0, bad, bad]))


@pytest.mark.parametrize("limits", WIDE_LIMITS.values(), ids=WIDE_LIMITS)
def test_precheck_needs_no_prices_for_limit_legs(limits) -> None:
    _assert_allowed(_basket("LL", **limits).precheck_submission(equity=1e6))
    _assert_allowed(_basket("MLL", **limits).precheck_submission(1e6, [2_000.0]))
    g = lrvx.OrderGroup()
    g.add_limit_leg(symbol=1, side=0, price=0.0, qty=1.0)
    g.set_risk_limits(**limits)
    _assert_allowed(g.precheck_submission(equity=1e6))


def test_precheck_reads_a_negative_price_as_a_price() -> None:
    refs = [-40_000.0, 1_000.0]
    _assert_allowed(_basket("MM", max_gross_notional=41_000.0).precheck_submission(1e6, refs))
    breach = _basket("MM", max_gross_notional=40_999.0).precheck_submission(1e6, refs)
    assert breach["rule"] == "maxGrossNotional"
    breach = _basket("MM", max_concentration_pct=0.04).precheck_submission(1e6, refs)
    assert breach["rule"] == "maxConcentrationPct"


@pytest.mark.parametrize("equity", [0.0, -5.0, NAN, INF, -INF])
def test_precheck_refuses_concentration_without_a_usable_equity(equity) -> None:
    refs = [0.0, 2_000.0]
    _assert_no_equity(_basket("LM", **WIDE_LIMITS["concentration"]).precheck_submission(equity, refs))
    _assert_no_equity(_basket("L", **WIDE_LIMITS["concentration"]).precheck_submission(equity=equity))
    both = _basket("LM", max_gross_notional=500_000.0, max_concentration_pct=0.5)
    _assert_no_equity(both.precheck_submission(equity, refs))
    # The gross limit alone does not need it.
    _assert_allowed(_basket("LM", **WIDE_LIMITS["gross"]).precheck_submission(equity, refs))


def test_precheck_refuses_concentration_when_equity_is_left_out() -> None:
    _assert_no_equity(
        _basket("LM", **WIDE_LIMITS["concentration"]).precheck_submission(market_ref_prices=[0.0, 2_000.0]))
    _assert_allowed(_basket("LM", **WIDE_LIMITS["gross"]).precheck_submission(market_ref_prices=[0.0, 2_000.0]))


@pytest.mark.parametrize("refs", [[], [0.0], [NAN], [INF, 0.0], [-INF, NAN]], ids=str)
def test_precheck_names_an_exceeded_limit_before_a_missing_price(refs) -> None:
    def rule(**limits: float) -> str:
        return _basket("ML", **limits).precheck_submission(1e6, refs)["rule"]

    assert rule(max_gross_notional=999.0) == "maxGrossNotional"
    assert rule(max_concentration_pct=0.0009) == "maxConcentrationPct"
    assert rule(max_gross_notional=500_000.0, max_concentration_pct=0.0009) == "maxConcentrationPct"
    assert rule(max_gross_notional=999.0, max_leg_qty=0.5) == "maxLegQty"
    assert rule(max_gross_notional=1_000.0) == "missingReference"
    assert rule(max_concentration_pct=0.001) == "missingReference"


@pytest.mark.parametrize("equity", [0.0, -5.0, NAN, INF])
def test_precheck_names_a_missing_price_before_a_missing_equity(equity) -> None:
    g = _basket("LLLML", max_concentration_pct=0.0009)
    _assert_no_price(g.precheck_submission(equity, [5.0]), 3, 1, 5)
    _assert_no_price(g.precheck_submission(equity, [5.0, 5.0, 5.0, NAN]), 3)
    # Without prices and equity an exceeded gross limit is still the answer.
    breach = _basket("LM", max_gross_notional=999.0, max_concentration_pct=0.5).precheck_submission(equity)
    assert breach["rule"] == "maxGrossNotional"


def test_precheck_needs_nothing_for_the_leg_cap_or_without_limits_or_legs() -> None:
    _assert_allowed(_basket("ML", max_leg_qty=1.0).precheck_submission())
    _assert_allowed(_basket("ML", max_leg_qty=1.0).precheck_submission(NAN, [NAN]))
    _assert_allowed(_basket("ML").precheck_submission(NAN, [NAN]))
    everything = {"max_gross_notional": 1.0, "max_concentration_pct": 0.01, "max_leg_qty": 1.0}
    _assert_allowed(_basket("", **everything).precheck_submission())
    _assert_allowed(_basket("", **everything).precheck_submission(NAN, [NAN]))


# A limit leg of 1000 at an equity of 10000 exceeds each of these.
TIGHT_LIMITS = {
    "maxGrossNotional": {"max_gross_notional": 999.0},
    "maxConcentrationPct": {"max_concentration_pct": 0.09},
    "maxLegQty": {"max_leg_qty": 0.5},
}


@pytest.mark.parametrize("others", [
    {}, {"max_gross_notional": 500_000.0, "max_concentration_pct": 0.5, "max_leg_qty": 100.0},
], ids=["alone", "next to valid limits"])
@pytest.mark.parametrize("name, bad, rule", [
    ("max_gross_notional", NAN, "maxGrossNotional"),
    ("max_concentration_pct", NAN, "maxConcentrationPct"),
    ("max_concentration_pct", -0.5, "maxConcentrationPct"),
    ("max_concentration_pct", -1e-12, "maxConcentrationPct"),
    ("max_concentration_pct", -INF, "maxConcentrationPct"),
    ("max_leg_qty", NAN, "maxLegQty"),
])
def test_refused_risk_limits_leave_the_earlier_ones_in_force(name, bad, rule, others) -> None:
    for exceeded, earlier in TIGHT_LIMITS.items():
        g = _basket("L", **earlier)
        with pytest.raises(ValueError, match=rule):
            g.set_risk_limits(**{**others, name: bad})
        assert g.precheck_submission(equity=10_000.0)["rule"] == exceeded


@pytest.mark.parametrize("name", ["max_gross_notional", "max_concentration_pct", "max_leg_qty"])
def test_zero_and_infinite_risk_limits_are_never_exceeded(name) -> None:
    g = _basket("LM", max_gross_notional=999.0, max_concentration_pct=0.09, max_leg_qty=0.5)
    for zero in (0.0, -0.0):
        g.set_risk_limits(**{name: zero})
        _assert_allowed(g.precheck_submission())
    g.set_risk_limits(**{name: INF})
    _assert_allowed(g.precheck_submission(1.0, [0.0, 2_000.0]))


@pytest.mark.parametrize("name, rule", [
    ("max_gross_notional", "maxGrossNotional"), ("max_leg_qty", "maxLegQty")])
def test_negative_gross_and_leg_limits_deny_every_basket(name, rule) -> None:
    for limit in (-1.0, -INF):
        breach = _basket("L", **{name: limit}).precheck_submission(equity=1e6)
        assert (breach["denied"], breach["rule"]) == (True, rule)


def test_auto_dispatch_one_sided_cancels_remaining_legs() -> None:
    class FakeStrat:
        def __init__(self) -> None:
            self.cancels: list = []
            self.market_buys: list = []
            self.market_sells: list = []

        def emit_cancel(self, order_id: int) -> None:
            self.cancels.append(order_id)

        def emit_market_buy(self, symbol: int, qty: float) -> None:
            self.market_buys.append((symbol, qty))

        def emit_market_sell(self, symbol: int, qty: float) -> None:
            self.market_sells.append((symbol, qty))

    s = FakeStrat()
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ONE_SIDED)
    g.add_limit_leg(symbol=1, side=0, price=50000.0, qty=0.1)
    g.add_limit_leg(symbol=2, side=1, price=3000.0, qty=1.5)
    g.record_submit(0, 200)
    g.record_submit(1, 201)
    g.record_fill(0, 0.1)
    fired = g.auto_dispatch(s)
    assert fired == 1
    assert s.cancels == [201]


def test_pair_latency_decision_returns_wait_when_unset() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ONE_SIDED)
    g.add_limit_leg(symbol=1, side=0, price=50000.0, qty=0.1)
    g.add_limit_leg(symbol=2, side=1, price=3000.0, qty=1.5)
    assert g.pair_latency_decision(0, 0, False) == "wait"


def test_pair_latency_decision_paths() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ONE_SIDED)
    g.add_limit_leg(symbol=1, side=0, price=50000.0, qty=0.1)
    g.add_limit_leg(symbol=2, side=1, price=3000.0, qty=1.5)
    g.set_pair_latency_budget_ns(50_000_000)  # 50 ms

    submit_ts = 1_000_000_000
    # Ack within budget → submit follower.
    assert g.pair_latency_decision(submit_ts, submit_ts + 30_000_000, True) == "submit_follower"
    # Ack over budget → cancel leader.
    assert g.pair_latency_decision(submit_ts, submit_ts + 60_000_000, True) == "cancel_leader"
    # No ack yet, still inside budget → keep waiting.
    assert g.pair_latency_decision(submit_ts, submit_ts + 10_000_000, False) == "wait"
    # No ack yet, past budget → cancel leader on timeout.
    assert g.pair_latency_decision(submit_ts, submit_ts + 80_000_000, False) == "cancel_leader"


def test_partial_fill_marks_leg_partially_filled() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.BEST_EFFORT)
    g.add_market_leg(1, 0, 0.5)
    g.record_submit(0, 400)
    g.record_fill(0, 0.2)  # half of target
    assert g.leg_state(0) == lrvx.LegState.PARTIALLY_FILLED
    g.record_fill(0, 0.5)
    assert g.leg_state(0) == lrvx.LegState.FILLED


# ── auto_dispatch ────────────────────────────────────────────────


class _Strategy:
    """Records what auto_dispatch sends; `on_emit` runs inside every emit."""

    def __init__(self, on_emit=None) -> None:
        self.sent = []
        self.on_emit = on_emit

    def _emit(self, *action) -> None:
        # A dispatch that repeats itself must end as a failed test.
        assert len(self.sent) < 20, f"still sending: {self.sent[-3:]}"
        self.sent.append(action)
        if self.on_emit is not None:
            self.on_emit(*action)

    def emit_cancel(self, order_id):
        self._emit("cancel", order_id)

    def emit_market_buy(self, symbol, qty):
        self._emit("buy", symbol, qty)

    def emit_market_sell(self, symbol, qty):
        self._emit("sell", symbol, qty)


def _pair(policy=lrvx.OrderGroupPolicy.ALL_OR_NOTHING):
    """Buy 1.0 of symbol 1 (order 300), sell 10.0 of symbol 2 (order 301)."""
    g = lrvx.OrderGroup(policy=policy)
    g.add_market_leg(1, 0, 1.0)
    g.add_market_leg(2, 1, 10.0)
    g.record_submit(0, 300)
    g.record_submit(1, 301)
    return g


def test_part_filled_then_cancelled_leg_is_reverted() -> None:
    g = _pair()
    g.record_fill(0, 0.6)
    g.record_cancel(0)
    g.record_failure(1)
    assert g.state() == lrvx.OrderGroupState.REVERTING
    s = _Strategy()
    assert g.auto_dispatch(s) == 1
    assert s.sent == [("sell", 1, 0.6)]
    assert g.auto_dispatch(s) == 0


def test_resting_part_filled_leg_is_cancelled_and_reverted() -> None:
    g = _pair()
    g.record_fill(0, 0.6)
    g.record_failure(1)
    assert g.recommended_actions() == [
        {"kind": "cancel", "leg_index": 0, "order_id": 300},
        {"kind": "revert", "leg_index": 0, "symbol": 1, "side": 1, "qty": 0.6},
    ]
    s = _Strategy()
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("cancel", 300), ("sell", 1, 0.6)]

    g.record_fill(0, 1.0)
    assert g.auto_dispatch(s) == 1
    assert s.sent[2:] == [("sell", 1, 0.4)]
    assert g.auto_dispatch(s) == 0


def test_nested_auto_dispatch_leaves_the_work_to_the_outer_call() -> None:
    g = _pair()
    g.record_fill(0, 0.6)
    g.record_failure(1)
    nested = []
    s = _Strategy(lambda *_: nested.append(g.auto_dispatch(s)))
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("cancel", 300), ("sell", 1, 0.6)]
    assert nested == [0, 0]
    assert g.auto_dispatch(s) == 0


def test_nested_auto_dispatch_one_sided() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ONE_SIDED)
    for i in range(3):
        g.add_limit_leg(symbol=1 + i, side=0, price=100.0, qty=1.0)
        g.record_submit(i, 200 + i)
    g.record_fill(0, 0.5)
    g.record_fill(1, 0.25)
    nested = []
    s = _Strategy(lambda *_: nested.append(g.auto_dispatch(s)))
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("cancel", 201), ("cancel", 202)]
    assert nested == [0, 0]


def test_fill_reported_inside_the_cancel_is_reverted_by_the_same_call() -> None:
    g = _pair()
    g.record_failure(1)
    nested = []

    def exchange(kind, *_) -> None:
        if kind == "cancel":
            g.record_fill(0, 0.25)
            g.record_cancel(0)
        nested.append(g.auto_dispatch(s))

    s = _Strategy(exchange)
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("cancel", 300), ("sell", 1, 0.25)]
    assert nested == [0, 0]
    assert g.auto_dispatch(s) == 0


def test_fill_reported_inside_the_legs_own_revert_is_reverted_next() -> None:
    g = _pair()
    g.record_fill(0, 0.6)
    g.record_cancel(0)
    g.record_failure(1)
    s = _Strategy(lambda *_: g.record_fill(0, 1.0))
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("sell", 1, 0.6), ("sell", 1, 0.4)]
    assert g.auto_dispatch(s) == 0


def test_list_read_inside_an_emit_does_not_count_as_sent() -> None:
    g = _pair()
    g.record_fill(0, 0.6)
    g.record_cancel(0)
    g.record_failure(1)

    def look(*_) -> None:
        g.record_fill(0, 1.0)
        g.recommended_actions()

    s = _Strategy(look)
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("sell", 1, 0.6), ("sell", 1, 0.4)]


def _three_legs():
    """Buy 1.0 of symbol 1 (300), sell 10.0 of 2 (301), buy 4.0 of 3 (302, failed)."""
    g = _pair()
    g.record_submit(g.add_market_leg(3, 0, 4.0), 302)
    g.record_failure(2)
    return g


@pytest.mark.parametrize("filled, cancels", [(10.0, [300]), (4.0, [300, 301])])
def test_revert_sent_and_marked_inside_a_cancel_goes_out_once(filled: float, cancels: list) -> None:
    g = _three_legs()
    g.record_fill(0, 0.5)
    g.record_fill(1, filled)
    position = {1: 0.5, 2: -filled}

    def exchange(kind, *order) -> None:
        if (kind, *order) == ("cancel", 300):
            position[2] += filled
            g.mark_action_dispatched(1, "revert")
        elif kind != "cancel":
            symbol, qty = order
            position[symbol] += qty if kind == "buy" else -qty

    s = _Strategy(exchange)
    assert g.auto_dispatch(s) == len(cancels) + 1
    assert s.sent == [("cancel", i) for i in cancels] + [("sell", 1, 0.5)]
    assert position == {1: 0.0, 2: 0.0}
    assert g.auto_dispatch(s) == 0


def test_cancel_sent_and_marked_inside_another_goes_out_once() -> None:
    g = _three_legs()
    g.record_fill(0, 0.5)
    g.record_fill(1, 4.0)
    position = {1: 0.5, 2: -4.0}

    def exchange(kind, *order) -> None:
        if kind == "cancel":
            g.mark_action_dispatched(1, "cancel")
        else:
            symbol, qty = order
            position[symbol] += qty if kind == "buy" else -qty

    s = _Strategy(exchange)
    assert g.auto_dispatch(s) == 3
    assert s.sent == [("cancel", 300), ("sell", 1, 0.5), ("buy", 2, 4.0)]
    assert position == {1: 0.0, 2: 0.0}
    assert g.auto_dispatch(s) == 0


@pytest.mark.parametrize("order_id", [2**53, 2**53 + 1, 2**64 - 1])
def test_order_ids_are_exact(order_id) -> None:
    g = _pair()
    g.record_submit(1, order_id)
    assert g.leg_order_id(1) == order_id
    assert g.find_leg_by_order_id(order_id) == 1
    assert g.find_leg_by_order_id(order_id - 1) is None
    g.record_submit(1, 301)
    g.record_replace_accepted(0, order_id)
    assert g.leg_order_id(0) == order_id
    assert g.find_leg_by_order_id(order_id) == 0
    g.record_failure(1)
    assert g.recommended_actions() == [
        {"kind": "cancel", "leg_index": 0, "order_id": order_id},
    ]
    s = _Strategy()
    assert g.auto_dispatch(s) == 1
    assert s.sent == [("cancel", order_id)]
    assert g.auto_dispatch(s) == 0


@pytest.mark.parametrize("bad", [300.5, float("nan"), -1, 2**64, "300", None])
def test_other_order_ids_are_refused(bad) -> None:
    g = _pair()
    for call in (lambda: g.record_submit(0, bad), lambda: g.record_replace_accepted(0, bad),
                 lambda: g.find_leg_by_order_id(bad)):
        with pytest.raises(TypeError):
            call()
    assert g.leg_order_id(0) == 300
    assert g.leg_state(0) == lrvx.LegState.SUBMITTED


def test_id_after_a_fill_keeps_the_leg_as_filled_as_it_is() -> None:
    g = lrvx.OrderGroup(policy=lrvx.OrderGroupPolicy.ALL_OR_NOTHING)
    g.add_market_leg(1, 0, 1.0)
    g.add_market_leg(2, 1, 10.0)
    g.record_fill(0, 0.5)
    g.record_fill(1, 10.0)
    for ids in ([300, 301], [302, 303]):
        g.record_submit(0, ids[0])
        g.record_submit(1, ids[1])
        assert [g.leg_state(i) for i in range(2)] == [
            lrvx.LegState.PARTIALLY_FILLED, lrvx.LegState.FILLED]
        assert [g.leg_order_id(i) for i in range(2)] == ids


def test_zero_is_not_the_id_of_any_leg() -> None:
    g = lrvx.OrderGroup()
    g.add_market_leg(1, 0, 1.0)
    assert g.find_leg_by_order_id(0) is None
    g.record_submit(0, 0)
    assert g.find_leg_by_order_id(0) is None


def test_order_replaced_inside_its_cancel_is_cancelled_too() -> None:
    g = _pair()
    g.record_failure(1)

    def exchange(_kind, order_id) -> None:
        if order_id == 300:
            g.record_replace_accepted(0, 302)

    s = _Strategy(exchange)
    assert g.auto_dispatch(s) == 2
    assert s.sent == [("cancel", 300), ("cancel", 302)]
    assert g.auto_dispatch(s) == 0


@pytest.mark.parametrize("broken, left", [
    ("cancel", [("cancel", 300), ("buy", 2, 10.0)]),
    ("buy", [("buy", 2, 10.0)]),
])
def test_emit_that_raises_leaves_its_action_undispatched(broken, left) -> None:
    g = _pair()
    g.add_market_leg(3, 0, 5.0)
    g.record_submit(2, 302)
    g.record_fill(1, 10.0)
    g.record_failure(2)
    error = RuntimeError("no connection")

    def fail(kind, *_) -> None:
        if kind == broken:
            raise error

    with pytest.raises(RuntimeError) as caught:
        g.auto_dispatch(_Strategy(fail))
    assert caught.value is error

    s = _Strategy()
    assert g.auto_dispatch(s) == len(left)
    assert s.sent == left
    assert g.auto_dispatch(s) == 0


def test_fill_reported_by_an_emit_that_raises_is_not_lost() -> None:
    g = _pair()
    g.record_fill(0, 0.6)
    g.record_cancel(0)
    g.record_failure(1)

    def fail(*_) -> None:
        g.record_fill(0, 1.0)
        assert g.auto_dispatch(s) == 0
        raise RuntimeError("no connection")

    s = _Strategy(fail)
    with pytest.raises(RuntimeError, match="no connection"):
        g.auto_dispatch(s)
    assert s.sent == [("sell", 1, 0.6)]

    s = _Strategy()
    assert g.auto_dispatch(s) == 1
    assert s.sent == [("sell", 1, 1.0)]


def test_strategy_without_the_emit_method_does_not_block_the_group() -> None:
    g = _pair()
    g.record_failure(1)
    with pytest.raises(AttributeError):
        g.auto_dispatch(object())
    s = _Strategy()
    assert g.auto_dispatch(s) == 1
    assert s.sent == [("cancel", 300)]


def test_another_group_can_be_dispatched_inside_an_emit() -> None:
    outer, inner = _pair(), _pair()
    outer.record_failure(1)
    inner.record_failure(0)
    inner_strategy = _Strategy()
    fired = []
    s = _Strategy(lambda *_: fired.append(inner.auto_dispatch(inner_strategy)))
    assert outer.auto_dispatch(s) == 1
    assert fired == [1]
    assert s.sent == [("cancel", 300)]
    assert inner_strategy.sent == [("cancel", 301)]


# ── mark_action_dispatched ───────────────────────────────────────


def _broken_pair():
    """Leg 0 holds 0.5 of 1.0 and still rests; leg 1 failed."""
    g = _pair()
    g.record_fill(0, 0.5)
    g.record_failure(1)
    return g


def _listed(g) -> list:
    return [(a["kind"], a["order_id"] if a["kind"] == "cancel" else a["qty"])
            for a in g.recommended_actions()]


def test_mark_action_dispatched_marks_the_action_of_its_kind() -> None:
    g = _broken_pair()
    assert _listed(g) == [("cancel", 300), ("revert", 0.5)]
    g.mark_action_dispatched(0, "cancel")
    assert _listed(g) == [("revert", 0.5)]
    # The fill came after the list was read, so the mark does not cover it.
    g.record_fill(0, 0.75)
    g.mark_action_dispatched(0, "revert")
    assert _listed(g) == [("revert", 0.25)]

    g = _broken_pair()
    g.mark_action_dispatched(0, "revert")
    assert _listed(g) == [("cancel", 300)]


@pytest.mark.parametrize("args, error", [
    ((0, "Cancel"), ValueError),
    ((0, "REVERT"), ValueError),
    ((0, ""), ValueError),
    ((0, None), TypeError),
    ((0,), TypeError),
])
def test_mark_action_dispatched_refuses_a_wrong_kind(args, error) -> None:
    g = _broken_pair()
    assert _listed(g) == [("cancel", 300), ("revert", 0.5)]
    with pytest.raises(error):
        g.mark_action_dispatched(*args)
    assert _listed(g) == [("cancel", 300), ("revert", 0.5)]
