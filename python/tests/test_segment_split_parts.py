"""A split can be repeated and never writes over the file of another
recording, a merged segment has the extension of a segment, and the files
macOS names ``._*`` are no segments.
"""
from __future__ import annotations

import pathlib
import shutil

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
START = 1_700_000_000 * SEC  # 2023-11-14 22:13:20 UTC
STEP = 1200 * SEC


def _tape(directory, name="tape.lrvx", first_id=1, qty=1.0, n=6):
    """`n` trades twenty minutes apart, the first three before 23:00, odd ids
    of symbol 1 and even ones of symbol 2."""
    spool = directory / "spool"
    writer = lrvx.DataWriter(str(spool))
    for i in range(n):
        ts = START + i * STEP
        trade_id = first_id + i
        writer.write_trade(ts, ts, 100.0, qty, trade_id, 2 - trade_id % 2, 0)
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


def _contents(directory):
    return {str(p.relative_to(directory)): p.read_bytes()
            for p in directory.rglob("*") if p.is_file()}


def _without_created_ns(segment_bytes):
    """The bytes of a segment but for the time in its header (8..16)."""
    return segment_bytes[:8] + segment_bytes[16:]


def _another_file(part):
    return f"Cannot write output file: {part}: there is another file of this name"


def _refused(result, errors):
    assert result == {"success": False, "output_paths": [], "segments_created": 0,
                      "events_written": 0, "errors": errors}


# The arguments of each mode and the parts the tape gives, in their order.
MODES = {
    "time": (dict(mode="time"),
             {"20231114_220000.lrvx": [1, 2, 3], "20231114_230000.lrvx": [4, 5, 6]}),
    "event_count": (dict(mode="event_count", events_per_file=4),
                    {"segment_000000.lrvx": [1, 2, 3, 4], "segment_000001.lrvx": [5, 6]}),
    "size": (dict(mode="size"), {"segment_000000.lrvx": [1, 2, 3, 4, 5, 6]}),
    "symbol": (dict(mode="symbol"),
               {"symbol_1.lrvx": [1, 3, 5], "symbol_2.lrvx": [2, 4, 6]}),
}
modes = pytest.mark.parametrize("mode", MODES)


# ---- the parts of a split ----


@modes
def test_the_same_split_again_gives_the_same_result(tmp_path, mode):
    arguments, expected = MODES[mode]
    tape = _tape(tmp_path)
    parts = tmp_path / "parts"
    first = lrvx.split(str(tape), str(parts), **arguments)
    assert first == {"success": True, "output_paths": [str(parts / name) for name in expected],
                     "segments_created": len(expected), "events_written": 6, "errors": []}
    before = _contents(parts)
    assert sorted(before) == sorted(expected)
    for _ in range(2):
        assert lrvx.split(str(tape), str(parts), **arguments) == first
        after = _contents(parts)
        assert sorted(after) == sorted(expected)
        for name in expected:
            assert _without_created_ns(after[name]) == _without_created_ns(before[name])
    assert {name: _ids(parts / name) for name in expected} == expected


@modes
def test_a_part_of_another_recording_is_not_replaced(tmp_path, mode):
    arguments, expected = MODES[mode]
    parts = tmp_path / "parts"
    other = _tape(tmp_path, "other.lrvx", qty=2.0)
    assert lrvx.split(str(other), str(parts), **arguments)["success"] is True
    tape = _tape(tmp_path)
    before = _contents(tmp_path)
    _refused(lrvx.split(str(tape), str(parts), **arguments),
             [_another_file(parts / name) for name in expected])
    assert _contents(tmp_path) == before


@pytest.mark.parametrize("kind", ["text", "the same part in lz4"])
def test_one_other_file_in_the_way_stops_every_part(tmp_path, kind):
    arguments, _ = MODES["time"]
    tape = _tape(tmp_path)
    parts = tmp_path / "parts"
    second = parts / "20231114_230000.lrvx"
    if kind == "text":
        parts.mkdir()
        second.write_text("no segment at all\n")
    else:
        assert lrvx.split(str(tape), str(parts), **arguments)["success"] is True
        (parts / "20231114_220000.lrvx").unlink()
        assert lrvx.recompress(str(second), str(second), "lz4") is True
    before = _contents(tmp_path)
    _refused(lrvx.split(str(tape), str(parts), **arguments), [_another_file(second)])
    assert _contents(tmp_path) == before


