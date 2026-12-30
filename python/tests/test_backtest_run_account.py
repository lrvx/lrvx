"""A BacktestRunner run on a VenueStack keeps the stack's account.

The run books its fills, fees and funding in the account and liquidates it
when it is under water. set_venue_stack(stack, track_account=False) leaves the
account alone.

The numbers are worked out by hand from the profile: 4 bps for a taker, and a
maintenance margin of 0.4 % below 50 000 of notional, 0.5 % from there and 1 %
from 250 000. With 10 000 of equity a long of 2 at 50 000 pays a fee of 40. It
is under water when 9960 + 2 (P - 50 000) < 2 P x 0.005, below 45 246.23.
"""
from __future__ import annotations

import copy
import random

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
T0 = 1_767_225_600 * SEC
EQUITY = 10_000.0

BTC, ETH = 1, 2
NAMES = {BTC: "BTCUSDT", ETH: "ETHUSDT"}

PAYMENT_KEYS = ["timestamp_ns", "symbol", "rate", "mark_price", "position_signed", "amount"]


def _near(value):  # noqa: ANN001, ANN202
    return pytest.approx(value, rel=0, abs=1e-6)


def _registry(tick: float = 0.01) -> lrvx.SymbolRegistry:
    reg = lrvx.SymbolRegistry()
    for symbol, name in NAMES.items():
        assert reg.add_symbol("binance", name, tick_size=tick).id == symbol
    return reg


def _stack(equity: float = EQUITY) -> lrvx.VenueStack:
    return lrvx.VenueStack.binance_um_futures(account_id=42, equity=equity)


def _set_funding(stack, folder, rows) -> None:  # noqa: ANN001
    """rows: (second, rate) for every symbol, or (second, symbol, rate)."""
    path = folder / "funding.csv"
    lines = ["timestamp_ns,symbol,funding_rate"]
    for row in rows:
        second, symbol, rate = row if len(row) == 3 else (row[0], 0, row[1])
        lines.append(f"{T0 + round(second * SEC)},{symbol},{rate!r}")
    path.write_text("\n".join(lines) + "\n")
    assert stack.funding().load_tape(str(path))


class Plan(lrvx.Strategy):
    """Sends the orders of a plan, {record number: [(method, *arguments)]}.

    Notes the balance at every record and after every fill.
    """

    def __init__(self, stack, plan, symbols=(BTC,)) -> None:  # noqa: ANN001
        super().__init__(list(symbols))
        self.account = stack.account()
        self.plan = plan
        self.seen: list[float] = []
        self.fills: list[tuple] = []
        self.updates: list[str] = []

    def on_trade(self, ctx, trade) -> None:  # noqa: ANN001
        self.step()

    def on_bar(self, ctx, bar) -> None:  # noqa: ANN001
        self.step()

    def on_book_update(self, ctx) -> None:  # noqa: ANN001
        self.step()

    def on_fill(self, ctx, event) -> None:  # noqa: ANN001
        self.fills.append((event.side, event.fill_qty, event.fill_price, self.account.equity(),
                           self.account.position_count()))
        self.updates.append(f"{event.status} {event.side}")

    def on_order_update(self, ctx, event) -> None:  # noqa: ANN001
        if event.status == "CANCELED":
            self.updates.append(f"{event.status} {event.side}")

    def step(self) -> None:
        self.seen.append(self.account.equity())
        for method, *arguments in self.plan.get(len(self.seen), ()):
            getattr(self, method)(*arguments)


def _runner(strategy, stack=None, *, tick: float = 0.01, attach=None, **config):  # noqa: ANN001, ANN003, ANN202
    bt = lrvx.BacktestRunner(_registry(tick), **config)
    bt.set_strategy(strategy)
    if stack is not None:
        bt.set_venue_stack(stack, **(attach or {}))
    return bt


def _seconds(n: int) -> np.ndarray:
    return T0 + np.arange(n, dtype=np.int64) * SEC


def _run_trades(bt, prices):  # noqa: ANN001, ANN202
    """One trade a second from T0."""
    return bt.run_ohlcv(_seconds(len(prices)), np.asarray(prices, dtype=float), "BTCUSDT")


def _run_bars(bt, bars):  # noqa: ANN001, ANN202
    """Bars of one second from T0, as (open, high, low, close)."""
    ts = _seconds(len(bars))
    o, h, l, c = np.asarray(bars, dtype=float).T
    return bt.run_bars(ts, ts + SEC, o, h, l, c, np.full(len(bars), 100.0), "BTCUSDT")


def _write_tape(path, ts, prices, symbols=None) -> str:  # noqa: ANN001
    n = len(prices)
    w = lrvx.DataWriter(str(path))
    w.write_trades(
        exchange_ts_ns=np.asarray(ts, dtype=np.int64), recv_ts_ns=np.asarray(ts, dtype=np.int64),
        prices=np.asarray(prices, dtype=float), quantities=np.ones(n),
        trade_ids=np.arange(1, n + 1, dtype=np.uint64),
        symbol_ids=np.asarray(symbols if symbols is not None else [BTC] * n, dtype=np.uint32),
        sides=np.zeros(n, dtype=np.uint8))
    w.close()
    return str(path)


def _flat(price: float):  # noqa: ANN202
    return (price, price, price, price)


def _assert_one_set_of_books(stack, stats) -> None:  # noqa: ANN001
    account = stack.account()
    assert account.equity() == _near(stats["final_capital"])
    assert account.equity() + account.total_unrealised_pnl() == _near(stats["final_equity"])
    assert stats["net_pnl"] == _near(stats["total_pnl"] - stats["total_fees"]
                                     + stats["total_funding"] + stats["covered_loss"])
    assert stats["final_capital"] == _near(stats["initial_capital"] + stats["net_pnl"])


# Two prices of 50 000: an order of the first record trades at 50 000 on trades
# and on bars alike.
FALL = [50_000.0] + [50_000.0 - 100.0 * i for i in range(60)]
LONG_2 = {1: [("market_buy", 2.0)]}


# ── The worked example, over every way to run ──────────────────────────


@pytest.mark.parametrize("attach", [{}, {"track_account": True}])
def test_a_long_is_liquidated_at_the_first_trade_under_water(attach) -> None:  # noqa: ANN001
    stack = _stack()
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack, attach=attach)

    stats = _run_trades(bt, FALL)

    assert stats["liquidations"] == 1
    assert stats["initial_capital"] == EQUITY
    assert stats["total_pnl"] == _near(-9_600.0)
    assert stats["total_fees"] == _near(76.16)
    assert stats["total_funding"] == 0.0
    assert stats["covered_loss"] == 0.0
    assert stats["net_pnl"] == _near(-9_676.16)
    assert stats["final_capital"] == _near(323.84)
    assert stats["final_equity"] == _near(323.84)
    assert stats["return_pct"] == _near(-96.7616)
    assert (stats["total_trades"], stats["losing_trades"]) == (1, 1)
    assert strategy.fills == [("buy", 2.0, 50_000.0, _near(9_960.0), 1),
                              ("sell", 2.0, 45_200.0, _near(323.84), 0)]
    assert [fill["price"] for fill in stack.executor().fills_list()] == [50_000.0, 45_200.0]
    assert bt.trades()["exit_price"].tolist() == [45_200.0]
    assert bt.open_positions()["symbol"].size == 0
    assert stack.liquidation().liquidations_count() == 1
    _assert_one_set_of_books(stack, stats)


@pytest.mark.parametrize(("method", "bar", "price", "left"), [
    # PnL -9507.54, fee 36.196984.
    ("market_buy", (50_000.0, 50_000.0, 44_000.0, 46_000.0), 45_246.23, 416.263016),
    # Under water above 109 960 / 2.01: PnL -9412.94, fee 43.765176.
    ("market_sell", (50_000.0, 56_000.0, 50_000.0, 54_000.0), 54_706.47, 503.294824),
])
def test_on_bars_a_position_is_closed_at_the_first_tick_under_water(
        method, bar, price, left) -> None:  # noqa: ANN001
    stack = _stack()
    strategy = Plan(stack, {1: [(method, 2.0)]})

    stats = _run_bars(_runner(strategy, stack), [_flat(50_000.0), bar])

    assert [fill[2] for fill in strategy.fills] == [50_000.0, _near(price)]
    assert stats["liquidations"] == 1
    assert stats["final_equity"] == _near(left)
    _assert_one_set_of_books(stack, stats)


