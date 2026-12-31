import types

timestamps, opens, highs, lows, closes, volumes = given_bars()
for name in ("btcusdt_1h", "eth", "btcusdt_1m"):
    given_csv(f"data/{name}.csv")
signals = lrvx.SignalBuilder()
for i in range(0, 600, 20):
    (signals.sell if i % 40 else signals.buy)(int(timestamps[i]), 1.0)
ts_ns = int(timestamps[0])


class Frame(dict):
    """The part of a pandas DataFrame that load_df reads: CI has no pandas."""

    columns = property(lambda self: np.array(list(self)))

    def __getitem__(self, key):
        return types.SimpleNamespace(values=self.get(key))


df = Frame(ts=timestamps, open=opens, high=highs, low=lows, close=closes, volume=volumes)


def two_files_loaded():
    assert engine.symbols == ["BTCUSDT", "ETHUSDT"] and engine.bar_count("ETHUSDT") == 600


def hours_were_made():
    assert engine.bar_count("BTC_1M") == 600 and engine.bar_count("BTC_1H") in (10, 11)


def hourly_signals_fill_after_their_hour():
    hour = 60 * MINUTE
    ends = np.unique(timestamps // hour + 1) * hour
    assert hour_ts.tolist() == ends.tolist()
    pnl, entry, trades = 0.0, None, 0
    for before, end in zip(ends, ends[1:]):
        rising = closes[timestamps < end][-1] > closes[timestamps < before][-1]
        after = closes[timestamps >= end]
        if len(after) and rising and entry is None:
            entry = after[0]
        elif len(after) and not rising and entry is not None:
            pnl, entry, trades = pnl + after[0] - entry, None, trades + 1
    assert hourly_stats.total_trades == trades > 0
    assert abs(hourly_stats.total_pnl - pnl) < 1e-6


def run_traded():
    assert stats.total_trades > 5 and stats.net_pnl == stats["net_pnl"] != 0


def last_run_traded():
    assert len(signals) > 10 and stats.total_trades > 5


AFTER = {
    'engine.load_csv("./data/eth.csv", symbol="ETHUSDT")': two_files_loaded,
    'engine.resample("BTC_1M", "BTC_1H", "1h")': hours_were_made,
    'hourly_stats = engine.run(hourly)': hourly_signals_fill_after_their_hour,
    'print(stats.net_pnl, stats["sharpe_ratio"])': run_traded,
    'closes = engine.close("BTCUSDT")': last_run_traded,
}
