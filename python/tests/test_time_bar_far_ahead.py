"""One trade with a timestamp far ahead stops time bars (#961).

A time bar closes when a trade from a later interval arrives. One trade a day
ahead opened a bar a day ahead, and every trade after it was late and dropped:
no bars for a day. Now such a trade waits for the next one. If the next trade is
in an earlier interval, the far one was wrong and is dropped; if not, the market
really was silent and both are applied. `aggregate_time_bars` returns closed bars
only, so a held trade at the end of the input is applied and the bar it opens is
not returned.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

SECOND = 1_000_000_000
DAY = 86_400 * SECOND
# 2026-09-01T00:00:00Z, so buckets start on wall-clock minutes.
BASE = 1_788_220_800 * SECOND


def _bars(times, interval_s=60.0):
    times = np.asarray(times, dtype=np.int64)
    n = len(times)
    prices = 100.0 + np.arange(n) * 0.1
    return lrvx.aggregate_time_bars(times, prices, np.ones(n), np.ones(n, dtype=np.uint8),
                                    interval_s)


def _even_times():
    return BASE + np.arange(60, dtype=np.int64) * 10 * SECOND


def test_the_issue_example_gives_9_bars_and_53_trades():
    # The example from #961, with times from 0.
    times = np.arange(60, dtype=np.int64) * 10 * SECOND
    prices = 100.0 + np.arange(60) * 0.1

    def minute_bars(times):
        bars = lrvx.aggregate_time_bars(times, prices, np.ones(60),
                                        np.ones(60, dtype=np.uint8), 60.0)
        return len(bars), int(bars["trade_count"].sum())

    assert minute_bars(times) == (9, 54)
    times[5] = 86_400 * SECOND
    assert minute_bars(times) == (9, 53)


def _same_bars(actual, expected):
    assert len(actual) == len(expected)
    for field in ("start_time_ns", "open_raw", "high_raw", "low_raw", "close_raw",
                  "trade_count"):
        np.testing.assert_array_equal(actual[field], expected[field], err_msg=field)


def _with_wrong(wrong):
    """The trades with the ones at `wrong` moved, and the bars of the same
    series without them: what the run should give."""
    times = _even_times()
    n = len(times)
    prices = 100.0 + np.arange(n) * 0.1
    moved = times.copy()
    for index, ts in wrong.items():
        moved[index] = ts
    keep = np.array([i not in wrong for i in range(n)])
    ones = np.ones(n)
    buys = np.ones(n, dtype=np.uint8)
    actual = lrvx.aggregate_time_bars(moved, prices, ones, buys, 60.0)
    expected = lrvx.aggregate_time_bars(times[keep], prices[keep], ones[keep], buys[keep], 60.0)
    return actual, expected


def test_a_wrong_timestamp_in_the_middle_is_dropped():
    actual, expected = _with_wrong({5: BASE + DAY})
    _same_bars(actual, expected)
    assert len(actual) == 9


def test_two_wrong_timestamps_in_a_row_are_both_dropped():
    actual, expected = _with_wrong({5: BASE + 2 * DAY, 6: BASE + DAY})
    _same_bars(actual, expected)


def test_a_wrong_timestamp_in_the_first_trade_after_a_real_silence():
    s = SECOND
    bars = _bars([BASE, BASE + 10 * s, BASE + 2 * DAY, BASE + DAY, BASE + DAY + 10 * s,
                  BASE + DAY + 70 * s])
    assert list(bars["start_time_ns"]) == [BASE, BASE + DAY]
    assert list(bars["trade_count"]) == [2, 2]


def test_a_real_silence_applies_both_trades():
    s = SECOND
    bars = _bars([BASE, BASE + 10 * s, BASE + DAY, BASE + DAY + 10 * s, BASE + DAY + 70 * s])
    assert list(bars["start_time_ns"]) == [BASE, BASE + DAY]
    assert list(bars["trade_count"]) == [2, 2]


def test_a_wrong_timestamp_in_the_last_trade_is_applied_at_the_end():
    times = _even_times()
    times[-1] = BASE + DAY
    bars = _bars(times)
    # The held trade closes the last minute; the bar it opens is still open.
    assert len(bars) == 10
    assert bars["trade_count"][-1] == 5


def _old_rule(times, prices, interval_ns):
    """The bars aggregate_time_bars gave before #961: a trade from an earlier
    interval is dropped, one from a later interval closes the bar, and the bar
    open at the end is not returned."""
    bars = []
    bar = None
    for ts, price in zip(times, prices):
        bucket = int(ts) - int(ts) % interval_ns
        if bar is None:
            bar = [bucket, price, price, price, price, 1]
        elif bucket < bar[0]:
            continue
        elif bucket > bar[0]:
            bars.append(tuple(bar))
            bar = [bucket, price, price, price, price, 1]
        else:
            bar[2] = max(bar[2], price)
            bar[3] = min(bar[3], price)
            bar[4] = price
            bar[5] += 1
    return bars


@pytest.mark.parametrize("seed", range(5))
def test_a_random_series_without_jumps_gives_the_same_bars_as_before(seed):
    rng = np.random.default_rng(seed)
    n = 5000
    # Gaps up to 40 minutes, some trades out of order by up to two minutes:
    # late trades, silences, but nothing beyond the one-hour limit.
    gaps = rng.choice([0, 1, 5, 30, 600, 2400], size=n, p=[0.1, 0.4, 0.3, 0.15, 0.04, 0.01])
    times = BASE + np.cumsum(gaps).astype(np.int64) * SECOND
    jitter = rng.integers(0, 120, size=n) * SECOND
    times = times - np.where(rng.random(n) < 0.05, jitter, 0)
    prices = np.round(100.0 + np.cumsum(rng.normal(0, 0.5, size=n)), 2)

    bars = lrvx.aggregate_time_bars(times, prices, np.ones(n), np.ones(n, dtype=np.uint8), 60.0)
    expected = _old_rule(times, prices, 60 * SECOND)

    assert len(bars) == len(expected)
    got = [(int(b["start_time_ns"]), int(b["open_raw"]), int(b["high_raw"]), int(b["low_raw"]),
            int(b["close_raw"]), int(b["trade_count"])) for b in bars]
    want = [(start, round(o * 1e8), round(h * 1e8), round(lo * 1e8), round(c * 1e8), count)
            for start, o, h, lo, c, count in expected]
    assert got == want
