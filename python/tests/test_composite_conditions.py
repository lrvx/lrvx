"""Tests for the composite-condition DSL.

Uses a minimal stub strategy that just exposes `last_n_closed_bars`
the way the real C++ Strategy does, so we can exercise the DSL without
booting an engine.
"""
from __future__ import annotations

import math
from typing import List

import pytest

from lrvx.composite import TIME_BARS, when


class StubStrategy:
    """Implements just enough of the Strategy surface for the DSL.

    Real strategies use the C++ ring populated by the engine; this
    stub stores bars in memory and returns them on demand.
    """

    def __init__(self) -> None:
        self._bars: dict[tuple[int, int, int], List[dict]] = {}

    def push(self, symbol_id: int, bar_type: int, param: int, close: float) -> None:
        key = (symbol_id, bar_type, param)
        self._bars.setdefault(key, []).append({
            "open": close, "high": close, "low": close, "close": close,
            "volume": 0.0, "start_ns": 0, "end_ns": 0,
        })

    def last_n_closed_bars(self, sym: int, bt: int, p: int, n: int) -> List[dict]:
        ring = self._bars.get((sym, bt, p), [])
        return ring[-n:]


H1 = 3_600_000_000_000
M5 = 300_000_000_000


def test_compare_warmup_then_fires() -> None:
    s = StubStrategy()
    cond = when(s, 1, TIME_BARS, H1).sma(3) > 100.0
    assert not cond.is_ready()  # no bars yet
    for c in (101, 102, 103):
        s.push(1, TIME_BARS, H1, c)
    assert cond.is_ready()
    assert cond.value() is True  # avg(101,102,103)=102 > 100


def test_and_or_not() -> None:
    s = StubStrategy()
    for c in (50, 60, 70, 80, 90):
        s.push(1, TIME_BARS, H1, c)
    cond_up = when(s, 1, TIME_BARS, H1).sma(3) > 60.0
    cond_low = when(s, 1, TIME_BARS, H1).close() < 100.0
    assert (cond_up & cond_low).value() is True
    assert (cond_up | cond_low).value() is True
    assert (~cond_low).value() is False


def test_multi_tf_separate_rings() -> None:
    s = StubStrategy()
    s.push(1, TIME_BARS, H1, 10.0)
    s.push(1, TIME_BARS, H1, 20.0)
    s.push(1, TIME_BARS, M5, 5.0)
    s.push(1, TIME_BARS, M5, 5.0)
    cond = (
        when(s, 1, TIME_BARS, H1).sma(2)
        > when(s, 1, TIME_BARS, M5).sma(2)
    )
    assert cond.is_ready()
    assert cond.value() is True  # H1 avg=15 > M5 avg=5


def test_rsi_warmup() -> None:
    s = StubStrategy()
    cond = when(s, 1, TIME_BARS, H1).rsi(3) < 50.0
    # Need 4 bars (3+1) before RSI is ready
    for c in (100, 99, 98):
        s.push(1, TIME_BARS, H1, c)
    assert not cond.is_ready()
    s.push(1, TIME_BARS, H1, 97)
    assert cond.is_ready()
    # All-decline => RSI = 0 < 50 => True
    assert cond.value() is True


def test_const_compare() -> None:
    s = StubStrategy()
    s.push(1, TIME_BARS, H1, 100.0)
    s.push(1, TIME_BARS, H1, 110.0)
    cond_eq = when(s, 1, TIME_BARS, H1).close() == 110.0
    assert cond_eq.value() is True
    cond_le = when(s, 1, TIME_BARS, H1).close() <= 200.0
    assert cond_le.value() is True


def test_not_ready_when_one_side_warmup() -> None:
    s = StubStrategy()
    s.push(1, TIME_BARS, H1, 10.0)  # only 1 bar
    cond = when(s, 1, TIME_BARS, H1).sma(5) > 0.0
    assert not cond.is_ready()
    # Calling .value() on a not-ready node returns nan, so the bool is
    # well-defined but the strategy must guard with .is_ready().
    assert math.isnan(cond._l.value())  # type: ignore[attr-defined]