# In whole dollars. The orders reach the venue at the open of the bar, 50 000;
# (orders, bar, fills, balance after the bar, liquidations).
LIMITS_ON_A_BAR = {
    # With 3 held at a cost of 146 000 it is under water below 45 577.62.
    "adds": (
        [("market", 2.0, None), ("limit", 1.0, 46_000.0)], (50_000.0, 50_000.0, 45_200.0, 48_000.0),
        [(2.0, 50_000.0), (1.0, 46_000.0), (-3.0, 45_577.0)], 627.1076, 1),
    # 2 held would be safe at this low.
    "adds, with a low above the price for 2": (
        [("market", 2.0, None), ("limit", 1.0, 46_000.0)], (50_000.0, 50_000.0, 45_300.0, 48_000.0),
        [(2.0, 50_000.0), (1.0, 46_000.0), (-3.0, 45_577.0)], 627.1076, 1),
    "the ones behind are canceled": (
        [("market", 2.0, None), ("limit", 1.0, 46_000.0), ("limit", 1.0, 45_577.0),
         ("limit", 1.0, 45_300.0)], (50_000.0, 50_000.0, 45_200.0, 50_000.0),
        [(2.0, 50_000.0), (1.0, 46_000.0), (-3.0, 45_577.0)], 627.1076, 1),
    # 3 short at 154 000: above 54 377.84.
    "adds to a short": (
        [("market", -2.0, None), ("limit", -1.0, 54_000.0), ("limit", -1.0, 54_900.0)],
        (50_000.0, 55_000.0, 50_000.0, 52_000.0),
        [(-2.0, 50_000.0), (-1.0, 54_000.0), (3.0, 54_378.0)], 749.9464, 1),
    # 6 held at 46 000 need a margin of 1 %, 2760, and have 1923.2.
    "sinks the account at its own price": (
        [("market", 2.0, None), ("limit", 4.0, 46_000.0)], (50_000.0, 50_000.0, 45_900.0, 48_000.0),
        [(2.0, 50_000.0), (4.0, 46_000.0), (-6.0, 46_000.0)], 1_812.8, 1),
    # 2 short would be closed at 54 707.
    "reduces first": (
        [("market", -2.0, None), ("limit", 1.0, 49_000.0)],
        (50_000.0, 55_000.0, 48_900.0, 52_000.0),
        [(-2.0, 50_000.0), (1.0, 49_000.0)], 10_950.2, 0),
    # 4 at 48 000: below 45 738.29.
    "opens and is closed on one way": (
        [("limit", 4.0, 48_000.0)], (50_000.0, 50_000.0, 45_000.0, 47_000.0),
        [(4.0, 48_000.0), (-4.0, 45_738.0)], 840.4192, 1),
    # 2 held are under water below 45 246.23.
    "at the liquidation price it is canceled": (
        [("market", 2.0, None), ("limit", 1.0, 45_246.0)], (50_000.0, 50_000.0, 45_200.0, 48_000.0),
        [(2.0, 50_000.0), (-2.0, 45_246.0)], 415.8032, 1),
    "one tick before the liquidation price it trades": (
        [("market", 2.0, None), ("limit", 1.0, 45_247.0)], (50_000.0, 50_000.0, 45_200.0, 48_000.0),
        [(2.0, 50_000.0), (1.0, 45_247.0), (-3.0, 45_247.0)], 390.6542, 1),
    "a stop for all of it trades before the liquidation price": (
        [("market", 2.0, None), ("limit", 1.0, 46_000.0), ("stop", -3.0, 45_800.0)],
        (50_000.0, 50_000.0, 45_200.0, 48_000.0),
        [(2.0, 50_000.0), (1.0, 46_000.0), (-3.0, 45_578.0)], 630.1064, 0),
    "a touch is not enough": (
        [("limit", 1.0, 46_000.0)], (50_000.0, 50_000.0, 46_000.0, 48_000.0), [], EQUITY, 0),
    "past the open it takes": (
        [("limit", 1.0, 50_500.0)], (50_000.0, 50_000.0, 49_000.0, 50_000.0),
        [(1.0, 50_000.0)], 9_980.0, 0),
    "on a quiet way in the order they were sent": (
        [("limit", 0.5, 47_000.0), ("limit", 0.5, 48_000.0)],
        (50_000.0, 50_000.0, 46_500.0, 48_000.0),
        [(0.5, 47_000.0), (0.5, 48_000.0)], 9_990.5, 0),
}


def _sent(orders) -> list[tuple]:  # noqa: ANN001
    calls = []
    for kind, quantity, price in orders:
        side, size = "buy" if quantity > 0 else "sell", abs(quantity)
        calls.append({"market": (f"market_{side}", size), "limit": (f"limit_{side}", price, size),
                      "stop": ("stop_market", side, price, size)}[kind])
    return calls


@pytest.mark.parametrize("name", LIMITS_ON_A_BAR)
def test_limits_on_the_way_move_the_liquidation_price_of_a_bar(name) -> None:  # noqa: ANN001
    orders, bar, fills, left, liquidations = LIMITS_ON_A_BAR[name]
    stack = _stack()
    strategy = Plan(stack, {1: _sent(orders)})

    stats = _run_bars(_runner(strategy, stack, tick=1.0), [_flat(50_000.0), bar])

    assert [(quantity if side == "buy" else -quantity, price)
            for side, quantity, price, *_ in strategy.fills] == [_near(fill) for fill in fills]
    assert strategy.seen == [EQUITY, _near(left)]
    assert stats["liquidations"] == liquidations
    assert stats["covered_loss"] == 0.0
    _assert_one_set_of_books(stack, stats)


def _by_ohlcv(bt, folder):  # noqa: ANN001, ANN202
    return _run_trades(bt, FALL)


def _by_csv(bt, folder):  # noqa: ANN001, ANN202
    path = folder / "candles.csv"
    rows = [f"{(T0 + i * SEC) // 1_000_000},{p},{p},{p},{p},1" for i, p in enumerate(FALL)]
    path.write_text("timestamp,open,high,low,close,volume\n" + "\n".join(rows) + "\n")
    return bt.run_csv(str(path), "BTCUSDT")


def _by_bars(bt, folder):  # noqa: ANN001, ANN202
    return _run_bars(bt, [_flat(price) for price in FALL])


def _fall_tape(folder) -> str:  # noqa: ANN001
    return _write_tape(folder / "tape", _seconds(len(FALL)), FALL)


def _by_tape(bt, folder):  # noqa: ANN001, ANN202
    return bt.run_tape(_fall_tape(folder))


def _by_tapes(bt, folder):  # noqa: ANN001, ANN202
    # Merged tapes find their symbols by exchange and name.
    reg = _registry()
    hook = lrvx.BinaryLogRecorderHook(
        str(folder / "named"), max_segment_mb=4, exchange_id=0, compression="none",
        exchange_name="binance", instrument_type="perpetual")
    hook.add_symbol(BTC, "BTCUSDT", "", "", 2, 6)
    recorder = lrvx.Runner(reg, on_signal=lambda _signal: None)
    recorder.set_market_data_recorder(hook)
    recorder.start()
    for i, price in enumerate(FALL):
        recorder.on_trade(BTC, price=price, qty=1.0, is_buy=True, ts_ns=T0 + i * SEC)
    recorder.stop()
    return bt.run_tapes([str(folder / "named")])


def _by_tape_bars(bt, folder):  # noqa: ANN001, ANN202
    return bt.run_tape_bars(_fall_tape(folder), interval_seconds=1.0)


def _by_tape_bars_on_ticks(bt, folder):  # noqa: ANN001, ANN202
    return bt.run_tape_bars_on_ticks(_fall_tape(folder), interval_seconds=1.0)


EVERY_WAY = [_by_ohlcv, _by_csv, _by_bars, _by_tape, _by_tapes, _by_tape_bars,
             _by_tape_bars_on_ticks]


@pytest.mark.parametrize("run", EVERY_WAY)
def test_every_way_to_run_keeps_the_account(run, tmp_path) -> None:  # noqa: ANN001
    # Settled at 49 100: the last trade, and the open of the bar around it.
    # With 98.2 less the long is under water below 45 295.58.
    stack = _stack()
    _set_funding(stack, tmp_path, [(10.5, 0.001)])
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack)

    stats = run(bt, tmp_path)

    assert strategy.fills == [("buy", 2.0, 50_000.0, _near(9_960.0), 1),
                              ("sell", 2.0, 45_200.0, _near(225.64), 0)]
    assert bt.funding_payments()["timestamp_ns"].tolist() == [T0 + 10 * SEC + SEC // 2]
    assert bt.funding_payments()["mark_price"].tolist() == [49_100.0]
    assert stats["liquidations"] == 1
    assert stats["total_funding"] == _near(-98.2)
    assert stats["final_equity"] == _near(225.64)
    _assert_one_set_of_books(stack, stats)


def test_a_session_still_refuses_a_stack() -> None:
    stack = _stack()
    bt = _runner(Plan(stack, LONG_2), stack)

    with pytest.raises(lrvx.LrvxError, match="set_venue_stack"):
        bt.begin_session()

    assert stack.account().equity() == EQUITY
    stats = _run_trades(bt, FALL)
    assert stats["liquidations"] == 1
    assert stats["final_equity"] == _near(323.84)


# ── What the strategy sees ─────────────────────────────────────────────


def test_the_strategy_reads_the_account_in_its_fills() -> None:
    stack = _stack()
    strategy = Plan(stack, {1: [("market_buy", 2.0)], 2: [("market_buy", 2.0)],
                            3: [("market_sell", 5.0)], 4: [("market_buy", 1.0)]})
    bt = _runner(strategy, stack)

    stats = _run_trades(bt, [50_000.0, 51_000.0, 52_000.0, 51_000.0, 51_000.0])

    # 4 at an average of 50 500 are sold with 1 more at 52 000: +6000. That 1
    # is bought back at 51 000: +1000.
    assert strategy.fills == [("buy", 2.0, 50_000.0, _near(9_960.0), 1),
                              ("buy", 2.0, 51_000.0, _near(9_919.2), 1),
                              ("sell", 5.0, 52_000.0, _near(15_815.2), 1),
                              ("buy", 1.0, 51_000.0, _near(16_794.8), 0)]
    assert strategy.seen == [EQUITY, _near(9_960.0), _near(9_919.2), _near(15_815.2),
                             _near(16_794.8)]
    assert stats["liquidations"] == 0
    assert stats["final_capital"] == _near(16_794.8)
    _assert_one_set_of_books(stack, stats)


def test_a_liquidation_cancels_what_rests_and_the_strategy_trades_on() -> None:
    stack = _stack()
    strategy = Plan(stack, {
        1: [("market_buy", 2.0), ("stop_market", "sell", 45_100.0, 2.0),
            ("limit_buy", 40_000.0, 1.0)],
        3: [("market_buy", 0.01)]})
    bt = _runner(strategy, stack)

    stats = _run_trades(bt, [50_000.0, 45_200.0, 45_100.0, 39_900.0])

    assert strategy.updates[0] == "FILLED buy"
    assert sorted(strategy.updates[1:3]) == ["CANCELED buy", "CANCELED sell"]
    assert strategy.updates[3:] == ["FILLED sell", "FILLED buy"]
    assert strategy.seen == [EQUITY, _near(323.84), _near(323.84), _near(323.6596)]
    assert stats["liquidations"] == 1
    # 0.01 bought at 45 100 and valued at 39 900.
    assert stats["final_equity"] == _near(271.6596)
    _assert_one_set_of_books(stack, stats)


def test_a_closing_order_is_not_shown_to_the_gates() -> None:
    class Kill(lrvx.KillSwitch):
        asked = 0

        def check(self, signal) -> bool:  # noqa: ANN001
            self.asked += 1
            return self.asked == 1

    class Risk(lrvx.RiskManager):
        asked = 0

        def allow(self, signal) -> bool:  # noqa: ANN001
            self.asked += 1
            return self.asked == 1

    stack = _stack()
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack)
    kill, risk = Kill(), Risk()
    bt.set_kill_switch(kill)
    bt.set_risk_manager(risk)

    stats = _run_trades(bt, FALL)

    assert (kill.asked, risk.asked) == (1, 1)
    assert stats["liquidations"] == 1
    assert stats["final_equity"] == _near(323.84)


