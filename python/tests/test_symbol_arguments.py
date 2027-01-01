"""Every way to name a symbol, in every method of a strategy or a backtest that takes one.

Two exchanges list BTCUSDT. The name alone is then refused with E_SYM_002, and
the exchange with the name, the id and the Symbol all mean the same symbol.
"""
from __future__ import annotations

from collections.abc import Callable
from pathlib import Path

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC
BINANCE, BYBIT, ETH, SOL = 1, 2, 3, 4
AMBIGUOUS = ("Symbol 'BTCUSDT' names more than one symbol: "
             "binance:BTCUSDT (id 1), bybit:BTCUSDT (id 2). "
             "Pass the name with its exchange, or the id.")


def _registry() -> lrvx.SymbolRegistry:
    registry = lrvx.SymbolRegistry()
    for exchange, name in (("binance", "BTCUSDT"), ("bybit", "BTCUSDT"), ("bybit", "ETHUSDT"),
                           ("okx", "SOLUSDT")):
        registry.add_symbol(exchange, name, 0.01)
    return registry


def _bybit_symbol() -> lrvx.Symbol:
    symbol = lrvx.SymbolRegistry()
    symbol.add_symbol("binance", "BTCUSDT", 0.01)
    return symbol.add_symbol("bybit", "BTCUSDT", 0.01)


# Each of them is the BTCUSDT of bybit.
SPELLINGS = {"exchange:name": "bybit:BTCUSDT", "id": BYBIT, "numpy id": np.uint32(BYBIT),
             "Symbol": _bybit_symbol()}

ORDERS: dict[str, tuple] = {
    "market_buy": (1.0,),
    "market_sell": (1.0,),
    "limit_buy": (90.0, 1.0),
    "limit_sell": (110.0, 1.0),
    "stop_market": ("sell", 90.0, 1.0),
    "stop_limit": ("sell", 90.0, 89.0, 1.0),
    "take_profit_market": ("sell", 110.0, 1.0),
    "take_profit_limit": ("sell", 110.0, 109.0, 1.0),
    "trailing_stop": ("sell", 5.0, 1.0),
    "trailing_stop_percent": ("sell", 100, 1.0),
    "close_position": (),
    "cancel_all_orders": (),
}

# What each answers for the BTCUSDT of bybit after _feed().
QUERIES: dict[str, object] = {
    "position": 2.0,
    "pos": 2.0,
    "last_price": 200.5,
    "best_bid": 200.0,
    "best_ask": 201.0,
    "mid_price": 200.5,
    "entry_price": 199.0,
    "bars_in_position": 2,
}


class Quiet(lrvx.Strategy):
    pass


def _feed(runner: lrvx.Runner, strategy: lrvx.Strategy) -> None:
    """Every query answers differently for each symbol."""
    for symbol in (BINANCE, BYBIT, ETH):
        price = 100.0 * symbol
        runner.on_book_snapshot(symbol, [price], [1.0], [price + 1], [1.0], T0)
        runner.on_trade(symbol, price + 0.5, 1.0, True, T0)
        runner.seed_position(strategy, symbol, float(symbol), price - 1)
        for _ in range(symbol):
            runner.on_bar(symbol, *[price + 0.5] * 4)


@pytest.fixture
def strategy() -> Quiet:
    """Runs on a live runner. `signals` holds the symbol of every signal."""
    made = Quiet([BINANCE, BYBIT, ETH])
    made.signals = []
    made.runner = lrvx.Runner(_registry(), lambda signal: made.signals.append(signal.symbol))
    made.runner.add_strategy(made)
    made.runner.start()
    _feed(made.runner, made)
    return made


def test_the_lists_name_every_method_that_takes_a_symbol() -> None:
    def takes_a_symbol(method: str) -> bool:
        doc = getattr(lrvx.Strategy, method).__doc__ or ""
        return "symbol: str | " in doc.splitlines()[0] if doc else False

    assert {m for m in dir(lrvx.Strategy) if takes_a_symbol(m)} == {*ORDERS, *QUERIES, "ctx"}


