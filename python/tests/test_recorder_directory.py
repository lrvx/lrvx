"""A recorder in a directory that already holds a recording, and events that
did not reach the disk.

A recording adds to the ``metadata.json`` of the directory and refuses what
cannot stand in one file; an event that was accepted and lost afterwards is
reported by ``DataWriter.flush()``/``close()`` and by ``errors`` in the
``stats()`` of the recorder.
"""
from __future__ import annotations

import errno
import json
import os
import subprocess
import sys

import pytest

import lrvx

SEC = 1_000_000_000
START = 1_700_000_000 * SEC
BUILD_DIR = os.path.dirname(os.path.dirname(os.path.abspath(lrvx.__file__)))


def _hook(directory, exchange="bybit", instrument="perpetual"):
    return lrvx.BinaryLogRecorderHook(str(directory), exchange_name=exchange,
                                      instrument_type=instrument)


def _runner(hook):
    runner = lrvx.Runner(lrvx.SymbolRegistry(), on_signal=lambda _s: None, threaded=False)
    runner.set_market_data_recorder(hook)
    return runner


def _trades(runner, symbol, prices, second=0):
    for i, price in enumerate(prices):
        runner.on_trade(symbol, price, 1.0, True, START + (second + i) * SEC)


def _books(runner, symbol, count, second=0):
    for i in range(count):
        runner.on_book_snapshot(symbol, [99.0], [1.0], [101.0], [1.0],
                                START + (second + i) * SEC)


def _record(directory, symbols, prices=(), books=0, second=0, **names):
    """One recording: `prices` as trades and `books` snapshots, both of the
    first of `symbols`, {id: name}."""
    hook = _hook(directory, **names)
    for symbol, name in symbols.items():
        hook.add_symbol(symbol, name)
    runner = _runner(hook)
    runner.start()
    _trades(runner, next(iter(symbols)), prices, second)
    _books(runner, next(iter(symbols)), books, second)
    runner.stop()
    hook.close()
    return hook


def _get(directory):
    return json.loads((directory / "metadata.json").read_text(encoding="utf-8"))


def _change(directory, **fields):
    (directory / "metadata.json").write_text(json.dumps({**_get(directory), **fields}),
                                             encoding="utf-8")


def _names(directory):
    return {s["symbol_id"]: s["name"] for s in _get(directory)["symbols"]}


def _merged(directory):
    """The prices of the trades the merged reader gives, by symbol name."""
    reader = lrvx.MergedTapeReader([str(directory)])
    names = {s["global_id"]: s["name"] for s in reader.symbol_table()}
    prices = {name: [] for name in names.values()}
    for trade in reader.read_trades():
        prices[names[int(trade["symbol_id"])]].append(int(trade["price_raw"]) / 1e8)
    return prices


def _segments(directory):
    return sorted(p.name for p in directory.glob("*.lrvx"))


def _contents(directory):
    return {p.name: p.read_bytes() for p in directory.iterdir()}


def _refused(call, directory, *words):
    """`call` is refused, and the message names metadata.json and `words`."""
    with pytest.raises(lrvx.LrvxError) as caught:
        call()
    assert caught.value.code == "E_INPUT_004"
    for word in (str(directory / "metadata.json"), *words):
        assert word in str(caught.value)


@pytest.fixture
def tape(tmp_path):
    """Three trades and one book of 1 = BTCUSDT, bybit perpetual."""
    directory = tmp_path / "tape"
    _record(directory, {1: "BTCUSDT"}, [100.0, 101.0, 102.0], books=1)
    return directory


# ---- a recording adds to the file ----


def test_a_second_recording_keeps_the_symbols_of_the_first(tape):
    _record(tape, {2: "ETHUSDT"}, [200.0, 201.0], second=10)
    assert _names(tape) == {1: "BTCUSDT", 2: "ETHUSDT"}
    assert _merged(tape) == {"BTCUSDT": [100.0, 101.0, 102.0], "ETHUSDT": [200.0, 201.0]}


