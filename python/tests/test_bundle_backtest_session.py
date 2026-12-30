"""A bundle holds a backtest of its strategy: pack and replay run it in a
``BacktestRunner`` session.

The reference is a ``BacktestRunner`` that runs the same strategy over the
same tape with ``run_tape``. What the strategy sends, what the simulator tells
an ``ExecutionListener`` and what it fills are noted there in the order they
happen, and the bundle's summary and trace have to say the same. The numbers
in the smaller tests are worked out by hand.

A bundle whose manifest has no ``backtest_session`` was packed when the
strategy heard of none of its fills, and is replayed that way.
"""
from __future__ import annotations

import importlib
import importlib.util
import itertools
import json
import os
import sys
import tarfile
import textwrap
import threading
import time
import types
import warnings
from decimal import Decimal
from pathlib import Path

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx import bundle, tape  # noqa: E402
from lrvx._lrvx import FillLiquidity, OrderEventKind  # noqa: E402
from support.bundle_traces import expected_trace, read_trace, repack, write_trace  # noqa: E402

SECOND = 1_000_000_000
UNIT = 10**8
SESSION = "backtest_session"

ORDER_TYPES = ["market", "limit", "stop_market", "stop_limit", "tp_market", "tp_limit",
               "trailing_stop"]


def _raw(value: float) -> int:
    """A price or a quantity as the integer the trace holds."""
    return int(Decimal(repr(value)) * UNIT)


# ── Strategies and tapes ───────────────────────────────────────────


def _source(on_trade: str = "pass", on_fill: str = "pass", more: str = "") -> str:
    """A strategy: the bodies of its ``on_trade`` and ``on_fill`` and any
    other methods. ``self.n`` is the number of the trade, from 1; ``self.ids``
    is a list for the order ids it wants to keep."""
    def indent(code: str, by: int) -> str:
        return textwrap.indent(textwrap.dedent(code).strip(), " " * by)

    return f"""
import random
import time

import lrvx


class Strat(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.n = 0
        self.ids = []

    def on_trade(self, ctx, trade):
        self.n += 1
{indent(on_trade, 8)}

    def on_fill(self, ctx, ev):
{indent(on_fill, 8)}

{indent(more, 4)}
"""


BUY_IF_FLAT = _source("if self.position() == 0: self.market_buy(1.0)")


def _write_tape(out: Path, trades, *, symbol_id: int = 1, symbols: int = 1) -> Path:
    """A tape of one trade a second. A trade is a price, or a price, a size
    and whether the buyer was the aggressor. The trades are of the symbol
    whose id is ``symbol_id``, or of ``symbols`` symbols in turn from it."""
    out.mkdir(parents=True)
    registry = lrvx.SymbolRegistry()
    for i in range(1, symbol_id + symbols):
        assert int(registry.add_symbol("bundle", f"SYM{i}", tick_size=0.01)) == i
    recorder = tape.make_recorder_hook(out)
    runner = lrvx.Runner(registry, on_signal=lambda _: None)
    runner.set_market_data_recorder(recorder)
    runner.start()
    for i, trade in enumerate(trades):
        price, qty, is_buy = trade if isinstance(trade, tuple) else (trade, 1.0, False)
        runner.on_trade(symbol_id + i % symbols, price, qty, is_buy, (i + 1) * SECOND)
    runner.stop()
    recorder.close()
    return out


def _inputs(work: Path, source: str, trades, **tape_options):
    work.mkdir(parents=True, exist_ok=True)
    strategy = work / "strategy.py"
    strategy.write_text(source)
    return strategy, _write_tape(work / "tape", trades, **tape_options)


# ── The reference: BacktestRunner.run_tape ─────────────────────────


def _trigger(side, trigger, *_):
    return {"trigger_price_raw": _raw(trigger)}


# What each strategy method sends: the signal's name, and for a conditional
# order the trigger it was called with.
_SENDS = {
    "market_buy": ("market", None),
    "market_sell": ("market", None),
    "limit_buy": ("limit", None),
    "limit_sell": ("limit", None),
    "close_position": ("market", None),
    "stop_market": ("stop_market", _trigger),
    "stop_limit": ("stop_limit", _trigger),
    "take_profit_market": ("tp_market", _trigger),
    "take_profit_limit": ("tp_limit", _trigger),
    "trailing_stop": ("trailing_stop", lambda side, offset, qty: {
        "trailing_offset_raw": _raw(offset), "trailing_bps": 0}),
    "trailing_stop_percent": ("trailing_stop", lambda side, bps, qty: {
        "trailing_offset_raw": 0, "trailing_bps": bps}),
    "cancel_order": ("cancel", None),
    "cancel_all_orders": ("cancel_all", None),
    "modify_order": ("modify", None),
    "emit_provide_liquidity": ("provide_liquidity", None),
}


class _Backtest:
    """``run_tape`` of the strategy, with what happened in ``log``, in order,
    as the records a trace should hold."""

    def __init__(self, strategy: Path, tape_dir: Path, *, trades: int, tick_size=None,
                 **slippage) -> None:
        self.log = []
        self.counts = {"cancel_count": 0, "modify_count": 0, "reject_count": 0}
        self._trades = trades
        self._done = 0
        self._starting = False

        spec = importlib.util.spec_from_file_location("bundle_session_reference", strategy)
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        registry = lrvx.SymbolRegistry()
        self.symbol = int(registry.add_symbol("bundle", "BTCUSDT", tick_size=tick_size))
        runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=1_000_000,
                                     **slippage)
        strat = self._watched(mod.Strat)([self.symbol])
        listener = self._listener()
        runner.set_strategy(strat)
        runner.add_execution_listener(listener)
        runner.run_tape(str(tape_dir))
        self._add_fills(runner.session_fills())
        self.fills = [{k: f[k] for k in ("symbol", "side", "price", "quantity")}
                      for f in runner.session_fills_list()]

    def _feed_ts(self) -> int:
        """The trade being handled. The strategy hears of a trade last, so
        what comes after its ``on_trade`` belongs to the next one."""
        if self._starting:
            return 0
        return min(self._done + 1, self._trades) * SECOND

    def _watched(self, base):
        ref = self

        class Watched(base):
            def on_start(self):
                ref._starting = True
                super().on_start()
                ref._starting = False

            def on_trade(self, ctx, trade):
                super().on_trade(ctx, trade)
                ref._done += 1

        def watch(method, name, payload):
            def send(self, *args, **kwargs):
                entry = {"record": "signal", "name": name, "feed_ts_ns": ref._feed_ts(),
                         "payload": payload(*args) if payload else None}
                ref.log.append(entry)
                order_id = getattr(super(Watched, self), method)(*args, **kwargs)
                if name in ("cancel", "modify"):
                    order_id = args[0]
                elif name == "cancel_all":
                    order_id = 0
                elif not order_id:
                    # close_position with nothing to close sends no signal.
                    ref.log.remove(entry)
                entry["signal_id"] = order_id
                return order_id
            return send

        for method, (name, payload) in _SENDS.items():
            setattr(Watched, method, watch(method, name, payload))
        return Watched

    def _listener(self):
        ref = self

        def order_event(kind, order, price=None, reason=""):
            ref.log.append({
                "record": "order", "kind": kind, "order_id": order.id,
                "parent_signal_id": order.id, "feed_ts_ns": ref._feed_ts(),
                "symbol_id": ref.symbol, "side": ["buy", "sell"].index(order.side),
                "order_type": ORDER_TYPES.index(order.order_type),
                "price_raw": _raw(order.price if price is None else price),
                "qty_raw": _raw(order.quantity), "reason": reason})

        class Listener(lrvx.ExecutionListener):
            def on_submitted(self, order):
                order_event("SUBMIT", order)

            def on_canceled(self, order):
                ref.counts["cancel_count"] += 1
                order_event("CANCEL", order)

            def on_rejected(self, order, reason):
                ref.counts["reject_count"] += 1
                order_event("REJECT", order, reason=reason)

            def on_replaced(self, old, new):
                ref.counts["modify_count"] += 1
                at_market = new.order_type in ("stop_market", "tp_market", "trailing_stop")
                order_event("MODIFY", new, price=new.trigger_price if at_market else new.price)

            def on_expired(self, order):
                raise AssertionError("no strategy method takes an expiry")

            def on_partially_filled(self, order, fill_qty):
                raise AssertionError("a tape of trades fills an order whole")

            def on_filled(self, order):
                ref.log.append({"record": "fill", "order_id": order.id})

        return Listener()

    def _add_fills(self, fills) -> None:
        logged = [e for e in self.log if e["record"] == "fill"]
        assert [e["order_id"] for e in logged] == [f["order_id"] for f in fills]
        for n, (entry, f) in enumerate(zip(logged, fills), start=1):
            entry.update(fill_id=n, feed_ts_ns=f["timestamp_ns"], symbol_id=f["symbol"],
                         side=f["side"], price_raw=f["price_raw"], qty_raw=f["quantity_raw"],
                         liquidity="MAKER" if f["is_maker"] else "TAKER")

    @property
    def summary(self):
        return {**self.counts, "trade_count": self._trades, "fill_count": len(self.fills),
                "fills": self.fills,
                "total_filled_quantity": pytest.approx(sum(f["quantity"] for f in self.fills))}


