"""Inputs an account or a backtest cannot use are refused or skipped.

Lists of different length in FundingSchedule.tick raise ValueError, a price
that is no mark leaves the last mark in place, and an amount past the fixed
point range (about 92 billion) raises OverflowError that names it. A NaN in the
books of a backtest raises ValueError that names it.
"""
from __future__ import annotations

import math
import re

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
HOUR = 3_600 * SEC
T0 = 1_767_225_600 * SEC
CAPITAL = 100_000.0
RATE = 1.0 / 1024.0
BN = 1e9

BTC, ETH = 1, 2
NO_TIMESTAMP = -(2**63)

NO_MARKS = [math.nan, math.inf, -math.inf, 0.0, -100.0, 1e-9]


# === FundingSchedule.tick ===


def _constant() -> lrvx.FundingSchedule:
    return lrvx.FundingSchedule.constant(8 * HOUR, 0.001)


def _tape() -> lrvx.FundingSchedule:
    entry = lrvx.FundingTapeEntry()
    entry.timestamp_ns, entry.symbol, entry.rate = 8 * HOUR, BTC, 0.001
    return lrvx.FundingSchedule.tape_by_symbol([entry])


@pytest.mark.parametrize("make", [_constant, _tape])
@pytest.mark.parametrize("lengths", [(2, 1, 2), (1, 1, 3), (1, 0, 0), (0, 4, 0)])
def test_funding_lists_of_different_length(make, lengths) -> None:  # noqa: ANN001
    schedule = make()
    schedule.tick(HOUR, [BTC], [2.0], [50_000.0])
    before = schedule.last_tick_ns()

    symbols, positions, marks = lengths
    with pytest.raises(ValueError) as error:
        schedule.tick(9 * HOUR, [BTC] * symbols, [2.0] * positions, [50_000.0] * marks)
    numbers = [int(n) for n in re.findall(r"\d+", str(error.value))]
    assert all(numbers.count(n) >= lengths.count(n) for n in lengths), error.value
    assert schedule.last_tick_ns() == before

    (payment,) = schedule.tick(9 * HOUR, [BTC], [2.0], [50_000.0])
    assert abs(payment.amount) == pytest.approx(100.0)  # 2 x 50 000 x 0.001


# === A price that is no mark ===


def _engine_with_account() -> tuple[lrvx.LiquidationEngine, lrvx.Account]:
    """A cross account with 1 000: long 1 BTC at 1 000, short 1 ETH at 500."""
    engine = lrvx.LiquidationEngine()
    engine.add_tier(0.0, 0.01)
    account = lrvx.Account(7, 1_000.0)
    account.open_position(BTC, 1.0, 1_000.0)
    account.open_position(ETH, -1.0, 500.0)
    engine.attach_account(account)
    engine.on_marks([(BTC, 900.0), (ETH, 450.0)], 5 * SEC)
    return engine, account


def _state(account: lrvx.Account) -> tuple:
    return (account.equity(), account.total_unrealised_pnl(), account.position_count(),
            [(account.mark_for(s), account.mark_ts_for(s)) for s in (BTC, ETH)])


@pytest.mark.parametrize("bad", NO_MARKS)
def test_no_mark_leaves_the_account_alone(bad) -> None:  # noqa: ANN001
    engine, account = _engine_with_account()
    marked = [(900.0, 5 * SEC), (450.0, 5 * SEC)]
    assert _state(account) == (1_000.0, -50.0, 2, marked)

    for symbol in (BTC, ETH):
        assert not any(engine.on_mark(symbol, bad).values())
        account.set_mark(symbol, bad, 6 * SEC)
    assert _state(account) == (1_000.0, -50.0, 2, marked)
    assert account.has_stale_marks(7 * SEC, SEC)

    # The good pair of a list counts, the other leg keeps its mark.
    engine.on_marks([(BTC, bad), (ETH, 460.0)], 8 * SEC)
    assert _state(account) == (1_000.0, -60.0, 2, [(900.0, 5 * SEC), (460.0, 8 * SEC)])

    # 1 000 - 990 + 40 is below the maintenance margin of 1 % of 470.
    assert engine.on_marks([(ETH, bad), (BTC, 10.0)], 9 * SEC)["liquidations_count"] == 0
    assert engine.on_marks([(ETH, 1_010.0), (BTC, 10.0)], 9 * SEC)["liquidations_count"] > 0


