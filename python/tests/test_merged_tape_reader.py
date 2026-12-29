"""Tests for `lrvx.MergedTapeReader` + `lrvx.tape.replay_tapes`.

Covers the following acceptance criteria (Python slice):
  - single tape ≡ DataReader read (after rekey)
  - two non-overlapping tapes: merged trade count + order
  - cross-exchange same-symbol → separate global_ids
  - overlapping book streams raise OverlappingBookStream-like error
  - tie-break by tape order on identical exchange_ts_ns
  - replay_tapes: trades, books and tops as one stream in time order
  - reorder_window_ns: how late an event may stand in a tape that has a
    segment out of order
"""

from __future__ import annotations

import json
import os
import random
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import numpy as np

import lrvx
from lrvx import tape as tape_mod


def _write_tape(out_dir: str, exchange: str, symbol_name: str,
                trades: list[tuple[int, float, float, bool]],
                books: list[tuple[int, list, list, list, list]] | None = None,
                exchange_id: int = 0) -> None:
    """Write one .lrvx with the given trades + (optional) book snapshots.

    `trades`: [(ts_ns, price, qty, is_buy), ...]
    `books`:  [(ts_ns, bid_prices, bid_qtys, ask_prices, ask_qtys), ...]
    """
    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol(exchange, symbol_name, tick_size=0.01)
    hook = lrvx.BinaryLogRecorderHook(
        out_dir, max_segment_mb=4, exchange_id=exchange_id,
        compression="none", exchange_name=exchange,
        instrument_type="perpetual",
    )
    hook.add_symbol(sym, symbol_name, "", "", 2, 6)
    runner = lrvx.Runner(registry, on_signal=lambda _s: None)
    runner.set_market_data_recorder(hook)
    runner.start()
    for ts_ns, price, qty, is_buy in trades:
        runner.on_trade(sym, price=price, qty=qty, is_buy=is_buy, ts_ns=ts_ns)
    for entry in (books or []):
        ts_ns, bid_p, bid_q, ask_p, ask_q = entry
        runner.on_book_snapshot(sym, bid_p, bid_q, ask_p, ask_q, ts_ns)
    runner.stop()
    hook.close()


_BASE = 1_700_000_000_000_000_000
_SEC = 1_000_000_000
_WINDOW = 10 * _SEC  # the default reorder_window_ns
_LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])

# The helpers below take and return events in the shape replay_tapes hands
# them out, after a word for the callback:
#   ("trade", ts_ns, symbol, price, qty, side)
#   ("book", ts_ns, symbol, is_snapshot, bids, asks)
#   ("top", ts_ns, symbol, bid, ask)


def _record_events(out_dir: str, exchange: str, names: list[str], events: list[tuple],
                   compression: str = "none") -> None:
    """Record `events` in the order given, through one Runner. The symbol of
    an event is its place in `names`, from 1."""
    registry = lrvx.SymbolRegistry()
    hook = lrvx.BinaryLogRecorderHook(
        out_dir, max_segment_mb=4, compression=compression,
        exchange_name=exchange, instrument_type="perpetual",
    )
    syms = [registry.add_symbol(exchange, name, tick_size=0.01) for name in names]
    for sym, name in zip(syms, names):
        hook.add_symbol(sym, name, "", "", 2, 6)
    runner = lrvx.Runner(registry, on_signal=lambda _s: None)
    runner.set_market_data_recorder(hook)
    runner.start()
    for kind, ts_ns, symbol, *rest in events:
        sym = syms[symbol - 1]
        if kind == "trade":
            price, qty, side = rest
            runner.on_trade(sym, price=price, qty=qty, is_buy=side == 0, ts_ns=ts_ns)
        elif kind == "top":
            bid, ask = rest
            runner.on_book_top(sym, bid, ask, ts_ns)
        else:
            is_snapshot, bids, asks = rest
            assert is_snapshot, "a Runner takes no deltas, use _write_events"
            runner.on_book_snapshot(sym, [p for p, _ in bids], [q for _, q in bids],
                                    [p for p, _ in asks], [q for _, q in asks], ts_ns)
    runner.stop()
    hook.close()


def _write_events(out_dir: str, exchange: str, names: list[str], events: list[tuple],
                  compression: str = "none", seqs: list[int] | None = None) -> dict:
    """`_record_events` with a DataWriter, which takes deltas too. `seqs` are
    the sequence numbers of the events, 0, 1, 2 ... when left out. Returns the
    statistics of the writer."""
    def levels(side):
        return np.array([(round(p * 1e8), round(q * 1e8), 0) for p, q in side], dtype=_LEVEL)

    # Ids that are not the global ones, so that a missing rekey shows.
    local = {i: 100 + i for i in range(1, len(names) + 1)}
    writer = lrvx.DataWriter(out_dir, max_segment_mb=4, compression=compression)
    for seq, (kind, ts_ns, symbol, *rest) in zip(seqs or range(len(events)), events):
        sym = local[symbol]
        if kind == "trade":
            price, qty, side = rest
            writer.write_trade(ts_ns, ts_ns, price, qty, seq, sym, side)
        elif kind == "top":
            bid, ask = ([] if level is None else [level] for level in rest)
            writer.write_book(ts_ns, ts_ns, seq, sym, bids=levels(bid), asks=levels(ask),
                              update_type=2)
        else:
            is_snapshot, bids, asks = rest
            writer.write_book(ts_ns, ts_ns, seq, sym, is_snapshot, levels(bids), levels(asks))
    writer.close()
    metadata = {"exchange": exchange, "symbols": [
        {"symbol_id": local[i], "name": name} for i, name in enumerate(names, 1)]}
    (Path(out_dir) / "metadata.json").write_text(json.dumps(metadata), encoding="utf-8")
    return writer.stats()


def _trades_at(*offsets_ns: int) -> list[tuple]:
    """Trades of symbol 1 in the order given; the price tells them apart."""
    return [("trade", _BASE + offset, 1, 100.0 + i, 1.0, i % 2)
            for i, offset in enumerate(offsets_ns)]


def _by_time(*tapes: list[tuple]) -> list[tuple]:
    """The events of `tapes` by time, then tape, then the order in the tape."""
    return sorted((event for tape in tapes for event in tape), key=lambda event: event[1])


def _with_symbols(events: list[tuple], ids: dict[int, int]) -> list[tuple]:
    return [(kind, ts_ns, ids[symbol], *rest) for kind, ts_ns, symbol, *rest in events]


def _assert_same_events(test: unittest.TestCase, got: list[tuple], expected: list[tuple]) -> None:
    """assertEqual for thousands of events, whose diff would take long."""
    for i, (event, wanted) in enumerate(zip(got, expected)):
        test.assertEqual(event, wanted, f"event {i}")
    test.assertEqual(len(got), len(expected))


def _callbacks(seen: list[tuple]) -> dict:
    return {
        "on_trade": lambda *args: seen.append(("trade", *args)),
        "on_book": lambda *args: seen.append(("book", *args)),
        "on_book_top": lambda *args: seen.append(("top", *args)),
    }


def _replay(paths: list[str], **config) -> tuple[list[tuple], tape_mod.MultiTapeStats]:
    """What replay_tapes hands out, in order, and what it returns."""
    seen = []
    stats = tape_mod.replay_tapes(paths, **_callbacks(seen), **config)
    return seen, stats


