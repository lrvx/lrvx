registry = lrvx.SymbolRegistry()
registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
ts_ns = T0


def feed():
    for i in range(20):
        runner.on_book_snapshot(1, [99.5], [2.0], [100.5], [3.0], T0 + i * 10**9)
        runner.on_trade(1, 100.0, 1.0, i % 2 == 0, T0 + i * 10**9 + 1)


def runner_events_are_on_disk():
    assert (hook.stats()["trades_written"], hook.stats()["errors"]) == (20, 0)
    reader = lrvx.DataReader("data/btcusdt")
    assert len(reader.read_trades()) == len(reader.read_bbo()) == 20


def writer_events_are_on_disk():
    reader = lrvx.DataReader("data/written")
    trade, = reader.read_trades()
    quote, = reader.read_bbo()
    assert (trade["price_raw"], trade["qty_raw"]) == (10_050 * 10**8, 5 * 10**7)
    assert (quote["bid_price_raw"], quote["ask_price_raw"]) == (10_050 * 10**8, 10_051 * 10**8)


SUBST = {
    'BinaryLogRecorderHook(\n    "/data/btcusdt"': 'BinaryLogRecorderHook(\n    "data/btcusdt"',
    '"/data/btcusdt", max_segment_mb=256, exchange_id=0,':
        '"data/written", max_segment_mb=256, exchange_id=0,',
    "# ... events flow through the runner ...": "feed()",
}
AFTER = {
    "runner.set_market_data_recorder(hook)": runner_events_are_on_disk,
    "w.close()": writer_events_are_on_disk,
}
