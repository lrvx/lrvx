#!/usr/bin/env python3
"""
scripts/cross_binding_parity.py

Cross-binding parity check. Runs the same indicators on the same inputs
through Python and Node, and asserts the outputs agree to 1e-9.

CI gate: blocking. Drift between bindings on identical math is a bug — the
unified-source-of-truth refactor should make these tautologies, but the
test is here to catch regressions if anyone re-introduces parallel
implementations.

Run from repo root:
    PYTHONPATH=build/python python3 scripts/cross_binding_parity.py
"""

from __future__ import annotations

import json
import math
import os
import subprocess
import sys
from itertools import zip_longest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
NODE_DIR = REPO / "node"
NODE_BIN = "node"


def run_node(script: str) -> dict:
    """Run a JS snippet that prints one JSON line; return parsed dict."""
    res = subprocess.run(
        [NODE_BIN, "-e", script],
        capture_output=True,
        text=True,
        cwd=str(NODE_DIR),
        timeout=60,
    )
    if res.returncode != 0:
        raise RuntimeError(f"node failed: {res.stderr}")
    last = res.stdout.strip().splitlines()[-1]
    return json.loads(last)


MISSING = "<missing>"


def differences(where: str, py, js):
    """Yield one line for every value that differs between two nested
    structures of lists and dicts, naming its place and both values."""
    if isinstance(py, list) and isinstance(js, list):
        for i, (a, b) in enumerate(zip_longest(py, js, fillvalue=MISSING)):
            yield from differences(f"{where}[{i}]", a, b)
    elif isinstance(py, dict) and isinstance(js, dict):
        for key in {**py, **js}:
            yield from differences(
                f"{where}.{key}", py.get(key, MISSING), js.get(key, MISSING)
            )
    elif py != js:
        yield f"{where}: py={py!r}  js={js!r}"


# The readers' rows under the names Node gives the fields, so that both sides
# compare key by key. Both scale the fixed-point values by the same division,
# so equal records give equal doubles.


def trade_rows(trades) -> list:
    return [
        {
            "exchangeTsNs": int(t["exchange_ts_ns"]),
            "recvTsNs": int(t["recv_ts_ns"]),
            "price": int(t["price_raw"]) / 1e8,
            "qty": int(t["qty_raw"]) / 1e8,
            "tradeId": float(t["trade_id"]),
            "symbolId": int(t["symbol_id"]),
            "side": "buy" if t["side"] == 0 else "sell",
        }
        for t in trades
    ]


def _book_header(h) -> dict:
    return {
        "exchangeTsNs": int(h["exchange_ts_ns"]),
        "recvTsNs": int(h["recv_ts_ns"]),
        "seq": int(h["seq"]),
        "symbolId": int(h["symbol_id"]),
        "eventType": int(h["event_type"]),
    }


def bbo_rows(bbos) -> list:
    return [
        {
            **_book_header(b),
            "bidPrice": int(b["bid_price_raw"]) / 1e8,
            "bidQty": int(b["bid_qty_raw"]) / 1e8,
            "askPrice": int(b["ask_price_raw"]) / 1e8,
            "askQty": int(b["ask_qty_raw"]) / 1e8,
        }
        for b in bbos
    ]


def book_rows(headers, levels) -> list:
    def side(start: int, n: int) -> list:
        return [
            {"price": int(v["price_raw"]) / 1e8, "qty": int(v["qty_raw"]) / 1e8}
            for v in levels[start : start + n]
        ]

    rows = []
    for h in headers:
        first_bid = int(h["level_offset"])
        first_ask = first_bid + int(h["bid_count"])
        rows.append(
            {
                **_book_header(h),
                "bids": side(first_bid, int(h["bid_count"])),
                "asks": side(first_ask, int(h["ask_count"])),
            }
        )
    return rows


