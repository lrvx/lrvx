"""``lrvx tape record`` into a directory that already holds a recording, and
with a disk that is full.

The command runs in a process of its own. The ``ccxt`` it imports there is a
stand-in that hands out a few trades and then interrupts the process, the way
a user ends a recording.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import time

import pytest

import lrvx

BUILD_DIR = os.path.dirname(os.path.dirname(os.path.abspath(lrvx.__file__)))

pytestmark = pytest.mark.skipif(
    sys.platform == "win32", reason="the event loop takes no signal handlers")

_CCXT_PRO = '''
import asyncio, os, signal

# Far ahead: a trade from before the start of the recording is left out.
START_MS = 4_000_000_000_000


class bybit:
    def __init__(self, config):
        self.markets = {name: {"precision": {"price": 0.01, "amount": 0.001}}
                        for name in ("BTC/USDT", "ETH/USDT")}
        self.precisionMode = None
        self.watched = 0

    async def load_markets(self):
        return self.markets

    async def watch_trades(self, symbol):
        self.watched += 1
        if self.watched > 1:
            os.kill(os.getpid(), signal.SIGINT)
            await asyncio.Event().wait()
        count = 3
        if os.environ.get("DISK_IS_FULL"):
            import resource
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE,
                               (1000, resource.getrlimit(resource.RLIMIT_FSIZE)[1]))
            count = 150
        return [{"timestamp": START_MS + i, "price": 100.0 + i, "amount": 1.0, "side": "buy"}
                for i in range(count)]

    async def watch_order_book(self, symbol, limit=None):
        await asyncio.Event().wait()

    async def close(self):
        pass


class binance(bybit):
    pass
'''


@pytest.fixture
def record(tmp_path):
    """Runs ``lrvx tape record EXCHANGE SYMBOL`` into ``tmp_path / "tape"``."""
    package = tmp_path / "modules" / "ccxt"
    package.mkdir(parents=True)
    (package / "__init__.py").write_text("")
    (package / "pro.py").write_text(_CCXT_PRO)

    def run(exchange, symbol, **env):
        return subprocess.run(
            [sys.executable, "-m", "lrvx.cli", "tape", "record", exchange, symbol,
             "--output", str(tmp_path / "tape")],
            cwd=tmp_path, capture_output=True, text=True,
            env={**os.environ, "PYTHONPATH": os.pathsep.join([str(package.parent), BUILD_DIR]),
                 **env})

    return run


def _contents(directory):
    return {p.name: p.read_bytes() for p in directory.iterdir()}


def test_a_second_run_adds_to_the_tape(record, tmp_path):
    for _ in range(2):
        done = record("bybit", "BTCUSDT")
        assert done.returncode == 0, done.stderr
        assert "trades=3" in done.stdout
        assert "WRITE-ERRORS" not in done.stdout + done.stderr
    metadata = json.loads((tmp_path / "tape" / "metadata.json").read_text(encoding="utf-8"))
    assert [s["name"] for s in metadata["symbols"]] == ["BTCUSDT"]
    assert metadata["total_trades"] == 6
    assert len(lrvx.MergedTapeReader([str(tmp_path / "tape")]).read_trades()) == 6


def test_the_tape_has_the_time_each_trade_was_received(record, tmp_path):
    before = time.time_ns()
    done = record("bybit", "BTCUSDT")
    after = time.time_ns()
    assert done.returncode == 0, done.stderr
    trades = lrvx.DataReader(str(tmp_path / "tape")).read_trades()
    assert [int(t) for t in trades["exchange_ts_ns"]] == [
        (4_000_000_000_000 + i) * 1_000_000 for i in range(3)]
    received = [int(t) for t in trades["recv_ts_ns"]]
    assert before <= received[0] and received[-1] <= after
    assert received == sorted(received)


@pytest.mark.parametrize("exchange, symbol, words", [
    ("bybit", "ETHUSDT", ("BTCUSDT", "ETHUSDT")),
    ("binance", "BTCUSDT", ("bybit", "binance")),
])
def test_what_does_not_fit_the_tape_is_refused(record, tmp_path, exchange, symbol, words):
    first = record("bybit", "BTCUSDT")
    assert first.returncode == 0, first.stderr
    tape = tmp_path / "tape"
    before = _contents(tape)
    done = record(exchange, symbol)
    assert done.returncode == 1, done.stdout + done.stderr
    for word in (str((tape / "metadata.json").resolve()), *words):
        assert word in done.stderr
    assert _contents(tape) == before


def test_trades_lost_to_a_full_disk_are_write_errors(record):
    pytest.importorskip("resource")
    done = record("bybit", "BTCUSDT", DISK_IS_FULL="1")
    assert done.returncode == 1, done.stdout + done.stderr
    assert re.search(r"WRITE-ERRORS: [1-9]", done.stdout + done.stderr)