# ── The bundle, read back ──────────────────────────────────────────


@pytest.fixture
def clock(monkeypatch):
    """A wall clock that moves on at every reading, so records written one
    after the other never share a time."""
    ticks = itertools.count(time.time_ns())
    monkeypatch.setattr(time, "time_ns", lambda: next(ticks))


def _member(path: Path, name: str):
    with tarfile.open(path, "r") as tf:
        return json.loads(tf.extractfile(name).read())


def _summary(path: Path):
    return _member(path, "expected_output.json")


def _validate(path: Path):
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", bundle.BundleTrustWarning)
        return bundle.validate_bundle(path)


def _pack(work: Path, source: str, trades, *, tick_size=None, config=None, **tape_options):
    """Packs the strategy with a tape of ``trades``. Returns the bundle and
    the records of its expected trace."""
    strategy, tape_dir = _inputs(work, source, trades, **tape_options)
    path = bundle.pack_bundle(strategy=strategy, tape=tape_dir, output=work / "b.tar",
                              tick_size=tick_size, config=config)
    return path, read_trace(expected_trace(path, work))


def _timeline(recs):
    """All records of a trace by the wall clock, in the form of
    ``_Backtest.log``. A signal has the time of the first record it caused
    and goes before it."""
    rows = []
    for s in recs["signals"]:
        rows.append((s["run_ts_ns"], 0, {
            "record": "signal", "name": s["name"], "signal_id": s["signal_id64"],
            "feed_ts_ns": s["feed_ts_ns"],
            "payload": json.loads(s["payload"]) if s["payload"] else None}))
    for o in recs["orders"]:
        rows.append((o["run_ts_ns"], 1, {
            "record": "order", "kind": OrderEventKind(o["event_kind"]).name,
            **{k: o[k] for k in ("order_id", "parent_signal_id", "feed_ts_ns", "symbol_id",
                                 "side", "order_type", "price_raw", "qty_raw", "reason")}}))
    for f in recs["fills"]:
        rows.append((f["run_ts_ns"], 1, {
            "record": "fill", "liquidity": FillLiquidity(f["liquidity"]).name,
            **{k: f[k] for k in ("fill_id", "order_id", "feed_ts_ns", "symbol_id", "side",
                                 "price_raw", "qty_raw")}}))
    return [row for _, _, row in sorted(rows, key=lambda r: r[:2])]


def _brief(recs):
    """The timeline as short names: ``limit`` for a signal, ``SUBMIT`` for an
    order event, ``fill`` for a fill."""
    names = {"signal": "name", "order": "kind", "fill": "record"}
    return [row[names[row["record"]]] for row in _timeline(recs)]


def _events(recs):
    return [(OrderEventKind(o["event_kind"]).name, o["price_raw"], o["qty_raw"], o["reason"])
            for o in recs["orders"]]


# ── A bundle against the backtest ──────────────────────────────────


def _case(name, source, trades, **options):
    return pytest.param(source, trades, options, id=name)


