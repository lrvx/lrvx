"""python/tests/test_finite_numbers.py

Every call that turns a caller's number into a price or a quantity refuses NaN
and the infinities. It names the number, and the row in a column, and leaves
everything as it was: the same call with good numbers then works as if the bad
one had not been made.

Each call under test is one Entry of the tables below. The object it is made on
is compared with an object that never saw the bad call, as the public API shows
them.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from types import SimpleNamespace
from typing import Any, Callable

import numpy as np
import pytest

import lrvx

NAN = float("nan")
INF = float("inf")
BAD = [NAN, INF, -INF]
SECOND = 1_000_000_000
MINUTE = 60 * SECOND
DAY = 24 * 60 * MINUTE
T0 = 1_700_000_000_000_000_000
LARGEST = 92233720368.54775807
SYMBOL = 1
BUY, SELL = 0, 1
BAR_COLUMNS = ("open", "high", "low", "close", "volume")


@dataclass(frozen=True, eq=False)
class Entry:
    label: str  # the test id: Class.method
    function: str  # the function as the message names it
    make: Callable[[Any], Any]  # folder -> the target, in a known state
    call: Callable[[Any, dict], Any]  # (target, numbers) -> the call under test
    good: dict  # the name in the message -> a good number or column, in order
    watch: Callable[[Any], Any]  # what the target shows; may use it up
    returns: Any = None  # the answer of the good call, when the call is a query
    book: bool = False  # bids and asks have rows of their own
    after: Any = None  # what the target shows after the good call, worked out by hand


def _plain(value):
    """Lists, tuples and numbers that compare with ==, a NaN among them."""
    if isinstance(value, np.ndarray):
        return _plain(value.tolist())
    if isinstance(value, dict):
        return {key: _plain(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [_plain(item) for item in value]
    if isinstance(value, float) and math.isnan(value):
        return "nan"
    return value


def _name(text):
    return text.replace(" ", "_")


def _folder(tmp_path, name):
    folder = tmp_path / name
    folder.mkdir()
    return folder


def _times(rows):
    return T0 + np.arange(rows, dtype=np.int64) * MINUTE


def _column(*values):
    return np.array(values, dtype=np.float64)


def _registry():
    registry = lrvx.SymbolRegistry()
    assert registry.add_symbol("test", "AAA", tick_size=0.01).id == SYMBOL
    return registry


class _Listener(lrvx.Strategy):
    """Writes down what it hears. Order ids are left out: they are not the same
    in two objects."""

    def __init__(self):
        super().__init__([SYMBOL])
        self.heard = []

    def on_start(self):
        self.heard.append(("start",))

    def on_stop(self):
        self.heard.append(("stop",))

    def on_trade(self, ctx, trade):
        self.heard.append(("trade", trade.price, trade.quantity, trade.is_buy,
                           trade.exchange_ts_ns))

    def on_bar(self, ctx, bar):
        self.heard.append(("bar", bar.open, bar.high, bar.low, bar.close, bar.volume,
                           bar.buy_volume, bar.start_time_ns, bar.end_time_ns))

    def on_book_update(self, ctx):
        self.heard.append(("book", ctx.best_bid, ctx.best_ask))

    def on_touch(self, ctx):
        self.heard.append(("touch", ctx.best_bid, ctx.best_ask))

    def on_fill(self, ctx, event):
        self.heard.append(("fill", event.side, event.status, event.fill_qty, event.fill_price,
                           ctx.position))

    def on_order_update(self, ctx, event):
        self.heard.append(("order", event.side, event.status))


# ── SimulatedExecutor ────────────────────────────────────────────────


def _simulator(folder):
    simulator = lrvx.SimulatedExecutor()
    simulator.on_best_levels(SYMBOL, 99.0, 10.0, 101.0, 10.0)
    simulator.submit_order(1, "buy", 90.0, 1.0, type="limit", symbol=SYMBOL)
    simulator.submit_order(2, "sell", 0.0, 1.0, type="stop_market", symbol=SYMBOL, trigger=80.0)
    return simulator


def _simulator_state(simulator):
    def orders():
        return [simulator.order_is_live(order) for order in (1, 2, 3, 7)]

    before = [simulator.fills_list(), orders(), simulator.iceberg_hidden_remaining_raw(7),
              simulator.bracket_state(20)]
    # Market orders show the book and the slippage, the trades the resting orders.
    simulator.submit_order(901, "buy", 0.0, 1.0, type="market", symbol=SYMBOL)
    simulator.submit_order(902, "sell", 0.0, 1.0, type="market", symbol=SYMBOL)
    simulator.on_trade(SYMBOL, 91.0, False)
    simulator.on_trade(SYMBOL, 89.0, False)
    return [before, simulator.fills_list(), orders()]


def _simulator_entry(method, good, call, function=None):
    return Entry(f"SimulatedExecutor.{method}", function or method, _simulator, call, good,
                 _simulator_state)


TOUCH = {"the bid price": 69.5, "the bid quantity": 10.0,
         "the ask price": 70.5, "the ask quantity": 10.0}


def _touch(numbers):
    return ((numbers["the bid price"], numbers["the bid quantity"]),
            (numbers["the ask price"], numbers["the ask quantity"]))


SIMULATOR = [
    _simulator_entry(
        "submit_order",
        {"price": 95.0, "quantity": 2.0, "trigger": 0.0, "trailing_offset": 0.0},
        lambda t, n: t.submit_order(3, "buy", n["price"], n["quantity"], type="limit",
                                    symbol=SYMBOL, trigger=n["trigger"],
                                    trailing_offset=n["trailing_offset"])),
    _simulator_entry("modify_order", {"new_price": 92.0, "new_quantity": 2.0},
                     lambda t, n: t.modify_order(1, n["new_price"], n["new_quantity"], SYMBOL)),
    _simulator_entry(
        "submit_bracket",
        {"entry_price": 95.0, "quantity": 1.0, "tp_price": 110.0, "stop_trigger_price": 85.0},
        lambda t, n: t.submit_bracket(20, SYMBOL, "buy", "limit", n["entry_price"], n["quantity"],
                                      "sell", "limit", n["tp_price"], "sell", "stop_market",
                                      n["stop_trigger_price"])),
    _simulator_entry("submit_iceberg",
                     {"price": 95.0, "total_quantity": 10.0, "visible_quantity": 2.0},
                     lambda t, n: t.submit_iceberg(7, "buy", n["price"], n["total_quantity"],
                                                   n["visible_quantity"], SYMBOL)),
    _simulator_entry("on_bar", {"close_price": 70.0},
                     lambda t, n: t.on_bar(SYMBOL, n["close_price"])),
    _simulator_entry("on_bar_ohlc", {"open": 100.0, "high": 100.0, "low": 70.0, "close": 70.0},
                     lambda t, n: t.on_bar_ohlc(SYMBOL, n["open"], n["high"], n["low"],
                                                n["close"])),
    _simulator_entry("on_trade", {"price": 70.0},
                     lambda t, n: t.on_trade(SYMBOL, n["price"], False)),
    _simulator_entry("on_trade_qty", {"price": 70.0, "quantity": 5.0},
                     lambda t, n: t.on_trade_qty(SYMBOL, n["price"], n["quantity"], False)),
    _simulator_entry("on_best_levels",
                     {"bid_price": 69.5, "bid_qty": 10.0, "ask_price": 70.5, "ask_qty": 10.0},
                     lambda t, n: t.on_best_levels(SYMBOL, n["bid_price"], n["bid_qty"],
                                                   n["ask_price"], n["ask_qty"])),
    _simulator_entry("on_top_of_book", TOUCH,
                     lambda t, n: t.on_top_of_book(SYMBOL, *_touch(n))),
    # Checked whatever the model is: fixed_bps reads only one of the three.
    _simulator_entry("set_default_slippage",
                     {"tick_size": 0.01, "bps": 100.0, "impact_coeff": 0.5},
                     lambda t, n: t.set_default_slippage("fixed_bps", 1, n["tick_size"], n["bps"],
                                                         n["impact_coeff"]),
                     function="SimulatedExecutor.set_default_slippage"),
    _simulator_entry("set_symbol_slippage",
                     {"tick_size": 0.01, "bps": 100.0, "impact_coeff": 0.5},
                     lambda t, n: t.set_symbol_slippage(SYMBOL, "fixed_bps", 1, n["tick_size"],
                                                        n["bps"], n["impact_coeff"]),
                     function="SimulatedExecutor.set_symbol_slippage"),
]


# ── The executor of a VenueStack ─────────────────────────────────────


def _venue(folder):
    stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0)
    executor = stack.executor()
    executor.submit_order(1, "sell", 0.0, 1.0, type="stop_market", symbol=SYMBOL, trigger=99.0)
    executor.submit_order(2, "buy", 90.0, 1.0, type="limit", symbol=SYMBOL)
    return SimpleNamespace(stack=stack, executor=executor)


def _venue_state(target):
    executor = target.executor
    before = executor.fills_list()
    executor.submit_order(901, "buy", 0.0, 1.0, type="market", symbol=SYMBOL)
    executor.on_trade(SYMBOL, 94.0, False)
    executor.on_trade(SYMBOL, 89.0, False)
    return [before, executor.fills_list(), executor.fill_count]


def _venue_entry(method, good, call):
    return Entry(f"VenueStack.executor.{method}", method, _venue, call, good, _venue_state)


VENUE = [
    _venue_entry("submit_order", {"price": 97.0, "quantity": 2.0, "trigger": 96.0},
                 lambda t, n: t.executor.submit_order(3, "sell", n["price"], n["quantity"],
                                                      type="stop_market", symbol=SYMBOL,
                                                      trigger=n["trigger"])),
    _venue_entry("on_trade", {"price": 98.5},
                 lambda t, n: t.executor.on_trade(SYMBOL, n["price"], True)),
    _venue_entry("on_trade_qty", {"price": 98.5, "quantity": 5.0},
                 lambda t, n: t.executor.on_trade_qty(SYMBOL, n["price"], n["quantity"], True)),
    _venue_entry("on_bar", {"close_price": 70.0},
                 lambda t, n: t.executor.on_bar(SYMBOL, n["close_price"])),
]


# ── Strategy and Runner ──────────────────────────────────────────────


def _live(folder, threaded=False):
    signals = []
    strategy = _Listener()
    registry = _registry()
    runner = lrvx.Runner(registry, signals.append, threaded=threaded)
    runner.add_strategy(strategy)
    runner.start()
    order = strategy.limit_buy(90.0, 1.0, SYMBOL)
    return SimpleNamespace(registry=registry, runner=runner, strategy=strategy, signals=signals,
                           order=order)


SIGNAL_FIELDS = ("symbol", "side", "order_type", "price", "quantity", "trigger_price",
                 "trailing_offset", "trailing_bps", "new_price", "new_quantity", "range_lower",
                 "range_upper", "liquidity", "time_in_force")


def _live_state(target):
    strategy = target.strategy
    state = [list(strategy.heard),
             [[getattr(signal, field) for field in SIGNAL_FIELDS] for signal in target.signals],
             strategy.position(SYMBOL), strategy.entry_price(SYMBOL), strategy.best_bid(SYMBOL),
             strategy.best_ask(SYMBOL), strategy.last_price(SYMBOL)]
    # A position is seeded once, so a seed that was refused must not count.
    try:
        target.runner.seed_position(strategy, SYMBOL, 3.0, 50.0)
        state.append([strategy.position(SYMBOL), strategy.entry_price(SYMBOL)])
    except ValueError as error:
        state.append(str(error))
    target.runner.stop()
    return state


# (case, function in the message, good numbers, call of (strategy, numbers, order id))
STRATEGY_CALLS = [
    ("market_buy", "market_buy", {"quantity": 2.0},
     lambda s, n, order: s.market_buy(n["quantity"], SYMBOL)),
    ("market_sell", "market_sell", {"quantity": 2.0},
     lambda s, n, order: s.market_sell(n["quantity"], SYMBOL)),
    ("limit_buy", "limit_buy", {"price": 95.0, "quantity": 2.0},
     lambda s, n, order: s.limit_buy(n["price"], n["quantity"], SYMBOL)),
    ("limit_sell", "limit_sell", {"price": 105.0, "quantity": 2.0},
     lambda s, n, order: s.limit_sell(n["price"], n["quantity"], SYMBOL)),
    ("limit_buy_ioc", "limit_buy", {"price": 95.0, "quantity": 2.0},
     lambda s, n, order: s.limit_buy(n["price"], n["quantity"], SYMBOL, tif="ioc")),
    ("limit_sell_ioc", "limit_sell", {"price": 105.0, "quantity": 2.0},
     lambda s, n, order: s.limit_sell(n["price"], n["quantity"], SYMBOL, tif="ioc")),
    ("stop_market", "stop_market", {"trigger": 85.0, "quantity": 2.0},
     lambda s, n, order: s.stop_market("sell", n["trigger"], n["quantity"], SYMBOL)),
    ("stop_limit", "stop_limit", {"trigger": 85.0, "limit_price": 84.0, "quantity": 2.0},
     lambda s, n, order: s.stop_limit("sell", n["trigger"], n["limit_price"], n["quantity"],
                                      SYMBOL)),
    ("take_profit_market", "take_profit_market", {"trigger": 115.0, "quantity": 2.0},
     lambda s, n, order: s.take_profit_market("sell", n["trigger"], n["quantity"], SYMBOL)),
    ("take_profit_limit", "take_profit_limit",
     {"trigger": 115.0, "limit_price": 114.0, "quantity": 2.0},
     lambda s, n, order: s.take_profit_limit("sell", n["trigger"], n["limit_price"],
                                             n["quantity"], SYMBOL)),
    ("trailing_stop", "trailing_stop", {"offset": 3.0, "quantity": 2.0},
     lambda s, n, order: s.trailing_stop("sell", n["offset"], n["quantity"], SYMBOL)),
    ("trailing_stop_percent", "trailing_stop_percent", {"quantity": 2.0},
     lambda s, n, order: s.trailing_stop_percent("sell", 100, n["quantity"], SYMBOL)),
    ("modify_order", "modify_order", {"new_price": 92.0, "new_quantity": 2.0},
     lambda s, n, order: s.modify_order(order, n["new_price"], n["new_quantity"])),
    ("emit_market_buy", "market_buy", {"quantity": 2.0},
     lambda s, n, order: s.emit_market_buy(SYMBOL, n["quantity"])),
    ("emit_market_sell", "market_sell", {"quantity": 2.0},
     lambda s, n, order: s.emit_market_sell(SYMBOL, n["quantity"])),
    ("emit_limit_buy", "limit_buy", {"price": 95.0, "quantity": 2.0},
     lambda s, n, order: s.emit_limit_buy(SYMBOL, n["price"], n["quantity"])),
    ("emit_limit_sell", "limit_sell", {"price": 105.0, "quantity": 2.0},
     lambda s, n, order: s.emit_limit_sell(SYMBOL, n["price"], n["quantity"])),
    ("emit_limit_buy_tif", "limit_buy", {"price": 95.0, "quantity": 2.0},
     lambda s, n, order: s.emit_limit_buy_tif(SYMBOL, n["price"], n["quantity"], "ioc")),
    ("emit_limit_sell_tif", "limit_sell", {"price": 105.0, "quantity": 2.0},
     lambda s, n, order: s.emit_limit_sell_tif(SYMBOL, n["price"], n["quantity"], "ioc")),
    ("emit_stop_market", "stop_market", {"trigger": 85.0, "quantity": 2.0},
     lambda s, n, order: s.emit_stop_market(SYMBOL, "sell", n["trigger"], n["quantity"])),
    ("emit_stop_limit", "stop_limit", {"trigger": 85.0, "limit_price": 84.0, "quantity": 2.0},
     lambda s, n, order: s.emit_stop_limit(SYMBOL, "sell", n["trigger"], n["limit_price"],
                                           n["quantity"])),
    ("emit_take_profit_market", "take_profit_market", {"trigger": 115.0, "quantity": 2.0},
     lambda s, n, order: s.emit_take_profit_market(SYMBOL, "sell", n["trigger"], n["quantity"])),
    ("emit_take_profit_limit", "take_profit_limit",
     {"trigger": 115.0, "limit_price": 114.0, "quantity": 2.0},
     lambda s, n, order: s.emit_take_profit_limit(SYMBOL, "sell", n["trigger"], n["limit_price"],
                                                  n["quantity"])),
    ("emit_trailing_stop", "trailing_stop", {"offset": 3.0, "quantity": 2.0},
     lambda s, n, order: s.emit_trailing_stop(SYMBOL, "sell", n["offset"], n["quantity"])),
    ("emit_trailing_stop_percent", "trailing_stop_percent", {"quantity": 2.0},
     lambda s, n, order: s.emit_trailing_stop_percent(SYMBOL, "sell", 100, n["quantity"])),
    ("emit_modify", "modify_order", {"new_price": 92.0, "new_quantity": 2.0},
     lambda s, n, order: s.emit_modify(order, n["new_price"], n["new_quantity"])),
    ("emit_provide_liquidity", "emit_provide_liquidity",
     {"price_lower": 95.0, "price_upper": 105.0, "liquidity": 2.0},
     lambda s, n, order: s.emit_provide_liquidity(SYMBOL, n["price_lower"], n["price_upper"],
                                                  n["liquidity"])),
    ("emit_withdraw_liquidity", "emit_withdraw_liquidity", {"liquidity": 2.0},
     lambda s, n, order: s.emit_withdraw_liquidity(SYMBOL, n["liquidity"])),
]

# Where a number of the call stands in the signal.
SIGNAL_FIELD = {"price": "price", "quantity": "quantity", "trigger": "trigger_price",
                "limit_price": "price", "offset": "trailing_offset", "new_price": "new_price",
                "new_quantity": "new_quantity", "price_lower": "range_lower",
                "price_upper": "range_upper", "liquidity": "liquidity"}

STRATEGY = [
    Entry(f"Strategy.{case}", function, _live,
          lambda t, n, call=call: call(t.strategy, n, t.order), good, _live_state)
    for case, function, good, call in STRATEGY_CALLS
]


def _runner_entry(method, good, call):
    return Entry(f"Runner.{method}", f"Runner.{method}", _live, call, good, _live_state)


def _traced(folder):
    path = str(folder / "run.lrvxrun")
    recorder = lrvx.TraceRecorder(path=path, strategy_id="traced", strategy_hash="sha256:test",
                                  run_started_ns=T0)
    registry = _registry()
    runner = lrvx.Runner(registry, lambda signal: None)
    runner.attach_trace_recorder(recorder)
    target = SimpleNamespace(registry=registry, runner=runner, recorder=recorder, path=path)
    _trace_order(target, {"price": 90.0, "qty": 1.0}, order=1)
    _trace_fill(target, {"price": 90.0, "qty": 1.0, "fee": 0.25}, order=1)
    return target


def _trace_order(target, numbers, order=2):
    target.runner.trace_order_event(order_id=order, parent_signal_id=1, symbol_id=SYMBOL,
                                    event_kind=0, side=BUY, order_type=1, **numbers)


def _trace_fill(target, numbers, order=2):
    target.runner.trace_fill(order_id=order, fill_id=order, symbol_id=SYMBOL, side=BUY, **numbers)


def _trace_state(target):
    target.recorder.close()
    reader = lrvx.TraceReader(target.path)
    # The time stamps come from the wall clock.
    return [[{key: value for key, value in record.items() if not key.endswith("_ts_ns")}
             for record in records]
            for records in (reader.read_all_order_events(), reader.read_all_fills())]


RUNNER = [
    _runner_entry("seed_position", {"position": 2.0, "avg_entry_price": 95.0},
                  lambda t, n: t.runner.seed_position(t.strategy, SYMBOL, n["position"],
                                                      n["avg_entry_price"])),
    _runner_entry("on_order_event", {"fill_qty": 0.5, "fill_price": 89.0},
                  lambda t, n: t.runner.on_order_event(t.order, SYMBOL, "buy", "PARTIALLY_FILLED",
                                                       fill_qty=n["fill_qty"],
                                                       fill_price=n["fill_price"], ts_ns=T0)),
    _runner_entry("on_trade", {"price": 70.0, "qty": 5.0},
                  lambda t, n: t.runner.on_trade(SYMBOL, n["price"], n["qty"], True, ts_ns=T0)),
    _runner_entry("on_book_top", TOUCH,
                  lambda t, n: t.runner.on_book_top(SYMBOL, *_touch(n), ts_ns=T0)),
    _runner_entry("on_bar",
                  {"open": 100.0, "high": 101.0, "low": 69.0, "close": 70.0, "volume": 5.0,
                   "buy_volume": 2.0},
                  lambda t, n: t.runner.on_bar(SYMBOL, **n, start_time_ns=T0,
                                               end_time_ns=T0 + MINUTE)),
    Entry("Runner.trace_order_event", "trace_order_event", _traced, _trace_order,
          {"price": 95.0, "qty": 2.0}, _trace_state),
    Entry("Runner.trace_fill", "trace_fill", _traced, _trace_fill,
          {"price": 95.0, "qty": 2.0, "fee": 0.5}, _trace_state),
]


# ── A session of BacktestRunner ──────────────────────────────────────


def _session(folder):
    strategy = _Listener()
    registry = _registry()
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0)
    runner.set_strategy(strategy)
    runner.begin_session(None)
    runner.session_book_snapshot(SYMBOL, [(99.0, 10.0)], [(101.0, 10.0)], ts_ns=T0)
    strategy.limit_buy(90.0, 1.0, SYMBOL)
    strategy.stop_market("sell", 80.0, 1.0, SYMBOL)
    return SimpleNamespace(registry=registry, runner=runner, strategy=strategy)


def _session_state(target):
    def fills():
        return [{key: value for key, value in fill.items() if key != "order_id"}
                for fill in target.runner.session_fills_list()]

    before = [list(target.strategy.heard), fills()]
    # Earlier than the call under test: a clock it has moved shows in the fills.
    target.strategy.market_buy(1.0, SYMBOL)
    target.runner.session_trade(SYMBOL, 89.0, 1.0, False, ts_ns=T0 + SECOND)
    after = [list(target.strategy.heard), fills()]
    target.runner.end_session()
    return [before, after]


SESSION_TRADE = Entry(
    "BacktestRunner.session_trade", "session_trade", _session,
    lambda t, n: t.runner.session_trade(SYMBOL, n["price"], n["qty"], False, ts_ns=T0 + 5 * SECOND),
    {"price": 70.0, "qty": 5.0}, _session_state)


# ── IndicatorGraph ───────────────────────────────────────────────────


def _graph(folder):
    graph = lrvx.IndicatorGraph()
    graph.indicator("ema", lrvx.EMA(2), source="close")
    graph.set_bars(SYMBOL, _column(100.0, 101.0, 102.0), _column(101.0, 102.0, 103.0),
                   _column(99.0, 100.0, 101.0), _column(1.0, 2.0, 3.0))
    graph.current(SYMBOL, "ema")
    return graph


def _graph_state(graph):
    return [graph.bar_count(SYMBOL), graph.close(SYMBOL), graph.high(SYMBOL), graph.low(SYMBOL),
            graph.volume(SYMBOL), graph.current(SYMBOL, "ema")]


GRAPH_STEP = Entry(
    "IndicatorGraph.step", "step", _graph,
    lambda t, n: t.step(SYMBOL, n["close"], n["high"], n["low"], n["volume"]),
    {"close": 105.0, "high": 106.0, "low": 104.0, "volume": 4.0}, _graph_state)


# ── SignalBuilder, L3Book, profiles ──────────────────────────────────


def _signals(folder):
    builder = lrvx.SignalBuilder()
    builder.buy(T0, 1.0, "A")
    return builder


def _signal_entry(method, good, call):
    return Entry(f"SignalBuilder.{method}", "SignalBuilder", _signals, call, good, len)


SIGNAL_BUILDER = [
    _signal_entry("buy", {"qty": 2.0}, lambda t, n: t.buy(T0, n["qty"], "A")),
    _signal_entry("sell", {"qty": 2.0}, lambda t, n: t.sell(T0, n["qty"], "A")),
    _signal_entry("limit_buy", {"price": 95.0, "qty": 2.0},
                  lambda t, n: t.limit_buy(T0, n["price"], n["qty"], "A")),
    _signal_entry("limit_sell", {"price": 105.0, "qty": 2.0},
                  lambda t, n: t.limit_sell(T0, n["price"], n["qty"], "A")),
]


def _orders_book(folder):
    book = lrvx.L3Book()
    book.add_order(1, 100.0, 5.0, "buy")
    book.add_order(2, 101.0, 5.0, "sell")
    return book


def _orders_book_state(book):
    return [sorted(book.export_snapshot(), key=lambda order: order["id"]), book.best_bid(),
            book.best_ask()]


L3_BOOK = [
    Entry("L3Book.add_order", "add_order", _orders_book,
          lambda t, n: t.add_order(3, n["price"], n["quantity"], "buy"),
          {"price": 100.5, "quantity": 2.0}, _orders_book_state),
    Entry("L3Book.modify_order", "modify_order", _orders_book,
          lambda t, n: t.modify_order(1, n["new_quantity"]), {"new_quantity": 7.0},
          _orders_book_state),
]


def _footprint(folder):
    profile = lrvx.FootprintBar(1.0)
    profile.add_trade(100.0, 1.0, True)
    return profile


def _volume_profile(folder):
    profile = lrvx.VolumeProfile(1.0)
    profile.add_trade(100.0, 1.0, True)
    return profile


def _market_profile(folder):
    profile = lrvx.MarketProfile(1.0, 30, T0)
    profile.add_trade(T0, 100.0, 1.0, True)
    return profile


def _profile_state(profile):
    return [profile.levels(), profile.num_levels(), profile.total_volume(), profile.total_delta()]


def _market_profile_state(profile):
    return [profile.levels(), profile.num_levels()]


PROFILE_TRADE = [
    Entry("FootprintBar.add_trade", "add_trade", _footprint,
          lambda t, n: t.add_trade(n["price"], n["quantity"], False),
          {"price": 102.0, "quantity": 2.0}, _profile_state),
    Entry("VolumeProfile.add_trade", "add_trade", _volume_profile,
          lambda t, n: t.add_trade(n["price"], n["quantity"], False),
          {"price": 102.0, "quantity": 2.0}, _profile_state),
    Entry("MarketProfile.add_trade", "add_trade", _market_profile,
          lambda t, n: t.add_trade(T0 + MINUTE, n["price"], n["quantity"], False),
          {"price": 102.0, "quantity": 2.0}, _market_profile_state),
]


# ── LiveQueuePositionEstimator ───────────────────────────────────────


def _estimator(folder):
    estimator = lrvx.LiveQueuePositionEstimator()
    estimator.on_order_placed(SYMBOL, BUY, 100.0, 1, 1.0, 5.0, T0)
    return estimator


def _estimator_state(estimator):
    return [estimator.snapshot(1), estimator.tracked_order_count()]


def _estimator_entry(method, good, call):
    return Entry(f"LiveQueuePositionEstimator.{method}", method, _estimator, call, good,
                 _estimator_state)


ESTIMATOR = [
    # The same order id again: a refused call must not forget the order either.
    _estimator_entry("on_order_placed", {"price": 99.0, "order_qty": 2.0, "level_qty_now": 3.0},
                     lambda t, n: t.on_order_placed(SYMBOL, BUY, n["price"], 1, n["order_qty"],
                                                    n["level_qty_now"], T0 + SECOND)),
    _estimator_entry("on_order_filled", {"cumulative_fill": 1.0},
                     lambda t, n: t.on_order_filled(1, n["cumulative_fill"], T0 + SECOND)),
    _estimator_entry("on_trade", {"price": 100.0, "qty": 2.0},
                     lambda t, n: t.on_trade(SYMBOL, n["price"], n["qty"], T0 + SECOND)),
    _estimator_entry("on_trade_with_flag", {"price": 100.0, "qty": 2.0},
                     lambda t, n: t.on_trade_with_flag(SYMBOL, n["price"], n["qty"], T0 + SECOND)),
    _estimator_entry("on_level_update", {"price": 100.0, "new_qty": 2.0},
                     lambda t, n: t.on_level_update(SYMBOL, BUY, n["price"], n["new_qty"],
                                                    T0 + SECOND)),
]


# ── OrderGroup, trackers ─────────────────────────────────────────────


def _order_group(folder):
    group = lrvx.OrderGroup()
    group.add_limit_leg(SYMBOL, BUY, 100.0, 2.0)
    group.record_submit(0, 11)
    return group


def _order_group_state(group):
    return [[(str(group.leg_state(leg)), group.leg_filled(leg))
             for leg in range(group.leg_count())], str(group.state())]


def _position(folder):
    tracker = lrvx.PositionTracker()
    tracker.on_fill(SYMBOL, "buy", 100.0, 2.0)
    return tracker


def _position_state(tracker):
    return [tracker.position(SYMBOL), tracker.avg_entry_price(SYMBOL), tracker.realized_pnl(SYMBOL)]


def _position_group(folder):
    tracker = lrvx.PositionGroupTracker()
    position = tracker.open_position(1, SYMBOL, "buy", 100.0, 2.0)
    group = tracker.create_group()
    tracker.assign_to_group(position, group)
    return SimpleNamespace(tracker=tracker, position=position, group=group)


def _position_group_state(target):
    tracker = target.tracker
    return [tracker.get_position(target.position), tracker.open_positions(SYMBOL),
            tracker.open_position_count(), tracker.realized_pnl(SYMBOL)]


def _position_group_entry(method, good, call, returns=None):
    return Entry(f"PositionGroupTracker.{method}", method, _position_group, call, good,
                 _position_group_state, returns)


def _orders(folder):
    tracker = lrvx.OrderTracker()
    tracker.on_submitted(1, "x1", "c1", quantity=5.0)
    return tracker


def _orders_state(tracker):
    return [tracker.get(1), tracker.total_count(), tracker.active_count()]


TRACKERS = [
    Entry("OrderGroup.add_market_leg", "add_market_leg", _order_group,
          lambda t, n: t.add_market_leg(SYMBOL, BUY, n["qty"]), {"qty": 1.5}, _order_group_state),
    Entry("OrderGroup.add_limit_leg", "add_limit_leg", _order_group,
          lambda t, n: t.add_limit_leg(SYMBOL, SELL, n["price"], n["qty"]),
          {"price": 101.0, "qty": 1.5}, _order_group_state),
    Entry("OrderGroup.record_fill", "record_fill", _order_group,
          lambda t, n: t.record_fill(0, n["cumulative_qty"]), {"cumulative_qty": 1.0},
          _order_group_state),
    Entry("PositionTracker.on_fill", "on_fill", _position,
          lambda t, n: t.on_fill(SYMBOL, "sell", n["price"], n["quantity"]),
          {"price": 110.0, "quantity": 1.0}, _position_state),
    _position_group_entry("open_position", {"price": 105.0, "quantity": 1.0},
                          lambda t, n: t.tracker.open_position(2, SYMBOL, "buy", n["price"],
                                                               n["quantity"])),
    _position_group_entry("close_position", {"exit_price": 110.0},
                          lambda t, n: t.tracker.close_position(t.position, n["exit_price"])),
    _position_group_entry("partial_close", {"quantity": 1.0, "exit_price": 110.0},
                          lambda t, n: t.tracker.partial_close(t.position, n["quantity"],
                                                               n["exit_price"])),
    _position_group_entry("group_unrealized_pnl", {"current_price": 110.0},
                          lambda t, n: t.tracker.group_unrealized_pnl(t.group, n["current_price"]),
                          returns=20.0),
    Entry("OrderTracker.on_filled", "on_filled", _orders,
          lambda t, n: t.on_filled(1, n["fill_quantity"]), {"fill_quantity": 2.0}, _orders_state),
]


# ── LiquidationEngine ────────────────────────────────────────────────


def _liquidation(folder):
    engine = lrvx.LiquidationEngine()
    engine.add_tier(0.0, 0.001)
    engine.set_liquidation_slippage_bps(100.0)
    engine.set_insurance_fund_capital(1000.0)
    engine.open_position(1, SYMBOL, 10.0, 100.0, 55.0)
    engine.open_position(2, SYMBOL, 1.0, 100.0, 5.5)
    return engine


def _liquidation_state(engine):
    """Both positions survive the mark of 95 and are closed at 80 less 1%. The
    fund pays 10 * 20.8 - 55 and 20.8 - 5.5, which leaves 831.7."""
    shown = []
    for mark in (95.0, 80.0):
        engine.on_mark(SYMBOL, mark)
        shown += [engine.position_count(), engine.insurance_fund_balance()]
    return shown


LIQUIDATION = [
    # Closed at 79.2 as well: the fund pays 20 * 20.8 - 200 more.
    Entry("LiquidationEngine.open_position", "open_position", _liquidation,
          lambda t, n: t.open_position(3, SYMBOL, n["quantity"], n["entry_price"], n["equity"],
                                       n["contract_multiplier"]),
          {"quantity": 10.0, "entry_price": 100.0, "equity": 200.0, "contract_multiplier": 2.0},
          _liquidation_state, after=[3, 1000.0, 0, 615.7]),
    # The larger position needs half of its 950 now and is closed at 95 less 1%.
    Entry("LiquidationEngine.add_tier", "add_tier", _liquidation,
          lambda t, n: t.add_tier(n["min_notional"], n["mm_fraction"]),
          {"min_notional": 500.0, "mm_fraction": 0.5}, _liquidation_state,
          after=[1, 995.5, 0, 980.2]),
    # Closed at 79.6.
    Entry("LiquidationEngine.set_liquidation_slippage_bps", "set_liquidation_slippage_bps",
          _liquidation, lambda t, n: t.set_liquidation_slippage_bps(n["bps"]), {"bps": 50.0},
          _liquidation_state, after=[2, 1000.0, 0, 836.1]),
]


def test_a_nan_capital_of_the_insurance_fund_is_refused():
    engine = _liquidation(None)
    with pytest.raises(ValueError) as refused:
        engine.set_insurance_fund_capital(math.nan)
    assert str(refused.value) == (
        "set_insurance_fund_capital: expected a number for capital, got nan")
    assert _liquidation_state(engine) == pytest.approx([2, 1000.0, 0, 831.7])


def test_an_infinite_insurance_fund_has_no_limit():
    engine = _liquidation(None)
    engine.set_insurance_fund_capital(math.inf)
    assert _liquidation_state(engine) == [2, math.inf, 0, math.inf]


# ── Account, FeeSchedule ─────────────────────────────────────────────

# The fill at T0 is out of the 30 days by then, the one a day later is not.
LATER = T0 + 30 * DAY + 60 * MINUTE


def _account(folder):
    account = lrvx.Account(7, 1000.0)
    account.open_position(SYMBOL, 2.0, 100.0)
    account.set_mark(SYMBOL, 110.0)
    account.record_fill(T0, 500.0, SYMBOL)
    account.record_fill(T0 + DAY, 200.0, SYMBOL)
    return account


def _paid_by_the_fund(account):
    """What the positions lose beyond their own margin when the mark falls to 50."""
    engine = lrvx.LiquidationEngine()
    engine.set_liquidation_slippage_bps(0.0)
    engine.set_insurance_fund_capital(1000.0)
    account.set_margin_mode("isolated")
    engine.attach_account(account)
    engine.on_mark(SYMBOL, 50.0)
    return 1000.0 - engine.insurance_fund_balance()


def _account_state(account):
    return [account.equity(), account.position_count(), account.total_notional(),
            account.total_unrealised_pnl(), account.margin_notional(),
            account.rolling_notional_30d(), account.mark_for(SYMBOL), _paid_by_the_fund(account)]


def _account_entry(method, good, call, **expected):
    return Entry(f"Account.{method}", method, _account, call, good, _account_state, **expected)


ACCOUNT = [
    Entry("Account", "Account", lambda folder: SimpleNamespace(account=None),
          lambda t, n: setattr(t, "account", lrvx.Account(7, n["equity"])), {"equity": 250.0},
          lambda t: [] if t.account is None else _account_state(t.account),
          after=[250.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]),
    _account_entry("set_equity", {"equity": 250.0}, lambda t, n: t.set_equity(n["equity"]),
                   after=[250.0, 1, 220.0, 20.0, 220.0, 700.0, 110.0, 100.0]),
    _account_entry("add_equity", {"delta": -100.0}, lambda t, n: t.add_equity(n["delta"]),
                   after=[900.0, 1, 220.0, 20.0, 220.0, 700.0, 110.0, 100.0]),
    _account_entry("reset", {"equity": 250.0}, lambda t, n: t.reset(n["equity"]),
                   after=[250.0, 0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0]),
    # Six units: 660 of notional and a gain of 60 at 110, a loss of 300 - 40 at 50.
    _account_entry("open_position", {"quantity": 3.0, "entry_price": 100.0,
                                     "isolated_equity": 40.0, "contract_multiplier": 2.0},
                   lambda t, n: t.open_position(SYMBOL, n["quantity"], n["entry_price"],
                                                n["isolated_equity"], n["contract_multiplier"]),
                   after=[1000.0, 2, 880.0, 80.0, 880.0, 700.0, 110.0, 360.0]),
    _account_entry("record_fill", {"notional": 150.0},
                   lambda t, n: t.record_fill(LATER, n["notional"], SYMBOL),
                   after=[1000.0, 1, 220.0, 20.0, 220.0, 350.0, 110.0, 100.0]),
    # 1000 + 20 - 220 * 0.05
    _account_entry("cross_headroom", {"tier_fraction": 0.05},
                   lambda t, n: t.cross_headroom(n["tier_fraction"]), returns=1009.0),
]


def _fees(account):
    fees = lrvx.FeeSchedule()
    for least, maker, taker in ((0.0, 2.0, 5.0), (300.0, 1.0, 4.0), (600.0, 0.0, 3.0)):
        fees.add_tier(least, maker, taker)
    if account is not None:
        fees.bind_account(account)
    fees.record_fill(T0, 500.0)
    fees.record_fill(T0 + DAY, 200.0)
    return SimpleNamespace(fees=fees, account=account)


def _fees_state(target):
    """Without one more fill: a volume of 700, the third tier, and 5 bps at LATER,
    when 200 of it is left."""
    fees = target.fees
    shown = [fees.rolling_notional_30d(), fees.current_tier_index()]
    if target.account is not None:
        shown.append(target.account.rolling_notional_30d())
    return [*shown, fees.fee_for(LATER, 10_000.0, False)]


def _fees_entry(label, make, after):
    return Entry(f"FeeSchedule.record_fill-{label}", "record_fill", make,
                 lambda t, n: t.fees.record_fill(LATER, n["notional"]), {"notional": 150.0},
                 _fees_state, after=after)


FEES = [
    _fees_entry("alone", lambda folder: _fees(None), [350.0, 1, 4.0]),
    _fees_entry("with_account", lambda folder: _fees(lrvx.Account(7, 1000.0)),
                [350.0, 1, 350.0, 4.0]),
]


NUMBERS = [*SIMULATOR, *VENUE, *STRATEGY, *RUNNER, SESSION_TRADE, GRAPH_STEP, *SIGNAL_BUILDER,
           *L3_BOOK, *PROFILE_TRADE, *ESTIMATOR, *TRACKERS, *LIQUIDATION, *ACCOUNT, *FEES]


# ── Columns: bars ────────────────────────────────────────────────────


def _bars(rows):
    closes = 100.0 + np.arange(rows)
    return {"open": closes - 0.5, "high": closes + 1.0, "low": closes - 1.0, "close": closes,
            "volume": np.full(rows, 10.0)}


def _run_bars(runner, columns):
    starts = _times(len(columns["close"]))
    return runner.run_bars(starts, starts + MINUTE, *(columns[name] for name in BAR_COLUMNS),
                           symbol="AAA")


def _backtest(folder):
    strategy = _Listener()
    registry = _registry()
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0)
    runner.set_strategy(strategy)
    return SimpleNamespace(registry=registry, runner=runner, strategy=strategy)


def _backtest_state(target):
    try:
        trades = target.runner.trades()
    except lrvx.LrvxError as error:
        trades = error.code
    return [target.strategy.heard, trades]


def _walk_forward(folder):
    made = []

    def factory(fold):
        made.append(_Listener())
        return made[-1]

    registry = _registry()
    runner = lrvx.WalkForwardRunner(registry, mode="sliding", train_size=2, test_size=2, step=2)
    runner.set_strategy_factory(factory)
    return SimpleNamespace(registry=registry, runner=runner, made=made)


class _Frame:
    """What Engine.load_df reads of a DataFrame."""

    def __init__(self, columns):
        self._columns = columns
        self.columns = np.array(list(columns))
        self.index = SimpleNamespace(values=np.arange(0, dtype=np.int64))

    def __getitem__(self, key):
        return SimpleNamespace(values=self._columns[key])


def _table(columns):
    return {"ts": _times(len(columns["close"])), **columns}


def _load_ohlcv(engine, columns, symbol="NEW"):
    engine.load_ohlcv(_table(columns), symbol=symbol)


def _load_df(engine, columns, symbol="NEW"):
    engine.load_df(_Frame(_table(columns)), symbol=symbol)


def _engine(folder):
    engine = lrvx.Engine()
    _load_ohlcv(engine, _bars(2), symbol="A")
    return engine


def _engine_state(engine):
    return {symbol: [engine.bar_count(symbol), engine.ts(symbol),
                     *(getattr(engine, name)(symbol) for name in BAR_COLUMNS)]
            for symbol in sorted(engine.symbols)}


BARS = [
    Entry("BacktestRunner.run_ohlcv", "run_ohlcv", _backtest,
          lambda t, n: t.runner.run_ohlcv(_times(len(n["close"])), n["close"], "AAA"),
          {"close": _bars(3)["close"]}, _backtest_state),
    Entry("BacktestRunner.run_bars", "run_bars", _backtest, lambda t, n: _run_bars(t.runner, n),
          _bars(3), _backtest_state),
    Entry("WalkForwardRunner.run_bars", "run_bars", _walk_forward,
          lambda t, n: _run_bars(t.runner, n), _bars(6),
          lambda t: [strategy.heard for strategy in t.made]),
    Entry("Engine.load_ohlcv", "load_ohlcv", _engine, _load_ohlcv, _bars(3), _engine_state),
    Entry("Engine.load_df", "load_df", _engine, _load_df, _bars(3), _engine_state),
    Entry("IndicatorGraph.set_bars", "set_bars", _graph,
          lambda t, n: t.set_bars(SYMBOL, n["close"], n["high"], n["low"], n["volume"]),
          {"close": _column(105.0, 104.0, 107.0), "high": _column(106.0, 105.0, 108.0),
           "low": _column(104.0, 103.0, 106.0), "volume": _column(4.0, 5.0, 6.0)}, _graph_state),
]


# ── Columns: trades ──────────────────────────────────────────────────


def _aggregate(function, parameter):
    def call(target, columns):
        rows = len(columns["prices"])
        times = T0 + np.arange(rows, dtype=np.int64) * SECOND
        target.bars.extend(getattr(lrvx, function)(
            times, columns["prices"], columns["quantities"], np.ones(rows, dtype=np.uint8),
            parameter).tolist())

    return Entry(function, function, lambda folder: SimpleNamespace(bars=[]), call,
                 {"prices": 100.0 + np.arange(6), "quantities": np.ones(6)}, lambda t: t.bars)


def _add_trades(label, make, watch, *times):
    return Entry(f"{label}.add_trades", "add_trades", make,
                 lambda t, n: t.add_trades(*times, n["prices"], n["quantities"],
                                           np.array([1, 0, 1], dtype=np.uint8)),
                 {"prices": _column(101.0, 102.0, 100.0), "quantities": _column(1.0, 2.0, 3.0)},
                 watch)


TRADES = [
    _aggregate("aggregate_time_bars", 1.0),
    _aggregate("aggregate_tick_bars", 2),
    _aggregate("aggregate_volume_bars", 2.0),
    _aggregate("aggregate_range_bars", 1.0),
    _aggregate("aggregate_renko_bars", 1.0),
    _aggregate("aggregate_heikin_ashi_bars", 1.0),
    _add_trades("FootprintBar", _footprint, _profile_state),
    _add_trades("VolumeProfile", _volume_profile, _profile_state),
    _add_trades("MarketProfile", _market_profile, _market_profile_state, _times(3)),
]


# ── Columns: book levels ─────────────────────────────────────────────


def _depth(names, top=100.0):
    return dict(zip(names, (_column(top - 1, top - 2, top - 3), _column(1.0, 2.0, 3.0),
                            _column(top + 1, top + 2, top + 3), _column(4.0, 5.0, 6.0))))


ARRAYS = ("bid_prices", "bid_quantities", "ask_prices", "ask_quantities")
LEVELS = ("the bid price", "the bid quantity", "the ask price", "the ask quantity")


def _levels(columns):
    return (list(zip(columns["the bid price"].tolist(), columns["the bid quantity"].tolist())),
            list(zip(columns["the ask price"].tolist(), columns["the ask quantity"].tolist())))


def _book(folder):
    book = lrvx.OrderBook(1.0)
    book.apply_snapshot(_column(99.0, 98.0), _column(7.0, 8.0), _column(101.0, 102.0),
                        _column(9.0, 10.0))
    return book


def _book_state(book):
    return [book.get_bids(20), book.get_asks(20), book.best_bid(), book.best_ask()]


def _composite(folder):
    matrix = lrvx.CompositeBookMatrix()
    matrix.update_book(0, SYMBOL, _column(90.0), _column(7.0), _column(110.0), _column(9.0))
    return matrix


def _build_orders(book, columns):
    book.build_from_snapshot([
        {"id": 10 + row, "price": price, "quantity": quantity, "side": "buy"}
        for row, (price, quantity) in enumerate(zip(columns["price"].tolist(),
                                                    columns["quantity"].tolist()))])


BOOKS = [
    Entry("OrderBook.apply_snapshot", "apply_snapshot", _book,
          lambda t, n: t.apply_snapshot(*(n[name] for name in ARRAYS)), _depth(ARRAYS),
          _book_state, book=True),
    Entry("OrderBook.apply_delta", "apply_delta", _book,
          lambda t, n: t.apply_delta(*(n[name] for name in ARRAYS)), _depth(ARRAYS), _book_state,
          book=True),
    Entry("CompositeBookMatrix.update_book", "update_book", _composite,
          lambda t, n: t.update_book(0, SYMBOL, *(n[name] for name in ARRAYS)), _depth(ARRAYS),
          lambda t: [t.best_bid(SYMBOL), t.best_ask(SYMBOL)], book=True),
    Entry("L3Book.build_from_snapshot", "build_from_snapshot", _orders_book, _build_orders,
          {"price": _column(95.0, 96.0, 97.0), "quantity": _column(1.0, 2.0, 3.0)},
          _orders_book_state),
    Entry("Runner.on_book_snapshot", "Runner.on_book_snapshot", _live,
          lambda t, n: t.runner.on_book_snapshot(SYMBOL, *(c.tolist() for c in n.values()),
                                                 ts_ns=T0),
          _depth(("bid_prices", "bid_qtys", "ask_prices", "ask_qtys")), _live_state, book=True),
    Entry("SimulatedExecutor.on_book_snapshot", "on_book_snapshot", _simulator,
          lambda t, n: t.on_book_snapshot(SYMBOL, *_levels(n)), _depth(LEVELS, 70.0),
          _simulator_state, book=True),
    Entry("BacktestRunner.session_book_snapshot", "session_book_snapshot", _session,
          lambda t, n: t.runner.session_book_snapshot(SYMBOL, *_levels(n), ts_ns=T0 + 5 * SECOND),
          _depth(LEVELS, 70.0), _session_state, book=True),
]


# ── Columns: option quotes ───────────────────────────────────────────

OPTIONAL_QUOTES = ("bid_prices", "ask_prices", "underlying_prices", "bid_sizes", "ask_sizes",
                   "bid_ivs", "ask_ivs")
QUOTE_COLUMNS = ("mark_prices", "index_prices", "ivs", "open_interest", *OPTIONAL_QUOTES)


def _write_quotes(target, columns, first=MINUTE):
    times = first + _times(len(columns["mark_prices"]))
    return target.writer.write_option_quotes(
        times, times, columns["mark_prices"], columns["index_prices"], columns["ivs"],
        columns["open_interest"], np.full(len(times), SYMBOL, dtype=np.uint32),
        **{name: columns[name] for name in OPTIONAL_QUOTES if name in columns})


def _quote_writer(folder):
    writer = lrvx.DataWriter(str(folder))
    target = SimpleNamespace(writer=writer, folder=folder)
    # One good row, so that the folder is a tape whatever the call does.
    _write_quotes(target, {name: _column(1.0) for name in QUOTE_COLUMNS}, first=0)
    return target


def _read_quotes(target):
    target.writer.close()
    return lrvx.DataReader(str(target.folder)).read_option_quotes_from(0)


OPTION_QUOTES = Entry(
    "DataWriter.write_option_quotes", "write_option_quotes", _quote_writer, _write_quotes,
    {name: _column(*(10.0 * place + row for row in (1, 2, 3)))
     for place, name in enumerate(QUOTE_COLUMNS, 1)},
    _read_quotes)


COLUMNS = [*BARS, *TRADES, *BOOKS, OPTION_QUOTES]


# ── What every entry promises ────────────────────────────────────────


def _rows(entry):
    return len(next(iter(entry.good.values())))


def _sides(entry):
    """The columns of an entry that are checked row by row together."""
    names = list(entry.good)
    if not entry.book:
        return [names]
    return [[name for name in names if "bid" in name], [name for name in names if "ask" in name]]


def _spoiled(columns, *cells):
    columns = {name: column.copy() for name, column in columns.items()}
    for name, row, value in cells:
        columns[name][row] = value
    return columns


def _refused_number(function, name, value, call):
    with pytest.raises(ValueError) as error:
        call()
    assert type(error.value) is ValueError
    assert str(error.value) == f"{function}: expected a finite number for {name}, got {value}"


def _refused_column(function, name, row, value, call):
    with pytest.raises(lrvx.LrvxError) as error:
        call()
    assert error.value.code == "E_VAL_002"
    assert str(error.value) == (
        f"{function}: expected a finite number for {name} in row {row}, got {value}")


def _leaves_no_trace(entry, tmp_path, refused):
    """`refused` makes the bad call on a target and checks the error."""
    def watch(target):
        return _plain(entry.watch(target))

    spoiled = entry.make(_folder(tmp_path, "spoiled"))
    refused(spoiled)
    assert watch(spoiled) == watch(entry.make(_folder(tmp_path, "fresh")))

    resumed = entry.make(_folder(tmp_path, "resumed"))
    refused(resumed)
    answer = entry.call(resumed, entry.good)
    plain = entry.make(_folder(tmp_path, "plain"))
    expected = entry.call(plain, entry.good)
    if entry.returns is not None:
        assert answer == expected
    assert watch(resumed) == watch(plain)


NUMBER_CASES = [pytest.param(entry, name, value, id=f"{entry.label}-{_name(name)}-{value}")
                for entry in NUMBERS for name in entry.good for value in BAD]
COLUMN_CASES = [pytest.param(entry, name, row, value,
                             id=f"{entry.label}-{_name(name)}-row{row}-{value}")
                for entry in COLUMNS for name in entry.good
                for row in sorted({0, _rows(entry) // 2, _rows(entry) - 1}) for value in BAD]


@pytest.mark.parametrize("entry, name, value", NUMBER_CASES)
def test_a_number_that_is_not_finite_is_refused_and_changes_nothing(entry, name, value, tmp_path):
    _leaves_no_trace(entry, tmp_path, lambda target: _refused_number(
        entry.function, name, value, lambda: entry.call(target, {**entry.good, name: value})))


@pytest.mark.parametrize("entry, name, row, value", COLUMN_CASES)
def test_a_column_with_a_bad_row_is_refused_and_changes_nothing(entry, name, row, value, tmp_path):
    columns = _spoiled(entry.good, (name, row, value))
    _leaves_no_trace(entry, tmp_path, lambda target: _refused_column(
        entry.function, name, row, value, lambda: entry.call(target, columns)))


@pytest.mark.parametrize("entry", [*NUMBERS, *COLUMNS], ids=lambda entry: entry.label)
def test_good_numbers_are_taken(entry, tmp_path):
    used = entry.make(_folder(tmp_path, "used"))
    answer = entry.call(used, entry.good)
    if entry.returns is not None:
        assert answer == pytest.approx(entry.returns)
        return
    shown = _plain(entry.watch(used))
    assert shown != _plain(entry.watch(entry.make(_folder(tmp_path, "fresh"))))
    if entry.after is not None:
        assert shown == pytest.approx(entry.after)


# ── Which row and column is named ────────────────────────────────────


@pytest.mark.parametrize("entry, names", [
    pytest.param(entry, names, id=f"{entry.label}-{_name(names[-1])}")
    for entry in COLUMNS for names in _sides(entry)])
def test_the_first_bad_row_is_named_before_an_earlier_column(entry, names, tmp_path):
    last = _rows(entry) - 1
    columns = _spoiled(entry.good, (names[0], last, NAN), (names[-1], 1, INF))
    target = entry.make(_folder(tmp_path, "target"))
    _refused_column(entry.function, names[-1], 1, INF, lambda: entry.call(target, columns))


@pytest.mark.parametrize("entry", [entry for entry in COLUMNS if len(entry.good) > 1],
                         ids=lambda entry: entry.label)
def test_in_one_row_the_first_bad_column_is_named(entry, tmp_path):
    names = list(entry.good)
    target = entry.make(_folder(tmp_path, "target"))
    for place, name in enumerate(names[:-1]):
        columns = _spoiled(entry.good, (name, 1, INF),
                           *((later, 1, NAN) for later in names[place + 1:]))
        _refused_column(entry.function, name, 1, INF, lambda: entry.call(target, columns))


@pytest.mark.parametrize("shorter_rows", [0, 1])
@pytest.mark.parametrize("longer", ["bid", "ask"])
@pytest.mark.parametrize("entry", [entry for entry in BOOKS if entry.book],
                         ids=lambda entry: entry.label)
def test_the_sides_of_a_book_have_rows_of_their_own(entry, longer, shorter_rows, tmp_path):
    good = {name: column if longer in name else column[:shorter_rows]
            for name, column in entry.good.items()}
    target = entry.make(_folder(tmp_path, "target"))
    for name in (name for name in good if longer in name):
        columns = _spoiled(good, (name, 2, NAN))
        _refused_column(entry.function, name, 2, NAN, lambda: entry.call(target, columns))
    entry.call(target, good)


def test_a_nan_with_a_sign_is_named_as_any_other():
    signed = math.copysign(NAN, -1.0)
    tracker = _position(None)
    _refused_number("on_fill", "price", NAN,
                    lambda: tracker.on_fill(SYMBOL, "buy", signed, 1.0))
    graph = _graph(None)
    _refused_column("set_bars", "close", 1, NAN,
                    lambda: graph.set_bars(SYMBOL, _column(100.0, signed, 102.0)))


# ── Order types, detached strategies, tick sizes ─────────────────────

ORDER_TYPES = ["market", "limit", "stop_market", "stop_limit", "tp_market", "tp_limit",
               "trailing_stop"]


@pytest.mark.parametrize("kind", ORDER_TYPES)
@pytest.mark.parametrize("name", ["price", "trigger", "trailing_offset"])
def test_the_simulator_refuses_a_nan_whatever_the_order_type(kind, name):
    simulator = _simulator(None)
    numbers = {"price": 95.0, "trigger": 85.0, "trailing_offset": 0.0, name: NAN}
    _refused_number("submit_order", name, NAN, lambda: simulator.submit_order(
        3, "sell", numbers["price"], 1.0, type=kind, symbol=SYMBOL, trigger=numbers["trigger"],
        trailing_offset=numbers["trailing_offset"]))
    assert not simulator.order_is_live(3)
    assert simulator.fill_count == 0


@pytest.mark.parametrize("kind", ORDER_TYPES)
@pytest.mark.parametrize("name", ["price", "trigger"])
def test_the_venue_refuses_a_nan_whatever_the_order_type(kind, name):
    target = _venue(None)
    numbers = {"price": 95.0, "trigger": 85.0, name: NAN}
    _refused_number("submit_order", name, NAN, lambda: target.executor.submit_order(
        3, "sell", numbers["price"], 1.0, type=kind, symbol=SYMBOL, trigger=numbers["trigger"]))
    assert target.executor.fill_count == 0


def test_a_market_order_needs_no_price():
    simulator = _simulator(None)
    simulator.submit_order(3, "buy", 0.0, 1.0)
    assert [(fill["order_id"], fill["price"]) for fill in simulator.fills_list()] == [(3, 101.0)]


@pytest.mark.parametrize("case, function, good, call", STRATEGY_CALLS,
                         ids=[case for case, *_ in STRATEGY_CALLS])
def test_a_strategy_without_a_runner_refuses_too(case, function, good, call):
    strategy = lrvx.Strategy([SYMBOL])
    for name in good:
        for value in BAD:
            _refused_number(function, name, value,
                            lambda: call(strategy, {**good, name: value}, 1))
    assert not call(strategy, good, 1)


@pytest.mark.parametrize("case, function, good, call", STRATEGY_CALLS,
                         ids=[case for case, *_ in STRATEGY_CALLS])
def test_the_signal_carries_the_good_numbers(case, function, good, call):
    target = _live(None)
    call(target.strategy, good, target.order)
    target.runner.stop()
    assert len(target.signals) == 2
    sent = {name: getattr(target.signals[-1], SIGNAL_FIELD[name]) for name in good}
    assert sent == good


def _idle_runner(folder):
    return lrvx.Runner(_registry(), lambda signal: None)


def _detached(folder):
    return lrvx.Strategy([SYMBOL])


# The tables above call each method one way. (case, function in the message,
# the bad number, the target, the call)
OTHER_WAYS = [
    ("bracket with a market entry", "submit_bracket", "entry_price", _simulator,
     lambda t, bad: t.submit_bracket(20, SYMBOL, "buy", "market", bad, 1.0, "sell", "limit", 110.0,
                                     "sell", "stop_market", 85.0)),
    ("simulator, unknown order", "modify_order", "new_price", _simulator,
     lambda t, bad: t.modify_order(55, bad, 1.0, SYMBOL)),
    ("slippage model none", "SimulatedExecutor.set_default_slippage", "tick_size", _simulator,
     lambda t, bad: t.set_default_slippage("none", 0, bad, 0.0, 0.0)),
    ("stop_market buy", "stop_market", "trigger", _detached,
     lambda t, bad: t.stop_market("buy", bad, 1.0, SYMBOL)),
    ("trailing_stop buy", "trailing_stop", "offset", _detached,
     lambda t, bad: t.trailing_stop("buy", bad, 1.0, SYMBOL)),
    ("event without a fill", "Runner.on_order_event", "fill_price", _idle_runner,
     lambda t, bad: t.on_order_event(1, SYMBOL, "buy", "CANCELED", fill_price=bad)),
    ("tick bar", "Runner.on_bar", "volume", _idle_runner,
     lambda t, bad: t.on_bar(SYMBOL, 1.0, 1.0, 1.0, 1.0, bad, bar_type=1)),
    ("order without a recorder", "trace_order_event", "price", _idle_runner,
     lambda t, bad: t.trace_order_event(1, 1, SYMBOL, 0, BUY, 1, bad, 1.0)),
    ("fill without a recorder", "trace_fill", "fee", _idle_runner,
     lambda t, bad: t.trace_fill(1, 1, 90.0, 1.0, bad, SYMBOL, BUY)),
    ("L3 sell", "add_order", "price", _orders_book,
     lambda t, bad: t.add_order(3, bad, 1.0, "sell")),
    ("L3 unknown order", "modify_order", "new_quantity", _orders_book,
     lambda t, bad: t.modify_order(55, bad)),
    ("hidden trade", "on_trade_with_flag", "qty", _estimator,
     lambda t, bad: t.on_trade_with_flag(SYMBOL, 100.0, bad, T0, is_hidden=True)),
    ("queue, unknown order", "on_order_filled", "cumulative_fill", _estimator,
     lambda t, bad: t.on_order_filled(55, bad, T0)),
    ("fill of a buy", "on_fill", "price", _position,
     lambda t, bad: t.on_fill(SYMBOL, "buy", bad, 1.0)),
    ("unknown position", "close_position", "exit_price", _position_group,
     lambda t, bad: t.tracker.close_position(55, bad)),
    ("iceberg jitter", "set_iceberg_size_randomisation_pct", "pct", _simulator,
     lambda t, bad: t.set_iceberg_size_randomisation_pct(bad)),
    *((f"{venue} equity", f"VenueStack.{venue}", "equity", lambda folder: lrvx.VenueStack,
       lambda t, bad, venue=venue: getattr(t, venue)(1, bad))
      for venue in ("binance_um_futures", "bybit_linear", "okx_swap", "deribit")),
    ("a venue by name", "VenueStack.from_venue", "equity", lambda folder: lrvx.VenueStack,
     lambda t, bad: t.from_venue("deribit", 1, bad)),
    *((f"{function} size", function, size, lambda folder: lrvx,
       lambda t, bad, function=function, size=size: getattr(t, function)(
           _times(2), np.ones(2), np.ones(2), np.zeros(2, dtype=np.uint8), bad))
      for function, size in (("aggregate_volume_bars", "volume_threshold"),
                             ("aggregate_range_bars", "range_size"),
                             ("aggregate_renko_bars", "brick_size"))),
]


@pytest.mark.parametrize("value", BAD)
@pytest.mark.parametrize("case, function, name, make, call", OTHER_WAYS,
                         ids=[_name(case) for case, *_ in OTHER_WAYS])
def test_a_number_is_checked_whatever_the_side_the_type_and_the_id(case, function, name, make,
                                                                   call, value):
    _refused_number(function, name, value, lambda: call(make(None), value))


# The second of the two rows is the bad one.
OTHER_COLUMNS = [
    ("bids of a delta", "update_book", "bid_prices", _composite,
     lambda t, bad: t.update_book(0, SYMBOL, bad, np.ones(2), _column(), _column(),
                                  is_delta=True)),
    ("asks of a delta", "update_book", "ask_quantities", _composite,
     lambda t, bad: t.update_book(0, SYMBOL, _column(), _column(), _column(101.0, 102.0), bad,
                                  is_delta=True)),
    ("sell orders", "build_from_snapshot", "price", _orders_book,
     lambda t, bad: t.build_from_snapshot([
         {"id": 10 + row, "price": price, "quantity": 1.0, "side": "sell"}
         for row, price in enumerate(bad.tolist())])),
    ("sells", "aggregate_tick_bars", "quantities", lambda folder: lrvx,
     lambda t, bad: t.aggregate_tick_bars(_times(2), np.ones(2), bad, np.zeros(2, dtype=np.uint8),
                                          2)),
    ("asks without bids", "write_option_quotes", "ask_prices", _quote_writer,
     lambda t, bad: _write_quotes(t, {**{name: np.ones(2) for name in QUOTE_COLUMNS[:4]},
                                      "ask_prices": bad})),
]


@pytest.mark.parametrize("value", BAD)
@pytest.mark.parametrize("case, function, name, make, call", OTHER_COLUMNS,
                         ids=[_name(case) for case, *_ in OTHER_COLUMNS])
def test_a_column_is_checked_whatever_the_rest_of_the_call(case, function, name, make, call, value,
                                                           tmp_path):
    target = make(tmp_path)
    _refused_column(function, name, 1, value, lambda: call(target, _column(1.0, value)))


THREADED = [entry for entry in [*RUNNER, *BOOKS] if entry.make is _live]


@pytest.mark.parametrize("entry", THREADED, ids=lambda entry: entry.label)
def test_a_threaded_runner_refuses_in_the_call(entry):
    target = _live(None, threaded=True)
    target.runner.drain()
    before = list(target.strategy.heard)
    for name, good in entry.good.items():
        if isinstance(good, np.ndarray):
            _refused_column(entry.function, name, 1, NAN, lambda: entry.call(
                target, _spoiled(entry.good, (name, 1, NAN))))
        else:
            _refused_number(entry.function, name, NAN,
                            lambda: entry.call(target, {**entry.good, name: NAN}))
    target.runner.drain()
    assert target.strategy.heard == before
    entry.call(target, entry.good)
    target.runner.stop()


def test_a_refused_signal_does_not_move_the_symbols_of_the_next_ones():
    engine = lrvx.Engine(fee_rate=0.0)
    _load_ohlcv(engine, _bars(3), symbol="A")
    _load_ohlcv(engine, {name: column * 10.0 for name, column in _bars(3).items()}, symbol="B")
    builder = lrvx.SignalBuilder()
    _refused_number("SignalBuilder", "qty", NAN, lambda: builder.buy(T0, NAN, "A"))
    builder.buy(T0, 1.0, "B")
    builder.sell(T0 + 2 * MINUTE, 1.0, "B")
    assert engine.run(builder).net_pnl == pytest.approx(20.0)


PROFILES = {
    "FootprintBar": lambda tick_size: lrvx.FootprintBar(tick_size),
    "VolumeProfile": lambda tick_size: lrvx.VolumeProfile(tick_size),
    "MarketProfile": lambda tick_size: lrvx.MarketProfile(tick_size, 30, T0),
}


@pytest.mark.parametrize("value", BAD)
@pytest.mark.parametrize("profile", PROFILES)
def test_a_profile_refuses_a_tick_size_that_is_not_finite(profile, value):
    _refused_number(profile, "tick_size", value, lambda: PROFILES[profile](value))
    assert PROFILES[profile](0.5).num_levels() == 0


@pytest.mark.parametrize("value", [0.0, -1.0, 1e30])
@pytest.mark.parametrize("profile", PROFILES)
def test_a_profile_takes_any_other_tick_size(profile, value):
    assert PROFILES[profile](value).num_levels() == 0


# ── A bar without a price, and orders sent from a callback ───────────


class _BuyWithAStop(_Listener):
    """Buys on the first event and puts a stop far below the market."""

    def _enter(self):
        if len(self.heard) == 2:
            self.market_buy(1.0)
            self.stop_market("sell", 50.0, 1.0)

    def on_trade(self, ctx, trade):
        super().on_trade(ctx, trade)
        self._enter()

    def on_bar(self, ctx, bar):
        super().on_bar(ctx, bar)
        self._enter()


@pytest.mark.parametrize("method", ["run_ohlcv", "run_bars"])
def test_a_nan_close_does_not_trade_as_a_fall_to_zero(method):
    strategy = _BuyWithAStop()
    registry = _registry()
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0)
    runner.set_strategy(strategy)

    def run(closes):
        if method == "run_ohlcv":
            return runner.run_ohlcv(_times(5), closes, "AAA")
        return _run_bars(runner, {"open": _column(100.0, 101.0, 101.5, 102.0, 103.0),
                                  "high": np.full(5, 104.0), "low": np.full(5, 99.0),
                                  "close": closes, "volume": np.ones(5)})

    _refused_column(method, "close", 2, NAN, lambda: run(_column(100.0, 101.0, NAN, 102.0, 103.0)))
    assert strategy.heard == []
    with pytest.raises(lrvx.LrvxError) as error:
        runner.trades()
    assert error.value.code == "E_RUN_002"

    run(_column(100.0, 101.0, 101.5, 102.0, 103.0))
    assert [event[1] for event in strategy.heard if event[0] == "fill"] == ["buy"]
    assert runner.open_positions()["entry_price"].tolist() == [101.0 if method == "run_bars" else 100.0]


@pytest.fixture
def engine_log():
    lines = []
    lrvx.set_log_callback(lambda level, message: lines.append((level, message)))
    yield lines
    lrvx.set_log_callback(None)


class _Careless(_Listener):
    """Sends an order on every trade, without a quantity on the second one."""

    def on_trade(self, ctx, trade):
        super().on_trade(ctx, trade)
        self.limit_buy(50.0, NAN if trade.price == 101.0 else 1.0)


def _one_error(lines):
    errors = [message for level, message in lines if level == 2]
    assert len(errors) == 1
    assert errors[0].startswith("lrvx: Strategy.on_trade raised: ValueError: limit_buy: "
                                "expected a finite number for quantity, got nan")


def test_a_bad_order_in_a_callback_goes_to_the_log_of_a_live_runner(engine_log):
    strategy = _Careless()
    signals = []
    runner = lrvx.Runner(_registry(), signals.append)
    runner.add_strategy(strategy)
    runner.start()
    for price in (100.0, 101.0, 102.0):
        runner.on_trade(SYMBOL, price, 1.0, True)
    runner.stop()
    _one_error(engine_log)
    assert [event[1] for event in strategy.heard if event[0] == "trade"] == [100.0, 101.0, 102.0]
    assert [signal.quantity for signal in signals] == [1.0, 1.0]


def test_a_bad_order_in_a_callback_goes_to_the_log_of_a_backtest(engine_log):
    strategy = _Careless()
    runner = lrvx.BacktestRunner(_registry(), fee_rate=0.0)
    runner.set_strategy(strategy)
    runner.run_ohlcv(_times(3), _column(100.0, 101.0, 102.0), "AAA")
    _one_error(engine_log)
    assert [event[1] for event in strategy.heard if event[0] == "trade"] == [100.0, 101.0, 102.0]


@pytest.mark.parametrize("load", [_load_ohlcv, _load_df], ids=["load_ohlcv", "load_df"])
def test_a_refused_load_keeps_the_bars_of_a_loaded_symbol(load):
    engine = _engine(None)
    before = _plain(_engine_state(engine))
    columns = _spoiled(_bars(3), ("volume", 2, NAN))
    _refused_column(load.__name__[1:], "volume", 2, NAN, lambda: load(engine, columns, symbol="A"))
    assert _plain(_engine_state(engine)) == before
    load(engine, _bars(3), symbol="A")
    assert engine.symbols == ["A"] and engine.bar_count("A") == 3


# ── What stays allowed ───────────────────────────────────────────────


def test_set_bars_does_not_check_a_column_that_is_left_out():
    graph = lrvx.IndicatorGraph()
    close = _column(100.0, 0.0, -5.0)
    graph.set_bars(SYMBOL, close)
    assert graph.close(SYMBOL).tolist() == close.tolist()
    assert graph.high(SYMBOL).tolist() == close.tolist()
    assert graph.low(SYMBOL).tolist() == close.tolist()
    assert graph.volume(SYMBOL).tolist() == [0.0, 0.0, 0.0]
    for name in ("high", "low", "volume"):
        _refused_column("set_bars", name, 2, INF, lambda: graph.set_bars(
            SYMBOL, close, **{name: _column(1.0, 1.0, INF)}))
    assert graph.bar_count(SYMBOL) == 3


def test_step_does_not_check_a_number_that_is_left_out():
    graph = lrvx.IndicatorGraph()
    for close in (100.0, 0.0, -5.0):
        graph.step(SYMBOL, close)
    graph.step(SYMBOL, 7.0, volume=0.0)
    for name in ("high", "low", "volume"):
        _refused_number("step", name, NAN, lambda: graph.step(SYMBOL, 101.0, **{name: NAN}))
    assert graph.close(SYMBOL).tolist() == [100.0, 0.0, -5.0, 7.0]


def test_option_quotes_may_leave_columns_out_and_hold_zeros(tmp_path):
    target = _quote_writer(tmp_path)
    required = {name: _column(1.0, 2.0) for name in QUOTE_COLUMNS[:4]}
    zeros = {name: np.zeros(2) for name in QUOTE_COLUMNS}
    assert _write_quotes(target, required) == 2
    assert _write_quotes(target, zeros, first=MINUTE * 10) == 2
    quotes = _read_quotes(target)
    assert len(quotes) == 5
    optional = ("bid_price_raw", "ask_price_raw", "underlying_price_raw", "bid_size_raw",
                "ask_size_raw", "bid_iv_raw", "ask_iv_raw")
    for field in optional:
        assert quotes[field].tolist()[1:] == [0, 0, 0, 0]
    for field in ("mark_price_raw", "index_price_raw", "iv_raw", "open_interest_raw"):
        assert quotes[field].tolist()[1:] == [100_000_000, 200_000_000, 0, 0]


@pytest.mark.parametrize("side", ["bid", "ask"])
def test_a_touch_may_have_one_side_only(side):
    def both(given):
        return (given, None) if side == "bid" else (None, given)

    def sent(target, given):
        target.runner.on_book_top(SYMBOL, *both(given))

    target = _live(None)
    sent(target, (95.0, 1.0))
    _refused_number("Runner.on_book_top", f"the {side} price", NAN,
                    lambda: sent(target, (NAN, 1.0)))
    _refused_number("Runner.on_book_top", f"the {side} quantity", INF,
                    lambda: sent(target, (95.0, INF)))
    touches = [event[1:] for event in target.strategy.heard if event[0] == "touch"]
    target.runner.stop()
    assert touches == [both(95.0)]

    simulator = _simulator(None)
    simulator.on_top_of_book(SYMBOL, *both((95.0, 1.0)))
    _refused_number("on_top_of_book", f"the {side} price", NAN,
                    lambda: simulator.on_top_of_book(SYMBOL, *both((NAN, 1.0))))


@pytest.mark.parametrize("value", [0.0, -1.0, 1e30])
@pytest.mark.parametrize("entry, name", [
    pytest.param(entry, name, id=f"{entry.label}-{_name(name)}")
    for entry in [*NUMBERS, *COLUMNS] for name in entry.good])
def test_any_other_number_is_finite(entry, name, value, tmp_path):
    numbers = (_spoiled(entry.good, (name, 1, value)) if isinstance(entry.good[name], np.ndarray)
               else {**entry.good, name: value})
    target = entry.make(_folder(tmp_path, "target"))
    try:
        entry.call(target, numbers)
    except (ValueError, OverflowError, lrvx.LrvxError) as error:
        assert "finite" not in str(error)


def test_zero_and_negative_numbers_arrive_as_they_are():
    target = _live(None)
    target.runner.on_trade(SYMBOL, 0.0, 1.0, True)
    target.runner.on_trade(SYMBOL, -37.63, 2.0, False)
    target.runner.on_bar(SYMBOL, -1.0, 0.0, -2.0, -1.5, 0.0, 0.0)
    heard = target.strategy.heard
    target.runner.stop()
    assert [event[1:3] for event in heard if event[0] == "trade"] == [(0.0, 1.0), (-37.63, 2.0)]
    assert [event[1:7] for event in heard if event[0] == "bar"] == [
        (-1.0, 0.0, -2.0, -1.5, 0.0, 0.0)]


def test_a_zero_quantity_in_a_delta_removes_the_level():
    book = _book(None)
    nothing = _column()
    book.apply_delta(_column(99.0), _column(0.0), nothing, nothing)
    assert book.get_bids(20).tolist() == [[98.0, 8.0]]
    assert book.get_asks(20).tolist() == [[101.0, 9.0], [102.0, 10.0]]


def test_a_finite_number_past_the_range_is_still_clamped():
    target = _live(None)
    target.runner.on_trade(SYMBOL, 1e300, 1.0, True)
    target.runner.on_trade(SYMBOL, -1e300, 1.0, True)
    heard = target.strategy.heard
    target.runner.stop()
    prices = [event[1] for event in heard if event[0] == "trade"]
    assert prices == pytest.approx([LARGEST, -LARGEST])
    engine = lrvx.Engine()
    _load_ohlcv(engine, _spoiled(_bars(3), ("close", 1, 1e300)), symbol="A")
    assert engine.close("A").tolist() == pytest.approx([100.0, LARGEST, 102.0])


def test_a_query_still_answers_for_a_nan():
    book = _book(None)
    assert book.bid_at_price(NAN) == 0.0 and book.ask_at_price(NAN) == 0.0
    assert book.consume_asks(NAN) == (0.0, 0.0) and book.consume_bids(NAN) == (0.0, 0.0)
    assert _volume_profile(None).volume_at(NAN) == 0.0
