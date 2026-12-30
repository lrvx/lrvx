"""An ``lrvx.Executor`` that leaves a method out.

``submit`` is required. A signal that needs another method the executor does not
define is refused with ``unsupported_by_executor``: the executor is sent nothing
and the order stays on record, so a later action on it is still possible.
``cancel_all`` falls back on ``cancel``, one call for each order of the symbol.
"""
from __future__ import annotations

from collections.abc import Callable, Iterator

import pytest

import lrvx

LEVEL_WARN = 1
BTC = 1


def _executor(*methods: str) -> lrvx.Executor:
    """An executor with submit() and these methods. `calls` holds what it was sent."""
    calls: list[tuple] = []

    def submit(self, order) -> None:
        calls.append(("submit", order.id))

    def cancel(self, order_id) -> None:
        calls.append(("cancel", order_id))

    def cancel_all(self, symbol) -> None:
        calls.append(("cancel_all", int(symbol)))

    def replace(self, order_id, order) -> None:
        calls.append(("replace", order_id, order.price, order.quantity))

    known = {"cancel": cancel, "cancel_all": cancel_all, "replace": replace}
    made = type("Partial", (lrvx.Executor,),
                {"submit": submit, **{name: known[name] for name in methods}})()
    made.calls = calls
    return made


def _registry() -> lrvx.SymbolRegistry:
    registry = lrvx.SymbolRegistry()
    registry.add_symbol("test", "BTC", 0.01)
    registry.add_symbol("test", "ETH", 0.01)
    return registry


class Acts(lrvx.Strategy):
    """Takes the next of `steps` on every trade and keeps lrvx.last_error() of it."""

    def __init__(self, *steps: Callable[[Acts], object]) -> None:
        super().__init__([1, 2])
        self.steps = steps
        self.ids: list[int] = []
        self.errors: list[str] = []

    def on_trade(self, ctx, trade) -> None:
        self.steps[len(self.errors)](self)
        self.errors.append(lrvx.last_error() or "")


def _buy(symbol: str = "BTC") -> Callable[[Acts], object]:
    return lambda s: s.ids.append(s.limit_buy(90.0, 1.0, symbol))


def _cancel(n: int) -> Callable[[Acts], object]:
    return lambda s: s.cancel_order(s.ids[n])


def _modify(n: int) -> Callable[[Acts], object]:
    return lambda s: s.modify_order(s.ids[n], 91.0, 2.0)


def _cancel_all(symbol: str = "BTC") -> Callable[[Acts], object]:
    return lambda s: s.cancel_all_orders(symbol)


def _live(threaded: bool) -> Callable[..., None]:
    def run(strategy: Acts, executor: lrvx.Executor, attach=None,
            on_signal=lambda signal: None) -> None:
        runner = lrvx.Runner(_registry(), on_signal, threaded=threaded)
        runner.add_strategy(strategy)
        runner.set_executor(executor)
        if attach is not None:
            attach(runner)
        runner.start()
        for i in range(len(strategy.steps)):
            runner.on_trade(BTC, 100.0, 1.0, True, i + 1)
        runner.drain()
        runner.stop()
    return run


def _backtest(strategy: Acts, executor: lrvx.Executor) -> None:
    runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
    runner.set_strategy(strategy)
    runner.set_executor(executor)
    n = len(strategy.steps)
    runner.run_ohlcv(list(range(1, n + 1)), [100.0] * n, symbol="BTC")


RUNS = {"synchronous": _live(False), "threaded": _live(True), "backtest": _backtest}


@pytest.fixture(params=RUNS)
def run(request) -> Callable[..., None]:
    return RUNS[request.param]


@pytest.fixture
def log() -> Iterator[list[tuple[int, str]]]:
    lines: list[tuple[int, str]] = []
    lrvx.set_log_callback(lambda level, message: lines.append((int(level), message)))
    yield lines
    lrvx.set_log_callback(None)


@pytest.mark.parametrize("make", [lambda: lrvx.Runner(_registry(), None),
                                  lambda: lrvx.Runner(_registry(), None, threaded=True),
                                  lambda: lrvx.BacktestRunner(_registry(), 0.0, 1.0)],
                         ids=["synchronous", "threaded", "backtest"])