@pytest.mark.parametrize("spelling", SPELLINGS)
@pytest.mark.parametrize("method", ORDERS)
def test_an_order_goes_to_the_symbol_named(strategy: Quiet, method: str, spelling: str) -> None:
    getattr(strategy, method)(*ORDERS[method], symbol=SPELLINGS[spelling])
    getattr(strategy, method)(*ORDERS[method], symbol="ETHUSDT")
    getattr(strategy, method)(*ORDERS[method])
    assert strategy.signals == [BYBIT, ETH, BINANCE]


@pytest.mark.parametrize("spelling", SPELLINGS)
def test_a_query_answers_for_the_symbol_named(strategy: Quiet, spelling: str) -> None:
    symbol = SPELLINGS[spelling]
    assert {q: getattr(strategy, q)(symbol) for q in QUERIES} == QUERIES
    ctx = strategy.ctx(symbol)
    assert (ctx.symbol_id, ctx.position, ctx.last_trade_price) == (BYBIT, 2.0, 200.5)


@pytest.mark.parametrize("method", [*ORDERS, *QUERIES, "ctx"])
def test_a_name_that_does_not_say_which_is_refused(strategy: Quiet, method: str) -> None:
    """SOLUSDT is registered, and the strategy was not created for it."""
    call = getattr(strategy, method)
    with pytest.raises(lrvx.LrvxError) as refused:
        call(*ORDERS.get(method, ()), symbol="BTCUSDT")
    assert refused.value.code == "E_SYM_002"
    assert AMBIGUOUS in str(refused.value)

    for unknown in ("NOPE", "okx:BTCUSDT", "bybit:NOPE", "SOLUSDT", "okx:SOLUSDT", ""):
        with pytest.raises(lrvx.LrvxError) as refused:
            call(*ORDERS.get(method, ()), symbol=unknown)
        assert refused.value.code == "E_SYM_001"
        assert f"'{unknown}'" in str(refused.value)
    assert strategy.signals == []


def test_the_context_of_a_symbol_the_strategy_does_not_watch(strategy: Quiet) -> None:
    ctx = strategy.ctx(SOL)
    assert (ctx.symbol_id, ctx.symbol, ctx.position, ctx.best_bid) == (SOL, "SOLUSDT", 0.0, None)


def test_a_name_is_ambiguous_only_among_the_symbols_of_the_strategy() -> None:
    signals: list[int] = []
    strategy = Quiet([BYBIT, ETH])
    runner = lrvx.Runner(_registry(), lambda signal: signals.append(signal.symbol))
    runner.add_strategy(strategy)
    runner.start()
    strategy.market_buy(1.0, "BTCUSDT")
    assert signals == [BYBIT]


class Records(lrvx.Strategy):
    def __init__(self, symbols, seen: set[int]) -> None:
        super().__init__(symbols)
        self.seen = seen

    def on_trade(self, ctx, trade) -> None:
        self.seen.add(trade.symbol)

    def on_bar(self, ctx, bar) -> None:
        self.seen.add(bar.symbol)


N = 6
TS = T0 + np.arange(N, dtype=np.int64) * SEC
PX = np.linspace(100.0, 105.0, N)
BARS = (TS, TS + SEC, PX, PX, PX, PX, PX)


@pytest.fixture(scope="module")
def files(tmp_path_factory) -> dict[str, str]:
    """A CSV, and a tape with trades of both BTCUSDT."""
    folder: Path = tmp_path_factory.mktemp("data")
    csv = folder / "bars.csv"
    rows = [f"{t},{p},{p},{p},{p},1" for t, p in zip(TS, PX)]
    csv.write_text("\n".join(["timestamp,open,high,low,close,volume", *rows]) + "\n")
    tape = folder / "tape"
    hook = lrvx.BinaryLogRecorderHook(str(tape), exchange_name="test")
    for symbol in (BINANCE, BYBIT):
        hook.add_symbol(symbol, "BTCUSDT")
    recorder = lrvx.Runner(_registry(), lambda signal: None)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    for t, p in zip(TS, PX):
        for symbol in (BINANCE, BYBIT):
            recorder.on_trade(symbol, p, 1.0, True, int(t))
    recorder.stop()
    hook.close()
    return {"csv": str(csv), "tape": str(tape)}


