given_tape("tape")
for name, exchange in (("tape-bybit", "bybit"), ("tape-bitget", "bitget")):
    given_tape(name)
    # A recorder names the exchange and the symbol, which the merge needs.
    hook = lrvx.BinaryLogRecorderHook(name, exchange_name=exchange)
    hook.add_symbol(1, "BTCUSDT")
    recorder = lrvx.Runner(lrvx.SymbolRegistry(), on_signal=print)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    recorder.stop()

panel = [lrvx.EventTypeStatsAggregator(), lrvx.BinCountAggregator(MINUTE)]
agg = lrvx.VolumeBinAggregator(MINUTE)


def all_have_rows():
    for one in (stats, counts, volume, ohlc, book, peaks, quantiles):
        assert len(one.result()) > 0, one


def both_tapes_counted():
    best_count, _ = peaks.result()[1_000_000_000][0]
    assert best_count > 1


def panel_has_rows():
    assert all(len(one.result()) > 0 for one in panel)


AFTER = {
    "reader.run([stats, counts, volume, ohlc, book, peaks, quantiles], n_threads=1)":
        all_have_rows,
    "merged.run([peaks])": both_tapes_counted,
    "reader.run(panel, n_threads=4)   # explicit 4 workers": panel_has_rows,
}
