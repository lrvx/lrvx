"""Feed the same files to the CSV bindings built by CI and to the C API
in tests/test_capi_contract.cpp. No live data or network access needed.
"""

import json
import os
import shutil
import subprocess
import sys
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
    # The readers that skip a header skip physical line 1 even if it is
    # blank. Those that detect it must recognize the first decimal as data.
    source = Path(cases[0][0]).read_bytes().split(b"\n", 1)[1]
    path = directory / "blank-first-line.csv"
    path.write_bytes(b"\n" + source.replace(b"1700000000,", b"1700000000.0,", 1))
    cases.append((str(path), "ok", False))
    return cases


@pytest.fixture(scope="module")
def optional_header_files(files, tmp_path_factory):
    directory = tmp_path_factory.mktemp("without_header")
    source = Path(files[0][0]).read_bytes().split(b"\n", 1)[1]
    path = directory / "headerless.csv"
    path.write_bytes(b"\n" + source)
    return [*files, (str(path), "ok", False)]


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


def test_csv_bar_worker(optional_header_files, monkeypatch):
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

    for path, error, _ in optional_header_files:
        if error == "ok":
            _run_bars_from_csv(Capture(), path, "BTCUSDT")
        else:
            with pytest.raises(ValueError) as exc:
                _run_bars_from_csv(Capture(), path, "BTCUSDT")
            assert all(word in str(exc.value) for word in (path, "line 5", error))


@pytest.mark.parametrize("reader", ["node", "quickjs"])
def test_csv_javascript(files, optional_header_files, reader, tmp_path):
    if reader == "node":
        if not shutil.which("node") or not (ROOT / "node/build/Release/lrvx_node.node").exists():
            pytest.skip("Node addon not built")
        command = "node"
        setup = """
            const lrvx = require(process.cwd() + '/node');
            function load(path) {
                const engine = new lrvx.Engine(1000, 0);
                engine.loadCsv(path, 'BTCUSDT');
                return Array.from(engine.close('BTCUSDT'));
            }
        """
    else:
        command = ROOT / "build/src/quickjs/lrvx_js_runner"
        if not command.exists():
            pytest.skip("QuickJS runner not built")
        files = optional_header_files
        setup = """
            function load(path) {
                const bars = lrvx.loadCsv(path);
                if (bars[2].ts !== 1700000120000000000n) throw Error('wrong timestamp');
                return bars.map(b => b.close);
            }
        """
    script = tmp_path / "check.js"
    script.write_text(setup + "\nconst cases = " + json.dumps(files) + ";\n" + """
        for (const [path, error] of cases) {
            let message = '', closes;
            try { closes = load(path); } catch (e) { message = String(e); }
            if (error === 'ok') {
                if (String(closes) !== '100,101,102,103') throw Error(path + ': ' + message);
            } else if (![path, 'line 5', error].every(s => message.includes(s))) {
                throw Error(path + ' expected ' + error + ', got ' + message);
            }
        }
    """)
    subprocess.run([command, script], cwd=ROOT, check=True, timeout=30)


def test_csv_codon(optional_header_files, tmp_path):
    capi = ROOT / "build/src/capi"
    compiler = shutil.which("codon")
    if not compiler or not any(capi.glob("liblrvx_capi.*")):
        pytest.skip("needs Codon and the C API")
    binary = tmp_path / "csv_test"
    env = dict(os.environ, CODON_PATH=str(ROOT / "codon"), LIBRARY_PATH=str(capi))
    subprocess.run([compiler, "build", "-o", binary, "-l", "lrvx_capi",
                    ROOT / "codon/tests/ohlcv_csv.codon"], env=env, check=True, timeout=120)
    libdir = Path(compiler).resolve().parents[1] / "lib/codon"
    key = "DYLD_LIBRARY_PATH" if sys.platform == "darwin" else "LD_LIBRARY_PATH"
    env[key] = os.pathsep.join(filter(None, [str(capi), str(libdir), env.get(key)]))
    cases = [arg for path, error, _ in optional_header_files for arg in (path, error)]
    subprocess.run([binary, *cases], env=env, check=True, timeout=30)
