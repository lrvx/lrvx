"""Reproducibility bundle format — `lrvx bundle pack/replay/validate`.

A bundle is a single self-contained tarball that encodes everything
needed to reproduce a backtest result on another machine: strategy
code, the captured tape it ran against, the engine version it was
built with, and the expected output it should reproduce. Packing
runs the strategy in a backtest session over the tape's trades and
captures the run; validating replays it and compares the result with
the expected output field by field (trade count, every fill's symbol,
side, price and quantity, total filled quantity, and the number of
orders cancelled, modified and refused where the bundle has them),
along with the strategy and tape hashes, the engine version and, when
the bundle ships an expected `.lrvxrun`, the trace: every signal,
order-event and fill record field by field for a bundle whose manifest
says its records are comparable (all but `run_ts_ns`, the wall clock),
the record counts for one packed before that, and the fill count alone
for one packed before its trace recorded signals (see
`_trace_holds_signals`).

Bundle layout:

    bundle.tar.zst
    ├── manifest.json          versions + integrity hashes + config
    ├── strategy/
    │   └── strategy.py        the user's strategy module
    ├── config/
    │   └── params.json        runtime params (slippage, queue model,
    │                          initial capital, ...)
    ├── tape/                  the tape this run drove against
    │   ├── manifest.json
    │   └── trades-*.bin
    └── expected_output.json   PnL, fill sequence, final positions

Phase 1 (this build) covers the pack-replay-validate cycle for
single-strategy single-tape bundles. Multi-strategy ensembles and
network/exchange-stub bundles land in follow-up work.
"""
from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import logging
import shutil
import sys
import tarfile
import tempfile
import threading
import time
import warnings
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, Iterator, List, Optional


log = logging.getLogger("lrvx.bundle")


class BundleTrustWarning(RuntimeWarning):
    """Raised via ``warnings.warn`` every time a bundle's strategy code
    is about to execute. Bundles are meant to be shared, so this is not
    an error -- replaying a bundle from someone else's machine is the
    feature -- but callers should see it rather than have arbitrary
    code run silently."""


BUNDLE_FORMAT_VERSION = 1
_MANIFEST_NAME = "manifest.json"
_EXPECTED_OUTPUT_NAME = "expected_output.json"
_EXPECTED_LRVXRUN_DIR = "expected.lrvxrun"
# Bundles packed under the FLOX name carry these instead.
_LEGACY_EXPECTED_RUN_DIR = "expected.floxrun"
_LEGACY_VERSION_KEY = "flox_version"
_SIGNALS_RECORDED_KEY = "lrvxrun_signals_recorded"
_RECORDS_COMPARABLE_KEY = "lrvxrun_records_comparable"
# Pack sent the strategy's cancels and modifies to the simulator and recorded
# them. A bundle without the key was packed when they were dropped, and its
# replay drops them too.
_CANCELS_MODIFIES_KEY = "cancels_and_modifies_routed"
_CANCEL_MODIFY_SIGNALS = frozenset({"cancel", "cancel_all", "modify"})
# Pack recorded the trigger of each conditional order in its submit signal's
# payload. A bundle without the key was packed when the trace had no trigger
# at all, and its replay records none.
_TRIGGERS_RECORDED_KEY = "conditional_triggers_recorded"
_CONDITIONAL_ORDER_TYPES = frozenset(
    {"stop_market", "stop_limit", "tp_market", "tp_limit", "trailing_stop"})
# Pack ran the strategy in a BacktestRunner session. A bundle without the key
# was packed by _run_strategy_against_tape, where the strategy heard of none
# of its fills, and its replay goes there again.
_BACKTEST_SESSION_KEY = "backtest_session"
# Pack recorded the flags of each order (post-only, reduce-only, ioc) in its
# order events. A bundle without the key was packed when they were all 0, and
# its replay records 0.
_ORDER_FLAGS_KEY = "order_flags_recorded"
_COMPARED_RECORDS = "signal, order event and fill records"
_COMPARED_ALL = "signals, order events, fills"
# The trace record fields two replays of one bundle need not agree on.
# run_ts_ns is the wall clock when the record was produced.
_NOT_REPRODUCIBLE_FIELDS = frozenset({"run_ts_ns"})
_RECORD_KINDS = (
    ("lrvxrun_signals", "read_all_signals"),
    ("lrvxrun_order_events", "read_all_order_events"),
    ("lrvxrun_fills", "read_all_fills"),
)
_COMPARED_FILLS = "fills"
_STRATEGY_DIR = "strategy"
_CONFIG_DIR = "config"
_TAPE_DIR = "tape"


def _lrvx_version() -> str:
    """Best-effort lrvx version. Falls back to 'unknown' if the
    binding does not expose one — bundles still pin a SHA via
    package_dir hashing as a backup integrity gate."""
    try:
        import lrvx
        return getattr(lrvx, "__version__", "unknown")
    except Exception:
        return "unknown"


def _sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _sha256_dir(p: Path) -> str:
    """Stable SHA over directory: sort entries, hash (relpath, content)
    pairs in order. Same input tree always produces the same hash."""
    h = hashlib.sha256()
    base = p.resolve()
    for f in sorted(base.rglob("*")):
        if not f.is_file():
            continue
        rel = f.relative_to(base).as_posix().encode("utf-8")
        h.update(rel)
        h.update(b"\0")
        h.update(_sha256_file(f).encode("ascii"))
        h.update(b"\n")
    return h.hexdigest()


def _load_strategy_module(path: Path):
    spec = importlib.util.spec_from_file_location("lrvx_bundle_strategy", path)
    if spec is None or spec.loader is None:
        raise ImportError(f"could not load strategy module at {path}")
    mod = importlib.util.module_from_spec(spec)
    sys.modules["lrvx_bundle_strategy"] = mod
    spec.loader.exec_module(mod)
    return mod


def _find_strategy_class(mod) -> type:
    import lrvx

    candidates = [
        v for v in vars(mod).values()
        if isinstance(v, type)
        and issubclass(v, lrvx.Strategy)
        and v is not lrvx.Strategy
    ]
    if not candidates:
        raise ValueError(
            f"no lrvx.Strategy subclass found in {mod.__file__}"
        )
    if len(candidates) > 1:
        raise ValueError(
            f"multiple lrvx.Strategy subclasses in {mod.__file__}: "
            f"{[c.__name__ for c in candidates]}; pack only supports one"
        )
    return candidates[0]


# ── Run helper: drive a strategy through a tape with a simulator ──


