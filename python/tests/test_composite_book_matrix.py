"""Tests for `lrvx.CompositeBookMatrix`.

Bound from `include/lrvx/book/composite_book_matrix.h`
(`python/composite_book_bindings.h`).
`update_book()` previously had no way to distinguish a delta from a
snapshot at all (it always went in as a snapshot), and the underlying
engine, when it does see a delta, used to zero out the untouched side.
"""
from __future__ import annotations

import lrvx

SYMBOL = 1
EXCHANGE = 0


def test_snapshot_sets_both_sides() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.05], [5.0], 0)

    bid = m.best_bid(SYMBOL)
    ask = m.best_ask(SYMBOL)
    assert bid is not None and bid["price"] == 100.0
    assert ask is not None and ask["price"] == 100.05


def test_bid_only_delta_does_not_wipe_ask_side() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.05], [5.0], 0)

    # A Bybit-style incremental delta that only carries a bid update.
    m.update_book(EXCHANGE, SYMBOL, [99.90], [3.0], [], [], 0, is_delta=True)

    bid = m.bid_for_exchange(SYMBOL, EXCHANGE)
    ask = m.ask_for_exchange(SYMBOL, EXCHANGE)
    assert bid is not None and bid["price"] == 100.0, "99.90 is behind the best bid"
    assert ask is not None, "ask side must survive a bid-only delta"
    assert ask["price"] == 100.05


def test_ask_only_delta_does_not_wipe_bid_side() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.05], [5.0], 0)

    m.update_book(EXCHANGE, SYMBOL, [], [], [100.10], [2.0], 0, is_delta=True)

    bid = m.bid_for_exchange(SYMBOL, EXCHANGE)
    assert bid is not None, "bid side must survive an ask-only delta"
    assert bid["price"] == 100.0


def test_snapshot_with_empty_side_invalidates_that_side() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.05], [5.0], 0)

    # A genuine snapshot with no ask levels means the ask side is empty.
    m.update_book(EXCHANGE, SYMBOL, [101.0], [1.0], [], [], 0, is_delta=False)

    assert m.ask_for_exchange(SYMBOL, EXCHANGE) is None


def test_delta_that_ends_the_best_level_reveals_the_next() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0, 99.9], [10.0, 11.0], [100.1, 100.2], [5.0, 6.0], 0)

    m.update_book(EXCHANGE, SYMBOL, [100.0], [0.0], [100.1], [0.0], 0, is_delta=True)

    assert m.best_bid(SYMBOL) == {"price": 99.9, "quantity": 11.0, "exchange": EXCHANGE}
    assert m.best_ask(SYMBOL) == {"price": 100.2, "quantity": 6.0, "exchange": EXCHANGE}


def test_delta_behind_the_best_level_waits_for_its_turn() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.1], [5.0], 0)

    m.update_book(EXCHANGE, SYMBOL, [99.8], [12.0], [100.3], [7.0], 0, is_delta=True)
    assert m.best_bid(SYMBOL) == {"price": 100.0, "quantity": 10.0, "exchange": EXCHANGE}
    assert m.best_ask(SYMBOL) == {"price": 100.1, "quantity": 5.0, "exchange": EXCHANGE}

    m.update_book(EXCHANGE, SYMBOL, [100.0], [0.0], [100.1], [0.0], 0, is_delta=True)
    assert m.best_bid(SYMBOL) == {"price": 99.8, "quantity": 12.0, "exchange": EXCHANGE}
    assert m.best_ask(SYMBOL) == {"price": 100.3, "quantity": 7.0, "exchange": EXCHANGE}


def test_delta_that_ends_the_last_level_empties_the_side() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.1], [5.0], 0)

    m.update_book(EXCHANGE, SYMBOL, [100.0], [0.0], [], [], 0, is_delta=True)
    assert m.best_bid(SYMBOL) is None
    assert m.bid_for_exchange(SYMBOL, EXCHANGE) is None
    assert m.ask_for_exchange(SYMBOL, EXCHANGE)["price"] == 100.1

    m.update_book(EXCHANGE, SYMBOL, [], [], [100.1], [0.0], 0, is_delta=True)
    assert m.best_ask(SYMBOL) is None


def test_snapshot_after_deltas_leaves_none_of_their_levels() -> None:
    m = lrvx.CompositeBookMatrix()
    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [100.1], [5.0], 0)
    m.update_book(EXCHANGE, SYMBOL, [100.05, 99.0], [1.0, 2.0], [100.07, 101.0], [3.0, 4.0], 0,
                  is_delta=True)

    m.update_book(EXCHANGE, SYMBOL, [99.5], [20.0], [100.5], [21.0], 0)
    assert m.best_bid(SYMBOL) == {"price": 99.5, "quantity": 20.0, "exchange": EXCHANGE}
    assert m.best_ask(SYMBOL) == {"price": 100.5, "quantity": 21.0, "exchange": EXCHANGE}

    m.update_book(EXCHANGE, SYMBOL, [99.5], [0.0], [100.5], [0.0], 0, is_delta=True)
    assert m.best_bid(SYMBOL) is None
    assert m.best_ask(SYMBOL) is None


def test_spread_of_a_locked_market_is_zero() -> None:
    m = lrvx.CompositeBookMatrix()
    assert m.spread(SYMBOL) is None

    m.update_book(EXCHANGE, SYMBOL, [100.0], [10.0], [], [], 0)
    assert m.spread(SYMBOL) is None, "no ask"

    m.update_book(EXCHANGE + 1, SYMBOL, [], [], [100.0], [5.0], 0)
    assert m.spread(SYMBOL) == 0.0, "bid and ask at one price"

    m.update_book(EXCHANGE + 1, SYMBOL, [], [], [100.5], [5.0], 0)
    assert m.spread(SYMBOL) == 0.5

    m.update_book(EXCHANGE + 1, SYMBOL, [], [], [99.5], [5.0], 0)
    assert m.spread(SYMBOL) == -0.5, "crossed between two exchanges"

    m.update_book(EXCHANGE, SYMBOL, [], [], [], [], 0)
    assert m.spread(SYMBOL) is None, "no bid"
