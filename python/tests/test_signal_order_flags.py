"""What a strategy asks of an order is on the Signal it emits.

``tif=`` of a limit order and the reduce-only of ``close_position()`` were
known to the engine and missing from ``lrvx.Signal``, so a callback that
places the orders itself could not pass them on. The same script runs on a
live runner in both modes and in a backtest, and every place that hands out a
Signal shows the same three fields.
"""
from __future__ import annotations

import pytest

import lrvx

T0 = 1_788_220_800_000_000_000

PLAIN = ("gtc", False, False)

# (what the strategy calls, the signal's order_type, its time_in_force,
#  reduce_only and post_only). The strategy is long 2.0 when it calls.
EMITTED = [
    pytest.param(lambda s, sym: s.limit_buy(90.0, 1.0), "limit", PLAIN, id="limit"),
    pytest.param(lambda s, sym: s.limit_buy(90.0, 1.0, tif="ioc"),
                 "limit", ("ioc", False, False), id="limit-buy-ioc"),
    pytest.param(lambda s, sym: s.limit_buy(90.0, 1.0, tif="fok"),
                 "limit", ("fok", False, False), id="limit-buy-fok"),
    pytest.param(lambda s, sym: s.limit_buy(90.0, 1.0, tif="post_only"),
                 "limit", ("post_only", False, True), id="limit-buy-post-only"),
    pytest.param(lambda s, sym: s.limit_sell(110.0, 1.0, tif="ioc"),
                 "limit", ("ioc", False, False), id="limit-sell-ioc"),
    pytest.param(lambda s, sym: s.limit_sell(110.0, 1.0, tif="post_only"),
                 "limit", ("post_only", False, True), id="limit-sell-post-only"),
    pytest.param(lambda s, sym: s.emit_limit_buy_tif(sym, 90.0, 1.0, "fok"),
                 "limit", ("fok", False, False), id="emit-limit-buy-tif"),
    pytest.param(lambda s, sym: s.emit_limit_sell_tif(sym, 110.0, 1.0, "post_only"),
                 "limit", ("post_only", False, True), id="emit-limit-sell-tif"),
    pytest.param(lambda s, sym: s.market_buy(1.0), "market", PLAIN, id="market"),
    pytest.param(lambda s, sym: s.stop_market("sell", 90.0, 1.0), "stop_market", PLAIN,
                 id="stop-market"),
    pytest.param(lambda s, sym: s.take_profit_limit("sell", 110.0, 111.0, 1.0), "tp_limit",
                 PLAIN, id="take-profit-limit"),
    pytest.param(lambda s, sym: s.trailing_stop("sell", 5.0, 1.0), "trailing_stop", PLAIN,
                 id="trailing-stop"),
    pytest.param(lambda s, sym: s.close_position(), "market", ("gtc", True, False),
                 id="close-position"),
    pytest.param(lambda s, sym: s.emit_close_position(sym), "market", ("gtc", True, False),
                 id="emit-close-position"),
    pytest.param(lambda s, sym: s.cancel_all_orders(), "cancel_all", PLAIN, id="cancel-all"),
]


def _seen(signal):
    return (signal.order_type, (signal.time_in_force, signal.reduce_only, signal.post_only))


class LongThenEmits(lrvx.Strategy):
    def __init__(self, symbols, emit):
        super().__init__(symbols)
        self.emit = emit
        self.trades = 0

    def on_trade(self, ctx, trade):
        self.trades += 1
        if self.trades == 1:
            self.market_buy(2.0)
        elif self.trades == 2:
            assert self.position() == 2.0
            self.emit(self, self.symbols[0])


def _registry():
    registry = lrvx.SymbolRegistry()
    return registry, registry.add_symbol("test", "BTCUSDT", tick_size=0.01)


def _live(emit, threaded):
    """The signals on_signal got, and the ones the hooks of the runner got."""
    registry, sym = _registry()
    signals, hooked = [], []

    class Tracker(lrvx.PnLTracker):
        def on_signal(self, signal):
            hooked.append(_seen(signal))

    class Sink(lrvx.StorageSink):
        def store(self, signal):
            hooked.append(_seen(signal))

    ids = []

    def on_signal(signal):
        ids.append(signal.order_id)
        signals.append(_seen(signal))

    runner = lrvx.Runner(registry, on_signal, threaded=threaded)
    tracker, sink = Tracker(), Sink()
    runner.set_pnl_tracker(tracker)
    runner.set_storage_sink(sink)
    runner.add_strategy(LongThenEmits([sym], emit))
    runner.start()
    try:
        runner.on_trade(sym, 100.0, 1.0, True, T0)
        runner.drain()
        runner.on_order_event(ids[0], int(sym), "buy", "FILLED", order_type="market",
                              fill_qty=2.0, fill_price=100.0, ts_ns=T0 + 1)
        runner.drain()
        runner.on_trade(sym, 100.0, 1.0, True, T0 + 2)
        runner.drain()
    finally:
        runner.stop()
    return signals, hooked