def test_a_loss_beyond_the_balance_is_covered() -> None:
    # PnL -20 000, fees 40 and 32.
    stack = _stack()
    strategy = Plan(stack, LONG_2)

    stats = _run_trades(_runner(strategy, stack), [50_000.0, 40_000.0, 41_000.0])

    assert strategy.fills[1][:3] == ("sell", 2.0, 40_000.0)
    assert strategy.seen == [EQUITY, 0.0, 0.0]
    assert stats["liquidations"] == 1
    assert stats["covered_loss"] == _near(10_072.0)
    assert stats["net_pnl"] == _near(-10_000.0)
    assert stats["return_pct"] == _near(-100.0)
    assert stats["final_capital"] == _near(0.0)
    assert stats["final_equity"] == _near(0.0)
    assert stack.account().equity() == 0.0
    assert stack.liquidation().insurance_fund_balance() == _near(900_000_000.0 - 10_072.0)


@pytest.mark.parametrize("bars", [False, True])
def test_a_loss_of_the_strategys_own_order_is_covered_without_a_liquidation(bars) -> None:  # noqa: ANN001
    # 2 bought at 50 000 are sold at 44 000: by a stop that a trade jumps over,
    # or by a market order that waits for the open. Fees 40 and 35.2.
    stack = _stack()
    if bars:
        strategy = Plan(stack, {1: [("market_buy", 2.0)], 2: [("market_sell", 2.0)]})
        stats = _run_bars(_runner(strategy, stack), [
            _flat(50_000.0), _flat(50_000.0), (44_000.0, 45_000.0, 43_000.0, 44_500.0),
            _flat(44_500.0)])
        assert strategy.seen == [EQUITY, _near(9_960.0), 0.0, 0.0]
    else:
        strategy = Plan(stack, {1: [("market_buy", 2.0), ("stop_market", "sell", 46_000.0, 2.0)]})
        stats = _run_trades(_runner(strategy, stack), [50_000.0, 44_000.0, 44_000.0])
        assert strategy.seen == [EQUITY, 0.0, 0.0]

    assert strategy.fills[1][:3] == ("sell", 2.0, 44_000.0)
    assert stats["liquidations"] == 0
    assert stats["total_pnl"] == _near(-12_000.0)
    assert stats["total_fees"] == _near(75.2)
    assert stats["covered_loss"] == _near(2_075.2)
    assert stats["final_equity"] == 0.0
    assert stack.account().equity() == 0.0
    assert stack.liquidation().insurance_fund_balance() == _near(900_000_000.0 - 2_075.2)
    _assert_one_set_of_books(stack, stats)


# ── Funding ────────────────────────────────────────────────────────────


@pytest.mark.parametrize(("method", "sign"), [("market_buy", 1.0), ("market_sell", -1.0)])
def test_funding_payments_come_as_arrays(method, sign, tmp_path) -> None:  # noqa: ANN001
    # The first settlement falls between two trades, the second on a trade: it
    # is paid at the price before it.
    stack = _stack()
    _set_funding(stack, tmp_path, [(0.5, 0.001), (2.0, -0.0005)])
    strategy = Plan(stack, {1: [(method, 2.0)]})
    bt = _runner(strategy, stack)

    stats = _run_trades(bt, [50_000.0, 50_100.0, 50_200.0, 50_300.0])

    payments = bt.funding_payments()
    assert list(payments) == PAYMENT_KEYS
    assert all(isinstance(column, np.ndarray) for column in payments.values())
    assert payments["timestamp_ns"].tolist() == [T0 + SEC // 2, T0 + 2 * SEC]
    assert payments["symbol"].tolist() == [BTC, BTC]
    assert payments["rate"].tolist() == [0.001, -0.0005]
    assert payments["mark_price"].tolist() == [50_000.0, 50_100.0]
    assert payments["position_signed"].tolist() == [2.0 * sign, 2.0 * sign]
    assert payments["amount"].tolist() == [_near(-100.0 * sign), _near(50.1 * sign)]
    assert strategy.seen == [EQUITY, _near(9_960.0 - 100.0 * sign),
                             _near(9_960.0 - 49.9 * sign), _near(9_960.0 - 49.9 * sign)]
    assert stats["total_funding"] == _near(-49.9 * sign)
    assert stats["net_pnl"] == _near(-40.0 - 49.9 * sign)
    assert stats["final_equity"] == _near(9_960.0 + (600.0 - 49.9) * sign)
    _assert_one_set_of_books(stack, stats)


def test_funding_of_a_bar_is_paid_for_what_traded_at_its_open(tmp_path) -> None:  # noqa: ANN001
    # Bought at the open of the second bar, sold at the open of the third.
    stack = _stack()
    _set_funding(stack, tmp_path, [(1.0, 0.001), (1.5, 0.001), (2.0, 0.001), (2.5, 0.001)])
    strategy = Plan(stack, {1: [("market_buy", 1.0)], 2: [("close_position",)]})
    bt = _runner(strategy, stack)

    stats = _run_bars(bt, [_flat(50_000.0), (50_200.0, 50_500.0, 50_100.0, 50_400.0),
                           (50_300.0, 50_600.0, 50_200.0, 50_500.0)])

    payments = bt.funding_payments()
    assert payments["timestamp_ns"].tolist() == [T0 + 3 * SEC // 2, T0 + 2 * SEC]
    assert payments["mark_price"].tolist() == [50_200.0, 50_400.0]
    assert payments["amount"].tolist() == [_near(-50.2), _near(-50.4)]
    # Fees 20.08 and 20.12, PnL +100.
    assert strategy.seen == [EQUITY, _near(9_879.32), _near(9_959.2)]
    assert stats["final_equity"] == _near(9_959.2)
    _assert_one_set_of_books(stack, stats)


@pytest.mark.parametrize("second", [2.5, 3.0])
def test_funding_of_a_bar_can_take_the_account_under_water(second, tmp_path) -> None:  # noqa: ANN001
    # At 45 300 there is 560 against a margin of 453. The payment of 271.8
    # leaves 288.2, and the closing costs 36.24.
    stack = _stack()
    _set_funding(stack, tmp_path, [(second, 0.003)])
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack)

    stats = _run_bars(bt, [_flat(50_000.0), _flat(50_000.0),
                           (45_300.0, 45_400.0, 45_250.0, 45_300.0)])

    assert bt.funding_payments()["amount"].tolist() == [_near(-271.8)]
    assert strategy.fills[1][:3] == ("sell", 2.0, 45_300.0)
    assert strategy.seen[2] == _near(251.96)
    assert stats["liquidations"] == 1
    assert stats["final_equity"] == _near(251.96)
    _assert_one_set_of_books(stack, stats)


@pytest.mark.parametrize("bars", [False, True])
def test_a_payment_with_a_rate_of_zero_is_not_recorded(bars, tmp_path) -> None:  # noqa: ANN001
    stack = _stack()
    _set_funding(stack, tmp_path, [(1.25, 0.0), (1.5, 0.001), (1.75, 0.0), (2.0, 0.0)])
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack)

    stats = _run_bars(bt, [_flat(50_000.0)] * 3) if bars else _run_trades(bt, [50_000.0] * 3)

    assert bt.funding_payments()["timestamp_ns"].tolist() == [T0 + 3 * SEC // 2]
    assert bt.funding_payments()["amount"].tolist() == [_near(-100.0)]
    assert stats["total_funding"] == _near(-100.0)
    assert strategy.seen[-1] == _near(9_860.0)
    _assert_one_set_of_books(stack, stats)


def test_the_schedule_of_a_canned_venue_pays_nothing_until_it_has_a_rate() -> None:
    stack = _stack()
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack)
    ts = T0 + np.arange(4, dtype=np.int64) * 8 * 3_600 * SEC

    stats = bt.run_ohlcv(ts, np.full(4, 50_000.0), "BTCUSDT")

    assert bt.funding_payments()["amount"].size == 0
    assert stats["total_funding"] == 0.0
    assert strategy.seen == [EQUITY] + [_near(9_960.0)] * 3

    stack.funding().set_constant_rate(0.0001)
    bt.set_strategy(Plan(stack, LONG_2))
    stats = bt.run_ohlcv(ts, np.full(4, 50_000.0), "BTCUSDT")

    assert bt.funding_payments()["amount"].tolist() == [_near(-10.0)] * 3
    assert stats["total_funding"] == _near(-30.0)


