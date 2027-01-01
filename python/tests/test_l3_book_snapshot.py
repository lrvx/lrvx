"""``L3Book.build_from_snapshot`` and the 8192 orders the book holds."""
from __future__ import annotations

import re

import pytest

import lrvx

MAX_ORDERS = 8192


def order(order_id, price, quantity=1.0, side="buy"):
    return {"id": order_id, "price": price, "quantity": quantity, "side": side}


def rising_bids(count):
    return [order(100 + i, 10.0 + i) for i in range(count)]


def numbers_in(text):
    return {int(n) for n in re.findall(r"\d+", text)}


def held_book():
    """A book with two bids at one price, a bid below and an ask."""
    book = lrvx.L3Book()
    assert book.add_order(1, 50.0, 1.0, "buy") == "ok"
    assert book.add_order(2, 49.0, 2.0, "buy") == "ok"
    assert book.add_order(3, 50.0, 4.0, "buy") == "ok"
    assert book.add_order(4, 60.0, 8.0, "sell") == "ok"
    return book


def test_a_snapshot_that_fits_replaces_the_book_and_returns_none():
    book = held_book()
    orders = [order(7, 30.0, 3.0), order(8, 70.0, 5.0, "sell"), order(9, 30.0, 1.5)]
    assert book.build_from_snapshot(orders) is None
    exported = book.export_snapshot()
    assert sorted(exported, key=lambda o: o["id"]) == orders
    assert [o["id"] for o in exported if o["side"] == "buy"] == [7, 9]
    assert (book.best_bid(), book.best_ask()) == (30.0, 70.0)
    assert book.build_from_snapshot([]) is None
    assert book.export_snapshot() == []
    assert (book.best_bid(), book.best_ask()) == (None, None)


def test_a_snapshot_of_exactly_the_limit_fits():
    book = lrvx.L3Book()
    assert book.build_from_snapshot(rising_bids(MAX_ORDERS)) is None
    assert book.export_snapshot() == rising_bids(MAX_ORDERS)
    assert book.best_bid() == 10.0 + MAX_ORDERS - 1
    assert book.add_order(1, 5.0, 1.0, "buy") == "no_capacity"


@pytest.mark.parametrize("count", [MAX_ORDERS + 1, 10_000])
def test_a_snapshot_over_the_limit_raises_with_both_numbers(count):
    with pytest.raises(ValueError) as caught:
        lrvx.L3Book().build_from_snapshot(rising_bids(count))
    assert str(caught.value) == (
        f"build_from_snapshot: the list has {count} orders, the book holds at most {MAX_ORDERS}"
    )


def test_entries_are_counted_not_distinct_ids():
    with pytest.raises(ValueError) as caught:
        lrvx.L3Book().build_from_snapshot([order(1, 50.0)] * (MAX_ORDERS + 1))
    assert {MAX_ORDERS, MAX_ORDERS + 1} <= numbers_in(str(caught.value)), str(caught.value)

    book = lrvx.L3Book()
    first = order(1, 50.0, 3.0)
    assert book.build_from_snapshot([first] + [order(1, 51.0)] * (MAX_ORDERS - 1)) is None
    assert book.export_snapshot() == [first]


def test_a_refused_snapshot_leaves_the_book_as_it_was():
    book = held_book()
    before = book.export_snapshot()
    with pytest.raises(ValueError):
        book.build_from_snapshot(rising_bids(MAX_ORDERS + 1))

    assert book.export_snapshot() == before
    assert (book.best_bid(), book.best_ask()) == (50.0, 60.0)
    assert book.bid_at_price(50.0) == 5.0
    assert book.ask_at_price(60.0) == 8.0
    assert book.bid_at_price(10.0) == 0.0

    # It goes on working: ids of the refused list are unknown to it.
    assert book.modify_order(3, 6.0) == "ok"
    assert book.bid_at_price(50.0) == 7.0
    assert book.remove_order(100) == "not_found"
    assert book.add_order(100, 51.0, 1.0, "buy") == "ok"
    assert book.add_order(1, 51.0, 1.0, "buy") == "extant"
    assert book.best_bid() == 51.0
    assert [book.remove_order(i) for i in (100, 1, 3)] == ["ok"] * 3
    assert book.best_bid() == 49.0


def test_a_refused_snapshot_leaves_an_empty_book_empty():
    book = lrvx.L3Book()
    with pytest.raises(ValueError):
        book.build_from_snapshot(rising_bids(MAX_ORDERS + 1))
    assert book.export_snapshot() == []
    assert (book.best_bid(), book.best_ask()) == (None, None)


def test_a_full_book_stays_full_after_a_refused_snapshot():
    book = lrvx.L3Book()
    book.build_from_snapshot(rising_bids(MAX_ORDERS))
    with pytest.raises(ValueError):
        book.build_from_snapshot([order(1, 1.0)] * (MAX_ORDERS + 1))
    assert book.export_snapshot() == rising_bids(MAX_ORDERS)
    assert book.add_order(1, 5.0, 1.0, "buy") == "no_capacity"
    assert book.remove_order(100) == "ok"
    assert book.add_order(1, 5.0, 1.0, "buy") == "ok"
    assert book.add_order(2, 5.0, 1.0, "buy") == "no_capacity"