def _trigger_payload(order_type: str, price: float, trigger: float,
                     trailing_offset: float, trailing_bps: int) -> bytes:
    """The trigger of a conditional order, as the payload of its submit
    signal. The order event record has one price field, which holds the
    order's limit price (0 for a stop or take-profit that fills at market),
    as the capture listener writes it; the trigger has no field there.

    ``trigger_price_raw`` is the trigger the simulator arms, scale 1e8: the
    signal's trigger, or its price when it names none. A trailing stop's
    trigger follows the market from the distance it was placed with, so it
    carries that instead: ``trailing_offset_raw`` (scale 1e8) and
    ``trailing_bps``."""
    if order_type == "trailing_stop":
        fields = {"trailing_offset_raw": round(trailing_offset * 1e8),
                  "trailing_bps": int(trailing_bps)}
    else:
        fields = {"trigger_price_raw": round((trigger if trigger > 0.0 else price) * 1e8)}
    return json.dumps(fields, sort_keys=True, separators=(",", ":")).encode("utf-8")


# The trace's code of each order type. Codes are in recorded traces: append,
# never reorder.
_ORDER_TYPE_CODES = {
    name: code for code, name in enumerate((
        "market", "limit", "stop_market", "stop_limit", "tp_market",
        "tp_limit", "trailing_stop",
    ))
}
# OrderEventFlags of the .lrvxrun format.
_FLAG_POST_ONLY = 0x01
_FLAG_REDUCE_ONLY = 0x02
_FLAG_IOC = 0x04
# Order types whose modify moves the trigger; any other order's moves its limit.
_MODIFY_MOVES_TRIGGER = frozenset({"stop_market", "tp_market", "trailing_stop"})


def _order_flags(order: Any) -> int:
    """The flags of an order event, by the rule of the C++ capture listener
    (``traceOrderFlags``)."""
    flags = 0
    if order.post_only or order.time_in_force == "post_only":
        flags |= _FLAG_POST_ONLY
    if order.reduce_only or order.close_position:
        flags |= _FLAG_REDUCE_ONLY
    if order.time_in_force == "ioc":
        flags |= _FLAG_IOC
    return flags


def _make_strategy(strat_cls: type, sym: int) -> Any:
    try:
        return strat_cls([sym])
    except TypeError:
        return strat_cls()


def _tape_symbol(tape_path: Path, sym: int, symbol_name: str) -> int:
    """The one symbol id of the tape. It was assigned by whoever recorded the
    tape and bears no relation to ``sym``, the id registered for the run."""
    from lrvx.tape import inspect_tape

    tape_ids = list(getattr(inspect_tape(tape_path), "symbol_ids", []) or [])
    if len(tape_ids) > 1:
        raise ValueError(
            f"bundle replay: the tape holds {len(tape_ids)} symbols "
            f"({tape_ids}) but the bundle registers one ({symbol_name}). "
            f"Re-pack the bundle from a single-symbol tape: {tape_path}")
    return tape_ids[0] if tape_ids else sym


# Held while a strategy class has other methods: two runs in two threads may
# share a class that their strategy files import.
_CLASS_CHANGE = threading.RLock()


class _SessionTrace:
    """Writes the trace of a backtest session: the strategy's signals, what
    became of its orders, and the fills.

    An error here must not be raised where it happens: the runner logs what a
    callback raises and carries on. The first one is kept in ``error`` and
    nothing is written after it."""

    def __init__(self, recorder: Any, runner: Any, symbol: int,
                 record_order_flags: bool = True) -> None:
        self._rec = recorder
        self._record_order_flags = record_order_flags
        self._runner = runner
        self._symbol = symbol
        self._fills_written = 0
        # (event kind, order id) -> wall clock of the event, until the signal
        # that caused it is written. The runner hands a signal over after the
        # simulator has acted on it, so the signal takes the time of its event.
        self._unclaimed: Dict[tuple, int] = {}
        # Wall clock of each cancel-all being carried out, the innermost last.
        self._cancel_alls: List[int] = []
        self.feed_ts = 0
        self.fill_events = 0
        self.error: Optional[Exception] = None

    def _write(self, method: str, run_ts: int, **fields: Any) -> None:
        if self._rec is None or self.error is not None:
            return
        try:
            getattr(self._rec, method)(run_ts_ns=run_ts, **fields)
        except Exception as e:
            self.error = e

    @contextlib.contextmanager
    def noting_cancel_alls(self, strat_cls: type) -> Iterator[None]:
        """Note when a strategy of this class sends a cancel-all. The events do
        not tell: a strategy that answers the end of one order with a
        cancel-all gets the same ones as if the cancel-all had ended both.

        The class gets its own methods back at the end. A subclass or an
        attribute of the strategy would show in what it reads about itself."""
        def noting(send: Any) -> Any:
            def call(strategy: Any, *args: Any, **kwargs: Any) -> Any:
                self.fills()
                self._cancel_alls.append(time.time_ns())
                try:
                    return send(strategy, *args, **kwargs)
                finally:
                    self._cancel_alls.pop()
            return call

        names = ("cancel_all_orders", "emit_cancel_all")
        with _CLASS_CHANGE:
            own = {name: vars(strat_cls)[name] for name in names if name in vars(strat_cls)}
            for name in names:
                setattr(strat_cls, name, noting(getattr(strat_cls, name)))
            try:
                yield
            finally:
                for name in names:
                    if name in own:
                        setattr(strat_cls, name, own[name])
                    else:
                        delattr(strat_cls, name)

    def next_trade(self, ts_ns: int) -> None:
        self.feed_ts = ts_ns
        self._unclaimed.clear()

    def signal(self, sig: Any) -> None:
        self.fills()
        name = sig.order_type
        oid = int(sig.order_id)
        if name == "cancel_all" and self._cancel_alls:
            run_ts = self._cancel_alls[-1]
        else:
            if name in ("cancel", "modify"):
                caused = [(name.upper(), oid)]
            else:
                # The order's own signal is the last to be handed over: the
                # strategy may have answered its events while it was being sent.
                caused = [k for k in self._unclaimed if k[1] == oid]
            run_ts = min((self._unclaimed.pop(k) for k in caused
                          if k in self._unclaimed), default=time.time_ns())
        payload = b""
        if name in _CONDITIONAL_ORDER_TYPES:
            payload = _trigger_payload(name, sig.price, sig.trigger_price,
                                       sig.trailing_offset, sig.trailing_bps)
        # A cancel or a modify names its order and no symbol.
        self._write("write_signal", run_ts, feed_ts_ns=self.feed_ts,
                    signal_id=oid, name=name,
                    symbol_ids=[int(sig.symbol) or self._symbol],
                    payload=payload)

    def order_event(self, kind: Any, order: Any, price: Optional[float] = None,
                    reason: str = "") -> None:
        self.fills()
        run_ts = time.time_ns()
        # The simulator itself takes off what is left of an ioc or fok order.
        if not (kind.name == "CANCEL" and order.time_in_force in ("ioc", "fok")):
            self._unclaimed.setdefault((kind.name, int(order.id)), run_ts)
        self._write("write_order_event", run_ts, feed_ts_ns=self.feed_ts,
                    order_id=order.id, parent_signal_id=order.id,
                    symbol_id=order.symbol, event_kind=kind,
                    side=0 if order.side == "buy" else 1,
                    order_type=_ORDER_TYPE_CODES[order.order_type],
                    flags=_order_flags(order) if self._record_order_flags else 0,
                    price_raw=round((order.price if price is None else price) * 1e8),
                    qty_raw=round(order.quantity * 1e8), reason=reason)

    def fills(self, final: bool = False) -> None:
        """Write the fills made since the last call. ``session_fills`` copies
        every fill of the run, so it is read only when there is a new one."""
        from lrvx._lrvx import FillLiquidity

        if self._rec is None or not (final or self.fill_events > self._fills_written):
            return
        for f in self._runner.session_fills()[self._fills_written:]:
            self._fills_written += 1
            self._write("write_fill", time.time_ns(),
                        feed_ts_ns=int(f["timestamp_ns"]),
                        order_id=int(f["order_id"]), fill_id=self._fills_written,
                        price_raw=int(f["price_raw"]), qty_raw=int(f["quantity_raw"]),
                        symbol_id=int(f["symbol"]), side=int(f["side"]),
                        liquidity=(FillLiquidity.MAKER if f["is_maker"]
                                   else FillLiquidity.TAKER))