def _backtest(call: Callable) -> Callable:
    def run(files: dict[str, str], symbol) -> set[int]:
        seen: set[int] = set()
        runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
        runner.set_strategy(Records([BINANCE, BYBIT], seen))
        call(runner, files, symbol)
        return seen
    return run


def _walk_forward(call: Callable) -> Callable:
    def run(files: dict[str, str], symbol) -> set[int]:
        seen: set[int] = set()
        runner = lrvx.WalkForwardRunner(_registry(), 0.0, 10_000.0, mode="sliding",
                                        train_size=2, test_size=2, step=2)
        runner.set_strategy_factory(lambda fold: Records([BINANCE, BYBIT], seen))
        call(runner, files, symbol)
        return seen
    return run


BACKTESTS = {
    "run_csv": _backtest(lambda r, f, s: r.run_csv(f["csv"], symbol=s)),
    "run_ohlcv": _backtest(lambda r, f, s: r.run_ohlcv(TS, PX, symbol=s)),
    "run_bars": _backtest(lambda r, f, s: r.run_bars(*BARS, symbol=s)),
    "run_tape_bars": _backtest(
        lambda r, f, s: r.run_tape_bars(f["tape"], interval_seconds=2, symbol=s)),
    "walk-forward run_csv": _walk_forward(lambda r, f, s: r.run_csv(f["csv"], symbol=s)),
    "walk-forward run_bars": _walk_forward(lambda r, f, s: r.run_bars(*BARS, symbol=s)),
}


@pytest.mark.parametrize("spelling", SPELLINGS)
@pytest.mark.parametrize("run", BACKTESTS)
def test_a_backtest_runs_on_the_symbol_named(files, run: str, spelling: str) -> None:
    assert BACKTESTS[run](files, SPELLINGS[spelling]) == {BYBIT}


@pytest.mark.parametrize("run", BACKTESTS)
def test_a_backtest_refuses_a_name_that_does_not_say_which(files, run: str) -> None:
    with pytest.raises(lrvx.LrvxError) as refused:
        BACKTESTS[run](files, "BTCUSDT")
    assert refused.value.code == "E_SYM_002"
    assert AMBIGUOUS in str(refused.value)

    for unknown in ("NOPE", "okx:BTCUSDT", 77):
        with pytest.raises(lrvx.LrvxError, match=str(unknown)) as refused:
            BACKTESTS[run](files, unknown)
        assert refused.value.code == "E_SYM_001"


class Hears(lrvx.Strategy):
    """The symbol of every callback, and the positions."""

    def __init__(self) -> None:
        super().__init__([BINANCE, BYBIT])
        self.heard: list[int] = []

    def hear(self, ctx, *event) -> None:
        self.heard.append(ctx.symbol_id)

    on_trade = on_book_update = on_bar = on_order_update = hear


def _live(call: Callable) -> Callable:
    def run(files: dict[str, str], symbol) -> set[int]:
        strategy = Hears()
        runner = lrvx.Runner(_registry(), None)
        runner.add_strategy(strategy)
        runner.start()
        call(runner, files, symbol)
        runner.stop()
        return {*strategy.heard}
    return run


def _touch(runner: lrvx.Runner, files: dict[str, str], symbol) -> None:
    runner.on_book_top(symbol, (100.0, 1.0), (101.0, 1.0))
    # A touch alone calls nobody of Hears: the trades tell where it went.
    for watched in (BINANCE, BYBIT):
        if runner.watcher.best_bid(watched) == 100.0:
            runner.on_trade(watched, 100.0, 1.0, True)


def _correct(runner: lrvx.Runner, files: dict[str, str], symbol) -> None:
    runner.correct_position(runner.watcher, symbol, 3.0)
    for watched in (BINANCE, BYBIT):
        if runner.watcher.position(watched) == 3.0:
            runner.on_trade(watched, 100.0, 1.0, True)


def _seed(runner: lrvx.Runner, files: dict[str, str], symbol) -> None:
    runner.seed_position(runner.watcher, symbol, 3.0)
    for watched in (BINANCE, BYBIT):
        if runner.watcher.position(watched) == 3.0:
            runner.on_trade(watched, 100.0, 1.0, True)