def test_a_second_recording_keeps_what_only_the_first_says(tape):
    kept = {"recording_id": "morning", "description": "two hours", "exchange_type": "cex",
            "connector_version": "1.2", "hostname": "tokyo-1", "timezone": "UTC",
            "book_depth": 20, "custom": {"region": "tokyo"},
            "recording_start": "2020-01-01T00:00:00.000Z",
            "recording_end": "2999-01-01T00:00:00.000Z"}
    _change(tape, **kept)
    _record(tape, {1: "BTCUSDT"}, [103.0], second=10)
    after = _get(tape)
    assert {key: after[key] for key in kept} == kept
    assert after["has_trades"] and after["has_book_snapshots"]
    assert not after["has_book_deltas"] and not after["has_book_tops"]


def test_a_symbol_named_twice_is_one_entry(tmp_path):
    for base, quote, price_precision, qty_precision in (("", "USDT", 2, 3), ("BTC", "", 1, 6)):
        hook = _hook(tmp_path)
        hook.add_symbol(1, "BTCUSDT", base, quote, price_precision, qty_precision)
        runner = _runner(hook)
        runner.start()
        _trades(runner, 1, [100.0])
        runner.stop()
    assert _get(tmp_path)["symbols"] == [
        {"symbol_id": 1, "name": "BTCUSDT", "base_asset": "BTC", "quote_asset": "USDT",
         "price_precision": 2, "qty_precision": 6}]


# ---- what cannot be one file is refused ----


@pytest.mark.parametrize("names, words", [
    ({"exchange": "binance"}, ("bybit", "binance")),
    ({"instrument": "spot"}, ("perpetual", "spot")),
])
def test_the_constructor_refuses_another_market(tape, names, words):
    before = _contents(tape)
    _refused(lambda: _hook(tape, **names), tape, *words)
    assert _contents(tape) == before


def test_the_constructor_refuses_a_file_it_cannot_read(tape):
    (tape / "metadata.json").write_text('{"exchange": "bybit", "symbols": [', encoding="utf-8")
    before = _contents(tape)
    with pytest.raises(lrvx.LrvxError) as caught:
        _hook(tape)
    assert caught.value.code == "E_INPUT_002"
    assert str(tape / "metadata.json") in str(caught.value)
    assert _contents(tape) == before


def test_a_recording_that_names_no_market_agrees_with_any(tape):
    _record(tape, {2: "ETHUSDT"}, [200.0], second=10, exchange="", instrument="")
    after = _get(tape)
    assert (after["exchange"], after["instrument_type"]) == ("bybit", "perpetual")
    assert _merged(tape) == {"BTCUSDT": [100.0, 101.0, 102.0], "ETHUSDT": [200.0]}


def test_add_symbol_refuses_an_id_the_file_gives_to_another(tape):
    before = _contents(tape)
    hook = _hook(tape)
    _refused(lambda: hook.add_symbol(1, "ETHUSDT"), tape, "BTCUSDT", "ETHUSDT")
    assert _contents(tape) == before

    hook.add_symbol(2, "ETHUSDT")
    runner = _runner(hook)
    runner.start()
    _trades(runner, 2, [200.0, 201.0], second=10)
    runner.stop()
    assert _names(tape) == {1: "BTCUSDT", 2: "ETHUSDT"}
    assert _merged(tape) == {"BTCUSDT": [100.0, 101.0, 102.0], "ETHUSDT": [200.0, 201.0]}


def test_the_recording_goes_on_after_a_symbol_was_refused(tape):
    hook = _hook(tape)
    hook.add_symbol(2, "ETHUSDT")
    runner = _runner(hook)
    runner.start()
    _trades(runner, 2, [200.0], second=10)
    _refused(lambda: hook.add_symbol(1, "SOLUSDT"), tape, "BTCUSDT", "SOLUSDT")
    _trades(runner, 2, [201.0], second=11)
    runner.stop()
    assert _names(tape) == {1: "BTCUSDT", 2: "ETHUSDT"}
    assert _merged(tape) == {"BTCUSDT": [100.0, 101.0, 102.0], "ETHUSDT": [200.0, 201.0]}
    assert _get(tape)["total_trades"] == 5
    assert hook.stats()["errors"] == 0