@contextlib.contextmanager
def _closing_trace(rec: Any) -> Iterator[None]:
    """Ends the trace ``rec``, if there is one, with the run inside the block.

    A run that raises closes it as well: left open, it would write its files
    whenever it is freed, and the caller has removed their directory by then.
    What the run raised is what comes out, even if closing fails too."""
    try:
        yield
    except BaseException:
        if rec is not None:
            with contextlib.suppress(Exception):
                rec.close()
        raise
    if rec is not None:
        rec.set_run_ended_ns(time.time_ns())
        rec.close()


def _run_in_backtest_session(
    strategy_path: Path,
    tape_path: Path,
    *,
    symbol_name: str = "BTCUSDT",
    exchange: str = "bundle",
    tick_size: Optional[float] = 0.01,
    slippage_model: str = "none",
    slippage_params: Optional[Dict[str, float]] = None,
    lrvxrun_out: Optional[Path] = None,
    record_order_flags: bool = True,
) -> Dict[str, Any]:
    """Run the strategy at ``strategy_path`` over the trades in ``tape_path``
    in a ``BacktestRunner`` session and return the summary ``pack`` records and
    ``validate`` compares: its fills are the fills of a backtest over the same
    trades. ``lrvxrun_out`` is where the run's trace goes.

    ``tick_size`` is declared on the symbol, so order prices off it are
    refused; ``None`` declares no tick and leaves prices unchecked.

    ``record_order_flags`` writes the flags of an order into its order events;
    False writes 0, as pack did before the manifest had
    ``order_flags_recorded``."""
    import lrvx
    from lrvx._lrvx import OrderEventKind, TraceRecorder
    from lrvx.tape import replay_tape

    strat_cls = _find_strategy_class(_load_strategy_module(strategy_path))
    registry = lrvx.SymbolRegistry()
    sym = int(registry.add_symbol(exchange, symbol_name, tick_size=tick_size))
    params = slippage_params or {}
    # The bundle has no fee setting, and nothing it records depends on one.
    runner = lrvx.BacktestRunner(
        registry, 0.0,
        slippage_model=slippage_model,
        slippage_ticks=int(params.get("ticks", 0)),
        slippage_tick_size=float(params.get("tick_size", 0.0)),
        slippage_bps=float(params.get("bps", 0.0)),
        slippage_impact_coeff=float(params.get("impact_coeff", 0.0)),
    )
    tape_sym = _tape_symbol(tape_path, sym, symbol_name)

    rec = None
    if lrvxrun_out is not None:
        rec = TraceRecorder(
            path=str(lrvxrun_out),
            strategy_id=strategy_path.stem,
            strategy_hash=_sha256_file(strategy_path)[:16],
            run_started_ns=time.time_ns(),
        )
    trace = _SessionTrace(rec, runner, sym, record_order_flags)
    counts = {"cancel_count": 0, "modify_count": 0, "reject_count": 0}

    class Listener(lrvx.ExecutionListener):
        def on_submitted(self, order: Any) -> None:
            trace.order_event(OrderEventKind.SUBMIT, order)

        def on_partially_filled(self, order: Any, fill_qty: float) -> None:
            trace.fill_events += 1

        def on_filled(self, order: Any) -> None:
            trace.fill_events += 1

        def on_canceled(self, order: Any) -> None:
            counts["cancel_count"] += 1
            trace.order_event(OrderEventKind.CANCEL, order)

        def on_expired(self, order: Any) -> None:
            trace.order_event(OrderEventKind.EXPIRE, order)

        def on_rejected(self, order: Any, reason: str) -> None:
            counts["reject_count"] += 1
            trace.order_event(OrderEventKind.REJECT, order, reason=reason)

        def on_replaced(self, old: Any, new: Any) -> None:
            counts["modify_count"] += 1
            trace.order_event(
                OrderEventKind.MODIFY, new,
                price=(new.trigger_price if new.order_type in _MODIFY_MOVES_TRIGGER
                       else new.price))

    trade_count = 0

    def on_trade(ts_ns: int, sym_id: int, price: float, qty: float, side: int) -> None:
        nonlocal trade_count
        if int(sym_id) != tape_sym:
            return
        trace.next_trade(int(ts_ns))
        runner.session_trade(sym, float(price), float(qty), side == 0, int(ts_ns))
        trace.fills()
        trade_count += 1

    listener = Listener()
    with _closing_trace(rec):
        with trace.noting_cancel_alls(strat_cls):
            runner.set_strategy(_make_strategy(strat_cls, sym))
            runner.add_execution_listener(listener)
            runner.begin_session(trace.signal)
            replay_tape(tape_path, on_trade=on_trade)
            runner.end_session()
        trace.fills(final=True)
        if trace.error is not None:
            raise RuntimeError(
                f"bundle trace {lrvxrun_out}: a record could not be written: "
                f"{type(trace.error).__name__}: {trace.error}") from trace.error

    fills = [
        {
            "symbol": int(f["symbol"]),
            "side": str(f["side"]),
            "price": float(f["price"]),
            "quantity": float(f["quantity"]),
        }
        for f in runner.session_fills_list()
    ]
    return {
        **counts,
        "trade_count": trade_count,
        "fill_count": len(fills),
        "fills": fills,
        "total_filled_quantity": sum(f["quantity"] for f in fills),
    }


