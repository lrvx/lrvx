"""
Follow two orders through a replay, callback by callback.

Writes a tape of five records, runs a strategy over it with 5 ms of order
latency, and prints every callback with its time on the tape.

Usage:
    cd /path/to/lrvx
    PYTHONPATH=build/python python3 docs/examples/python_replay_trace.py
"""

import tempfile

import lrvx
import numpy as np

MS = 1_000_000  # nanoseconds in a millisecond
T0 = 1_700_000_000_000 * MS
LEVEL = [("price_raw", "i8"), ("qty_raw", "i8"), ("side", "u1")]


def book(tape, symbol, ms, bid, ask):
    bids, asks = (np.array([(round(p * 1e8), 5 * 10**8, 0)], dtype=LEVEL)
                  for p in (bid, ask))
    tape.write_book(T0 + ms * MS, T0 + ms * MS, seq=ms, symbol_id=symbol.id,
                    is_snapshot=True, bids=bids, asks=asks)


def trade(tape, symbol, ms, price, side):  # side 0: the buyer aggressed
    tape.write_trade(T0 + ms * MS, T0 + ms * MS, price, 1.0, ms,
                     symbol.id, side)


class Trace(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.sent = 0
        self.fills = []

    def show(self, ts_ns, text):
        print(f"{(ts_ns - T0) // MS:3} ms  {text}")

    def on_book_update(self, ctx):
        self.show(ctx.last_update_ns,
                  f"on_book_update  ask {ctx.best_ask}"
                  f"  position {ctx.position}")
        if self.sent == 0:
            self.sent = 1
            self.market_buy(1.0)

    def on_trade(self, ctx, trade):
        self.show(trade.exchange_ts_ns,
                  f"on_trade        price {trade.price}"
                  f"  position {ctx.position}")
        if self.sent == 1:
            self.sent = 2
            self.limit_buy(100.0, 1.0)

    def on_order_update(self, ctx, event):
        self.show(event.exchange_ts_ns,
                  f"  {event.order_type} order {event.status}")

    def on_fill(self, ctx, event):
        self.fills.append(event.fill_price)
        self.show(event.exchange_ts_ns,
                  f"  {event.order_type} order FILLED"
                  f" at {event.fill_price}")


registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("demo", "BTCUSDT", tick_size=0.5)

with tempfile.TemporaryDirectory() as path:
    tape = lrvx.DataWriter(path)
    book(tape, btc, 0, bid=99.0, ask=100.0)
    book(tape, btc, 3, bid=100.0, ask=101.0)
    trade(tape, btc, 7, price=101.0, side=0)
    book(tape, btc, 9, bid=101.0, ask=102.0)
    trade(tape, btc, 14, price=99.5, side=1)
    tape.close()

    # Every order needs 5 ms to reach the venue.
    latency = lrvx.ConstantLatency(0, 5 * MS, 0)
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0,
                                 initial_capital=10_000.0, latency=latency)
    strategy = Trace([btc])
    runner.set_strategy(strategy)
    runner.run_tape(path)

assert strategy.fills == [101.0, 100.0], strategy.fills
