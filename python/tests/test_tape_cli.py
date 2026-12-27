"""Tests for the ``lrvx tape`` CLI subcommands.

Covers the recorder hook ↔ DataWriter wiring, replay round-trip, and
the inspect command. The recorder is exercised end-to-end without
ccxt — we feed synthetic trades through a Runner with the recorder
attached, then verify the resulting ``.lrvx`` directory is
readable via DataReader and contains the same trades in order.

The CLI itself (`lrvx tape record`, `lrvx tape replay`,
`lrvx tape inspect`) is tested at the argparse level — wiring
exists, argument parsing works, error paths fire cleanly.
"""
from __future__ import annotations

import io
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

from lrvx import cli, tape  # noqa: E402


# ── Recorder hook end-to-end ───────────────────────────────────────


class RecorderRoundTripTests(unittest.TestCase):
    """Pump trades through a Runner with the tape recorder attached;
    confirm the on-disk format reads back identical."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="lrvx-tape-rec-"))

    def tearDown(self) -> None:
        import shutil
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_recorder_writes_trades_then_reader_reads_them_back(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = registry.add_symbol("test", "BTCUSDT", tick_size=0.01)

        recorder = tape.make_recorder_hook(self.tmp, max_segment_mb=64)
        runner = lrvx.Runner(registry, on_signal=lambda _sig: None)
        runner.set_market_data_recorder(recorder)
        runner.start()

        # Three synthetic trades with monotonically increasing timestamps.
        synthetic = [
            (101.50, 0.5, True, 1_000_000_000),
            (101.55, 0.3, False, 1_500_000_000),
            (101.60, 1.2, True, 2_000_000_000),
        ]
        for price, qty, is_buy, ts_ns in synthetic:
            runner.on_trade(sym, price, qty, is_buy, ts_ns)

        runner.stop()
        recorder.close()

        stats = tape.inspect_tape(self.tmp)
        self.assertEqual(stats.trade_count, 3)
        self.assertEqual(stats.first_ts_ns, 1_000_000_000)
        self.assertEqual(stats.last_ts_ns, 2_000_000_000)

        # Replay round-trip reproduces the exact trades.
        seen = []
        n = tape.replay_tape(self.tmp, on_trade=lambda ts, s, p, q, side: seen.append((p, q, side, ts)))
        self.assertEqual(n, 3)
        self.assertEqual([t[0] for t in seen], [101.50, 101.55, 101.60])
        self.assertEqual([t[3] for t in seen],
                          [1_000_000_000, 1_500_000_000, 2_000_000_000])
        # side: 0=buy, 1=sell — matches our (True, False, True) input.
        self.assertEqual([t[2] for t in seen], [0, 1, 0])

    def test_recorder_writes_book_updates(self) -> None:
        # BinaryLogRecorderHook captures both trades AND books — events
        # stay in C++ on the hot path via BinaryLogWriter::writeBook.
        registry = lrvx.SymbolRegistry()
        sym = registry.add_symbol("test", "BTCUSDT", tick_size=0.01)
        out_dir = self.tmp / "book_capture"
        recorder = tape.make_recorder_hook(out_dir)
        runner = lrvx.Runner(registry, on_signal=lambda _sig: None)
        runner.set_market_data_recorder(recorder)
        runner.start()
        runner.on_book_snapshot(sym, [100.0], [1.0], [101.0], [1.0], 1_000_000)
        runner.stop()
        recorder.close()

        stats = recorder.stats()
        self.assertEqual(stats["book_updates_written"], 1)
        self.assertEqual(stats["trades_written"], 0)

        reader = lrvx.DataReader(str(out_dir))
        headers, levels = reader.read_book_updates()
        self.assertEqual(headers.size, 1)
        self.assertEqual(int(headers[0]["bid_count"]), 1)
        self.assertEqual(int(headers[0]["ask_count"]), 1)
        self.assertEqual(levels.size, 2)

    def test_inspect_on_empty_directory(self) -> None:
        empty_dir = self.tmp / "empty"
        empty_dir.mkdir()
        # Need at least an empty DataWriter so DataReader doesn't blow up.
        w = lrvx.DataWriter(str(empty_dir))
        w.close()
        stats = tape.inspect_tape(empty_dir)
        self.assertEqual(stats.trade_count, 0)


class LegacySegmentExtensionTests(unittest.TestCase):
    """A tape directory holding `.floxlog` segments next to `.lrvx`
    ones is one tape."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="lrvx-tape-legacy-"))

    def tearDown(self) -> None:
        import shutil
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _write_segment(self, first_ts_ns: int, count: int) -> Path:
        writer = lrvx.DataWriter(str(self.tmp))
        for i in range(count):
            ts = first_ts_ns + i * 1_000_000
            writer.write_trade(ts, ts, 100.0 + i, 1.0, i, 1, 0)
        path = Path(writer.current_segment_path())
        writer.close()
        return path

    def test_mixed_extensions_read_completely(self) -> None:
        legacy = self._write_segment(1_000_000_000, 5)
        legacy.rename(legacy.with_suffix(".floxlog"))
        self._write_segment(2_000_000_000, 7)
        suffixes = sorted(p.suffix for p in self.tmp.iterdir()
                          if p.suffix in (".floxlog", ".lrvx"))
        self.assertEqual(suffixes, [".floxlog", ".lrvx"])

        self.assertEqual(lrvx.DataReader(str(self.tmp)).count(), 12)
        self.assertEqual(tape.inspect_tape(self.tmp).trade_count, 12)
        seen: list[int] = []
        n = tape.replay_tape(
            self.tmp, on_trade=lambda ts, s, p, q, side: seen.append(ts))
        self.assertEqual(n, 12)
        self.assertEqual(seen, sorted(seen))
        self.assertEqual(seen[0], 1_000_000_000)