def _backtest_session(emit):
    registry, sym = _registry()
    signals = []
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0)
    runner.set_strategy(LongThenEmits([sym], emit))
    runner.begin_session(lambda signal: signals.append(_seen(signal)))
    for i in range(3):
        runner.session_trade(int(sym), 100.0, 5.0, True, T0 + i)
    runner.end_session()
    return signals


@pytest.mark.parametrize("threaded", [False, True], ids=["sync", "threaded"])
@pytest.mark.parametrize("emit, order_type, flags", EMITTED)
def test_a_live_runner_shows_what_the_order_asks_for(emit, order_type, flags, threaded):
    signals, hooked = _live(emit, threaded)
    assert signals == [("market", PLAIN), (order_type, flags)]
    assert sorted(hooked) == sorted(signals * 2), "the tracker and the sink"


@pytest.mark.parametrize("emit, order_type, flags", EMITTED)
def test_a_backtest_shows_what_the_order_asks_for(emit, order_type, flags):
    assert _backtest_session(emit) == [("market", PLAIN), (order_type, flags)]


# The tracker of a backtest hears of an order when it fills.
@pytest.mark.parametrize("emit, order_type, flags", [
    (lambda s, sym: s.close_position(), "market", ("gtc", True, False)),
    (lambda s, sym: s.limit_buy(101.0, 1.0, tif="ioc"), "limit", ("ioc", False, False)),
], ids=["close-position", "limit-buy-ioc"])
def test_the_pnl_tracker_of_a_backtest_sees_it_too(emit, order_type, flags):
    registry, sym = _registry()
    seen = []

    class Tracker(lrvx.PnLTracker):
        def on_signal(self, signal):
            seen.append(_seen(signal))

    tracker = Tracker()
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0)
    runner.set_strategy(LongThenEmits([sym], emit))
    runner.set_pnl_tracker(tracker)
    runner.run_ohlcv([T0 + i * 60_000_000_000 for i in range(3)], [100.0] * 3, symbol="BTCUSDT")
    assert seen == [("market", PLAIN), (order_type, flags)]


def test_a_new_signal_asks_for_nothing_and_can_be_changed():
    signal = lrvx.Signal()
    assert (signal.time_in_force, signal.reduce_only, signal.post_only) == PLAIN
    signal.time_in_force, signal.reduce_only, signal.post_only = "ioc", True, True
    assert (signal.time_in_force, signal.reduce_only, signal.post_only) == ("ioc", True, True)


# An Order handed to a hook says the same as the signal: the executor of a
# live runner reads it from the C ABI, a listener of a backtest from the C++
# struct.
ORDERS = [pytest.param(lambda s, sym, tif=tif: s.limit_buy(90.0, 1.0, tif=tif),
                       tif, id=tif) for tif in ("gtc", "ioc", "fok", "post_only")]


def test_the_executor_of_a_live_runner_reads_reduce_only():
    registry, sym = _registry()
    seen = []

    class Executor(lrvx.Executor):
        def submit(self, order):
            seen.append((order.order_type, order.side, order.quantity, order.reduce_only))

    class Closes(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            self.market_sell(1.0)
            self.close_position()

    runner = lrvx.Runner(registry, lambda signal: None, threaded=False)
    executor, strategy = Executor(), Closes([sym])
    runner.set_executor(executor)
    runner.add_strategy(strategy)
    runner.seed_position(strategy, sym, 2.0, 100.0)
    runner.start()
    try:
        runner.on_trade(sym, 100.0, 1.0, True, T0)
    finally:
        runner.stop()
    assert seen == [("market", "sell", 1.0, False), ("market", "sell", 2.0, True)]


@pytest.mark.parametrize("emit, tif", ORDERS)
def test_the_executor_of_a_live_runner_reads_the_time_in_force(emit, tif):
    registry, sym = _registry()
    seen = []

    class Executor(lrvx.Executor):
        def submit(self, order):
            seen.append((order.order_type, order.time_in_force))

    class Once(lrvx.Strategy):
        def on_trade(self, ctx, trade):
            emit(self, sym)

    runner = lrvx.Runner(registry, lambda signal: None, threaded=False)
    executor = Executor()
    runner.set_executor(executor)
    runner.add_strategy(Once([sym]))
    runner.start()
    try:
        runner.on_trade(sym, 100.0, 1.0, True, T0)
    finally:
        runner.stop()
    assert seen == [("limit", tif)]


@pytest.mark.parametrize("emit, tif", ORDERS)
def test_a_listener_of_a_backtest_reads_the_time_in_force(emit, tif):
    registry, sym = _registry()
    seen = []

    class Listener(lrvx.ExecutionListener):
        def on_submitted(self, order):
            seen.append((order.order_type, order.time_in_force))

    listener = Listener()
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0)
    runner.set_strategy(LongThenEmits([sym], emit))
    runner.add_execution_listener(listener)
    runner.begin_session(lambda signal: None)
    for i in range(3):
        runner.session_trade(int(sym), 100.0, 5.0, True, T0 + i)
    runner.end_session()
    assert seen == [("market", "gtc"), ("limit", tif)]