def main() -> int:
    import numpy as np

    sys.path.insert(0, str(REPO / "build" / "python"))
    try:
        import lrvx  # noqa
    except ImportError as e:
        print(f"error: cannot import lrvx: {e}", file=sys.stderr)
        return 1

    rng = np.random.default_rng(42)
    prices = rng.uniform(100.0, 200.0, 50).tolist()
    spread = rng.uniform(0.5, 5.0, 50)
    high = (np.array(prices) + spread).tolist()
    low = (np.array(prices) - spread).tolist()
    close = prices

    # Cases: (indicator_name, py_call, js_call_template, atol)
    # JS template uses prices/high/low/close from a JS-side fixture below.
    js_setup = (
        f"const lrvx = require('.');\n"
        f"const prices = {prices};\n"
        f"const high = {high};\n"
        f"const low = {low};\n"
        f"const close = {close};\n"
    )

    cases = [
        ("EMA(10)",
         lambda: list(lrvx.EMA(10).compute(np.array(prices))),
         "const out = Array.from(new lrvx.EMA(10).compute(new Float64Array(prices)));"),
        ("SMA(10)",
         lambda: list(lrvx.SMA(10).compute(np.array(prices))),
         "const out = Array.from(new lrvx.SMA(10).compute(new Float64Array(prices)));"),
        ("RSI(14)",
         lambda: list(lrvx.RSI(14).compute(np.array(prices))),
         "const out = Array.from(new lrvx.RSI(14).compute(new Float64Array(prices)));"),
        ("ATR(14)",
         lambda: list(lrvx.ATR(14).compute(np.array(high), np.array(low), np.array(close))),
         "const out = Array.from(new lrvx.ATR(14).compute("
         "new Float64Array(high), new Float64Array(low), new Float64Array(close)));"),
        ("CCI(20)",
         lambda: list(lrvx.CCI(20).compute(np.array(high), np.array(low), np.array(close))),
         "const out = Array.from(new lrvx.CCI(20).compute("
         "new Float64Array(high), new Float64Array(low), new Float64Array(close)));"),
        ("DEMA(10)",
         lambda: list(lrvx.DEMA(10).compute(np.array(prices))),
         "const out = Array.from(new lrvx.DEMA(10).compute(new Float64Array(prices)));"),
        ("Skewness(10)",
         lambda: list(lrvx.Skewness(10).compute(np.array(prices))),
         "const out = Array.from(new lrvx.Skewness(10).compute(new Float64Array(prices)));"),
    ]

    ok = 0
    bad = 0
    for name, py_fn, js_call in cases:
        py_out = py_fn()
        js_out = run_node(
            js_setup
            + js_call
            + "\nprocess.stdout.write(JSON.stringify(out));"
        )
        # Replace NaN-like values consistently
        py_arr = np.array([v if (v is not None and math.isfinite(v)) else math.nan for v in py_out])
        js_arr = np.array([v if (v is not None and math.isfinite(v)) else math.nan for v in js_out])
        if py_arr.shape != js_arr.shape:
            print(f"  FAIL  {name}: shape mismatch py={py_arr.shape} js={js_arr.shape}")
            bad += 1
            continue
        nan_py = np.isnan(py_arr)
        nan_js = np.isnan(js_arr)
        if not np.array_equal(nan_py, nan_js):
            print(f"  FAIL  {name}: NaN mask mismatch")
            bad += 1
            continue
        valid = ~nan_py
        if valid.any():
            close_ok = np.allclose(py_arr[valid], js_arr[valid], atol=1e-9, rtol=1e-9)
            if not close_ok:
                worst = float(np.max(np.abs(py_arr[valid] - js_arr[valid])))
                print(f"  FAIL  {name}: max abs diff = {worst:.3e}")
                bad += 1
                continue
        print(f"  ok    {name}: parity within 1e-9")
        ok += 1

    # ── on_bar callback parity: Python and Node strategies must observe
    #    identical OHLC values when fed the same bars.
    print("\n  on_bar callback parity (Python vs Node):")
    bars_n = 8
    bar_open  = [100.0 + i * 1.5 for i in range(bars_n)]
    bar_high  = [o + 0.7 for o in bar_open]
    bar_low   = [o - 0.7 for o in bar_open]
    bar_close = [o + 0.3 for o in bar_open]
    bar_vol   = [10.0 for _ in range(bars_n)]
    bar_start = [i * 1_000_000_000 for i in range(bars_n)]
    bar_end   = [(i + 1) * 1_000_000_000 for i in range(bars_n)]

    # Python: subclass lrvx.Strategy, capture each bar
    reg_py = lrvx.SymbolRegistry()
    sym_py = reg_py.add_symbol("test", "TST", tick_size=0.01)
    captured_py = []

    class _BarCapture(lrvx.Strategy):
        def on_bar(self, ctx, bar):
            captured_py.append((bar.open, bar.high, bar.low, bar.close))

    strat_py = _BarCapture([sym_py])
    bt_py = lrvx.BacktestRunner(reg_py, fee_rate=0.0, initial_capital=10_000.0)
    bt_py.set_strategy(strat_py)
    bt_py.run_bars(
        np.array(bar_start, dtype=np.int64),
        np.array(bar_end,   dtype=np.int64),
        np.array(bar_open,  dtype=np.float64),
        np.array(bar_high,  dtype=np.float64),
        np.array(bar_low,   dtype=np.float64),
        np.array(bar_close, dtype=np.float64),
        np.array(bar_vol,   dtype=np.float64),
        "TST",
    )

    # Node: same flow, capture from JS strategy.onBar
    starts_js = [i * 1_000_000_000 for i in range(bars_n)]
    ends_js   = [(i + 1) * 1_000_000_000 for i in range(bars_n)]
    js_bars = (
        "const lrvx = require('.');\n"
        "const reg = new lrvx.SymbolRegistry();\n"
        "const sym = reg.addSymbol('test', 'TST', 0.01);\n"
        f"const startNs = new BigInt64Array({starts_js}.map(BigInt));\n"
        f"const endNs   = new BigInt64Array({ends_js}.map(BigInt));\n"
        f"const op = new Float64Array({bar_open});\n"
        f"const hi = new Float64Array({bar_high});\n"
        f"const lo = new Float64Array({bar_low});\n"
        f"const cl = new Float64Array({bar_close});\n"
        f"const vo = new Float64Array({bar_vol});\n"
        "const captured = [];\n"
        "const strat = { symbols: [sym], "
        "  onBar: (ctx, bar, em) => captured.push([bar.open, bar.high, bar.low, bar.close]) };\n"
        "const bt = new lrvx.BacktestRunner(reg, 0.0, 10000.0);\n"
        "bt.setStrategy(strat);\n"
        "bt.runBars(startNs, endNs, op, hi, lo, cl, vo, 'TST');\n"
        "process.stdout.write(JSON.stringify(captured));\n"
    )
    js_out = run_node(js_bars)

    py_arr = np.array(captured_py)
    js_arr = np.array(js_out)
    bar_pass = (py_arr.shape == js_arr.shape) and np.allclose(py_arr, js_arr, atol=1e-9)
    if bar_pass:
        print(f"  ok    on_bar: {len(captured_py)} bars, OHLC parity within 1e-9")
        ok += 1
    else:
        print(f"  FAIL  on_bar: py shape={py_arr.shape} js shape={js_arr.shape}")
        if py_arr.shape == js_arr.shape:
            worst = float(np.max(np.abs(py_arr - js_arr)))
            print(f"          max abs diff = {worst:.3e}")
        bad += 1

    # ── Bar aggregation parity: same trades through aggregate_time_bars
    #    (Python, pybind11) and aggregateTimeBars (Node, the shared C ABI
    #    batch aggregator) must return the same NUMBER of bars, not just
    #    numerically-close bars where they happen to overlap. Python used to
    #    always append the trailing bar still open when the trade array ran
    #    out; the C ABI path every other binding goes through never did, so
    #    Python silently returned one more bar than everyone else on
    #    identical input. This is a regression test for that gap, not just
    #    the indicator-style value check above.
    print("\n  Bar aggregation parity (Python vs Node):")
    n_trades = 40
    ts_bars = [i * 1_000_000_000 for i in range(n_trades)]  # one trade/sec
    px_bars = [100.0 + i for i in range(n_trades)]
    qty_bars = [1.0 for _ in range(n_trades)]
    ib_bars = [1 for _ in range(n_trades)]

    # Node's aggregateTimeBars scales OHLC to double on the way out
    # (node/src/aggregators.h); Python's aggregate_time_bars returns raw
    # fixed-point int64 (PyExtBar's *_raw fields, scale 1e8). Divide
    # Python's raw fields the same way before comparing so a real content
    # mismatch isn't masked by a units mismatch.
    price_scale = 1e8
    py_bars = lrvx.aggregate_time_bars(
        np.array(ts_bars, dtype=np.int64), np.array(px_bars, dtype=np.float64),
        np.array(qty_bars, dtype=np.float64), np.array(ib_bars, dtype=np.uint8),
        1.0,
    )
    py_bar_rows = [
        [r["open_raw"] / price_scale, r["high_raw"] / price_scale,
         r["low_raw"] / price_scale, r["close_raw"] / price_scale]
        for r in py_bars
    ]

    js_bars_script = (
        "const lrvx = require('.');\n"
        # aggregateTimeBars takes its timestamp column either way; a
        # Float64Array is enough for the small readings built above.
        f"const ts = new Float64Array({ts_bars});\n"
        f"const px = new Float64Array({px_bars});\n"
        f"const qty = new Float64Array({qty_bars});\n"
        f"const ib = new Uint8Array({ib_bars});\n"
        "const bars = lrvx.aggregateTimeBars(ts, px, qty, ib, 1.0);\n"
        "process.stdout.write(JSON.stringify(bars.map("
        "b => [b.open, b.high, b.low, b.close])));\n"
    )
    js_bar_rows = run_node(js_bars_script)

    py_bar_arr = np.array(py_bar_rows)
    js_bar_arr = np.array(js_bar_rows)
    if py_bar_arr.shape != js_bar_arr.shape:
        print(f"  FAIL  bar count: py={len(py_bar_rows)}  js={len(js_bar_rows)}")
        bad += 1
    elif not np.allclose(py_bar_arr, js_bar_arr, atol=1e-9, rtol=1e-9):
        worst = float(np.max(np.abs(py_bar_arr - js_bar_arr)))
        print(f"  FAIL  bar contents differ between Python and Node: max abs diff = {worst:.3e}")
        bad += 1
    else:
        print(f"  ok    bar aggregation: {len(py_bar_rows)} bars, "
              f"count and OHLC identical")
        ok += 1

    # ── DataReader parity: read_book_updates / read_bbo / read_trades
    #    + their *_from variants must return identical rows, field by field,
    #    between Python and Node on the same .lrvx dataset.
    print("\n  DataReader parity (Python vs Node):")
    sample = REPO / "demo" / "data"
    if not sample.exists():
        print(f"  SKIP  DataReader parity: {sample} not present")
    else:
        # Python side
        reader_py = lrvx.DataReader(str(sample))
        py_count_total = reader_py.count()

        py_book_h, py_book_l = reader_py.read_book_updates()
        py_bbo                = reader_py.read_bbo()
        py_trades             = reader_py.read_trades()

        # Pick a midpoint timestamp from book updates (if any) to test *_from
        if len(py_book_h) >= 2:
            mid_ts = int(py_book_h[len(py_book_h) // 2]["exchange_ts_ns"])
        else:
            mid_ts = 0

        py_book_from_h, py_book_from_l = reader_py.read_book_updates_from(mid_ts)
        py_bbo_from       = reader_py.read_bbo_from(mid_ts)
        py_trades_from    = reader_py.read_trades_from(mid_ts)

        # Node side: emit every row. The Node binding now links lz4
        # itself (see node/CMakeLists.txt), so compressed demo segments work
        # on every platform. mid_ts is passed as BigInt — JS Numbers are
        # float64 and silently round nanosecond timestamps past 2^53. For the
        # same reason the BigInt clock readings come back as strings.
        node_script = (
            f"const lrvx = require('.');\n"
            f"const r = new lrvx.DataReader({json.dumps(str(sample))});\n"
            f"const out = {{\n"
            f"  count: r.count,\n"
            f"  trades: r.readTrades(), bbo: r.readBBO(), book: r.readBookUpdates(),\n"
            f"  tradesFrom: r.readTradesFrom({mid_ts}n),\n"
            f"  bboFrom: r.readBBOFrom({mid_ts}n),\n"
            f"  bookFrom: r.readBookUpdatesFrom({mid_ts}n),\n"
            f"}};\n"
            f"process.stdout.write(JSON.stringify(out,\n"
            f"  (k, v) => typeof v === 'bigint' ? v.toString() : v));\n"
        )
        node_out = run_node(node_script)

        py_out = {
            "count":      py_count_total,
            "trades":     trade_rows(py_trades),
            "bbo":        bbo_rows(py_bbo),
            "book":       book_rows(py_book_h, py_book_l),
            "tradesFrom": trade_rows(py_trades_from),
            "bboFrom":    bbo_rows(py_bbo_from),
            "bookFrom":   book_rows(py_book_from_h, py_book_from_l),
        }
        all_match = True
        for name, py_v in py_out.items():
            js_v = node_out[name]
            if name != "count":
                for row in js_v:
                    for key in ("exchangeTsNs", "recvTsNs"):
                        row[key] = int(row[key])
                    # Node's tradeId is a number (a double), so ids above
                    # 2^53 can only be compared to that precision.
                    if "tradeId" in row:
                        row["tradeId"] = float(row["tradeId"])
                if len(py_v) != len(js_v):
                    print(f"  FAIL  DataReader.{name} rows: py={len(py_v)}  js={len(js_v)}")
            found = list(differences(f"DataReader.{name}", py_v, js_v))
            if found:
                all_match = False
                for line in found[:5]:
                    print(f"  FAIL  {line}")
                if len(found) > 5:
                    print(f"        ... and {len(found) - 5} more")
        if all_match:
            rows = ", ".join(f"{len(v)} {k}" for k, v in py_out.items() if k != "count")
            print(f"  ok    DataReader: every value matches ({rows})")
            ok += 1
        else:
            bad += 1

    print(f"\n{ok} passed, {bad} failed")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