@pytest.mark.parametrize("recording", [False, True])
def test_one_recording_gives_an_id_one_name(tmp_path, recording):
    hook = _hook(tmp_path / "new")
    hook.add_symbol(1, "BTCUSDT")
    runner = _runner(hook)
    if recording:
        runner.start()
        _trades(runner, 1, [100.0])
    with pytest.raises(lrvx.LrvxError) as caught:
        hook.add_symbol(1, "ETHUSDT")
    assert caught.value.code == "E_INPUT_004"
    assert "BTCUSDT" in str(caught.value) and "ETHUSDT" in str(caught.value)
    if not recording:
        assert not (tmp_path / "new").exists()
        runner.start()
    _trades(runner, 1, [101.0], second=1)
    runner.stop()
    assert _merged(tmp_path / "new") == {"BTCUSDT": [100.0, 101.0] if recording else [101.0]}


# ---- counts ----


def test_the_counts_of_two_recordings_add_up(tape):
    _record(tape, {2: "ETHUSDT"}, [200.0, 201.0], books=4, second=10)
    after = _get(tape)
    assert (after["total_trades"], after["total_book_updates"]) == (5, 5)
    assert len(lrvx.DataReader(str(tape)).read_trades()) == 5


def test_a_count_the_first_recording_knows_to_be_none(tape):
    _change(tape, total_trades=100, total_book_updates=0, has_book_snapshots=False)
    _record(tape, {1: "BTCUSDT"}, [103.0] * 5, books=3, second=10)
    after = _get(tape)
    assert (after["total_trades"], after["total_book_updates"]) == (105, 3)
    assert after["has_trades"] and after["has_book_snapshots"]


def test_a_count_the_first_recording_does_not_know_stays_unknown(tape):
    _change(tape, total_trades=0, total_book_updates=0, has_book_snapshots=False)
    _record(tape, {1: "BTCUSDT"}, [103.0] * 5, books=3, second=10)
    after = _get(tape)
    assert (after["total_trades"], after["total_book_updates"]) == (0, 0)


def test_segments_without_a_file_leave_the_counts_unknown(tape):
    (tape / "metadata.json").unlink()
    _record(tape, {2: "ETHUSDT"}, [200.0, 201.0], second=10)
    after = _get(tape)
    assert _names(tape) == {2: "ETHUSDT"}
    assert (after["total_trades"], after["total_book_updates"]) == (0, 0)


# ---- the file while a recording runs ----


def test_the_file_is_there_while_the_recording_runs(tmp_path):
    hook = _hook(tmp_path)
    hook.add_symbol(1, "BTCUSDT")
    runner = _runner(hook)
    runner.start()
    _trades(runner, 1, [100.0, 101.0])
    first = _get(tmp_path)
    assert _names(tmp_path) == {1: "BTCUSDT"}
    assert (first["exchange"], first["recording_end"]) == ("bybit", "")
    assert (first["has_trades"], first["has_book_snapshots"]) == (True, False)
    assert (first["total_trades"], first["total_book_updates"]) == (0, 0)

    _books(runner, 1, 1, second=2)
    assert _get(tmp_path)["has_book_snapshots"]

    hook.add_symbol(2, "ETHUSDT")
    _trades(runner, 2, [200.0], second=3)
    assert _names(tmp_path) == {1: "BTCUSDT", 2: "ETHUSDT"}

    runner.stop()
    last = _get(tmp_path)
    assert (last["total_trades"], last["total_book_updates"]) == (3, 1)
    assert last["recording_end"] >= last["recording_start"] == first["recording_start"]


