"""What a backtest shows its simulator and its strategy, end to end.

Bars that overlap or end together, data of an outage and the reach of the
slippage models. Tapes, bars and outages are in Unix time, and the engine
clock of a Python process is not, so a mix-up of the two shows here.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

SEC = 1_000_000_000
MIN = 60 * SEC
T0 = 1_788_220_800 * SEC


class Recorder(lrvx.Strategy):
    """Keeps what it is shown; `act(strategy, count)` runs in every callback of
    a bar or a trade with the number of those seen so far."""

    def __init__(self, symbols, act=None):
        super().__init__(symbols)
        self._act = act
        self.bars = []
        self.trades = []
        self.books = []
        self.fills = []

    def on_bar(self, ctx, bar):
        self.bars.append(bar.close)
        if self._act:
            self._act(self, len(self.bars))

    def on_trade(self, ctx, trade):
        self.trades.append(trade.price)
        if self._act:
            self._act(self, len(self.trades))

    def on_book_update(self, ctx):
        self.books.append((ctx.best_bid, ctx.best_ask))

    def on_fill(self, ctx, ev):
        self.fills.append((ev.side, ev.fill_price, ev.fill_qty))


def _backtest(act=None, tick_size=0.01, stack=None, **slippage):
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "AAA", tick_size=tick_size)
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=100_000.0, **slippage)
    strategy = Recorder([symbol], act)
    runner.set_strategy(strategy)
    if stack is not None:
        runner.set_venue_stack(stack)
    return runner, strategy


def _run_bars(runner, bars, unit=MIN):
    """bars: (start, end, open, high, low, close), the times in units after T0
    or None when unknown."""
    times = [[0 if t is None else T0 + t * unit for t in bar[:2]] for bar in bars]
    start, end = np.array(times, dtype=np.int64).T
    o, h, lo, c = np.array([bar[2:] for bar in bars], dtype=np.float64).T
    return runner.run_bars(start, end, o, h, lo, c, np.ones(len(bars)), "AAA")


def _flat(start, end, price):
    return (start, end, price, price, price, price)


def _record_tape(path, records):
    """records in the order of time: (second, price) for a trade of one lot,
    (second, bids, asks) for a full book."""
    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "AAA", tick_size=0.01)
    recorder = lrvx.BinaryLogRecorderHook(str(path), exchange_name="test")
    recorder.add_symbol(symbol, "AAA")
    feed = lrvx.Runner(registry, on_signal=lambda _signal: None)
    feed.set_market_data_recorder(recorder)
    feed.start()
    for second, *record in records:
        ts = T0 + int(second * SEC)
        if len(record) == 1:
            feed.on_trade(symbol, price=record[0], qty=1.0, is_buy=True, ts_ns=ts)
        else:
            (bid_prices, bid_sizes), (ask_prices, ask_sizes) = (zip(*side) for side in record)
            feed.on_book_snapshot(symbol, bid_prices, bid_sizes, ask_prices, ask_sizes, ts_ns=ts)
    feed.stop()
    return str(path)


# ── Bars of one moment and bars that overlap ─────────────────────────


@pytest.fixture
def executor():
    return lrvx.SimulatedExecutor()


def _in_bar_callback(executor, *orders):
    executor.begin_bar_callback_window()
    for order in orders:
        executor.submit_order(**order)
    executor.end_bar_callback_window()


def _buy(order_id, symbol):
    return dict(id=order_id, side="buy", price=0.0, quantity=1.0, symbol=symbol)


def _filled(executor):
    return [(f["order_id"], f["price"]) for f in executor.fills_list()]


@pytest.mark.parametrize("other_first", [True, False])
def test_an_order_for_another_symbol_takes_no_price_of_the_minute_it_was_sent_after(
        executor, other_first):
    """By hand, both bars of a minute before the strategy or one after the
    other: the order goes out at the open of the next minute."""
    minutes = [(110.0, 121.0, 108.0, 119.0), (120.0, 125.0, 115.0, 122.0)]
    for n, prices in enumerate(minutes, start=1):
        executor.advance_clock(T0 + n * MIN)
        if other_first:
            executor.on_bar_ohlc(2, *prices)
        executor.on_bar_ohlc(1, 50.0, 50.0, 50.0, 50.0)
        if n == 1:
            _in_bar_callback(executor, _buy(7, symbol=2))
        if not other_first:
            executor.on_bar_ohlc(2, *prices)

    assert _filled(executor) == [(7, 120.0)]


def test_a_clock_that_never_moved_tells_nothing(executor):
    executor.on_bar_ohlc(1, 50.0, 50.0, 50.0, 50.0)
    _in_bar_callback(executor, _buy(1, symbol=1), _buy(2, symbol=2))
    executor.on_bar_ohlc(2, 110.0, 121.0, 108.0, 119.0)
    assert _filled(executor) == [(2, 110.0)]
    executor.on_bar_ohlc(1, 51.0, 52.0, 49.0, 50.0)
    assert _filled(executor) == [(2, 110.0), (1, 51.0)]


def test_a_replacement_of_a_held_order_counts_from_when_it_was_made(executor):
    limit = dict(id=1, side="buy", price=200.0, quantity=1.0, type="limit", symbol=2)
    executor.advance_clock(T0 + MIN)
    executor.on_bar_ohlc(1, 50.0, 50.0, 50.0, 50.0)
    _in_bar_callback(executor, limit)

    executor.advance_clock(T0 + 2 * MIN)
    executor.on_bar_ohlc(1, 50.0, 50.0, 50.0, 50.0)
    executor.begin_bar_callback_window()
    assert executor.modify_order(1, 201.0, 3.0, 2) == "accepted"
    executor.end_bar_callback_window()
    executor.on_bar_ohlc(2, 110.0, 121.0, 108.0, 119.0)
    assert _filled(executor) == []

    executor.advance_clock(T0 + 3 * MIN)
    executor.on_bar_ohlc(2, 120.0, 125.0, 115.0, 122.0)
    assert [(f["price"], f["quantity"]) for f in executor.fills_list()] == [(120.0, 3.0)]


def test_a_bar_that_was_open_already_takes_the_order_at_its_close():
    runner, strategy = _backtest(lambda s, n: s.market_buy(1.0) if n == 1 else None)
    _run_bars(runner, [_flat(2, 3, 100.0), (0, 5, 110.0, 130.0, 90.0, 104.0),
                       _flat(5, 6, 120.0)])
    assert strategy.fills == [("buy", 104.0, 1.0)]


def test_a_bar_without_an_opening_time_takes_the_order_at_its_open():
    runner, strategy = _backtest(lambda s, n: s.market_buy(1.0) if n == 1 else None)
    _run_bars(runner, [_flat(None, 1, 100.0), (None, 2, 110.0, 130.0, 90.0, 104.0)])
    assert strategy.fills == [("buy", 110.0, 1.0)]


@pytest.mark.parametrize("long_first", [False, True])
def test_a_long_bar_does_not_fill_orders_younger_than_its_extremes(long_first):
    def rest(strategy, count):
        if count == 1:
            strategy.limit_buy(95.0, 1.0)
            strategy.limit_sell(108.0, 1.0)

    minutes = [(n, n + 1, 100.0, 104.0, 96.0, 100.0) for n in range(4)]
    last = [(4, 5, 100.0, 104.0, 96.0, 100.0), (0, 5, 100.0, 110.0, 90.0, 100.0)]
    if long_first:
        last.reverse()

    runner, strategy = _backtest(rest)
    _run_bars(runner, [*minutes, *last])
    assert strategy.fills == []

    runner, strategy = _backtest(rest)
    _run_bars(runner, [*minutes, *last, (5, 6, 100.0, 110.0, 90.0, 100.0)])
    assert sorted(strategy.fills) == [("buy", 95.0, 1.0), ("sell", 108.0, 1.0)]


# ── Data of an outage ────────────────────────────────────────────────


def _stack(start, end, outage_type="total", unit=SEC):
    """A venue that is down from `start` to `end`, in units after T0."""
    stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=100_000.0)
    stack.venue().schedule_outage_ex(T0 + start * unit, (end - start) * unit,
                                     outage_type=outage_type, on_open_orders="hold")
    return stack


def _book(second, bid, ask):
    return (second, [(bid, 5.0)], [(ask, 5.0)])


RECORDS = [_book(0, 99.9, 100.1), (0.5, 100.0), _book(1, 99.8, 100.2), (1.5, 101.0),
           _book(2, 99.7, 100.3), (2.5, 102.0), _book(3, 99.6, 100.4), (3.5, 103.0)]


@pytest.mark.parametrize("method", ["run_tape", "run_tapes"])
@pytest.mark.parametrize("outage_type, trades, books", [
    ("total", [100.0, 103.0], [(99.9, 100.1), (99.6, 100.4)]),
    ("stale_book", [100.0, 101.0, 102.0, 103.0], [(99.9, 100.1), (99.6, 100.4)]),
    ("submit_only_down", [100.0, 101.0, 102.0, 103.0],
     [(99.9, 100.1), (99.8, 100.2), (99.7, 100.3), (99.6, 100.4)]),
])
def test_records_the_venue_did_not_send_are_not_shown(tmp_path, method, outage_type, trades,
                                                      books):
    tape = _record_tape(tmp_path / "tape", RECORDS)
    runner, strategy = _backtest(stack=_stack(1, 3, outage_type))
    getattr(runner, method)(tape if method == "run_tape" else [tape])
    assert strategy.trades == trades
    assert strategy.books == books


@pytest.mark.parametrize("method", ["run_tape_bars", "run_tape_bars_on_ticks"])
@pytest.mark.parametrize("outage_type, bars", [
    ("total", [100.0, 103.0, 104.0]),
    ("stale_book", [100.0, 101.0, 102.0, 103.0, 104.0]),
])
def test_bars_of_a_tape_that_close_in_an_outage_are_not_shown(tmp_path, method, outage_type,
                                                              bars):
    tape = _record_tape(tmp_path / "tape", [(n + 0.1, 100.0 + n) for n in range(6)])
    runner, strategy = _backtest(stack=_stack(2, 4, outage_type))
    getattr(runner, method)(tape, interval_seconds=1.0, symbol="AAA")
    assert strategy.bars == bars


def test_bars_that_end_in_an_outage_are_not_shown():
    runner, strategy = _backtest(stack=_stack(2, 4, unit=MIN))
    _run_bars(runner, [_flat(n, n + 1, 100.0 + n) for n in range(5)])
    assert strategy.bars == [100.0, 103.0, 104.0]


def test_an_open_position_is_valued_at_the_last_price_of_the_tape(tmp_path):
    """The last trades fall into an outage: the strategy hears of none of them."""
    tape = _record_tape(tmp_path / "tape", [(0, 100.0), (1, 100.0), (2, 110.0), (3, 125.0)])
    runner, strategy = _backtest(lambda s, n: s.market_buy(1.0) if n == 1 else None,
                                 stack=_stack(2, 9))
    stats = runner.run_tape(tape)
    assert strategy.trades == [100.0, 100.0]
    position = runner.open_positions()
    assert list(position["entry_price"]) == [100.0]
    assert list(position["mark_price"]) == [125.0]
    assert stats["unrealized_pnl"] == pytest.approx(25.0, abs=1e-9)


# ── Slippage ─────────────────────────────────────────────────────────


def test_volume_impact_measures_an_order_against_the_whole_side(tmp_path):
    """0.01 at 100 and 1.99 at 99.9 are 99.9005 on average, less 0.01 * 2 / 50.01."""
    tape = _record_tape(tmp_path / "tape", [
        (0, [(100.0, 0.01), (99.9, 50.0)], [(101.0, 5.0)]), (1, 100.0)])
    runner, strategy = _backtest(lambda s, n: s.market_sell(2.0), tick_size=None,
                                 slippage_model="volume_impact", slippage_impact_coeff=0.01)
    runner.run_tape(tape)
    assert strategy.fills == [("sell", 99.86054779, 2.0)]


def test_volume_impact_by_hand(executor):
    executor.set_default_slippage("volume_impact", impact_coeff=0.1)
    executor.on_book_snapshot(1, [(100.0, 5.0), (99.0, 15.0)], [(200.0, 1.0), (201.0, 9.0)])
    executor.submit_order(1, "sell", 0.0, 1.0)
    executor.submit_order(2, "buy", 0.0, 1.0)
    assert _filled(executor) == [(1, 99.5), (2, 202.0)]


@pytest.mark.parametrize("slippage", [
    dict(slippage_model="fixed_ticks", slippage_ticks=500, slippage_tick_size=0.01),
    dict(slippage_model="fixed_bps", slippage_bps=20_000.0),
], ids=["fixed_ticks", "fixed_bps"])
@pytest.mark.parametrize("tick_size", [0.01, 0.05])
def test_a_sale_stops_at_one_tick(slippage, tick_size):
    runner, strategy = _backtest(lambda s, n: s.market_sell(1.0) if n == 1 else None,
                                 tick_size=tick_size, **slippage)
    _run_bars(runner, [_flat(0, 1, 1.0), _flat(1, 2, 1.0)])
    assert strategy.fills == [("sell", tick_size, 1.0)]


def test_a_sale_of_a_symbol_without_a_tick_stops_at_the_smallest_price():
    runner, strategy = _backtest(lambda s, n: s.market_sell(1.0) if n == 1 else None,
                                 tick_size=None, slippage_model="fixed_bps",
                                 slippage_bps=20_000.0)
    _run_bars(runner, [_flat(0, 1, 1.0), _flat(1, 2, 1.0)])
    assert strategy.fills == [("sell", 1e-8, 1.0)]


def test_a_purchase_has_no_limit():
    runner, strategy = _backtest(lambda s, n: s.market_buy(1.0) if n == 1 else None,
                                 slippage_model="fixed_ticks", slippage_ticks=500,
                                 slippage_tick_size=0.01)
    _run_bars(runner, [_flat(0, 1, 1.0), _flat(1, 2, 1.0)])
    assert strategy.fills == [("buy", 6.0, 1.0)]
