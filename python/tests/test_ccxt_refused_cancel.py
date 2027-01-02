"""A cancel or a modify that the exchange refuses because the order is over.

The update that told of the fill may have been lost while the orders stream
stayed open. The refusal was reported to on_error and nothing else happened: the
strategy kept a position of zero and an order that looked alive, and every later
cancel was refused the same way. The broker now asks where the order stands.
"""
from __future__ import annotations

import asyncio
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

from support.fake_ccxt import (  # noqa: E402
    ExchangeError, NetworkError, OrderNotFound, RequestTimeout)
from test_ccxt_start_stop import BTC, Exchange as AnsweringExchange, play  # noqa: E402


class InvalidOrder(ExchangeError):
    pass


CANCELS = {"cancel": lambda st, order: st.cancel_order(order),
           "cancel all": lambda st, order: st.cancel_all_orders()}
each_cancel = pytest.mark.parametrize("cancel", CANCELS.values(), ids=CANCELS)


class Exchange(AnsweringExchange):
    """Limit orders rest until the test fills them. `refusal` is what it says to a
    cancel or an edit of an order that is over, `fails` what it says to any."""

    def __init__(self, *symbols, refusal=OrderNotFound("no such order"), fails=None, **options):
        super().__init__(*symbols, **options)
        self.refusal, self.fails = refusal, fails
        self.asked_about = []
        self.fetch_fails = None

    async def _refuse(self, call, oid):
        self.asked_about.append((call, oid))
        await self._wait(call)
        if self.fails is not None:
            raise self.fails
        if oid not in self.orders or self.orders[oid]["status"] != "open":
            raise self.refusal

    async def cancel_order(self, oid, sym=None, params=None):
        await self._refuse("cancel", oid)
        self.orders[oid]["status"] = "canceled"
        return dict(self.orders[oid])

    async def edit_order(self, oid, sym, type_, side, qty, price=None, *params):
        await self._refuse("edit", oid)
        return await super().edit_order(oid, sym, type_, side, qty, price, *params)

    async def fetch_order(self, oid, sym=None, params=None):
        self.asked_about.append(("fetch", oid))
        if self.fetch_fails is not None:
            await self._wait("fetch")
            raise self.fetch_fails
        return await super().fetch_order(oid, sym, params)


async def rest(s, *prices):
    """Limit orders to buy 1.0 that are on the book. Returns their ids."""
    orders = [s.strategy.limit_buy(price, 1.0) for price in prices or (99.0,)]
    # The broker asks about the orders a few times after the stream has opened.
    await asyncio.sleep(100)
    assert [status for _, status, *_ in s.strategy.heard] == ["ACCEPTED"] * len(orders)
    s.strategy.heard.clear()
    s.exchange.asked_about.clear()
    return orders


def about(order, *events):
    return [(order, *event) for event in events]


@each_cancel
@pytest.mark.parametrize("refusal", [
    OrderNotFound("no such order"), InvalidOrder("ORDER_CLOSED"), ExchangeError("ORDER_FINISHED")],
    ids=lambda e: type(e).__name__)
def test_a_cancel_of_a_filled_order_finds_the_fill(cancel, refusal):
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 1.0, 98.5)
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert x.asked_about == [("cancel", "100"), ("fetch", "100")]
        assert s.strategy.heard == about(order, ("FILLED", 1.0, 98.5))
        assert s.position == 1.0
        assert s.errors == [(s.errors[0][0], f"{type(refusal).__name__}: {refusal}")]
        x.push("100")
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert len(x.asked_about) == 2 and len(s.strategy.heard) == 1 and s.position == 1.0

    x = Exchange(refusal=refusal)
    play(script, x)


