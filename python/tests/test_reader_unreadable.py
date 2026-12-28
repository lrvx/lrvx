"""A tape directory that does not exist, and segment files nobody can read.

``lrvx.DataReader`` raises ``FileNotFoundError`` for a missing directory and
counts the segment files it had to leave out in
``stats()["segments_unreadable"]``. ``BacktestRunner.run_tape`` raises when no
segment of the directory can be read.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_reader_unreadable.py
"""
from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import lrvx  # noqa: E402

_MS = 1_000_000
_BASE = 1_700_000_000 * 1_000_000_000


def _segment(tape_dir: Path, first_ns: int) -> None:
    w = lrvx.DataWriter(str(tape_dir), max_segment_mb=64)
    try:
        for i in range(100):
            ts = first_ns + i * _MS
            w.write_trade(exchange_ts_ns=ts, recv_ts_ns=ts, price=100.0 + i, qty=1.0,
                          trade_id=i, symbol_id=1, side=0)
    finally:
        w.close()


def _damage_header(segment: Path) -> None:
    with open(segment, "r+b") as f:
        f.write(b"XXXX")


class UnreadableTapeTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _three_segments(self) -> list[Path]:
        for s in range(3):
            _segment(self.dir, _BASE + s * 1000 * _MS)
        segments = sorted(self.dir.glob("*.lrvx"))
        self.assertEqual(len(segments), 3)
        return segments

    def _read(self) -> tuple[int, dict]:
        reader = lrvx.DataReader(str(self.dir))
        return len(reader.read_trades()), reader.stats()

    def _run_tape(self) -> dict:
        registry = lrvx.SymbolRegistry()
        symbol = registry.add_symbol("test", "BTCUSDT", 0.01)
        runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
        runner.set_strategy(lrvx.Strategy([symbol]))
        return runner.run_tape(str(self.dir))

    def test_missing_directory(self) -> None:
        missing = self.dir / "no_such_tape"
        with self.assertRaises(FileNotFoundError) as caught:
            lrvx.DataReader(str(missing))
        self.assertEqual(caught.exception.filename, str(missing))
        self.assertIn(str(missing), str(caught.exception))
        self.assertEqual(lrvx.inspect(str(missing))["segment_count"], 0)

    def test_empty_directory(self) -> None:
        trades, stats = self._read()
        self.assertEqual((trades, stats["segments_unreadable"]), (0, 0))
        with self.assertRaisesRegex(RuntimeError, "no readable segment"):
            self._run_tape()

    def test_segment_of_no_bytes(self) -> None:
        (self.dir / "empty.lrvx").touch()
        trades, stats = self._read()
        self.assertEqual((trades, stats["segments_unreadable"]), (0, 1))
        with self.assertRaisesRegex(RuntimeError, "no readable segment"):
            self._run_tape()

    def test_one_damaged_header_of_three(self) -> None:
        _damage_header(self._three_segments()[1])
        trades, stats = self._read()
        self.assertEqual(trades, 200)
        self.assertEqual(stats["segments_unreadable"], 1)
        self.assertEqual(stats["files_read"], 2)
        self._run_tape()

    def test_only_damaged_headers(self) -> None:
        for segment in self._three_segments():
            _damage_header(segment)
        trades, stats = self._read()
        self.assertEqual((trades, stats["segments_unreadable"]), (0, 3))
        with self.assertRaisesRegex(RuntimeError, "no readable segment"):
            self._run_tape()


if __name__ == "__main__":
    unittest.main()
