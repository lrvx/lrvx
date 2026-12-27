"""Tape recording / replay primitives backing ``lrvx tape``.

``.lrvx`` is lrvx's on-disk format for deterministic event capture.
This module wraps ``lrvx.DataWriter`` / ``DataReader`` (the C++
writer/reader) and ``lrvx.BinaryLogRecorderHook`` for the
``lrvx tape record`` and ``lrvx tape replay`` CLI subcommands in
:mod:`lrvx.cli`.

Trades and book updates are both written. The hook stays in C++ on the
hot path, so there's no Python callback per event.
"""
from __future__ import annotations

import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, List, Optional


@dataclass
class TapeRecorderStats:
    trades_written: int = 0
    book_updates_written: int = 0
    bytes_written: int = 0
    segments_created: int = 0
    errors: int = 0


def make_recorder_hook(
    output_dir: Path,
    *,
    max_segment_mb: int = 256,
    exchange_id: int = 0,
    compression: str = "none",
    exchange_name: str = "",
    instrument_type: str = "",
) -> Any:
    """Return a :class:`lrvx.BinaryLogRecorderHook` ready to plug
    into ``runner.set_market_data_recorder(hook)``. Writes both trades
    and book updates to ``output_dir`` via the in-tree
    ``BinaryLogWriter``.

    ``exchange_name`` and ``instrument_type`` are stamped into the
    tape's ``metadata.json`` so :class:`lrvx.MergedTapeReader` can
    key it by ``(exchange, name)`` against other tapes — leaving them
    empty produces a tape that merges into the unnamed-exchange bucket.

    Differs from subclassing :class:`lrvx.MarketDataRecorderHook` in
    three ways: no Python callback per event, raw int64 prices/quantities
    (no float64 round-trip), and book capture, not trades only.
    """
    import lrvx

    output_dir = Path(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)

    return lrvx.BinaryLogRecorderHook(
        str(output_dir),
        max_segment_mb=int(max_segment_mb),
        exchange_id=int(exchange_id),
        compression=compression,
        exchange_name=exchange_name,
        instrument_type=instrument_type,
    )


def _hook_stats_to_dataclass(stats_dict: dict) -> TapeRecorderStats:
    return TapeRecorderStats(
        trades_written=int(stats_dict.get("trades_written", 0)),
        book_updates_written=int(stats_dict.get("book_updates_written", 0)),
        bytes_written=int(stats_dict.get("bytes_written", 0)),
        segments_created=int(stats_dict.get("segments_created", 0)),
        errors=int(stats_dict.get("errors", 0)),
    )


# ── Replay helpers ──────────────────────────────────────────────────


@dataclass
class TapeStats:
    """Result of :func:`inspect_tape`."""
    path: str
    trade_count: int
    first_ts_ns: int
    last_ts_ns: int
    symbol_ids: List[int] = field(default_factory=list)
    events: dict[str, int] = field(default_factory=dict)

    @property
    def book_count(self) -> int:
        return sum(self.events.get(kind, 0)
                   for kind in ("book_snapshot", "book_delta", "book_top"))


def inspect_tape(path: str | Path) -> TapeStats:
    """Summarize every event kind in a tape without dispatching to an engine.

    First and last timestamps cover all events. ``symbol_ids`` retains
    the set of symbols seen in trades, for replay callers.
    """
    from lrvx._lrvx import _inspect_tape_native  # type: ignore[attr-defined]

    return TapeStats(**_inspect_tape_native(str(Path(path).expanduser())))


def replay_tape(
    path: str | Path,
    *,
    on_trade: Optional[Any] = None,
) -> int:
    """Iterate trades from a ``.lrvx`` directory, optionally
    invoking ``on_trade(timestamp_ns, symbol_id, price, qty, side)``
    for each row.

    Returns the number of trades dispatched. Order is exchange
    timestamp ascending — same order the engine saw them live, which
    is what makes replay-equivalence testable.
    """
    import lrvx

    reader = lrvx.DataReader(str(path))
    trades = reader.read_trades()
    n = int(trades.size)
    if on_trade is None or n == 0:
        return n
    for row in trades:
        on_trade(
            int(row["exchange_ts_ns"]),
            int(row["symbol_id"]),
            float(row["price_raw"]) / 1e8,
            float(row["qty_raw"]) / 1e8,
            int(row["side"]),
        )
    return n


@dataclass
class TapeDiff:
    """Result of :func:`diff_tapes`. Counts without a kind remain trade counts."""

    left_path: str
    right_path: str
    left_count: int
    right_count: int
    first_divergence_index: Optional[int]
    mismatches: List[dict] = field(default_factory=list)
    equal: bool = False
    left_events: dict[str, int] = field(default_factory=dict)
    right_events: dict[str, int] = field(default_factory=dict)

    def to_dict(self) -> dict:
        return {
            "left_path": self.left_path,
            "right_path": self.right_path,
            "left_count": self.left_count,
            "right_count": self.right_count,
            "left_events": self.left_events,
            "right_events": self.right_events,
            "first_divergence_index": self.first_divergence_index,
            "mismatches": list(self.mismatches),
            "equal": self.equal,
        }


