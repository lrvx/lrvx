"""Subprocess worker invoked by ``run_backtest`` in
``mcp/lrvx_mcp/tools/runtime.py``.

Lives in its own file (and is invoked by absolute path) so the parent
MCP process can cap CPU / RSS / output-size before user-supplied
strategy code starts running. POSIX rlimits are applied here, before
the user code is exec'd; on platforms without ``resource`` we run
without them and rely on the wall-clock timeout from the parent.

Output contract: writes a single JSON object to ``--out``:

    {
      "status": "ok" | "error",
      "stats": {...} | null,
      "error": str | null,
      "stdout": str
    }

The parent reads this file regardless of exit code so it can surface
a structured error even when a non-zero exit happened (segfault,
OOM, etc.).
"""
from __future__ import annotations

import argparse
import io
import json
import math
import os
import sys
import traceback
from contextlib import redirect_stdout
from pathlib import Path


def _apply_rlimits(cpu_seconds: int, rss_bytes: int, fsize_bytes: int) -> None:
    try:
        import resource  # POSIX-only
    except ImportError:
        return  # Windows: parent's wall-clock timeout is the only guard.

    try:
        resource.setrlimit(resource.RLIMIT_CPU, (cpu_seconds, cpu_seconds))
    except (ValueError, OSError):
        pass
    # RLIMIT_AS bounds total virtual memory; RLIMIT_RSS is Linux-only, so
    # RLIMIT_DATA is the fallback. On macOS, both calls raise ValueError
    # ("current limit exceeds maximum limit") for any rss_bytes below the
    # kernel's hard ceiling -- there is no lower memory rlimit to set on
    # this platform, full stop. That used to be swallowed by `except:
    # continue` with no trace anywhere, so a memory-hungry strategy ran
    # completely unbounded (RLIMIT_CPU still applies and eventually kills
    # a CPU-bound runaway, but a memory leak that barely uses CPU would
    # not trip it) and nothing in the response said so.
    memory_limited = False
    for limit_name in ("RLIMIT_AS", "RLIMIT_DATA"):
        if hasattr(resource, limit_name):
            try:
                resource.setrlimit(getattr(resource, limit_name),
                                    (rss_bytes, rss_bytes))
                memory_limited = True
                break
            except (ValueError, OSError):
                continue
    if not memory_limited:
        sys.stderr.write(
            "worker: no memory rlimit could be applied on this platform "
            f"(tried RLIMIT_AS, RLIMIT_DATA for {rss_bytes} bytes); "
            "the backtest runs with unbounded memory. Only the CPU-time "
            "and output-size limits are enforced here.\n"
        )
    try:
        resource.setrlimit(resource.RLIMIT_FSIZE, (fsize_bytes, fsize_bytes))
    except (ValueError, OSError):
        pass


def _csv_timestamp(text: str) -> int:
    whole, dot, fraction = text.partition(".")
    if dot and (not fraction or fraction.strip("0")):
        raise ValueError("expected an integer timestamp")
    digits = whole[1:] if whole.startswith(("+", "-")) else whole
    if not digits.isascii() or not digits.isdecimal():
        raise ValueError("expected an integer timestamp")
    ts = int(whole)
    # Check the same nanosecond range as run_csv, without changing the
    # input units passed to run_bars for existing datasets.
    scale = (1_000_000_000 if ts < 10**12 else 1_000_000 if ts < 10**15
             else 1_000 if ts < 10**18 else 1)
    if not -(2**63) <= ts * scale < 2**63:
        raise ValueError("timestamp outside nanosecond range")
    return ts


def _csv_number(text: str, name: str) -> float:
    try:
        value = float(text)
    except ValueError:
        raise ValueError(f"invalid {name}") from None
    if "_" in text or not math.isfinite(value):
        raise ValueError(f"expected a finite number for {name}")
    scaled = value * 100_000_000
    if scaled >= 2**63:
        raise ValueError(f"{name} outside fixed-point range")
    if name == "volume":
        if value < 0:
            raise ValueError("negative volume")
    elif scaled < 0.5:
        raise ValueError(f"{name} must round to a positive price")
    return value