CASES = [
    _case("buy when flat", BUY_IF_FLAT, [100.0, 101.0, 102.0, 103.0, 104.0]),
    _case("buy, sell, buy again by position", _source("""
        if self.position() == 0: self.market_buy(1.0)
        elif self.n % 3 == 0: self.market_sell(2.0)
        elif self.position() < 0: self.market_buy(0.5)
    """), [100.0, 101.0, 102.0, 103.0, 104.0, 105.0, 106.0]),
    _case("stop and take profit sent from on_fill", _source(
        "if self.n == 1: self.limit_buy(99.0, 1.0)", """
        if ev.side == "buy":
            self.stop_market("sell", 95.0, 1.0)
            self.take_profit_market("sell", 104.0, 1.0)
        else:
            self.cancel_all_orders()
        """), [100.0, 98.0, 97.0, 105.0, 94.0]),
    _case("market order protected from on_fill", _source(
        "if self.n in (1, 4): self.market_buy(1.0)",
        'if ev.side == "buy": self.stop_market("sell", ev.fill_price - 2.0, ev.fill_qty)'),
        [100.0, 99.0, 97.0, 101.0, 100.0, 98.5]),
    _case("cancels and modifies other orders from on_fill", _source("""
        if self.n == 1: self.ids = [self.limit_buy(90.0, 1.0), self.limit_buy(91.0, 1.0)]
        elif self.n == 2: self.market_buy(1.0)
        """, """
        self.cancel_order(self.ids[0])
        self.modify_order(self.ids[1], 92.0, 2.0)
        """), [100.0, 100.0, 100.0]),
    _case("ioc, fok and post only", _source("""
        for tif in ("ioc", "fok", "post_only"):
            self.limit_buy(101.0 if self.n == 1 else 97.0, 1.0, tif=tif)
            self.limit_sell(99.0 if self.n == 2 else 103.0, 2.0, tif=tif)
    """), [100.0, 100.0, 96.0, 104.0]),
    _case("close a long, a short and nothing", _source("""
        if self.n in (1, 3, 6): self.close_position()
        elif self.n == 2: self.market_buy(2.0)
        elif self.n == 4: self.market_sell(3.0)
    """), [100.0, 101.0, 102.0, 103.0, 104.0, 105.0]),
    _case("every conditional order fires", _source("""
        if self.n == 1:
            self.stop_market("sell", 95.0, 1.0)
            self.stop_limit("sell", 96.0, 95.5, 2.0)
            self.take_profit_market("buy", 97.0, 3.0)
            self.take_profit_limit("buy", 98.0, 98.5, 4.0)
            self.trailing_stop("sell", 2.0, 5.0)
            self.trailing_stop_percent("sell", 300, 6.0)
            self.stop_market("buy", 106.0, 7.0)
            self.stop_limit("buy", 105.0, 107.0, 8.0)
            self.take_profit_market("sell", 107.0, 9.0)
            self.take_profit_limit("sell", 104.0, 103.0, 10.0)
    """), [100.0, 101.0, 99.5, 98.75, 97.5, 96.5, 95.75, 94.0, 104.5, 105.5, 106.5, 108.0]),
    _case("modify each kind, cancel one, cancel all", _source("""
        if self.n == 1:
            self.ids = [self.stop_market("sell", 90.0, 1.0),
                        self.take_profit_market("sell", 110.0, 1.0),
                        self.limit_buy(95.0, 1.0),
                        self.stop_limit("sell", 91.0, 90.5, 1.0),
                        self.take_profit_limit("sell", 111.0, 111.5, 1.0),
                        self.trailing_stop("sell", 5.0, 1.0)]
        elif self.n == 2:
            for order, price in zip(self.ids, (92.0, 108.0, 96.0, 90.25, 112.5, 97.0)):
                self.modify_order(order, price, 2.0)
        elif self.n == 3:
            self.cancel_order(self.ids[3])
        elif self.n == 4:
            self.cancel_all_orders()
    """), [100.0, 100.0, 100.0, 100.0, 80.0, 120.0]),
    _case("a modified order fills as modified", _source("""
        if self.n == 1:
            self.ids = [self.limit_buy(95.0, 1.0), self.stop_market("sell", 90.0, 1.0)]
        elif self.n == 2:
            self.modify_order(self.ids[0], 97.0, 3.0)
            self.modify_order(self.ids[1], 94.0, 2.0)
    """), [100.0, 100.0, 96.5, 93.0]),
    _case("acts on orders that are gone", _source("""
        if self.n == 1: self.ids = [self.market_buy(1.0), self.limit_buy(90.0, 1.0)]
        elif self.n == 2: self.cancel_order(self.ids[1])
        else:
            self.cancel_order(self.ids[0])
            self.cancel_order(self.ids[1])
            self.modify_order(self.ids[1], 91.0, 1.0)
            self.modify_order(999, 91.0, 1.0)
            self.cancel_all_orders()
    """), [100.0, 100.0, 100.0]),
    _case("prices off the tick", _source("""
        if self.n == 1:
            self.limit_buy(98.25, 1.0)
            self.stop_market("sell", 95.25, 1.0)
            self.stop_limit("sell", 95.0, 94.75, 1.0)
            self.trailing_stop("sell", 0.25, 1.0)
            self.ids = [self.limit_buy(98.5, 1.0), self.limit_buy(97.0, 1.0)]
        elif self.n == 2:
            self.modify_order(self.ids[1], 97.25, 1.0)
    """), [100.0, 100.0, 98.0, 96.0], tick_size=0.5),
    _case("slippage in ticks", _source(
        "self.market_buy(1.0) if self.n % 2 else self.market_sell(2.0)"),
        [100.0, 101.0, 102.0, 103.0], slippage_model="fixed_ticks",
        params={"ticks": 3, "tick_size": 0.5}),
    _case("slippage in basis points", _source(
        "self.market_buy(1.0) if self.n % 2 else self.market_sell(2.0)"),
        [100.0, 101.0, 102.0, 103.0], slippage_model="fixed_bps", params={"bps": 25.0}),
    _case("orders from on_start and on_stop", _source(more="""
        def on_start(self):
            self.limit_buy(99.0, 1.0)
            self.limit_buy(80.0, 1.0)

        def on_stop(self):
            self.cancel_all_orders()
            self.close_position()
    """), [100.0, 98.0, 101.0]),
    _case("sends again when an order is taken off", _source("""
        if self.n == 1: self.ids.append(self.limit_buy(90.0, 1.0))
        elif self.n == 2: self.cancel_order(self.ids[0])
    """, more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "CANCELED": self.market_sell(0.5)
    """), [100.0, 101.0, 102.0]),
    _case("follows the side and size of each trade", _source("""
        if trade.is_buy: self.market_buy(trade.quantity)
        else: self.limit_sell(trade.price + 1.0, trade.quantity)
    """), [(100.0, 1.5, True), (101.0, 0.25, False), (103.0, 2.0, True), (102.5, 1.0, False)]),
    _case("prices and sizes that binary fractions miss", _source("""
        if self.n == 1:
            self.limit_buy(4.35, 0.29)
            self.stop_market("sell", 4.02, 0.57)
            self.trailing_stop("sell", 1.13, 0.58)
        elif self.n == 2: self.market_sell(1.16)
    """), [4.6, (4.31, 0.29, False), (4.02, 1.1, False), (2.03, 0.07, False)]),
    _case("a signal the simulator does not take", _source("""
        if self.n == 2: self.emit_provide_liquidity(self.symbols[0], 99.0, 101.0, 1.0)
        elif self.n == 3: self.market_buy(1.0)
    """), [100.0, 100.0, 100.0]),
    _case("no orders at all", _source(), [100.0, 101.0]),
]


@pytest.mark.parametrize("source, trades, options", CASES)
def test_a_bundle_records_what_the_backtest_does(tmp_path, clock, source, trades, options):
    options = dict(options)
    model, params = options.pop("slippage_model", "none"), options.pop("params", {})
    config = {"slippage_model": model, "slippage_params": params}
    path, recs = _pack(tmp_path, source, trades, config=config, **options)
    ref = _Backtest(tmp_path / "strategy.py", tmp_path / "tape", trades=len(trades),
                    slippage_model=model, **{f"slippage_{k}": v for k, v in params.items()},
                    **options)

    assert _summary(path) == ref.summary
    assert _timeline(recs) == ref.log
    res = _validate(path)
    assert res.matches, res.diff


_RANDOM = """
import random

import lrvx


class Strat(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.rng = random.Random({seed})
        self.ids = []

    def place(self, near):
        rng = self.rng
        side = rng.choice(["buy", "sell"])
        qty = rng.randint(1, 300) / 100
        price, other = (round(near + rng.randint(-300, 300) / 100, 2) for _ in range(2))
        kind = rng.choice(["market", "limit", "stop", "stop_limit", "tp", "tp_limit", "trail",
                           "trail_bps", "close"])
        if kind == "market":
            order = getattr(self, "market_" + side)(qty)
        elif kind == "limit":
            tif = rng.choice(["gtc", "gtc", "ioc", "fok", "post_only"])
            order = getattr(self, "limit_" + side)(price, qty, tif=tif)
        elif kind == "stop":
            order = self.stop_market(side, price, qty)
        elif kind == "stop_limit":
            order = self.stop_limit(side, price, other, qty)
        elif kind == "tp":
            order = self.take_profit_market(side, price, qty)
        elif kind == "tp_limit":
            order = self.take_profit_limit(side, price, other, qty)
        elif kind == "trail":
            order = self.trailing_stop(side, rng.randint(1, 200) / 100, qty)
        elif kind == "trail_bps":
            order = self.trailing_stop_percent(side, rng.randint(1, 200), qty)
        else:
            order = self.close_position()
        self.ids.append(order)

    def on_trade(self, ctx, trade):
        rng = self.rng
        for _ in range(rng.randint(0, 2)):
            self.place(trade.price)
        if self.ids and rng.random() < 0.3:
            self.modify_order(rng.choice(self.ids), round(trade.price - 1.37, 2),
                              rng.randint(1, 300) / 100)
        if self.ids and rng.random() < 0.3:
            self.cancel_order(rng.choice(self.ids))
        if rng.random() < 0.1:
            self.cancel_all_orders()

    def on_fill(self, ctx, ev):
        if self.rng.random() < 0.3:
            self.place(ev.fill_price)
"""


@pytest.mark.parametrize("seed", range(12))
def test_a_bundle_of_a_random_strategy_records_what_the_backtest_does(tmp_path, clock, seed):
    trades = [round(100.0 + 2.5 * ((i * (seed + 3)) % 7 - 3) / 3 + i * 0.01, 2)
              for i in range(60)]
    path, recs = _pack(tmp_path, _RANDOM.format(seed=seed), trades)
    ref = _Backtest(tmp_path / "strategy.py", tmp_path / "tape", trades=len(trades))
    assert len(ref.fills) > 10
    assert _summary(path) == ref.summary
    assert _timeline(recs) == ref.log
    res = _validate(path)
    assert res.matches, res.diff


def test_the_strategy_hears_what_it_hears_in_a_backtest(tmp_path, monkeypatch):
    """Its position, its fills and its order updates, at pack and at replay."""
    strategy, tape_dir = _inputs(tmp_path, "import session_probe\n" + _source("""
        session_probe.heard.append((self.n, self.position(), trade.price, trade.quantity,
                                    trade.is_buy))
        if self.n == 1: self.limit_buy(99.0, 1.5)
        elif self.n == 3: self.stop_market("sell", 97.5, 1.5)
        elif self.n == 5: self.ids.append(self.limit_buy(90.0, 1.0))
        elif self.n == 6: self.cancel_order(self.ids[0])
    """, """
        session_probe.heard.append(("fill", ev.side, ev.fill_qty, ev.fill_price, ev.is_maker,
                                    self.position()))
    """, """
        def on_order_update(self, ctx, ev):
            session_probe.heard.append((ev.status, ev.order_type, ev.exchange_ts_ns))
    """), [(100.0, 1.0, True), (98.5, 2.0, False), 99.0, 97.0, 97.0, 97.0])

    def heard(run):
        probe = types.SimpleNamespace(heard=[])
        monkeypatch.setitem(sys.modules, "session_probe", probe)
        run()
        return probe.heard

    path = tmp_path / "b.tar"
    backtest = heard(lambda: _Backtest(strategy, tape_dir, trades=6))
    assert ("fill", "buy", 1.5, 99.0, True, 1.5) in backtest
    assert ("fill", "sell", 1.5, 97.0, False, 0.0) in backtest
    assert (3, 1.5, 99.0, 1.0, False) in backtest
    assert heard(lambda: bundle.pack_bundle(strategy=strategy, tape=tape_dir,
                                            output=path)) == backtest
    assert heard(lambda: _validate(path)) == backtest


# ── The same by hand ───────────────────────────────────────────────


def test_a_strategy_that_buys_when_flat_buys_once(tmp_path):
    path, _ = _pack(tmp_path, BUY_IF_FLAT, [100.0, 101.0, 102.0, 103.0, 104.0])
    assert _summary(path) == {
        "trade_count": 5, "fill_count": 1, "total_filled_quantity": 1.0,
        "fills": [{"symbol": 1, "side": "buy", "price": 100.0, "quantity": 1.0}],
        "cancel_count": 0, "modify_count": 0, "reject_count": 0}
    assert _member(path, "manifest.json")[SESSION] is True


def test_time_in_force_is_kept(tmp_path):
    """At a price nobody trades at, an ioc order is taken off and a post-only
    order rests; at one that crosses, the ioc order fills and the post-only
    order is refused. A fok order is refused at any price: a tape of trades
    shows no size in the book to fill it whole from."""
    path, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.limit_buy(99.0, 1.0, tif="ioc")
        elif self.n == 2: self.limit_buy(101.0, 2.0, tif="fok")
        elif self.n == 3: self.limit_buy(101.0, 3.0, tif="ioc")
        elif self.n == 4: self.limit_buy(101.0, 4.0, tif="post_only")
        elif self.n == 5: self.limit_buy(99.0, 5.0, tif="post_only")
    """), [100.0] * 5 + [98.0])
    out = _summary(path)
    assert [(f["price"], f["quantity"]) for f in out["fills"]] == [(100.0, 3.0), (99.0, 5.0)]
    assert (out["cancel_count"], out["reject_count"]) == (1, 2)
    assert [(kind, qty // UNIT) for kind, _, qty, _ in _events(recs)] == [
        ("SUBMIT", 1), ("CANCEL", 1), ("SUBMIT", 2), ("REJECT", 2), ("SUBMIT", 3),
        ("SUBMIT", 4), ("REJECT", 4), ("SUBMIT", 5)]
    assert recs["orders"][3]["reason"] == "fok_not_fillable"
    assert [FillLiquidity(f["liquidity"]).name for f in recs["fills"]] == ["TAKER", "MAKER"]


def test_close_position_sells_what_is_held(tmp_path):
    path, _ = _pack(tmp_path, _source("""
        if self.n == 1: self.market_buy(2.0)
        elif self.n == 2: self.market_buy(0.5)
        elif self.n >= 3: self.close_position()
    """), [100.0, 101.0, 102.0, 103.0])
    assert [(f["side"], f["price"], f["quantity"]) for f in _summary(path)["fills"]] == [
        ("buy", 100.0, 2.0), ("buy", 101.0, 0.5), ("sell", 102.0, 2.5)]


@pytest.mark.parametrize("send, trades, trade, price", [
    pytest.param('self.stop_market("sell", 95.0, 1.0)', [100.0, 96.0, 94.0, 90.0], 3, 94.0,
                 id="stop"),
    # A take profit gets its trigger, not the better price of the trade.
    pytest.param('self.take_profit_market("sell", 105.0, 1.0)', [100.0, 104.0, 106.0, 110.0],
                 3, 105.0, id="take profit"),
    # The highest trade is 106, so the stop is at 104 when 103 trades.
    pytest.param('self.trailing_stop("sell", 2.0, 1.0)', [100.0, 106.0, 104.5, 103.0, 90.0],
                 4, 103.0, id="trailing"),
])
def test_a_conditional_order_fills_on_the_trade_that_reaches_it(
        tmp_path, send, trades, trade, price):
    path, recs = _pack(tmp_path, _source(f"if self.n == 1: {send}"), trades)
    assert [(f["side"], f["price"]) for f in _summary(path)["fills"]] == [("sell", price)]
    assert recs["fills"][0]["feed_ts_ns"] == trade * SECOND


@pytest.mark.parametrize("config, buy, sell", [
    ({"slippage_model": "fixed_ticks", "slippage_params": {"ticks": 2, "tick_size": 0.5}},
     101 * UNIT, 199 * UNIT),
    ({"slippage_model": "fixed_bps", "slippage_params": {"bps": 50.0}},
     10050000000, 199 * UNIT),
], ids=["ticks", "basis points"])
def test_slippage_moves_each_fill_against_the_order(tmp_path, config, buy, sell):
    path, recs = _pack(tmp_path, _source(
        "self.market_buy(1.0) if self.n == 1 else self.market_sell(1.0)"),
        [100.0, 200.0], config=config)
    assert [f["price_raw"] for f in recs["fills"]] == [buy, sell]
    res = _validate(path)
    assert res.matches, res.diff


def test_an_order_off_the_tick_is_one_reject_with_its_reason(tmp_path):
    path, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.limit_buy(98.123, 1.0)
        elif self.n == 2: self.stop_market("sell", 95.001, 2.0)
        elif self.n == 3: self.limit_buy(98.12, 3.0)
    """), [100.0, 100.0, 100.0, 98.0], tick_size=0.01)
    assert _events(recs) == [
        ("REJECT", 9812300000, 1 * UNIT, "price_off_tick"),
        ("REJECT", 0, 2 * UNIT, "trigger_off_tick"),
        ("SUBMIT", 9812000000, 3 * UNIT, "")]
    assert [s["name"] for s in recs["signals"]] == ["limit", "stop_market", "limit"]
    out = _summary(path)
    assert (out["reject_count"], out["cancel_count"], out["fill_count"]) == (2, 0, 1)
    res = _validate(path)
    assert res.matches, res.diff


def test_without_a_tick_no_price_is_refused(tmp_path):
    path, recs = _pack(tmp_path, _source("if self.n == 1: self.limit_buy(98.123, 1.0)"),
                       [100.0, 98.0])
    assert _events(recs) == [("SUBMIT", 9812300000, UNIT, "")]
    assert _summary(path)["fills"][0]["price"] == 98.123


def test_the_strategy_runs_on_the_symbol_the_bundle_names(tmp_path):
    strategy, tape_dir = _inputs(tmp_path, _source("""
        if self.symbol_names == ["ETHUSDT"] and self.position() == 0: self.market_buy(1.0)
    """), [100.0, 101.0])
    path = bundle.pack_bundle(strategy=strategy, tape=tape_dir, output=tmp_path / "b.tar",
                              symbol_name="ETHUSDT")
    assert _summary(path)["fill_count"] == 1
    res = _validate(path)
    assert res.matches, res.diff


def test_a_strategy_that_takes_no_symbols_runs(tmp_path):
    source = BUY_IF_FLAT.replace("(self, symbols)", "(self)").replace("(symbols)", "([1])")
    path, _ = _pack(tmp_path, source, [100.0, 101.0])
    assert _summary(path)["fill_count"] == 1


# ── The trace ──────────────────────────────────────────────────────


def test_order_events_come_in_the_order_the_simulator_made_them(tmp_path, clock):
    path, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.ids = [self.limit_buy(95.0, 1.0), self.limit_buy(94.0, 1.0)]
        elif self.n == 2:
            self.modify_order(self.ids[1], 93.0, 2.0)
            self.cancel_order(self.ids[0])
        elif self.n == 3: self.cancel_all_orders()
    """), [100.0, 100.0, 100.0])
    first, second = (s["signal_id64"] for s in recs["signals"][:2])
    assert first != second
    assert [(OrderEventKind(o["event_kind"]).name, o["order_id"], o["feed_ts_ns"] // SECOND)
            for o in recs["orders"]] == [
        ("SUBMIT", first, 1), ("SUBMIT", second, 1), ("MODIFY", second, 2),
        ("CANCEL", first, 2), ("CANCEL", second, 3)]
    assert all(o["parent_signal_id"] == o["order_id"] for o in recs["orders"])
    assert [(s["name"], s["signal_id64"], s["feed_ts_ns"] // SECOND)
            for s in recs["signals"]] == [
        ("limit", first, 1), ("limit", second, 1), ("modify", second, 2),
        ("cancel", first, 2), ("cancel_all", 0, 3)]
    assert _brief(recs) == ["limit", "SUBMIT", "limit", "SUBMIT", "modify", "MODIFY",
                            "cancel", "CANCEL", "cancel_all", "CANCEL"]
    out = _summary(path)
    assert (out["cancel_count"], out["modify_count"]) == (2, 1)


@pytest.mark.parametrize("place, new, recorded", [
    ('self.stop_market("sell", 4.0, 1.0)', 4.14, 414000000),
    ('self.take_profit_market("sell", 4.7, 1.0)', 4.56, 456000000),
    ('self.trailing_stop("sell", 0.5, 1.0)', 4.02, 402000000),
    ('self.limit_buy(4.0, 1.0)', 4.27, 427000000),
    ('self.stop_limit("sell", 4.1, 4.0, 1.0)', 4.06, 406000000),
    ('self.take_profit_limit("sell", 4.7, 4.8, 1.0)', 4.64, 464000000),
], ids=["stop", "take profit", "trailing", "limit", "stop limit", "take profit limit"])
def test_a_modify_records_the_price_it_moved(tmp_path, place, new, recorded):
    """The trigger of an order that fills at market, the limit of any other."""
    _, recs = _pack(tmp_path, _source(f"""
        if self.n == 1: self.ids.append({place})
        elif self.n == 2: self.modify_order(self.ids[0], {new}, 0.29)
    """), [4.3, 4.3, 4.3])
    assert _events(recs)[1] == ("MODIFY", recorded, 29000000, "")


@pytest.mark.parametrize("price", [98.29, 4.35])
def test_fills_are_numbered_and_hold_whole_units(tmp_path, price):
    """Cutting 4.35 or 0.29 to whole units instead of rounding loses one."""
    assert (int(4.35 * 1e8), int(0.29 * 1e8)) == (435000000 - 1, 29000000 - 1)
    raw = round(price * 100) * 10**6
    _, recs = _pack(tmp_path, _source(f"""
        if self.n == 1: self.limit_buy({price}, 0.29)
        elif self.n == 2: self.market_sell(0.29)
        elif self.n == 3: self.market_sell(0.57)
    """), [price + 1.0, price, price])
    buy, sell, again = (s["signal_id64"] for s in recs["signals"])
    assert [(f["fill_id"], f["order_id"], f["side"], f["price_raw"], f["qty_raw"],
             FillLiquidity(f["liquidity"]).name, f["feed_ts_ns"] // SECOND)
            for f in recs["fills"]] == [
        (1, buy, 0, raw, 29000000, "MAKER", 2),
        (2, sell, 1, raw, 29000000, "TAKER", 2),
        (3, again, 1, raw, 57000000, "TAKER", 3)]
    assert [(o["side"], o["price_raw"], o["qty_raw"], o["order_type"])
            for o in recs["orders"]] == [
        (0, raw, 29000000, 1), (1, 0, 29000000, 0), (1, 0, 57000000, 0)]


def test_a_fill_comes_before_what_the_strategy_sends_in_answer(tmp_path, clock):
    _, recs = _pack(tmp_path, _source(
        "if self.n == 1: self.limit_buy(99.0, 1.0)\nelif self.n == 3: self.market_buy(1.0)",
        'if ev.side == "buy": self.stop_market("sell", 90.0, 1.0)'), [100.0, 98.0, 98.0])
    assert _brief(recs) == [
        "limit", "SUBMIT", "fill", "stop_market", "SUBMIT",
        "market", "SUBMIT", "fill", "stop_market", "SUBMIT"]


def test_a_fill_has_the_time_of_its_trade_not_of_the_next_record(tmp_path, monkeypatch, clock):
    """A strategy that only looks at the clock on each trade finds the fill
    written before it is called for the next one."""
    probe = types.SimpleNamespace(times=[])
    monkeypatch.setitem(sys.modules, "session_probe", probe)
    _, recs = _pack(tmp_path, "import session_probe\n" + _source("""
        session_probe.times.append(time.time_ns())
        if self.n == 1: self.limit_buy(99.0, 1.0)
    """), [100.0, 98.0, 98.0, 98.0])
    first, second, third, _ = probe.times
    assert first < recs["orders"][0]["run_ts_ns"] < second
    assert second < recs["fills"][0]["run_ts_ns"] < third


def test_the_trace_names_the_strategy_and_the_time_of_the_run(tmp_path):
    before = time.time_ns()
    path, recs = _pack(tmp_path, BUY_IF_FLAT, [100.0, 101.0])
    after = time.time_ns()
    trace = lrvx.TraceReader(str(tmp_path / "unpacked" / "expected.lrvxrun"))
    sha256 = _member(path, "manifest.json")["strategy_sha256"]
    assert (trace.strategy_id, trace.strategy_hash) == ("strategy", sha256[:16])
    assert (before <= trace.run_started_ns <= recs["signals"][0]["run_ts_ns"]
            <= recs["fills"][0]["run_ts_ns"] <= trace.run_ended_ns <= after)


def test_a_cancel_all_sent_from_on_fill_comes_after_that_fill(tmp_path, clock):
    """A market order fills while it is being sent, and the strategy answers
    the fill with a cancel-all. The cancel-all is not the cause of the market
    order's submit, and the market order is."""
    _, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.limit_buy(90.0, 1.0)
        elif self.n == 2: self.market_buy(1.0)
    """, "self.cancel_all_orders()"), [100.0, 101.0, 102.0])
    assert _brief(recs) == ["limit", "SUBMIT", "market", "SUBMIT", "fill",
                            "cancel_all", "CANCEL"]


def test_a_cancel_sent_from_an_order_update_comes_after_the_submit(tmp_path, clock):
    """The strategy takes an order off as soon as it hears it was accepted,
    while the order is still being sent."""
    _, recs = _pack(tmp_path, _source("if self.n == 1: self.limit_buy(90.0, 1.0)", more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "ACCEPTED": self.cancel_order(ev.order_id)
    """), [100.0, 101.0])
    assert _brief(recs) == ["limit", "SUBMIT", "cancel", "CANCEL"]


def test_a_modify_sent_from_an_order_update_comes_after_the_submit(tmp_path, clock):
    _, recs = _pack(tmp_path, _source("if self.n == 1: self.limit_buy(90.0, 1.0)", more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "ACCEPTED": self.modify_order(ev.order_id, 91.0, 1.0)
    """), [100.0, 101.0])
    assert _brief(recs) == ["limit", "SUBMIT", "modify", "MODIFY"]


def test_a_cancel_all_sent_when_an_ioc_is_taken_off_comes_after_that(tmp_path, clock):
    """The simulator takes the ioc order off by itself. The cancel-all the
    strategy answers with is the cause of the other cancel only."""
    _, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.ids.append(self.limit_buy(90.0, 1.0))
        elif self.n == 2: self.limit_buy(95.0, 1.0, tif="ioc")
    """, more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "CANCELED" and ev.order_id not in self.ids: self.cancel_all_orders()
    """), [100.0, 101.0, 102.0])
    assert _brief(recs) == ["limit", "SUBMIT", "limit", "SUBMIT", "CANCEL",
                            "cancel_all", "CANCEL"]


def test_a_cancel_all_sent_when_a_cancel_is_done_comes_after_it(tmp_path, clock):
    """The strategy takes one order off and, on hearing it is gone, all the
    others. The first cancel is the cause of the first event only."""
    _, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.ids = [self.limit_buy(90.0, 1.0), self.limit_buy(89.0, 1.0)]
        elif self.n == 2: self.cancel_order(self.ids[0])
    """, more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "CANCELED" and ev.order_id == self.ids[0]: self.cancel_all_orders()
    """), [100.0, 101.0, 102.0])
    assert _brief(recs) == ["limit", "SUBMIT", "limit", "SUBMIT", "cancel", "CANCEL",
                            "cancel_all", "CANCEL"]


def test_a_cancel_all_sent_from_another_cancel_all_comes_after_its_first_cancel(tmp_path, clock):
    _, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.ids = [self.limit_buy(90.0, 1.0), self.limit_buy(89.0, 1.0)]
        elif self.n == 2: self.cancel_all_orders()
    """, more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "CANCELED" and self.ids:
                self.ids = []
                self.emit_cancel_all(self.symbols[0])
    """), [100.0, 101.0, 102.0])
    assert _brief(recs)[4:] == ["cancel_all", "CANCEL", "cancel_all", "CANCEL"]


def test_a_cancel_sent_for_an_ioc_already_taken_off_comes_after_that(tmp_path, clock):
    _, recs = _pack(tmp_path, _source(
        "if self.n == 1: self.limit_buy(95.0, 1.0, tif=\"ioc\")", more="""
        def on_order_update(self, ctx, ev):
            if ev.status == "CANCELED": self.cancel_order(ev.order_id)
    """), [100.0, 101.0])
    assert _brief(recs) == ["limit", "SUBMIT", "CANCEL", "cancel"]


def test_a_cancel_and_a_modify_name_the_symbol_of_their_order(tmp_path):
    _, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.ids.append(self.limit_buy(90.0, 1.0))
        elif self.n == 2: self.modify_order(self.ids[0], 91.0, 1.0)
        elif self.n == 3: self.cancel_order(self.ids[0])
        elif self.n == 4: self.emit_limit_buy(5, 90.0, 1.0)
    """), [100.0, 101.0, 102.0, 103.0])
    assert [(s["name"], s["symbol_ids"]) for s in recs["signals"]] == [
        ("limit", [1]), ("modify", [1]), ("cancel", [1]), ("limit", [5])]


CANCEL_ALL_ON_THE_SECOND_TRADE = """
    if self.n == 1: self.limit_buy(90.0, 1.0)
    elif self.n == 2: self.cancel_all_orders()
"""
TWO_ORDERS_THEN_A_CANCEL_ALL_FOR_ONE = ["limit", "SUBMIT", "limit", "SUBMIT", "cancel", "CANCEL",
                                        "cancel_all", "CANCEL"]


def test_the_strategy_finds_its_own_class(tmp_path):
    """A strategy may look itself up by its class, or refuse to be anything
    but that class."""
    _, recs = _pack(tmp_path, _source("""
        assert type(self) is Strat and SIZES[type(self)] == 2.0
        assert not Strat.__subclasses__() and set(vars(self)) == {"n", "ids"}
        self.limit_buy(90.0, SIZES[type(self)])
    """) + "\n\nSIZES = {Strat: 2.0}\n", [100.0])
    assert [s["name"] for s in recs["signals"]] == ["limit"]


def test_a_strategy_whose_subclasses_need_an_argument_runs(tmp_path):
    _, recs = _pack(tmp_path, _source(CANCEL_ALL_ON_THE_SECOND_TRADE, more="""
        def __init_subclass__(cls, *, venue, **kwargs):
            super().__init_subclass__(**kwargs)
    """), [100.0, 101.0])
    assert [s["name"] for s in recs["signals"]] == ["limit", "cancel_all"]


def test_a_strategy_with_its_own_cancel_all_runs_that(tmp_path):
    _, recs = _pack(tmp_path, _source("""
        if self.cancel_all_orders() == "done": self.limit_buy(90.0, 1.0)
    """, more="""
        def cancel_all_orders(self):
            super().cancel_all_orders()
            return "done"
    """), [100.0])
    assert [s["name"] for s in recs["signals"]] == ["cancel_all", "limit"]


@pytest.mark.parametrize("keep, slots, call", [
    ("", '__slots__ = ("n", "ids", "clear")', "self.cancel_all_orders()"),
    ("", '__slots__ = ("n", "ids", "clear")', "self.emit_cancel_all(self.symbols[0])"),
    ("self.clear = self.cancel_all_orders", "", "self.clear()"),
], ids=["slots", "slots, emit", "kept in __init__"])
def test_the_time_of_a_cancel_all_is_noted(tmp_path, clock, keep, slots, call):
    """The cancel-all answers the end of the first order, so it comes after
    that order's cancel and before the second one's."""
    source = _source("""
        if self.n == 1: self.ids = [self.limit_buy(90.0, 1.0), self.limit_buy(89.0, 1.0)]
        elif self.n == 2: self.cancel_order(self.ids[0])
    """, more=f"""
        def on_order_update(self, ctx, ev):
            if ev.status == "CANCELED" and ev.order_id == self.ids[0]: {call}
    """)
    source = source.replace("        self.n = 0\n", f"        self.n = 0\n        {keep}\n", 1)
    source = source.replace("class Strat(lrvx.Strategy):\n",
                            f"class Strat(lrvx.Strategy):\n    {slots}\n", 1)
    _, recs = _pack(tmp_path, source, [100.0, 101.0, 102.0])
    assert _brief(recs) == TWO_ORDERS_THEN_A_CANCEL_ALL_FOR_ONE


@pytest.fixture
def shared_class(tmp_path, monkeypatch):
    """A strategy class in a module that strategy files import, so it is the
    same class in every run. It has its own ``cancel_all_orders``."""
    monkeypatch.syspath_prepend(str(tmp_path))
    (tmp_path / "shared_strategies.py").write_text(_source(CANCEL_ALL_ON_THE_SECOND_TRADE, more="""
        fail = False
        def cancel_all_orders(self):
            super().cancel_all_orders()
    """).replace("        self.n = 0\n", """        self.n = 0
        if self.fail: raise RuntimeError("no such strategy")
""", 1))
    yield importlib.import_module("shared_strategies").Strat
    del sys.modules["shared_strategies"]


def test_a_class_is_as_it_was_after_the_run(tmp_path, shared_class):
    before = dict(vars(shared_class))
    source = "from shared_strategies import Strat\n"
    _pack(tmp_path / "good", source, [100.0, 101.0])
    assert dict(vars(shared_class)) == before

    shared_class.fail = True
    with pytest.raises(RuntimeError, match="no such strategy"):
        _pack(tmp_path / "bad", source, [100.0, 101.0])
    shared_class.fail = False
    assert dict(vars(shared_class)) == before


def test_a_class_is_as_it_was_after_two_runs_at_once(shared_class):
    """The second run tries to begin during the first and ends after it."""
    before = dict(vars(shared_class))
    first_runs, second_runs, first_ended = (threading.Event() for _ in range(3))

    def second():
        first_runs.wait()
        with bundle._SessionTrace(None, None, 1).noting_cancel_alls(shared_class):
            second_runs.set()
            first_ended.wait()

    thread = threading.Thread(target=second, daemon=True)
    thread.start()
    with bundle._SessionTrace(None, None, 1).noting_cancel_alls(shared_class):
        first_runs.set()
        second_runs.wait(timeout=0.2)
    first_ended.set()
    thread.join()
    assert dict(vars(shared_class)) == before


@pytest.mark.parametrize("told, kind", [("on_expired", "EXPIRE"), ("on_canceled", "CANCEL")])
def test_an_order_that_ends_by_itself_is_recorded_when_it_ends(tmp_path, monkeypatch, clock,
                                                               told, kind):
    """No strategy method takes an expiry, so the bundle is told on the
    second trade that the resting order is gone. The cancel-all the strategy
    sends on the third is a later matter."""
    class Runner(lrvx.BacktestRunner):
        trades = 0

        def add_execution_listener(self, listener):
            class Keep(lrvx.ExecutionListener):
                def on_submitted(self, order):
                    self.order = order

            self.told, self.keep = listener, Keep()
            super().add_execution_listener(listener)
            super().add_execution_listener(self.keep)

        def session_trade(self, *trade):
            self.trades += 1
            if self.trades == 2:
                getattr(self.told, told)(self.keep.order)
            super().session_trade(*trade)

    monkeypatch.setattr(lrvx, "BacktestRunner", Runner)
    _, recs = _pack(tmp_path, _source("""
        if self.n == 1: self.limit_buy(90.0, 2.0)
        elif self.n == 3: self.cancel_all_orders()
    """), [100.0, 100.0, 100.0])
    assert _events(recs)[:2] == [("SUBMIT", 90 * UNIT, 2 * UNIT, ""),
                                 (kind, 90 * UNIT, 2 * UNIT, "")]
    assert recs["orders"][1]["feed_ts_ns"] == 2 * SECOND
    assert _brief(recs) == ["limit", "SUBMIT", kind, "cancel_all", "CANCEL"]


def test_a_partial_fill_is_recorded_when_it_happens(tmp_path, monkeypatch, clock):
    """A tape of trades fills an order whole, so the bundle is told that each
    fill was a part."""
    class Runner(lrvx.BacktestRunner):
        def add_execution_listener(self, listener):
            class InParts(lrvx.ExecutionListener):
                def on_submitted(self, order):
                    listener.on_submitted(order)

                def on_filled(self, order):
                    listener.on_partially_filled(order, order.quantity)

            self.in_parts = InParts()
            super().add_execution_listener(self.in_parts)

    monkeypatch.setattr(lrvx, "BacktestRunner", Runner)
    _, recs = _pack(tmp_path, _source("self.market_buy(1.0)"), [100.0, 101.0])
    assert _brief(recs) == ["market", "SUBMIT", "fill"] * 2


# ── A bundle packed before ─────────────────────────────────────────


def _pack_before(work: Path, source: str, trades) -> Path:
    """The bundle pack wrote before it ran a session: no session key, and the
    summary and trace of the run it made then."""
    path, _ = _pack(work, source, trades)
    trace = work / "before.lrvxrun"
    output = bundle._run_strategy_against_tape(
        work / "strategy.py", work / "tape", tick_size=None, lrvxrun_out=trace)
    return repack(path, work / "before.tar", trace=trace, expected_output=output,
                  manifest=lambda m: m.pop(SESSION))


def test_a_bundle_packed_before_validates_on_its_own_result(tmp_path):
    """The strategy that buys when flat was never told of a fill, so it
    bought on every trade."""
    prices = [100.0, 101.0, 102.0, 103.0, 104.0]
    old = _pack_before(tmp_path, BUY_IF_FLAT, prices)
    assert SESSION not in _member(old, "manifest.json")
    out = _summary(old)
    assert [f["price"] for f in out["fills"]] == prices
    assert "reject_count" not in out

    res = _validate(old)
    assert res.matches, res.diff
    assert res.actual["fill_count"] == 5
    assert "reject_count" not in res.actual


def test_a_bundle_packed_before_fails_as_a_session(tmp_path):
    old = _pack_before(tmp_path, BUY_IF_FLAT, [100.0, 101.0, 102.0, 103.0, 104.0])
    res = _validate(repack(old, tmp_path / "keyed.tar",
                           manifest=lambda m: m.update({SESSION: True})))
    assert not res.matches
    assert "fill_count: actual=1 expected=5" in res.diff, res.diff
    assert "lrvxrun_signal_count: actual=1 expected=5" in res.diff, res.diff


def test_a_session_bundle_fails_as_one_packed_before(tmp_path):
    path, _ = _pack(tmp_path, BUY_IF_FLAT, [100.0, 101.0, 102.0])
    res = _validate(repack(path, tmp_path / "bare.tar", manifest=lambda m: m.pop(SESSION)))
    assert not res.matches
    assert "fill_count: actual=3 expected=1" in res.diff, res.diff


# ── A changed bundle ───────────────────────────────────────────────

# One fill of each liquidity, a modify, a cancel and a reject.
_BUSY = _source("""
    if self.n == 1:
        self.ids = [self.limit_buy(99.0, 1.0), self.stop_market("sell", 90.0, 1.0)]
    elif self.n == 2: self.modify_order(self.ids[1], 91.0, 2.0)
    elif self.n == 3: self.market_sell(1.0)
    elif self.n == 4: self.cancel_order(self.ids[1])
    elif self.n == 5: self.limit_buy(50.25, 1.0)
""")
_BUSY_TRADES = [100.0, 98.0, 100.0, 100.0, 100.0]


def _pack_busy(work: Path):
    path, recs = _pack(work, _BUSY, _BUSY_TRADES, tick_size=0.5)
    assert [e[0] for e in _events(recs)] == [
        "SUBMIT", "SUBMIT", "MODIFY", "SUBMIT", "CANCEL", "REJECT"]
    assert [FillLiquidity(f["liquidity"]).name for f in recs["fills"]] == ["MAKER", "TAKER"]
    return path, recs


def _with_trace(path: Path, work: Path, recs) -> Path:
    trace = work / "edited.lrvxrun"
    write_trace(trace, recs)
    return repack(path, work / "edited.tar", trace=trace)


def test_an_unchanged_trace_written_again_validates(tmp_path):
    path, recs = _pack_busy(tmp_path)
    res = _validate(_with_trace(path, tmp_path, recs))
    assert res.matches, res.diff
    assert res.expected["lrvxrun_compared"] == "signal, order event and fill records"


def _set(kind, index, **fields):
    names = {"signals": "lrvxrun_signals", "orders": "lrvxrun_order_events",
             "fills": "lrvxrun_fills"}
    return pytest.param(lambda recs: recs[kind][index].update(fields), names[kind],
                        id=f"{kind[:-1]} {index} {' '.join(fields)}")


@pytest.mark.parametrize("edit, where", [
    _set("signals", 0, name="market"),
    _set("signals", 1, payload=b'{"trigger_price_raw":9000000001}'),
    _set("signals", 3, feed_ts_ns=4 * SECOND),
    _set("signals", 4, signal_id64=1),
    _set("orders", 0, event_kind=int(OrderEventKind.ACK)),
    _set("orders", 0, order_type=2),
    _set("orders", 1, parent_signal_id=1),
    _set("orders", 2, price_raw=91 * UNIT + 1),
    _set("orders", 2, qty_raw=2 * UNIT - 1),
    _set("orders", 3, side=0),
    _set("orders", 4, event_kind=int(OrderEventKind.EXPIRE)),
    _set("orders", 5, reason="post_only"),
    _set("orders", 5, event_kind=int(OrderEventKind.SUBMIT)),
    _set("fills", 0, liquidity=int(FillLiquidity.TAKER)),
    _set("fills", 0, feed_ts_ns=1 * SECOND),
    _set("fills", 1, price_raw=100 * UNIT + 1),
    _set("fills", 1, qty_raw=UNIT - 1),
    _set("fills", 1, fill_id=3),
    _set("fills", 1, order_id=7),
])
def test_a_changed_trace_record_fails(tmp_path, edit, where):
    path, recs = _pack_busy(tmp_path)
    edit(recs)
    res = _validate(_with_trace(path, tmp_path, recs))
    assert not res.matches
    assert res.diff and all(d.startswith(where + "[") for d in res.diff), res.diff


@pytest.mark.parametrize("kind, count", [
    ("signals", "lrvxrun_signal_count"), ("orders", "lrvxrun_order_count"),
    ("fills", "lrvxrun_fill_count")])
def test_a_missing_trace_record_fails(tmp_path, kind, count):
    path, recs = _pack_busy(tmp_path)
    n = len(recs[kind])
    recs[kind].pop()
    res = _validate(_with_trace(path, tmp_path, recs))
    assert not res.matches
    assert f"{count}: actual={n} expected={n - 1}" in res.diff, res.diff


@pytest.mark.parametrize("key, value", [
    ("reject_count", 0), ("cancel_count", 2), ("modify_count", 0), ("trade_count", 6),
    ("fill_count", 1), ("total_filled_quantity", 1.0)])
def test_a_changed_summary_number_fails(tmp_path, key, value):
    path, _ = _pack_busy(tmp_path)
    out = _summary(path)
    was, out[key] = out[key], value
    res = _validate(repack(path, tmp_path / "edited.tar", expected_output=out))
    assert res.diff == [f"{key}: actual={was!r} expected={value!r}"]


@pytest.mark.parametrize("key, value", [("price", 99.5), ("quantity", 2.0), ("side", "sell")])
def test_a_changed_summary_fill_fails(tmp_path, key, value):
    path, _ = _pack_busy(tmp_path)
    out = _summary(path)
    out["fills"][0][key] = value
    res = _validate(repack(path, tmp_path / "edited.tar", expected_output=out))
    assert not res.matches
    assert all(d.startswith("fills") for d in res.diff), res.diff


# ── Tapes ──────────────────────────────────────────────────────────


def test_a_tape_whose_symbol_has_another_id(tmp_path):
    """The run has one symbol, with id 1, whatever id the tape gave it."""
    path, recs = _pack(tmp_path, BUY_IF_FLAT, [100.0, 101.0, 102.0], symbol_id=7)
    assert tape.inspect_tape(tmp_path / "tape").symbol_ids == [7]
    out = _summary(path)
    assert out["trade_count"] == 3
    assert out["fills"] == [{"symbol": 1, "side": "buy", "price": 100.0, "quantity": 1.0}]
    assert recs["orders"][0]["symbol_id"] == recs["fills"][0]["symbol_id"] == 1
    assert recs["signals"][0]["symbol_ids"] == [1]
    res = _validate(path)
    assert res.matches, res.diff


def test_a_tape_of_two_symbols_is_refused(tmp_path):
    strategy, tape_dir = _inputs(tmp_path, BUY_IF_FLAT, [100.0, 5.0, 101.0], symbols=2)
    with pytest.raises(ValueError, match="the tape holds 2 symbols"):
        bundle.pack_bundle(strategy=strategy, tape=tape_dir, output=tmp_path / "b.tar")
    assert not (tmp_path / "b.tar").exists()


def test_an_empty_tape_packs_a_run_with_no_trades(tmp_path):
    path, recs = _pack(tmp_path, _source("self.market_buy(1.0)", more="""
        def on_start(self):
            self.limit_buy(99.0, 1.0)
    """), [])
    assert _summary(path) == {
        "trade_count": 0, "fill_count": 0, "fills": [], "total_filled_quantity": 0,
        "cancel_count": 0, "modify_count": 0, "reject_count": 0}
    assert _brief(recs) == ["limit", "SUBMIT"]
    assert recs["orders"][0]["feed_ts_ns"] == recs["signals"][0]["feed_ts_ns"] == 0
    res = _validate(path)
    assert res.matches, res.diff


# ── A trace that cannot be written ─────────────────────────────────


@pytest.mark.parametrize("method", ["write_signal", "write_order_event", "write_fill"])
def test_a_trace_that_cannot_be_written_stops_pack_and_replay(tmp_path, monkeypatch, method):
    """The second record of the kind fails. Nothing is written after it, no
    bundle is made, and a replay stops the same way."""
    good, _ = _pack(tmp_path / "good", _source("self.market_buy(1.0)"), [100.0, 101.0, 102.0])
    strategy, tape_dir = _inputs(tmp_path / "bad", _source("self.market_buy(1.0)"),
                                 [100.0, 101.0, 102.0])
    written = []

    def watch(name):
        write = getattr(lrvx.TraceRecorder, name)

        def record(self, *args, **kwargs):
            written.append(name)
            if written.count(name) == 2 and name == method:
                raise OSError("disk full")
            return write(self, *args, **kwargs)
        monkeypatch.setattr(lrvx.TraceRecorder, name, record)

    for name in ("write_signal", "write_order_event", "write_fill"):
        watch(name)

    out = tmp_path / "bad" / "b.tar"
    with pytest.raises(RuntimeError, match="disk full") as failed:
        bundle.pack_bundle(strategy=strategy, tape=tape_dir, output=out)
    assert isinstance(failed.value.__cause__, OSError)
    assert written[-1] == method and written.count(method) == 2
    assert not out.exists()

    written.clear()
    with pytest.raises(RuntimeError, match="disk full"):
        _validate(good)


def test_a_trace_that_fails_when_the_run_stops_stops_the_pack(tmp_path, monkeypatch):
    """The last thing a strategy can do is cancel from ``on_stop``."""
    strategy, tape_dir = _inputs(tmp_path, _source(
        "if self.n == 1: self.limit_buy(90.0, 1.0)",
        more="def on_stop(self): self.cancel_all_orders()"), [100.0, 101.0])
    write = lrvx.TraceRecorder.write_order_event

    def refuse_cancel(self, *args, **kwargs):
        if kwargs["event_kind"] == OrderEventKind.CANCEL:
            raise OSError("disk full")
        return write(self, *args, **kwargs)

    monkeypatch.setattr(lrvx.TraceRecorder, "write_order_event", refuse_cancel)
    with pytest.raises(RuntimeError, match="disk full"):
        bundle.pack_bundle(strategy=strategy, tape=tape_dir, output=tmp_path / "b.tar")
