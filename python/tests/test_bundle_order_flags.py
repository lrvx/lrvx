"""A bundle's trace records the flags of each order.

Every order event of a bundle was written with flags 0, so a post-only, a
reduce-only and an ioc order read as plain ones, and two runs whose orders
differed in nothing else wrote the same order events. The record now has the
bits of the format: 1 post-only, 2 reduce-only, 4 ioc. A bundle whose manifest
has ``order_flags_recorded`` is packed and replayed that way; one without it
replays as it was packed, with flags 0.
"""
from __future__ import annotations

import os
import sys
import warnings
from pathlib import Path

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx import bundle, tape  # noqa: E402
from lrvx._lrvx import OrderEventKind  # noqa: E402
from support.bundle_traces import expected_trace, read_trace, repack, write_trace  # noqa: E402

_KEY = "order_flags_recorded"
_SESSION = "backtest_session"

_STRATEGY = '''
import lrvx


class Flagged(lrvx.Strategy):
    """Orders of each time in force, one of them modified, and a close."""

    def __init__(self, symbols):
        super().__init__(symbols)
        self._seen = 0
        self._quote = 0

    def on_trade(self, ctx, trade):
        self._seen += 1
        if self._seen == 1:
            self.market_buy(1.0)
            self.limit_buy(90.0, 1.0)
            self._quote = self.limit_buy(91.0, 1.0, tif="post_only")
            self.limit_buy(92.0, 1.0, tif="ioc")
            self.limit_buy(93.0, 1.0, tif="fok")
            self.limit_buy(101.0, 1.0, tif="post_only")
        elif self._seen == 2:
            self.modify_order(self._quote, 89.0, 1.0)
        elif self._seen == 3:
            self.close_position()
        elif self._seen == 4:
            self.cancel_all_orders()
'''

_ONE_ORDER = '''
import lrvx


class OneOrder(lrvx.Strategy):
    """An order that is sent, modified and cancelled."""

    def __init__(self, symbols):
        super().__init__(symbols)
        self._seen = 0
        self._order = 0

    def on_trade(self, ctx, trade):
        self._seen += 1
        if self._seen == 1:
            self._order = self.limit_buy(90.0, 1.0)
        elif self._seen == 2:
            self.modify_order(self._order, 89.0, 1.0)
        elif self._seen == 3:
            self.cancel_order(self._order)
'''

_PRICES = [100.0, 99.0, 98.0, 97.0, 96.0]


def _inputs(work: Path, source: str):
    strat = work / "strategy.py"
    strat.write_text(source)
    tape_dir = work / "tape"
    tape_dir.mkdir()
    registry = lrvx.SymbolRegistry()
    sym = int(registry.add_symbol("bundle", "BTCUSDT", tick_size=0.01))
    recorder = tape.make_recorder_hook(tape_dir)
    runner = lrvx.Runner(registry, on_signal=lambda _: None)
    runner.set_market_data_recorder(recorder)
    runner.start()
    for i, price in enumerate(_PRICES):
        runner.on_trade(sym, price, 1.0, False, (i + 1) * 1_000_000_000)
    runner.stop()
    recorder.close()
    return strat, tape_dir


def _validate(path: Path):
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", bundle.BundleTrustWarning)
        return bundle.validate_bundle(path)


def _pack(work: Path, source: str = _STRATEGY) -> Path:
    strat, tape_dir = _inputs(work, source)
    return bundle.pack_bundle(strategy=strat, tape=tape_dir, output=work / "b.tar")


def _without_flags(trace: Path, out: Path) -> Path:
    """``trace`` as it was written before the flags were: 0 in each order
    event."""
    recs = read_trace(trace)
    assert recs["orders"]
    for o in recs["orders"]:
        o["flags"] = 0
    write_trace(out, recs)
    return out


def _flags_by_order(recs):
    """The (event kind, flags) of each order's events, in the order the
    strategy sent them."""
    orders = {}
    for o in recs["orders"]:
        orders.setdefault(o["order_id"], []).append(
            (OrderEventKind(o["event_kind"]).name, o["flags"]))
    return [orders[oid] for oid in sorted(orders)]


def test_each_order_event_carries_the_flags_of_its_order(tmp_path):
    recs = read_trace(expected_trace(_pack(tmp_path), tmp_path))
    assert _flags_by_order(recs) == [
        [("SUBMIT", 0)],                                # market
        [("SUBMIT", 0), ("CANCEL", 0)],                 # gtc
        [("SUBMIT", 1), ("MODIFY", 1), ("CANCEL", 1)],  # post-only, resting
        [("SUBMIT", 4), ("CANCEL", 4)],                 # ioc
        [("SUBMIT", 0), ("REJECT", 0)],                 # fok
        [("SUBMIT", 1), ("REJECT", 1)],                 # post-only, would take
        [("SUBMIT", 2)],                                # close_position
    ]


