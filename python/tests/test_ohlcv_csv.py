"""Feed the same files to every CSV reader in Python; tests/test_capi_contract.cpp
feeds them to the C API. No live data or network access needed.
"""

from pathlib import Path

import pytest

import lrvx

ROOT = Path(__file__).resolve().parents[2]
TABLE = ROOT / "tests/fixtures/ohlcv_rows.txt"
CLOSE_ERRORS = {"columns", "timestamp", "close"}
CLOSES = [100, 101, 102, 103]


@pytest.fixture(scope="module")
def files(tmp_path_factory):
    directory = tmp_path_factory.mktemp("ohlcv")
    cases = []
    for i, line in enumerate(TABLE.read_text().splitlines()):
        if not line or line.startswith("#"):
            continue
        expected, row = line.split("|", 1)
        path = directory / f"bars-{i}.csv"
        header = "timestamp,open,high,low,close" + ("" if expected == "five" else ",volume")
        eol = "\r\n" if expected == "ok" else "\n"
        # Keep every test row at line 5, even for the five-column header.
        # Extra columns are allowed. The C API also checks an all-five file.
        path.write_bytes((eol.join([
            header, "1700000000,100,101,99,100,5", "",
            "1700000060,101,102,100,101,5", row,
            "1700000180,103,104,102,103,5",
        ]) + eol).encode())
        error = "columns" if expected == "five" else expected
        cases.append((str(path), error, expected in CLOSE_ERRORS))
    # The header is physical line 1 even if it is blank.
    source = Path(cases[0][0]).read_bytes().split(b"\n", 1)[1]
    path = directory / "blank-first-line.csv"
    path.write_bytes(b"\n" + source.replace(b"1700000000,", b"1700000000.0,", 1))
    cases.append((str(path), "ok", False))
    return cases


class Prices(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        self.seen.append(trade.price)


@pytest.mark.parametrize("note", ["ж".encode() * 60, b"\xff", b"\x00\t"])
def test_csv_error_excerpt_is_printable_ascii(tmp_path, note):
    path = tmp_path / "bad.csv"
    row = b"1700000060,101,102,100,5," + note
    path.write_bytes(b"timestamp,open,high,low,close,volume\n" + row + b"\n")
    with pytest.raises(lrvx.LrvxError) as exc:
        lrvx.Engine().load_csv(str(path), "BTCUSDT")
    message = str(exc.value)
    assert str(path) in message and "line 2" in message
    assert "got '1700000060,101,102,100,5,?" in message
    excerpt = message.split("got '", 1)[1].split("'", 1)[0]
    assert len(excerpt) == min(len(row), 120)
    assert excerpt.isascii() and excerpt.isprintable()


def test_csv_only_skips_the_first_physical_line(tmp_path):
    path = tmp_path / "blank.csv"
    path.write_bytes(b"\ntimestamp,open,high,low,close,volume\n1700000000,100,101,99,100,5\n")
    with pytest.raises(lrvx.LrvxError, match="line 2.*timestamp"):
        lrvx.Engine().load_csv(str(path), "BTCUSDT")


def test_csv_zero_fraction_preserves_nanoseconds(tmp_path):
    path = tmp_path / "nanos.csv"
    path.write_bytes(b"timestamp,open,high,low,close,volume\n"
                     b"1700000000000000001.0,100,101,99,100,5\n")
    engine = lrvx.Engine()
    engine.load_csv(str(path), "BTCUSDT")
    assert engine.ts("BTCUSDT").tolist() == [1_700_000_000_000_000_001]


@pytest.mark.parametrize("raw, ns", [
    ("1700000000", 1_700_000_000_000_000_000),
    ("1000000000000", 10**18),
    ("1700000000123", 1_700_000_000_123_000_000),
    ("1000000000000000", 10**18),
    ("1700000000123456", 1_700_000_000_123_456_000),
    ("1000000000000000000", 10**18),
    ("1700000000123456789", 1_700_000_000_123_456_789),
])
def test_csv_timestamp_unit_follows_the_magnitude(tmp_path, raw, ns):
    path = tmp_path / "unit.csv"
    path.write_text(f"timestamp,open,high,low,close,volume\n{raw},100,101,99,100,5\n")
    engine = lrvx.Engine()
    engine.load_csv(str(path), "BTCUSDT")
    assert engine.ts("BTCUSDT").tolist() == [ns]


@pytest.mark.parametrize("reader", ["engine", "runner", "walk_forward"])
def test_csv_input(files, reader):
    for path, error, close_error in files:
        seen = []
        registry = lrvx.SymbolRegistry()
        symbol = registry.add_symbol("exchange", "BTCUSDT", 0.01)

        def strategy(_fold=0):
            instance = Prices([symbol])
            instance.seen = seen
            return instance

        if reader == "engine":
            engine = lrvx.Engine()
            load = engine.load_csv
        elif reader == "runner":
            runner = lrvx.BacktestRunner(registry)
            runner.set_strategy(strategy())
            load = runner.run_csv
        else:
            walk = lrvx.WalkForwardRunner(registry, mode="sliding", train_size=2, test_size=2)
            walk.set_strategy_factory(strategy)
            load = walk.run_csv

        bad_row = error != "ok" if reader == "engine" else close_error
        if bad_row:
            with pytest.raises(lrvx.LrvxError) as exc:
                load(path, "BTCUSDT")
            assert all(word in str(exc.value) for word in (path, "line 5", error)), str(exc.value)
            assert not seen
        else:
            load(path, "BTCUSDT")
            if reader == "engine":
                assert engine.close("BTCUSDT").tolist() == CLOSES
            elif reader == "runner":
                assert seen == CLOSES
            else:
                assert seen[-2:] == CLOSES[-2:]


def test_csv_bar_worker(files, tmp_path, monkeypatch):
    monkeypatch.syspath_prepend(str(ROOT / "mcp"))
    from lrvx_mcp.tools._runtime_worker import _run_bars_from_csv

    class Capture:
        def run_bars(self, starts, ends, opens, highs, lows, closes, volumes, symbol):
            assert starts.tolist() == [1700000000, 1700000060, 1700000120, 1700000180]
            assert ends.tolist() == [s + 60 for s in starts]
            assert opens.tolist() == CLOSES
            assert highs.tolist() == [101, 102, 103, 104]
            assert lows.tolist() == [99, 100, 101, 102]
            assert closes.tolist() == CLOSES
            assert volumes[2] in (0, 5)

    # This reader also takes a file without a header.
    headerless = tmp_path / "headerless.csv"
    headerless.write_bytes(b"\n" + Path(files[0][0]).read_bytes().split(b"\n", 1)[1])

    for path, error, _ in [*files, (str(headerless), "ok", False)]:
        if error == "ok":
            _run_bars_from_csv(Capture(), path, "BTCUSDT")
        else:
            with pytest.raises(ValueError) as exc:
                _run_bars_from_csv(Capture(), path, "BTCUSDT")
            assert all(word in str(exc.value) for word in (path, "line 5", error))