def test_funding_is_part_of_the_next_point_of_the_curve(tmp_path) -> None:  # noqa: ANN001
    plan = {1: [("market_buy", 2.0)], 3: [("market_sell", 2.0)]}
    prices = [50_000.0, 50_100.0, 50_200.0, 50_200.0]
    results = []
    for rows in ([], [(0.5, 0.001)]):
        stack = _stack()
        _set_funding(stack, tmp_path, rows)
        bt = _runner(Plan(stack, plan), stack)
        stats = _run_trades(bt, prices)
        results.append((bt, stats))

    (plain, plain_stats), (paid, paid_stats) = results
    # PnL 400, fees 40 and 40.16.
    assert plain.equity_curve()["equity"].tolist() == [_near(10_319.84)]
    assert paid.equity_curve()["equity"].tolist() == [_near(10_219.84)]
    times = [bt.equity_curve()["timestamp_ns"].tolist() for bt in (plain, paid)]
    assert times[0] == times[1]
    for key, column in plain.trades().items():
        assert column.tolist() == paid.trades()[key].tolist(), key
    for key in ("total_pnl", "total_fees", "gross_profit", "gross_loss", "win_rate"):
        assert plain_stats[key] == paid_stats[key], key


# ── Stats without a tracked account ────────────────────────────────────


@pytest.mark.parametrize("way", ["no stack", "detached", "not tracked"])
def test_the_new_figures_are_there_and_zero_without_an_account(way, tmp_path) -> None:  # noqa: ANN001
    stack = _stack()
    _set_funding(stack, tmp_path, [(0.5, 0.001)])
    bt = _runner(Plan(stack, LONG_2))
    if way == "detached":
        bt.set_venue_stack(stack)
        bt.set_venue_stack(None)
    elif way == "not tracked":
        bt.set_venue_stack(stack, track_account=False)

    stats = _run_trades(bt, FALL)

    assert [stats[key] for key in ("total_funding", "covered_loss", "liquidations")] == [0, 0, 0]
    assert list(bt.funding_payments()) == PAYMENT_KEYS
    assert all(column.size == 0 for column in bt.funding_payments().values())


def test_there_are_no_funding_payments_before_a_run() -> None:
    stack = _stack()
    with pytest.raises(lrvx.LrvxError, match="funding_payments"):
        _runner(Plan(stack, {}), stack).funding_payments()


# ── The capital of the run ─────────────────────────────────────────────


@pytest.mark.parametrize(("arguments", "keywords", "number"), [
    ((), {"initial_capital": 250_000.0}, "250000"),
    # The default, but written out.
    ((0.0004, 100_000.0), {}, "100000"),
])
def test_another_initial_capital_is_refused(arguments, keywords, number) -> None:  # noqa: ANN001
    stack = _stack(7_500.0)
    bt = lrvx.BacktestRunner(_registry(), *arguments, **keywords)
    bt.set_strategy(Plan(stack, LONG_2))

    with pytest.raises(ValueError) as refusal:
        bt.set_venue_stack(stack)
        _run_trades(bt, FALL)

    assert number in str(refusal.value)
    assert "7500" in str(refusal.value)


@pytest.mark.parametrize("run", EVERY_WAY)
def test_every_way_to_run_refuses_another_initial_capital(run, tmp_path) -> None:  # noqa: ANN001
    stack = _stack(7_500.0)
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack, initial_capital=250_000.0)

    with pytest.raises(ValueError, match="250000") as refusal:
        run(bt, tmp_path)

    assert "7500" in str(refusal.value)
    assert strategy.seen == []
    assert stack.account().equity() == 7_500.0


@pytest.mark.parametrize("config", [{}, {"fee_rate": 0.0}, {"initial_capital": 20_000.0}])
def test_the_capital_is_what_the_account_holds(config) -> None:  # noqa: ANN001
    stack = _stack(20_000.0)

    stats = _run_trades(_runner(Plan(stack, LONG_2), stack, **config), [50_000.0, 51_000.0])

    assert stats["initial_capital"] == 20_000.0
    assert stats["final_capital"] == _near(19_960.0)
    assert stats["return_pct"] == _near(-0.2)
    assert stats["final_equity"] == _near(21_960.0)


def test_a_balance_changed_after_the_first_run_is_checked_again() -> None:
    stack = _stack()
    bt = _runner(Plan(stack, {}), stack, initial_capital=EQUITY)
    _run_trades(bt, [50_000.0, 50_100.0])

    stack.account().set_equity(5_000.0)

    with pytest.raises(ValueError, match="5000"):
        _run_trades(bt, [50_000.0, 50_100.0])


# ── Refusals ───────────────────────────────────────────────────────────


def test_an_isolated_account_is_refused() -> None:
    stack = _stack()
    stack.account().set_margin_mode("isolated")
    strategy = Plan(stack, LONG_2)

    with pytest.raises(ValueError, match="track_account=False"):
        _run_trades(_runner(strategy, stack), FALL)

    assert strategy.seen == []


@pytest.mark.parametrize("used", [False, True])
def test_an_account_with_a_position_is_refused(used) -> None:  # noqa: ANN001
    stack = _stack()
    if used:
        assert _run_trades(_runner(Plan(stack, LONG_2), stack), FALL)["liquidations"] == 1
    stack.account().open_position(BTC, 1.0, 50_000.0)
    strategy = Plan(stack, {})

    with pytest.raises(ValueError):
        _run_trades(_runner(strategy, stack), FALL)

    assert strategy.seen == []


class ByHand(lrvx.Strategy):
    """Keeps the account itself and asks the liquidation engine itself."""

    def __init__(self, stack, size: float, take_profit: float) -> None:  # noqa: ANN001
        super().__init__([BTC])
        self.account = stack.account()
        self.fees = stack.fees()
        self.liquidation = stack.liquidation()
        self.size = size
        self.take_profit = take_profit
        self.entered = False
        self.liquidated = False
        self.records = 0

    def on_trade(self, ctx, trade) -> None:  # noqa: ANN001
        self.step(ctx, trade.price)

    def on_bar(self, ctx, bar) -> None:  # noqa: ANN001
        self.step(ctx, bar.close)

    def step(self, ctx, price: float) -> None:  # noqa: ANN001
        self.records += 1
        if self.liquidated:
            return
        if self.liquidation.on_mark(BTC, price)["liquidations_count"] > 0:
            self.liquidated = True
            self.close_position()
        elif not self.entered:
            self.entered = True
            self.market_buy(self.size)
        elif price >= self.take_profit and ctx.is_long():
            self.close_position()

    def on_fill(self, ctx, event) -> None:  # noqa: ANN001
        if self.liquidated:
            return
        self.account.set_mark(BTC, event.fill_price)
        self.account.close_position(BTC)
        if not ctx.is_flat():
            self.account.open_position(BTC, ctx.position, event.fill_price)
        self.account.add_equity(-self.fees.fee_for(
            ts_ns=event.exchange_ts_ns, notional=event.fill_qty * event.fill_price,
            is_maker=event.is_maker))


RALLY = [50_000.0 + 100.0 * i for i in range(20)]


@pytest.mark.parametrize("bars", [False, True])
@pytest.mark.parametrize("detach", [False, True])
@pytest.mark.parametrize(("prices", "size"), [(FALL, 2.0), (RALLY, 0.1)])
def test_a_strategy_that_keeps_the_account_by_hand_is_refused(
        prices, size, detach, bars) -> None:  # noqa: ANN001
    stack = _stack()
    if detach:
        stack.liquidation().set_executor(None)
    strategy = ByHand(stack, size, take_profit=51_000.0)
    bt = _runner(strategy, stack)

    with pytest.raises(RuntimeError, match="track_account=False"):
        if bars:
            _run_bars(bt, [_flat(price) for price in prices])
        else:
            _run_trades(bt, prices)

    # The order of the first record trades at once on trades and at the next
    # open on bars. The record after the fill is refused at the latest.
    assert strategy.records <= (2 if bars else 1)


CHANGES = {
    "add_equity": lambda account: account.add_equity(5.0),
    "set_equity": lambda account: account.set_equity(5_000.0),
    "another symbol": lambda account: account.open_position(ETH, 1.0, 2_000.0),
    "a second leg": lambda account: account.open_position(BTC, 1.0, 50_000.0),
    "close_position": lambda account: account.close_position(BTC),
}


@pytest.mark.parametrize(("change", "plan"), [
    *((change, LONG_2) for change in CHANGES),
    # With no position in the run.
    *((change, {}) for change in list(CHANGES)[:4]),
])
def test_an_account_changed_during_the_run_is_refused_at_the_next_record(change, plan) -> None:  # noqa: ANN001
    class Meddler(Plan):
        def step(self) -> None:
            super().step()
            if len(self.seen) == 2:
                CHANGES[change](self.account)

    stack = _stack()
    strategy = Meddler(stack, plan)

    with pytest.raises(RuntimeError, match="track_account=False"):
        _run_trades(_runner(strategy, stack), [50_000.0, 50_100.0, 50_200.0, 50_300.0])

    assert len(strategy.seen) == 2


def test_deleveraging_of_the_run_itself_is_refused() -> None:
    # A stranger's long loses 11 000 with 100 behind it. No fund pays for it, so
    # the short of the run would.
    stack = _stack()
    stack.liquidation().set_insurance_fund_capital(0.0)
    stack.liquidation().open_position(account_id=7, symbol=BTC, quantity=10.0,
                                      entry_price=50_000.0, equity=100.0)
    strategy = Plan(stack, {1: [("market_sell", 0.1)]})

    with pytest.raises(RuntimeError, match="track_account=False"):
        _run_trades(_runner(strategy, stack), [50_000.0, 48_900.0, 48_900.0])


def test_positions_of_others_are_closed_outside_the_run() -> None:
    # A stranger's long of 1 with 4000 behind it, and another account with a
    # long of 1 and 4000. Both are lost at 45 900, where the run stands at 1760.
    stack = _stack()
    stack.liquidation().open_position(account_id=7, symbol=BTC, quantity=1.0,
                                      entry_price=50_000.0, equity=4_000.0)
    other = lrvx.Account(account_id=8, equity=4_000.0)
    other.open_position(BTC, 1.0, 50_000.0)
    stack.liquidation().attach_account(other)
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack)

    stats = _run_trades(bt, [50_000.0, 45_900.0, 45_900.0])

    assert other.position_count() == 0
    assert stack.liquidation().liquidations_count() == 2
    assert [fill["price"] for fill in stack.executor().fills_list()] == [
        50_000.0, 45_900.0, 45_900.0]
    assert strategy.updates == ["FILLED buy"]
    assert strategy.seen == [EQUITY, _near(9_960.0), _near(9_960.0)]
    assert bt.trades()["exit_price"].size == 0
    assert bt.open_positions()["quantity"].tolist() == [2.0]
    assert (stats["liquidations"], stats["covered_loss"]) == (0, 0.0)
    assert stats["total_fees"] == _near(40.0)
    assert stats["final_equity"] == _near(1_760.0)
    _assert_one_set_of_books(stack, stats)


