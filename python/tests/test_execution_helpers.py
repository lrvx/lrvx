"""What the execution helpers promise in Python: the order tracker knows the
quantity of an order, the executors show the rate limit they charge, and an
order id names one live order.
"""
from __future__ import annotations

import gc
import weakref

import pytest

import lrvx


BTC = 1


# ── OrderTracker ──────────────────────────────────────────────────────


def test_a_partial_fill_leaves_the_order_partially_filled() -> None:
    tracker = lrvx.OrderTracker()
    assert tracker.on_submitted(1, "x-1", quantity=2.0)

    assert tracker.on_filled(1, 0.5)
    order = tracker.get(1)
    assert order["status"] == "partially_filled"
    assert order["quantity"] == 2.0
    assert order["filled"] == 0.5
    assert order["is_terminal"] is False
    assert tracker.is_active(1)
    assert tracker.active_count() == 1


@pytest.mark.parametrize("fills", [[2.0], [0.5, 1.5], [0.5, 0.5, 1.0]])
def test_fills_up_to_the_quantity_fill_the_order(fills: list[float]) -> None:
    tracker = lrvx.OrderTracker()
    tracker.on_submitted(1, "x-1", quantity=2.0)
    for quantity in fills:
        assert not tracker.get(1)["is_terminal"]
        assert tracker.on_filled(1, quantity)
    order = tracker.get(1)
    assert order["status"] == "filled"
    assert order["filled"] == 2.0
    assert order["is_terminal"] is True
    assert not tracker.is_active(1)
    assert tracker.active_count() == 0
    assert not tracker.on_filled(1, 1.0)


def test_fills_beyond_what_the_engine_holds_fill_the_order() -> None:
    tracker = lrvx.OrderTracker()
    tracker.on_submitted(1, "x-1", quantity=9e10)
    tracker.on_filled(1, 5e10)
    tracker.on_filled(1, 5e10)
    order = tracker.get(1)
    assert order["status"] == "filled"
    assert order["filled"] >= 9e10


def test_a_submitted_order_reports_its_quantity() -> None:
    tracker = lrvx.OrderTracker()
    tracker.on_submitted(1, "x-1", "mine-1", quantity=0.25)
    assert tracker.get(1) == {
        "order_id": 1,
        "exchange_order_id": "x-1",
        "client_order_id": "mine-1",
        "status": "submitted",
        "quantity": 0.25,
        "filled": 0.0,
        "is_terminal": False,
    }


def test_a_partially_filled_order_can_be_cancelled() -> None:
    tracker = lrvx.OrderTracker()
    tracker.on_submitted(1, "x-1", quantity=2.0)
    tracker.on_filled(1, 0.5)
    assert tracker.on_canceled(1)
    order = tracker.get(1)
    assert order["status"] == "canceled"
    assert (order["quantity"], order["filled"]) == (2.0, 0.5)


@pytest.mark.parametrize("quantity", [0.0, -1.0, 1e-12, float("nan")])
def test_a_quantity_that_is_not_positive_is_refused(quantity: float) -> None:
    tracker = lrvx.OrderTracker()
    with pytest.raises(ValueError, match="quantity must be positive"):
        tracker.on_submitted(1, "x-1", quantity=quantity)
    assert tracker.get(1) is None
    assert tracker.total_count() == 0
    assert tracker.on_submitted(1, "x-1", quantity=1.0)


@pytest.mark.parametrize("quantity", [float("inf"), 1e12])
def test_a_quantity_the_engine_cannot_hold_is_refused(quantity: float) -> None:
    tracker = lrvx.OrderTracker()
    with pytest.raises(ValueError, match="quantity is too large"):
        tracker.on_submitted(1, "x-1", quantity=quantity)
    assert tracker.get(1) is None


def test_the_quantity_is_a_required_keyword() -> None:
    tracker = lrvx.OrderTracker()
    with pytest.raises(TypeError):
        tracker.on_submitted(1, "x-1")
    with pytest.raises(TypeError):
        tracker.on_submitted(1, "x-1", "mine-1", 2.0)
    assert tracker.total_count() == 0


# ── The two executors ─────────────────────────────────────────────────


def _simulated() -> lrvx.SimulatedExecutor:
    return lrvx.SimulatedExecutor()


def _venue() -> lrvx.VenueExecutor:
    executor = lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0).executor()
    executor.clear_rate_limit_policy()
    return executor


@pytest.fixture(params=[_simulated, _venue], ids=["simulated", "venue"])
def executor(request):
    made = request.param()
    made.on_bar(BTC, 100.0)
    return made


def _limit(capacity: int) -> lrvx.RateLimitPolicy:
    policy = lrvx.RateLimitPolicy()
    policy.add_bucket(name="orders", window_ns=1_000_000_000, capacity=capacity)
    return policy


def _used(policy: lrvx.RateLimitPolicy) -> int:
    return policy.bucket_states(0)[0]["used"]


def _rest(executor, order_id: int, price: float = 90.0, quantity: float = 1.0) -> None:
    executor.submit_order(order_id, "buy", price, quantity, type="limit", symbol=BTC)


def _fills(executor) -> list[tuple[int, float]]:
    return [(fill["order_id"], fill["quantity"]) for fill in executor.fills_list()]


