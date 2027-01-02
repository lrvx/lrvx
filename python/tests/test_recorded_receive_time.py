"""What ``recv_ts_ns`` holds on a tape a live runner has recorded: the wall
clock when the runner was fed the event, whatever the exchange time says and
however long the strategies took.
"""
from __future__ import annotations

import time

import pytest

import lrvx
from lrvx import tape

EXCHANGE_TS = 1_700_000_000_000_000_000
# time.time_ns() and the clock of the recorder may tick apart on Windows.
TICK = 50_000_000
PAUSE = 0.2


class SlowStrategy(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        time.sleep(PAUSE)

    def on_book_update(self, ctx):
        time.sleep(PAUSE)

    def on_touch(self, *_):
        time.sleep(PAUSE)


FEEDS = {
    "trade": lambda r, s: r.on_trade(s, 100.0, 1.0, True, EXCHANGE_TS),
    "snapshot": lambda r, s: r.on_book_snapshot(
        s, [99.0], [1.0], [101.0], [1.0], EXCHANGE_TS),
    "top": lambda r, s: r.on_book_top(s, (99.0, 1.0), (101.0, 1.0), EXCHANGE_TS),
}


def _record(directory, feed, *, threaded, strategy=None):
    """Feeds one event; returns the clock before, the clock after and a reader
    of the tape."""
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    recorder = tape.make_recorder_hook(directory)
    runner = lrvx.Runner(registry, on_signal=lambda _: None, threaded=threaded)
    if strategy is not None:
        runner.add_strategy(strategy([symbol]))
    runner.set_market_data_recorder(recorder)
    runner.start()
    before = time.time_ns()
    feed(runner, symbol)
    after = time.time_ns()
    runner.stop()
    recorder.close()
    assert not recorder.stats()["errors"]
    return before, after, lrvx.DataReader(str(directory))


def _times(reader, kind):
    rows = reader.read_trades() if kind == "trade" else reader.read_book_updates()[0]
    assert len(rows) == 1
    return int(rows["exchange_ts_ns"][0]), int(rows["recv_ts_ns"][0])


@pytest.mark.parametrize("threaded", [False, True])
@pytest.mark.parametrize("kind", FEEDS)
def test_the_tape_has_the_clock_of_the_feed(tmp_path, kind, threaded):
    before, after, reader = _record(tmp_path / "t", FEEDS[kind], threaded=threaded)
    exchange, received = _times(reader, kind)
    assert exchange == EXCHANGE_TS
    assert before - TICK <= received <= after + TICK


@pytest.mark.parametrize("kind", FEEDS)
def test_the_work_of_a_strategy_is_not_in_the_receive_time(tmp_path, kind):
    before, after, reader = _record(
        tmp_path / "t", FEEDS[kind], threaded=False, strategy=SlowStrategy)
    assert after - before >= PAUSE * 0.9e9
    assert _times(reader, kind)[1] <= after - PAUSE * 0.9e9 + TICK


def test_a_tape_without_receive_times_still_reads(tmp_path):
    writer = lrvx.DataWriter(str(tmp_path))
    writer.write_trade(EXCHANGE_TS, 0, 100.0, 1.0, 0, 1, 0)
    writer.close()
    assert _times(lrvx.DataReader(str(tmp_path)), "trade") == (EXCHANGE_TS, 0)
    assert tape.replay_tape(str(tmp_path), on_trade=lambda *_: None) == 1