@pytest.mark.parametrize("bad", NO_MARKS)
def test_an_account_that_never_had_a_mark_has_none(bad) -> None:  # noqa: ANN001
    account = lrvx.Account(7, 1_000.0)
    account.open_position(BTC, 1.0, 1_000.0)
    account.set_mark(BTC, bad, 5 * SEC)
    assert account.mark_for(BTC) == 0.0
    assert account.mark_ts_for(BTC) == NO_TIMESTAMP


# === Amounts past the range ===


def _books(capital: float = CAPITAL, fee: float = 0.0) -> lrvx.BacktestResult:
    return lrvx.BacktestResult(initial_capital=capital, use_percentage_fee=False,
                               fixed_fee_per_trade=fee)


def _bought(quantity: float, price: float, fee: float = 0.0, fills: int = 1) -> dict:
    books = _books(fee=fee)
    for order in range(fills):
        books.record_fill(order + 1, BTC, "buy", price, quantity, T0)
    return books.stats()


@pytest.mark.parametrize(("words", "past", "inside"), [
    ("the initial capital", lambda: _books(1e11),
     lambda: _books(9e10).stats()["final_equity"] == 9e10),
    ("the value of a position", lambda: _bought(100.0, BN),
     lambda: _bought(92.0, BN)["final_equity"] == CAPITAL),
    ("the size of a position", lambda: _bought(5e10, 0.01, fills=2),
     lambda: _bought(4.5e10, 0.01, fills=2)["final_equity"] == CAPITAL),
    ("the size of a fill", lambda: _bought(1e11, 0.01),
     lambda: _bought(9e10, 0.01)["final_equity"] == CAPITAL),
    ("the price of a fill", lambda: _bought(0.01, 1e11),
     lambda: _bought(0.01, 9e10)["final_equity"] == CAPITAL),
    ("a fee", lambda: _bought(1.0, 1.0, 1e11),
     lambda: _bought(1.0, 1.0, 9e10)["total_fees"] == 9e10),
], ids=["capital", "value", "position size", "size", "price", "fee"])
def test_a_result_names_the_amount_that_does_not_fit(words, past, inside) -> None:  # noqa: ANN001
    with pytest.raises(OverflowError, match=f"^backtest: {words} does not fit: "):
        past()
    assert inside()


@pytest.mark.parametrize(("words", "give"), [
    ("the price of a fill", lambda books, x: books.record_fill(2, ETH, "buy", x, 1e-8, T0)),
    ("the size of a fill", lambda books, x: books.record_fill(2, ETH, "buy", 1e-8, x, T0)),
    ("the size of a fill", lambda books, x: books.record_fill(2, BTC, "sell", 1e-8, x, T0)),
    ("a mark price", lambda books, x: books.mark_price(BTC, x)),
], ids=["price", "size", "size of a turn", "mark"])
@pytest.mark.parametrize(("bad", "error", "says"), [
    (1e11, OverflowError, "does not fit: "),
    (-1e11, OverflowError, "does not fit: "),
    (math.inf, OverflowError, "does not fit: "),
    (math.nan, ValueError, "is not a number"),
])
def test_an_input_that_is_refused_changes_nothing(
        words, give, bad, error, says) -> None:  # noqa: ANN001
    books, clean = _books(fee=1.0), _books(fee=1.0)
    for each in (books, clean):
        each.record_fill(1, BTC, "buy", 1.0, 0.5, T0)
        each.mark_price(BTC, 2.0)
    before = books.stats()
    assert before["unrealized_pnl"] == 0.5

    with pytest.raises(error, match=f"^backtest: {words} {says}"):
        give(books, bad)
    assert books.stats() == before
    (position,) = books.open_positions()
    assert (position["quantity"], position["mark_price"]) == (0.5, 2.0)

    for each in (books, clean):
        give(each, 4.0)
    assert books.stats() == clean.stats() != before
    assert books.open_positions().tolist() == clean.open_positions().tolist()
    give(books, 9e10)


