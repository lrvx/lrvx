btc = 1
registry = lrvx.SymbolRegistry()
registry.add_symbol("bybit", "BTCUSDT", tick_size=0.01)
for seed, exchange in enumerate(("bybit", "binance")):
    recorder_hook = lrvx.BinaryLogRecorderHook(
        f"tapes/{exchange}-btc", exchange_name=exchange, instrument_type="perpetual")
    recorder_hook.add_symbol(btc, "BTCUSDT")
    recorder = lrvx.Runner(registry, on_signal=print)
    recorder.set_market_data_recorder(recorder_hook)
    recorder.start()
    for i, price in enumerate(given_closes(seed=seed)):
        ts = T0 + i * 1_000_000_000
        recorder.on_book_snapshot(btc, [price - 0.05], [2.0], [price + 0.05], [2.0], ts)
        recorder.on_trade(btc, price, 1.0, True, ts + 10)
    recorder.stop()


def both_tapes_replayed():
    assert (stats.trades, stats.books) == (1200, 1200)
    assert [(t["trades"], t["books"]) for t in stats.tapes] == [(600, 600)] * 2


def both_venues_read():
    assert [(s["global_id"], s["exchange"]) for s in reader.symbol_table()] == [
        (1, "bybit"), (2, "binance")]
    assert len(bybit_trades) == len(binance_trades) == 600 and len(headers) == 1200


def walk_can_be_aborted():
    seen = []
    reader.stream_events(on_trade=lambda *event: seen.append(event) or len(seen) < 5)
    assert len(seen) == 5


def both_prices_known():
    assert last[1] is not None and last[2] is not None


AFTER = {
    "stats = tape.replay_tapes(": both_tapes_replayed,
    "reader = lrvx.MergedTapeReader(": both_venues_read,
    "reader.stream_events(on_trade=on_trade)": walk_can_be_aborted,
    "a, b = last.get(1), last.get(2)": both_prices_known,
}