def test_an_executor_without_submit_is_refused(make: Callable) -> None:
    class CancelsOnly(lrvx.Executor):
        def cancel(self, order_id) -> None:
            pass

    with pytest.raises(TypeError, match=r"submit\(order\)"):
        make().set_executor(CancelsOnly())


@pytest.mark.parametrize("act, method", [(_cancel(0), "cancel"), (_modify(0), "replace"),
                                         (_cancel_all(), "cancel")],
                         ids=["cancel", "modify", "cancel_all"])
def test_the_strategy_is_told_and_the_executor_is_not_called(run, act, method) -> None:
    executor = _executor()
    strategy = Acts(_buy(), act)
    run(strategy, executor)
    assert strategy.errors[0] == ""
    assert "[unsupported_by_executor]" in strategy.errors[1]
    assert f"does not implement {method})" in strategy.errors[1]
    assert executor.calls == [("submit", strategy.ids[0])]


def test_the_order_is_modified_after_a_refused_cancel(run) -> None:
    executor = _executor("replace")
    strategy = Acts(_buy(), _cancel(0), _cancel_all(), _modify(0))
    run(strategy, executor)
    order = strategy.ids[0]
    assert ["[unsupported_by_executor]" in e for e in strategy.errors] == \
        [False, True, True, False]
    assert strategy.errors[3] == ""
    assert executor.calls == [("submit", order), ("replace", order, 91.0, 2.0)]


def test_the_order_is_canceled_after_a_refused_modify(run) -> None:
    """By cancel_all, which goes over the orders on record."""
    executor = _executor("cancel")
    strategy = Acts(_buy(), _modify(0), _cancel_all())
    run(strategy, executor)
    order = strategy.ids[0]
    assert "does not implement replace)" in strategy.errors[1]
    assert strategy.errors[2] == ""
    assert executor.calls == [("submit", order), ("cancel", order)]


def test_cancel_all_is_a_cancel_for_each_order_of_the_symbol(run) -> None:
    executor = _executor("cancel")
    buys = [_buy("BTC" if i % 5 else "ETH") for i in range(20)]
    strategy = Acts(*buys, _cancel(7), _cancel_all(), _cancel_all(), _cancel_all("ETH"))
    run(strategy, executor)
    ids = strategy.ids
    assert ids == sorted(ids)
    btc = [order for i, order in enumerate(ids) if i % 5 and i != 7]
    assert executor.calls[len(ids):] == \
        [("cancel", order) for order in (ids[7], *btc, *ids[::5])]
    assert strategy.errors == [""] * len(strategy.steps)


def test_cancel_all_of_the_executor_is_preferred(run) -> None:
    executor = _executor("cancel", "cancel_all")
    strategy = Acts(_buy(), _buy(), _cancel_all())
    run(strategy, executor)
    assert executor.calls[2:] == [("cancel_all", BTC)]


@pytest.mark.parametrize("threaded", [False, True])
def test_everything_but_the_executor_sees_the_signal(threaded: bool, log) -> None:
    observed: dict[str, list[tuple]] = {"on_signal": [], "pnl": [], "storage": []}

    def note(name: str) -> Callable:
        return lambda signal: observed[name].append((signal.order_id, signal.order_type))

    class Pnl(lrvx.PnLTracker):
        def on_signal(self, signal) -> None:
            note("pnl")(signal)

    class Storage(lrvx.StorageSink):
        def store(self, signal) -> None:
            note("storage")(signal)

    def attach(runner: lrvx.Runner) -> None:
        runner.set_pnl_tracker(Pnl())
        runner.set_storage_sink(Storage())

    executor = _executor()
    strategy = Acts(_buy(), _cancel(0), _modify(0), _cancel_all())
    RUNS["threaded" if threaded else "synchronous"](
        strategy, executor, attach, note("on_signal"))
    order = strategy.ids[0]
    expected = [(order, "limit"), (order, "cancel"), (order, "modify"), (0, "cancel_all")]
    assert observed == {name: expected for name in observed}
    assert executor.calls == [("submit", order)]
    assert [(level, "unsupported_by_executor" in message) for level, message in log] == \
        [(LEVEL_WARN, True)] * 3
