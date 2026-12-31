"""A request on the way to the venue meets the book that stands when it arrives.

The simulated venue has no timers: a request is carried out by the first
record at or after the time it is due. When that record is a book, a request
due before it takes the book that stood until then; one due exactly at its
time takes the new book. Fills carry the time of the record.
"""
from __future__ import annotations

import numpy as np
import pytest

import lrvx

MS = 1_000_000
SEC = 1_000 * MS
T0 = 1_767_225_600 * SEC  # 2026-01-01T00:00:00Z

SNAPSHOT, DELTA, TOP = 0, 1, 2


def _snapshot(ex, bid, ask, symbol=1):
    ex.on_book_snapshot(symbol, [(bid, 10.0)], [(ask, 10.0)])


def _top_of_book(ex, bid, ask, symbol=1):
    ex.on_top_of_book(symbol, (bid, 10.0), (ask, 10.0))


@pytest.fixture(params=[_snapshot, _top_of_book], ids=["snapshot", "top_of_book"])
def quote(request):
    return request.param


@pytest.fixture
def ex():
    """Every request takes 5 ns to arrive."""
    ex = lrvx.SimulatedExecutor()
    ex.set_submit_ack_latency(5)
    ex.set_cancel_ack_latency(5)
    ex.set_replace_ack_latency(5)
    return ex


def _fills(ex):
    return [(f["timestamp_ns"], f["order_id"], f["side"], f["price"], f["quantity"],
             "maker" if f["is_maker"] else "taker") for f in ex.fills_list()]


def test_market_orders_take_the_standing_book(ex, quote):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 0.0, 1.0)
    ex.submit_order(2, "sell", 0.0, 1.0)
    assert _fills(ex) == []
    ex.advance_clock(9)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == [(9, 1, "buy", 101.0, 1.0, "taker"), (9, 2, "sell", 99.0, 1.0, "taker")]


@pytest.mark.parametrize("record_at, price", [(7, None), (8, 103.0), (9, 101.0)])
def test_an_order_due_at_8_and_a_record_around_it(ex, quote, record_at, price):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 0.0, 1.0)
    ex.advance_clock(record_at)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == ([] if price is None else [(record_at, 1, "buy", price, 1.0, "taker")])


def test_a_limit_that_crosses_only_the_standing_book_takes_it(ex, quote):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 101.5, 1.0, "limit")
    ex.advance_clock(9)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == [(9, 1, "buy", 101.0, 1.0, "taker")]


def test_a_limit_that_rests_on_the_standing_book_is_a_maker_for_the_next_one(ex, quote):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 100.0, 1.0, "limit")
    ex.advance_clock(9)
    quote(ex, 98.0, 99.5)
    assert _fills(ex) == [(9, 1, "buy", 100.0, 1.0, "maker")]


def test_a_replacement_meets_the_standing_book(ex, quote):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.submit_order(1, "buy", 95.0, 1.0, "limit")
    ex.advance_clock(6)
    quote(ex, 99.0, 101.0)
    assert ex.order_is_live(1)
    ex.modify_order(1, 101.5, 1.0, 1)
    ex.advance_clock(20)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == [(20, 1, "buy", 101.0, 1.0, "taker")]


def test_a_cancel_due_before_a_book_that_would_fill_the_order_wins(ex, quote):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.submit_order(1, "buy", 100.0, 1.0, "limit")
    ex.advance_clock(6)
    quote(ex, 99.0, 101.0)
    assert ex.order_is_live(1)
    ex.cancel_order(1)
    ex.advance_clock(20)
    quote(ex, 98.0, 99.5)
    assert _fills(ex) == []
    assert not ex.order_is_live(1)


@pytest.mark.parametrize("other_record", [False, True])
def test_a_record_of_another_symbol_in_between_changes_nothing_but_the_time(ex, quote,
                                                                           other_record):
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 0.0, 1.0)
    if other_record:
        ex.advance_clock(8)
        quote(ex, 199.0, 201.0, symbol=2)
    ex.advance_clock(9)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == [(8 if other_record else 9, 1, "buy", 101.0, 1.0, "taker")]


def test_without_a_standing_book_an_order_takes_the_first_one(ex, quote):
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 0.0, 1.0)
    ex.advance_clock(9)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == [(9, 1, "buy", 103.0, 1.0, "taker")]


