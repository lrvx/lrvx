"""The ``metadata.json`` a segment operation writes beside its output: the
names of the symbols it holds, and the counts and times of its events.
"""
from __future__ import annotations

import json
import shutil

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
START = 1_700_000_000 * SEC  # 2023-11-14 22:13:20 UTC
AT_START = "2023-11-14T22:13:20.000Z"
_LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])

BTC = {"symbol_id": 7, "name": "BTCUSDT", "base_asset": "BTC", "quote_asset": "USDT",
       "price_precision": 2, "qty_precision": 5}
ETH = {"symbol_id": 8, "name": "ETHUSDT", "base_asset": "ETH", "quote_asset": "USDT",
       "price_precision": 2, "qty_precision": 4}


def _metadata(symbols, **fields):
    return {
        "recording_id": "morning", "description": "two hours", "exchange": "binance",
        "exchange_type": "cex", "instrument_type": "spot", "connector_version": "1.2",
        "symbols": symbols, "has_trades": True, "has_book_snapshots": False,
        "has_book_deltas": False, "has_book_tops": False, "total_trades": 99,
        "total_book_updates": 99, "book_depth": 20,
        "recording_start": "2020-01-01T00:00:00.000Z",
        "recording_end": "2020-01-02T00:00:00.000Z",
        "price_scale": 100000000, "qty_scale": 100000000, "hostname": "tokyo-1",
        "timezone": "UTC", "lrvx_version": "0.9", "custom": {"region": "tokyo"}, **fields}


def _put(directory, metadata):
    (directory / "metadata.json").write_text(json.dumps(metadata), encoding="utf-8")


def _get(directory):
    return json.loads((directory / "metadata.json").read_text(encoding="utf-8"))


def _level(price):
    return np.array([(int(price * 1e8), 100_000_000, 0)], dtype=_LEVEL)


def _segment(directory, name, trades=(), books=()):
    """A segment of `trades`, (time, id, symbol), and `books`, (time, symbol,
    update type)."""
    directory.mkdir(parents=True, exist_ok=True)
    spool = directory / "spool"
    writer = lrvx.DataWriter(str(spool))
    for ts, trade_id, symbol in trades:
        writer.write_trade(ts, ts, 100.0, 1.0, trade_id, symbol, 0)
    for ts, symbol, update in books:
        writer.write_book(ts, ts, 1, symbol, update == 0, _level(99.0), _level(101.0),
                          update_type=update)
    writer.close()
    (written,) = spool.glob("*.lrvx")
    written.rename(directory / name)
    shutil.rmtree(spool)
    return str(directory / name)


def _contents(directory):
    return {str(p.relative_to(directory)): p.read_bytes()
            for p in directory.rglob("*") if p.is_file()}


def _merged(directory):
    """The trade ids and the names the merged reader finds in a directory."""
    reader = lrvx.MergedTapeReader([str(directory)])
    return (reader.read_trades()["trade_id"].tolist(),
            [(s["exchange"], s["name"]) for s in reader.symbol_table()])


@pytest.fixture
def day(tmp_path):
    """Trades 1 to 4 of BTCUSDT and ETHUSDT in turns, half an hour apart."""
    path = _segment(tmp_path / "day", "tape.lrvx",
                    [(START + i * 1800 * SEC, i + 1, 7 + i % 2) for i in range(4)])
    _put(tmp_path / "day", _metadata([BTC, ETH]))
    return path


# ---- what is written ----


def test_the_file_of_a_merge_of_two_directories(tmp_path):
    a = _segment(tmp_path / "a", "a.lrvx", [(START + 123_999_999, 1, 7), (START + 2 * SEC, 2, 7)],
                 books=[(START + SEC, 7, 0)])
    b = _segment(tmp_path / "b", "b.lrvx", [(START + 3 * SEC, 3, 8)],
                 books=[(START + 4 * SEC, 8, 1), (START + 5 * SEC + 999_999, 8, 1)])
    sol = {**ETH, "symbol_id": 9, "name": "SOLUSDT", "base_asset": "SOL"}
    _put(tmp_path / "a", _metadata([{**BTC, "base_asset": "", "qty_precision": 3}, sol],
                                   custom={"region": "tokyo", "run": "1", "only_a": "x"}))
    _put(tmp_path / "b", _metadata([{**BTC, "name": "", "price_precision": 1}, ETH],
                                   recording_id="evening", exchange_type="", hostname="tokyo-2",
                                   book_depth=50, custom={"region": "tokyo", "run": "2"}))
    out = tmp_path / "out"
    result = lrvx.merge([a, b], str(out), "day")
    assert result["errors"] == [] and result["events_written"] == 6
    assert _get(out) == _metadata(
        [BTC, ETH], recording_id="", hostname="", has_book_snapshots=True, has_book_deltas=True,
        total_trades=3, total_book_updates=3, book_depth=50,
        recording_start="2023-11-14T22:13:20.123Z", recording_end="2023-11-14T22:13:25.000Z",
        custom={"region": "tokyo"})
    assert _merged(out) == ([1, 2, 3], [("binance", "BTCUSDT"), ("binance", "ETHUSDT")])