def test_value_is_false_until_every_leaf_is_ready() -> None:
    s = StubStrategy()
    close = when(s, 1, TIME_BARS, H1).close()
    sma = when(s, 1, TIME_BARS, H1).sma(3)
    ready_first = close > 0.0  # needs 1 bar, the others need 3
    a = close > sma
    b = close < sma

    # condition -> its value after the closes 10, 20, 30 (sma 20, close 30)
    conditions = {
        "gt": (close > sma, True),
        "ge": (close >= sma, True),
        "lt": (close < sma, False),
        "le": (close <= sma, False),
        "eq": (close == sma, False),
        "ne": (close != sma, True),
        "not": (~b, True),
        "not not": (~~a, True),
        "and": (a & ready_first, True),
        "or": (ready_first | b, True),
        "not and": (~(a & b), True),
        "not or": (~(b | b), True),
        "not a or b": (~a | b, False),
        "or not": (ready_first | ~b, True),
    }

    for price in (10.0, 20.0):
        for name, (cond, _) in conditions.items():
            assert cond.is_ready() is False, name
            assert cond.value() is False, name
        s.push(1, TIME_BARS, H1, price)
    assert ready_first.value() is True

    s.push(1, TIME_BARS, H1, 30.0)
    for name, (cond, expected) in conditions.items():
        assert cond.is_ready() is True, name
        assert cond.value() is expected, name


def test_condition_truthiness_raises_type_error() -> None:
    s = StubStrategy()
    for c in (50.0, 60.0, 70.0):
        s.push(1, TIME_BARS, H1, c)

    close = when(s, 1, TIME_BARS, H1).close()
    sma = when(s, 1, TIME_BARS, H1).sma(3)
    cond_false = close < 50.0
    cond_true = close > 50.0

    for expr in (
        lambda: bool(cond_false),
        lambda: bool(cond_true),
        lambda: bool(cond_false & cond_true),
        lambda: bool(cond_false | cond_true),
        lambda: bool(~cond_false),
    ):
        with pytest.raises(TypeError) as exc_info:
            expr()
        msg = str(exc_info.value)
        assert ".value()" in msg
        assert "&" in msg and "|" in msg and "~" in msg

    with pytest.raises(TypeError):
        if cond_false:  # pragma: no cover - must raise before body
            pass

    with pytest.raises(TypeError):
        _ = cond_false and cond_true

    with pytest.raises(TypeError):
        _ = cond_false or cond_true

    with pytest.raises(TypeError):
        _ = not cond_false

    with pytest.raises(TypeError):
        _ = 50.0 < sma < close

    with pytest.raises(TypeError):
        _ = sma < close < 100.0

    # Explicit operators and methods keep working as before.
    assert cond_false.is_ready() is True
    assert cond_false.value() is False
    assert cond_true.value() is True
    assert (cond_false & cond_true).value() is False
    assert (cond_false | cond_true).value() is True
    assert (~cond_false).value() is True


@pytest.mark.parametrize(
    "closes, expected",
    [
        ([100.0] * 4, 50.0),
        ([100.0, 101.0, 102.0, 103.0], 100.0),
        ([100.0, 99.0, 98.0, 97.0], 0.0),
        ([100.0, 102.0, 101.0, 102.0], 75.0),
    ],
)
def test_rsi_flat_and_directional_prices(closes, expected) -> None:
    s = StubStrategy()
    rsi = when(s, 1, TIME_BARS, H1).rsi(3)
    for close in closes[:-1]:
        s.push(1, TIME_BARS, H1, close)
    assert not rsi.is_ready()
    assert math.isnan(rsi.value())
    s.push(1, TIME_BARS, H1, closes[-1])
    assert rsi.is_ready()
    assert rsi.value() == pytest.approx(expected)


@pytest.mark.parametrize("kind", ["sma", "ema", "rsi"])
@pytest.mark.parametrize(
    "period", [0, -1, 1.5, 1.0, "3", None, True, False, float("nan"), float("inf")]
)
def test_indicator_rejects_invalid_period_at_construction(kind, period) -> None:
    handle = when(StubStrategy(), 1, TIME_BARS, H1)
    with pytest.raises(ValueError, match="period must be a positive integer"):
        getattr(handle, kind)(period)


@pytest.mark.parametrize("kind", ["sma", "ema", "rsi"])
def test_indicator_accepts_period_one(kind) -> None:
    s = StubStrategy()
    s.push(1, TIME_BARS, H1, 100.0)
    s.push(1, TIME_BARS, H1, 100.0)
    indicator = getattr(when(s, 1, TIME_BARS, H1), kind)(1)
    assert indicator.is_ready()
    assert indicator.value() == (50.0 if kind == "rsi" else 100.0)