def _watched(call: Callable) -> Callable:
    """For a call that no callback tells of: `call` finds the strategy as runner.watcher."""
    def run(files: dict[str, str], symbol) -> set[int]:
        strategy = Hears()

        class Watched(lrvx.Runner):
            watcher = strategy

        runner = Watched(_registry(), None)
        runner.add_strategy(strategy)
        runner.start()
        call(runner, files, symbol)
        return {*strategy.heard}
    return run


def _session(call: Callable) -> Callable:
    def run(files: dict[str, str], symbol) -> set[int]:
        strategy = Hears()
        runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
        runner.set_strategy(strategy)
        runner.begin_session()
        call(runner, symbol)
        runner.end_session()
        return {*strategy.heard}
    return run


def _slippage(files: dict[str, str], symbol) -> set[int]:
    """The symbol whose market order fills off the touch."""
    runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
    runner.set_symbol_slippage(symbol, "fixed_bps", bps=100.0)
    strategy = Hears()
    runner.set_strategy(strategy)
    runner.begin_session()
    for traded in (BINANCE, BYBIT):
        runner.session_trade(traded, 100.0, 1.0, True, T0)
        strategy.market_buy(1.0, traded)
        runner.session_trade(traded, 100.0, 1.0, True, T0 + 1)
    runner.end_session()
    return {int(f["symbol"]) for f in runner.session_fills_list() if f["price"] > 100.5}


FEEDS = {
    "on_trade": _live(lambda r, f, s: r.on_trade(s, 100.0, 1.0, True)),
    "on_book_snapshot": _live(
        lambda r, f, s: r.on_book_snapshot(s, [100.0], [1.0], [101.0], [1.0])),
    "on_book_top": _watched(_touch),
    "on_bar": _live(lambda r, f, s: r.on_bar(s, 100.0, 100.0, 100.0, 100.0)),
    "on_order_event": _live(lambda r, f, s: r.on_order_event(7, s, "buy", "ACCEPTED")),
    "seed_position": _watched(_seed),
    "correct_position": _watched(_correct),
    "replay_tape": _live(lambda r, f, s: r.replay_tape(
        f["tape"], lrvx.SimulatedExecutor(), tape_symbol_id=BINANCE, symbol=s)),
    "session_trade": _session(lambda r, s: r.session_trade(s, 100.0, 1.0, True, T0)),
    "session_book_snapshot": _session(
        lambda r, s: r.session_book_snapshot(s, [(100.0, 1.0)], [(101.0, 1.0)], T0)),
    "set_symbol_slippage": _slippage,
}


@pytest.mark.parametrize("spelling", SPELLINGS)
@pytest.mark.parametrize("feed", FEEDS)
def test_what_a_runner_is_told_is_about_the_symbol_named(files, feed: str, spelling: str) -> None:
    assert FEEDS[feed](files, SPELLINGS[spelling]) == {BYBIT}


@pytest.mark.parametrize("feed", FEEDS)
def test_a_runner_refuses_a_name_that_does_not_say_which(files, feed: str) -> None:
    for name, code in (("BTCUSDT", "E_SYM_002"), ("NOPE", "E_SYM_001"),
                       ("okx:BTCUSDT", "E_SYM_001"), ("", "E_SYM_001")):
        with pytest.raises(lrvx.LrvxError) as refused:
            FEEDS[feed](files, name)
        assert refused.value.code == code
        assert f"'{name}'" in str(refused.value)


def test_bars_on_the_ticks_of_a_tape(files) -> None:
    """The bars are of the symbol named, the ticks of both."""
    bars: set[int] = set()

    class Bars(lrvx.Strategy):
        def on_bar(self, ctx, bar) -> None:
            bars.add(bar.symbol)

    for symbol in SPELLINGS.values():
        bars.clear()
        runner = lrvx.BacktestRunner(_registry(), 0.0, 10_000.0)
        runner.set_strategy(Bars([BINANCE, BYBIT]))
        runner.run_tape_bars_on_ticks(files["tape"], interval_seconds=2, symbol=symbol)
        assert bars == {BYBIT}
    with pytest.raises(lrvx.LrvxError) as refused:
        runner.run_tape_bars_on_ticks(files["tape"], interval_seconds=2, symbol="BTCUSDT")
    assert refused.value.code == "E_SYM_002"