@pytest.mark.parametrize("arguments, parts", [
    (dict(time_interval_ns=0), 2),
    (dict(mode="time", time_interval_ns=0, events_per_file=0), 2),
    (dict(mode="event_count", events_per_file=0), 1),
    (dict(mode="size", time_interval_ns=0, events_per_file=0), 1),
    (dict(mode="symbol", time_interval_ns=0, events_per_file=0), 2),
])
def test_zero_is_the_default_as_an_argument_left_out(tmp_path, arguments, parts):
    tape = _tape(tmp_path)
    left_out = {"mode": arguments.get("mode", "time")}
    result = lrvx.split(str(tape), str(tmp_path / "parts"), **arguments)
    assert result["success"] is True and result["errors"] == []
    assert result["segments_created"] == parts and result["events_written"] == 6
    default = lrvx.split(str(tape), str(tmp_path / "parts"), **left_out)
    assert default == result


def test_bytes_per_file_is_for_a_split_by_size(tmp_path):
    tape = _tape(tmp_path)

    def parts(**arguments):
        out = tmp_path / f"parts{len(list(tmp_path.iterdir()))}"
        result = lrvx.split(str(tape), str(out), **arguments)
        assert result["success"] is True and result["events_written"] == 6
        return [_ids(pathlib.Path(p)) for p in result["output_paths"]]

    assert parts(mode="size", bytes_per_file=1) == [[1], [2], [3], [4], [5], [6]]
    assert parts(mode="size", bytes_per_file=0) == [[1, 2, 3, 4, 5, 6]]
    assert parts(mode="size", events_per_file=1) == [[1, 2, 3, 4, 5, 6]]
    assert parts(mode="event_count", bytes_per_file=1) == [[1, 2, 3, 4, 5, 6]]
    assert 1 < len(parts(mode="size", bytes_per_file=200)) < 6


@pytest.mark.parametrize("name", ["events_per_file", "bytes_per_file"])
def test_a_negative_size_of_a_part_raises(tmp_path, name):
    tape = _tape(tmp_path)
    before = _contents(tmp_path)
    with pytest.raises(TypeError):
        lrvx.split(str(tape), str(tmp_path / "parts"), **{name: -1})
    assert _contents(tmp_path) == before


def test_a_negative_interval_is_an_error_only_when_it_is_used(tmp_path):
    tape = _tape(tmp_path)
    before = _contents(tmp_path)
    _refused(lrvx.split(str(tape), str(tmp_path / "parts"), time_interval_ns=-5),
             ["Split interval is negative: -5 ns"])
    assert _contents(tmp_path) == before
    result = lrvx.split(str(tape), str(tmp_path / "parts"), mode="event_count",
                        time_interval_ns=-5, events_per_file=4)
    assert result["success"] is True and result["segments_created"] == 2


def test_an_unknown_mode_raises_and_writes_nothing(tmp_path):
    tape = _tape(tmp_path)
    before = _contents(tmp_path)
    with pytest.raises(ValueError, match="nonsense"):
        lrvx.split(str(tape), str(tmp_path / "parts"), mode="nonsense")
    with pytest.raises(ValueError, match="nonsense"):
        lrvx.export_data(str(tape), str(tmp_path / "out"), format="nonsense")
    assert _contents(tmp_path) == before


# ---- the name of a merged segment ----


@pytest.mark.parametrize("arguments, name", [
    ({}, "merged.lrvx"),
    ({"output_name": "day"}, "day.lrvx"),
    ({"output_name": "day.bin"}, "day.bin.lrvx"),
    ({"output_name": "day.lrvx"}, "day.lrvx"),
    ({"output_name": "day.floxlog"}, "day.floxlog"),
])
def test_a_merged_segment_has_the_extension_of_a_segment(tmp_path, arguments, name):
    inputs = [str(_tape(tmp_path, "a.lrvx")), str(_tape(tmp_path, "b.lrvx", first_id=7))]
    out = tmp_path / "out"
    result = lrvx.merge(inputs, str(out), **arguments)
    assert result == {"success": True, "output_path": str(out / name), "segments_merged": 2,
                      "events_written": 12, "bytes_written": (out / name).stat().st_size,
                      "errors": []}
    assert [p.name for p in out.iterdir()] == [name]
    assert sorted(_ids(out / name)) == list(range(1, 13))