# ── A second run ───────────────────────────────────────────────────────


def _everything(bt, strategy, stats) -> dict:  # noqa: ANN001
    table = {"stats": stats, "seen": list(strategy.seen), "fills": list(strategy.fills)}
    for name in ("trades", "open_positions", "funding_payments", "equity_curve"):
        table[name] = {key: column.tolist() for key, column in getattr(bt, name)().items()}
    strategy.seen.clear()
    strategy.fills.clear()
    return table


@pytest.mark.parametrize("prices", [
    [50_000.0, 49_900.0, 45_200.0, 45_300.0],  # liquidated
    [50_000.0, 49_900.0, 40_000.0, 40_100.0],  # with a debt
    [50_000.0, 49_900.0, 50_100.0, 50_200.0],  # still open at the end
])
@pytest.mark.parametrize("bars", [False, True])
@pytest.mark.parametrize("another_runner", [False, True])
def test_a_second_run_gives_the_same_result(prices, another_runner, bars, tmp_path) -> None:  # noqa: ANN001
    stack = _stack()
    stack.liquidation().set_insurance_fund_capital(20_000.0)
    _set_funding(stack, tmp_path, [(0.5, 0.0005), (1.5, 0.001)])
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack, initial_capital=EQUITY)

    def run() -> tuple[dict, float, float]:
        nonlocal bt, strategy
        if another_runner:
            strategy = Plan(stack, LONG_2)
            bt = _runner(strategy, stack, initial_capital=EQUITY)
        stats = (_run_bars(bt, [_flat(price) for price in prices]) if bars
                 else _run_trades(bt, prices))
        return (_everything(bt, strategy, stats), stack.account().equity(),
                stack.liquidation().insurance_fund_balance())

    first = run()
    assert first[0]["seen"][0] == EQUITY
    assert first[0]["funding_payments"]["symbol"] == ([BTC] if bars else [BTC, BTC])
    assert run() == first
    assert run() == first


@pytest.mark.parametrize(("equity", "fund", "covered", "fund_left"), [
    (12_000.0, 50_000.0, 8_072.0, 41_928.0),
    # What is not written goes back to what it was before the run.
    (12_000.0, None, 8_072.0, 11_928.0),
    (None, 50_000.0, 10_072.0, 39_928.0),
])
def test_what_the_caller_writes_between_two_runs_is_the_new_start(
        equity, fund, covered, fund_left) -> None:  # noqa: ANN001
    stack = _stack()
    stack.liquidation().set_insurance_fund_capital(20_000.0)
    bt = _runner(Plan(stack, LONG_2), stack)
    prices = [50_000.0, 40_000.0]
    _run_trades(bt, prices)
    assert stack.liquidation().insurance_fund_balance() == _near(9_928.0)

    if equity is not None:
        stack.account().set_equity(equity)
    if fund is not None:
        stack.liquidation().set_insurance_fund_capital(fund)

    for _ in range(2):
        bt.set_strategy(Plan(stack, LONG_2))
        stats = _run_trades(bt, prices)
        assert stats["initial_capital"] == (equity or EQUITY)
        assert stats["covered_loss"] == _near(covered)
        assert stats["final_equity"] == _near(0.0)
        assert stack.liquidation().insurance_fund_balance() == _near(fund_left)


def test_a_position_that_a_run_left_is_cleared_whatever_the_caller_wrote() -> None:
    for equity in (None, 5_000.0):
        stack = _stack()
        _run_trades(_runner(Plan(stack, LONG_2), stack), [50_000.0, 50_100.0])
        assert stack.account().position_count() == 1

        stack.liquidation().set_insurance_fund_capital(500.0)
        if equity is not None:
            stack.account().set_equity(equity)

        strategy = Plan(stack, {1: [("market_buy", 0.1)]})
        stats = _run_trades(_runner(strategy, stack), [50_000.0, 50_100.0])
        assert strategy.fills == [("buy", 0.1, 50_000.0, _near((equity or EQUITY) - 2.0), 1)]
        assert stats["final_equity"] == _near((equity or EQUITY) + 8.0)
        assert stack.liquidation().insurance_fund_balance() == 500.0

    # One of the caller is refused, with the one of the run next to it.
    stack = _stack()
    _run_trades(_runner(Plan(stack, LONG_2), stack), [50_000.0, 50_100.0])
    stack.account().open_position(ETH, 1.0, 2_000.0)
    with pytest.raises(ValueError):
        _run_trades(_runner(Plan(stack, {}), stack), [50_000.0, 50_100.0])


@pytest.mark.parametrize("another_runner", [False, True])
def test_the_same_balance_written_after_a_run_is_the_new_start(another_runner) -> None:  # noqa: ANN001
    stack = _stack()
    bt = _runner(Plan(stack, LONG_2), stack)
    assert _run_trades(bt, FALL)["final_equity"] == _near(323.84)

    stack.account().set_equity(stack.account().equity())

    for _ in range(2):
        strategy = Plan(stack, {1: [("market_buy", 0.01)]})
        if another_runner:
            bt = _runner(strategy, stack)
        else:
            bt.set_strategy(strategy)
        stats = _run_trades(bt, [50_000.0, 50_100.0])
        assert strategy.seen == [_near(323.84), _near(323.64)]
        assert stats["initial_capital"] == _near(323.84)
        assert stats["final_equity"] == _near(324.64)

    # The number of the first run is no longer the one the account starts with.
    with pytest.raises(ValueError, match="323.84"):
        _run_trades(_runner(Plan(stack, {}), stack, initial_capital=EQUITY), FALL)


@pytest.mark.parametrize("bars", [False, True])
@pytest.mark.parametrize("another_runner", [False, True])
@pytest.mark.parametrize("change", [*CHANGES, "by hand"])
def test_the_run_after_a_refused_one_is_a_clean_one(change, another_runner, bars, tmp_path) -> None:  # noqa: ANN001
    class Meddler(Plan):
        def step(self) -> None:
            super().step()
            if len(self.seen) == 2:
                CHANGES[change](self.account)

    def new_stack():  # noqa: ANN202
        stack = _stack()
        stack.liquidation().set_insurance_fund_capital(20_000.0)
        _set_funding(stack, tmp_path, [(0.5, 0.0005), (1.5, 0.001), (2.5, 0.002)])
        return stack

    # Something waits, something rests and a position is held when a run is refused.
    plan = {1: [("market_buy", 2.0), ("limit_buy", 30_000.0, 1.0)], 2: [("market_buy", 0.5)]}
    prices = [50_000.0, 50_100.0, 40_000.0, 40_100.0]

    def run(bt, strategy) -> dict:  # noqa: ANN001
        bt.set_strategy(strategy)
        stats = (_run_bars(bt, [_flat(price) for price in prices]) if bars
                 else _run_trades(bt, prices))
        return _everything(bt, strategy, stats)

    fresh = new_stack()
    expected = run(_runner(Plan(fresh, plan), fresh), Plan(fresh, plan))
    assert expected["stats"]["covered_loss"] > 10_000.0
    assert expected["funding_payments"]["symbol"] == ([BTC] if bars else [BTC, BTC])

    stack = new_stack()
    bt = _runner(Plan(stack, {}), stack)
    refused = ByHand(stack, 2.0, 60_000.0) if change == "by hand" else Meddler(stack, plan)
    with pytest.raises(RuntimeError, match="track_account=False"):
        run(bt, refused)
    if another_runner:
        bt = _runner(Plan(stack, {}), stack)

    assert run(bt, Plan(stack, plan)) == expected
    assert stack.account().equity() == fresh.account().equity()
    assert (stack.liquidation().insurance_fund_balance()
            == fresh.liquidation().insurance_fund_balance())


def test_a_position_the_caller_closes_after_a_run_is_booked() -> None:
    # The run ends with 2 bought at 50 000 and marked at 50 100.
    stack = _stack()
    _run_trades(_runner(Plan(stack, LONG_2), stack), [50_000.0, 50_100.0])
    assert stack.account().position_count() == 1

    stack.account().close_position(BTC)

    assert stack.account().equity() == _near(10_160.0)
    for _ in range(2):
        stats = _run_trades(_runner(Plan(stack, LONG_2), stack), [50_000.0, 50_100.0])
        assert stats["initial_capital"] == _near(10_160.0)
        assert stats["final_capital"] == _near(10_120.0)


# ── What stays as it was ───────────────────────────────────────────────


def _assert_not_liquidated(stats, capital: float) -> None:  # noqa: ANN001
    # 2 bought at 50 000 and valued at 44 100.
    assert stats["initial_capital"] == capital
    assert stats["total_trades"] == 0
    assert stats["total_fees"] == _near(40.0)
    assert stats["net_pnl"] == _near(-40.0)
    assert stats["unrealized_pnl"] == _near(-11_800.0)
    assert stats["final_capital"] == _near(capital - 40.0)
    assert stats["final_equity"] == _near(capital - 11_840.0)


@pytest.mark.parametrize("bars", [False, True])
@pytest.mark.parametrize("detached", [False, True])
def test_a_run_without_a_stack_has_no_account(bars, detached) -> None:  # noqa: ANN001
    stack = _stack(7_500.0)
    bt = _runner(Plan(stack, LONG_2), initial_capital=EQUITY)
    if detached:
        bt.set_venue_stack(None)

    stats = _run_bars(bt, [_flat(price) for price in FALL]) if bars else _run_trades(bt, FALL)

    _assert_not_liquidated(stats, EQUITY)
    assert stack.account().equity() == 7_500.0


