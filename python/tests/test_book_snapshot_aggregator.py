"""Tests for ``lrvx.BookSnapshotBinAggregator``.

Parity contract: on the same tape, the C++ aggregator run through
``DataReader.run([...], n_threads=1)`` must reproduce exactly the
snapshots that ``lrvx.orderbook.OrderBookIterator`` yields —
same buckets, same levels, same crossed flag. Plus aggregator-only
semantics: zero-padding of the shorter side and the parallel-run
refusal.

Run from repo root:
    PYTHONPATH=build/python python3 python/tests/test_book_snapshot_aggregator.py
"""
from __future__ import annotations

import json
import random
import sys
import tempfile
import unittest
from collections import defaultdict
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break

import numpy as np  # noqa: E402

import lrvx  # noqa: E402
from lrvx import orderbook as ob  # noqa: E402

_LEVEL_DTYPE = np.dtype([
    ("price_raw", np.int64),
    ("qty_raw", np.int64),
    ("side", np.uint8),
])

_BASE_NS = 1_700_000_000_000_000_000
_BUCKET = 60_000_000_000


def _level(price: float, qty: float):
    return (int(round(price * 1e8)), int(round(qty * 1e8)), 0)


def _arr(items):
    return np.array(items, dtype=_LEVEL_DTYPE)


def _write_book_tape(tape_dir: Path, events) -> Path:
    """events: list of (ts_ns, symbol_id, is_snapshot, [(p, q)] bids, [(p, q)] asks)."""
    tape_dir.mkdir(parents=True, exist_ok=True)
    w = lrvx.DataWriter(str(tape_dir), max_segment_mb=4,
                           exchange_id=0, compression="none")
    try:
        for i, (ts, sym, is_snap, bids, asks) in enumerate(events):
            w.write_book(
                exchange_ts_ns=int(ts), recv_ts_ns=int(ts),
                seq=i, symbol_id=int(sym),
                is_snapshot=is_snap,
                bids=_arr([_level(p, q) for p, q in bids]),
                asks=_arr([_level(p, q) for p, q in asks]),
            )
    finally:
        w.close()
    return tape_dir


def _run_aggregator(tape: Path, *, levels: int):
    agg = lrvx.BookSnapshotBinAggregator(bucket_ns=_BUCKET, levels=levels)
    reader = lrvx.DataReader(str(tape))
    self_ok = reader.run([agg], n_threads=1)
    assert self_ok
    return agg.result()


def _rows_to_snapshots(rows):
    """Group aggregator rows into {(bucket_ts, symbol): (bids, asks, crossed)}
    with float (price, qty) lists matching BookSnapshot conventions."""
    cells = defaultdict(lambda: ([], [], False))
    for r in rows:
        key = (int(r["bucket_ts_ns"]), int(r["symbol_id"]))
        bids, asks, _ = cells[key]
        crossed = bool(int(r["flags"]) & 1)
        if int(r["bid_price_raw"]) or int(r["bid_qty_raw"]):
            bids.append((int(r["bid_price_raw"]) / 1e8,
                         int(r["bid_qty_raw"]) / 1e8))
        if int(r["ask_price_raw"]) or int(r["ask_qty_raw"]):
            asks.append((int(r["ask_price_raw"]) / 1e8,
                         int(r["ask_qty_raw"]) / 1e8))
        cells[key] = (bids, asks, crossed)
    return dict(cells)


def _iterator_snapshots(tape: Path, *, levels: int):
    out = {}
    for snap in ob.OrderBookIterator(tape, bucket_ns=_BUCKET, levels=levels):
        out[(snap.ts_ns, snap.symbol_id)] = (snap.bids, snap.asks, snap.crossed)
    return out


