"""Orders of the simulator that must not do more than they were sent for.

A reduce-only order never opens a position, the exits of a bracket sell what
the entry bought, a liquidation is sent once, and what a liquidation left
unpaid is paid by the other side of the contract.
"""
from __future__ import annotations

import pytest

import lrvx

LATENCY = 50


def _sim(position=0.0):
    sim = lrvx.SimulatedExecutor()
    _book(sim, 100.0)
    if position:
        side = "buy" if position > 0 else "sell"
        sim.submit_order(900, side, 0.0, abs(position))
        assert _net(sim) == position
    return sim


def _book(sim, mid, symbol=1):
    # Deep enough to show that nothing waits at the prices in between.
    sim.on_book_snapshot(
        symbol,
        [(mid - 0.5, 1000.0), (mid - 50.0, 1000.0)],
        [(mid + 0.5, 1000.0), (mid + 50.0, 1000.0)],
    )


def _net(sim, symbol=1):
    return round(
        sum(
            f["quantity"] if f["side"] == "buy" else -f["quantity"]
            for f in sim.fills_list()
            if f["symbol"] == symbol
        ),
        8,
    )


def _fills(sim, order_id):
    return [
        (f["price"], round(f["quantity"], 8))
        for f in sim.fills_list()
        if f["order_id"] == order_id
    ]


# Reduce-only


@pytest.mark.parametrize("position, exits, prices", [(1.0, "sell", (101.0, 102.0, 103.0)),
                                                     (-1.0, "buy", (99.0, 98.0, 97.0))])
def test_two_reduce_only_orders_close_the_position_once(position, exits, prices):
    sim = _sim(position)
    for order_id, price in zip((1, 2), prices):
        sim.submit_order(order_id, exits, price, 1.0, type="limit", reduce_only=True)
    sim.on_trade(1, prices[2], position > 0)
    assert _fills(sim, 1) == [(prices[0], 1.0)]
    assert _fills(sim, 2) == []
    assert not sim.order_is_live(2)
    assert _net(sim) == 0.0


def test_a_reduce_only_order_fills_what_is_left_of_the_position():
    sim = _sim(1.0)
    sim.submit_order(1, "sell", 101.0, 1.0, type="limit", reduce_only=True)
    sim.submit_order(2, "sell", 0.0, 0.6)
    sim.on_trade(1, 102.0, True)
    assert _fills(sim, 1) == [(101.0, 0.4)]
    assert not sim.order_is_live(1)
    assert _net(sim) == 0.0


def test_a_reduce_only_stop_does_not_open_a_position_when_it_is_triggered():
    sim = _sim(1.0)
    sim.submit_order(1, "sell", 0.0, 1.0, type="stop_market", trigger=95.0, reduce_only=True)
    sim.submit_order(2, "sell", 0.0, 1.0)
    _book(sim, 94.0)
    sim.on_trade(1, 94.0, False)
    assert _fills(sim, 1) == []
    assert not sim.order_is_live(1)
    assert _net(sim) == 0.0


def test_a_reduce_only_order_is_measured_again_when_it_arrives():
    sim = _sim(1.0)
    sim.set_submit_ack_latency(LATENCY)
    sim.submit_order(1, "sell", 0.0, 1.0)
    sim.submit_order(2, "sell", 0.0, 1.0, reduce_only=True)
    sim.advance_clock(LATENCY)
    _book(sim, 100.0)
    assert _fills(sim, 1) == [(99.5, 1.0)]
    assert _fills(sim, 2) == []
    assert _net(sim) == 0.0


# Brackets


def _bracket(sim, side="buy", quantity=10.0, entry_type="market", entry_price=0.0):
    long = side == "buy"
    exits = "sell" if long else "buy"
    sim.submit_bracket(
        bracket_id=1000, symbol=1,
        entry_side=side, entry_type=entry_type, entry_price=entry_price, quantity=quantity,
        tp_side=exits, tp_type="limit", tp_price=110.0 if long else 90.0,
        stop_side=exits, stop_type="stop_market", stop_trigger_price=90.0 if long else 110.0,
    )


@pytest.mark.parametrize("side, target, stop", [("buy", 110.0, 89.0), ("sell", 90.0, 111.0)])
def test_the_stop_sells_what_the_take_profit_left(side, target, stop):
    sim = lrvx.SimulatedExecutor()
    sim.set_queue_model("tob")
    _book(sim, 100.0)
    _bracket(sim, side)
    held = 10.0 if side == "buy" else -10.0
    assert _net(sim) == held

    sim.on_trade_qty(1, target, 4.0, side == "buy")
    assert _net(sim) == held * 0.6
    assert sim.bracket_state(1000) == "entry_filled"

    _book(sim, stop)
    sim.on_trade_qty(1, stop, 1.0, side != "buy")
    assert _net(sim) == 0.0
    assert sim.bracket_state(1000) == "stop_filled"


def test_the_bracket_is_over_when_the_take_profit_closed_all_of_it():
    sim = lrvx.SimulatedExecutor()
    sim.set_queue_model("tob")
    _book(sim, 100.0)
    _bracket(sim)
    states = []
    for _ in range(3):
        sim.on_trade_qty(1, 110.0, 4.0, True)
        states.append((_net(sim), sim.bracket_state(1000)))
    assert states == [(6.0, "entry_filled"), (2.0, "entry_filled"), (0.0, "tp_filled")]
    _book(sim, 80.0)
    sim.on_trade(1, 80.0, False)
    assert _net(sim) == 0.0