# ── rate_limit_policy ─────────────────────────────────────────────────


def test_without_a_policy_there_is_none_to_read(executor) -> None:
    assert executor.rate_limit_policy is None
    executor.set_rate_limit_policy(_limit(3))
    assert executor.rate_limit_policy is not None
    executor.clear_rate_limit_policy()
    assert executor.rate_limit_policy is None


def test_a_venue_stack_comes_with_the_policy_of_its_venue() -> None:
    executor = lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0).executor()
    executor.on_bar(BTC, 100.0)
    _rest(executor, 1)
    assert _used(executor.rate_limit_policy) == 1


def test_the_executor_charges_the_policy_it_shows(executor) -> None:
    given = _limit(2)
    executor.set_rate_limit_policy(given)
    held = executor.rate_limit_policy
    assert _used(held) == 0
    _rest(executor, 1)
    assert _used(held) == 1
    _rest(executor, 2)
    _rest(executor, 3)
    assert _used(held) == _used(executor.rate_limit_policy) == 2
    assert _used(given) == 0

    executor.on_trade_qty(BTC, 80.0, 100.0, False)
    assert sorted(_fills(executor)) == [(1, 1.0), (2, 1.0)]


def test_tokens_taken_from_the_shown_policy_are_gone_for_the_executor(executor) -> None:
    executor.set_rate_limit_policy(_limit(1))
    assert executor.rate_limit_policy.try_consume("submit", 0)
    _rest(executor, 1)
    executor.on_trade_qty(BTC, 80.0, 100.0, False)
    assert _fills(executor) == []


@pytest.mark.parametrize("make", [_simulated, _venue], ids=["simulated", "venue"])
def test_the_shown_policy_keeps_its_executor_alive(make) -> None:
    executor = make()
    executor.on_bar(BTC, 100.0)
    executor.set_rate_limit_policy(_limit(5))
    _rest(executor, 1)
    alive = weakref.ref(executor)
    policy = executor.rate_limit_policy

    del executor
    gc.collect()
    assert alive() is not None
    others = [make() for _ in range(50)]
    assert policy.bucket_states(0)[0]["capacity"] == 5
    assert _used(policy) == 1

    del policy, others
    gc.collect()
    assert alive() is None


def test_a_policy_read_before_it_was_cleared_can_still_be_read(executor) -> None:
    executor.set_rate_limit_policy(_limit(5))
    policy = executor.rate_limit_policy
    executor.clear_rate_limit_policy()
    del executor
    gc.collect()
    assert isinstance(policy.bucket_states(0), list)


# ── Duplicate order ids ───────────────────────────────────────────────


def test_a_submit_under_a_live_id_leaves_the_first_order_alone(executor) -> None:
    _rest(executor, 1, price=90.0, quantity=2.0)
    executor.submit_order(1, "buy", 0.0, 5.0, type="market", symbol=BTC)
    assert _fills(executor) == []

    executor.on_trade_qty(BTC, 80.0, 100.0, False)
    assert _fills(executor) == [(1, 2.0)]


def test_the_id_of_an_ended_order_is_free(executor) -> None:
    _rest(executor, 1)
    executor.cancel_order(1)
    executor.submit_order(1, "buy", 0.0, 3.0, type="market", symbol=BTC)
    executor.submit_order(1, "buy", 0.0, 4.0, type="market", symbol=BTC)
    assert _fills(executor) == [(1, 3.0), (1, 4.0)]


def test_a_refused_duplicate_is_reported_with_its_reason() -> None:
    executor = _venue()
    executor.on_bar(BTC, 100.0)
    _rest(executor, 1)
    events = executor.record_order_events(lambda: _rest(executor, 1, price=91.0))
    assert [(e["order_id"], e["status"], e["reason"]) for e in events] == [
        (1, "REJECTED", "duplicate_order_id")
    ]
    ended = executor.record_order_events(lambda: executor.cancel_order(1))
    assert [e["status"] for e in ended] == ["CANCELED"]


def test_an_order_waiting_for_its_ack_holds_its_id() -> None:
    executor = _simulated()
    executor.on_bar(BTC, 100.0)
    executor.set_submit_ack_latency(10)
    executor.submit_order(1, "buy", 0.0, 2.0, type="market", symbol=BTC)
    executor.submit_order(1, "buy", 0.0, 5.0, type="market", symbol=BTC)
    executor.advance_clock(20)
    executor.on_bar(BTC, 100.0)
    assert _fills(executor) == [(1, 2.0)]


def test_the_first_of_two_orders_held_during_a_bar_goes_out() -> None:
    executor = _simulated()
    executor.on_bar_ohlc(BTC, 100.0, 100.0, 100.0, 100.0)
    executor.begin_bar_callback_window()
    executor.submit_order(1, "buy", 90.0, 2.0, type="limit", symbol=BTC)
    executor.submit_order(1, "buy", 0.0, 5.0, type="market", symbol=BTC)
    executor.end_bar_callback_window()
    executor.on_bar_ohlc(BTC, 100.0, 100.0, 100.0, 100.0)
    assert _fills(executor) == []
    assert executor.order_is_live(1)
    executor.on_trade_qty(BTC, 80.0, 100.0, False)
    assert _fills(executor) == [(1, 2.0)]
