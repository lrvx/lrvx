"""Several backtests of one tape at the same time, one thread for each.

A run releases the GIL while the engine works. Here the engine reads the tape
and builds the bars, and Python is called once per bar, so threads help. Every
run has its own registry, runner and strategy. The results are those of the
same runs one after another, which the example checks.

Usage:
    PYTHONPATH=build/python python3 docs/examples/python_runs_on_threads.py
"""
import tempfile
from concurrent.futures import ThreadPoolExecutor

import numpy as np

import lrvx

SEC = 10**9


def write_tape(path: str) -> None:
    """Fourteen hours of synthetic BTCUSDT trades, symbol id 1."""
    rng = np.random.default_rng(1)
    n = 100_000
    ts = 1_767_225_600 * SEC + np.cumsum(rng.integers(1, SEC, n))
    px = np.round(60_000 + np.cumsum(rng.integers(-50, 51, n)) * 0.1, 1)
    qty = np.round(rng.uniform(0.001, 0.5, n), 3)
    w = lrvx.DataWriter(path)
    w.write_trades(ts, ts, px, qty, np.arange(n, dtype=np.uint64),
                   np.ones(n, np.uint32), rng.integers(0, 2, n).astype(np.uint8))
    w.close()


class SmaCross(lrvx.Strategy):
    """Long when the fast SMA is above the slow one, flat otherwise."""

    def __init__(self, symbols, fast, slow):
        super().__init__(symbols)
        self.fast = lrvx.SMA(fast)
        self.slow = lrvx.SMA(slow)

    def on_bar(self, ctx, bar):
        fast = self.fast.update(bar.close)
        slow = self.slow.update(bar.close)
        if not self.slow.ready:
            return
        if fast > slow and ctx.is_flat():
            self.market_buy(0.01)
        elif fast < slow and ctx.is_long():
            self.close_position()


def run_one(tape: str, fast: int, slow: int) -> dict:
    reg = lrvx.SymbolRegistry()
    btc = reg.add_symbol("bybit", "BTCUSDT", tick_size=0.1)
    bt = lrvx.BacktestRunner(reg, fee_rate=0.00055, initial_capital=10_000.0)
    bt.set_strategy(SmaCross([btc], fast, slow))
    return bt.run_tape_bars(tape, interval_seconds=60, symbol="BTCUSDT")


def main() -> None:
    grid = [(5, 50), (10, 50), (10, 100), (20, 100)]
    with tempfile.TemporaryDirectory() as tape:
        write_tape(tape)
        with ThreadPoolExecutor() as pool:
            together = list(pool.map(lambda task: run_one(tape, *task), grid))
        in_turn = [run_one(tape, *task) for task in grid]
    assert together == in_turn, "threads changed a result"
    for (fast, slow), stats in zip(grid, together):
        print(f"fast={fast:2d} slow={slow:3d}  trades={stats['total_trades']:3d}  "
              f"net pnl {stats['net_pnl']:+.2f}")


if __name__ == "__main__":
    main()