def _run_strategy_against_tape(
    strategy_path: Path,
    tape_path: Path,
    *,
    symbol_name: str = "BTCUSDT",
    exchange: str = "bundle",
    tick_size: Optional[float] = 0.01,
    slippage_model: str = "none",
    slippage_params: Optional[Dict[str, float]] = None,
    lrvxrun_out: Optional[Path] = None,
    route_cancels_and_modifies: bool = True,
    record_triggers: bool = True,
) -> Dict[str, Any]:
    """Replay a bundle packed before its manifest had ``backtest_session``.

    The strategy at ``strategy_path`` runs on a ``Runner`` beside a separate
    SimulatedExecutor, and hears nothing back from it: its position is always
    0, ``on_fill`` and ``on_order_update`` never come, and an order's
    time-in-force and reduce-only flag are lost. That is not a backtest, but
    it is what such a bundle recorded, so it has to stay as it is.

    ``tick_size`` is declared on the symbol, so order prices off it are
    refused; ``None`` declares no tick and leaves prices unchecked, as a
    symbol registered without one is.

    ``route_cancels_and_modifies`` sends the strategy's cancel, cancel-all
    and modify signals to the simulator, traces them and counts them in the
    returned dict. False drops them, as pack did before the bundle's manifest
    had ``cancels_and_modifies_routed``, so such a bundle replays as it was
    packed.

    ``record_triggers`` writes the trigger of a conditional order into the
    payload of its submit signal; False leaves it out, as pack did before the
    manifest had ``conditional_triggers_recorded``."""
    import lrvx

    mod = _load_strategy_module(strategy_path)
    StratCls = _find_strategy_class(mod)

    registry = lrvx.SymbolRegistry()
    sym = registry.add_symbol(exchange, symbol_name, tick_size=tick_size)

    sim = lrvx.SimulatedExecutor()
    sim.set_symbol_registry(registry)
    sim.set_default_slippage(
        model=slippage_model,
        ticks=int((slippage_params or {}).get("ticks", 0)),
        tick_size=float((slippage_params or {}).get("tick_size", 0.0)),
        bps=float((slippage_params or {}).get("bps", 0.0)),
        impact_coeff=float((slippage_params or {}).get("impact_coeff", 0.0)),
    )

    next_id = [1]
    # The timestamp of the tape event being replayed: the feed_ts_ns of every
    # record the trace takes while that event is handled.
    feed_ts = [0]

    # Optional .lrvxrun capture. When `lrvxrun_out` is set we mirror
    # every signal / order / fill into a TraceRecorder so the bundle
    # can ship the per-run trace alongside the legacy JSON summary.
    from lrvx._lrvx import FillLiquidity, OrderEventKind, TraceRecorder

    rec: Any = None
    trace_errors: List[Exception] = []
    if lrvxrun_out is not None:
        rec = TraceRecorder(
            path=str(lrvxrun_out),
            strategy_id=strategy_path.stem,
            strategy_hash=_sha256_file(strategy_path)[:16],
            run_started_ns=time.time_ns(),
        )

    # Signal.order_type and SimulatedExecutor.submit_order now spell the
    # order types the same way, so this is the accepted-signal filter
    # rather than a translation table. The index is also the
    # bundle-local trace code (0=market, 1=limit predate the conditional
    # types; the rest extend that convention in enum order), so the
    # order is frozen: appending is safe, reordering is not.
    _EXEC_ORDER_TYPES = (
        "market",
        "limit",
        "stop_market",
        "stop_limit",
        "tp_market",
        "tp_limit",
        "trailing_stop",
    )
    _TRACE_ORDER_TYPE = {
        name: code for code, name in enumerate(_EXEC_ORDER_TYPES)
    }
    # order id -> (side, order type, price, quantity) as last sent, for every
    # order this run placed: what a cancel or modify record names.
    sent: Dict[int, tuple] = {}
    actions = {"cancel_count": 0, "modify_count": 0}

    def write_action(sig_name: str, signal_id: int,
                     events: List[tuple]) -> None:
        """A cancel, cancel-all or modify signal and the order event of each
        order it acted on, written like the run's submits."""
        if rec is None or trace_errors:
            return
        try:
            ts = time.time_ns()
            rec.write_signal(
                run_ts_ns=ts, feed_ts_ns=feed_ts[0], signal_id=signal_id,
                name=sig_name, symbol_ids=[int(sym)],
            )
            for kind, oid, (side, order_type, price, qty) in events:
                rec.write_order_event(
                    run_ts_ns=ts, feed_ts_ns=feed_ts[0], order_id=oid,
                    parent_signal_id=oid, symbol_id=int(sym),
                    event_kind=kind,
                    side=0 if side == "buy" else 1,
                    order_type=_TRACE_ORDER_TYPE[order_type],
                    price_raw=int(price * 1e8), qty_raw=int(qty * 1e8),
                )
        except Exception as e:
            trace_errors.append(e)

    def on_cancel_or_modify(sig: Any, order_type: str) -> None:
        # Routed as BacktestRunner routes them to its simulator. An order
        # counts as cancelled, and gets a CANCEL record, when the simulator
        # still held it; as modified, with a MODIFY record, when the
        # simulator took the replacement.
        oid = int(getattr(sig, "order_id", 0) or 0)
        if order_type == "cancel":
            live = oid in sent and sim.order_is_live(oid)
            sim.cancel_order(oid)
            done = [(OrderEventKind.CANCEL, oid, sent[oid])] if live else []
            actions["cancel_count"] += len(done)
        elif order_type == "cancel_all":
            live = [o for o in sent if sim.order_is_live(o)]
            sim.cancel_all(int(sym))
            done = [(OrderEventKind.CANCEL, o, sent[o]) for o in live]
            actions["cancel_count"] += len(done)
        else:
            new_price = float(getattr(sig, "new_price", 0.0) or 0.0)
            new_qty = float(getattr(sig, "new_quantity", 0.0) or 0.0)
            taken = sim.modify_order(oid, new_price, new_qty, int(sym)) == "accepted"
            done = []
            if taken and oid in sent:
                side, kind = sent[oid][0], sent[oid][1]
                sent[oid] = (side, kind, new_price, new_qty)
                done = [(OrderEventKind.MODIFY, oid, sent[oid])]
            actions["modify_count"] += len(done)
        write_action(order_type, oid, done)

    def on_signal(sig: Any) -> None:
        order_type = (getattr(sig, "order_type", "") or "").lower()
        if order_type in _CANCEL_MODIFY_SIGNALS and route_cancels_and_modifies:
            on_cancel_or_modify(sig, order_type)
            return
        if order_type not in _TRACE_ORDER_TYPE:
            return
        side = (getattr(sig, "side", "") or "").lower()
        oid = int(getattr(sig, "order_id", 0) or 0)
        if oid == 0:
            oid = next_id[0]
            next_id[0] += 1
        price = float(getattr(sig, "price", 0.0))
        qty = float(getattr(sig, "quantity", 0.0))
        trigger = float(getattr(sig, "trigger_price", 0.0) or 0.0)
        trailing_offset = float(getattr(sig, "trailing_offset", 0.0) or 0.0)
        trailing_bps = int(getattr(sig, "trailing_bps", 0) or 0)
        sim.submit_order(
            oid, side, price, qty,
            type=order_type, symbol=int(sym),
            trigger=trigger,
            trailing_offset=trailing_offset,
            trailing_bps=trailing_bps,
        )
        sent[oid] = (side, order_type, price, qty)
        if rec is not None and not trace_errors:
            # The runner logs what a signal callback raises and carries on,
            # so a failed write is kept here and raised once the run is over.
            try:
                ts = time.time_ns()
                payload = b""
                if record_triggers and order_type in _CONDITIONAL_ORDER_TYPES:
                    payload = _trigger_payload(order_type, price, trigger,
                                               trailing_offset, trailing_bps)
                rec.write_signal(
                    run_ts_ns=ts, feed_ts_ns=feed_ts[0], signal_id=oid, name=order_type,
                    symbol_ids=[int(sym)], payload=payload,
                )
                rec.write_order_event(
                    run_ts_ns=ts, feed_ts_ns=feed_ts[0], order_id=oid, parent_signal_id=oid,
                    symbol_id=int(sym),
                    event_kind=OrderEventKind.SUBMIT,
                    side=0 if side == "buy" else 1,
                    order_type=_TRACE_ORDER_TYPE[order_type],
                    price_raw=int(price * 1e8), qty_raw=int(qty * 1e8),
                )
            except Exception as e:
                trace_errors.append(e)

    from lrvx.tape import replay_tape

    delivered = [0]
    fills_traced = [0]

    def trace_new_fills() -> None:
        """Write the fills the simulator has made since the last call.

        A fill is traced when it happens, so its run_ts_ns is the wall clock
        of that moment and orders with the run's other records; feed_ts_ns
        is the simulator's own time of the fill, which is the tape event it
        filled on; and fill_id numbers the run's fills 1, 2, 3, ... Every
        fill used to be written after the run with one shared run_ts_ns, no
        feed_ts_ns, and its order's id as its fill id, so the two fills of
        one order had the same id."""
        if rec is None or int(sim.fill_count) == fills_traced[0]:
            return
        fills = sim.fills_list()
        for f in fills[fills_traced[0]:]:
            fills_traced[0] += 1
            rec.write_fill(
                run_ts_ns=time.time_ns(),
                feed_ts_ns=int(f.get("timestamp_ns", 0) or 0) or feed_ts[0],
                order_id=int(f.get("order_id", 0) or 0),
                fill_id=fills_traced[0],
                price_raw=int(float(f["price"]) * 1e8),
                qty_raw=int(float(f["quantity"]) * 1e8),
                symbol_id=int(f["symbol"]),
                side=0 if str(f["side"]).lower() == "buy" else 1,
                liquidity=FillLiquidity.TAKER,
            )

    def on_trade(ts_ns, sym_id, price, qty, side):
        if int(sym_id) != tape_sym:
            return
        feed_ts[0] = int(ts_ns)
        sim.advance_clock(int(ts_ns))
        sim.on_trade_qty(int(sym), float(price), float(qty), side == 0)
        trace_new_fills()
        runner.on_trade(int(sym), float(price), float(qty), side == 0, int(ts_ns))
        trace_new_fills()
        delivered[0] += 1

    with _closing_trace(rec):
        runner = lrvx.Runner(registry, on_signal=on_signal)
        runner.add_strategy(_make_strategy(StratCls, int(sym)))
        runner.start()
        tape_sym = _tape_symbol(tape_path, int(sym), symbol_name)
        replay_tape(tape_path, on_trade=on_trade)
        runner.stop()
        if trace_errors:
            raise RuntimeError(
                f"bundle trace {lrvxrun_out}: a signal or order event could "
                f"not be written: {type(trace_errors[0]).__name__}: "
                f"{trace_errors[0]}") from trace_errors[0]
        trace_new_fills()

    n = delivered[0]
    fills = sim.fills_list()
    total_qty = sum(float(f["quantity"]) for f in fills)

    # The JSON summary identifies a fill by (symbol, side, price,
    # quantity), as it always has; order and fill ids are compared in the
    # trace of a bundle whose manifest has lrvxrun_records_comparable.
    # The cancel and modify counts are only in the summary of a run that
    # routed them: a bundle packed before has neither key.
    summary = actions if route_cancels_and_modifies else {}
    return {
        **summary,
        "trade_count": int(n),
        "fill_count": len(fills),
        "fills": [
            {
                "symbol": int(f["symbol"]),
                "side": str(f["side"]),
                "price": float(f["price"]),
                "quantity": float(f["quantity"]),
            }
            for f in fills
        ],
        "total_filled_quantity": total_qty,
    }