def test_a_print_is_not_a_standing_book(ex, quote):
    ex.advance_clock(1)
    ex.on_trade(1, 101.0, True)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 0.0, 1.0)
    ex.advance_clock(9)
    quote(ex, 102.0, 103.0)
    assert _fills(ex) == [(9, 1, "buy", 103.0, 1.0, "taker")]


def test_without_latency_an_order_takes_the_book_at_once(quote):
    ex = lrvx.SimulatedExecutor()
    ex.advance_clock(1)
    quote(ex, 99.0, 101.0)
    ex.advance_clock(3)
    ex.submit_order(1, "buy", 0.0, 1.0)
    ex.submit_order(2, "buy", 100.0, 1.0, "limit")
    assert _fills(ex) == [(3, 1, "buy", 101.0, 1.0, "taker")]
    ex.advance_clock(9)
    quote(ex, 98.0, 99.5)
    assert _fills(ex)[1:] == [(9, 2, "buy", 100.0, 1.0, "maker")]


_LEVEL = np.dtype([("price_raw", np.int64), ("qty_raw", np.int64), ("side", np.uint8)])


def _levels(*levels):
    return np.array([(round(price * lrvx.PRICE_SCALE), round(qty * lrvx.VOLUME_SCALE), 0)
                     for price, qty in levels], dtype=_LEVEL)


def _write_books(path, kind):
    """The offer goes 101, 103, 110 at 1, 9 and 20 ms; records after the first are of `kind`."""
    writer = lrvx.DataWriter(str(path))
    offers = [(1, 99.0, 101.0), (9, 102.0, 103.0), (20, 109.0, 110.0)]
    for i, (ms, bid, ask) in enumerate(offers):
        bids, asks = [(bid, 10.0)], [(ask, 10.0)]
        if kind == DELTA and i > 0:
            _, old_bid, old_ask = offers[i - 1]
            bids.append((old_bid, 0.0))
            asks.append((old_ask, 0.0))
        ts = T0 + ms * MS
        assert writer.write_book(ts, ts, i + 1, 1, bids=_levels(*bids), asks=_levels(*asks),
                                 update_type=SNAPSHOT if i == 0 else kind)
    writer.close()


class _BuysOnce(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.sent = False
        self.fills = []

    def _buy(self):
        if not self.sent:
            self.sent = True
            self.market_buy(1.0)

    def on_book_update(self, ctx):
        self._buy()

    def on_trade(self, ctx, trade):
        self._buy()

    def on_fill(self, ctx, ev):
        self.fills.append((ev.side, ev.fill_price, ev.fill_qty, (ev.exchange_ts_ns - T0) // MS))


def _replay(path, latency_ms):
    registry = lrvx.SymbolRegistry()
    assert registry.add_symbol("test", "AAA", tick_size=0.01).id == 1
    runner = lrvx.BacktestRunner(registry, fee_rate=0.0, initial_capital=10_000.0,
                                 submit_ack_latency_ns=latency_ms * MS)
    strategy = _BuysOnce([1])
    runner.set_strategy(strategy)
    runner.run_tape(str(path))
    return strategy.fills


@pytest.mark.parametrize("kind", [SNAPSHOT, DELTA, TOP], ids=["snapshot", "delta", "top_of_book"])
@pytest.mark.parametrize("latency_ms, price, at_ms",
                         [(0, 101.0, 1), (5, 101.0, 9), (8, 103.0, 9), (12, 103.0, 20)])
def test_a_strategy_pays_the_book_that_stood_when_its_order_arrived(tmp_path, kind, latency_ms,
                                                                    price, at_ms):
    _write_books(tmp_path / "tape", kind)
    assert _replay(tmp_path / "tape", latency_ms) == [("buy", price, 1.0, at_ms)]


@pytest.mark.parametrize("latency_ms, price, at_ms", [(0, 101.0, 1), (5, 103.0, 9), (8, 103.0, 9)])
def test_on_a_tape_of_trades_an_order_takes_the_first_print_from_its_due_time_on(
        tmp_path, latency_ms, price, at_ms):
    writer = lrvx.DataWriter(str(tmp_path / "tape"))
    ts = T0 + np.array([1, 9, 20], dtype=np.int64) * MS
    writer.write_trades(ts, ts, np.array([101.0, 103.0, 110.0]), np.ones(3),
                        np.arange(1, 4, dtype=np.uint64), np.ones(3, np.uint32),
                        np.ones(3, np.uint8))
    writer.close()
    assert _replay(tmp_path / "tape", latency_ms) == [("buy", price, 1.0, at_ms)]
