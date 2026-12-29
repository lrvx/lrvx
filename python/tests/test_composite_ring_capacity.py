"""Integration tests for composite-condition bar ring sizing (#952).

Exercises `lrvx.composite` against a real `lrvx.Strategy` attached to
`lrvx.Runner`, including running the unchanged example from
`docs/how-to/composite-conditions.md`.
"""
from __future__ import annotations

import re
from pathlib import Path

import pytest

import lrvx
from lrvx.composite import TIME_BARS, grid, when

H4_NS = 4 * 3600 * 1_000_000_000
M5_NS = 5 * 60 * 1_000_000_000


def _load_doc_example() -> dict:
    doc = Path(__file__).resolve().parents[2] / "docs" / "how-to" / "composite-conditions.md"
    text = doc.read_text(encoding="utf-8")
    match = re.search(r"```python\n(.*?)```", text, re.DOTALL)
    assert match is not None, f"no ```python block found in {doc}"
    ns: dict = {}
    exec(compile(match.group(1), str(doc), "exec"), ns)
    return ns


def _push_bar(runner: lrvx.Runner, sym: lrvx.Symbol, i: int, close: float,
              param: int) -> None:
    runner.on_bar(
        sym, close, close, close, close, 1.0, 0.5,
        i * param, (i + 1) * param, TIME_BARS, param,
    )


def test_doc_example_unchanged_opens_position() -> None:
    ns = _load_doc_example()
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    signals: list[lrvx.Signal] = []
    runner = lrvx.Runner(reg, signals.append)
    strat = ns["TrendFollow"]([sym.id])
    runner.add_strategy(strat)
    runner.start()
    try:
        assert strat.bar_ring_capacity() == 200

        # Rising H4 prices make ema(50) > ema(200) once 200 bars collect.
        for i in range(200):
            _push_bar(runner, sym, i, 100.0 + i, ns["H4_NS"])
        assert strat.entry.is_ready() is False
        assert signals == []

        # Falling M5 prices drive rsi(14) to 0 (< 30) once 15 bars collect.
        for i in range(14):
            _push_bar(runner, sym, i, 100.0 - i, ns["M5_NS"])
        assert strat.entry.is_ready() is False
        assert signals == []

        _push_bar(runner, sym, 14, 100.0 - 14, ns["M5_NS"])
        assert strat.entry.is_ready() is True
        assert strat.entry.value() is True
        assert len(signals) == 1
        assert signals[0].symbol == sym.id
        assert signals[0].side == "buy"
        assert signals[0].order_type == "market"
        assert signals[0].quantity == pytest.approx(0.01)
    finally:
        runner.stop()


@pytest.mark.parametrize(
    "kind, period, expected_cap",
    [
        ("sma", 64, 64),
        ("ema", 64, 64),
        ("rsi", 64, 65),
        ("sma", 65, 65),
        ("ema", 65, 65),
        ("rsi", 65, 66),
        ("sma", 200, 200),
        ("ema", 200, 200),
        ("rsi", 200, 201),
    ],
)
def test_runner_indicator_sizes_ring_for_period(kind: str, period: int,
                                                expected_cap: int) -> None:
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    strat = lrvx.Strategy([sym.id])
    runner = lrvx.Runner(reg, lambda _sig: None)
    runner.add_strategy(strat)
    runner.start()
    try:
        assert strat.bar_ring_capacity() == 64
        ind = getattr(when(strat, sym.id, TIME_BARS, H4_NS), kind)(period)
        assert strat.bar_ring_capacity() == expected_cap

        for i in range(expected_cap - 1):
            _push_bar(runner, sym, i, 100.0 + i, H4_NS)
        assert ind.is_ready() is False

        _push_bar(runner, sym, expected_cap - 1, 100.0 + expected_cap - 1, H4_NS)
        assert ind.is_ready() is True
    finally:
        runner.stop()


def test_runner_never_shrinks_and_preserves_user_capacity() -> None:
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    strat = lrvx.Strategy([sym.id])
    runner = lrvx.Runner(reg, lambda _sig: None)
    runner.add_strategy(strat)
    runner.start()
    try:
        when(strat, sym.id, TIME_BARS, H4_NS).ema(200)
        assert strat.bar_ring_capacity() == 200

        when(strat, sym.id, TIME_BARS, H4_NS).ema(50)
        when(strat, sym.id, TIME_BARS, M5_NS).rsi(14)
        assert strat.bar_ring_capacity() == 200

        strat.set_bar_ring_capacity(500)
        grid(strat, [sym.id], [H4_NS, M5_NS]).ema(200)
        when(strat, sym.id, TIME_BARS, H4_NS).rsi(200)
        assert strat.bar_ring_capacity() == 500
    finally:
        runner.stop()


def test_detached_strategy_error_names_period_and_needed_capacity() -> None:
    strat = lrvx.Strategy([1])
    with pytest.raises(RuntimeError) as ema_err:
        when(strat, 1, TIME_BARS, H4_NS).ema(200)
    assert "200" in str(ema_err.value)

    with pytest.raises(RuntimeError) as rsi_err:
        when(strat, 1, TIME_BARS, H4_NS).rsi(64)
    msg = str(rsi_err.value)
    assert "64" in msg
    assert "65" in msg