# ── CLI surface ────────────────────────────────────────────────────


class CliTapeTests(unittest.TestCase):
    """Argparse + command dispatch checks; no live ccxt or async run."""

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="lrvx-tape-cli-"))

    def tearDown(self) -> None:
        import shutil
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_parser_registers_tape_subcommand(self) -> None:
        # Smoke-test: argparse builds, `lrvx tape --help` includes the
        # three subcommands.
        parser = cli._build_parser()
        out = io.StringIO()
        with redirect_stdout(out), self.assertRaises(SystemExit):
            parser.parse_args(["tape", "--help"])
        text = out.getvalue()
        self.assertIn("record", text)
        self.assertIn("replay", text)
        self.assertIn("inspect", text)

    def test_inspect_missing_path_errors(self) -> None:
        err = io.StringIO()
        with redirect_stderr(err):
            rc = cli.main(["tape", "inspect", str(self.tmp / "nope")])
        self.assertNotEqual(rc, 0)
        self.assertIn("path not found", err.getvalue())

    def test_diff_missing_path_errors(self) -> None:
        missing = self.tmp / "nope"
        for left, right in ((missing, self.tmp), (self.tmp, missing)):
            with self.subTest(left=left, right=right):
                err = io.StringIO()
                with redirect_stderr(err):
                    rc = cli.main(["tape", "diff", str(left), str(right)])
                self.assertEqual(rc, 2)
                self.assertIn(f"path not found: {missing}", err.getvalue())

    def test_existing_file_is_not_a_tape_directory(self) -> None:
        path = self.tmp.resolve() / "file"
        path.touch()
        for args, expected_rc in (
            (["inspect", str(path)], 1),
            (["diff", str(self.tmp), str(path)], 2),
        ):
            with self.subTest(command=args[0]):
                err = io.StringIO()
                with redirect_stderr(err):
                    rc = cli.main(["tape", *args])
                self.assertEqual(rc, expected_rc)
                self.assertIn(f"path is not a directory: {path}", err.getvalue())

    def test_replay_limit_keeps_the_real_total(self) -> None:
        writer = lrvx.DataWriter(str(self.tmp))
        for i in range(10):
            ts = 1_700_000_000_000_000_000 + i
            writer.write_trade(ts, ts, 100.0, 1.0, i + 1, 1, 0)
        writer.close()

        for limit, dispatched in ((None, 10), (0, 0), (3, 3), (10, 10), (100, 10)):
            with self.subTest(limit=limit):
                args = ["tape", "replay", str(self.tmp)]
                if limit is not None:
                    args += ["--limit", str(limit)]
                out = io.StringIO()
                with redirect_stdout(out):
                    rc = cli.main(args)
                self.assertEqual(rc, 0)
                self.assertIn(f"dispatched {dispatched} trade(s)", out.getvalue())
                self.assertIn("contains 10 total", out.getvalue())

    def test_replay_refuses_a_negative_limit(self) -> None:
        err = io.StringIO()
        with redirect_stderr(err):
            rc = cli.main(["tape", "replay", str(self.tmp), "--limit", "-1"])
        self.assertEqual(rc, 2)
        self.assertIn("--limit must not be negative", err.getvalue())

    def test_replay_missing_path_errors(self) -> None:
        err = io.StringIO()
        with redirect_stderr(err):
            rc = cli.main(["tape", "replay", str(self.tmp / "nope")])
        self.assertNotEqual(rc, 0)
        self.assertIn("path not found", err.getvalue())

    def test_inspect_round_trip_via_cli(self) -> None:
        # Build a tape via the recorder hook, then inspect via CLI.
        registry = lrvx.SymbolRegistry()
        sym = registry.add_symbol("test", "BTC", tick_size=0.01)
        rec = tape.make_recorder_hook(self.tmp)
        r = lrvx.Runner(registry, on_signal=lambda _s: None)
        r.set_market_data_recorder(rec)
        r.start()
        r.on_trade(sym, 100.0, 1.0, True, 1_000_000)
        r.on_trade(sym, 101.0, 2.0, False, 2_000_000)
        r.stop()
        rec.close()

        out = io.StringIO()
        with redirect_stdout(out):
            rc = cli.main(["tape", "inspect", str(self.tmp)])
        self.assertEqual(rc, 0)
        text = out.getvalue()
        self.assertIn("trades       : 2", text)
        self.assertIn("symbols", text)

    def test_duration_parser(self) -> None:
        self.assertEqual(cli._parse_duration("60s"), 60.0)
        self.assertEqual(cli._parse_duration("5m"), 300.0)
        self.assertEqual(cli._parse_duration("1h"), 3600.0)
        self.assertEqual(cli._parse_duration("2d"), 172800.0)
        self.assertEqual(cli._parse_duration("90"), 90.0)
        with self.assertRaises(ValueError):
            cli._parse_duration("")

    def test_normalize_ccxt_symbol(self) -> None:
        self.assertEqual(cli._normalize_ccxt_symbol("BTC/USDT"), "BTC/USDT")
        self.assertEqual(cli._normalize_ccxt_symbol("BTCUSDT"), "BTC/USDT")
        self.assertEqual(cli._normalize_ccxt_symbol("ETHUSDC"), "ETH/USDC")
        self.assertEqual(cli._normalize_ccxt_symbol("SOLBTC"), "SOL/BTC")
        # Unknown quote → pass through unchanged so the user can fix.
        self.assertEqual(cli._normalize_ccxt_symbol("FOOBAR"), "FOOBAR")

    def test_parse_venue_single_symbol(self) -> None:
        self.assertEqual(
            cli._parse_venue_arg("bybit:BTC/USDT:USDT"),
            ("bybit", ["BTC/USDT:USDT"]),
        )

    def test_parse_venue_multi_symbol(self) -> None:
        self.assertEqual(
            cli._parse_venue_arg("bitget:BTC/USDT:USDT,ETH/USDT:USDT"),
            ("bitget", ["BTC/USDT:USDT", "ETH/USDT:USDT"]),
        )

    def test_parse_venue_trims_whitespace(self) -> None:
        self.assertEqual(
            cli._parse_venue_arg("  binance : BTC/USDT , ETH/USDT  "),
            ("binance", ["BTC/USDT", "ETH/USDT"]),
        )

    def test_parse_venue_rejects_missing_colon(self) -> None:
        with self.assertRaises(ValueError):
            cli._parse_venue_arg("bybit")

    def test_parse_venue_rejects_missing_exchange(self) -> None:
        with self.assertRaises(ValueError):
            cli._parse_venue_arg(":BTC/USDT")

    def test_parse_venue_rejects_no_symbols(self) -> None:
        with self.assertRaises(ValueError):
            cli._parse_venue_arg("bybit:")
        with self.assertRaises(ValueError):
            cli._parse_venue_arg("bybit:,,,")


if __name__ == "__main__":
    unittest.main()
