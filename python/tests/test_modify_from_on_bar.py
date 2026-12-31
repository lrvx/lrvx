"""An order changed in on_bar meets the market where a new one would.

The strategy has just been shown a close, so nothing it does in on_bar can
trade at that close: a changed order trades at the next bar's open, or at the
first trade after the bar in a run over ticks.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
T0 = 1_788_220_800_000_000_000
STEP = 60 * SEC

# The third bar closes at 103 and the fourth opens at 150.
OPEN = np.array([100.0, 101.0, 102.0, 150.0, 151.0])
CLOSE = np.array([101.0, 102.0, 103.0, 151.0, 152.0])


class MoveOnThirdBar(lrvx.Strategy):
    """Rests a limit on the first bar and moves it on the third.

    `how` is "modify", or "cancel_and_new" for a new order in its place.
    """

    def __init__(self, symbols, side, new_px, how="modify", then_cancel=False):
        super().__init__(symbols)
        self._send = self.limit_buy if side == "buy" else self.limit_sell
        self._rest_px = 50.0 if side == "buy" else 300.0
        self._new_px = new_px
        self._how = how
        self._then_cancel = then_cancel
        self._bars = 0
        self.fills = []
        self.events = []

    def on_bar(self, ctx, bar):
        self._bars += 1
        if self._bars == 1:
            self.order_id = self._send(self._rest_px, 1.0)
        elif self._bars == 3:
            if self._how == "modify":
                self.modify_order(self.order_id, self._new_px, 1.0)
            else:
                self.cancel_order(self.order_id)
                self.order_id = self._send(self._new_px, 1.0)
            if self._then_cancel:
                self.cancel_order(self.order_id)

    def on_fill(self, ctx, ev):
        self.fills.append((self._bars, ev.side, ev.fill_price, ev.fill_qty))

    def on_order_update(self, ctx, ev):
        self.events.append((self._bars, ev.status))


def _runner():
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "AAA", tick_size=0.01)
    return lrvx.BacktestRunner(reg, fee_rate=0.001, initial_capital=10_000.0), [sym]


def _run_bars(open_=OPEN, close=CLOSE, **plan):
    runner, symbols = _runner()
    strat = MoveOnThirdBar(symbols, **plan)
    runner.set_strategy(strat)
    idx = np.arange(len(open_))
    stats = runner.run_bars(start_time_ns=T0 + STEP * idx, end_time_ns=T0 + STEP * (idx + 1),
                            open=open_, high=np.maximum(open_, close) + 1.0,
                            low=np.minimum(open_, close) - 1.0, close=close,
                            volume=np.full(len(open_), 10.0), symbol="AAA")
    return strat, stats


def _run_ticks(tape, **plan):
    runner, symbols = _runner()
    strat = MoveOnThirdBar(symbols, **plan)
    runner.set_strategy(strat)
    runner.run_tape_bars_on_ticks(str(tape), interval_seconds=60, symbol="AAA")
    return strat


@pytest.fixture
def tape(tmp_path):
    """Three bars that end at 103, then trades at 150, 110 and 155."""
    seconds = np.array([10, 50, 70, 110, 130, 170, 190, 200, 250], dtype=np.int64)
    prices = np.array([100.0, 101.0, 101.0, 102.0, 102.0, 103.0, 150.0, 110.0, 155.0])
    n = len(seconds)
    writer = lrvx.DataWriter(str(tmp_path / "tape"))
    writer.write_trades(T0 + seconds * SEC, T0 + seconds * SEC, prices, np.full(n, 10.0),
                        np.arange(1, n + 1, dtype=np.uint64), np.full(n, 1, np.uint32),
                        np.ones(n, np.uint8))
    writer.close()
    return tmp_path / "tape"


def test_a_changed_buy_trades_at_the_next_open():
    strat, stats = _run_bars(side="buy", new_px=200.0)
    assert strat.fills == [(3, "buy", 150.0, 1.0)], "not at 103, the close on_bar was shown"
    assert stats["total_fees"] == pytest.approx(0.15)


def test_a_changed_sell_trades_at_the_next_open():
    open_, close = OPEN.copy(), CLOSE.copy()
    open_[3:], close[3:] = [70.0, 71.0], [71.0, 72.0]
    strat, _ = _run_bars(open_, close, side="sell", new_px=20.0)
    assert strat.fills == [(3, "sell", 70.0, 1.0)], "not at 103, the close on_bar was shown"


@pytest.mark.parametrize("new_px", [200.0, 149.5, 60.0])
def test_a_change_fills_as_a_cancel_and_a_new_order(new_px):
    changed, changed_stats = _run_bars(side="buy", new_px=new_px)
    fresh, fresh_stats = _run_bars(side="buy", new_px=new_px, how="cancel_and_new")
    assert changed.fills == fresh.fills
    assert changed_stats["total_fees"] == pytest.approx(fresh_stats["total_fees"])


def test_a_cancel_after_the_change_leaves_no_fill():
    strat, _ = _run_bars(side="buy", new_px=200.0, then_cancel=True)
    assert strat.fills == []
    assert [status for _, status in strat.events].count("CANCELED") == 1


def test_a_change_on_ticks_trades_at_the_first_trade_after_the_bar(tape):
    assert _run_ticks(tape, side="buy", new_px=200.0).fills == [(3, "buy", 150.0, 1.0)]
    assert _run_ticks(tape, side="buy", new_px=120.0).fills == [(3, "buy", 120.0, 1.0)]


def test_a_change_on_ticks_fills_as_a_cancel_and_a_new_order(tape):
    for new_px in (200.0, 120.0, 60.0):
        changed = _run_ticks(tape, side="buy", new_px=new_px)
        fresh = _run_ticks(tape, side="buy", new_px=new_px, how="cancel_and_new")
        assert changed.fills == fresh.fills, f"changed to {new_px}"