def test_an_empty_name_is_one_from_the_clock(tmp_path):
    tape = _tape(tmp_path)
    out = tmp_path / "out"
    result = lrvx.merge([str(tape)], str(out), "")
    (written,) = out.iterdir()
    assert result["success"] is True and result["output_path"] == str(written)
    assert written.suffix == ".lrvx" and written.stem != ""
    assert _ids(written) == [1, 2, 3, 4, 5, 6]


def test_a_directory_of_the_name_gets_no_segment_beside_it(tmp_path):
    tape = _tape(tmp_path)
    out = tmp_path / "out"
    (out / "day").mkdir(parents=True)
    result = lrvx.merge([str(tape)], str(out), "day")
    assert result["success"] is False and result["events_written"] == 0
    assert str(out / "day") in "; ".join(result["errors"])
    assert [p.name for p in out.rglob("*")] == ["day"]


def test_a_partial_merge_keeps_the_older_file_of_the_full_name(tmp_path):
    good = _tape(tmp_path, "good.lrvx")
    bad = tmp_path / "bad.lrvx"
    bad.write_bytes(b"x" * 256)
    out = tmp_path / "out"
    out.mkdir()
    _tape(out, "day.lrvx", first_id=100)
    before = _contents(tmp_path)
    result = lrvx.merge([str(good), str(bad)], str(out), "day")
    assert result["success"] is False
    assert result["events_written"] == 0 and result["bytes_written"] == 0
    assert result["errors"][0] == f"Cannot open: {bad}"
    assert str(out / "day.lrvx") in result["errors"][1] and len(result["errors"]) == 2
    assert _contents(tmp_path) == before


# ---- ._* beside the segments ----


ATTRIBUTES = b"\x00\x05\x16\x07" + b"x" * 200


@pytest.fixture
def day(tmp_path):
    """A directory with one segment and what macOS keeps beside it."""
    directory = tmp_path / "day"
    directory.mkdir()
    _tape(directory)
    (directory / "._tape.lrvx").write_bytes(ATTRIBUTES)
    (directory / "._old.floxlog").write_bytes(ATTRIBUTES)
    return directory


def test_the_reader_leaves_out_attribute_files(day):
    reader = lrvx.DataReader(str(day))
    assert [str(p) for p in reader.segment_files()] == [str(day / "tape.lrvx")]
    assert reader.count() == 6
    assert reader.summary()["segment_count"] == 1
    assert reader.read_trades()["trade_id"].tolist() == [1, 2, 3, 4, 5, 6]
    assert reader.stats()["files_read"] == 1


def test_merge_dir_leaves_out_attribute_files(day, tmp_path):
    result = lrvx.merge_dir(str(day), str(tmp_path / "out"))
    assert result["success"] is True and result["errors"] == []
    assert result["segments_merged"] == 1 and result["events_written"] == 6
    assert (day / "._tape.lrvx").read_bytes() == ATTRIBUTES


def test_a_split_beside_attribute_files(day):
    result = lrvx.split(str(day / "tape.lrvx"), str(day), mode="symbol")
    assert result["success"] is True and result["segments_created"] == 2
    assert (day / "._tape.lrvx").read_bytes() == ATTRIBUTES


def test_the_dataset_validation_leaves_out_attribute_files(day):
    result = lrvx.validate_dataset(str(day))
    assert result["valid"] is True and result["issues"] == []
    assert result["total_segments"] == 1 and result["valid_segments"] == 1
    assert result["corrupted_segments"] == 0 and result["total_events"] == 6
    assert [s["path"] for s in result["segments"]] == [str(day / "tape.lrvx")]


def test_a_directory_with_attribute_files_alone_has_no_segments(tmp_path):
    (tmp_path / "._tape.lrvx").write_bytes(ATTRIBUTES)
    assert lrvx.DataReader(str(tmp_path)).count() == 0
    assert lrvx.validate_dataset(str(tmp_path))["total_segments"] == 0
    result = lrvx.merge_dir(str(tmp_path), str(tmp_path / "out"))
    assert result["success"] is False and result["output_path"] == ""


@pytest.mark.parametrize("name", [".tape.lrvx", "_tape.lrvx"])
def test_a_dot_or_an_underscore_alone_is_a_name_like_any_other(tmp_path, name):
    day = tmp_path / "day"
    day.mkdir()
    _tape(day, name)
    assert np.array_equal(lrvx.DataReader(str(day)).read_trades()["trade_id"], np.arange(1, 7))
    assert lrvx.validate_dataset(str(day))["total_segments"] == 1
    result = lrvx.merge_dir(str(day), str(tmp_path / "out"))
    assert result["success"] is True and result["events_written"] == 6