@each_cancel
@pytest.mark.parametrize("status", ["canceled", "expired"])
def test_a_cancel_finds_what_was_filled_before_the_order_ended(cancel, status):
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 0.4, 99.0)
        x.orders["100"]["status"] = status
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        [fill, end] = s.strategy.heard
        assert fill == (order, "PARTIALLY_FILLED", 0.4, 99.0)
        assert end[:2] == (order, {"canceled": "CANCELED", "expired": "EXPIRED"}[status])
        assert s.position == 0.4 and len(s.errors) == 1

    x = Exchange()
    play(script, x)


@each_cancel
@pytest.mark.parametrize("told_after, questions", [(0.05, 0), (0.15, 1)],
                         ids=["before the refusal", "before the answer"])
def test_a_fill_that_the_stream_tells_of_counts_once(cancel, told_after, questions):
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 1.0, 99.0)
        cancel(s.strategy, order)
        await asyncio.sleep(told_after)
        x.push("100")
        await asyncio.sleep(3)
        assert x.asked_about == [("cancel", "100")] + [("fetch", "100")] * questions
        assert s.strategy.heard == about(order, ("FILLED", 1.0, 99.0)) and s.position == 1.0

    x = Exchange()
    play(script, x)


@each_cancel
def test_an_order_that_is_still_open_stays_as_it_is(cancel):
    async def script(s):
        [order] = await rest(s)
        x.fails = ExchangeError("try again later")
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert x.asked_about == [("cancel", "100"), ("fetch", "100")]
        assert s.strategy.heard == [] and len(s.errors) == 1
        x.fails = None
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert s.strategy.heard == about(order, ("CANCELED",)) and len(s.errors) == 1

    x = Exchange()
    play(script, x)


@each_cancel
@pytest.mark.parametrize("error", [NetworkError("lost"), RequestTimeout("slow"), ValueError("bad")],
                         ids=lambda e: type(e).__name__)
def test_an_error_that_is_no_answer_of_the_exchange_asks_nothing(cancel, error):
    async def script(s):
        [order] = await rest(s)
        x.fails = error
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert x.asked_about == [("cancel", "100")]
        assert [text for _, text in s.errors] == [f"{type(error).__name__}: {error}"]

    x = Exchange()
    play(script, x)


@each_cancel
@pytest.mark.parametrize("answer, problems", [
    (OrderNotFound("nor here"), ["OrderNotFound: no such order"]),
    (RequestTimeout("slow"), ["OrderNotFound: no such order", "RequestTimeout: slow"])],
    ids=["not found", "no answer"])
def test_a_question_without_an_answer_leaves_the_order_to_the_stream(cancel, answer, problems):
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 1.0, 99.0)
        x.fetch_fails = answer
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert x.asked_about == [("cancel", "100"), ("fetch", "100")]
        assert sorted(text for _, text in s.errors) == problems and s.strategy.heard == []
        x.push("100")
        await asyncio.sleep(3)
        assert s.strategy.heard == about(order, ("FILLED", 1.0, 99.0)) and s.position == 1.0

    x = Exchange()
    play(script, x)


@each_cancel
def test_an_exchange_without_fetch_order_is_not_asked(cancel):
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 1.0, 99.0)
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert x.asked_about == [("cancel", "100")]
        assert [text for _, text in s.errors] == ["OrderNotFound: no such order"]

    x = Exchange()
    x.has = {**x.has, "fetchOrder": False}
    play(script, x)


def test_no_question_holds_up_a_cancel():
    async def script(s):
        first, second, third = await rest(s, 99.0, 98.0, 97.0)
        x.fill_unseen("100", 1.0, 99.0)
        x.fill_unseen("101", 1.0, 98.0)
        s.strategy.cancel_all_orders()
        await asyncio.sleep(3)
        assert sorted(x.asked_about[:3]) == [("cancel", "100"), ("cancel", "101"),
                                             ("cancel", "102")]
        assert sorted(x.asked_about[3:]) == [("fetch", "100"), ("fetch", "101")]
        assert sorted(s.strategy.heard) == [(first, "FILLED", 1.0, 99.0),
                                            (second, "FILLED", 1.0, 98.0), (third, "CANCELED")]
        assert s.position == 2.0 and len(s.errors) == 2

    x = Exchange()
    play(script, x)


