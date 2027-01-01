"""Round-trip and metadata tests for the .lrvxrun TraceRecorder/Reader bindings."""

from __future__ import annotations

import os
import shutil
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

import pytest

import lrvx
from lrvx._lrvx import (
    FillLiquidity,
    OrderEventKind,
    TapeRef,
    TraceReader,
    TraceRecorder,
)


def _scratch(tag: str) -> Path:
    p = Path(tempfile.gettempdir()) / f"lrvx_run_pytest_{tag}"
    if p.exists():
        shutil.rmtree(p)
    return p


def test_round_trip_signal_order_fill() -> None:
    out = _scratch("roundtrip")
    refs = [
        TapeRef(
            "BTCUSDT.lrvx",
            "sha256:abc",
            1_700_000_000_000_000_000,
            1_700_000_000_500_000_000,
        )
    ]
    rec = TraceRecorder(
        str(out),
        strategy_id="ratio-cross",
        strategy_hash="sha256:test",
        run_started_ns=1_700_000_000_000_000_001,
        tape_refs=refs,
    )
    rec.write_signal(
        run_ts_ns=1_700_000_000_100_000_001,
        feed_ts_ns=1_700_000_000_099_000_001,
        signal_id=42,
        flags=lrvx._lrvx.SIGNAL_FLAG_ENTER,
        strength_raw=75_000_000,
        name="ratio-cross",
        symbol_ids=[1, 2],
        payload=b'{"src":"ETH","dst":"BTC"}',
    )
    rec.write_order_event(
        run_ts_ns=1_700_000_000_200_000_001,
        feed_ts_ns=1_700_000_000_099_000_001,
        order_id=7,
        parent_signal_id=42,
        price_raw=50_000_00000000,
        qty_raw=100_000_000,
        symbol_id=1,
        event_kind=OrderEventKind.SUBMIT,
        side=0,
        order_type=1,
        flags=lrvx._lrvx.ORDER_FLAG_POST_ONLY,
        reason="",
    )
    rec.write_fill(
        run_ts_ns=1_700_000_000_300_000_001,
        feed_ts_ns=1_700_000_000_250_000_001,
        order_id=7,
        fill_id=12345,
        price_raw=50_000_00000000,
        qty_raw=100_000_000,
        fee_raw=50_000,
        symbol_id=1,
        side=0,
        liquidity=FillLiquidity.MAKER,
    )
    rec.set_run_ended_ns(1_700_000_000_400_000_001)
    rec.close()

    reader = TraceReader(str(out))
    # Odd nanosecond counts: a float64 anywhere on the way would round them.
    assert reader.strategy_id == "ratio-cross"
    assert reader.run_started_ns == 1_700_000_000_000_000_001
    assert reader.run_ended_ns == 1_700_000_000_400_000_001
    assert reader.tape_refs[0]["path"] == "BTCUSDT.lrvx"

    sigs = reader.read_all_signals()
    assert len(sigs) == 1
    assert sigs[0]["run_ts_ns"] == 1_700_000_000_100_000_001
    assert sigs[0]["feed_ts_ns"] == 1_700_000_000_099_000_001
    assert sigs[0]["signal_id"] == 42
    assert sigs[0]["name"] == "ratio-cross"
    assert sigs[0]["symbol_ids"] == [1, 2]
    assert sigs[0]["payload"] == b'{"src":"ETH","dst":"BTC"}'

    orders = reader.read_all_order_events()
    assert len(orders) == 1
    assert orders[0]["run_ts_ns"] == 1_700_000_000_200_000_001
    assert orders[0]["feed_ts_ns"] == 1_700_000_000_099_000_001
    assert orders[0]["order_id"] == 7
    assert orders[0]["parent_signal_id"] == 42
    assert orders[0]["event_kind"] == int(OrderEventKind.SUBMIT)

    fills = reader.read_all_fills()
    assert len(fills) == 1
    assert fills[0]["run_ts_ns"] == 1_700_000_000_300_000_001
    assert fills[0]["feed_ts_ns"] == 1_700_000_000_250_000_001
    assert fills[0]["fill_id"] == 12345
    assert fills[0]["liquidity"] == int(FillLiquidity.MAKER)

    shutil.rmtree(out)


def test_empty_recorder_writes_manifest_only() -> None:
    out = _scratch("empty")
    rec = TraceRecorder(str(out), strategy_id="empty")
    rec.close()
    reader = TraceReader(str(out))
    assert reader.read_all_signals() == []
    assert reader.read_all_order_events() == []
    assert reader.read_all_fills() == []
    shutil.rmtree(out)


def test_multi_symbol_signal_preserves_all_ids() -> None:
    out = _scratch("multisym")
    rec = TraceRecorder(str(out))
    rec.write_signal(
        run_ts_ns=1_000_000_000,
        name="pair-trade",
        symbol_ids=[10, 20, 30, 40],
        payload=b"",
    )
    rec.close()
    reader = TraceReader(str(out))
    sigs = reader.read_all_signals()
    assert len(sigs) == 1
    assert sigs[0]["symbol_ids"] == [10, 20, 30, 40]
    shutil.rmtree(out)


def test_order_count_in_chronological_order() -> None:
    out = _scratch("seq")
    rec = TraceRecorder(str(out))
    for i in range(50):
        rec.write_order_event(
            run_ts_ns=1_000_000_000 + i * 1_000,
            order_id=i,
            event_kind=OrderEventKind.SUBMIT,
            side=i % 2,
            order_type=1,
            symbol_id=i % 4,
        )
    rec.close()
    reader = TraceReader(str(out))
    orders = reader.read_all_order_events()
    assert len(orders) == 50
    for i, o in enumerate(orders):
        assert o["order_id"] == i
        assert o["event_kind"] == int(OrderEventKind.SUBMIT)


def test_unknown_path_raises(tmp_path) -> None:
    missing = str(tmp_path / "no_such_trace")
    with pytest.raises(RuntimeError) as exc:
        TraceReader(missing)
    assert missing in str(exc.value)


@pytest.mark.skipif(os.name == "nt", reason="SIGTERM is a POSIX signal")
def test_trace_survives_sigterm(tmp_path: Path) -> None:
    script = '''
import os, signal, sys
from lrvx import TraceRecorder

rec = TraceRecorder(sys.argv[1], strategy_id="live")
for i in range(10):
    rec.write_signal(run_ts_ns=i + 1, signal_id=i)
os.kill(os.getpid(), signal.SIGTERM)
'''
    child = subprocess.run([sys.executable, "-c", script, str(tmp_path)], timeout=30)
    assert child.returncode == -signal.SIGTERM
    reader = TraceReader(str(tmp_path))
    assert reader.strategy_id == "live"
    assert [s["signal_id"] for s in reader.read_all_signals()] == list(range(10))


def test_overwrite_and_flush_settings(tmp_path: Path) -> None:
    path = str(tmp_path)
    rec = TraceRecorder(path)
    rec.write_fill(run_ts_ns=1)
    rec.close()
    with pytest.raises(RuntimeError, match="overwrite"):
        TraceRecorder(path)
    assert len(TraceReader(path).read_all_fills()) == 1

    rec = TraceRecorder(path, overwrite=True, flush_every=2)
    for i in range(2):
        rec.write_signal(run_ts_ns=i)
    assert len(TraceReader(path).read_all_signals()) == 2
    assert not (tmp_path / "fills-000000.bin").exists()
    rec.close()