def _run_bars_from_csv(bt, dataset_path: str, symbol: str):
    """Load an OHLCV CSV and dispatch real `BarEvent`s through
    `BacktestRunner.run_bars`. Used when the strategy overrides
    `on_bar` — `run_csv` would synthesize trades and the bar hook
    would never fire.

    CSV columns: ``timestamp,open,high,low,close,volume`` (header
    optional). As before, bar timestamps pass straight to `run_bars`.
    """
    import csv

    import numpy as np

    starts: list[int] = []
    opens: list[float] = []
    highs: list[float] = []
    lows: list[float] = []
    closes: list[float] = []
    volumes: list[float] = []

    with open(dataset_path, encoding="utf-8", newline="") as f:
        reader = csv.reader(f)
        first = True
        try:
            for row in reader:
                if not row or (len(row) == 1 and not row[0].strip()):
                    continue
                timestamp = row[0].strip()
                if first:
                    first = False
                    if any(c not in "+-.0123456789" for c in timestamp):
                        continue
                if len(row) < 6:
                    raise ValueError("expected at least 6 columns")
                starts.append(_csv_timestamp(timestamp))
                opens.append(_csv_number(row[1], "open"))
                highs.append(_csv_number(row[2], "high"))
                lows.append(_csv_number(row[3], "low"))
                closes.append(_csv_number(row[4], "close"))
                volumes.append(_csv_number(row[5], "volume"))
        except (ValueError, csv.Error) as exc:
            raise ValueError(f"'{dataset_path}' line {reader.line_num}: {exc}") from exc

    if first:
        raise ValueError(f"empty dataset: {dataset_path}")
    if not starts:
        raise ValueError(f"no data rows in dataset: {dataset_path}")

    start_ns = np.array(starts, dtype=np.int64)
    # Compute end_ns from the gap between consecutive starts (last bar
    # uses the median gap as a fallback).
    if len(start_ns) > 1:
        diffs = np.diff(start_ns)
        median_gap = int(np.median(diffs))
    else:
        median_gap = 60
    end_ns = start_ns + median_gap

    return bt.run_bars(start_ns, end_ns,
                       np.asarray(opens, dtype=np.float64),
                       np.asarray(highs, dtype=np.float64),
                       np.asarray(lows, dtype=np.float64),
                       np.asarray(closes, dtype=np.float64),
                       np.asarray(volumes, dtype=np.float64),
                       symbol=symbol)