@pytest.mark.parametrize("bars", [False, True])
def test_an_account_that_is_not_tracked_is_left_alone(bars, tmp_path) -> None:  # noqa: ANN001
    stack = _stack(7_500.0)
    _set_funding(stack, tmp_path, [(0.5, 0.001), (1.5, 0.001)])
    stack.account().open_position(ETH, 1.0, 2_000.0)
    strategy = Plan(stack, LONG_2)
    bt = _runner(strategy, stack, attach={"track_account": False}, initial_capital=250_000.0)

    stats = _run_bars(bt, [_flat(price) for price in FALL]) if bars else _run_trades(bt, FALL)

    _assert_not_liquidated(stats, 250_000.0)
    assert len(strategy.fills) == 1
    assert stack.account().equity() == 7_500.0
    assert stack.account().position_count() == 1
    assert stack.liquidation().liquidations_count() == 0
    assert stack.funding().last_tick_ns() == 0


@pytest.mark.parametrize("bars", [False, True])
def test_a_strategy_may_keep_an_account_that_is_not_tracked(bars) -> None:  # noqa: ANN001
    def run(prices, size):  # noqa: ANN001, ANN202
        stack = _stack()
        stack.liquidation().set_executor(None)
        bt = _runner(ByHand(stack, size, take_profit=51_000.0), stack,
                     attach={"track_account": False}, initial_capital=EQUITY)
        stats = (_run_bars(bt, [_flat(price) for price in prices]) if bars
                 else _run_trades(bt, prices))
        return stack, stats

    stack, _ = run(FALL, 2.0)
    assert stack.liquidation().liquidations_count() == 1
    assert stack.account().position_count() == 0
    # Closed at 45 200 less the 15 bps of the engine: no fee, PnL -9735.6.
    assert stack.account().equity() == _near(224.4)

    stack, stats = run(RALLY, 0.1)
    assert stack.liquidation().liquidations_count() == 0
    assert stack.account().equity() == _near(stats["final_equity"])


# ── Against a model of the rule ────────────────────────────────────────

# From so much of traded notional on: what a maker pays, what a taker pays.
FEES = ((50_000_000.0, 0.00008, 0.00027), (22_500_000.0, 0.0001, 0.0003),
        (7_500_000.0, 0.00012, 0.00032), (2_500_000.0, 0.00014, 0.00035),
        (250_000.0, 0.00016, 0.0004), (0.0, 0.0002, 0.0004))
TIERS = ((10_000_000.0, 0.05), (1_000_000.0, 0.025), (250_000.0, 0.01), (50_000.0, 0.005),
         (0.0, 0.004))


class Model:
    """The books of a run, in plain numbers.

    An order of the strategy trades at once on trades and reaches the venue at
    the next open on bars. An order is (symbol, quantity, price): the price of
    a limit, the trigger of a stop. `unclear` is set when the account stands so
    near the line that the rounding of a price decides.
    """

    def __init__(self, equity: float, funding=(), *, tick: float = 0.01,
                 tracked: bool = True) -> None:  # noqa: ANN001
        self.balance = equity
        self.due = sorted(funding)  # (time, {symbol: rate})
        self.tick = tick
        self.tracked = tracked
        self.legs: dict[int, tuple[float, float]] = {}  # symbol: (quantity, average entry)
        self.marks: dict[int, float] = {}
        self.waiting: list[tuple] = []  # ("market" | "limit" | "stop", *order)
        self.limits: list[tuple[int, float, float]] = []
        self.stops: list[tuple[int, float, float]] = []
        self.fills: list[tuple[int, float, float]] = []
        self.payments: list[tuple] = []
        self.pnl = self.fees = self.covered = self.traded = 0.0
        self.liquidations = 0
        self.unclear = False
        # What a run of bars came to.
        self.made = 0  # limits that traded at their own price
        self.sunk_by_limits = 0  # ways that a limit gave another liquidation price
        self.canceled_limits = 0
        self.early_stops = 0  # stops that traded one tick before a liquidation price

    def unrealised(self, symbol: int) -> float:
        quantity, entry = self.legs[symbol]
        return quantity * (self.marks[symbol] - entry)

    def equity(self) -> float:
        return self.balance + sum(self.unrealised(symbol) for symbol in self.legs)

    def under_water(self) -> bool:
        if not self.legs:
            return False
        notional = sum(abs(quantity) * self.marks[s] for s, (quantity, _) in self.legs.items())
        rate = next(rate for floor, rate in TIERS if notional >= floor)
        room = self.equity() - notional * rate
        if abs(room) < 1e-6:
            self.unclear = True
        return room < 0

    def fill(self, symbol: int, quantity: float, price: float, *, maker: bool = False) -> None:
        held, entry = self.legs.pop(symbol, (0.0, 0.0))
        left = round(held + quantity, 8)
        if held * quantity >= 0:
            entry = (held * entry + quantity * price) / left
        else:
            closed = min(abs(held), abs(quantity))
            pnl = closed * (price - entry) * (1 if held > 0 else -1)
            self.pnl += pnl
            self.balance += pnl
            if abs(quantity) > abs(held):
                entry = price
        if left:
            self.legs[symbol] = (left, entry)
        notional = abs(quantity) * price
        made, taken = next(rates for floor, *rates in FEES if self.traded >= floor)
        fee = notional * (made if maker else taken)
        self.traded += notional
        self.fees += fee
        self.balance -= fee
        self.fills.append((symbol, quantity, price))
        self.made += maker

    def settle(self, until: int) -> None:
        while self.tracked and self.due and self.due[0][0] <= until:
            time, rates = self.due.pop(0)
            for symbol in sorted(self.legs):
                quantity, mark = self.legs[symbol][0], self.marks[symbol]
                amount = -quantity * mark * rates[symbol]
                self.balance += amount
                self.payments.append((time, symbol, rates[symbol], mark, quantity, amount))

    def check(self) -> None:
        while self.tracked and self.under_water():
            self.canceled_limits += len(self.limits)
            self.limits.clear()
            self.stops.clear()
            worst = min(self.legs, key=self.unrealised)
            self.fill(worst, -self.legs[worst][0], self.marks[worst])
            self.liquidations += 1
        if self.tracked and self.balance < 0 and not self.legs:
            self.covered -= self.balance
            self.balance = 0.0

    def step(self, symbol: int, price: float) -> bool:
        """Moves the price there. Says whether a stop traded."""
        self.marks[symbol] = price
        for limit in list(self.limits):
            at, quantity, own = limit
            if at == symbol and (price < own if quantity > 0 else price > own):
                self.limits.remove(limit)
                self.fill(symbol, quantity, own, maker=True)
        before = len(self.fills)
        for stop in list(self.stops):
            at, quantity, trigger = stop
            if at == symbol and (price <= trigger if quantity < 0 else price >= trigger):
                self.stops.remove(stop)
                self.fill(symbol, quantity, price)
        return len(self.fills) > before

    def trade(self, time: int, symbol: int, price: float) -> None:
        self.settle(time)
        self.step(symbol, price)
        self.check()

    def bar(self, start: int, end: int, prices, symbol: int = BTC) -> None:  # noqa: ANN001
        first, high, low, close = prices
        self.settle(start)
        self.marks[symbol] = first
        waiting, self.waiting = self.waiting, []
        for kind, at, quantity, price in waiting:
            if kind == "stop":
                self.stops.append((at, quantity, price))
            elif kind == "limit" and (price < first if quantity > 0 else price > first):
                self.limits.append((at, quantity, price))
            else:
                self.fill(at, quantity, first)
        self.step(symbol, first)
        self.check()
        self.settle(end - 1)
        self.check()
        for target in (low, high, close):
            self._walk(symbol, target)
        self.settle(end)
        self.check()

    def _walk(self, symbol: int, target: float) -> None:
        while self.tracked and (sinks := self._sinks(symbol, target)):
            before, price, by_limit = sinks
            if self.step(symbol, before):
                self.early_stops += 1
                self.check()
                continue
            # The step does not go past an order at the price it ends at.
            down = target < before
            at = [limit for limit in self.limits if limit[0] == symbol and (limit[1] > 0) == down
                  and limit[2] in ((before, price) if by_limit else (before,))]
            if at:
                nearest = (max if down else min)(own for _, _, own in at)
                limit = next(limit for limit in at if limit[2] == nearest)
                self.limits.remove(limit)
                self.marks[symbol] = nearest
                self.fill(*limit, maker=True)
            else:
                self.marks[symbol] = price
            self.check()
        self.step(symbol, target)
        self.check()

    def _sinks(self, symbol: int, target: float) -> tuple[float, float, bool] | None:
        """The first price of the way at which the account is under water.

        With the last price before it, and whether it takes a limit that trades
        at that price. The limits on the way trade one after another.
        """
        here = before = self.marks[symbol]
        if target == here or not (self.legs or self.limits):
            return None
        way = copy.copy(self)
        way.legs, way.marks, way.fills = dict(self.legs), dict(self.marks), []
        down = target < here
        limits = [limit for limit in self.limits if limit[0] == symbol and (limit[1] > 0) == down]
        found, traded = None, 0
        for n in range(round(abs(target - here) / self.tick) + 1):
            price = way.marks[symbol] = round(here + (-n if down else n) * self.tick, 8)
            if n and way.under_water():
                found = before, price, False
                break
            for limit in limits if price != target else ():
                if limit[2] == price and not found:
                    way.fill(*limit, maker=True)
                    traded += 1
                    found = (before, price, True) if way.under_water() else None
            if found:
                break
            before = price
        self.unclear |= way.unclear
        self.sunk_by_limits += bool(found and traded)
        return found