def _bought_at(maker: bool = False, **fees) -> float:  # noqa: ANN003
    """The fee of 4 at 256, a fill of 1 024."""
    books = lrvx.BacktestResult(**fees)
    books.record_fill(1, BTC, "buy", 256.0, 4.0, T0, is_maker=maker)
    return books.stats()["total_fees"]


@pytest.mark.parametrize(("words", "maker", "fees"), [
    ("the initial capital", False, {"initial_capital": math.nan}),
    ("a fee", False, {"fee_rate": math.nan}),
    ("a fee", True, {"maker_fee_rate": math.nan}),
    ("a fee", False, {"taker_fee_rate": math.nan}),
    ("a fee", False, {"use_percentage_fee": False, "fixed_fee_per_trade": math.nan}),
], ids=["capital", "flat", "maker", "taker", "fixed"])
def test_a_result_names_the_amount_that_is_nan(words, maker, fees) -> None:  # noqa: ANN001
    with pytest.raises(ValueError, match=f"^backtest: {words} is not a number"):
        _bought_at(maker, **fees)


@pytest.mark.parametrize(("maker", "fees"), [
    (True, {"fee_rate": RATE, "taker_fee_rate": math.nan}),
    (False, {"fee_rate": RATE, "maker_fee_rate": math.nan}),
    (False, {"fee_rate": math.nan, "maker_fee_rate": RATE, "taker_fee_rate": RATE}),
    (False, {"fee_rate": math.nan, "use_percentage_fee": False, "fixed_fee_per_trade": 1.0}),
], ids=["taker", "maker", "flat", "flat next to fixed"])
def test_a_rate_that_is_not_used_may_be_nan(maker, fees) -> None:  # noqa: ANN001
    assert _bought_at(maker, **fees) == 1.0


class _Turns(lrvx.Strategy):
    """Buys on the first record, sells on the second, and so on."""

    def __init__(self, symbol, quantity: float) -> None:  # noqa: ANN001
        super().__init__([symbol])
        self.quantity = quantity
        self.seen = 0

    def _turn(self) -> None:
        self.seen += 1
        (self.market_buy if self.seen % 2 else self.market_sell)(self.quantity)

    def on_trade(self, ctx, trade) -> None:  # noqa: ANN001
        self._turn()

    def on_bar(self, ctx, bar) -> None:  # noqa: ANN001
        self._turn()


def _runner(capital: float = CAPITAL, fee_rate: float = 0.0):  # noqa: ANN202
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("sim", "BTCIDR", tick_size=1.0)
    return lrvx.BacktestRunner(registry, fee_rate=fee_rate, initial_capital=capital), symbol


def _run(runner, symbol, quantity: float, prices: list[float]) -> dict:  # noqa: ANN001
    runner.set_strategy(_Turns(symbol, quantity))
    ts = T0 + np.arange(len(prices), dtype=np.int64) * SEC
    return runner.run_ohlcv(ts, np.array(prices), "BTCIDR")


