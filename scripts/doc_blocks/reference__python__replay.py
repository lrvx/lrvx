# The page reads from 2024-01-01; the tape is of 2023-11-14.
SUBST = {"start_ts_ns=1704067200_000_000_000": "start_ts_ns=T0 + 300 * 10**9"}

given_tape("data")
quote_ts = T0 + np.arange(600, dtype=np.int64) * 10**9
with_options = lrvx.DataWriter("data")
with_options.write_option_quotes(
    quote_ts, quote_ts, np.full(600, 1_200.0), np.full(600, 60_000.0), np.full(600, 0.65),
    np.full(600, 10.0), np.full(600, 2, dtype=np.uint32))
with_options.close()

stats = lrvx.EventTypeStatsAggregator()
peaks = lrvx.PeakAggregator([10**9])
quantiles = lrvx.QuantileAggregator([10**9], [0.5, 0.99])

ts_array = recv_array = 1704067200_010_000_000 + np.arange(5, dtype=np.int64)
price_array, qty_array = np.full(5, 50_000.0), np.full(5, 0.1)
id_array, sym_array = np.arange(5, dtype=np.uint64), np.ones(5, dtype=np.uint32)
side_array = np.zeros(5, dtype=np.uint8)
bid_levels, ask_levels = _levels(50_000.0, side=0), _levels(50_000.0, side=1)
best_bid, best_ask = bid_levels[:1], ask_levels[:1]
runner = lrvx.Runner(lrvx.SymbolRegistry(), on_signal=print)


def tape_was_read():
    assert info["total_events"] == reader.count() == 1800
    assert (len(prices), len(trades), len(mids), len(bbos), len(headers)) == (600, 300, 600, 300, 600)
    assert abs(mids / prices - 1).max() < 1e-9


def option_quotes_were_read():
    assert len(quotes) == 300 and marks[0] == 1_200 and ivs[0] == 0.65


def aggregators_have_rows():
    calls = []
    reader.run([lrvx.EventTypeStatsAggregator()], n_threads=1,
               progress_callback=lambda *call: calls.append(call))
    assert calls[-1][0] == 1.0
    assert all(len(one.result()) > 0 for one in (stats, peaks, quantiles))


def writer_wrote_everything():
    writer.close()
    written = lrvx.DataReader("output")
    assert count == 5 and len(written.read_trades()) == 6
    assert written.read_bbo()["event_type"].tolist() == [0, 2]


def hook_records():
    runner.start()
    runner.on_trade(1, 100.0, 1.0, True, T0)
    runner.stop()
    assert len(lrvx.DataReader("recordings").read_trades()) == 1


AFTER = {
    "headers, levels = reader.read_book_updates()": tape_was_read,
    "ivs = quotes['iv_raw'] / 1e8": option_quotes_were_read,
    "def on_progress(pct, cursor_ts_ns):": aggregators_have_rows,
    "update_type=2,  # a top: one level per side": writer_wrote_everything,
    "runner.set_market_data_recorder(hook)": hook_records,
}