# ── Pack ───────────────────────────────────────────────────────────


def pack_bundle(
    *,
    strategy: Path,
    tape: Path,
    output: Path,
    config: Optional[Dict[str, Any]] = None,
    symbol_name: str = "BTCUSDT",
    exchange: str = "bundle",
    tick_size: Optional[float] = None,
) -> Path:
    """Build a bundle from a strategy file and a tape directory.
    Writes a tar (or tar.zst if zstandard is available) at ``output``.
    Returns the output path.

    ``tick_size`` is the symbol's tick, if the run declares one: order
    prices off it are refused, at pack and at every replay. ``None`` (the
    default) declares none, so prices are not checked against a tick --
    the same as running the strategy on a symbol registered without one.
    The tick is taken from this argument only; nothing is read from the
    tape. The manifest records ``tick_size_declared`` so replay does the
    same."""
    if (config or {}).get("slippage_model") == "volume_impact":
        # The model moves a price by the order's share of the touch quantity,
        # and a bundle replays trades only: with no order book it would never
        # move one, while the manifest named it. A bundle packed with it
        # before this check still replays, since replay does not come here.
        raise ValueError(
            "slippage_model 'volume_impact' cannot be packed: a bundle replays "
            "trades only and has no order book, so the model never moves a price")
    strategy = Path(strategy).expanduser().resolve()
    tape = Path(tape).expanduser().resolve()
    output = Path(output).expanduser().resolve()

    if not strategy.is_file():
        raise FileNotFoundError(f"strategy file not found: {strategy}")
    if not tape.is_dir():
        raise FileNotFoundError(f"tape directory not found: {tape}")

    trace_tmp = Path(tempfile.mkdtemp(prefix="lrvx-bundle-lrvxrun-"))
    try:
        _write_bundle(
            strategy, tape, output,
            config=config,
            symbol_name=symbol_name,
            exchange=exchange,
            tick_size=tick_size,
            lrvxrun_dir=trace_tmp / "expected.lrvxrun",
        )
    finally:
        shutil.rmtree(trace_tmp, ignore_errors=True)
    return output


