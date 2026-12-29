"""The partitions of a tape give every trade once, and calendar partitions
start at the UTC borders.
"""
from __future__ import annotations

from datetime import datetime, timezone

import pytest

import lrvx

SEC = 1_000_000_000


def _ns(*date):
    return int(datetime(*date, tzinfo=timezone.utc).timestamp()) * SEC


def _tape(path, times):
    writer = lrvx.DataWriter(str(path))
    for i, ts in enumerate(times):
        writer.write_trade(ts, ts, 100.0, 1.0, i + 1, 1 + i % 3, 0)
    writer.close()
    return str(path)


def _trade_ids(tape, parts):
    ids = []
    for p in parts:
        reader = lrvx.DataReader(
            tape, from_ns=p["from_ns"], to_ns=p["to_ns"], symbols=p["symbols"] or None
        )
        ids += [int(t["trade_id"]) for t in reader.read_trades()]
    return sorted(ids)


@pytest.mark.parametrize("count", [1, 101])
def test_every_way_of_splitting_gives_each_trade_once(tmp_path, count):
    start = _ns(2024, 1, 31, 13, 37)
    tape = _tape(tmp_path / "tape", [start + i * SEC for i in range(count)])
    part = lrvx.Partitioner(tape)
    ways = {
        "time": part.partition_by_time(4),
        "duration": part.partition_by_duration(25 * SEC),
        "symbol": part.partition_by_symbol(2),
        "per symbol": part.partition_per_symbol(),
        "event count": part.partition_by_event_count(4),
    }
    for unit in ("hour", "day", "week", "month"):
        ways[unit] = part.partition_by_calendar(unit)
    for way, parts in ways.items():
        assert _trade_ids(tape, parts) == list(range(1, count + 1)), way


def test_calendar_partitions_start_at_utc_borders(tmp_path):
    first = _ns(2024, 1, 31, 13, 37)
    last = _ns(2024, 3, 2, 1)
    part = lrvx.Partitioner(_tape(tmp_path / "tape", [first, _ns(2024, 2, 1), last]))

    def starts(unit):
        return [p["from_ns"] for p in part.partition_by_calendar(unit)]

    assert starts("hour")[:2] == [first, _ns(2024, 1, 31, 14)]
    assert starts("day")[:3] == [first, _ns(2024, 2, 1), _ns(2024, 2, 2)]
    assert starts("week") == [first] + [_ns(2024, 2, day) for day in (5, 12, 19, 26)]
    assert starts("month") == [first, _ns(2024, 2, 1), _ns(2024, 3, 1)]

def test_nothing_to_split_gives_no_partitions(tmp_path):
    (tmp_path / "empty").mkdir()
    empty = lrvx.Partitioner(str(tmp_path / "empty"))
    assert empty.partition_by_time(4) == []
    assert empty.partition_by_duration(SEC) == []
    assert empty.partition_by_symbol(2) == []
    assert empty.partition_per_symbol() == []
    assert empty.partition_by_event_count(4) == []
    for unit in ("hour", "day", "week", "month"):
        assert empty.partition_by_calendar(unit) == []

    tape = lrvx.Partitioner(_tape(tmp_path / "tape", [SEC, 2 * SEC]))
    assert tape.partition_by_time(0) == []
