registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
runner = lrvx.BacktestRunner(registry)


def reports_level_empty():
    states = []

    class Quoter(Watcher):
        def on_trade(self, ctx, trade):
            self.limit_buy(99.0, 1.0)

        def on_market_position_change(self, ctx, ev):
            super().on_market_position_change(ctx, ev)
            states.append(ev.market_position)

    asks, bids, emptied = _levels(101.0, side=1), _levels(99.05, side=0), _levels(99.05, side=0)
    emptied["qty_raw"][0] = 0           # the others leave 99.0, the best bid
    writer = lrvx.DataWriter("tape")
    for i, side in enumerate((bids, bids, emptied)):
        ts = T0 + i * 1_000_000_000
        writer.write_book(ts, ts, i, btc.id, True, side, asks)
        if i == 0:
            writer.write_trade(ts, ts, 100.0, 1.0, 1, btc.id, 0)
    writer.close()
    runner.set_strategy(Quoter([btc]))
    runner.run_tape("tape")
    assert states[-1] == "level_empty", states


AFTER = {"class Watcher(lrvx.Strategy):": reports_level_empty}
