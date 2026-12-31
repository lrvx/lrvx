"""``DataWriter.write_book(update_type=...)`` and ``write_books`` byte spaces.

``DataReader.read_book_updates`` returns the record byte in ``event_type``
(0 snapshot, 1 delta, 2 top). ``write_book``'s ``update_type`` and
``write_books``'s ``event_type`` take the same byte, so a read and a write
keep every row's type.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_write_book_types.py
"""
from __future__ import annotations

import json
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

import numpy as np  # noqa: E402

import lrvx  # noqa: E402
from lrvx import cli  # noqa: E402

_LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])
_BASE = 1_700_000_000_000_000_000


def _level(price: float, qty: float = 1.0):
    return np.array([(int(round(price * 1e8)), int(round(qty * 1e8)), 0)], dtype=_LEVEL)


def _writer(path: Path) -> lrvx.DataWriter:
    path.mkdir(parents=True, exist_ok=True)
    return lrvx.DataWriter(str(path), max_segment_mb=4, exchange_id=0, compression="none")


def _types(path: Path) -> list[int]:
    headers, _ = lrvx.DataReader(str(path)).read_book_updates()
    return [int(t) for t in headers["event_type"]]


class WriteBookUpdateType(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="lrvx-wbt-")
        self.root = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def _write_mixed(self, path: Path) -> None:
        w = _writer(path)
        try:
            for i, kind in enumerate((0, 2, 2, 1)):
                ts = _BASE + i
                self.assertTrue(w.write_book(exchange_ts_ns=ts, recv_ts_ns=ts, seq=i, symbol_id=7,
                                             bids=_level(100.0 - i), asks=_level(101.0 + i, 2.0),
                                             update_type=kind))
        finally:
            w.close()

    def test_update_type_writes_each_kind(self):
        self._write_mixed(self.root / "t")
        self.assertEqual(_types(self.root / "t"), [0, 2, 2, 1])

    def test_is_snapshot_still_works(self):
        w = _writer(self.root / "t")
        try:
            w.write_book(_BASE, _BASE, 0, 7, True, _level(99.0), _level(101.0))
            w.write_book(_BASE + 1, _BASE + 1, 1, 7, False, _level(99.5), _level(100.5))
        finally:
            w.close()
        self.assertEqual(_types(self.root / "t"), [0, 1])

    def test_bad_update_type_raises(self):
        w = _writer(self.root / "t")
        try:
            with self.assertRaises(ValueError):
                w.write_book(_BASE, _BASE, 0, 7, bids=_level(99.0), asks=None, update_type=3)
            with self.assertRaises(ValueError):
                w.write_book(_BASE, _BASE, 0, 7, is_snapshot=True, bids=_level(99.0),
                             asks=None, update_type=2)
        finally:
            w.close()

    def test_write_books_round_trips_the_record_byte(self):
        self._write_mixed(self.root / "src")
        headers, levels = lrvx.DataReader(str(self.root / "src")).read_book_updates()
        w = _writer(self.root / "dst")
        try:
            self.assertEqual(w.write_books(headers, levels), 4)
        finally:
            w.close()
        copied, copied_levels = lrvx.DataReader(str(self.root / "dst")).read_book_updates()
        self.assertEqual([int(t) for t in copied["event_type"]], [0, 2, 2, 1])
        np.testing.assert_array_equal(copied_levels["price_raw"], levels["price_raw"])
        np.testing.assert_array_equal(copied_levels["qty_raw"], levels["qty_raw"])

    def test_write_books_rejects_a_frame_type_and_writes_nothing(self):
        self._write_mixed(self.root / "src")
        headers, levels = lrvx.DataReader(str(self.root / "src")).read_book_updates()
        headers = headers.copy()
        headers["event_type"][-1] = 3
        w = _writer(self.root / "dst")
        try:
            with self.assertRaises(ValueError):
                w.write_books(headers, levels)
        finally:
            w.close()
        self.assertEqual(_types(self.root / "dst"), [])

    def _refused(self, name: str, headers, levels, message: str) -> None:
        w = _writer(self.root / name)
        try:
            with self.assertRaisesRegex(ValueError, message):
                w.write_books(headers, levels)
        finally:
            w.close()
        self.assertEqual(list((self.root / name).glob("*.lrvx")), [])

    def test_write_books_refuses_levels_out_of_range_and_writes_nothing(self):
        """The bad row is the last one, after three that could be written.

        No subtests: without the check the first cases are read from beyond the
        array, and the large offsets end the process.
        """
        self._write_mixed(self.root / "src")
        headers, levels = lrvx.DataReader(str(self.root / "src")).read_book_updates()
        self.assertEqual(len(levels), 8)
        self.assertEqual(int(headers["level_offset"][-1]), 6)
        for field, value, end in (("level_offset", 7, 9), ("bid_count", 2, 9),
                                  ("ask_count", 65535, 6 + 1 + 65535),
                                  ("level_offset", 2**31 - 1, 2**31 + 1),
                                  ("level_offset", 2**31, 2**31 + 2),
                                  ("level_offset", 2**32 - 1, 2**32 + 1)):
            bad = headers.copy()
            bad[field][-1] = value
            self._refused(f"{field}-{value}", bad, levels,
                          rf"headers\[3\] takes its levels up to {end}, and levels has 8")
        self._refused("short", headers, levels[:-1], r"up to 8, and levels has 7")
        self._refused("none", headers, levels[:0], r"headers\[0\] .* levels has 0")