OPERATIONS = {
    "merge_dir": (lambda i, o: lrvx.merge_dir(str(i.parent), str(o)), [1, 2, 3, 4]),
    "split": (lambda i, o: lrvx.split(str(i), str(o)), [1, 2, 3, 4]),
    "recompress": (lambda i, o: lrvx.recompress(str(i), str(o / "x.lrvx"), "lz4"), [1, 2, 3, 4]),
    "export": (lambda i, o: lrvx.export_data(str(i), str(o / "x.lrvx"), "binary",
                                             symbols=[7, 8]), [1, 2, 3, 4]),
    "extract_symbols": (lambda i, o: lrvx.extract_symbols(str(i), str(o / "x.lrvx"), [8]), [2, 4]),
    "extract_time_range": (lambda i, o: lrvx.extract_time_range(
        str(i), str(o / "x.lrvx"), START + 1800 * SEC, START + 3600 * SEC), [2, 3]),
}
operations = pytest.mark.parametrize("operation", OPERATIONS)
TIMES = {1: AT_START, 2: "2023-11-14T22:43:20.000Z", 3: "2023-11-14T23:13:20.000Z",
         4: "2023-11-14T23:43:20.000Z"}


@operations
def test_the_file_goes_with_the_events_to_another_directory(tmp_path, day, operation):
    call, ids = OPERATIONS[operation]
    out = tmp_path / "out"
    out.mkdir()
    before = _contents(tmp_path / "day")
    call(tmp_path / "day" / "tape.lrvx", out)
    symbols = [ETH] if ids == [2, 4] else [BTC, ETH]
    assert _get(out) == _metadata(symbols, total_trades=len(ids), total_book_updates=0,
                                  recording_start=TIMES[ids[0]], recording_end=TIMES[ids[-1]])
    assert _merged(out) == (ids, [("binance", s["name"]) for s in symbols])
    assert _contents(tmp_path / "day") == before


def test_a_text_export_writes_no_metadata(tmp_path, day):
    out = tmp_path / "out"
    out.mkdir()
    for fmt in ("csv", "json", "jsonlines"):
        assert lrvx.export_data(day, str(out / fmt), fmt)["success"] is True
    assert sorted(p.name for p in out.iterdir()) == ["csv", "json", "jsonlines"]


@pytest.mark.parametrize("present", [True, False])
def test_the_directory_of_the_input_keeps_its_own(tmp_path, day, present):
    file = tmp_path / "day" / "metadata.json"
    before = file.read_bytes()
    if not present:
        file.unlink()
    assert lrvx.split(day, str(tmp_path / "day"), mode="symbol")["segments_created"] == 2
    assert lrvx.extract_symbols(day, str(tmp_path / "day" / "x.lrvx"), [7]) == 2
    if present:
        assert file.read_bytes() == before
    else:
        assert not file.exists()


@pytest.mark.parametrize("custom, expected", [
    ({"n": 3, "yes": True, "text": "a \"b\" \\ \n \u00fc"},
     {"n": "3", "yes": "true", "text": "a \"b\" \\ \n \u00fc"}),
    ({"none": None, "list": [1, {"a": 2}], "map": {"b": 3}, "kept": "x"}, {"kept": "x"}),
    ([1, 2], {}),
])
def test_custom_entries_are_text(tmp_path, day, custom, expected):
    _put(tmp_path / "day", _metadata([BTC, ETH], custom=custom))
    out = tmp_path / "out"
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    written = _get(out)
    assert written.get("custom", {}) == expected
    assert written["recording_id"] == "morning"


def test_a_number_in_custom_keeps_its_digits(tmp_path, day):
    file = tmp_path / "day" / "metadata.json"
    file.write_text(file.read_text().replace('"tokyo"', "1.50"))
    out = tmp_path / "out"
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    assert _get(out)["custom"] == {"region": "1.50"}


# ---- when none is written ----