def test_the_file_of_the_first_recording_while_the_second_runs(tape):
    ended = _get(tape)["recording_end"]
    hook = _hook(tape)
    hook.add_symbol(2, "ETHUSDT")
    runner = _runner(hook)
    runner.start()
    _trades(runner, 2, [200.0], second=10)
    running = _get(tape)
    assert _names(tape) == {1: "BTCUSDT", 2: "ETHUSDT"}
    assert running["recording_end"] == ended
    assert (running["total_trades"], running["total_book_updates"]) == (0, 0)
    runner.stop()
    assert _get(tape)["total_trades"] == 4


def _child(script, *arguments):
    """Run `script` in a process of its own; the helpers of this file are `t`."""
    prelude = (f"import json, os, sys\nsys.path[:0] = [{BUILD_DIR!r}, "
               f"{os.path.dirname(os.path.abspath(__file__))!r}]\n"
               "import lrvx\nimport test_recorder_directory as t\n")
    return subprocess.run([sys.executable, "-c", prelude + script, *map(str, arguments)],
                          capture_output=True, text=True)


def test_a_killed_recording_leaves_a_tape_with_names(tmp_path):
    done = _child("hook = t._hook(sys.argv[1])\n"
                  "hook.add_symbol(1, 'BTCUSDT')\n"
                  "runner = t._runner(hook)\n"
                  "runner.start()\n"
                  "t._trades(runner, 1, [100.0, 101.0, 102.0])\n"
                  "hook.flush()\n"
                  "os._exit(7)\n", tmp_path)
    assert done.returncode == 7, done.stderr
    assert _merged(tmp_path) == {"BTCUSDT": [100.0, 101.0, 102.0]}
    assert _get(tmp_path)["total_trades"] == 0

    # How many trades the killed one left nobody has counted.
    _record(tmp_path, {2: "ETHUSDT"}, [200.0], second=10)
    assert _merged(tmp_path) == {"BTCUSDT": [100.0, 101.0, 102.0], "ETHUSDT": [200.0]}
    assert _get(tmp_path)["total_trades"] == 0


def test_a_writer_without_metadata_writes_no_file(tmp_path):
    writer = lrvx.DataWriter(str(tmp_path))
    writer.write_trade(START, START, 100.0, 1.0, 1, 1, 0)
    assert not (tmp_path / "metadata.json").exists()
    writer.close()
    assert [p.suffix for p in tmp_path.iterdir()] == [".lrvx"]


# ---- stop and start again ----


def test_a_recorder_that_was_never_started_leaves_nothing(tmp_path):
    hook = _hook(tmp_path / "new")
    hook.add_symbol(1, "BTCUSDT")
    hook.flush()
    hook.close()
    del hook
    assert not (tmp_path / "new").exists()


def test_a_recorder_started_again_goes_on(tmp_path):
    hook = _hook(tmp_path)
    hook.add_symbol(1, "BTCUSDT")
    runner = _runner(hook)
    runner.start()
    _trades(runner, 1, [100.0, 101.0])
    _books(runner, 1, 1, second=2)
    hook.add_symbol(2, "ETHUSDT")
    runner.stop()
    first = hook.stats()
    assert (first["trades_written"], first["book_updates_written"]) == (2, 1)
    assert first["segments_created"] == 1 and first["bytes_written"] > 0

    hook.add_symbol(3, "SOLUSDT")
    runner.start()
    _trades(runner, 3, [300.0, 301.0, 302.0], second=10)
    hook.add_symbol(4, "XRPUSDT")
    _trades(runner, 4, [400.0], second=20)
    runner.stop()
    second = hook.stats()
    assert (second["trades_written"], second["book_updates_written"]) == (6, 1)
    assert second["segments_created"] == 2 == len(_segments(tmp_path))
    assert second["bytes_written"] > first["bytes_written"]
    assert second["errors"] == 0

    after = _get(tmp_path)
    assert _names(tmp_path) == {1: "BTCUSDT", 2: "ETHUSDT", 3: "SOLUSDT", 4: "XRPUSDT"}
    assert (after["total_trades"], after["total_book_updates"]) == (6, 1)
    assert after["has_trades"] and after["has_book_snapshots"]
    assert _merged(tmp_path) == {"BTCUSDT": [100.0, 101.0], "ETHUSDT": [],
                                 "SOLUSDT": [300.0, 301.0, 302.0], "XRPUSDT": [400.0]}


