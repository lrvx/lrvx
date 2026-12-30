given_csv("data/btcusdt_sample.csv")
STARTS, *OHLCV = given_bars(rows=9000)

SUBST = {
    "start_ns = ...": "start_ns = STARTS",
    "end_ns = ...": "end_ns = STARTS + MINUTE",
    "volume = ...": "volume = OHLCV",
}


def folds_have_trades():
    assert folds and any(f["test_stats"]["total_trades"] for f in folds)


AFTER = {
    "class SmaCross(lrvx.Strategy):": folds_have_trades,
    "class IntrabarBreakout(lrvx.Strategy):": folds_have_trades,
}
