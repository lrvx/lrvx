ts, p, q = T0, 10050.0, 0.5
timestamps = T0 + np.arange(6000, dtype=np.int64) * 1_000_000_000
prices = given_closes(rows=6000)
quantities = np.ones(6000)
is_buy = np.arange(6000, dtype=np.uint8) % 2

reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("bybit", "BTCUSDT", tick_size=0.01)


class CountBars(lrvx.Strategy):
    bars = 0

    def on_bar(self, ctx, bar):
        self.bars += 1


bt = lrvx.BacktestRunner(reg)
count = CountBars([btc])
bt.set_strategy(count)


def events_are_on_disk():
    reader = lrvx.DataReader("btc-tape")
    assert reader.read_trades()["price_raw"].tolist() == [round(p * lrvx.PRICE_SCALE)]
    assert len(reader.read_book_updates()[0]) == 1


def strategy_saw_the_bars():
    assert count.bars == len(bars) > 90


SUBST = {"/data/bybit/BTCUSDT": "btc-tape"}
AFTER = {
    'w = lrvx.DataWriter("/data/bybit/BTCUSDT", max_segment_mb=256,': events_are_on_disk,
    "bars = lrvx.aggregate_time_bars(timestamps, prices, quantities, is_buy,":
        strategy_saw_the_bars,
}