def _write_bundle(
    strategy: Path,
    tape: Path,
    output: Path,
    *,
    config: Optional[Dict[str, Any]],
    symbol_name: str,
    exchange: str,
    tick_size: Optional[float],
    lrvxrun_dir: Path,
) -> None:
    """Run the strategy, with its expected trace in ``lrvxrun_dir``, and
    write the archive. See :func:`pack_bundle`."""
    cfg = dict(config or {})
    slippage_model = str(cfg.get("slippage_model", "none"))
    slippage_params = dict(cfg.get("slippage_params", {}))

    expected = _run_in_backtest_session(
        strategy, tape,
        symbol_name=symbol_name,
        exchange=exchange,
        tick_size=tick_size,
        slippage_model=slippage_model,
        slippage_params=slippage_params,
        lrvxrun_out=lrvxrun_dir,
    )

    manifest = {
        "bundle_format_version": BUNDLE_FORMAT_VERSION,
        "lrvx_version": _lrvx_version(),
        "created_at_ns": time.time_ns(),
        "strategy_filename": strategy.name,
        "strategy_sha256": _sha256_file(strategy),
        "tape_sha256": _sha256_dir(tape),
        "symbol_name": symbol_name,
        "exchange": exchange,
        # 0.01 is the registry's default tick, recorded so a reader that
        # predates tick_size_declared still finds a number.
        "tick_size": 0.01 if tick_size is None else tick_size,
        "tick_size_declared": tick_size is not None,
        # The expected trace holds this run's signals and order events. A
        # bundle without the key was packed when they could be missing
        # (see _trace_holds_signals).
        _SIGNALS_RECORDED_KEY: True,
        # Every field of its records but the wall clock is the same at each
        # replay, so validate compares them one by one. A bundle without the
        # key is compared on its record counts.
        _RECORDS_COMPARABLE_KEY: True,
        _CANCELS_MODIFIES_KEY: True,
        _TRIGGERS_RECORDED_KEY: True,
        _BACKTEST_SESSION_KEY: True,
        _ORDER_FLAGS_KEY: True,
        "slippage_model": slippage_model,
        "slippage_params": slippage_params,
    }

    output.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(output, "w") as tf:
        # manifest
        m_bytes = json.dumps(manifest, indent=2, sort_keys=True).encode("utf-8")
        info = tarfile.TarInfo(_MANIFEST_NAME)
        info.size = len(m_bytes)
        tf.addfile(info, io.BytesIO(m_bytes))

        # strategy
        tf.add(str(strategy), arcname=f"{_STRATEGY_DIR}/{strategy.name}")

        # config
        c_bytes = json.dumps(cfg, indent=2, sort_keys=True).encode("utf-8")
        info = tarfile.TarInfo(f"{_CONFIG_DIR}/params.json")
        info.size = len(c_bytes)
        tf.addfile(info, io.BytesIO(c_bytes))

        # tape (as a directory tree)
        tf.add(str(tape), arcname=_TAPE_DIR)

        # expected output (legacy JSON summary, kept for back-compat)
        e_bytes = json.dumps(expected, indent=2, sort_keys=True).encode("utf-8")
        info = tarfile.TarInfo(_EXPECTED_OUTPUT_NAME)
        info.size = len(e_bytes)
        tf.addfile(info, io.BytesIO(e_bytes))

        # expected output (.lrvxrun directory). Older bundles produced
        # before the .lrvxrun ride-along landed have no `.lrvxrun/`
        # entry; `replay_bundle` falls back to JSON-only diff for those.
        if lrvxrun_dir.is_dir():
            tf.add(str(lrvxrun_dir), arcname=_EXPECTED_LRVXRUN_DIR)


# ── Replay / validate ──────────────────────────────────────────────


class BundleSecurityError(Exception):
    """Raised when a bundle's tar archive contains a member that would
    write outside the extraction directory, or when replaying it would
    run code the caller has not acknowledged as trusted."""


@dataclass
class BundleResult:
    actual: Dict[str, Any]
    expected: Dict[str, Any]
    manifest: Dict[str, Any]
    bundle_path: str
    matches: bool = False
    diff: List[str] = field(default_factory=list)


def _extract(bundle_path: Path) -> Path:
    """Extract `bundle_path` into a fresh temp directory and return it.
    The directory is removed again when the extraction fails.

    A bundle is, by design, something you hand to someone else to
    reproduce a result -- the whole feature only makes sense for
    tarballs from people you have not audited. Two things need
    guarding against on that path:

    * Path traversal (`../etc/passwd`, an absolute member path, a
      symlink whose target resolves outside the tree). `tarfile`
      picked up a "data" extraction filter under PEP 706 that refuses
      these, but it only rejects by default starting with Python
      3.14; bundles are documented to support 3.10+, and CI runs
      those older interpreters, where `extractall()` without a filter
      still follows `../` members. Checking every member's resolved
      destination against the extraction root here does not depend on
      which interpreter this happens to run under.
    * Arbitrary code execution: `replay_bundle`/`validate_bundle` load
      and run `strategy/strategy.py` from whatever was inside the
      tarball (see the warning where that happens). Nothing about
      *extraction* can fix that -- the strategy module has to run for
      the bundle to do its job -- so that risk is called out loudly at
      the point it actually executes, not here.
    """
    tmp = Path(tempfile.mkdtemp(prefix="lrvx-bundle-"))
    try:
        _extract_into(bundle_path, tmp)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return tmp


def _extract_into(bundle_path: Path, tmp: Path) -> None:
    """Extract `bundle_path` into `tmp`, after the checks that
    :func:`_extract` describes."""
    tmp_resolved = tmp.resolve()
    with tarfile.open(bundle_path, "r") as tf:
        for member in tf.getmembers():
            dest = (tmp / member.name).resolve()
            try:
                dest.relative_to(tmp_resolved)
            except ValueError:
                raise BundleSecurityError(
                    f"refusing to extract {bundle_path}: member "
                    f"{member.name!r} would land outside the bundle root"
                ) from None
            if member.issym() or member.islnk():
                link_dest = ((tmp / member.name).parent / member.linkname).resolve()
                try:
                    link_dest.relative_to(tmp_resolved)
                except ValueError:
                    raise BundleSecurityError(
                        f"refusing to extract {bundle_path}: link "
                        f"{member.name!r} points outside the bundle root"
                    ) from None
        if hasattr(tarfile, "data_filter"):
            # Python's own "data" filter: also strips device/FIFO
            # members, high-bit permission modes, and the like. Belt
            # and suspenders with the manual check above, which is the
            # part that still applies on interpreters without this.
            tf.extractall(tmp, filter="data")
        else:
            tf.extractall(tmp)


