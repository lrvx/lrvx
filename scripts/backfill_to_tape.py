#!/usr/bin/env python3
"""Historical-data backfill into a `.lrvx` tape.

The canonical `lrvx tape record` CLI captures live data. For
historical backfill (anything before the recorder was running)
ccxt's `fetch_ohlcv` / `fetch_trades` paginates depending on the
exchange. This script wraps that loop and feeds the rows through
`lrvx.Runner` + `MarketDataRecorderHook` so the result is a
plain `.lrvx` directory — same format as a live recording.

Usage:
  python3 scripts/backfill_to_tape.py \\
      --exchange bitget --symbol BTC/USDT --type klines \\
      --from 2026-04-01 --to 2026-04-08 \\
      --out ./tapes/bitget-btc-apr-week-1

Status code:
  0 — success
  1 — argument error or recorder write error
  2 — exchange / network error or no data returned for range
  3 — quota cap exceeded (set --max-records to allow more)

CCXT is needed only by this script, not by lrvx itself.
"""
from __future__ import annotations

import argparse
import json
import sys
import time
from datetime import datetime, timezone


def _parse_dt(s: str) -> int:
    """Accept either an ISO-ish date / datetime or a unix-ms integer."""
    s = s.strip()
    if s.isdigit():
        return int(s)
    fmts = ("%Y-%m-%dT%H:%M:%S", "%Y-%m-%d %H:%M:%S", "%Y-%m-%d")
    for fmt in fmts:
        try:
            dt = datetime.strptime(s, fmt).replace(tzinfo=timezone.utc)
            return int(dt.timestamp() * 1000)
        except ValueError:
            continue
    raise ValueError(f"cannot parse timestamp {s!r}")


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--exchange", required=True,
                   help="ccxt exchange id (bitget, binance, bybit, ...)")
    p.add_argument("--symbol", required=True, help="symbol, e.g. BTC/USDT")
    p.add_argument("--type", default="klines",
                   choices=("klines", "trades"),
                   help="what to fetch — `klines` (1m bars) or `trades`")
    p.add_argument("--from", dest="from_", required=True,
                   help="start date / time (ISO or unix-ms)")
    p.add_argument("--to", required=True,
                   help="end date / time (ISO or unix-ms)")
    p.add_argument("--out", required=True,
                   help="output `.lrvx` directory")
    p.add_argument("--max-records", type=int, default=1_000_000,
                   help="refuse to start if estimated records exceed cap")
    p.add_argument("--timeframe", default="1m",
                   help="kline timeframe (only used for --type=klines)")
    args = p.parse_args()

    try:
        import ccxt  # type: ignore
    except ImportError:
        print(json.dumps({
            "error": "ccxt is not installed. Install with `pip install ccxt`."
        }))
        return 2

    try:
        import lrvx  # type: ignore
        from lrvx.tape import make_recorder_hook  # type: ignore
    except ImportError as exc:
        print(json.dumps({
            "error": f"lrvx import failed: {exc}. "
                     f"Install with `pip install lrvx`."
        }))
        return 2

    try:
        from_ms = _parse_dt(args.from_)
        to_ms = _parse_dt(args.to)
    except ValueError as exc:
        print(json.dumps({"error": str(exc)}))
        return 1

    if to_ms <= from_ms:
        print(json.dumps({"error": "--to must be greater than --from"}))
        return 1

    # Cheap pre-flight estimate so the user doesn't burn quota by accident.
    duration_minutes = (to_ms - from_ms) / 60_000
    if args.type == "klines":
        estimated = int(duration_minutes / _timeframe_minutes(args.timeframe))
    else:
        # Trades vary wildly; assume 1/sec average. The exchange's actual
        # rate is whatever it is; this is just a sanity cap.
        estimated = int((to_ms - from_ms) / 1000)
    if estimated > args.max_records:
        print(json.dumps({
            "error": (f"estimated {estimated} records exceeds --max-records "
                      f"{args.max_records}. Raise the cap explicitly to proceed.")
        }))
        return 3

    ex_class = getattr(ccxt, args.exchange, None)
    if ex_class is None:
        print(json.dumps({"error": f"unknown ccxt exchange: {args.exchange}"}))
        return 1
    ex = ex_class({"enableRateLimit": True})

    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol(args.exchange,
                               args.symbol.replace("/", ""), tick_size=0.01)
    rec = make_recorder_hook(args.out, max_segment_mb=64)
    runner = lrvx.Runner(registry, on_signal=lambda s: None)
    runner.set_market_data_recorder(rec)
    runner.start()

    http_calls = 0
    cursor = from_ms
    error: str | None = None
    first_ts_ms: int | None = None
    last_ts_ms: int | None = None
    possible_gaps: list[int] = []
    max_page_len = 0
    last_written_ts: int | None = None
    seen_ids_at_ts: set[str] = set()
    seen_no_id_at_ts = 0
    empty_step_ms = 3_600_000
    if args.type == "klines":
        empty_step_ms = max(empty_step_ms, int(_timeframe_minutes(args.timeframe) * 60_000))

    def _finish_recorder() -> dict:
        runner.stop()
        rec.close()
        raw = rec.stats() if callable(getattr(rec, "stats", None)) else getattr(rec, "stats", None)
        return dict(raw) if raw else {}

    try:
        if args.type == "klines":
            while cursor < to_ms:
                bars = ex.fetch_ohlcv(args.symbol, args.timeframe,
                                       since=cursor, limit=1000)
                http_calls += 1
                if not bars:
                    cursor += empty_step_ms
                    if cursor < to_ms:
                        time.sleep(ex.rateLimit / 1000)
                    continue
                new_in_page = 0
                saw_after_end = False
                for ts_ms, _o, _h, _l, c, v in bars:
                    ts_ms = int(ts_ms)
                    if ts_ms >= to_ms:
                        saw_after_end = True
                        continue
                    if ts_ms < from_ms or (last_written_ts is not None and ts_ms <= last_written_ts):
                        continue
                    runner.on_trade(sym, price=float(c), qty=float(v),
                                    is_buy=True, ts_ns=ts_ms * 1_000_000)
                    last_written_ts = ts_ms
                    if first_ts_ms is None:
                        first_ts_ms = ts_ms
                    last_ts_ms = ts_ms
                    new_in_page += 1
                if saw_after_end:
                    break
                last_ts = int(bars[-1][0])
                cursor = max(cursor, last_ts) + 1
                if cursor < to_ms and (new_in_page > 0 or last_ts < to_ms):
                    time.sleep(ex.rateLimit / 1000)
        else:
            while cursor < to_ms:
                trades = ex.fetch_trades(args.symbol, since=cursor, limit=1000)
                http_calls += 1
                if not trades:
                    cursor += empty_step_ms
                    if cursor < to_ms:
                        time.sleep(ex.rateLimit / 1000)
                    continue
                if len(trades) > max_page_len:
                    max_page_len = len(trades)
                new_in_page = 0
                saw_after_end = False
                skip_no_id = seen_no_id_at_ts
                for t in trades:
                    ts_ms = int(t["timestamp"])
                    if ts_ms >= to_ms:
                        saw_after_end = True
                        continue
                    if ts_ms < from_ms:
                        continue
                    if last_written_ts is not None and ts_ms < last_written_ts:
                        continue
                    tid = t.get("id")
                    has_id = tid is not None and str(tid) != ""
                    if last_written_ts is not None and ts_ms == last_written_ts:
                        if has_id:
                            if str(tid) in seen_ids_at_ts:
                                continue
                        elif skip_no_id > 0:
                            skip_no_id -= 1
                            continue
                    runner.on_trade(sym, price=float(t["price"]),
                                    qty=float(t["amount"]),
                                    is_buy=(t.get("side") == "buy"),
                                    ts_ns=ts_ms * 1_000_000)
                    if last_written_ts is None or ts_ms > last_written_ts:
                        last_written_ts = ts_ms
                        seen_ids_at_ts = set()
                        seen_no_id_at_ts = 0
                        skip_no_id = 0
                    if has_id:
                        seen_ids_at_ts.add(str(tid))
                    else:
                        seen_no_id_at_ts += 1
                    if first_ts_ms is None:
                        first_ts_ms = ts_ms
                    last_ts_ms = ts_ms
                    new_in_page += 1
                if saw_after_end:
                    break
                last_ts = int(trades[-1].get("timestamp", cursor))
                if new_in_page == 0:
                    if len(trades) > 1 and len(trades) >= max_page_len:
                        possible_gaps.append(last_ts)
                    cursor = max(cursor, last_ts) + 1
                else:
                    cursor = max(cursor, last_written_ts if last_written_ts is not None else last_ts)
                if cursor < to_ms:
                    time.sleep(ex.rateLimit / 1000)
    except Exception as exc:
        error = f"{type(exc).__name__}: {exc}"

    stats = _finish_recorder()
    written = int(stats.get("trades_written", 0))
    errors = int(stats.get("errors", 0))

    if error is not None:
        print(json.dumps({
            "error": error,
            "written_records": written,
            "http_calls_made": http_calls,
            "first_ts_ms": first_ts_ms,
            "last_ts_ms": last_ts_ms,
            "possible_gaps": possible_gaps,
            "stats": stats,
        }))
        return 2

    if errors > 0:
        print(json.dumps({
            "error": f"recorder could not write {errors} record(s)",
            "written_records": written,
            "http_calls_made": http_calls,
            "out_path": args.out,
            "exchange": args.exchange,
            "symbol": args.symbol,
            "type": args.type,
            "from_ms": from_ms,
            "to_ms": to_ms,
            "first_ts_ms": first_ts_ms,
            "last_ts_ms": last_ts_ms,
            "possible_gaps": possible_gaps,
            "stats": stats,
        }))
        return 1

    if written == 0:
        print(json.dumps({
            "error": "the exchange returned no data for this range",
            "written_records": 0,
            "http_calls_made": http_calls,
            "out_path": args.out,
            "exchange": args.exchange,
            "symbol": args.symbol,
            "type": args.type,
            "from_ms": from_ms,
            "to_ms": to_ms,
            "stats": stats,
        }))
        return 2

    print(json.dumps({
        "written_records": written,
        "http_calls_made": http_calls,
        "out_path": args.out,
        "exchange": args.exchange,
        "symbol": args.symbol,
        "type": args.type,
        "from_ms": from_ms,
        "to_ms": to_ms,
        "first_ts_ms": first_ts_ms,
        "last_ts_ms": last_ts_ms,
        "possible_gaps": possible_gaps,
        "stats": stats,
    }))
    return 0


def _timeframe_minutes(tf: str) -> float:
    units = {"m": 1, "h": 60, "d": 1440}
    if not tf:
        return 1
    suffix = tf[-1]
    n = int(tf[:-1]) if suffix in units else int(tf)
    return n * units.get(suffix, 1)


if __name__ == "__main__":
    sys.exit(main())