def _write_result(path: Path, payload: dict) -> None:
    try:
        path.write_text(json.dumps(payload), encoding="utf-8")
    except OSError:
        # If even writing the JSON exceeds the FSIZE rlimit, fall back
        # to stdout so the parent's structured error covers it.
        sys.stderr.write("worker: failed to write result file\n")


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--code", required=True)
    p.add_argument("--dataset", required=True)
    p.add_argument("--symbol", default="BTCUSDT")
    p.add_argument("--cpu-seconds", type=int, default=60)
    p.add_argument("--rss-bytes", type=int, default=1 * 1024 * 1024 * 1024)
    p.add_argument("--fsize-bytes", type=int, default=64 * 1024 * 1024)
    p.add_argument("--out", required=True)
    args = p.parse_args()

    out_path = Path(args.out)
    captured = io.StringIO()

    _apply_rlimits(args.cpu_seconds, args.rss_bytes, args.fsize_bytes)

    try:
        import lrvx  # type: ignore
    except Exception as exc:
        _write_result(out_path, {
            "status": "error",
            "stats": None,
            "error": (f"lrvx import failed: {type(exc).__name__}: {exc}. "
                      f"run_backtest needs lrvx installed in the worker "
                      f"environment; install with `pip install lrvx`."),
            "stdout": "",
        })
        return 1

    code_text = Path(args.code).read_text(encoding="utf-8")
    namespace: dict = {"lrvx": lrvx, "lrvx": lrvx, "__name__": "_strategy_module"}

    try:
        with redirect_stdout(captured):
            exec(compile(code_text, "<strategy>", "exec"), namespace)
    except Exception as exc:
        _write_result(out_path, {
            "status": "error",
            "stats": None,
            "error": (f"strategy import raised "
                      f"{type(exc).__name__}: {exc}\n"
                      f"{traceback.format_exc()}"),
            "stdout": captured.getvalue(),
        })
        return 1

    # Pick the user's Strategy subclass: prefer one explicitly assigned
    # to a top-level name STRATEGY (or strategy), otherwise scan for a
    # subclass of lrvx.Strategy.
    strat_cls = (namespace.get("STRATEGY")
                 or namespace.get("strategy")
                 or namespace.get("Strategy"))
    if strat_cls is None:
        Strategy = getattr(lrvx, "Strategy", None)
        if Strategy is not None:
            for value in namespace.values():
                if isinstance(value, type) and issubclass(value, Strategy) \
                        and value is not Strategy:
                    strat_cls = value
                    break

    if strat_cls is None:
        _write_result(out_path, {
            "status": "error",
            "stats": None,
            "error": ("strategy code did not define a Strategy subclass. "
                      "Either subclass `lrvx.Strategy` or assign "
                      "`STRATEGY = MyStrategy` at module level."),
            "stdout": captured.getvalue(),
        })
        return 1

    # Pick the dispatch path based on which hook the strategy overrides.
    # `run_csv` synthesizes one trade per CSV row and fires `on_trade`;
    # `run_bars` dispatches real `BarEvent`s and fires `on_bar`. A
    # bar-driven strategy passed through `run_csv` would have its
    # `on_bar` hook never fire, looking broken though it isn't. Default
    # to bar-driven when both are overridden — that's the dominant
    # scaffold and the more accurate dispatch.
    Strategy = getattr(lrvx, "Strategy", None)
    has_on_bar = (Strategy is not None
                  and "on_bar" in strat_cls.__dict__
                  and getattr(strat_cls, "on_bar") is not Strategy.on_bar)
    has_on_trade = (Strategy is not None
                    and "on_trade" in strat_cls.__dict__
                    and getattr(strat_cls, "on_trade") is not Strategy.on_trade)

    if not has_on_bar and not has_on_trade:
        _write_result(out_path, {
            "status": "error",
            "stats": None,
            "error": ("strategy class overrides neither `on_bar` nor "
                      "`on_trade`. Add at least one to receive market "
                      "data."),
            "stdout": captured.getvalue(),
        })
        return 1

    try:
        with redirect_stdout(captured):
            registry = lrvx.SymbolRegistry()
            sym = registry.add_symbol("exchange", args.symbol, tick_size=0.01)
            bt = lrvx.BacktestRunner(registry, fee_rate=0.0004,
                                     initial_capital=10_000)
            bt.set_strategy(strat_cls([sym]))
            if has_on_bar:
                stats = _run_bars_from_csv(bt, args.dataset, args.symbol)
            else:
                stats = bt.run_csv(args.dataset, symbol=args.symbol)
    except Exception as exc:
        _write_result(out_path, {
            "status": "error",
            "stats": None,
            "error": (f"backtest raised {type(exc).__name__}: {exc}\n"
                      f"{traceback.format_exc()}"),
            "stdout": captured.getvalue(),
        })
        return 1

    # Normalise stats — only retain JSON-serializable values.
    safe_stats: dict = {}
    for k, v in (stats or {}).items():
        if isinstance(v, (int, float, str, bool)) or v is None:
            safe_stats[k] = v
        else:
            safe_stats[k] = str(v)

    _write_result(out_path, {
        "status": "ok",
        "stats": safe_stats,
        "error": None,
        "stdout": captured.getvalue(),
    })
    return 0


if __name__ == "__main__":
    sys.exit(main())
