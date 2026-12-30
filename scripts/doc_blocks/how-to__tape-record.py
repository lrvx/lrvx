import datetime
import sys
import types

given_tape("tapes/run-a", rows=20)
given_tape("tapes/run-b", rows=20, seed=2)
given_tape("tapes/bybit-btc-2026-05-07", rows=20)


class Bybit:
    """ccxt is not installed in CI: a day of one-minute bars instead of the exchange."""
    rateLimit = 0

    def __init__(self, config):
        self.first = self.parse8601("2026-04-01T00:00:00Z")

    def parse8601(self, text):
        return int(datetime.datetime.fromisoformat(text.replace("Z", "+00:00")).timestamp() * 1000)

    def fetch_ohlcv(self, symbol, timeframe, since, limit):
        bars = [[self.first + i * 60_000, 1.0, 1.0, 1.0, 100.0 + i % 7, 2.0] for i in range(1440)]
        return [bar for bar in bars if bar[0] >= since][:limit]


sys.modules["ccxt"] = ccxt = types.ModuleType("ccxt")
ccxt.bybit = Bybit


def feed():
    for i in range(20):
        runner.on_trade(sym, 100.0 + i, 1.0, True, T0 + i)


SUBST = {"# ... feed events through runner.on_trade(...) ...": "feed()"}


def tapes_differ():
    assert not diff.equal and diff.left_count == diff.right_count == 20 and diff.mismatches


def every_trade_is_replayed():
    assert n == 20


def written(path, trades):
    def check():
        assert recorder.stats()["trades_written"] == trades and not recorder.stats()["errors"]
        assert replay_tape(path, on_trade=lambda *trade: None) == trades
    return check


AFTER = {
    'diff = diff_tapes("./tapes/run-a", "./tapes/run-b",': tapes_differ,
    'n = replay_tape("./tapes/bybit-btc-2026-05-07", on_trade=on_trade)': every_trade_is_replayed,
    'recorder = make_recorder_hook("./tapes/run-1", max_segment_mb=64)': written("tapes/run-1", 20),
    'recorder = make_recorder_hook("./tapes/bybit-btc-apr-week-1", max_segment_mb=64)':
        written("tapes/bybit-btc-apr-week-1", 1440),
}