class _OrdersWith(lrvx.ExecutionListener):
    """Passes a run's events on, with other fields on their orders."""

    def __init__(self, to, fields):
        super().__init__()
        self._to = to
        self._fields = fields

    def _with_fields(self, order):
        for name, value in self._fields.items():
            setattr(order, name, value)
        return order

    def on_submitted(self, order):
        self._to.on_submitted(self._with_fields(order))

    def on_canceled(self, order):
        self._to.on_canceled(self._with_fields(order))

    def on_replaced(self, old, new):
        self._to.on_replaced(old, self._with_fields(new))


@pytest.mark.parametrize("fields, flags", [
    ({"time_in_force": "gtc"}, 0),
    ({"time_in_force": "fok"}, 0),
    ({"time_in_force": "gtd"}, 0),
    ({"time_in_force": "ioc"}, 4),
    ({"time_in_force": "post_only"}, 1),
    ({"post_only": True}, 1),
    ({"post_only": True, "time_in_force": "post_only"}, 1),
    ({"reduce_only": True}, 2),
    ({"close_position": True}, 2),
    ({"reduce_only": True, "post_only": True}, 3),
    ({"reduce_only": True, "time_in_force": "post_only"}, 3),
    ({"reduce_only": True, "time_in_force": "ioc"}, 6),
    ({"reduce_only": True, "post_only": True, "time_in_force": "ioc"}, 7),
])
def test_the_flags_are_read_from_the_order_of_the_event(tmp_path, monkeypatch, fields, flags):
    """A strategy has no call that sets ``post_only``, or two of the fields at
    once, so the orders get them on their way to the bundle's listener."""
    class Runner(lrvx.BacktestRunner):
        def add_execution_listener(self, listener):
            super().add_execution_listener(_OrdersWith(listener, fields))

    monkeypatch.setattr(lrvx, "BacktestRunner", Runner)
    recs = read_trace(expected_trace(_pack(tmp_path, _ONE_ORDER), tmp_path))
    assert _flags_by_order(recs) == [
        [("SUBMIT", flags), ("MODIFY", flags), ("CANCEL", flags)]]


def test_a_new_bundle_says_it_has_the_flags_and_validates(tmp_path):
    res = _validate(_pack(tmp_path))
    assert res.manifest.get(_KEY) is True
    assert res.matches, res.diff


@pytest.mark.parametrize("edited", [0, 4])
def test_a_tampered_flag_fails(tmp_path, edited):
    path = _pack(tmp_path)
    recs = read_trace(expected_trace(path, tmp_path))
    flags = [o["flags"] for o in recs["orders"]]
    assert 1 in flags, "the post-only order was recorded as a plain one"
    i = flags.index(1)
    recs["orders"][i]["flags"] = edited
    trace = tmp_path / "edited.lrvxrun"
    write_trace(trace, recs)
    res = _validate(repack(path, tmp_path / "edited.tar", trace=trace))
    assert not res.matches
    assert res.diff == [f"lrvxrun_order_events[{i}]: flags actual=1 expected={edited}"]


def test_a_bundle_without_the_marker_replays_with_no_flags(tmp_path):
    """A session bundle packed when each order event had flags 0: no key in
    its manifest. Its replay writes 0 too, whatever its strategy sends."""
    path = _pack(tmp_path)
    packed = expected_trace(path, tmp_path)
    assert any(o["flags"] for o in read_trace(packed)["orders"])
    before = repack(path, tmp_path / "before.tar",
                    trace=_without_flags(packed, tmp_path / "before.lrvxrun"),
                    manifest=lambda m: m.pop(_KEY, None))
    res = _validate(before)
    assert res.matches, res.diff
    assert {o["flags"] for o in res.actual["lrvxrun_order_events"]} == {0}


def test_a_bundle_without_the_marker_fails_on_flags_in_its_trace(tmp_path):
    """Dropping the key from the manifest of a new bundle replays with flags
    0, which its trace does not have, and that is all that differs."""
    path = repack(_pack(tmp_path), tmp_path / "edited.tar",
                  manifest=lambda m: m.pop(_KEY, None))
    res = _validate(path)
    assert not res.matches
    assert all(d.startswith("lrvxrun_order_events[") and "]: flags actual=0 expected=" in d
               for d in res.diff), res.diff


def test_a_bundle_packed_before_sessions_still_validates(tmp_path):
    """A bundle packed before pack ran a backtest session has neither key. The
    run it replays loses the time in force of an order and its flags are 0."""
    strat, tape_dir = _inputs(tmp_path, _STRATEGY)
    path = bundle.pack_bundle(strategy=strat, tape=tape_dir, output=tmp_path / "b.tar")
    ran = tmp_path / "ran.lrvxrun"
    output = bundle._run_strategy_against_tape(
        strat, tape_dir, tick_size=None, lrvxrun_out=ran)

    def edit(manifest):
        del manifest[_SESSION]
        manifest.pop(_KEY, None)

    res = _validate(repack(path, tmp_path / "before.tar",
                           trace=_without_flags(ran, tmp_path / "before.lrvxrun"),
                           expected_output=output, manifest=edit))
    assert res.matches, res.diff
    assert {o["flags"] for o in res.actual["lrvxrun_order_events"]} == {0}