def _stream(paths: list[str], **config) -> list[tuple]:
    """What stream_events hands out, in the shape of `_replay`."""
    def level(raw):
        return None if raw is None else (raw[0] / 1e8, raw[1] / 1e8)

    seen = []
    lrvx.MergedTapeReader(paths, **config).stream_events(
        on_trade=lambda ts, _recv, price, qty, sym, _tape, side: seen.append(
            ("trade", ts, sym, price / 1e8, qty / 1e8, side)),
        on_book=lambda ts, _recv, sym, _tape, is_snapshot, bids, asks: seen.append(
            ("book", ts, sym, is_snapshot, [level(b) for b in bids], [level(a) for a in asks])),
        on_book_top=lambda ts, _recv, sym, _tape, bid, ask: seen.append(
            ("top", ts, sym, level(bid), level(ask))))
    return seen


def _read(paths: list[str], **config) -> tuple[list[tuple], list[tuple]]:
    """The rows of read_trades and of read_books, in the shape of `_replay`."""
    reader = lrvx.MergedTapeReader(paths, **config)
    trades = [("trade", int(r["exchange_ts_ns"]), int(r["symbol_id"]), int(r["price_raw"]) / 1e8,
               int(r["qty_raw"]) / 1e8, int(r["side"])) for r in reader.read_trades()]
    headers, flat = reader.read_books()
    levels = [(int(row["price_raw"]) / 1e8, int(row["qty_raw"]) / 1e8) for row in flat]
    books = []
    for h in headers:
        start = int(h["level_offset"])
        middle = start + int(h["bid_count"])
        bids, asks = levels[start:middle], levels[middle:middle + int(h["ask_count"])]
        head = (int(h["exchange_ts_ns"]), int(h["symbol_id"]))
        if int(h["event_type"]) == 6:
            books.append(("top", *head, bids[0] if bids else None, asks[0] if asks else None))
        else:
            books.append(("book", *head, int(h["event_type"]) == 2, bids, asks))
    return trades, books


def _count_by_run(paths: list[str], **config) -> tuple[int, int]:
    """The trades and the books an aggregator counts in MergedTapeReader.run."""
    counts = lrvx.EventTypeStatsAggregator()
    lrvx.MergedTapeReader(paths, **config).run([counts])
    rows = counts.result()
    return int(rows["trades"].sum()), int(sum(
        rows[kind].sum() for kind in ("book_snapshots", "book_deltas", "book_tops")))


