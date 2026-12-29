"""Tests for scripts/backfill_to_tape.py with a fake ccxt module."""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import lrvx

REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "scripts" / "backfill_to_tape.py"

_FAKE_CCXT = '''
T0 = 1767225600000  # 2026-01-01, ms
HOUR = 3_600_000


class fakex:
    rateLimit = 0

    def __init__(self, config=None):
        self.calls = 0

    def fetch_trades(self, symbol, since=None, limit=1000):
        self.calls += 1
        if symbol == "BTC/USDT":
            # 2500 trades, 11 sharing the millisecond where page 1 ends
            times = [T0 + i - min(max(i - 999, 0), 10) for i in range(2500)]
            rows = [
                {"id": str(i), "timestamp": t, "price": 100.0 + i * 0.01, "amount": 1.0, "side": "buy"}
                for i, t in enumerate(times)
            ]
        elif symbol == "NOID/USDT":
            # Same boundary shape without trade ids
            times = [T0 + i - min(max(i - 999, 0), 10) for i in range(2500)]
            rows = [
                {"timestamp": t, "price": 100.0, "amount": 1.0, "side": "buy"}
                for t in times
            ]
        elif symbol == "ETH/USDT":
            # 60 trades in hour 0, two empty hours, 60 trades in hour 3
            times = [T0 + (h * 60 + m) * 60_000 for h in (0, 3) for m in range(60)]
            rows = [
                {"id": str(i), "timestamp": t, "price": 100.0, "amount": 1.0, "side": "buy"}
                for i, t in enumerate(times)
            ]
        elif symbol == "BURST/USDT":
            # 1050 trades in one millisecond (exceeds page limit 1000) + 1 later trade
            rows = [
                {"id": str(i), "timestamp": T0 + 500, "price": 100.0, "amount": 1.0, "side": "buy"}
                for i in range(1050)
            ]
            rows.append({"id": "after", "timestamp": T0 + 2000, "price": 101.0, "amount": 1.0, "side": "sell"})
        elif symbol == "NEWEST/USDT":
            # Exchange ignores `since` and returns only trades after --to
            return [
                {"id": "n1", "timestamp": T0 + 48 * HOUR, "price": 100.0, "amount": 1.0, "side": "buy"}
            ]
        elif symbol == "BOOM/USDT":
            if self.calls >= 2:
                raise RuntimeError("network hiccup")
            return [
                {"id": str(i), "timestamp": T0 + i, "price": 100.0, "amount": 1.0, "side": "buy"}
                for i in range(10)
            ]
        elif symbol == "DISKERR/USDT":
            import os, shutil
            out = os.environ.get("BACKFILL_TEST_OUT")
            if out and self.calls == 1 and os.path.isdir(out):
                shutil.rmtree(out)
                open(out, "w").close()
            rows = [
                {"id": str(i), "timestamp": T0 + i, "price": 100.0, "amount": 1.0, "side": "buy"}
                for i in range(10)
            ]
        else:
            rows = []
        return [r for r in rows if since <= r["timestamp"] <= since + HOUR][:limit]

    def fetch_ohlcv(self, symbol, timeframe="1m", since=None, limit=1000):
        rows = [
            [T0 + (h * 60 + m) * 60_000, 100.0, 101.0, 99.0, 100.5, 2.0]
            for h in (0, 2)
            for m in range(3)
        ]
        return [r for r in rows if since <= r[0] <= since + HOUR][:limit]
'''


def _run(tmp_path: Path, symbol: str, kind: str = "trades", *, from_: str = "2026-01-01", to: str = "2026-01-02"):
    fake_dir = tmp_path / "fake_ccxt"
    fake_dir.mkdir(exist_ok=True)
    (fake_dir / "ccxt.py").write_text(_FAKE_CCXT)
    out = tmp_path / f"{symbol.replace('/', '_')}_{kind}"
    env = dict(
        os.environ,
        PYTHONPATH=os.pathsep.join([str(fake_dir), os.environ.get("PYTHONPATH", "")]),
        BACKFILL_TEST_OUT=str(out),
    )
    proc = subprocess.run(
        [
            sys.executable,
            str(SCRIPT),
            "--exchange",
            "fakex",
            "--symbol",
            symbol,
            "--type",
            kind,
            "--from",
            from_,
            "--to",
            to,
            "--out",
            str(out),
        ],
        env=env,
        capture_output=True,
        text=True,
    )
    payload = json.loads(proc.stdout.strip().splitlines()[-1])
    return proc, payload, out


def test_trades_with_ids_keeps_same_ms_boundary(tmp_path: Path):
    proc, payload, out = _run(tmp_path, "BTC/USDT")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert payload["written_records"] == 2500
    assert payload["possible_gaps"] == []
    assert payload["first_ts_ms"] == 1767225600000
    assert payload["last_ts_ms"] == 1767225600000 + 2489
    assert len(lrvx.DataReader(str(out)).read_trades()) == 2500


def test_trades_without_ids_keeps_same_ms_boundary(tmp_path: Path):
    proc, payload, out = _run(tmp_path, "NOID/USDT")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert payload["written_records"] == 2500
    assert payload["possible_gaps"] == []
    assert len(lrvx.DataReader(str(out)).read_trades()) == 2500


def test_empty_hour_does_not_stop_backfill(tmp_path: Path):
    proc, payload, out = _run(tmp_path, "ETH/USDT")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert payload["written_records"] == 120
    assert len(lrvx.DataReader(str(out)).read_trades()) == 120


def test_full_page_in_single_ms_records_possible_gap(tmp_path: Path):
    proc, payload, out = _run(tmp_path, "BURST/USDT")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert payload["written_records"] == 1001
    assert payload["possible_gaps"] == [1767225600000 + 500]
    assert len(lrvx.DataReader(str(out)).read_trades()) == 1001


def test_klines_skips_empty_hour(tmp_path: Path):
    proc, payload, out = _run(tmp_path, "ETH/USDT", kind="klines")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert payload["written_records"] == 6
    assert payload["first_ts_ms"] == 1767225600000
    assert payload["last_ts_ms"] == 1767225600000 + (2 * 60 + 2) * 60_000
    assert len(lrvx.DataReader(str(out)).read_trades()) == 6


def test_newest_only_exchange_exits_2(tmp_path: Path):
    proc, payload, _ = _run(tmp_path, "NEWEST/USDT")
    assert proc.returncode == 2
    assert payload["written_records"] == 0
    assert "no data" in payload["error"].lower()


def test_exchange_error_mid_run_exits_2_with_written_count(tmp_path: Path):
    proc, payload, out = _run(tmp_path, "BOOM/USDT")
    assert proc.returncode == 2
    assert "RuntimeError" in payload["error"]
    assert payload["written_records"] == 10
    assert len(lrvx.DataReader(str(out)).read_trades()) == 10


def test_recorder_write_error_exits_1_and_reports_recorder_error(tmp_path: Path):
    proc, payload, _ = _run(tmp_path, "DISKERR/USDT")
    assert proc.returncode == 1
    assert payload["stats"]["errors"] > 0
    assert "recorder" in payload["error"].lower()