def _two_directories(tmp_path, second, symbol=8):
    a = _segment(tmp_path / "a", "a.lrvx", [(START, 1, 7)])
    b = _segment(tmp_path / "b", "b.lrvx", [(START + SEC, 2, symbol)])
    _put(tmp_path / "a", _metadata([BTC]))
    if isinstance(second, dict):
        _put(tmp_path / "b", second)
    elif second is not None:
        (tmp_path / "b" / "metadata.json").write_text(second)
    return [a, b]


@pytest.mark.parametrize("own", [False, True])
@pytest.mark.parametrize("second", [
    None,
    "{\"exchange\": ",
    "{\"exchange\": \"binance\", \"custom\": {\"a\": }}",
    _metadata([ETH], exchange="okx"),
    _metadata([ETH], exchange_type="dex"),
    _metadata([ETH], instrument_type="perpetual"),
    _metadata([ETH], price_scale=1000),
    _metadata([ETH], qty_scale=1000),
], ids=["absent", "cut short", "bad custom", "exchange", "type", "kind", "price scale",
        "quantity scale"])
def test_none_is_written_when_the_inputs_do_not_give_one(tmp_path, second, own):
    inputs = _two_directories(tmp_path, second)
    out = tmp_path / "out"
    out.mkdir()
    if own:
        _put(out, _metadata([ETH], recording_id="its own"))
    before = _contents(out)
    result = lrvx.merge(inputs, str(out), "day")
    assert result["success"] is True and result["errors"] == []
    assert result["events_written"] == 2
    after = _contents(out)
    assert after.pop("day.lrvx") is not None
    assert after == before


def test_none_is_written_beside_segments_it_would_not_name(tmp_path, day):
    out = tmp_path / "out"
    _segment(out, "older.lrvx", [(START, 50, 9)])
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    assert sorted(p.name for p in out.iterdir()) == ["older.lrvx", "x.lrvx"]
    with pytest.raises(Exception):
        lrvx.MergedTapeReader([str(out)])


def test_an_attribute_file_is_no_other_segment(tmp_path, day):
    out = tmp_path / "out"
    out.mkdir()
    (out / "._x.lrvx").write_bytes(b"\x00\x05\x16\x07" + b"x" * 200)
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    assert _get(out)["total_trades"] == 4
    assert _merged(out)[0] == [1, 2, 3, 4]


def test_an_operation_without_an_event_leaves_the_file(tmp_path, day):
    out = tmp_path / "out"
    out.mkdir()
    assert lrvx.extract_symbols(day, str(out / "x.lrvx"), [55]) == 0
    assert list(out.iterdir()) == []
    _put(out, _metadata([ETH], recording_id="its own"))
    before = _contents(out)
    assert lrvx.extract_symbols(day, str(out / "x.lrvx"), [55]) == 0
    assert _contents(out) == before


# ---- a file that is there already ----


def test_an_own_file_of_the_outputs_alone_keeps_its_texts(tmp_path, day):
    out = tmp_path / "out"
    _segment(out, "x.lrvx", [(START, 50, 9)])
    texts = dict(recording_id="mine", description="a copy", hostname="osaka", custom={"who": "me"})
    _put(out, _metadata([{**ETH, "symbol_id": 9}], has_book_tops=True, **texts))
    assert lrvx.extract_symbols(day, str(out / "x.lrvx"), [7]) == 2
    assert _get(out) == _metadata([BTC], total_trades=2, total_book_updates=0,
                                  recording_start=TIMES[1], recording_end=TIMES[3], **texts)
    assert _merged(out) == ([1, 3], [("binance", "BTCUSDT")])


def test_an_own_file_beside_other_segments_is_extended(tmp_path, day):
    out = tmp_path / "out"
    _segment(out, "older.lrvx", [(START - 60 * SEC, 50, 9)])
    sol = {**ETH, "symbol_id": 9, "name": "SOLUSDT", "base_asset": "SOL"}
    texts = dict(recording_id="mine", description="a copy", hostname="osaka", custom={"who": "me"})
    _put(out, _metadata([sol], has_book_tops=True, book_depth=50, total_trades=1,
                        recording_start="2023-11-14T22:12:20.000Z",
                        recording_end="2023-11-14T22:12:20.000Z", **texts))
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    written = _get(out)
    written["symbols"].sort(key=lambda s: s["symbol_id"])
    assert written == _metadata([BTC, ETH, sol], has_book_tops=True, book_depth=50,
                                total_trades=0, total_book_updates=0,
                                recording_start="2023-11-14T22:12:20.000Z",
                                recording_end=TIMES[4], **texts)
    ids, names = _merged(out)
    assert ids == [50, 1, 2, 3, 4]
    assert sorted(names) == [("binance", "BTCUSDT"), ("binance", "ETHUSDT"),
                             ("binance", "SOLUSDT")]


