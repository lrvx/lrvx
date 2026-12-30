"""Helpers for the setup files of the documentation pages.

Everything is made by hand from a fixed seed, so a page runs the same way each
time. The names start with `given_` to stay clear of the names in the pages.
"""
import pathlib
import sys

T0 = 1_700_000_000_000_000_000      # ns, 2023-11-14
MINUTE = 60_000_000_000


def given_closes(rows=600, start=100.0, seed=1):
    """A price that swings by a few percent around `start`."""
    level, out = 0.0, np.empty(rows)
    for i, step in enumerate(np.random.default_rng(seed).normal(0.0, 0.004, rows)):
        level = 0.99 * level + step
        out[i] = level
    return np.round(start * np.exp(out), 2)


def given_bars(rows=600, start=100.0, seed=1, step=MINUTE):
    """ts, open, high, low, close, volume of `rows` bars."""
    close = given_closes(rows, start, seed)
    open_ = np.concatenate([[start], close[:-1]])
    spread = np.abs(np.random.default_rng(seed + 1).normal(0.0, 0.001, rows)) * start
    ts = T0 + np.arange(rows, dtype=np.int64) * step
    return (ts, open_, np.round(np.maximum(open_, close) + spread, 2),
            np.round(np.minimum(open_, close) - spread, 2), close,
            1.0 + np.arange(rows) % 7)


def given_csv(path, rows=600, start=100.0, seed=1, step=MINUTE):
    """The bars as a file that `run_csv` and `Engine.load_csv` read."""
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    lines = ["timestamp,open,high,low,close,volume"]
    lines += [f"{t},{o:.2f},{h:.2f},{l:.2f},{c:.2f},{v:.1f}"
              for t, o, h, l, c, v in zip(*given_bars(rows, start, seed, step))]
    path.write_text("\n".join(lines) + "\n")
    return str(path)


def given_tape(path, symbols=(1,), rows=600, start=100.0, seed=1,
               step=1_000_000_000, books=True):
    """A tape with a book snapshot of five levels and a trade on every step."""
    pathlib.Path(path).mkdir(parents=True, exist_ok=True)
    closes = {s: given_closes(rows, start, seed + s) for s in symbols}
    writer = lrvx.DataWriter(str(path))
    for i in range(rows):
        for symbol in symbols:
            price, ts = closes[symbol][i], T0 + i * step + symbol
            if books:
                writer.write_book(ts, ts, i, symbol, True,
                                  _levels(price, side=0), _levels(price, side=1))
            writer.write_trade(ts + 10, ts + 10, price, 1.0 + i % 3, i, symbol, i % 2)
    writer.close()
    return str(path)


def _levels(price, side):
    levels = np.zeros(5, dtype=[("price_raw", "<i8"), ("qty_raw", "<i8"), ("side", "u1")])
    away = 0.05 * np.arange(1, 6)
    levels["price_raw"] = np.rint((price + away if side else price - away) * 1e8)
    levels["qty_raw"] = 2 * 10**8
    levels["side"] = side
    return levels


def given_run(strategy, registry, symbol="BTCUSDT"):
    """Run a strategy over 600 bars; returns the statistics."""
    runner = lrvx.BacktestRunner(registry, 0.0004, 10_000.0)
    runner.set_strategy(strategy)
    ts, *ohlcv = given_bars()
    return runner.run_bars(ts, ts + MINUTE, *ohlcv, symbol=symbol)


def given_my_strategies():
    """`my_strategies.py` with the class of how-to/strategy-classes.md."""
    pathlib.Path("my_strategies.py").write_text('''
import lrvx

class SmaCrossover(lrvx.Strategy):
    def __init__(self, symbols, fast=10, slow=30):
        super().__init__(symbols)
        self.prices = []
        self.fast, self.slow = fast, slow

    def on_trade(self, ctx, trade):
        self.prices.append(trade.price)
        if len(self.prices) < self.slow:
            return
        f = sum(self.prices[-self.fast:]) / self.fast
        s = sum(self.prices[-self.slow:]) / self.slow
        if f > s and ctx.is_flat():
            self.market_buy(1.0)
        elif f < s and ctx.is_long():
            self.close_position()
''')
    sys.path.insert(0, ".")