def _trace_counts(trace: Path) -> Dict[str, int]:
    """Signal, order-event and fill counts of a `.lrvxrun` directory.
    Raises whatever the reader raises on a trace it cannot read."""
    from lrvx._lrvx import TraceReader

    reader = TraceReader(str(trace))
    return {
        "lrvxrun_signal_count": len(reader.read_all_signals()),
        "lrvxrun_order_count": len(reader.read_all_order_events()),
        "lrvxrun_fill_count": len(reader.read_all_fills()),
    }


def _trace_records(trace: Path) -> Dict[str, List[Dict[str, Any]]]:
    """Every signal, order-event and fill record of a `.lrvxrun`
    directory, without the fields that differ between replays."""
    from lrvx._lrvx import TraceReader

    reader = TraceReader(str(trace))
    return {
        key: [{k: v for k, v in rec.items() if k not in _NOT_REPRODUCIBLE_FIELDS}
              for rec in getattr(reader, read)()]
        for key, read in _RECORD_KINDS
    }


def _trace_holds_signals(manifest: Dict[str, Any],
                         expected_counts: Dict[str, int]) -> bool:
    """Whether a bundle's expected trace can be compared on its signals
    and order events.

    A manifest with ``lrvxrun_signals_recorded`` says so. One without the
    key was packed when a signal whose id did not fit 32 bits was dropped
    from the trace together with its order event, and the runner's order
    ids do not fit: such a trace has neither. A trace from that time that
    does hold a signal or an order event recorded them all, because the
    ids of one run are all in the same range."""
    if _SIGNALS_RECORDED_KEY in manifest:
        return bool(manifest[_SIGNALS_RECORDED_KEY])
    return (expected_counts["lrvxrun_signal_count"] > 0
            or expected_counts["lrvxrun_order_count"] > 0)


def _manifest_tick(manifest: Dict[str, Any]) -> Optional[float]:
    """The tick a bundle's replay declares, or None for no tick.

    A manifest with ``tick_size_declared`` says it outright. One without
    the key was packed before the flag existed, when pack always declared
    its tick (0.01 unless given): it keeps declaring ``tick_size`` (0.01
    when absent), so an old bundle replays exactly as it always has."""
    if "tick_size_declared" in manifest:
        if not manifest["tick_size_declared"]:
            return None
        return float(manifest.get("tick_size", 0.01))
    return float(manifest.get("tick_size", 0.01))


def _diff_records(key: str, actual: List[Dict[str, Any]],
                  expected: List[Dict[str, Any]]) -> List[str]:
    """One line per record that differs, naming its index and fields."""
    diffs: List[str] = []
    for i in range(max(len(actual), len(expected))):
        if i >= len(actual) or i >= len(expected):
            side = "actual" if i >= len(actual) else "expected"
            other = expected[i] if i < len(expected) else actual[i]
            diffs.append(f"{key}[{i}]: missing from {side}; the other has {other!r}")
            continue
        a, e = actual[i], expected[i]
        fields = [f for f in sorted(set(a) | set(e)) if a.get(f, "<missing>") != e.get(f, "<missing>")]
        if fields:
            diffs.append(f"{key}[{i}]: " + ", ".join(
                f"{f} actual={a.get(f, '<missing>')!r} expected={e.get(f, '<missing>')!r}"
                for f in fields))
    return diffs


def _diff_dicts(actual: Dict[str, Any], expected: Dict[str, Any]) -> List[str]:
    diffs: List[str] = []
    keys = sorted(set(actual.keys()) | set(expected.keys()))
    record_keys = {key for key, _ in _RECORD_KINDS}
    for k in keys:
        a = actual.get(k, "<missing>")
        e = expected.get(k, "<missing>")
        if a == e:
            continue
        if k in record_keys and isinstance(a, list) and isinstance(e, list):
            diffs.extend(_diff_records(k, a, e))
        else:
            diffs.append(f"{k}: actual={a!r} expected={e!r}")
    return diffs


def _read_member(work: Path, name: str, bundle_path: Path) -> Dict[str, Any]:
    """A JSON object of an extracted bundle. The errors name the bundle, not
    the temporary directory it was extracted into."""
    try:
        data = json.loads((work / name).read_text(encoding="utf-8"))
    except FileNotFoundError:
        raise FileNotFoundError(f"not a bundle, it has no {name}: {bundle_path}") from None
    except ValueError as exc:
        raise ValueError(f"{name} of the bundle is not valid JSON ({exc}): {bundle_path}") from exc
    if not isinstance(data, dict):
        raise ValueError(f"{name} of the bundle is not a JSON object: {bundle_path}")
    return data