class MergedTapeReaderTests(unittest.TestCase):

    def test_single_tape_round_trip(self):
        """`MergedTapeReader([t]).read_trades()` matches `DataReader(t).read_trades()`
        on price/qty/side. symbol_id is remapped to the single-tape global_id."""
        with tempfile.TemporaryDirectory() as d:
            t = os.path.join(d, "bybit")
            base = 1_700_000_000_000_000_000
            _write_tape(t, "bybit", "BTCUSDT",
                        [(base + i * 1_000_000, 50000.0 + i, 0.1, i % 2 == 0)
                         for i in range(5)])

            dr = lrvx.DataReader(t)
            mr = lrvx.MergedTapeReader([t])
            single = dr.read_trades()
            merged = mr.read_trades()

            self.assertEqual(single.size, merged.size)
            # symbol_id is remapped — every other field bit-equal.
            for col in ("exchange_ts_ns", "price_raw", "qty_raw", "side"):
                self.assertTrue(
                    (single[col] == merged[col]).all(),
                    f"column {col} diverged",
                )
            # Global IDs are 1..N — single-tape single-symbol → 1.
            self.assertEqual(int(mr.symbol_table()[0]["global_id"]), 1)

    def test_time_range_covers_every_tape(self):
        """The first event is in the second tape, the last one in the first."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "bybit")
            t2 = os.path.join(d, "binance")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "bybit", "BTCUSDT",
                        [(base + 5, 50000.0, 0.1, True), (base + 90, 50001.0, 0.1, True)])
            _write_tape(t2, "binance", "ETHUSDT",
                        [(base, 3000.0, 0.1, True), (base + 40, 3001.0, 0.1, True)])
            self.assertEqual(lrvx.MergedTapeReader([t1, t2]).time_range(), (base, base + 90))

    def test_two_tapes_non_overlapping(self):
        """Trade count is N+M, sorted by exchange_ts_ns across tapes."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "bybit")
            t2 = os.path.join(d, "binance")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "bybit", "BTCUSDT",
                        [(base + i * 1_000_000, 50000.0 + i, 0.1, True)
                         for i in range(5)],
                        exchange_id=1)
            _write_tape(t2, "binance", "ETHUSDT",
                        [(base + 500_000 + i * 1_000_000, 3000.0 + i, 1.0, False)
                         for i in range(3)],
                        exchange_id=2)

            mr = lrvx.MergedTapeReader([t1, t2])
            t = mr.read_trades()
            self.assertEqual(t.size, 8)

            # Strictly non-decreasing exchange_ts.
            ts = [int(r["exchange_ts_ns"]) for r in t]
            self.assertEqual(ts, sorted(ts))

            # Both symbols present with distinct global IDs.
            ids = sorted({int(r["symbol_id"]) for r in t})
            self.assertEqual(ids, [1, 2])

    def test_cross_exchange_same_symbol_separate_global_ids(self):
        """`(bybit, BTCUSDT)` and `(binance, BTCUSDT)` get distinct global_ids."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "bybit")
            t2 = os.path.join(d, "binance")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "bybit", "BTCUSDT",
                        [(base + i * 1_000_000, 50000.0, 0.1, True)
                         for i in range(2)],
                        exchange_id=1)
            _write_tape(t2, "binance", "BTCUSDT",
                        [(base + 500_000 + i * 1_000_000, 50100.0, 0.1, True)
                         for i in range(2)],
                        exchange_id=2)

            mr = lrvx.MergedTapeReader([t1, t2])
            tbl = mr.symbol_table()
            exchanges = {s["exchange"] for s in tbl}
            self.assertEqual(exchanges, {"bybit", "binance"})
            self.assertEqual(len(tbl), 2)
            self.assertEqual(
                sorted({int(s["global_id"]) for s in tbl}), [1, 2])

    def test_overlapping_book_streams_raise(self):
        """Same `(exchange, name)` with overlapping book time ranges raises."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "session-a")
            t2 = os.path.join(d, "session-b")
            base = 1_700_000_000_000_000_000
            # Two overlapping sessions of the same exchange+symbol carrying books.
            _write_tape(t1, "bybit", "BTCUSDT",
                        [(base, 50000.0, 0.1, True)],
                        books=[(base + 100_000, [49999.0], [1.0],
                                [50001.0], [1.0])],
                        exchange_id=1)
            _write_tape(t2, "bybit", "BTCUSDT",
                        [(base + 50_000, 50001.0, 0.1, True)],
                        books=[(base + 200_000, [49998.0], [2.0],
                                [50002.0], [2.0])],
                        exchange_id=1)

            with self.assertRaises(Exception) as ctx:
                lrvx.MergedTapeReader([t1, t2])
            self.assertIn("overlapping", str(ctx.exception).lower())

    def test_stream_events_matches_eager_read(self):
        """`stream_events` walks via N-way heap merge with O(N) memory;
        output must be bit-equal to `read_trades` / `read_books`."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "a")
            t2 = os.path.join(d, "b")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "ex_a", "FOO",
                        [(base + i * 1_000_000, 100.0 + i, 1.0, True)
                         for i in range(7)],
                        exchange_id=1)
            _write_tape(t2, "ex_b", "BAR",
                        [(base + 500_000 + i * 1_000_000, 200.0 + i, 2.0, False)
                         for i in range(5)],
                        exchange_id=2)

            mr_eager = lrvx.MergedTapeReader([t1, t2])
            eager = [
                (int(t["exchange_ts_ns"]), int(t["symbol_id"]),
                 int(t["price_raw"]), int(t["qty_raw"]), int(t["side"]))
                for t in mr_eager.read_trades()
            ]

            mr_stream = lrvx.MergedTapeReader([t1, t2])
            streamed = []

            def on_trade(ets, rts, p, q, sid, ti, side):
                streamed.append((ets, sid, p, q, side))

            mr_stream.stream_events(on_trade=on_trade)

            self.assertEqual(len(eager), 12)
            self.assertEqual(streamed, eager)

    def test_stream_events_callback_can_abort(self):
        """Returning False from on_trade halts the walk."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "tape")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "ex", "SYM",
                        [(base + i * 1_000_000, 100.0 + i, 1.0, True)
                         for i in range(10)])

            mr = lrvx.MergedTapeReader([t1])
            seen = []

            def on_trade(ets, rts, p, q, sid, ti, side):
                seen.append(p)
                return len(seen) < 3  # stop after 3

            mr.stream_events(on_trade=on_trade)
            self.assertEqual(len(seen), 3)

    def test_false_from_any_callback_stops_the_walk(self):
        kinds = ["trade", "book", "top"]
        with tempfile.TemporaryDirectory() as path:
            _record_events(path, "ex", ["FOO"], [
                ("trade", _BASE, 1, 100.0, 1.0, 0),
                ("book", _BASE + 1, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
                ("top", _BASE + 2, 1, (99.0, 1.0), None),
                ("trade", _BASE + 3, 1, 101.0, 1.0, 1),
            ])
            reader = lrvx.MergedTapeReader([path])
            for calls, stop in enumerate(kinds, 1):
                with self.subTest(stop=stop):
                    seen = []

                    def callback(kind, seen=seen, stop=stop):
                        def call(*_args):
                            seen.append(kind)
                            return kind != stop
                        return call

                    reader.stream_events(on_trade=callback("trade"), on_book=callback("book"),
                                         on_book_top=callback("top"))
                    self.assertEqual(seen, kinds[:calls])

    def test_receive_time_tape_and_ids_of_the_events(self):
        with tempfile.TemporaryDirectory() as d:
            paths = [os.path.join(d, name) for name in ("a", "b")]
            level = np.array([(5, 6, 0)], dtype=_LEVEL)
            for i, path in enumerate(paths):
                writer = lrvx.DataWriter(path)
                ts_ns = _BASE + 10 * i
                writer.write_trade(ts_ns, ts_ns + 700 + i, 100.0, 1.0, 40 + i, 9, 0)
                writer.write_book(ts_ns + 1, ts_ns + 800 + i, 50 + i, 9, bids=level, asks=level)
                writer.write_book(ts_ns + 2, ts_ns + 900 + i, 60 + i, 9, bids=level, asks=level,
                                  update_type=2)
                writer.close()
                (Path(path) / "metadata.json").write_text(json.dumps(
                    {"exchange": f"ex_{i}", "symbols": [{"symbol_id": 9, "name": "FOO"}]}),
                    encoding="utf-8")

            # (recv_ts_ns, symbol, tape)
            trades = [(_BASE + 700, 1, 0), (_BASE + 711, 2, 1)]
            books = [(_BASE + 800, 1, 0), (_BASE + 900, 1, 0),
                     (_BASE + 811, 2, 1), (_BASE + 911, 2, 1)]
            reader = lrvx.MergedTapeReader(paths)
            got_trades, got_books = [], []
            reader.stream_events(
                on_trade=lambda _ts, recv, _p, _q, sym, tape, _side: got_trades.append(
                    (recv, sym, tape)),
                on_book=lambda _ts, recv, sym, tape, *_rest: got_books.append((recv, sym, tape)),
                on_book_top=lambda _ts, recv, sym, tape, *_rest: got_books.append(
                    (recv, sym, tape)))
            self.assertEqual((got_trades, got_books), (trades, books))

            rows, (headers, levels) = reader.read_trades(), reader.read_books()
            self.assertEqual(rows["recv_ts_ns"].tolist(), [recv for recv, _, _ in trades])
            self.assertEqual(rows["trade_id"].tolist(), [40, 41])
            self.assertEqual(headers["recv_ts_ns"].tolist(), [recv for recv, _, _ in books])
            self.assertEqual(headers["seq"].tolist(), [50, 60, 51, 61])
            self.assertEqual(levels["side"].tolist(), [0, 1] * 4)

    def test_replay_tapes_emits_in_time_order(self):
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "a")
            t2 = os.path.join(d, "b")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "ex_a", "FOO",
                        [(base + i * 2_000_000, 100.0 + i, 1.0, True)
                         for i in range(3)],
                        exchange_id=1)
            _write_tape(t2, "ex_b", "FOO",
                        [(base + 1_000_000 + i * 2_000_000, 200.0 + i, 2.0, False)
                         for i in range(3)],
                        exchange_id=2)

            seen = []
            stats = tape_mod.replay_tapes(
                [t1, t2],
                on_trade=lambda ts, sym, p, q, side: seen.append((ts, sym, p)),
            )
            self.assertEqual(stats.trades, 6)
            self.assertEqual(len(stats.tapes), 2)
            # Timestamps strictly non-decreasing.
            ts_only = [s[0] for s in seen]
            self.assertEqual(ts_only, sorted(ts_only))
            # Alternates between the two venues.
            symbols = [s[1] for s in seen]
            self.assertEqual(symbols, [1, 2, 1, 2, 1, 2])


