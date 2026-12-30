def bar_of(symbol, close):
    bar = lrvx.BarData()
    bar.symbol, bar.close = symbol, close
    return bar


bar_events = [bar_of(s, c) for s in (1, 2) for c in given_closes(seed=s)]
bars = np.zeros(1200, dtype=[("symbol", "u4"), ("close", "f8")])
bars["symbol"] = [bar.symbol for bar in bar_events]


def both_symbols_have_values():
    assert sorted(results) == [1, 2]
    assert all(np.isfinite(ema[49:]).all() for ema in results.values())


# A worker process imports the file of the reader again. The gate has no such
# file, so threads run the same function here.
SUBST = {"import ProcessPoolExecutor": "import ThreadPoolExecutor as ProcessPoolExecutor"}
AFTER = {"def compute_one(sym_id_and_closes):": both_symbols_have_values}
