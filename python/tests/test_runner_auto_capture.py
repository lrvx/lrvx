"""What Runner.attach_trace_recorder captures by itself.

docs/how-to/lrvxrun-auto-capture.md describes this; the cases here are the
statements it makes. The executor is an in-process fake.
"""
from __future__ import annotations

import struct
from pathlib import Path

import pytest

import lrvx

T0 = 1_788_220_800_000_000_000
LEVEL_ERROR = 2
SORTED = 0x04


class Fake(lrvx.Executor):
    def __init__(self):
        super().__init__()
        self.submitted = []
        self.canceled = []

    def submit(self, order):
        self.submitted.append(order)

    def cancel(self, order_id):
        self.canceled.append(order_id)


class LimitThenCancel(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.order_id = 0
        self.step = 0

    def on_trade(self, ctx, trade):
        self.step += 1
        if self.step == 1:
            self.order_id = self.limit_buy(99.0, 1.0)
        else:
            self.cancel_order(self.order_id)


class DenyAll(lrvx.KillSwitch):
    def check(self, signal):
        return False


def _run(tmp_path, *, executor=None, kill_switch=None, trades=2, threaded=False):
    path = str(tmp_path / "run.lrvxrun")
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    rec = lrvx.TraceRecorder(path, strategy_id="auto")
    delivered = []
    runner = lrvx.Runner(reg, delivered.append, threaded=threaded)
    if executor is not None:
        runner.set_executor(executor)
    if kill_switch is not None:
        runner.set_kill_switch(kill_switch)
    strat = LimitThenCancel([sym])
    runner.add_strategy(strat)
    runner.attach_trace_recorder(rec)
    runner.start()
    for i in range(trades):
        runner.on_trade(sym, 100.0, 1.0, True, T0 + i)
    runner.drain()
    runner.stop()
    runner.attach_trace_recorder(None)
    rec.close()
    return lrvx.TraceReader(path), strat, delivered


@pytest.mark.parametrize("threaded", [False, True])
def test_every_emitted_signal_is_captured_cancels_included(tmp_path, threaded):
    reader, strat, _ = _run(tmp_path, threaded=threaded)
    signals = reader.read_all_signals()
    assert [s["name"] for s in signals] == ["limit", "cancel"]
    assert [s["signal_id64"] for s in signals] == [strat.order_id, strat.order_id]
    assert signals[0]["flags"] == lrvx.SIGNAL_FLAG_ENTER
    assert signals[1]["flags"] == lrvx.SIGNAL_FLAG_EXIT


def test_no_order_event_or_fill_is_captured_even_with_an_executor(tmp_path):
    executor = Fake()
    reader, strat, _ = _run(tmp_path, executor=executor)
    assert len(executor.submitted) == 1 and executor.canceled == [strat.order_id], \
        "the orders did reach the executor"
    assert len(reader.read_all_signals()) == 2
    assert reader.read_all_order_events() == []
    assert reader.read_all_fills() == []


def test_a_signal_a_gate_drops_is_still_captured(tmp_path):
    executor = Fake()
    reader, _, delivered = _run(tmp_path, executor=executor, kill_switch=DenyAll(), trades=1)
    assert delivered == [] and executor.submitted == [], "the kill switch dropped it"
    assert [s["name"] for s in reader.read_all_signals()] == ["limit"]


class Buys(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        self.limit_buy(trade.price, 1.0)


def test_strategies_that_write_from_their_own_threads(tmp_path):
    path = str(tmp_path / "run.lrvxrun")
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    rec = lrvx.TraceRecorder(path)
    delivered = []
    runner = lrvx.Runner(reg, lambda signal: delivered.append(signal.order_id), threaded=True)
    for _ in range(4):
        runner.add_strategy(Buys([sym]))
    runner.attach_trace_recorder(rec)
    runner.start()
    for i in range(200):
        runner.on_trade(sym, 100.0, 1.0, True, T0 + i)
    runner.drain()
    runner.stop()
    rec.close()
    signals = lrvx.TraceReader(path).read_all_signals()
    assert {s["name"] for s in signals} == {"limit"}
    assert len(delivered) == 800
    assert sorted(s["signal_id64"] for s in signals) == sorted(delivered)


@pytest.mark.parametrize("threaded", [False, True])
def test_the_orders_go_on_when_the_record_cannot_be_written(tmp_path, threaded):
    path = str(tmp_path / "run.lrvxrun")
    reg = lrvx.SymbolRegistry()
    sym = reg.add_symbol("test", "BTCUSDT", tick_size=0.01)
    rec = lrvx.TraceRecorder(path)
    executor = Fake()
    delivered, log = [], []
    strat = LimitThenCancel([sym])
    runner = lrvx.Runner(reg, lambda signal: delivered.append(signal.order_type),
                         threaded=threaded)
    runner.set_executor(executor)
    runner.add_strategy(strat)
    runner.attach_trace_recorder(rec)
    runner.start()
    lrvx.set_log_callback(lambda level, message: log.append((int(level), message)))
    try:
        runner.on_trade(sym, 100.0, 1.0, True, T0)
        runner.drain()
        rec.close()
        for i in range(1, 4):
            runner.on_trade(sym, 100.0, 1.0, True, T0 + i)
        runner.drain()
    finally:
        lrvx.set_log_callback(None)
    runner.stop()
    assert delivered == ["limit", "cancel", "cancel", "cancel"]
    assert [order.id for order in executor.submitted] == [strat.order_id]
    assert executor.canceled == [strat.order_id] * 3
    assert [s["name"] for s in lrvx.TraceReader(path).read_all_signals()] == ["limit"]
    assert [(level, "after close" in message) for level, message in log] == [(LEVEL_ERROR, True)]


@pytest.mark.parametrize("times, in_order", [((5, 6, 6, 9), True), ((5, 9, 6, 10), False),
                                             ((5,), True)])
def test_a_segment_says_whether_its_records_are_in_time_order(tmp_path, times, in_order):
    """In the flags of its header, docs/spec/lrvxrun.md."""
    path = tmp_path / "run.lrvxrun"
    rec = lrvx.TraceRecorder(str(path))
    for ts in times:
        rec.write_signal(run_ts_ns=ts, name="limit")
        rec.write_order_event(run_ts_ns=ts)
        rec.write_fill(run_ts_ns=ts)
    rec.close()
    flags = {segment.name: _flags(segment) & SORTED for segment in path.glob("*.bin")}
    assert flags == {f"{kind}-000000.bin": SORTED if in_order else 0
                     for kind in ("signals", "orders", "fills")}
    assert [s["run_ts_ns"] for s in lrvx.TraceReader(str(path)).read_all_signals()] == [*times]


def _flags(segment: Path) -> int:
    magic, _version, flags = struct.unpack_from("<IHB", segment.read_bytes())
    assert magic == 0x4E555246
    return flags
