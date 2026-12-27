"""``bar_type_param`` of volume, Renko and range bars is the raw threshold.

For these three kinds the parameter is the threshold as a raw fixed-point
value (1e-8 units): a threshold of 0.5 is 50_000_000 and 0.2 is 20_000_000.
It used to be cut to a whole number, so both were 0 and their bars shared one
ring. The strategy sees the raw value and reads the two rings back apart.
"""

from __future__ import annotations

import lrvx

MIN = 60_000_000_000
RAW = 100_000_000  # one unit of threshold as a raw value
VOLUME, RENKO, RANGE = 2, 3, 4


class _Seen(lrvx.Strategy):
    def __init__(self, syms):
        super().__init__(syms)
        self.params = []

    def on_bar(self, ctx, bar):
        self.params.append((bar.bar_type, bar.bar_type_param))


def _rig():
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "THR", tick_size=0.01)
    strat = _Seen([sym])
    runner = lrvx.Runner(reg, lambda s: None)
    runner.add_strategy(strat)
    runner.start()

    def push(i: int, close: float, bar_type: int, param: int) -> None:
        runner.on_bar(sym, close, close, close, close, 1.0, 0.5, i * MIN, (i + 1) * MIN,
                      bar_type, param)

    return runner, strat, sym, push


def test_two_thresholds_are_two_rings_for_each_kind() -> None:
    for kind in (VOLUME, RENKO, RANGE):
        runner, strat, sym, push = _rig()
        half, fifth = RAW // 2, RAW // 5
        push(0, 101.0, kind, half)
        push(1, 102.0, kind, fifth)
        push(2, 103.0, kind, fifth)
        assert strat.params == [(kind, 50_000_000), (kind, 20_000_000), (kind, 20_000_000)]
        a = [b["close"] for b in strat.last_n_closed_bars(sym.id, kind, half, 10)]
        b = [b["close"] for b in strat.last_n_closed_bars(sym.id, kind, fifth, 10)]
        assert a == [101.0], (kind, a)
        assert b == [102.0, 103.0], (kind, b)
        runner.stop()


def test_a_threshold_of_100_million_keeps_every_digit() -> None:
    runner, strat, sym, push = _rig()
    raw = 100_000_000 * RAW  # 10**16, past 2**53
    push(0, 104.0, VOLUME, raw + 1)
    assert strat.params == [(VOLUME, raw + 1)]
    assert strat.last_closed_bar(sym.id, VOLUME, raw + 1)["close"] == 104.0
    assert strat.last_closed_bar(sym.id, VOLUME, raw) is None
    runner.stop()