def replay_bundle(bundle_path: Path) -> BundleResult:
    """Extract a bundle, replay the strategy against the bundled tape
    with the bundled config, and return the actual output alongside
    the expected output. Does not compare; use :func:`validate_bundle`
    for the assertion.

    **This runs the strategy code shipped inside the bundle.** A
    bundle is a tarball someone else can hand you -- that is the
    entire point of the format -- and replaying one calls
    ``exec_module`` on ``strategy/strategy.py`` from it exactly the
    way ``python -c "import untrusted_module"`` would. Only call this
    (directly or via :func:`validate_bundle`, or ``lrvx bundle
    validate`` / ``lrvx bundle replay`` on the CLI) on bundles from a
    source you trust, the same way you would before running any other
    downloaded code. Nothing in the bundle format authenticates who
    produced it.
    """
    bundle_path = Path(bundle_path).expanduser().resolve()
    if not bundle_path.is_file():
        raise FileNotFoundError(f"bundle not found: {bundle_path}")

    work = _extract(bundle_path)
    try:
        manifest = _read_member(work, _MANIFEST_NAME, bundle_path)
        if manifest.get("bundle_format_version") != BUNDLE_FORMAT_VERSION:
            raise ValueError(
                f"bundle format {manifest.get('bundle_format_version')!r} "
                f"is not supported by this build (expected "
                f"{BUNDLE_FORMAT_VERSION})"
            )
        expected = _read_member(work, _EXPECTED_OUTPUT_NAME, bundle_path)
        strat_name = str(manifest.get("strategy_filename", ""))
        strat_path = work / _STRATEGY_DIR / strat_name
        tape_path = work / _TAPE_DIR
        if not strat_path.is_file():
            raise FileNotFoundError(f"the bundle has no strategy file: {bundle_path}")
        if not tape_path.is_dir():
            raise FileNotFoundError(f"the bundle has no tape: {bundle_path}")

        msg = (
            f"replay_bundle({bundle_path}) is about to execute "
            "strategy/strategy.py from inside this bundle. A bundle is "
            "designed to be shared, so treat this exactly like running "
            "code you downloaded from someone else -- only replay or "
            "validate bundles from a source you trust."
        )
        log.warning(msg)
        warnings.warn(msg, BundleTrustWarning, stacklevel=2)

        # Capture a fresh `.lrvxrun` from the replay so we can diff
        # signal / order / fill counts against the bundled expected
        # trace. Older bundles have no `expected.lrvxrun/`; we still
        # produce a fresh one for the
        # actual side and the comparison degrades to "expected has
        # no .lrvxrun, skipping that diff dimension".
        actual_lrvxrun = work / "actual.lrvxrun"
        run: Dict[str, Any] = dict(
            symbol_name=manifest.get("symbol_name", "BTCUSDT"),
            exchange=manifest.get("exchange", "bundle"),
            tick_size=_manifest_tick(manifest),
            slippage_model=manifest.get("slippage_model", "none"),
            slippage_params=manifest.get("slippage_params") or {},
            lrvxrun_out=actual_lrvxrun,
        )
        if manifest.get(_BACKTEST_SESSION_KEY):
            actual = _run_in_backtest_session(
                strat_path, tape_path, **run,
                record_order_flags=bool(manifest.get(_ORDER_FLAGS_KEY)))
        else:
            actual = _run_strategy_against_tape(
                strat_path, tape_path, **run,
                route_cancels_and_modifies=bool(manifest.get(_CANCELS_MODIFIES_KEY)),
                record_triggers=bool(manifest.get(_TRIGGERS_RECORDED_KEY)),
            )

        # Integrity check: the manifest carries a hash of the strategy
        # file and of the tape directory plus the engine version the
        # bundle was built with, but until now nothing ever read them
        # back -- a bundle whose strategy.py was swapped for something
        # else after packing (with expected_output.json re-recorded to
        # match) reported `matches=True` as long as
        # bundle_format_version was untouched. Recomputing both hashes
        # from what actually got extracted and folding them into the
        # same actual/expected dicts the JSON diff already compares
        # makes a swap show up as an ordinary diff line instead of
        # passing silently.
        #
        # This is not a substitute for signing the manifest: it is
        # stored unsigned in the same archive it describes, so a
        # repacker who edits strategy.py can also recompute these
        # hashes and the lrvx_version string to match. What this does
        # catch is the common case the format is actually for --
        # accidental drift and unintentional edits -- and it makes a
        # deliberate tamper attempt do strictly more work than editing
        # one file.
        actual["strategy_sha256"] = _sha256_file(strat_path)
        expected["strategy_sha256"] = manifest.get("strategy_sha256")
        actual["tape_sha256"] = _sha256_dir(tape_path)
        expected["tape_sha256"] = manifest.get("tape_sha256")
        actual["lrvx_version"] = _lrvx_version()
        expected["lrvx_version"] = manifest.get(
            "lrvx_version", manifest.get(_LEGACY_VERSION_KEY))

        expected_lrvxrun = work / _EXPECTED_LRVXRUN_DIR
        if not expected_lrvxrun.is_dir():
            expected_lrvxrun = work / _LEGACY_EXPECTED_RUN_DIR
        if expected_lrvxrun.is_dir():
            actual["lrvxrun_present"] = actual_lrvxrun.is_dir()
            expected["lrvxrun_present"] = True
            if actual_lrvxrun.is_dir():
                # A trace that is there but cannot be read is a failed
                # comparison, never a skipped one: the side that failed
                # carries the error under lrvxrun_read_error, the other
                # side None, so the diff names it. Each message names its
                # side, so two unreadable traces still disagree.
                by_record = bool(manifest.get(_RECORDS_COMPARABLE_KEY))
                counts: Dict[str, Dict[str, int]] = {}
                records: Dict[str, Dict[str, List[Dict[str, Any]]]] = {}
                for side, out, trace in (("actual", actual, actual_lrvxrun),
                                         ("expected", expected, expected_lrvxrun)):
                    try:
                        counts[side] = _trace_counts(trace)
                        if by_record:
                            records[side] = _trace_records(trace)
                        out["lrvxrun_read_error"] = None
                    except Exception as e:
                        out["lrvxrun_read_error"] = (
                            f"{side} trace {trace.name} unreadable: "
                            f"{type(e).__name__}: {e}")
                # An expected trace packed without its signals supports a
                # fill-count comparison and no more; lrvxrun_compared says
                # which of the two this was.
                whole = ("expected" not in counts
                         or _trace_holds_signals(manifest, counts["expected"]))
                for side, out in (("actual", actual), ("expected", expected)):
                    if side not in counts:
                        continue
                    if whole:
                        out.update(counts[side])
                    else:
                        out["lrvxrun_fill_count"] = counts[side]["lrvxrun_fill_count"]
                    if side in records:
                        out.update(records[side])
                if "expected" in counts:
                    if "expected" in records:
                        compared = _COMPARED_RECORDS
                    else:
                        compared = _COMPARED_ALL if whole else _COMPARED_FILLS
                    actual["lrvxrun_compared"] = compared
                    expected["lrvxrun_compared"] = compared
        # else: this bundle predates the .lrvxrun ride-along. Leave
        # `lrvxrun_present` out of both dicts entirely rather than
        # comparing "actual has a fresh one" against "expected never
        # had one" -- that pair always disagrees, which would fail
        # every old bundle even when every other field matches.

        return BundleResult(
            actual=actual,
            expected=expected,
            manifest=manifest,
            bundle_path=str(bundle_path),
        )
    finally:
        shutil.rmtree(work, ignore_errors=True)


def validate_bundle(bundle_path: Path) -> BundleResult:
    """Replay a bundle and assert the output matches the recorded
    expected output. Sets ``matches`` and populates ``diff``.

    Executes the bundle's strategy code -- see the warning on
    :func:`replay_bundle`, which this calls directly.
    """
    res = replay_bundle(bundle_path)
    res.diff = _diff_dicts(res.actual, res.expected)
    res.matches = not res.diff
    return res


__all__ = [
    "BUNDLE_FORMAT_VERSION",
    "BundleResult",
    "BundleSecurityError",
    "BundleTrustWarning",
    "pack_bundle",
    "replay_bundle",
    "validate_bundle",
]
