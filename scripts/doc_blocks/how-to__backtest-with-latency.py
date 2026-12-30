reg = lrvx.SymbolRegistry()
btc = reg.add_symbol("binance", "BTCUSDT", tick_size=0.01)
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
    bt.run_bars(ts, ts + MINUTE, *ohlcv, symbol="BTCUSDT")
    assert strategy.fill == ohlcv[0][2] != ohlcv[0][1]


def the_loop_fills():
    sim.submit_order(1, "buy", 99.0, 1.0, "limit", 1)
    on_trade(T0, 1, 98.0, 1.0, False)
    assert sim.fills_list()[0]["timestamp_ns"] > T0


AFTER = {
    "bt = lrvx.BacktestRunner(": order_waits_one_more_bar,
    "sim = lrvx.SimulatedExecutor()": the_loop_fills,
}