class LevelArraysAreChecked(unittest.TestCase):
    """numpy fills every field of a record from one plain value, so (n, 2) prices and
    quantities used to be written as 2n levels of raw prices. They are refused now."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="lrvx-wbt-")
        self.path = Path(self._tmp.name) / "t"
        self.writer = _writer(self.path)

    def tearDown(self):
        self.writer.close()
        self._tmp.cleanup()

    def _book(self, bids, asks=None):
        return self.writer.write_book(_BASE, _BASE, 0, 7, True, bids, asks)

    def _levels(self):
        self.writer.close()
        headers, levels = lrvx.DataReader(str(self.path)).read_book_updates()
        return ([(int(h["bid_count"]), int(h["ask_count"])) for h in headers],
                [(int(v["price_raw"]), int(v["qty_raw"])) for v in levels])

    def test_arrays_without_the_fields_are_refused_and_write_nothing(self):
        swapped = np.array([(1, 2, 0)], dtype=[("qty_raw", "i8"), ("price_raw", "i8"),
                                               ("side", "u1")])
        two_fields = np.array([(1, 2)], dtype=[("price_raw", "i8"), ("qty_raw", "i8")])
        wrong = {
            "float pairs": np.array([[100.0, 1.0], [99.0, 2.0]]),
            "int pairs": np.array([[100, 1], [99, 2]], dtype=np.int64),
            "prices": np.array([100.0, 99.0]),
            "other order": swapped,
            "two fields": two_fields,
            "list of pairs": [(100.0, 1.0), (99.0, 2.0)],
            "list of lists": [[100, 1, 0]],
            "list of numbers": [100, 99],
            "tuple of two": (100, 1),
            "tuple of tuples": ((100, 1, 0), (99, 2, 0), (98, 3, 0)),
            "text": [("price", 1, 0)],
            "number": 100.0,
        }
        for name, levels in wrong.items():
            for side in ("bids", "asks"):
                with self.subTest(levels=name, side=side):
                    args = {"bids": _level(99.0), "asks": _level(101.0), side: levels}
                    with self.assertRaises(TypeError) as caught:
                        self._book(**args)
                    message = str(caught.exception)
                    self.assertIn(f"write_book: {side} is ", message)
                    self.assertIn("('price_raw', 'qty_raw', 'side')", message)
        with self.assertRaisesRegex(TypeError, "array of dtype float64"):
            self._book(wrong["prices"])
        self.assertEqual(self._levels(), ([], []))

    def test_what_worked_before_still_does(self):
        packed = [("price_raw", "i8"), ("qty_raw", "i8"), ("side", "u1")]
        raw = [(100, 1, 0), (99, 2, 0)]
        pairs = [(100, 1), (99, 2)]
        both = np.array(raw, dtype=packed)
        good = {
            "packed": both,
            "padded": both.astype(np.dtype(packed, align=True)),
            "int32": both.astype([("price_raw", "i4"), ("qty_raw", "i4"), ("side", "u1")]),
            "strided": np.array([raw[0], (0, 0, 0), raw[1]], dtype=packed)[::2],
            "list of tuples": raw,
            "list of records": list(both),
        }
        for i, (name, levels) in enumerate(good.items()):
            with self.subTest(levels=name):
                self.assertTrue(self.writer.write_book(_BASE + i, _BASE + i, i, 7, True, levels,
                                                       None))
        n = len(good)
        self.assertTrue(self.writer.write_book(_BASE + n, _BASE + n, n, 7, True, raw[0], both[1]))
        counts, levels = self._levels()
        self.assertEqual(counts, [(2, 0)] * n + [(1, 1)])
        self.assertEqual(levels, pairs * (n + 1))

    def test_no_levels(self):
        for empty in (None, [], (), np.array([]), np.empty((0, 2)), np.empty(0, dtype=_LEVEL)):
            self.assertTrue(self._book(_level(99.0), empty))
        self.assertEqual(self._levels()[0], [(1, 0)] * 6)

    def test_write_books_checks_headers_and_levels(self):
        self._book(_level(99.0), _level(101.0))
        self.writer.flush()
        self.writer.close()
        headers, levels = lrvx.DataReader(str(self.path)).read_book_updates()
        out = self.path.parent / "out"
        writer = _writer(out)
        try:
            plain = np.column_stack([levels["price_raw"], levels["qty_raw"]])
            with self.assertRaisesRegex(TypeError, "write_books: levels is an array of dtype int64"):
                writer.write_books(headers, plain)
            with self.assertRaisesRegex(TypeError, "write_books: headers is an array of dtype"):
                writer.write_books(levels, levels)
            with self.assertRaisesRegex(TypeError, "'level_offset', 'event_type'"):
                writer.write_books(np.zeros(3, dtype=np.int64), levels)
            self.assertEqual(writer.write_books(headers[:0], levels[:0]), 0)
        finally:
            writer.close()
        self.assertEqual(_types(out), [])


class MergedViewKeepsTops(unittest.TestCase):
    def test_materialized_merge_writes_tops(self):
        with tempfile.TemporaryDirectory(prefix="lrvx-wbt-") as d:
            src = Path(d) / "src"
            registry = lrvx.SymbolRegistry()
            sym = registry.add_symbol("hyperliquid", "BTC", tick_size=0.01)
            hook = lrvx.BinaryLogRecorderHook(str(src), max_segment_mb=4, exchange_id=0,
                                              compression="none", exchange_name="hyperliquid",
                                              instrument_type="perpetual")
            hook.add_symbol(sym, "BTC", "", "", 2, 6)
            runner = lrvx.Runner(registry, on_signal=lambda _s: None)
            runner.set_market_data_recorder(hook)
            runner.start()
            runner.on_book_snapshot(sym, [99.0], [1.0], [101.0], [1.0], _BASE)
            runner.on_book_top(sym, (99.5, 2.0), (100.5, 3.0), _BASE + 1)
            runner.stop()
            hook.close()

            out = Path(d) / "merged"
            cli._materialize_merged_tape([src], out)
            self.assertEqual(_types(out), [0, 2])
            meta = json.loads((out / "metadata.json").read_text())
            self.assertTrue(meta["has_book_snapshots"])
            self.assertFalse(meta["has_book_deltas"])
            self.assertTrue(meta["has_book_tops"])


if __name__ == "__main__":
    unittest.main()