def _play(model: Model, prices, orders) -> None:  # noqa: ANN001
    """One trade a second, and the orders (symbol, quantity) after the first."""
    for i, price in enumerate(prices):
        model.trade(T0 + i * SEC, BTC, price)
        if i == 0:
            for symbol, quantity in orders:
                model.fill(symbol, quantity, price)


def test_the_model_gives_the_worked_numbers() -> None:
    model = Model(EQUITY)
    _play(model, FALL, [(BTC, 2.0)])
    assert model.fills == [(BTC, 2.0, 50_000.0), (BTC, -2.0, 45_200.0)]
    assert (model.balance, model.pnl, model.fees) == (_near(323.84), _near(-9_600.0), _near(76.16))
    assert model.liquidations == 1

    # The bar starts near the line: the model takes every tick of the way.
    for quantity, near, far, price, left in [(2.0, 45_300.0, 45_000.0, 45_246.23, 416.263016),
                                             (-2.0, 54_700.0, 55_000.0, 54_706.47, 503.294824)]:
        model = Model(EQUITY)
        model.bar(T0, T0 + SEC, _flat(50_000.0))
        model.fill(BTC, quantity, 50_000.0)
        model.bar(T0 + SEC, T0 + 2 * SEC, (near, max(near, far), min(near, far), near))
        assert model.fills[1:] == [(BTC, -quantity, _near(price))]
        assert model.balance == _near(left)


def test_the_model_covers_a_loss_beyond_the_balance() -> None:
    model = Model(EQUITY)
    _play(model, [50_000.0, 40_000.0], [(BTC, 2.0)])
    assert (model.balance, model.covered) == (0.0, _near(10_072.0))

    # The strategy's own stop, jumped over by a trade.
    model = Model(EQUITY)
    model.trade(T0, BTC, 50_000.0)
    model.fill(BTC, 2.0, 50_000.0)
    model.stops.append((BTC, -2.0, 46_000.0))
    model.trade(T0 + SEC, BTC, 44_000.0)
    assert (model.balance, model.covered, model.liquidations) == (0.0, _near(2_075.2), 0)

    # Its own market order, at the open of a bar.
    model = Model(EQUITY)
    model.bar(T0, T0 + SEC, _flat(50_000.0))
    model.fill(BTC, 2.0, 50_000.0)
    model.waiting.append(("market", BTC, -2.0, None))
    model.bar(T0 + SEC, T0 + 2 * SEC, _flat(44_000.0))
    assert (model.balance, model.covered, model.liquidations) == (0.0, _near(2_075.2), 0)


@pytest.mark.parametrize(("size", "low", "fills", "left"), [
    # The whole long, one tick above the liquidation price: PnL -9507.52, fee
    # 36.196992.
    (2.0, 45_200.0, [(-2.0, 45_246.24)], 416.283008),
    # Half of it. What is left is above water down to 44 991.83, and is closed
    # below that: 5188.141504 - 5008.18 - 17.996728.
    (1.0, 45_200.0, [(-1.0, 45_246.24)], 5_188.141504),
    (1.0, 44_900.0, [(-1.0, 45_246.24), (-1.0, 44_991.82)], 161.964776),
    # No liquidation price on the way: at the end of it, as without an account.
    (2.0, 45_250.0, [(-2.0, 45_250.0)], 423.8),
])
def test_the_model_trades_a_stop_before_the_liquidation_price_of_a_bar(
        size, low, fills, left) -> None:  # noqa: ANN001
    model = Model(EQUITY)
    model.bar(T0, T0 + SEC, _flat(50_000.0))
    model.fill(BTC, 2.0, 50_000.0)
    model.waiting.append(("stop", BTC, -size, 45_290.0))
    model.bar(T0 + SEC, T0 + 2 * SEC, (45_300.0, 45_300.0, low, 45_300.0))
    assert model.fills[1:] == [(BTC, quantity, _near(price)) for quantity, price in fills]
    assert model.balance == _near(left)
    assert model.liquidations == len(fills) - 1
    assert not model.unclear


@pytest.mark.parametrize("name", LIMITS_ON_A_BAR)
def test_the_model_trades_limits_on_the_way(name) -> None:  # noqa: ANN001
    orders, bar, fills, left, liquidations = LIMITS_ON_A_BAR[name]
    model = Model(EQUITY, tick=1.0)
    model.bar(T0, T0 + SEC, _flat(50_000.0))
    model.waiting = [(kind, BTC, quantity, price) for kind, quantity, price in orders]
    model.bar(T0 + SEC, T0 + 2 * SEC, bar)
    assert model.fills == [(BTC, *fill) for fill in fills]
    assert (model.balance, model.liquidations) == (_near(left), liquidations)
    assert not model.unclear