@pytest.mark.parametrize(("words", "quantity", "prices"), [
    ("value", 100.0, [BN, 1.1 * BN]),
    # +5e10, -5e10, +5e10: each trade fits, the gains together do not.
    ("gross profit", 40.0, [BN, 2.25 * BN, 2.25 * BN, BN, BN, 2.25 * BN]),
], ids=["the run", "its stats"])
def test_a_runner_runs_again_after_an_amount_that_does_not_fit(
        words, quantity, prices) -> None:  # noqa: ANN001
    runner, symbol = _runner()
    sane = [2.0, [BN, 1.01 * BN]]
    for _ in range(2):
        with pytest.raises(OverflowError, match=words):
            _run(runner, symbol, quantity, prices)
        stats = _run(runner, symbol, *sane)
        assert stats["net_pnl"] == 20_000_000.0
        assert stats["final_capital"] == CAPITAL + 20_000_000.0
        assert stats["total_trades"] == 1
        assert stats == _run(*_runner(), *sane)
        assert runner.equity_curve()["equity"].tolist() == [CAPITAL + 20_000_000.0]


def test_a_runner_with_a_capital_that_does_not_fit() -> None:
    with pytest.raises(OverflowError, match="initial capital"):
        _run(*_runner(1e11), 1.0, [100.0, 101.0])


@pytest.mark.parametrize(("words", "inputs"), [
    ("the initial capital", {"capital": math.nan}),
    ("a fee", {"fee_rate": math.nan}),
], ids=["capital", "fee"])
def test_a_runner_with_a_nan(words, inputs) -> None:  # noqa: ANN001
    runner, symbol = _runner(**inputs)
    with pytest.raises(ValueError, match=f"^backtest: {words} is not a number"):
        _run(runner, symbol, 1.0, [100.0, 101.0])


def test_a_runner_that_does_not_trade_may_have_a_nan_fee_rate() -> None:
    runner, symbol = _runner(fee_rate=math.nan)
    runner.set_strategy(lrvx.Strategy([symbol]))
    stats = runner.run_ohlcv(np.array([T0]), np.array([100.0]), "BTCIDR")
    assert (stats["total_fees"], stats["final_capital"]) == (0.0, CAPITAL)


def test_a_runner_without_a_fee_closes_at_any_value() -> None:
    trip = [1e6, [90_000.0, 95_000.0]]  # the close is a fill of 95 billion
    stats = _run(*_runner(), *trip)
    assert (stats["net_pnl"], stats["total_fees"]) == (5e9, 0.0)


def test_a_runner_with_a_fee_needs_the_value_of_a_close() -> None:
    with pytest.raises(OverflowError, match="^backtest: the value of a fill does not fit: "):
        _run(*_runner(fee_rate=RATE), 1e6, [90_000.0, 95_000.0])


def test_a_grid_search_hands_the_error_over() -> None:
    def search(quantities: list[float]) -> list[dict]:
        grid = lrvx.GridSearch()
        grid.add_axis(quantities)
        grid.set_factory(lambda params: _run(*_runner(), params[0], [BN, 1.01 * BN]))
        return grid.run()

    with pytest.raises(OverflowError, match="value"):
        search([1.0, 100.0, 2.0])
    assert [r["stats"]["net_pnl"] for r in search([1.0, 90.0])] == [1e7, 9e8]


def test_a_walk_forward_hands_the_error_over() -> None:
    def walk(quantity: float) -> list[dict]:
        registry = lrvx.SymbolRegistry()
        symbol = registry.add_symbol("sim", "BTCIDR", tick_size=1.0)
        walker = lrvx.WalkForwardRunner(registry, fee_rate=0.0, initial_capital=CAPITAL,
                                        mode="sliding", train_size=3, test_size=3, step=3)
        walker.set_strategy_factory(lambda _fold: _Turns(symbol, quantity))
        start = T0 + np.arange(6, dtype=np.int64) * 60 * SEC
        prices = np.array([1.0, 1.0, 1.01, 1.0, 1.0, 1.01]) * BN
        return walker.run_bars(start, start + 60 * SEC, prices, prices, prices, prices,
                               np.full(6, 1e6), symbol="BTCIDR")

    with pytest.raises(OverflowError, match="value"):
        walk(100.0)
    # Bought at the open of the second bar, sold at the open of the third.
    (fold,) = walk(90.0)
    assert fold["train_stats"]["net_pnl"] == 9e8
    assert fold["test_stats"]["net_pnl"] == 9e8