def test_a_closed_recorder_goes_on_in_another_runner(tmp_path):
    hook = _hook(tmp_path)
    hook.add_symbol(1, "BTCUSDT")
    for run in range(3):
        runner = _runner(hook)
        runner.start()
        _trades(runner, 1, [100.0 + run], second=run)
        hook.close()
        runner.stop()
    assert hook.stats()["trades_written"] == 3
    assert hook.stats()["segments_created"] == 3
    assert _get(tmp_path)["total_trades"] == 3
    assert _merged(tmp_path) == {"BTCUSDT": [100.0, 101.0, 102.0]}


# ---- events that did not reach the disk ----

# Makes every write past 1000 bytes of a file fail in this process.
_CAP = ("import resource, signal\n"
        "signal.signal(signal.SIGXFSZ, signal.SIG_IGN)\n"
        "resource.setrlimit(resource.RLIMIT_FSIZE,\n"
        "                   (1000, resource.getrlimit(resource.RLIMIT_FSIZE)[1]))\n")

_needs_a_file_size_limit = pytest.mark.skipif(
    sys.platform == "win32", reason="no limit on the size of a file")

_needs_a_closed_directory = pytest.mark.skipif(
    sys.platform == "win32" or os.geteuid() == 0,
    reason="a directory cannot be closed to this user")


@pytest.fixture
def closed(tmp_path):
    """A directory in which no file can be created."""
    directory = tmp_path / "closed"
    directory.mkdir()
    directory.chmod(0o500)
    yield directory
    directory.chmod(0o700)


@_needs_a_file_size_limit
@pytest.mark.parametrize("compression", ["none", "lz4"])
@pytest.mark.parametrize("first", ["flush", "close"])
def test_a_writer_says_that_accepted_trades_were_lost(tmp_path, first, compression):
    done = _child(_CAP + """
writer = lrvx.DataWriter(sys.argv[1], compression=sys.argv[3])
accepted = sum(writer.write_trade(t.START + i, t.START + i, 100.0 + i * i % 97, 1.0 + i * i % 89,
                                  i * 7919, 1, 0) for i in range(150))

def attempt(call):
    try:
        call()
    except lrvx.LrvxError as e:
        return [e.code, str(e)]

calls = [sys.argv[2], "close", "flush", "close"]
print(json.dumps({"accepted": accepted, "path": writer.current_segment_path(),
                  "answers": [attempt(getattr(writer, call)) for call in calls],
                  "trades": writer.stats()["trades_written"]}))
""", tmp_path, first, compression)
    assert done.returncode == 0, done.stderr
    said = json.loads(done.stdout)
    # A C library with a small buffer meets the limit in between and refuses
    # the trade it happens at.
    assert said["accepted"] == said["trades"]
    assert said["accepted"] * 48 > 2 * 1000
    answers = said["answers"]
    if first == "flush" and compression == "lz4" and answers[0] is None:
        # The block that is not full yet is written by close().
        answers = answers[1:]
    for answer in answers:
        assert answer is not None
        assert answer[0] == "E_IO_002"
        assert said["path"] in answer[1] and os.strerror(errno.EFBIG) in answer[1]


@_needs_a_file_size_limit
def test_a_writer_that_lost_trades_is_destroyed_quietly(tmp_path):
    done = _child(_CAP + """
writer = lrvx.DataWriter(sys.argv[1])
for i in range(150):
    writer.write_trade(t.START + i, t.START + i, 100.0, 1.0, i, 1, 0)
del writer
print("alive")
""", tmp_path)
    assert (done.returncode, done.stdout) == (0, "alive\n"), done.stderr


