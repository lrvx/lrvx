"""A segment operation may write over its own input, and does not take a
damaged segment for a whole one.
"""
from __future__ import annotations

import shutil

import pytest

import lrvx

SEC = 1_000_000_000
N = 6000  # more than one read of the file


def _segment(directory, name, first_id=1, n=N, compression="none"):
    """`n` trades one second apart, odd ids of symbol 1 and even ones of 2."""
    spool = directory / "spool"
    writer = lrvx.DataWriter(str(spool), compression=compression)
    for i in range(first_id, first_id + n):
        writer.write_trade(i * SEC, i * SEC, 100.0 + i % 50, 1.0, i, 2 - i % 2, True)
    writer.close()
    (written,) = spool.glob("*.lrvx")
    written.rename(directory / name)
    shutil.rmtree(spool)
    return directory / name


def _ids(segment):
    alone = segment.parent / "read_back"
    alone.mkdir()
    shutil.copy(segment, alone / "segment.lrvx")
    ids = lrvx.DataReader(str(alone)).read_trades()["trade_id"].tolist()
    shutil.rmtree(alone)
    return ids


def _damage(segment):
    data = bytearray(segment.read_bytes())
    data[len(data) // 2] ^= 0xFF
    segment.write_bytes(data)


def _contents(directory):
    return {str(p.relative_to(directory)): p.read_bytes()
            for p in directory.rglob("*") if p.is_file()}


def _same(directory, before):
    after = _contents(directory)
    assert sorted(after) == sorted(before)
    assert [name for name in before if after[name] != before[name]] == []


def _export(path, out):
    result = lrvx.export_data(path, out, format="binary")
    assert result["success"] is (result["errors"] == [])
    return result["events_exported"], "; ".join(result["errors"])


def _reported(result):
    return result, lrvx.last_error()


# (events written or True, the reason when there is one) of a call that writes
# one segment, and the ids it keeps.
ALL = list(range(1, N + 1))
ONE_SEGMENT = {
    "recompress to lz4": (lambda i, o: _reported(lrvx.recompress(i, o, "lz4")), True, ALL),
    "recompress to none": (lambda i, o: _reported(lrvx.recompress(i, o, "none")), True, ALL),
    "extract_symbols": (lambda i, o: _reported(lrvx.extract_symbols(i, o, [1])), N // 2, ALL[::2]),
    "extract_time_range": (
        lambda i, o: _reported(lrvx.extract_time_range(i, o, 1001 * SEC, 5000 * SEC)),
        4000, ALL[1000:5000]),
    "export_data": (_export, N, ALL),
}
one_segment = pytest.mark.parametrize("operation", ONE_SEGMENT)
compressions = pytest.mark.parametrize("compression", ["none", "lz4"])


@one_segment
@compressions
def test_writing_over_the_input_keeps_every_event(tmp_path, operation, compression):
    call, result, ids = ONE_SEGMENT[operation]
    tape = _segment(tmp_path, "tape.lrvx", compression=compression)
    assert call(str(tape), str(tape)) == (result, "")
    assert _ids(tape) == ids
    assert [p.name for p in tmp_path.iterdir()] == ["tape.lrvx"]


@pytest.mark.parametrize("sort", [True, False])
def test_a_merge_over_its_first_input_keeps_both(tmp_path, sort):
    first = _segment(tmp_path, "first.lrvx")
    second = _segment(tmp_path, "second.lrvx", first_id=N + 1)
    result = lrvx.merge([str(first), str(second)], str(tmp_path), "first.lrvx", sort=sort)
    assert result["success"] is True and result["errors"] == []
    assert result["segments_merged"] == 2 and result["events_written"] == 2 * N
    assert _ids(first) == list(range(1, 2 * N + 1))
    assert _ids(second) == list(range(N + 1, 2 * N + 1))


def test_merge_dir_into_the_directory_it_reads(tmp_path):
    _segment(tmp_path, "first.lrvx")
    _segment(tmp_path, "second.lrvx", first_id=N + 1)
    before = _contents(tmp_path)
    result = lrvx.merge_dir(str(tmp_path), str(tmp_path))
    assert result["success"] is True and result["events_written"] == 2 * N
    after = _contents(tmp_path)
    (merged,) = after.keys() - before.keys()
    assert result["output_path"] == str(tmp_path / merged)
    assert _ids(tmp_path / merged) == list(range(1, 2 * N + 1))
    assert all(after[name] == before[name] for name in before)


def test_a_split_into_a_part_named_as_the_input(tmp_path):
    tape = _segment(tmp_path, "segment_000000.lrvx")
    result = lrvx.split(str(tape), str(tmp_path), mode="event_count", events_per_file=2500)
    assert result["success"] is True and result["errors"] == []
    assert result["segments_created"] == 3 and result["events_written"] == N
    parts = [tmp_path / f"segment_00000{i}.lrvx" for i in range(3)]
    assert result["output_paths"] == [str(p) for p in parts]
    assert sorted(tmp_path.iterdir()) == parts
    assert [_ids(p) for p in parts] == [ALL[:2500], ALL[2500:5000], ALL[5000:]]


def test_a_split_by_less_than_a_second_keeps_every_part(tmp_path):
    spool = tmp_path / "tape"
    writer = lrvx.DataWriter(str(spool))
    for i in range(8):
        writer.write_trade(SEC + i * SEC // 4, SEC + i * SEC // 4, 100.0, 1.0, i, 1, True)
    writer.close()
    (tape,) = spool.glob("*.lrvx")
    result = lrvx.split(str(tape), str(tmp_path / "parts"), time_interval_ns=SEC // 2)
    assert result["success"] is True
    assert result["segments_created"] == 4 and result["events_written"] == 8
    assert sorted(result["output_paths"]) == sorted(
        str(p) for p in (tmp_path / "parts").iterdir())
    assert sorted(_ids(p) for p in (tmp_path / "parts").iterdir()) == [
        [0, 1], [2, 3], [4, 5], [6, 7]]


@pytest.mark.parametrize("fmt", ["csv", "json", "jsonlines"])
def test_a_text_export_over_its_input_is_refused(tmp_path, fmt):
    tape = _segment(tmp_path, "tape.lrvx", n=500)
    before = _contents(tmp_path)
    result = lrvx.export_data(str(tape), str(tape), format=fmt)
    assert result["success"] is False and result["events_exported"] == 0
    assert str(tape) in "; ".join(result["errors"])
    _same(tmp_path, before)


@one_segment
@compressions
@pytest.mark.parametrize("output", ["tape.lrvx", "old.lrvx", "free.lrvx"])
def test_a_damaged_segment_is_an_error_and_nothing_is_written(tmp_path, operation, compression,
                                                              output):
    call, result, _ = ONE_SEGMENT[operation]
    tape = _segment(tmp_path, "tape.lrvx", compression=compression)
    _segment(tmp_path, "old.lrvx", n=5)
    _damage(tape)
    before = _contents(tmp_path)
    written, why = call(str(tape), str(tmp_path / output))
    assert written == (False if result is True else 0)
    assert str(tape) in why
    _same(tmp_path, before)


@pytest.mark.parametrize("fmt", ["csv", "json", "jsonlines"])
def test_a_text_export_of_a_damaged_segment_is_an_error(tmp_path, fmt):
    tape = _segment(tmp_path, "tape.lrvx")
    (tmp_path / "old.txt").write_text("the export of yesterday\n")
    _damage(tape)
    before = _contents(tmp_path)
    for output in ("old.txt", "free.txt"):
        result = lrvx.export_data(str(tape), str(tmp_path / output), format=fmt)
        assert result["success"] is False
        assert result["events_exported"] == 0 and result["bytes_written"] == 0
        assert str(tape) in "; ".join(result["errors"])
        _same(tmp_path, before)


def test_a_split_of_a_damaged_segment_writes_no_part(tmp_path):
    tape = _segment(tmp_path, "tape.lrvx")
    _damage(tape)
    result = lrvx.split(str(tape), str(tmp_path / "parts"), mode="event_count",
                        events_per_file=1000)
    assert result["success"] is False
    assert result["segments_created"] == 0 and result["events_written"] == 0
    assert result["output_paths"] == []
    assert str(tape) in "; ".join(result["errors"])
    assert list(tmp_path.glob("parts/*")) == []


def test_a_merge_with_a_damaged_segment_is_partial_and_replaces_nothing(tmp_path):
    good = _segment(tmp_path, "good.lrvx", n=100)
    bad = _segment(tmp_path, "bad.lrvx", first_id=101)
    _damage(bad)
    before = _contents(tmp_path)
    inputs = [str(good), str(bad)]

    result = lrvx.merge(inputs, str(tmp_path), "good.lrvx")
    assert result["success"] is False
    assert result["events_written"] == 0 and result["bytes_written"] == 0
    why = "; ".join(result["errors"])
    assert str(bad) in why and str(good) in why
    _same(tmp_path, before)

    result = lrvx.merge(inputs, str(tmp_path / "merged"), "free.lrvx")
    assert result["success"] is False
    assert str(bad) in "; ".join(result["errors"])
    kept = _ids(tmp_path / "merged" / "free.lrvx")
    assert result["events_written"] == len(kept) and kept[:100] == ALL[:100]
    assert set(kept) < set(ALL + list(range(N + 1, N + 101)))


def test_merge_dir_with_a_damaged_segment_is_partial(tmp_path):
    tape = tmp_path / "tape"
    tape.mkdir()
    _segment(tape, "good.lrvx", n=100)
    bad = _segment(tape, "bad.lrvx", first_id=101)
    _damage(bad)
    before = _contents(tape)
    result = lrvx.merge_dir(str(tape), str(tmp_path / "merged"))
    assert result["success"] is False
    assert str(bad) in "; ".join(result["errors"])
    (merged,) = (tmp_path / "merged").iterdir()
    assert _ids(merged)[:100] == ALL[:100]
    _same(tape, before)