@each_cancel
def test_two_cancels_of_one_order_find_one_fill(cancel):
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 1.0, 99.0)
        s.strategy.cancel_order(order)
        cancel(s.strategy, order)
        await asyncio.sleep(3)
        assert s.strategy.heard == about(order, ("FILLED", 1.0, 99.0)) and s.position == 1.0

    x = Exchange()
    play(script, x)


@each_cancel
def test_the_broker_closes_after_the_answer(cancel):
    async def script(s):
        orders.extend(await rest(s))
        x.fill_unseen("100", 1.0, 99.0)
        await s.cancel_run()
        await s.broker.close()
        assert s.strategy.heard == about(orders[0], ("FILLED", 1.0, 99.0)) and s.position == 1.0
        assert [running for _, running in x.closed] == [0]

    x, orders = Exchange(), []
    play(script, x, {"on_stop": lambda st: cancel(st, orders[0])})


def test_the_refusal_is_told_for_an_order_that_a_subclass_keeps_itself():
    """The broker knows the id of such an order and nothing else of it."""
    async def script(s):
        async def place_limit(sym, side, sig):
            answer = await x.create_limit_buy_order(sym, sig.quantity, sig.price)
            s.broker._lrvx_to_ccxt_order[sig.order_id] = answer["id"]

        s.broker._place_limit = place_limit
        order = s.strategy.limit_buy(99.0, 1.0)
        await asyncio.sleep(1)
        x.fill_unseen("100", 1.0, 99.0)
        s.strategy.cancel_order(order)
        await asyncio.sleep(1)
        s.strategy.modify_order(order, 98.0, 1.0)
        await asyncio.sleep(1)
        assert x.asked_about == [("cancel", "100"), ("edit", "100")]
        assert [text for _, text in s.errors] == ["OrderNotFound: no such order"] * 2

    x = Exchange()
    play(script, x)


def test_a_modify_of_a_filled_order_finds_the_fill():
    async def script(s):
        [order] = await rest(s)
        x.fill_unseen("100", 1.0, 99.0)
        s.strategy.modify_order(order, 98.0, 1.0)
        s.strategy.modify_order(order, 97.0, 1.0)
        await asyncio.sleep(3)
        assert x.asked_about == [("edit", "100"), ("fetch", "100")]
        assert s.strategy.heard == about(order, ("FILLED", 1.0, 99.0)) and s.position == 1.0
        assert [text for _, text in s.errors][0] == "OrderNotFound: no such order"

    x = Exchange()
    play(script, x)


def test_a_modify_that_is_refused_for_what_it_asks_costs_no_question():
    async def script(s):
        [order] = await rest(s)
        x.fails = InvalidOrder("price out of range")
        s.strategy.modify_order(order, 1.0, 1.0)
        await asyncio.sleep(3)
        assert x.asked_about == [("edit", "100")] and len(s.errors) == 1

    x = Exchange()
    play(script, x)


def test_a_cancel_sent_during_an_edit_asks_once_about_the_order_that_took_its_place():
    """The edit replaced the order, and the new one is filled by the time the cancel
    that waited for its id gets to the exchange."""
    async def script(s):
        [order] = await rest(s)
        edit = x.edit_order

        async def filled_at_once(*args):
            answer = await edit(*args)
            x.fill_unseen(answer["id"], 1.0, 98.0)
            return answer

        x.on_edit, x.edit_order = {"replace": True}, filled_at_once
        s.strategy.modify_order(order, 98.0, 1.0)
        await asyncio.sleep(0.05)
        s.strategy.cancel_order(order)
        await asyncio.sleep(3)
        assert [c for c in x.asked_about if c[1] == "101"] == [("cancel", "101"), ("fetch", "101")]
        assert (order, "FILLED", 1.0, 98.0) in s.strategy.heard and s.position == 1.0

    x = Exchange()
    play(script, x)
