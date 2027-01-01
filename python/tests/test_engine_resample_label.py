"""``Engine.resample(symbol, target, interval, label="start")``: which time a bar carries.

With "start", the default, a resampled bar carries the time its interval
starts, with "end" the time it ends. Prices, volume and the number of bars are
the same. ``Engine.run`` sends a signal on the first bar of its symbol at or
past the signal's time. So a signal computed from an hourly close, stamped with
the ``ts`` of that bar and sent to the minute bars, fills inside the hour with
"start", before the close it was computed from, and after the hour with "end".
"""

import re
import types

import numpy as np
import pytest

import lrvx

NS = 10**9
MINUTE = 60 * NS
HOUR = 60 * MINUTE
DAY = 24 * HOUR
T0 = 1_699_920_000 * NS  # 2023-11-14 00:00 UTC
LAST_NS = 2**63 - 1
CAPITAL = 100_000.0
LABELS = ("start", "end")

# Minute, open, high, low, close, volume. The first hour has no bar at 59, the
# second has none at all, the third begins at its minute 7, and the source
# stops six minutes into the fourth. No two closes are equal.
MINUTES = [
    (0, 100, 104, 99, 103, 1),
    (1, 103, 110, 102, 108, 2),
    (30, 108, 109, 95, 97, 3),
    (58, 97, 99, 96, 98, 4),
    (127, 120, 125, 118, 121, 5),
    (179, 121, 122, 111, 115, 6),
    (180, 130, 131, 129, 130.5, 7),
    (185, 130.5, 140, 130, 139, 8),
]
# The same bars resampled by hand; the first number is the minute of "start".
RESAMPLED = {
    "30m": [
        (0, 100, 110, 99, 108, 3),
        (30, 108, 109, 95, 98, 7),
        (120, 120, 125, 118, 121, 5),
        (150, 121, 122, 111, 115, 6),
        (180, 130, 140, 129, 139, 15),
    ],
    "1h": [
        (0, 100, 110, 95, 98, 10),
        (120, 120, 125, 111, 115, 11),
        (180, 130, 140, 129, 139, 15),
    ],
    "1d": [(0, 100, 140, 95, 139, 36)],
}
END_MINUTES = {"30m": [30, 60, 150, 180, 210], "1h": [60, 180, 240], "1d": [1440]}


def _by_hand(interval, label):
    rows = RESAMPLED[interval]
    if label == "start":
        return rows
    return [(end, *row[1:]) for end, row in zip(END_MINUTES[interval], rows)]


def _columns(rows):
    minutes, *values = zip(*rows)
    names = ("open", "high", "low", "close", "volume")
    return {"ts": T0 + np.array(minutes, dtype=np.int64) * MINUTE,
            **{name: np.array(column, dtype=float) for name, column in zip(names, values)}}


def _engine(rows=MINUTES):
    engine = lrvx.Engine(CAPITAL, 0.0)
    engine.load_ohlcv(_columns(rows), "M1")
    return engine


def _rows(engine, symbol):
    """The bars of a symbol, written the way MINUTES is."""
    return list(zip(((engine.ts(symbol) - T0) / MINUTE).tolist(), engine.open(symbol).tolist(),
                    engine.high(symbol).tolist(), engine.low(symbol).tolist(),
                    engine.close(symbol).tolist(), engine.volume(symbol).tolist()))


