import types

registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
trade = lrvx.TradeData()
trade.exchange_ts_ns = T0
order_id, symbol_id, side = 7, 1, 0
fill = types.SimpleNamespace(order_id=7, fill_id=1, price=99.5, qty=1.0, fee=0.05,
                             symbol_id=1, side=0)


class OneBid(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        self.limit_buy(99.0, 1.0)


def emit_a_signal():
    runner.add_strategy(OneBid([btc]))
    runner.start()
    runner.on_trade(btc, 100.0, 1.0, True, T0)


def trace_has_all_three():
    runner.stop()
    rec.close()
    trace = lrvx.TraceReader("./run.lrvxrun")
    signal, = trace.read_all_signals()
    assert (signal["name"], signal["feed_ts_ns"]) == ("limit", T0)
    assert [f["order_id"] for f in trace.read_all_fills()] == [7]
    assert [e["event_kind"] for e in trace.read_all_order_events()] == [2]


AFTER = {
    "runner.attach_trace_recorder(rec)": emit_a_signal,
    "runner.trace_fill(order_id=fill.order_id, fill_id=fill.fill_id,": trace_has_all_three,
}