class ParityTests(unittest.TestCase):
    def test_handcrafted_parity(self) -> None:
        tmp = Path(tempfile.mkdtemp(prefix="bsagg-"))
        tape = tmp / "tape"
        events = [
            (_BASE_NS, 1, True,
             [(100.0, 1.0), (99.0, 2.0)], [(101.0, 1.5), (102.0, 2.5)]),
            (_BASE_NS + 30_000_000_000, 1, False, [(100.0, 0.5)], []),
            (_BASE_NS + 90_000_000_000, 1, False,
             [(99.0, 0.0)], [(101.0, 0.0)]),
            (_BASE_NS + 100_000_000_000, 2, True,
             [(50.0, 1.0)], [(51.0, 1.0)]),
        ]
        _write_book_tape(tape, events)

        got = _rows_to_snapshots(_run_aggregator(tape, levels=5))
        want = _iterator_snapshots(tape, levels=5)
        self.assertEqual(got, want)

    def test_randomized_parity(self) -> None:
        rng = random.Random(20260717)
        tmp = Path(tempfile.mkdtemp(prefix="bsagg-rand-"))
        tape = tmp / "tape"
        events = []
        ts = _BASE_NS
        for sym in (1, 2):
            events.append((ts, sym, True,
                           [(100.0 + i, 1.0) for i in range(8)],
                           [(120.0 + i, 1.0) for i in range(8)]))
            ts += 1
        for _ in range(2000):
            ts += rng.randrange(1, 20_000_000_000)
            sym = rng.choice((1, 2))
            if rng.random() < 0.05:
                events.append((ts, sym, True,
                               [(100.0 + rng.randrange(20), rng.uniform(0.1, 5))
                                for _ in range(rng.randrange(1, 6))],
                               [(120.0 + rng.randrange(20), rng.uniform(0.1, 5))
                                for _ in range(rng.randrange(1, 6))]))
            else:
                bids = [(100.0 + rng.randrange(20),
                         0.0 if rng.random() < 0.3 else rng.uniform(0.1, 5))
                        for _ in range(rng.randrange(0, 4))]
                asks = [(120.0 + rng.randrange(20),
                         0.0 if rng.random() < 0.3 else rng.uniform(0.1, 5))
                        for _ in range(rng.randrange(0, 4))]
                events.append((ts, sym, False, bids, asks))
        _write_book_tape(tape, events)

        for levels in (1, 3, 20):
            got = _rows_to_snapshots(_run_aggregator(tape, levels=levels))
            want = _iterator_snapshots(tape, levels=levels)
            # The iterator may yield snapshots with both sides empty;
            # the aggregator skips those cells by design.
            want = {k: v for k, v in want.items() if v[0] or v[1]}
            self.assertEqual(got, want, f"parity broke at levels={levels}")


class AggregatorSemanticsTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="bsagg-sem-"))
        self.tape = self.tmp / "tape"
        _write_book_tape(self.tape, [
            (_BASE_NS, 1, True,
             [(100.0, 1.0), (99.0, 1.0), (98.0, 1.0)], [(101.0, 1.0)]),
        ])

    def test_zero_padding_and_levels_cap(self) -> None:
        rows = _run_aggregator(self.tape, levels=2)
        self.assertEqual(len(rows), 2)
        self.assertEqual(int(rows[0]["level"]), 0)
        self.assertEqual(int(rows[1]["level"]), 1)
        # Second row has a bid but no ask at that depth.
        self.assertEqual(int(rows[1]["bid_price_raw"]), int(99.0 * 1e8))
        self.assertEqual(int(rows[1]["ask_price_raw"]), 0)
        self.assertEqual(int(rows[1]["ask_qty_raw"]), 0)

    def test_a_start_time_between_two_snapshots(self) -> None:
        # Symbol 1 has a snapshot at 0 and in bucket 3, symbol 2 only at 0.
        # Read from after the first ones, the changes build no book (#1021).
        tape = self.tmp / "middle"
        _write_book_tape(tape, [
            (_BASE_NS, 1, True, [(100.0, 5.0)], [(101.0, 5.0)]),
            (_BASE_NS, 2, True, [(50.0, 1.0)], [(51.0, 1.0)]),
            (_BASE_NS + _BUCKET, 1, False, [(97.0, 9.0)], []),
            (_BASE_NS + 2 * _BUCKET, 2, False, [(49.0, 9.0)], []),
            (_BASE_NS + 3 * _BUCKET, 1, True, [(200.0, 1.0)], [(201.0, 1.0)]),
            (_BASE_NS + 4 * _BUCKET, 1, False, [(200.0, 2.0)], []),
        ])

        (tape / "metadata.json").write_text(json.dumps({
            "exchange": "test",
            "symbols": [{"symbol_id": 1, "name": "A"}, {"symbol_id": 2, "name": "B"}],
        }), encoding="utf-8")

        def cells(reader, **run_args):
            agg = lrvx.BookSnapshotBinAggregator(bucket_ns=_BUCKET, levels=1)
            self.assertTrue(reader.run([agg], **run_args))
            first = _BASE_NS // _BUCKET
            return [(int(r["bucket_ts_ns"]) // _BUCKET - first, int(r["symbol_id"]),
                     int(r["bid_price_raw"]) / 1e8) for r in agg.result()]

        everything = [(0, 1, 100.0), (0, 2, 50.0), (1, 1, 100.0), (2, 2, 50.0),
                      (3, 1, 200.0), (4, 1, 200.0)]
        later = [(3, 1, 200.0), (4, 1, 200.0)]
        for start, want in ((None, everything),
                            (_BASE_NS - 1, everything),
                            (_BASE_NS, everything),
                            (_BASE_NS + 1, later),
                            (_BASE_NS + 3 * _BUCKET, later),
                            (_BASE_NS + 3 * _BUCKET + 1, [])):
            with self.subTest(start=start):
                for n_threads in (0, 1):
                    self.assertEqual(cells(lrvx.DataReader(str(tape), from_ns=start),
                                           n_threads=n_threads), want)
                # A merged read gives the symbols new ids, in the same order.
                merged = cells(lrvx.MergedTapeReader([str(tape)], from_ns=start))
                self.assertEqual([(b, p) for b, _, p in merged],
                                 [(b, p) for b, _, p in want])

    def test_explicit_n_threads_is_refused_up_front(self) -> None:
        # Book reconstruction is order-dependent across the whole tape, so an
        # explicit parallel request is refused before the walk starts. It used
        # to depend on the tape: a small or uncompressed tape ran on the master
        # panel and succeeded, while a tape with enough compressed blocks threw
        # from inside a worker partway through.
        agg = lrvx.BookSnapshotBinAggregator(bucket_ns=_BUCKET, levels=5)
        reader = lrvx.DataReader(str(self.tape))
        with self.assertRaises(Exception) as ctx:
            reader.run([agg], n_threads=2)
        self.assertIn("n_threads", str(ctx.exception))
        # Nothing was consumed.
        self.assertEqual(len(agg.result()), 0)

    def test_auto_thread_count_resolves_to_single(self) -> None:
        # n_threads=0 is "auto"; with an order-dependent aggregator in the
        # panel it resolves to one thread instead of failing.
        agg = lrvx.BookSnapshotBinAggregator(bucket_ns=_BUCKET, levels=5)
        reader = lrvx.DataReader(str(self.tape))
        self.assertTrue(reader.run([agg], n_threads=0))
        self.assertEqual(len(agg.result()), 3)

    def test_combines_with_trade_aggregators_in_one_pass(self) -> None:
        # A trade in the tape alongside books: one run() feeds both
        # aggregator kinds.
        w = lrvx.DataWriter(str(self.tape), max_segment_mb=4,
                               exchange_id=0, compression="none")
        try:
            w.write_trade(exchange_ts_ns=_BASE_NS + 1_000, recv_ts_ns=_BASE_NS + 1_000,
                          price=100.5, qty=1.0, trade_id=1, symbol_id=1, side=0)
        finally:
            w.close()
        book_agg = lrvx.BookSnapshotBinAggregator(bucket_ns=_BUCKET, levels=5)
        ohlc = lrvx.OHLCBinAggregator(bucket_ns=_BUCKET, by_symbol=True)
        reader = lrvx.DataReader(str(self.tape))
        self.assertTrue(reader.run([book_agg, ohlc], n_threads=1))
        self.assertEqual(len(book_agg.result()), 3)  # 3 bid levels
        self.assertEqual(len(ohlc.result()), 1)

    def test_bad_args(self) -> None:
        with self.assertRaises(Exception):
            lrvx.BookSnapshotBinAggregator(bucket_ns=0, levels=5)
        with self.assertRaises(Exception):
            lrvx.BookSnapshotBinAggregator(bucket_ns=_BUCKET, levels=0)


if __name__ == "__main__":
    unittest.main()