class ReplayTapesOrderTests(unittest.TestCase):
    """`replay_tapes` hands out trades, books and tops as one stream."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)

    def _dir(self, name: str) -> str:
        return os.path.join(self._tmp.name, name)

    def test_one_tape_keeps_books_and_trades_where_they_happened(self):
        book = ("book", _BASE, 1, True, [(99.0, 1.0), (98.5, 2.0)], [(101.0, 3.0)])
        trade = ("trade", _BASE + 1, 1, 101.0, 0.5, 0)
        top = ("top", _BASE + 2, 1, (99.25, 1.5), None)
        sell = ("trade", _BASE + 2, 1, 99.25, 0.25, 1)
        bids_only = ("book", _BASE + 2, 1, True, [(98.0, 4.0)], [])
        last = ("top", _BASE + 3, 1, None, (100.75, 2.0))
        events = [book, trade, top, sell, bids_only, last]
        for compression in ("none", "lz4"):
            with self.subTest(compression=compression):
                path = self._dir(compression)
                _record_events(path, "ex", ["FOO"], events, compression)
                seen, stats = _replay([path])
                self.assertEqual(seen, events)
                self.assertEqual((stats.trades, stats.books), (2, 4))

    def test_a_tie_goes_by_paths_then_by_the_order_in_the_tape(self):
        a, b = self._dir("a"), self._dir("b")
        a_trade = ("trade", _BASE + 5, 1, 100.0, 1.0, 0)
        a_book = ("book", _BASE + 5, 1, True, [(99.0, 1.0)], [(101.0, 1.0)])
        a_top = ("top", _BASE + 5, 1, (99.5, 1.0), (100.5, 1.0))
        a_next = ("trade", _BASE + 7, 1, 100.5, 1.0, 1)
        b_first = ("trade", _BASE + 4, 2, 200.0, 2.0, 1)
        b_top = ("top", _BASE + 5, 2, None, (201.0, 2.0))
        b_book = ("book", _BASE + 5, 2, True, [(199.0, 2.0)], [(201.0, 2.0)])
        b_trade = ("trade", _BASE + 5, 2, 201.0, 2.0, 0)
        b_next = ("book", _BASE + 6, 2, True, [(200.0, 2.0)], [(202.0, 2.0)])
        _record_events(a, "ex_a", ["FOO"], [a_trade, a_book, a_top, a_next])
        _record_events(b, "ex_b", ["FOO"], _with_symbols(
            [b_first, b_top, b_book, b_trade, b_next], {2: 1}))

        self.assertEqual(_replay([a, b])[0], [
            b_first, a_trade, a_book, a_top, b_top, b_book, b_trade, b_next, a_next])
        # The first path also gets the first global id.
        self.assertEqual(_replay([b, a])[0], _with_symbols(
            [b_first, b_top, b_book, b_trade, a_trade, a_book, a_top, b_next, a_next],
            {1: 2, 2: 1}))

    def test_snapshots_and_deltas_keep_their_place(self):
        snapshot = ("book", _BASE, 1, True, [(99.0, 1.0)], [(101.0, 1.0), (102.0, 2.0)])
        trade = ("trade", _BASE + 1, 1, 101.0, 1.0, 0)
        delta = ("book", _BASE + 1, 1, False, [], [(101.0, 0.0)])
        top = ("top", _BASE + 2, 1, (99.0, 1.0), (102.0, 2.0))
        both_sides = ("book", _BASE + 3, 1, False, [(99.0, 0.0), (98.0, 5.0)], [(101.5, 1.0)])
        again = ("trade", _BASE + 3, 1, 98.0, 1.0, 1)
        events = [snapshot, trade, delta, top, both_sides, again]
        path = self._dir("tape")
        _write_events(path, "ex", ["FOO"], events)
        seen, stats = _replay([path])
        self.assertEqual(seen, events)
        self.assertEqual((stats.trades, stats.books), (2, 4))

    def test_a_tie_does_not_go_by_seq(self):
        """`read_books` sorts books of one nanosecond by `seq`; the stream
        keeps them where the tape has them."""
        later = ("book", _BASE, 1, True, [(99.0, 1.0)], [(101.0, 1.0)])
        earlier = ("book", _BASE, 1, False, [(98.0, 1.0)], [])
        path = self._dir("tape")
        _write_events(path, "ex", ["FOO"], [later, earlier], seqs=[2, 1])
        self.assertEqual(_replay([path])[0], [later, earlier])
        self.assertEqual(_read([path])[1], [earlier, later])

    def test_several_symbols_in_a_tape(self):
        a, b = self._dir("a"), self._dir("b")
        foo = ("trade", _BASE, 1, 10.0, 1.0, 0)
        bar = ("book", _BASE + 1, 2, True, [(20.0, 1.0)], [(21.0, 1.0)])
        foo_top = ("top", _BASE + 3, 1, (9.0, 1.0), (10.0, 1.0))
        bar_trade = ("trade", _BASE + 3, 2, 21.0, 1.0, 0)
        # BAR of the other exchange is a symbol of its own.
        other_bar = ("trade", _BASE + 2, 3, 22.0, 1.0, 1)
        baz = ("book", _BASE + 3, 4, True, [(30.0, 1.0)], [(31.0, 1.0)])
        _record_events(a, "ex_a", ["FOO", "BAR"], [foo, bar, foo_top, bar_trade])
        _record_events(b, "ex_b", ["BAR", "BAZ"], _with_symbols([other_bar, baz], {3: 1, 4: 2}))
        self.assertEqual(_replay([a, b])[0], [foo, bar, other_bar, foo_top, bar_trade, baz])

    def test_trades_of_one_symbol_from_two_tapes(self):
        """Overlapping trades of one symbol share an id, and none is dropped."""
        a, b = self._dir("a"), self._dir("b")
        first, second, third = _trades_at(0, 5, 10)
        _record_events(a, "ex", ["FOO"], [first, second])
        _record_events(b, "ex", ["FOO"], [second, third])
        seen, stats = _replay([a, b])
        self.assertEqual(seen, [first, second, second, third])
        self.assertEqual((stats.trades, stats.books), (4, 0))
        # Nor when it is the same tape.
        self.assertEqual(_replay([a, a])[0], [first, first, second, second])

    def test_paths_as_path_objects_and_from_the_home_directory(self):
        events = _trades_at(0, 1)
        _record_events(self._dir("tape"), "ex", ["FOO"], events)
        with mock.patch.dict(os.environ, HOME=self._tmp.name, USERPROFILE=self._tmp.name):
            for path in (Path(self._dir("tape")), "~/tape", Path("~/tape")):
                with self.subTest(path=path):
                    seen, stats = _replay([path])
                    self.assertEqual(seen, events)
                    self.assertEqual([Path(t["path"]) for t in stats.tapes],
                                     [Path(self._dir("tape"))])

    def test_a_book_of_many_levels(self):
        bids = [(1000.0 - i, 1.0 + i) for i in range(400)]
        asks = [(1001.0 + i, 2.0 + i) for i in range(300)]
        book = ("book", _BASE, 1, True, bids, asks)
        path = self._dir("tape")
        _record_events(path, "ex", ["FOO"], [book])
        self.assertEqual(_replay([path])[0], [book])

    def test_a_bound_of_zero_is_a_bound(self):
        events = [("trade", ts_ns, 1, 100.0, 1.0, 0) for ts_ns in (-1, 0, 1)]
        path = self._dir("tape")
        _write_events(path, "ex", ["FOO"], events)
        self.assertEqual(_replay([path])[0], events)
        self.assertEqual(_replay([path], from_ns=0)[0], events[1:])
        self.assertEqual(_replay([path], to_ns=0)[0], events[:2])

    def test_a_callback_that_is_false_is_called(self):
        class Collector(list):
            def __call__(self, *args):
                self.append(args)

        events = [
            ("trade", _BASE, 1, 100.0, 1.0, 0),
            ("book", _BASE + 1, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
            ("top", _BASE + 2, 1, (99.0, 1.0), None),
        ]
        path = self._dir("tape")
        _record_events(path, "ex", ["FOO"], events)
        trades, books, tops = Collector(), Collector(), Collector()
        tape_mod.replay_tapes([path], on_trade=trades, on_book=books, on_book_top=tops)
        self.assertEqual([*trades, *books, *tops], [event[1:] for event in events])

    def test_events_written_late_come_in_their_place(self):
        first = ("trade", _BASE, 1, 100.0, 1.0, 0)
        ahead = ("trade", _BASE + 9 * _SEC, 1, 103.0, 1.0, 0)
        late_book = ("book", _BASE + 2 * _SEC, 1, True, [(99.0, 1.0)], [(101.0, 1.0)])
        late_top = ("top", _BASE + _SEC, 1, (98.0, 1.0), None)
        late_trade = ("trade", _BASE + 2 * _SEC, 1, 102.0, 1.0, 1)
        far = ("book", _BASE + 60 * _SEC, 1, True, [(97.0, 1.0)], [])
        other = ("trade", _BASE + 2 * _SEC, 2, 200.0, 1.0, 0)
        a, b = self._dir("a"), self._dir("b")
        _record_events(a, "ex_a", ["FOO"], [first, ahead, late_book, late_top, late_trade, far])
        _record_events(b, "ex_b", ["FOO"], _with_symbols([other], {2: 1}))
        in_place = [first, late_top, late_book, late_trade, other, ahead, far]
        self.assertEqual(_replay([a, b])[0], in_place)

    def test_segments_of_one_tape_that_overlap(self):
        path = self._dir("tape")
        first = [("trade", _BASE, 1, 100.0, 1.0, 0),
                 ("book", _BASE + 4 * _SEC, 1, True, [(99.0, 1.0)], [(101.0, 1.0)])]
        second = [("book", _BASE + 2 * _SEC, 1, True, [(98.0, 1.0)], [(100.0, 1.0)]),
                  ("trade", _BASE + 5 * _SEC, 1, 101.0, 1.0, 0)]
        _record_events(path, "ex", ["FOO"], first)
        _record_events(path, "ex", ["FOO"], second)
        self.assertEqual(len(list(Path(path).glob("*.lrvx"))), 2)
        self.assertEqual(_replay([path])[0], [first[0], second[0], first[1], second[1]])

    def test_imports_that_cover_the_same_hours(self):
        """Each import is in order, so no window applies, however far one goes
        back behind the end of the other."""
        minute = 60 * _SEC

        def an_import(first_minute, price):
            events = []
            for at in range(first_minute, first_minute + 60, 5):
                ts_ns = _BASE + at * minute
                events += [
                    ("trade", ts_ns, 1, price + at, 1.0, at % 2),
                    ("book", ts_ns + 1, 1, True, [(price, 1.0)], [(price + 1, 2.0)]),
                    ("top", ts_ns + 2, 2, (price - 1, 1.0), None),
                ]
            return events

        earlier, later = an_import(0, 100.0), an_import(32, 500.0)
        for compression in ("none", "lz4"):
            for name, imports in (("forward", [earlier, later]), ("backward", [later, earlier])):
                with self.subTest(compression=compression, written=name):
                    path = self._dir(f"{name}-{compression}")
                    for events in imports:
                        _record_events(path, "ex", ["FOO", "BAR"], events, compression)
                    self.assertEqual(len(list(Path(path).glob("*.lrvx"))), 2)
                    for config in ({}, {"reorder_window_ns": 0}):
                        seen, stats = _replay([path], **config)
                        _assert_same_events(self, seen, _by_time(earlier, later))
                        self.assertEqual((stats.trades, stats.books), (24, 48))

    def test_filters_leave_the_rest_in_order(self):
        a, b = self._dir("a"), self._dir("b")
        before = ("trade", _BASE + 9, 1, 100.0, 1.0, 0)
        at_from = ("book", _BASE + 10, 1, True, [(99.0, 1.0)], [(101.0, 1.0)])
        bar = ("top", _BASE + 12, 2, (50.0, 1.0), None)
        at_to = ("trade", _BASE + 20, 1, 101.0, 1.0, 1)
        after = ("top", _BASE + 21, 1, None, (102.0, 1.0))
        late = ("trade", _BASE + 11, 1, 102.0, 1.0, 0)
        other_from = ("trade", _BASE + 10, 3, 200.0, 1.0, 0)
        other = ("book", _BASE + 15, 3, True, [(199.0, 1.0)], [])
        other_after = ("trade", _BASE + 30, 3, 201.0, 1.0, 0)
        _record_events(a, "ex_a", ["FOO", "BAR"], [before, at_from, bar, at_to, after, late])
        _record_events(b, "ex_b", ["FOO"], _with_symbols([other_from, other, other_after], {3: 1}))

        times = {"from_ns": _BASE + 10, "to_ns": _BASE + 20}
        cases = [
            (times, [at_from, other_from, late, bar, other, at_to], (3, 3)),
            ({"from_ns": _BASE + 20}, [at_to, after, other_after], (2, 1)),
            ({"to_ns": _BASE + 10}, [before, at_from, other_from], (2, 1)),
            ({"symbols": [1, 3]}, [before, at_from, other_from, late, other, at_to, after,
                                   other_after], (5, 3)),
            ({**times, "symbols": [2, 3]}, [other_from, bar, other], (1, 2)),
            ({**times, "symbols": [4]}, [], (0, 0)),
        ]
        for config, expected, counts in cases:
            with self.subTest(config=config):
                seen, stats = _replay([a, b], **config)
                self.assertEqual(seen, expected)
                self.assertEqual((stats.trades, stats.books), counts)

    def test_counts_do_not_depend_on_the_callbacks(self):
        a, b = self._dir("a"), self._dir("b")
        _write_events(a, "ex_a", ["FOO"], [
            ("trade", _BASE, 1, 100.0, 1.0, 0),
            ("book", _BASE + 1, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
            ("book", _BASE + 2, 1, False, [(99.0, 0.0)], []),
            ("top", _BASE + 3, 1, (98.0, 1.0), None),
            ("trade", _BASE + 4, 1, 101.0, 1.0, 0),
        ])
        _write_events(b, "ex_b", ["FOO"], [
            ("top", _BASE + 1, 1, None, None),
            ("trade", _BASE + 3, 1, 200.0, 1.0, 1),
        ])
        cases = [({}, (3, 4)),
                 ({"from_ns": _BASE + 1, "to_ns": _BASE + 3}, (1, 4)),
                 ({"from_ns": _BASE + 3}, (2, 1)),
                 ({"symbols": [2]}, (1, 1)),
                 ({"symbols": [1], "to_ns": _BASE + 2}, (1, 2))]
        for config, counts in cases:
            everything, stats = _replay([a, b], **config)
            self.assertEqual((stats.trades, stats.books), counts, config)
            for given in ({}, {"on_trade": "trade"}, {"on_book": "book"}, {"on_book_top": "top"}):
                with self.subTest(config=config, callbacks=list(given)):
                    seen = []
                    callbacks = _callbacks(seen)
                    stats = tape_mod.replay_tapes(
                        [a, b], **{name: callbacks[name] for name in given}, **config)
                    self.assertEqual((stats.trades, stats.books), counts)
                    self.assertEqual([entry["path"] for entry in stats.tapes], [a, b])
                    self.assertEqual(seen, [e for e in everything if e[0] in given.values()])

    def test_an_empty_tape_among_others(self):
        a, b = self._dir("a"), self._dir("b")
        events = [("trade", _BASE, 2, 100.0, 1.0, 0),
                  ("book", _BASE + 1, 2, True, [(99.0, 1.0)], [])]
        _record_events(a, "ex_a", ["FOO"], [])
        _record_events(b, "ex_b", ["FOO"], _with_symbols(events, {2: 1}))
        seen, stats = _replay([a, b])
        self.assertEqual(seen, events)
        self.assertEqual([(t["trades"], t["books"]) for t in stats.tapes], [(0, 0), (1, 1)])
        self.assertEqual(_replay([a]), ([], tape_mod.MultiTapeStats(0, 0, stats.tapes[:1])))

    def test_a_tape_recorded_without_add_symbol_merges_to_nothing(self):
        path = self._dir("tape")
        registry = lrvx.SymbolRegistry()
        sym = registry.add_symbol("ex", "FOO", tick_size=0.01)
        hook = lrvx.BinaryLogRecorderHook(path, exchange_name="ex")
        runner = lrvx.Runner(registry, on_signal=lambda _s: None)
        runner.set_market_data_recorder(hook)
        runner.start()
        runner.on_trade(sym, price=100.0, qty=1.0, is_buy=True, ts_ns=_BASE)
        runner.on_book_snapshot(sym, [99.0], [1.0], [101.0], [1.0], _BASE + 1)
        runner.stop()
        hook.close()
        seen, stats = _replay([path])
        self.assertEqual((seen, stats.trades, stats.books), ([], 0, 0))

    def test_overlapping_books_are_refused_with_runtime_error(self):
        a, b = self._dir("a"), self._dir("b")
        book = ("book", _BASE, 1, True, [(99.0, 1.0)], [(101.0, 1.0)])
        _record_events(a, "ex", ["FOO"], [book])
        _record_events(b, "ex", ["FOO"], [book])
        with self.assertRaisesRegex(RuntimeError, "overlapping book streams"):
            _replay([a, b])

    def test_what_a_callback_returns_changes_nothing(self):
        events = [
            ("trade", _BASE, 1, 100.0, 1.0, 0),
            ("book", _BASE + 1, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
            ("top", _BASE + 2, 1, (99.0, 1.0), None),
            ("trade", _BASE + 3, 1, 101.0, 1.0, 1),
            ("book", _BASE + 4, 1, True, [(98.0, 1.0)], [(102.0, 1.0)]),
            ("top", _BASE + 5, 1, None, (102.0, 1.0)),
        ]
        path = self._dir("tape")
        _record_events(path, "ex", ["FOO"], events)
        for value in (False, 0, "", None, True, object()):
            with self.subTest(value=value):
                seen = []

                def callback(kind, value=value, seen=seen):
                    def call(*args):
                        seen.append((kind, *args))
                        return value
                    return call

                stats = tape_mod.replay_tapes(
                    [path], on_trade=callback("trade"), on_book=callback("book"),
                    on_book_top=callback("top"))
                self.assertEqual(seen, events)
                self.assertEqual((stats.trades, stats.books), (2, 4))

    def test_types_of_the_arguments(self):
        # Whole prices: an int would compare equal to the float.
        path = self._dir("tape")
        _record_events(path, "ex", ["FOO"], [
            ("trade", _BASE, 1, 100.0, 2.0, 1),
            ("book", _BASE + 1, 1, True, [(99.0, 1.0)], [(101.0, 3.0)]),
            ("top", _BASE + 2, 1, (99.0, 1.0), None),
            ("top", _BASE + 3, 1, None, (101.0, 3.0)),
        ])

        def types(value):
            if isinstance(value, (list, tuple)):
                return type(value), [types(item) for item in value]
            return type(value)

        level = (tuple, [float, float])
        self.assertEqual([[types(arg) for arg in event[1:]] for event in _replay([path])[0]], [
            [int, int, float, float, int],
            [int, int, bool, (list, [level]), (list, [level])],
            [int, int, level, type(None)],
            [int, int, type(None), level],
        ])

    def test_an_exception_of_a_callback_reaches_the_caller(self):
        events = [
            ("trade", _BASE, 1, 100.0, 1.0, 0),
            ("book", _BASE + 1, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
            ("top", _BASE + 2, 1, (99.0, 1.0), None),
            ("trade", _BASE + 3, 1, 101.0, 1.0, 1),
        ]
        path = self._dir("tape")
        _record_events(path, "ex", ["FOO"], events)
        for calls, name in enumerate(("on_trade", "on_book", "on_book_top"), 1):
            with self.subTest(callback=name):
                seen = []
                error = KeyError(name)

                def fail(*_args, error=error):
                    raise error

                with self.assertRaises(KeyError) as caught:
                    tape_mod.replay_tapes([path], **{**_callbacks(seen), name: fail})
                self.assertIs(caught.exception, error)
                self.assertEqual(seen, events[:calls - 1])

    def test_random_tapes_against_the_other_readers(self):
        """Two tapes with late events and many ties: the stream is what
        sorting the written events gives, `stream_events` gives the same, and
        its trades and books are the rows of `read_trades` / `read_books`."""
        rng = random.Random(960)

        def side(most):
            return [(rng.randrange(1, 10**6) / 100, rng.randrange(10**6) / 1000)
                    for _ in range(rng.randrange(most + 1))]

        def tape():
            events = []
            for i in range(2500):
                # 25 s of tape, an event at most 9.95 s behind a later one.
                ts_ns = _BASE + (i * 10 - rng.randrange(9900)) // 50 * 50_000_000
                symbol = rng.randrange(1, 3)
                kind = rng.choice(("trade", "trade", "snapshot", "delta", "top"))
                if kind == "trade":
                    events.append(("trade", ts_ns, symbol, rng.randrange(1, 10**6) / 100,
                                   rng.randrange(1, 10**6) / 1000, rng.randrange(2)))
                elif kind == "top":
                    bid, ask = (next(iter(side(1)), None) for _ in range(2))
                    events.append(("top", ts_ns, symbol, bid, ask))
                else:
                    events.append(("book", ts_ns, symbol, kind == "snapshot", side(3), side(3)))
            return events

        first, second = tape(), tape()
        times = {"from_ns": _BASE + 5 * _SEC, "to_ns": _BASE + 12 * _SEC}
        configs = [{}, times, {"symbols": [2, 3]}, {**times, "symbols": [1, 4]}]
        for compression in ("none", "lz4"):
            a, b = self._dir("a-" + compression), self._dir("b-" + compression)
            written = _write_events(a, "ex_a", ["FOO", "BAR"], first, compression)
            _write_events(b, "ex_b", ["FOO", "BAR"], second, compression)
            self.assertEqual(written["blocks_written"] > 1, compression == "lz4")
            for paths, tapes in (([a, b], (first, second)), ([b, a], (second, first))):
                merged = _by_time(tapes[0], _with_symbols(tapes[1], {1: 3, 2: 4}))
                for config in configs:
                    with self.subTest(compression=compression, first=paths[0], config=config):
                        lo, hi = config.get("from_ns", 0), config.get("to_ns", 2**63 - 1)
                        ids = config.get("symbols", [1, 2, 3, 4])
                        expected = [e for e in merged if lo <= e[1] <= hi and e[2] in ids]
                        seen, stats = _replay(paths, **config)
                        _assert_same_events(self, seen, expected)
                        _assert_same_events(self, _stream(paths, **config), expected)
                        trades, books = _read(paths, **config)
                        _assert_same_events(self, trades, [e for e in seen if e[0] == "trade"])
                        _assert_same_events(self, books, [e for e in seen if e[0] != "trade"])
                        self.assertGreater(min(len(trades), len(books)), 100)
                        self.assertEqual((stats.trades, stats.books), (len(trades), len(books)))
                        silent = tape_mod.replay_tapes(paths, **config)
                        self.assertEqual((silent.trades, silent.books), (len(trades), len(books)))


class ReorderWindowTests(unittest.TestCase):
    """`reorder_window_ns` of `replay_tapes` and of `MergedTapeReader`, on
    tapes that have a segment out of order."""

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)

    def _tape(self, name: str, events: list[tuple], exchange: str = "ex",
              compression: str = "none") -> str:
        path = os.path.join(self._tmp.name, name)
        _record_events(path, exchange, ["FOO"], events, compression)
        return path

    def _assert_taken(self, paths: list[str], in_order: list[tuple], **config) -> None:
        seen, stats = _replay(paths, **config)
        _assert_same_events(self, seen, in_order)
        self.assertEqual((stats.trades, stats.books), (len(in_order), 0))
        _assert_same_events(self, _stream(paths, **config), in_order)
        self.assertEqual(_count_by_run(paths, **config), (len(in_order), 0))

    def _assert_late(self, paths: list[str], in_order: list[tuple], **config) -> None:
        seen = []
        window = config.get("reorder_window_ns")
        reader = lrvx.MergedTapeReader(paths, **config)
        calls = {
            "replay_tapes": lambda: tape_mod.replay_tapes(paths, **_callbacks(seen), **config),
            "replay_tapes without callbacks": lambda: tape_mod.replay_tapes(paths, **config),
            "stream_events": reader.stream_events,
            "run": lambda: reader.run([lrvx.EventTypeStatsAggregator()]),
        }
        for name, call in calls.items():
            with self.subTest(call=name):
                with self.assertRaises(lrvx.LrvxError) as caught:
                    call()
                self.assertEqual(caught.exception.code, "E_DATA_002")
                self.assertIn(f"reorder_window_ns={_WINDOW if window is None else window}",
                              str(caught.exception))
        # Nothing was handed out past the place of the late event.
        _assert_same_events(self, seen, in_order[:len(seen)])

    def test_the_default_is_ten_seconds(self):
        first, ahead, late, last = events = _trades_at(
            0, 30 * _SEC, 30 * _SEC - _WINDOW, 31 * _SEC)
        at_the_edge = self._tape("edge", events)
        self._assert_taken([at_the_edge], [first, late, ahead, last])
        self._assert_taken([at_the_edge], [first, late, ahead, last], reorder_window_ns=None)

        first, ahead, late, last = events = _trades_at(
            0, 30 * _SEC, 30 * _SEC - _WINDOW - 1, 31 * _SEC)
        past_the_edge = self._tape("past", events)
        self._assert_late([past_the_edge], [first, late, ahead, last])
        self._assert_late([past_the_edge], [first, late, ahead, last], reorder_window_ns=None)

    def test_a_window_of_ones_own(self):
        first, ahead, late, last = events = _trades_at(0, 60 * _SEC, 15 * _SEC, 61 * _SEC)
        in_order = [first, late, ahead, last]
        path = self._tape("tape", events)
        self._assert_late([path], in_order)
        self._assert_late([path], in_order, reorder_window_ns=45 * _SEC - 1)
        self._assert_taken([path], in_order, reorder_window_ns=45 * _SEC)

    def test_late_books_and_tops(self):
        ahead = ("trade", _BASE + 30 * _SEC, 1, 100.0, 1.0, 0)
        for late in (("book", _BASE + 5 * _SEC, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
                     ("top", _BASE + 5 * _SEC, 1, (99.0, 1.0), None)):
            with self.subTest(late=late[0]):
                path = self._tape(late[0], [ahead, late])
                self._assert_late([path], [late, ahead])
                self.assertEqual(_replay([path], reorder_window_ns=25 * _SEC)[0], [late, ahead])

    def test_late_is_counted_from_the_latest_event(self):
        # 6 s behind the event before it, 11 s behind the latest one.
        first, ahead, between, late = events = _trades_at(0, 30 * _SEC, 25 * _SEC, 19 * _SEC)
        path = self._tape("tape", events)
        self._assert_late([path], [first, late, between, ahead])
        self._assert_taken([path], [first, late, between, ahead], reorder_window_ns=11 * _SEC)

    def test_a_window_of_zero_takes_a_tape_in_order(self):
        events = _trades_at(0, 5, 5, 5, 6)
        self._assert_taken([self._tape("ordered", events)], events, reorder_window_ns=0)
        first, ahead, late = events = _trades_at(0, 5, 4)
        self._assert_late([self._tape("late", events)], [first, late, ahead],
                          reorder_window_ns=0)

    def test_each_tape_has_a_window_of_its_own(self):
        """A tape that lies far before the one ahead of it in `paths` is not late."""
        later = _trades_at(100 * _SEC, 101 * _SEC)
        earlier = [("trade", _BASE, 2, 50.0, 1.0, 0), ("trade", _BASE + _SEC, 2, 51.0, 1.0, 1)]
        paths = [self._tape("later", later, "ex_a"),
                 self._tape("earlier", _with_symbols(earlier, {2: 1}), "ex_b")]
        self._assert_taken(paths, earlier + later)
        self._assert_taken(paths, earlier + later, reorder_window_ns=0)

        first, ahead, late = _trades_at(0, 30 * _SEC, 5 * _SEC)
        paths.append(self._tape("late", [first, ahead, late], "ex_c"))
        self._assert_late(paths, _by_time(
            later, earlier, _with_symbols([first, late, ahead], {1: 3})))

    def test_symbols_left_out_are_never_late(self):
        foo = _trades_at(0, 5 * _SEC, 50 * _SEC)
        bar = [("trade", _BASE + at * _SEC, 2, 200.0 + at, 1.0, 0) for at in (30, 1)]
        path = os.path.join(self._tmp.name, "tape")
        # BAR runs 25 s ahead of the second FOO, then falls 49 s behind the third.
        _record_events(path, "ex", ["FOO", "BAR"], [foo[0], bar[0], foo[1], foo[2], bar[1]])
        self._assert_taken([path], foo, symbols=[1])
        self._assert_taken([path], foo, symbols=[1], reorder_window_ns=0)
        self._assert_late([path], [bar[1], bar[0]], symbols=[2])
        self._assert_late([path], _by_time(foo + bar))

    def test_a_negative_window_is_refused(self):
        path = self._tape("tape", _trades_at(0, _SEC))
        seen = []
        calls = {
            "replay_tapes": lambda window: tape_mod.replay_tapes(
                [path], **_callbacks(seen), reorder_window_ns=window),
            "MergedTapeReader": lambda window: lrvx.MergedTapeReader(
                [path], reorder_window_ns=window),
            "DataReader": lambda window: lrvx.DataReader(path, reorder_window_ns=window),
        }
        for name, call in calls.items():
            for window in (-1, -_WINDOW):
                with self.subTest(call=name, window=window):
                    with self.assertRaises(lrvx.LrvxError) as caught:
                        call(window)
                    self.assertEqual(caught.exception.code, "E_VAL_002")
                    self.assertIn(f"reorder_window_ns is negative: {window}",
                                  str(caught.exception))
        self.assertEqual(seen, [])

    def test_a_compressed_tape(self):
        # A writer sorts what it compresses, 1000 events at a time, so only an
        # event in another block than the later one stands late in the tape.
        step = 10_000_000
        block = _trades_at(*(i * step for i in range(1000)))
        ahead = ("trade", _BASE + 30 * _SEC, 1, 7.0, 1.0, 0)
        in_block = ("trade", _BASE + 5 * _SEC + 1, 1, 8.0, 1.0, 0)
        path = self._tape("same-block", [ahead, in_block, *block[:998]], compression="lz4")
        self._assert_taken([path], _by_time([ahead, in_block, *block[:998]]))

        next_block = ("trade", _BASE + 15 * _SEC, 1, 9.0, 1.0, 1)
        events = [*block[:999], ahead, next_block]
        path = self._tape("next-block", events, compression="lz4")
        self._assert_late([path], _by_time(events))
        self._assert_taken([path], _by_time(events), reorder_window_ns=15 * _SEC)

    def test_run_puts_a_late_book_in_its_place(self):
        """The ladder at the end is that of the latest snapshot, not of the
        one written last."""
        path = self._tape("tape", [
            ("book", _BASE, 1, True, [(97.0, 1.0)], [(103.0, 1.0)]),
            ("book", _BASE + 30 * _SEC, 1, True, [(99.0, 1.0)], [(101.0, 1.0)]),
            ("book", _BASE + 5 * _SEC, 1, True, [(98.0, 1.0)], [(102.0, 1.0)]),
        ])
        ladder = lrvx.BookSnapshotBinAggregator(bucket_ns=3600 * _SEC, levels=1)
        lrvx.MergedTapeReader([path], reorder_window_ns=25 * _SEC).run([ladder])
        (row,) = ladder.result()
        self.assertEqual((int(row["bid_price_raw"]), int(row["ask_price_raw"])),
                         (99_00000000, 101_00000000))

    def test_reading_into_arrays_has_no_window(self):
        first, ahead, late = events = _trades_at(0, 60 * _SEC, 15 * _SEC)
        path = self._tape("tape", events)
        for config in ({}, {"reorder_window_ns": 0}):
            with self.subTest(config=config):
                self.assertEqual(_read([path], **config), ([first, late, ahead], []))


class BacktestRunTapesTests(unittest.TestCase):
    """Acceptance: `run_tapes([t])` ≡ `run_tape(t)`.

    Both go through the same `BacktestRunner::run` pipeline; the
    multi-tape path is an adapter over `MergedTapeReader`. For a
    single-tape input the merge is a no-op (one global symbol id =
    1, events flow through unchanged), so stats must match.
    """

    def test_run_tapes_single_equals_run_tape(self):
        with tempfile.TemporaryDirectory() as d:
            t = os.path.join(d, "tape")
            base = 1_700_000_000_000_000_000
            _write_tape(t, "bybit", "BTCUSDT",
                        [(base + i * 1_000_000, 50000.0 + i, 0.1, i % 2 == 0)
                         for i in range(20)])

            reg1 = lrvx.SymbolRegistry()
            bt1 = lrvx.BacktestRunner(reg1, fee_rate=0.0,
                                       initial_capital=10000.0)
            bt1.set_strategy(lrvx.Strategy(symbols=[]))
            single = bt1.run_tape(t)

            reg2 = lrvx.SymbolRegistry()
            bt2 = lrvx.BacktestRunner(reg2, fee_rate=0.0,
                                       initial_capital=10000.0)
            bt2.set_strategy(lrvx.Strategy(symbols=[]))
            multi = bt2.run_tapes([t])

            # Both paths drove the engine through the same event sequence.
            # Stats dicts must match field-by-field.
            for key in ("total_trades", "winning_trades", "losing_trades",
                        "initial_capital", "final_capital", "total_pnl",
                        "net_pnl"):
                self.assertEqual(single[key], multi[key],
                                  f"field {key} diverged: "
                                  f"single={single[key]} multi={multi[key]}")

    def test_run_tapes_empty_paths_raises(self):
        reg = lrvx.SymbolRegistry()
        bt = lrvx.BacktestRunner(reg, fee_rate=0.0, initial_capital=10000.0)
        bt.set_strategy(lrvx.Strategy(symbols=[]))
        with self.assertRaises(Exception):
            bt.run_tapes([])

    def test_run_tapes_two_venues_runs_to_completion(self):
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "bybit")
            t2 = os.path.join(d, "binance")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "bybit", "BTCUSDT",
                        [(base + i * 1_000_000, 50000.0 + i, 0.1, True)
                         for i in range(5)])
            _write_tape(t2, "binance", "ETHUSDT",
                        [(base + 500_000 + i * 1_000_000, 3000.0 + i, 1.0, False)
                         for i in range(3)])

            reg = lrvx.SymbolRegistry()
            bt = lrvx.BacktestRunner(reg, fee_rate=0.0,
                                      initial_capital=10000.0)
            bt.set_strategy(lrvx.Strategy(symbols=[]))
            stats = bt.run_tapes([t1, t2])
            self.assertEqual(stats["initial_capital"], 10000.0)
            self.assertEqual(stats["final_capital"], 10000.0)

    # ── summary() ───────────────────────────────────────────────────────
    def test_summary_reports_inspect_totals_before_read(self):
        """`summary()` on a freshly built reader returns the same
        aggregate counts as the underlying `BinaryLogReader::inspect`
        — without forcing the caller to materialise every event."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "bybit")
            t2 = os.path.join(d, "binance")
            base = 1_700_000_000_000_000_000
            _write_tape(t1, "bybit", "BTCUSDT",
                        [(base + i * 1_000_000, 50000.0 + i, 0.1, True)
                         for i in range(5)],
                        exchange_id=1)
            _write_tape(t2, "binance", "ETHUSDT",
                        [(base + 500_000 + i * 1_000_000, 3000.0 + i, 1.0, False)
                         for i in range(3)],
                        exchange_id=2)

            mr = lrvx.MergedTapeReader([t1, t2])
            s = mr.summary()
            self.assertEqual(s["tape_count"], 2)
            self.assertEqual(s["symbol_count"], 2)
            self.assertEqual(s["total_events"], 8)
            self.assertLessEqual(s["first_event_ns"], s["last_event_ns"])

    # ── per_tape_stats() ────────────────────────────────────────────────
    def test_per_tape_stats_filled_from_manifest_at_construction(self):
        """`per_tape_stats()` must report honest trade / book counts
        immediately after construction — no `read_trades` / `read_books`
        round trip required. The values come from the recording
        manifest (`total_trades` / `total_book_updates`), which
        `BinaryLogWriter::close()` populates from `WriterStats`."""
        with tempfile.TemporaryDirectory() as d:
            t1 = os.path.join(d, "bybit")
            t2 = os.path.join(d, "binance")
            base = 1_700_000_000_000_000_000
            _write_tape(
                t1, "bybit", "BTCUSDT",
                trades=[(base + i * 1_000_000, 50000.0 + i, 0.1, True)
                        for i in range(5)],
                books=[(base + i * 2_000_000,
                        [100.0, 99.5], [1.0, 2.0],
                        [100.5, 101.0], [1.5, 2.5])
                       for i in range(3)],
                exchange_id=1,
            )
            _write_tape(
                t2, "binance", "ETHUSDT",
                trades=[(base + 500_000 + i * 1_000_000, 3000.0 + i, 1.0, False)
                        for i in range(7)],
                exchange_id=2,
            )

            mr = lrvx.MergedTapeReader([t1, t2])
            stats = mr.per_tape_stats()
            self.assertEqual(len(stats), 2)

            by_path = {s["path"]: s for s in stats}
            self.assertEqual(by_path[t1]["trades"], 5)
            self.assertEqual(by_path[t1]["books"], 3)
            self.assertEqual(by_path[t2]["trades"], 7)
            self.assertEqual(by_path[t2]["books"], 0)

    def test_per_tape_stats_stable_after_reads(self):
        """`per_tape_stats()` reflects manifest ground truth, not
        consumed-during-read counts — repeated reads (with or without
        filters) leave the numbers untouched."""
        with tempfile.TemporaryDirectory() as d:
            t = os.path.join(d, "bybit")
            base = 1_700_000_000_000_000_000
            _write_tape(
                t, "bybit", "BTCUSDT",
                trades=[(base + i * 1_000_000, 50000.0 + i, 0.1, True)
                        for i in range(4)],
                exchange_id=1,
            )

            mr = lrvx.MergedTapeReader([t])
            before = mr.per_tape_stats()[0]["trades"]
            mr.read_trades()
            mr.read_trades()
            after = mr.per_tape_stats()[0]["trades"]
            self.assertEqual(before, 4)
            self.assertEqual(after, 4)


if __name__ == "__main__":
    unittest.main()