def test_canceling_a_bracket_with_a_position_cancels_both_exits():
    sim = _sim()
    _bracket(sim)
    sim.cancel_bracket(1000)
    assert sim.bracket_state(1000) == "canceled"
    for price in (120.0, 80.0):
        _book(sim, price)
        sim.on_trade(1, price, price > 100.0)
    assert _net(sim) == 10.0


# Post-only


@pytest.mark.parametrize("latency", [0, LATENCY])
def test_a_post_only_order_never_takes(latency):
    sim = _sim()
    sim.set_submit_ack_latency(latency)
    sim.submit_order(1, "buy", 101.0, 1.0, type="limit", tif="post_only")
    sim.submit_order(2, "buy", 99.0, 1.0, type="limit", tif="post_only")
    sim.advance_clock(latency)
    _book(sim, 100.0)
    assert not sim.order_is_live(1)
    assert sim.order_is_live(2)
    sim.on_trade(1, 98.0, False)
    assert [(f["order_id"], f["price"], f["is_maker"]) for f in sim.fills_list()] == [
        (2, 99.0, True)
    ]


# Liquidation orders


def _engine(fund=0.0):
    engine = lrvx.LiquidationEngine()
    engine.set_liquidation_slippage_bps(0.0)
    engine.set_insurance_fund_capital(fund)
    return engine


@pytest.mark.parametrize("latency", [0, 1, LATENCY])
def test_a_position_is_liquidated_by_one_order(latency):
    sim = lrvx.SimulatedExecutor()
    sim.set_submit_ack_latency(latency)
    engine = _engine(fund=1000.0)
    engine.set_executor(sim)
    engine.open_position(1, 1, 10.0, 100.0, 50.0)

    liquidated = []
    for now in range(0, 4 * LATENCY, 10):
        sim.advance_clock(now)
        sim.on_book_snapshot(1, [(90.0, 1000.0)], [(91.0, 1000.0)])
        liquidated += engine.on_mark(1, 90.0)["liquidated"]

    assert liquidated == [1]
    assert engine.liquidations_count() == 1
    assert [(f["side"], f["price"], f["quantity"]) for f in sim.fills_list()] == [
        ("sell", 90.0, 10.0)
    ]
    assert engine.position_count() == 0
    assert engine.deficits_paid_by_fund() == [50.0]
    assert engine.insurance_fund_balance() == 950.0


def test_an_order_of_a_position_that_is_gone_is_canceled():
    sim = lrvx.SimulatedExecutor()
    engine = _engine()
    engine.set_executor(sim)
    engine.open_position(1, 1, 10.0, 100.0, 150.0)
    engine.open_position(2, 1, 10.0, 100.0, 50.0)
    # Nobody bids, so the order waits.
    assert engine.on_mark(1, 90.0)["liquidated"] == []
    engine.close_position(2, 1)
    engine.on_mark(1, 90.0)
    sim.on_book_snapshot(1, [(90.0, 1000.0)], [(91.0, 1000.0)])
    assert engine.on_mark(1, 90.0)["liquidated"] == []
    assert sim.fills_list() == []
    assert engine.position_count() == 1


# Deficits


@pytest.mark.parametrize("sign", [1.0, -1.0])
def test_the_other_side_of_the_contract_pays(sign):
    def price(p):
        return 100.0 + sign * (p - 100.0)

    engine = _engine()
    engine.open_position(1, 1, sign * 10.0, price(100.0), 50.0)
    winner = lrvx.Account(account_id=2, equity=500.0)
    winner.open_position(1, sign * 10.0, price(50.0))
    other = lrvx.Account(account_id=3, equity=1000.0)
    other.open_position(1, sign * -10.0, price(100.0))
    engine.attach_account(winner)
    engine.attach_account(other)

    out = engine.on_mark(1, price(90.0))
    assert out["liquidated"] == [1]
    assert out["adl_closed_out"] == [3]
    assert engine.deficits_paid_by_adl() == [50.0]
    assert winner.position_count() == 1
    assert other.equity() == 1050.0


def test_deficits_of_both_sides_are_settled_apart():
    engine = _engine(fund=40.0)
    engine.open_position(1, 1, 10.0, 100.0, 40.0)  # short of 60
    engine.open_position(2, 1, -10.0, 80.0, 80.0)  # short of 20
    engine.open_position(3, 1, -10.0, 100.0, 1000.0)
    engine.open_position(4, 1, 10.0, 80.0, 1000.0)
    out = engine.on_mark(1, 90.0)
    assert sorted(out["liquidated"]) == [1, 2]
    assert out["insurance_payments_count"] == 1
    assert engine.deficits_paid_by_fund() == [40.0]
    assert sorted(out["adl_closed_out"]) == [3, 4]
    assert sorted(engine.deficits_paid_by_adl()) == [10.0, 30.0]


def test_a_cross_account_with_a_position_left_has_no_deficit():
    engine = _engine(fund=1000.0)
    engine.add_tier(0.0, 0.005)
    account = lrvx.Account(account_id=1, equity=10.0)
    account.open_position(1, 10.0, 100.0)
    account.open_position(2, 10.0, 100.0)
    engine.attach_account(account)

    out = engine.on_marks([(1, 110.0), (2, 89.9)])
    assert out["liquidated"] == [1]
    assert account.position_count() == 1
    assert account.equity() == -91.0
    assert engine.insurance_fund_balance() == 1000.0

    out = engine.on_mark(1, 105.0)
    assert out["liquidated"] == [1]
    assert account.position_count() == 0
    assert account.equity() == 0.0
    assert engine.insurance_fund_balance() == pytest.approx(959.0)
