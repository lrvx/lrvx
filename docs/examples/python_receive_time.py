"""One quote, two exchanges: what a backtest shows when the strategy is late.

The strategy rests a buy order on Bybit and pulls it when the price on Binance
falls. Shortly after each fall somebody sells through the quote on Bybit. With
strategy_time="exchange" the strategy sees the fall at once and always pulls the
order in time. With strategy_time="receive" it sees the fall 52 ms later, its
cancel is 50 ms on the way, and the word of a fill takes another 50 ms.
"""
import tempfile

import numpy as np

import lrvx

MS = 1_000_000
T0 = 1_700_000_000_000_000_000
ROUNDS = 20
SOLD_AFTER_MS = (30, 60, 90, 120, 150)  # from the fall to the trade on Bybit
LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])

registry = lrvx.SymbolRegistry()
binance = registry.add_symbol("binance", "BTCUSDT", tick_size=0.1)
bybit = registry.add_symbol("bybit", "BTCUSDT", tick_size=0.1)


def write_tape(folder):
    """Each second: both exchanges at 100, a fall on Binance, a sale on Bybit."""
    writer = lrvx.DataWriter(folder)
    count = 0

    def book(at_ms, symbol, bid):
        nonlocal count
        count += 1
        bids, asks = (np.array([(round(price * 10**8), 5 * 10**8, side)], LEVEL)
                      for side, price in enumerate((bid, bid + 0.1)))
        ts = T0 + at_ms * MS
        # A snapshot. The second time is the time of receipt.
        writer.write_book(ts, ts + 52 * MS, count, symbol.id, bids=bids, asks=asks, update_type=0)

    for i in range(ROUNDS):
        start, fall = i * 1000, i * 1000 + 500
        sold = fall + SOLD_AFTER_MS[i % len(SOLD_AFTER_MS)]
        book(start, binance, 100.0)
        book(start, bybit, 100.0)
        book(fall, binance, 99.0)
        ts = T0 + sold * MS
        writer.write_trade(ts, ts + 52 * MS, 99.0, 5.0, i, bybit.id, 1)
        book(sold + 1, bybit, 99.0)
    writer.close()


class PullOnFall(lrvx.Strategy):
    def __init__(self):
        super().__init__([binance, bybit])
        self.quote = None

    def on_book_update(self, ctx):
        if ctx.symbol_id != binance.id:
            return
        if ctx.best_bid < 100.0:
            self.cancel_order(self.quote)
        else:
            self.quote = self.limit_buy(100.0, 1.0, symbol=bybit)

    def on_fill(self, ctx, event):
        if event.order_id == self.quote:
            self.market_sell(1.0, symbol=bybit)


def run(tape, **settings):
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=10_000.0, **settings)
    runner.set_strategy(PullOnFall())
    return runner.run_tape(tape)


with tempfile.TemporaryDirectory() as tape:
    write_tape(tape)
    at_once = run(tape)
    late = run(tape, strategy_time="receive", latency={
        # data to the strategy, a request to the exchange, a report back
        "binance": lrvx.ConstantLatency(52 * MS, 50 * MS, 50 * MS),
        # data and reports as the tape has them, a request 50 ms
        "bybit": lrvx.RecordedLatency(order_ns=50 * MS),
    })

print(f"falls: {ROUNDS}")
for name, stats in (("exchange", at_once), ("receive", late)):
    print(f"{name:>8}: bought {stats['total_trades']} times, net {stats['net_pnl']:+.2f}")
for exchange, delays in late["delays"].items():
    print(f"{exchange:>8}: {delays['records']} records, "
          f"{delays['typical_delay_ns'] / MS:.0f} ms late, "
          f"{delays['fills_during_cancel']} fills while a cancel was on its way")

# Of each five sales the one after 30 ms comes before the strategy has seen the
# fall, and those after 60 and 90 ms while its cancel is on the way.
assert (at_once["total_trades"], late["total_trades"]) == (0, 12)
assert late["delays"]["bybit"]["fills_during_cancel"] == 8