def _minutes_with_gaps(minutes, seed):
    """About a third of the minutes, none of them in hours 5 and 6. A bar
    closes at 1000 plus its minute, so a fill price names the bar."""
    rng = np.random.default_rng(seed)
    kept = [m for m in range(minutes) if m == 0 or (rng.random() < 0.33 and m // 60 not in (5, 6))]
    return [(m, 1000 + m, 1000 + m + rng.integers(1, 50), 1000 + m - rng.integers(1, 50), 1000 + m,
             rng.integers(1, 9)) for m in kept]


def _fill_price(engine, ts, symbol):
    """Where a market sell stamped `ts` fills, None if it is never sent. It
    closes a buy made at the first close of the symbol."""
    signals = lrvx.SignalBuilder()
    signals.buy(int(engine.ts(symbol)[0]), 1.0, symbol)
    signals.sell(int(ts), 1.0, symbol)
    stats = engine.run(signals)
    return engine.close(symbol)[0] + stats.net_pnl if stats.total_trades else None


# ── The bars ─────────────────────────────────────────────────────────


@pytest.mark.parametrize("interval", RESAMPLED)
@pytest.mark.parametrize("label", [(), ("start",)], ids=["default", "start"])
def test_a_bar_carries_the_start_of_its_interval(label, interval):
    engine = _engine()
    engine.resample("M1", "BARS", interval, *label)
    assert _rows(engine, "BARS") == RESAMPLED[interval]


@pytest.mark.parametrize("interval", RESAMPLED)
def test_end_changes_the_time_and_nothing_else(interval):
    engine = _engine()
    engine.resample("M1", "BARS", interval, label="end")
    assert _rows(engine, "BARS") == _by_hand(interval, "end")
    assert engine.ts("BARS").dtype == np.int64
    assert _rows(engine, "M1") == MINUTES


def test_the_label_is_the_fourth_argument():
    engine = _engine()
    engine.resample("M1", "POSITION", "1h", "end")
    engine.resample("M1", "KEYWORD", "1h", label="end")
    engine.resample(label="end", interval="1h", target="KEYWORDS", symbol="M1")
    for target in ("POSITION", "KEYWORD", "KEYWORDS"):
        assert _rows(engine, target) == _by_hand("1h", "end"), target


# ── Where a signal stamped with the time of a bar fills ──────────────


@pytest.mark.parametrize("label, on_the_minutes", [
    # Minute 0 has a bar; after 120 the first one is 127; 180 has one. Each is
    # inside the hour the signal was computed from.
    ((), [103, 121, 130.5]),
    (("start",), [103, 121, 130.5]),
    # After 60 the first bar is 127, 180 has one, after 240 there is none.
    (("end",), [121, 130.5, None]),
], ids=["default", "start", "end"])
def test_a_signal_with_the_time_of_an_hour(label, on_the_minutes):
    engine = _engine()
    engine.resample("M1", "H1", "1h", *label)
    stamps = engine.ts("H1")
    assert [_fill_price(engine, ts, "M1") for ts in stamps] == on_the_minutes
    assert [_fill_price(engine, ts, "H1") for ts in stamps] == [98, 115, 139], "its own close"


def test_the_pnl_of_a_trade_between_two_hour_ends():
    engine = _engine()
    engine.resample("M1", "H1", "1h", label="end")
    first, second, _ = engine.ts("H1")

    def run(symbol, *stamps):
        signals = lrvx.SignalBuilder()
        for side, ts in zip((signals.buy, signals.sell), stamps):
            side(int(ts), 1.0, symbol)
        stats = engine.run(signals)
        return stats.total_trades, stats.net_pnl, stats.unrealized_pnl

    assert run("M1", first, second) == (1, 130.5 - 121, 0)
    assert run("H1", first, second) == (1, 115 - 98, 0)
    assert run("M1", first) == (0, 0, 139 - 121)
    assert run("H1", first) == (0, 0, 139 - 98)


def test_no_signal_with_an_end_fills_inside_its_hour():
    rows = _minutes_with_gaps(24 * 60, seed=1)
    minutes = [row[0] for row in rows]
    engine = _engine(rows)
    engine.resample("M1", "H1", "1h", label="end")
    hours = sorted({m // 60 for m in minutes})
    assert len(hours) == engine.bar_count("H1") == 22
    waits = []
    for hour, ts in zip(hours, engine.ts("H1")):
        end = 60 * (hour + 1)
        after = [m for m in minutes if m >= end]
        assert _fill_price(engine, ts, "M1") == (1000 + after[0] if after else None), hour
        inside = [m for m in minutes if hour * 60 <= m < end]
        assert _fill_price(engine, ts, "H1") == 1000 + inside[-1], hour
        waits += [after[0] - end] if after else []
    assert min(waits) == 0 and max(waits) >= 120, "hours with a bar at their end and before the gap"


# ── A rule that looks at the last hour, on prices nobody can predict ─


def _hold_after_a_rise(engine, trade_on, shift=0):
    """Hold one unit while the last hour closed above the one before."""
    stamps, closes = engine.ts("H1"), engine.close("H1")
    signals = lrvx.SignalBuilder()
    held = False
    for i in range(1, len(closes)):
        hold = bool(closes[i] > closes[i - 1])
        if hold != held:
            (signals.buy if hold else signals.sell)(int(stamps[i]) + shift, 1.0, trade_on)
        held = hold
    stats = engine.run(signals)
    return stats.total_trades, stats.net_pnl, stats.unrealized_pnl


def _random_walk(seed, *label, hours=240):
    n = 60 * hours
    steps = np.random.default_rng(seed).normal(0, 0.0005, n)
    price = np.round(10_000 * np.exp(np.cumsum(steps)), 2)
    engine = lrvx.Engine(CAPITAL, 0.0)
    engine.load_ohlcv({"ts": T0 + np.arange(n) * MINUTE, "open": price, "high": price, "low": price,
                       "close": price, "volume": np.ones(n)}, "M1")
    engine.resample("M1", "H1", "1h", *label)
    return engine


def _profits(results):
    return np.array([net + unrealized for _, net, unrealized in results])


SEEDS = range(20)


def test_a_random_walk_pays_only_when_the_hour_is_known_in_advance():
    start = _profits(_hold_after_a_rise(_random_walk(seed, "start"), "M1") for seed in SEEDS)
    end = _profits(_hold_after_a_rise(_random_walk(seed, "end"), "M1") for seed in SEEDS)
    assert (start > 0).sum() >= 19
    assert 4 <= (end > 0).sum() <= 16
    assert abs(end.mean()) < 0.1 * start.mean()


def test_end_trades_like_start_with_the_hour_added_by_hand():
    for seed in SEEDS:
        by_hand = _hold_after_a_rise(_random_walk(seed), "M1", shift=3600 * 10**9)
        assert by_hand[0] > 30
        assert _hold_after_a_rise(_random_walk(seed, "end"), "M1") == by_hand, seed


def test_on_the_hours_themselves_the_rule_earns_the_same_with_either_label():
    for seed in SEEDS:
        start, end = (_hold_after_a_rise(_random_walk(seed, label), "H1") for label in LABELS)
        assert start == end, seed


# ── A label that is neither ──────────────────────────────────────────


@pytest.mark.parametrize("label", ["", "END", "Start", "left", "right", "close", "end ", "ending"])
def test_another_label_is_refused_and_changes_nothing(label):
    engine = _engine()
    engine.resample("M1", "OLD", "30m")
    before = engine.symbols
    for target in ("OLD", "NEW", "M1"):
        with pytest.raises(lrvx.LrvxError) as error:
            engine.resample("M1", target, "1h", label=label)
        assert error.value.code == "E_VAL_002"
        message = str(error.value)
        assert f"'{label}'" in message
        rest = message.replace(f"'{label}'", "")
        assert re.search(r"\bstart\b", rest) and re.search(r"\bend\b", rest), message
    assert engine.symbols == before
    assert _rows(engine, "OLD") == RESAMPLED["30m"]
    assert _rows(engine, "M1") == MINUTES


def test_a_bad_label_is_refused_before_the_symbol_is_looked_up():
    with pytest.raises(lrvx.LrvxError) as error:
        _engine().resample("UNKNOWN", "NEW", "1h", label="close")
    assert error.value.code == "E_VAL_002"


# ── Resampling the result again ──────────────────────────────────────


@pytest.mark.parametrize("label", LABELS)
@pytest.mark.parametrize("steps", [
    [("5m", "end")],
    [("5m", "end"), ("15m", "end")],
    [("5m", "end"), ("15m", "start")],
    [("5m", "start"), ("15m", "end")],
    [("1m", "end")],
    [("1h", "end")],
], ids=lambda steps: "-".join(f"{interval}_{label}" for interval, label in steps))
def test_hours_made_in_steps_are_the_hours_made_at_once(steps, label):
    for rows in (MINUTES, _minutes_with_gaps(3 * 24 * 60, seed=2)):
        engine = _engine(rows)
        source = "M1"
        for interval, step_label in steps:
            engine.resample(source, interval, interval, label=step_label)
            source = interval
        engine.resample(source, "STEPS", "1h", label=label)
        engine.resample("M1", "ONCE", "1h", label=label)
        assert _rows(engine, "STEPS") == _rows(engine, "ONCE")
        if rows is MINUTES:
            assert _rows(engine, "STEPS") == _by_hand("1h", label)


@pytest.mark.parametrize("label", LABELS)
def test_a_bar_across_two_hours_goes_into_the_later_one(label):
    # 7m intervals start at minutes 10, 52, 59, 94 and 353 here, so one of them
    # runs from 59 to 66 and the last one ends at 360, together with its hour.
    # A bar closes at 1000 plus its minute.
    engine = _engine([
        (12, 1010, 1015, 1005, 1012, 1),
        (58, 1050, 1060, 1049, 1058, 2),
        (59, 1058, 1090, 1040, 1059, 3),
        (63, 1059, 1064, 1057, 1063, 4),
        (100, 1095, 1105, 1080, 1100, 5),
        (355, 1350, 1360, 1345, 1355, 6),
    ])
    engine.resample("M1", "M7", "7m", label="end")
    assert _rows(engine, "M7") == [
        (17, 1010, 1015, 1005, 1012, 1),
        (59, 1050, 1060, 1049, 1058, 2),
        (66, 1058, 1090, 1040, 1063, 7),
        (101, 1095, 1105, 1080, 1100, 5),
        (360, 1350, 1360, 1345, 1355, 6),
    ]
    engine.resample("M7", "H1", "1h", label=label)
    ends = [60, 120, 360]
    assert _rows(engine, "H1") == [
        (end if label == "end" else end - 60, *prices) for end, prices in zip(ends, [
            (1010, 1060, 1005, 1058, 3),
            (1058, 1105, 1040, 1100, 12),
            (1350, 1360, 1345, 1355, 6),
        ])
    ]
    for end, close in zip(ends, engine.close("H1")):
        assert close - 1000 + 1 <= end, "the minute of the close is over when the hour is"


@pytest.mark.parametrize("label", LABELS)
def test_a_symbol_resampled_into_itself(label):
    engine = _engine()
    engine.resample("M1", "B", "5m", label="end")
    engine.resample("B", "B", "1h", label=label)
    assert _rows(engine, "B") == _by_hand("1h", label)
    engine.resample("B", "AGAIN", "1h", label=label)
    assert _rows(engine, "AGAIN") == _by_hand("1h", label)


class _Frame(dict):
    """The part of a pandas DataFrame that load_df reads."""

    columns = property(lambda self: np.array(list(self)))

    def __getitem__(self, key):
        return types.SimpleNamespace(values=self.get(key))


def _write_csv(path, rows):
    lines = [",".join(map(str, (T0 + minute * MINUTE, *values))) for minute, *values in rows]
    path.write_text("\n".join(["timestamp,open,high,low,close,volume", *lines]) + "\n")
    return str(path)


# Each puts bars that carry their start into the symbol "B".
ORDINARY_BARS = {
    "load_ohlcv": lambda engine, _: engine.load_ohlcv(_columns(MINUTES), "B"),
    "load_csv": lambda engine, folder: engine.load_csv(_write_csv(folder / "b.csv", MINUTES), "B"),
    "load_df": lambda engine, _: engine.load_df(_Frame(_columns(MINUTES)), "B"),
    "resample": lambda engine, _: engine.resample("M1", "B", "5m"),
    "resample_start": lambda engine, _: engine.resample("M1", "B", "5m", label="start"),
}


@pytest.mark.parametrize("label", LABELS)
@pytest.mark.parametrize("put", ORDINARY_BARS)
def test_new_bars_over_an_end_symbol_carry_their_start(put, label, tmp_path):
    engine = _engine()
    engine.resample("M1", "B", "5m", label="end")
    ORDINARY_BARS[put](engine, tmp_path)
    assert engine.ts("B")[0] == T0
    # Taken for ends, the bars of minutes 0 and 180 would go an hour back.
    engine.resample("B", "H1", "1h", label=label)
    assert _rows(engine, "H1") == _by_hand("1h", label)


@pytest.mark.parametrize("put", ORDINARY_BARS)
def test_end_over_a_symbol_with_ordinary_bars(put, tmp_path):
    engine = _engine()
    ORDINARY_BARS[put](engine, tmp_path)
    engine.resample("M1", "B", "5m", label="end")
    engine.resample("B", "H1", "1h")
    assert _rows(engine, "H1") == RESAMPLED["1h"]


def test_a_refused_call_leaves_an_end_symbol_as_it_was(tmp_path):
    engine = _engine()
    engine.resample("M1", "B", "5m", label="end")
    before = _rows(engine, "B")
    short = {**_columns(MINUTES), "volume": np.ones(3)}
    bad_csv = _write_csv(tmp_path / "bad.csv", [*MINUTES, (186, "x", 1, 1, 1, 1)])
    for refused in (
        lambda: engine.load_ohlcv(short, "B"),
        lambda: engine.load_df(_Frame(short), "B"),
        lambda: engine.load_csv(bad_csv, "B"),
        lambda: engine.load_csv(str(tmp_path / "missing.csv"), "B"),
        lambda: engine.resample("M1", "B", "5x"),
        lambda: engine.resample("M1", "B", "5m", label="close"),
        lambda: engine.resample("UNKNOWN", "B", "5m"),
    ):
        with pytest.raises(lrvx.LrvxError):
            refused()
        assert _rows(engine, "B") == before
        engine.resample("B", "H1", "1h")
        assert _rows(engine, "H1") == RESAMPLED["1h"]


# Loads that name no symbol, and the symbol the bars go into.
UNNAMED = {
    "load_ohlcv": ("default", lambda engine, _: engine.load_ohlcv(_columns(MINUTES))),
    "load_df": ("default", lambda engine, _: engine.load_df(_Frame(_columns(MINUTES)))),
    "load_csv": ("B", lambda engine, folder: engine.load_csv(_write_csv(folder / "b.csv", MINUTES))),
}


@pytest.mark.parametrize("put", UNNAMED)
def test_new_bars_loaded_without_a_name_carry_their_start(put, tmp_path):
    name, load = UNNAMED[put]
    engine = _engine()
    engine.resample("M1", name, "5m", label="end")
    load(engine, tmp_path)
    assert engine.symbols == sorted(["M1", name])
    engine.resample(name, "H1", "1h")
    assert _rows(engine, "H1") == RESAMPLED["1h"]


# ── The symbols themselves ───────────────────────────────────────────


def test_an_unknown_source_adds_no_symbol():
    engine = _engine()
    with pytest.raises(lrvx.LrvxError) as error:
        engine.resample("UNKNOWN", "NEW", "1h", label="end")
    assert error.value.code == "E_SYM_001"
    assert engine.symbols == ["M1"]


def test_a_refused_csv_adds_no_symbol(tmp_path):
    engine = _engine()
    with pytest.raises(lrvx.LrvxError):
        engine.load_csv(str(tmp_path / "missing.csv"), "NEW")
    assert engine.symbols == ["M1"]


@pytest.mark.parametrize("label", LABELS)
def test_a_source_without_bars_gives_a_target_without_bars(label, tmp_path):
    engine = _engine()
    engine.load_csv(_write_csv(tmp_path / "empty.csv", []), "EMPTY")
    engine.resample("M1", "OLD", "1h")
    for target in ("OLD", "NEW"):
        engine.resample("EMPTY", target, "1h", label=label)
        assert engine.bar_count(target) == 0


@pytest.mark.parametrize("label, minute", [("start", 120), ("end", 180)])
def test_a_source_of_one_bar(label, minute):
    engine = _engine([(127, 120, 125, 118, 121, 5)])
    engine.resample("M1", "H1", "1h", label=label)
    assert _rows(engine, "H1") == [(minute, 120, 125, 118, 121, 5)]


def test_new_bars_keep_the_number_of_their_symbol():
    engine = _engine()
    engine.resample("M1", "H1", "1h", label="end")
    engine.load_ohlcv(_columns(MINUTES), "M1")
    engine.resample("M1", "H1", "1h", label="end")
    engine.resample("M1", "HALF", "30m", label="end")
    for number, symbol in enumerate(("M1", "H1", "HALF"), 1):
        signals = lrvx.SignalBuilder()
        first = int(engine.ts(symbol)[0])
        signals.buy(first, 1.0)  # no symbol: the one `run` is given
        signals.buy(first, 1.0, symbol)
        rise = engine.close(symbol)[-1] - engine.close(symbol)[0]
        assert engine.run(signals, number).unrealized_pnl == 2 * rise, symbol


def test_no_name_is_the_first_loaded_symbol_after_a_resample():
    engine = _engine()
    engine.resample("M1", "H1", "1h", label="end")
    assert _rows(engine, "") == MINUTES
    engine.resample("", "HALF", "30m", label="end")
    assert _rows(engine, "HALF") == _by_hand("30m", "end")


# ── The last moment 64 bits can hold ─────────────────────────────────


@pytest.mark.parametrize("interval, length, before", [
    ("1s", NS, LAST_NS // NS * NS - 1),
    ("1h", HOUR, LAST_NS // HOUR * HOUR - 1),
    ("106751d", 106_751 * DAY, T0),
], ids=["1s", "1h", "106751d"])
def test_an_end_past_64_bits_is_the_largest_value(interval, length, before):
    # The first bar is in the last interval that ends in time, the other two
    # in the one that does not.
    last_start = LAST_NS // length * length
    assert before < last_start and last_start + length > LAST_NS
    price = np.array([1.0, 2.0, 3.0])
    engine = lrvx.Engine(CAPITAL, 0.0)
    engine.load_ohlcv({"ts": np.array([before, last_start, LAST_NS], dtype=np.int64), "open": price,
                       "high": price, "low": price, "close": price, "volume": price}, "M1")
    starts, ends = [last_start - length, last_start], [last_start, LAST_NS]
    engine.resample("M1", "END", interval, label="end")
    assert engine.ts("END").tolist() == ends
    assert engine.close("END").tolist() == [1.0, 3.0]
    assert [_fill_price(engine, ts, "END") for ts in ends] == [1.0, 3.0]
    for label, stamps in (("start", starts), ("end", ends)):
        engine.resample("END", "AGAIN", interval, label=label)
        assert engine.ts("AGAIN").tolist() == stamps
        assert engine.close("AGAIN").tolist() == [1.0, 3.0]
        assert engine.volume("AGAIN").tolist() == [1.0, 5.0]
