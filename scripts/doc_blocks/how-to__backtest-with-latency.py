import pathlib
import tempfile

reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)
bybit = reg.add_symbol("bybit", "BTCUSDT", tick_size=0.01)
# The page has a `_levels` of its own.
AROUND_100 = (_levels(100.0, 0), _levels(100.0, 1))
feed_arr, order_arr, fill_arr = [100, 200, 300], [1000, 2000], [70, 80]


class BuyOnce(lrvx.Strategy):
    order = None

    def on_bar(self, ctx, bar):
        self.order = self.order or self.market_buy(0.01)

    def on_fill(self, ctx, event):
        self.fill = event.fill_price


def order_waits_one_more_bar():
    # The table of the page: with a latency below one bar the order of the
    # first bar fills at the open of the third one, not of the second.
    strategy = BuyOnce([btc])
    bt.set_strategy(strategy)
    ts, *ohlcv = given_bars()
    bt.run_bars(ts, ts + MINUTE, *ohlcv, symbol="binance:BTCUSDT")
    assert strategy.fill == ohlcv[0][2] != ohlcv[0][1]


def the_loop_fills():
    sim.submit_order(1, "buy", 99.0, 1.0, "limit", 1)
    on_trade(T0, 1, 98.0, 1.0, False)
    assert sim.fills_list()[0]["timestamp_ns"] > T0


MS = 1_000_000


class Quote(lrvx.Strategy):
    """Quotes on the first book and pulls the quote on the third, at 100 ms."""
    seen, filled = 0, False

    def on_book_update(self, ctx, *_book):
        self.seen += 1
        if self.seen == 1:
            self.quote = self.limit_buy(95.0, 0.1)
        elif self.seen == 3:
            self.cancel_order(self.quote)

    def on_fill(self, ctx, event):
        self.filled = True


def quote_is_filled_at(ms):
    path = tempfile.mkdtemp(dir=".")
    writer = lrvx.DataWriter(path)
    for i, at in enumerate((0, 70, 100, ms, 300)):
        ts = T0 + at * MS
        if at == ms:
            writer.write_trade(ts, ts, 90.0, 1.0, i, btc, 1)
        else:
            writer.write_book(ts, ts, i, btc, True, *AROUND_100)
    writer.close()
    strategy = Quote([btc])
    bt.set_strategy(strategy)
    bt.run_tape(path)
    return strategy.filled


def a_cancel_takes_the_whole_sum():
    assert quote_is_filled_at(159)
    assert not quote_is_filled_at(161)


pathlib.Path("tapes/live").mkdir(parents=True)
live = lrvx.DataWriter("tapes/live")
for i in range(100):
    live.write_trade(T0 + i * MS, T0 + i * MS + (150 if i > 97 else 50) * MS, 100.0, 1.0, i, 1, 0)
live.close()


def the_delay_is_read():
    assert (p50, delay.min(), delay.max()) == (50.0, 50.0, 150.0)


def each_exchange_has_its_delay():
    path = tempfile.mkdtemp(dir=".")
    writer = lrvx.DataWriter(path)
    for i in range(100):
        ts = T0 + i * 10 * MS
        for symbol, late in ((btc, 7), (bybit, 9)):
            writer.write_book(ts, ts + late * MS, i, symbol, True, *AROUND_100)
    writer.close()
    bt.set_strategy(Quote([btc, bybit]))
    delays = bt.run_tape(path)["delays"]
    # Binance from its model, Bybit from the tape.
    assert {name: of["typical_delay_ns"] for name, of in delays.items()} == {
        "binance": 52 * MS, "bybit": 9 * MS}
    assert set(delays["bybit"]) == {
        "records", "typical_delay_ns", "worst_1pct_delay_ns", "smallest_delay_ns",
        "early_records", "fills_during_cancel"}


SUBST = {"/data/tapes/live": "tapes/live"}

AFTER = {
    "latency=lrvx.ConstantLatency(0, 5_000_000, 0),   # 5 ms order delay": order_waits_one_more_bar,
    "latency=lrvx.ConstantLatency(0, total_ns, 0),": a_cancel_takes_the_whole_sum,
    '"bybit": lrvx.RecordedLatency(order_ns=50 * MS),': each_exchange_has_its_delay,
    'reader = lrvx.DataReader("/data/tapes/live")': the_delay_is_read,
    "sim = lrvx.SimulatedExecutor()": the_loop_fills,
}