@_needs_a_closed_directory
def test_a_writer_says_that_its_segment_was_not_created(closed):
    writer = lrvx.DataWriter(str(closed))
    assert not writer.write_trade(START, START, 100.0, 1.0, 1, 1, 0)
    for call in (writer.flush, writer.close, writer.close):
        with pytest.raises(lrvx.LrvxError) as caught:
            call()
        assert caught.value.code == "E_IO_002"
        assert str(closed) in str(caught.value)
        assert os.strerror(errno.EACCES) in str(caught.value)
    assert writer.stats()["trades_written"] == 0


def test_a_writer_that_lost_nothing_says_nothing(tmp_path):
    writer = lrvx.DataWriter(str(tmp_path))
    writer.flush()
    for i in range(3):
        assert writer.write_trade(START + i, START + i, 100.0, 1.0, i, 1, 0)
        writer.flush()
    writer.close()
    writer.close()
    writer.flush()
    assert len(lrvx.DataReader(str(tmp_path)).read_trades()) == 3


@_needs_a_file_size_limit
def test_the_recorder_counts_a_loss_that_shows_at_the_end(tmp_path):
    done = _child(_CAP + """
hook = t._hook(sys.argv[1])
hook.add_symbol(1, "BTCUSDT")
runner = t._runner(hook)
runner.start()
t._trades(runner, 1, [100.0] * 150)
runner.stop()
hook.close()
print(json.dumps(hook.stats()))
""", tmp_path)
    assert done.returncode == 0, done.stderr
    assert json.loads(done.stdout)["errors"] >= 1


@_needs_a_closed_directory
def test_the_recorder_counts_refused_events_over_all_runs(closed):
    hook = _hook(closed)
    hook.add_symbol(1, "BTCUSDT")
    runner = _runner(hook)
    runner.start()
    _trades(runner, 1, [100.0] * 4)
    _books(runner, 1, 1, second=4)
    runner.stop()
    hook.close()
    stats = hook.stats()
    assert stats["errors"] >= 5
    assert (stats["trades_written"], stats["book_updates_written"]) == (0, 0)

    closed.chmod(0o700)
    runner.start()
    _trades(runner, 1, [101.0, 102.0], second=10)
    runner.stop()
    again = hook.stats()
    assert again["errors"] == stats["errors"] and again["trades_written"] == 2
    assert _merged(closed) == {"BTCUSDT": [101.0, 102.0]}


# ---- what the merged reader leaves out ----


def test_the_merged_reader_warns_once_for_each_symbol_without_a_name(tmp_path):
    paths = []
    for tape, unnamed in (("a", [2, 3]), ("b", [2])):
        hook = _hook(tmp_path / tape)
        hook.add_symbol(1, f"{tape.upper()}USDT")
        runner = _runner(hook)
        runner.start()
        for symbol in [1, *unnamed]:
            _trades(runner, symbol, [100.0, 101.0])
            _books(runner, symbol, 2, second=2)
        runner.stop()
        paths.append(str(tmp_path / tape))
    lines = []
    lrvx.set_log_callback(lambda level, text: lines.append((level, text)))
    try:
        reader = lrvx.MergedTapeReader(paths)
        for _ in range(2):
            assert len(reader.read_trades()) == 4
            assert len(reader.read_books()[0]) == 4
            reader.stream_events(on_trade=lambda *_a: True, on_book=lambda *_a: True)
    finally:
        lrvx.set_log_callback(None)
    warnings = [text for level, text in lines if level == 1]
    assert len(warnings) == 3 == len(set(warnings)), lines


def test_the_merged_reader_says_nothing_of_a_tape_that_names_all(tape):
    lines = []
    lrvx.set_log_callback(lambda level, text: lines.append((level, text)))
    try:
        reader = lrvx.MergedTapeReader([str(tape)])
        assert len(reader.read_trades()) == 3 and len(reader.read_books()[0]) == 1
    finally:
        lrvx.set_log_callback(None)
    assert [line for line in lines if line[0] >= 1] == []