def test_the_model_trades_at_the_open_before_it_settles_inside_the_bar() -> None:
    # 2 are closed at the open. A stop leaves 1. A limit that the open is past
    # trades at its own price and makes 3.
    for order, first, held, left in [(None, 45_200.0, 0, 323.84),
                                     (("stop", BTC, -1.0, 46_000.0), 45_300.0, 1, 5_196.58),
                                     (("limit", BTC, 1.0, 46_000.0), 45_900.0, 3, 9_813.1)]:
        model = Model(EQUITY, [(T0 + 5 * SEC // 2, {BTC: 0.001})])
        model.bar(T0, T0 + SEC, _flat(50_000.0))
        model.fill(BTC, 2.0, 50_000.0)
        model.waiting = [order] if order else []
        model.bar(T0 + SEC, T0 + 2 * SEC, _flat(50_000.0))
        model.bar(T0 + 2 * SEC, T0 + 3 * SEC, _flat(first))
        assert [payment[3:5] for payment in model.payments] == ([(first, held)] if held else [])
        assert model.balance == _near(left)


@pytest.mark.parametrize("half", [5, 6])
def test_the_model_closes_a_bar_that_funding_sinks(half) -> None:  # noqa: ANN001
    model = Model(EQUITY, [(T0 + half * SEC // 2, {BTC: 0.003})])
    model.bar(T0, T0 + SEC, _flat(50_000.0))
    model.fill(BTC, 2.0, 50_000.0)
    model.bar(T0 + 2 * SEC, T0 + 3 * SEC, (45_300.0, 45_310.0, 45_290.0, 45_300.0))
    assert model.fills[1:] == [(BTC, -2.0, 45_300.0)]
    assert (model.balance, model.liquidations) == (_near(251.96), 1)


def test_the_model_settles_funding() -> None:
    # The numbers of test_funding_payments_come_as_arrays and of
    # test_funding_of_a_bar_is_paid_for_what_traded_at_its_open.
    rates = [(T0 + SEC // 2, {BTC: 0.001}), (T0 + 2 * SEC, {BTC: -0.0005})]
    model = Model(EQUITY, rates)
    _play(model, [50_000.0, 50_100.0, 50_200.0, 50_300.0], [(BTC, 2.0)])
    assert model.payments == [
        (T0 + SEC // 2, BTC, 0.001, 50_000.0, 2.0, _near(-100.0)),
        (T0 + 2 * SEC, BTC, -0.0005, 50_100.0, 2.0, _near(50.1))]
    assert model.equity() == _near(10_510.1)

    model = Model(EQUITY, [(T0 + half * SEC // 2, {BTC: 0.001}) for half in (2, 3, 4, 5)])
    model.bar(T0, T0 + SEC, _flat(50_000.0))
    model.waiting.append(("market", BTC, 1.0, None))
    model.bar(T0 + SEC, T0 + 2 * SEC, (50_200.0, 50_500.0, 50_100.0, 50_400.0))
    model.waiting.append(("market", BTC, -1.0, None))
    model.bar(T0 + 2 * SEC, T0 + 3 * SEC, (50_300.0, 50_600.0, 50_200.0, 50_500.0))
    assert [payment[3] for payment in model.payments] == [50_200.0, 50_400.0]
    assert model.balance == _near(9_959.2)


def test_the_model_closes_the_worst_leg_first() -> None:
    # 1 bought at 50 000 and 10 at 1000: fees 20 and 4. The first falls to
    # 39 200, the second stands at 1100: 9976 - 10 800 + 1000 is less than the
    # margin of 251. After it is closed 160.32 is left against 44.
    model = Model(EQUITY)
    model.trade(T0, BTC, 50_000.0)
    model.fill(BTC, 1.0, 50_000.0)
    model.trade(T0 + SEC, ETH, 1_000.0)
    model.fill(ETH, 10.0, 1_000.0)
    model.trade(T0 + 2 * SEC, ETH, 1_100.0)
    model.trade(T0 + 3 * SEC, BTC, 39_200.0)
    assert model.fills[2:] == [(BTC, -1.0, 39_200.0)]
    assert (model.balance, model.covered) == (_near(-839.68), 0.0)
    assert model.equity() == _near(160.32)

    # At 1080 nothing is left: PnL 800, fee 4.32.
    model.trade(T0 + 4 * SEC, ETH, 1_080.0)
    assert model.fills[3:] == [(ETH, -10.0, 1_080.0)]
    assert (model.balance, model.covered) == (0.0, _near(44.0))
    assert model.liquidations == 2


TICK = 25.0
# Market orders and stops everywhere, except for "bars with limits": no stops.
BARS = ["bars", "bars with limits", "bars with limits and stops"]
KINDS = ["trades of one symbol", "trades of two symbols", *BARS]


def _symbols_of(kind: str) -> list[int]:
    return [BTC, ETH] if kind == "trades of two symbols" else [BTC]


def _close(value):  # noqa: ANN001, ANN202
    # The average entry is kept to 1e-8, and a run has some thirty fills of it.
    return pytest.approx(value, rel=0, abs=1e-5)


def _on_tick(price: float) -> float:
    return max(TICK, round(price / TICK) * TICK)


def _random_limits(rng: random.Random, model: Model, orders: list) -> None:
    """Draws up to three, a few of them past the price already."""
    if len(model.limits) > 2 or model.balance < 200 or rng.random() > 0.4:
        return
    side, mark = rng.choice((1, -1)), model.marks[BTC]
    for _ in range(rng.choice((1, 2, 3))):
        price = _on_tick(mark * (1 - side * rng.uniform(-0.003, 0.03)))
        size = round(model.balance * rng.uniform(1, 12) / mark, 3)
        model.waiting.append(("limit", BTC, side * size, price))
        orders.append(("limit_buy" if side > 0 else "limit_sell", price, size, NAMES[BTC]))


def _random_orders(rng: random.Random, model: Model, number: int, plan: dict, kind: str) -> None:
    """Draws the orders of a record from what the model holds, for both."""
    orders = plan.setdefault(number, [])
    on_bars, often = kind in BARS, 0.6 if kind in BARS else 0.3
    if "limits" in kind:
        _random_limits(rng, model, orders)
    for symbol, mark in model.marks.items():
        if rng.random() > 0.4:
            continue
        held = model.legs.get(symbol, (0.0, 0.0))[0]
        size = round(model.balance * rng.uniform(1, 25) / mark, 3)
        side = rng.choice((1, -1))
        choice = rng.random()
        if held and choice < 0.2:
            quantity = -held
        elif held and choice < 0.4:
            quantity = round(-held * rng.uniform(0.1, 0.9), 3)
        elif model.balance > 200:
            quantity = side * size  # opens, adds, closes a part or turns over
        else:
            continue
        if not quantity:
            continue
        orders.append(("market_buy" if quantity > 0 else "market_sell", abs(quantity),
                       NAMES[symbol]))
        held = round(held + quantity, 8)
        if on_bars:
            model.waiting.append(("market", symbol, quantity, None))
        else:
            model.fill(symbol, quantity, mark)
        part = round(held * rng.choice((1, 1, 0.5)), 3)
        if (part and not model.stops and kind != "bars with limits"
                and rng.random() < often):
            away = rng.uniform(0.01, 0.08)
            trigger = _on_tick(mark * (1 - away if held > 0 else 1 + away))
            if on_bars:
                model.waiting.append(("stop", symbol, -part, trigger))
            else:
                model.stops.append((symbol, -part, trigger))
            orders.append(("stop_market", "sell" if part > 0 else "buy", trigger, abs(part),
                           NAMES[symbol]))


def _random_funding(rng: random.Random, seconds: int, top: float) -> list:
    halves = sorted(rng.sample(range(2 * seconds), seconds // 4))
    return [(half / 2, {symbol: rng.choice((1, -1)) * rng.uniform(top / 10, top)
                        for symbol in NAMES}) for half in halves]


def _nanoseconds(funding: list) -> list:
    return [(T0 + round(second * SEC), rates) for second, rates in funding]


def _gap(rng: random.Random) -> float:
    return rng.choice((0.9, 1.1)) if rng.random() < 0.08 else 1.0


def _random_trades(rng: random.Random, kind: str, *, tracked: bool = True):  # noqa: ANN202
    funding = _random_funding(rng, 40, 0.003)
    model = Model(EQUITY, _nanoseconds(funding), tick=TICK, tracked=tracked)
    symbols = _symbols_of(kind)
    price = {symbol: 50_000.0 * symbol for symbol in symbols}
    trades, seen, plan = [], [], {}
    for i in range(40):
        symbol = rng.choice(symbols)
        price[symbol] = _on_tick(price[symbol] * _gap(rng) * (1 + rng.gauss(0, 0.012)))
        trades.append((T0 + i * SEC, price[symbol], symbol))
        model.trade(T0 + i * SEC, symbol, price[symbol])
        seen.append(model.balance)
        _random_orders(rng, model, i + 1, plan, kind)
    model.check()
    return model, funding, plan, seen, trades


def _random_bars(rng: random.Random, kind: str, *, tracked: bool = True):  # noqa: ANN202
    funding = _random_funding(rng, 40, 0.0005)
    model = Model(EQUITY, _nanoseconds(funding), tick=TICK, tracked=tracked)
    close, end = 50_000.0, 0
    bars, seen, plan = [], [], {}
    for i in range(30):
        start = end + rng.choice((0, 0, 0, 1))
        end = start + 1
        first = _on_tick(close * _gap(rng) * (1 + rng.gauss(0, 0.004)))
        close = _on_tick(first * (1 + rng.gauss(0, 0.015)))
        high = _on_tick(max(first, close) * (1 + abs(rng.gauss(0, 0.01))))
        low = _on_tick(min(first, close) * (1 - abs(rng.gauss(0, 0.01))))
        bars.append((T0 + start * SEC, T0 + end * SEC, first, high, low, close))
        model.bar(T0 + start * SEC, T0 + end * SEC, (first, high, low, close))
        seen.append(model.balance)
        _random_orders(rng, model, i + 1, plan, kind)
    model.check()
    return model, funding, plan, seen, bars


def _replay(kind: str, stack, plan, records, folder, attach=None):  # noqa: ANN001, ANN202
    """The same records and orders through the runner."""
    symbols = _symbols_of(kind)
    strategy = Plan(stack, plan, symbols)
    bt = _runner(strategy, stack, tick=TICK, attach=attach)
    if kind in BARS:
        start, end, *prices = (np.array(column) for column in zip(*records))
        stats = bt.run_bars(start, end, *prices, np.ones(len(records)), "BTCUSDT")
    elif len(symbols) == 1:
        ts, prices, _ = zip(*records)
        stats = bt.run_ohlcv(np.array(ts), np.array(prices), "BTCUSDT")
    else:
        ts, prices, ids = zip(*records)
        stats = bt.run_tape(_write_tape(folder / "tape", ts, prices, ids))
    return bt, strategy, stats


def _draw(kind: str, seed: int, *, tracked: bool = True):  # noqa: ANN202
    rng = random.Random(seed)
    draw = _random_bars if kind in BARS else _random_trades
    return draw(rng, kind, tracked=tracked)


def _fills_of(stack) -> list:  # noqa: ANN001
    return [(fill["symbol"], fill["quantity"] * (1 if fill["side"] == "buy" else -1),
             fill["price"]) for fill in stack.executor().fills_list()]


# The draw has to reach what it is there for.
REACHED = {
    "trades of one symbol": {"liquidations": 60, "payments": 500, "debts": 40, "own_debts": 3},
    "trades of two symbols": {"liquidations": 120, "payments": 1_000, "debts": 40},
    "bars": {"liquidations": 100, "payments": 700, "debts": 40, "own_debts": 3, "early_stops": 4},
    "bars with limits": {
        "liquidations": 150, "payments": 700, "debts": 50, "made": 1_000, "canceled_limits": 200,
        "sunk_by_limits": 40},
    "bars with limits and stops": {
        "liquidations": 150, "payments": 700, "debts": 50, "made": 1_000, "canceled_limits": 200,
        "sunk_by_limits": 40, "early_stops": 8},
}


@pytest.mark.parametrize("kind", KINDS)
def test_random_runs_match_the_model(kind, tmp_path) -> None:  # noqa: ANN001
    reached = dict.fromkeys(["runs", *REACHED[kind]], 0)
    seeds = 200 if kind in BARS else 120
    for seed in range(seeds):
        model, funding, plan, seen, records = _draw(kind, seed)
        if model.unclear:
            continue
        folder = tmp_path / str(seed)
        folder.mkdir()
        stack = _stack()
        _set_funding(stack, folder, [(second, symbol, rate) for second, rates in funding
                                     for symbol, rate in rates.items()])

        bt, strategy, stats = _replay(kind, stack, plan, records, folder)

        where = f"{kind}, seed {seed}"
        assert _fills_of(stack) == [_close(fill) for fill in model.fills], where
        assert strategy.seen == _close(seen), where
        assert stack.account().equity() == _close(model.balance), where
        held = bt.open_positions()
        assert held["symbol"].tolist() == sorted(model.legs), where
        for symbol, side, quantity, entry in zip(
                held["symbol"].tolist(), held["side"], held["quantity"], held["entry_price"]):
            assert (-quantity if side else quantity, entry) == _close(model.legs[symbol]), where
        assert stack.account().position_count() == len(model.legs), where
        paid = bt.funding_payments()
        assert list(zip(*(paid[key].tolist() for key in PAYMENT_KEYS))) == [
            (time, symbol, *map(_close, rest)) for time, symbol, *rest in model.payments], where
        assert stats["liquidations"] == model.liquidations, where
        assert stats["total_pnl"] == _close(model.pnl), where
        assert stats["total_fees"] == _close(model.fees), where
        assert stats["covered_loss"] == _close(model.covered), where
        assert stats["final_equity"] == _close(model.equity()), where
        _assert_one_set_of_books(stack, stats)

        for name in reached:
            reached[name] += {
                "runs": 1, "payments": len(model.payments), "debts": model.covered > 0,
                "own_debts": model.covered > 0 and not model.liquidations,
            }.get(name, getattr(model, name, 0))
    assert reached["runs"] >= 0.95 * seeds
    for name, least in REACHED[kind].items():
        assert reached[name] >= least, name


@pytest.mark.parametrize("kind", KINDS)
def test_random_runs_that_are_not_tracked_match_the_fills_of_the_model(kind, tmp_path) -> None:  # noqa: ANN001
    for seed in range(120):
        model, _, plan, _, records = _draw(kind, seed, tracked=False)
        folder = tmp_path / str(seed)
        folder.mkdir()
        stack = _stack()

        _, _, stats = _replay(kind, stack, plan, records, folder, {"track_account": False})

        assert _fills_of(stack) == [_close(fill) for fill in model.fills], seed
        assert stats["total_pnl"] == _close(model.pnl), seed
        assert stats["total_fees"] == _close(model.fees), seed
        assert stats["net_pnl"] == _close(model.pnl - model.fees), seed
        assert stack.account().equity() == EQUITY, seed