def test_an_own_file_of_another_exchange_stays_with_its_segments(tmp_path, day):
    out = tmp_path / "out"
    _segment(out, "older.lrvx", [(START, 50, 9)])
    _put(out, _metadata([{**ETH, "symbol_id": 9}], exchange="okx"))
    before = _contents(out)
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    after = _contents(out)
    assert after.pop("x.lrvx") is not None
    assert after == before


def test_an_own_file_that_cannot_be_read_stays(tmp_path, day):
    out = tmp_path / "out"
    out.mkdir()
    (out / "metadata.json").write_text("not json")
    assert lrvx.recompress(day, str(out / "x.lrvx"), "none") is True
    assert (out / "metadata.json").read_text() == "not json"
    assert sorted(p.name for p in out.iterdir()) == ["metadata.json", "x.lrvx"]


# ---- one id for two instruments ----


def test_one_id_for_two_instruments_is_an_error(tmp_path):
    inputs = _two_directories(tmp_path, _metadata([{**ETH, "symbol_id": 7}]), symbol=7)
    before = _contents(tmp_path)
    result = lrvx.merge(inputs, str(tmp_path / "out"), "day")
    assert result["success"] is False and result["output_path"] == ""
    assert result["events_written"] == 0 and result["bytes_written"] == 0
    assert result["errors"] == [
        f"Cannot write output file: {tmp_path / 'out' / 'day.lrvx'}: Symbol 7 is "
        f"BTCUSDT (binance spot) in {tmp_path / 'a' / 'metadata.json'} and "
        f"ETHUSDT (binance spot) in {tmp_path / 'b' / 'metadata.json'}"]
    assert _contents(tmp_path) == before


def test_one_id_on_two_exchanges_is_an_error_too(tmp_path):
    inputs = _two_directories(
        tmp_path, _metadata([BTC], exchange="okx", instrument_type="perpetual"), symbol=7)
    result = lrvx.merge(inputs, str(tmp_path / "out"), "day")
    assert result["success"] is False
    assert result["errors"] == [
        f"Cannot write output file: {tmp_path / 'out' / 'day.lrvx'}: Symbol 7 is "
        f"BTCUSDT (binance spot) in {tmp_path / 'a' / 'metadata.json'} and "
        f"BTCUSDT (okx perpetual) in {tmp_path / 'b' / 'metadata.json'}"]


def test_a_symbol_without_an_event_is_no_conflict(tmp_path):
    a = _segment(tmp_path / "a", "a.lrvx", [(START, 1, 8)])
    b = _segment(tmp_path / "b", "b.lrvx", [(START + SEC, 2, 8)])
    _put(tmp_path / "a", _metadata([BTC, ETH]))
    _put(tmp_path / "b", _metadata([{**BTC, "name": "XBT"}, ETH]))
    result = lrvx.merge([a, b], str(tmp_path / "out"), "day")
    assert result["success"] is True and result["errors"] == []
    assert _get(tmp_path / "out")["symbols"] == [ETH]


def test_the_own_file_names_the_id_otherwise(tmp_path, day):
    out = tmp_path / "out"
    _segment(out, "older.lrvx", [(START, 50, 7)])
    _put(out, _metadata([{**BTC, "name": ""}], exchange="okx"))
    before = _contents(tmp_path)
    target = out / "x.lrvx"
    assert lrvx.extract_symbols(day, str(target), [7]) == 0
    assert lrvx.last_error() == (
        f"lrvx_segment_extract_symbols: Cannot write output file: {target}: Symbol 7 is "
        f"a symbol without a name (okx spot) in {out / 'metadata.json'} and "
        f"BTCUSDT (binance spot) in {tmp_path / 'day' / 'metadata.json'}")
    assert _contents(tmp_path) == before
    # The file does not name the other symbol of the input.
    assert lrvx.extract_symbols(day, str(target), [8]) == 2
    assert lrvx.last_error() == ""


def test_a_directory_in_the_place_of_the_file_is_left_there(tmp_path, day):
    out = tmp_path / "out"
    (out / "metadata.json").mkdir(parents=True)
    (out / "metadata.json" / "note.txt").write_text("mine")
    result = lrvx.split(day, str(out), mode="symbol")
    assert (result["success"], result["segments_created"], result["errors"]) == (True, 2, [])
    assert (out / "metadata.json" / "note.txt").read_text() == "mine"
    assert sorted(p.name for p in out.iterdir()) == ["metadata.json", "symbol_7.lrvx",
                                                     "symbol_8.lrvx"]