def diff_tapes(
    left: str | Path,
    right: str | Path,
    *,
    max_mismatches: int = 16,
    field_tolerance_ns: int = 0,
) -> TapeDiff:
    """Compare all tape events in reader order, with books matched level by level.

    ``field_tolerance_ns`` allows exchange-timestamp jitter. The mismatch cap
    limits stored details without limiting the events examined. Zero keeps
    all mismatches. A missing directory raises an error.
    """
    from lrvx._lrvx import _tape_diff_native  # type: ignore[attr-defined]

    left = Path(left).expanduser()
    right = Path(right).expanduser()

    raw = _tape_diff_native(
        left=str(left),
        right=str(right),
        max_mismatches=int(max_mismatches),
        field_tolerance_ns=int(field_tolerance_ns),
    )
    return TapeDiff(
        left_path=raw["left_path"],
        right_path=raw["right_path"],
        left_count=int(raw["left_count"]),
        right_count=int(raw["right_count"]),
        first_divergence_index=raw["first_divergence_index"],
        mismatches=list(raw["mismatches"]),
        equal=bool(raw["equal"]),
        left_events=dict(raw["left_events"]),
        right_events=dict(raw["right_events"]),
    )


@dataclass
class MultiTapeStats:
    """Result of :func:`replay_tapes`. ``trades`` / ``books`` are totals
    across all tapes after merge-sort; ``tapes`` is a per-tape
    contribution list: ``{path, trades, books, first_event_ns,
    last_event_ns}`` — useful for debugging "one of the tapes is empty"."""

    trades: int = 0
    books: int = 0
    tapes: List[dict] = field(default_factory=list)


def replay_tapes(
    paths: List[str | Path],
    *,
    on_trade: Optional[Any] = None,
    on_book: Optional[Any] = None,
    on_book_top: Optional[Any] = None,
    from_ns: Optional[int] = None,
    to_ns: Optional[int] = None,
    symbols: Optional[List[int]] = None,
) -> MultiTapeStats:
    """Replay the merged event stream from N ``.lrvx`` directories.

    Symbols are rekeyed into a global id space keyed by
    ``(metadata.exchange, name)``. Events emit in ``exchange_ts_ns``
    order; ties break by ``paths`` order.

    Callbacks (any may be ``None``):

      ``on_trade(ts_ns, global_symbol_id, price, qty, side)``
      ``on_book(ts_ns, global_symbol_id, is_snapshot, bids, asks)``
        — ``bids`` / ``asks`` are lists of ``(price, qty)`` tuples.
        Snapshots and deltas only.
      ``on_book_top(ts_ns, global_symbol_id, bid, ask)``
        — a top-of-book frame; ``bid`` / ``ask`` are ``(price, qty)``, or
        ``None`` for an empty side. Tops are skipped when it is ``None``.
    """
    import lrvx

    paths = [str(Path(p).expanduser()) for p in paths]
    reader = lrvx.MergedTapeReader(
        paths,
        from_ns=from_ns,
        to_ns=to_ns,
        symbols=symbols,
    )

    trades = reader.read_trades()
    headers, levels = reader.read_books()

    if on_trade is not None and trades.size:
        for row in trades:
            on_trade(
                int(row["exchange_ts_ns"]),
                int(row["symbol_id"]),
                float(row["price_raw"]) / 1e8,
                float(row["qty_raw"]) / 1e8,
                int(row["side"]),
            )

    def _level(i: int):
        return (float(levels[i]["price_raw"]) / 1e8,
                float(levels[i]["qty_raw"]) / 1e8)

    if (on_book is not None or on_book_top is not None) and headers.size:
        for h in headers:
            offset = int(h["level_offset"])
            n_bid = int(h["bid_count"])
            n_ask = int(h["ask_count"])
            if int(h["event_type"]) == 6:
                # A top-of-book frame: on_book takes a bool, so it goes to
                # on_book_top, one level or None per side.
                if on_book_top is not None:
                    on_book_top(
                        int(h["exchange_ts_ns"]),
                        int(h["symbol_id"]),
                        _level(offset) if n_bid else None,
                        _level(offset + n_bid) if n_ask else None,
                    )
                continue
            if on_book is None:
                continue
            bids = [
                (float(levels[offset + i]["price_raw"]) / 1e8,
                 float(levels[offset + i]["qty_raw"]) / 1e8)
                for i in range(n_bid)
            ]
            asks = [
                (float(levels[offset + n_bid + i]["price_raw"]) / 1e8,
                 float(levels[offset + n_bid + i]["qty_raw"]) / 1e8)
                for i in range(n_ask)
            ]
            on_book(
                int(h["exchange_ts_ns"]),
                int(h["symbol_id"]),
                int(h["event_type"]) == 2,
                bids,
                asks,
            )

    return MultiTapeStats(
        trades=int(trades.size),
        books=int(headers.size),
        tapes=list(reader.per_tape_stats()),
    )


__all__ = [
    "TapeRecorderStats",
    "TapeStats",
    "TapeDiff",
    "MultiTapeStats",
    "make_recorder_hook",
    "inspect_tape",
    "replay_tape",
    "replay_tapes",
    "diff_tapes",
]
