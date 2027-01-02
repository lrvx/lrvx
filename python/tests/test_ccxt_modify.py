"""How CcxtBroker modifies an order, and what the strategy hears meanwhile.

ccxt edits an order in one of two ways. The exchange amends it, and the answer
has the same order id. Or the order is cancelled and a new one is placed, and
the answer has a new id. Until the answer is there nobody can tell a cancelled
order from the first half of a replacement, or whose order an unknown id is.
So the broker keeps the news until then, and a second modify as well.

The exchange here answers an edit when the test says so, and the orders stream
delivers what the test pushes, so every order of the two can be played.
`Desk.settle` runs the loop until nothing is left to do; the longest sleep is the
millisecond of the broker before it subscribes to a stream that broke.
"""
from __future__ import annotations

import asyncio
import itertools
import logging
import os
import random
import sys
import time
from collections import Counter
from types import SimpleNamespace

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
import lrvx.ccxt  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import FakeOrderExchange  # noqa: E402

BTC, ETH = "BTC/USDT", "ETH/USDT"
DEADLINE = 10.0

# An exchange whose edit is a cancel and a new order, and one that has an edit
# of its own and is in none of the tables of flags.
REPLACES = dict(exchange_id="aster", edit_order="emulated")
AMENDS = dict(exchange_id="bybit", edit_order=True)
both_ways = pytest.mark.parametrize("way", [REPLACES, AMENDS], ids=["replaced", "amended"])


def stop_at(price, way):
    """What a stop is modified with on the exchange that replaces, or amends."""
    return {"stopLossPrice" if way is REPLACES else "triggerPrice": price}


CANCELS = {
    "cancel_order": lambda strategy, oid: strategy.cancel_order(oid),
    "cancel_all_orders": lambda strategy, oid: strategy.cancel_all_orders(BTC),
}


def cut_short(what):
    return (f"RuntimeError: {what} was cut short before the exchange answered: "
            "it is not known whether it has taken effect")


def not_tracked(call, oid):
    return f"ValueError: {call}: no ccxt order id tracked for lrvx order_id={oid}"


class OrderNotFound(Exception):
    pass


class RequestTimeout(Exception):
    pass


class HeldExchange(FakeOrderExchange):
    """Edits wait for the test: it changes the order with `amend` or
    `replace`, and lets the broker know with `answer` or `refuse`. The calls named
    in `hold`, of "create" (limit orders), "cancel" and "fetch", wait for
    `release`."""

    def __init__(self, *, edit_order="emulated", market="swap", **options):
        super().__init__(**options)
        self.has = {"editOrder": edit_order}
        for listed in self.markets.values():
            listed["spot"] = market == "spot"
        self.edits = []
        self.pushed = 0
        self.hold = set()
        self.held = []
        self.bare_placement_answer = False

    async def edit_order(self, oid, sym, type_, side, qty, price=None, *params):
        self.calls.append(("edit", oid, sym, type_, side, qty, price))
        self._note("edit", oid, params)
        edit = SimpleNamespace(oid=oid, qty=qty, price=price,
                               answer=asyncio.get_running_loop().create_future())
        self.edits.append(edit)
        return await edit.answer

    async def cancel_order(self, oid, sym=None, params=None):
        self.calls.append(("cancel", oid, sym))
        await self._hold("cancel")
        if oid in self.fail_cancel or self.orders[oid]["status"] != "open":
            raise OrderNotFound(oid)
        self.orders[oid]["status"] = "canceled"
        return {"id": oid} if self.bare_cancel_answer else dict(self.orders[oid])

    async def create_limit_buy_order(self, *args):
        return await self._placed(await super().create_limit_buy_order(*args))

    async def create_limit_sell_order(self, *args):
        return await self._placed(await super().create_limit_sell_order(*args))

    async def _placed(self, order):
        await self._hold("create")
        return {"id": order["id"]} if self.bare_placement_answer else dict(
            self.orders[order["id"]])

    async def fetch_order(self, oid, sym=None, params=None):
        """Answers with the state at the time of the request."""
        order = await super().fetch_order(oid, sym, params)
        await self._hold("fetch")
        return order

    async def _hold(self, call):
        if call in self.hold:
            held = SimpleNamespace(call=call, answer=asyncio.get_running_loop().create_future())
            self.held.append(held)
            await held.answer

    def waiting(self, *calls):
        """What waits for the test, the oldest first: the edits, or the held calls."""
        return [call for call in (self.held if calls else self.edits + self.held)
                if not call.answer.done() and (not calls or call.call in calls)]

    def release(self, call, which=0):
        self.waiting(call)[which].answer.set_result(None)

    # What an edit does to the order.
    def amend(self, edit):
        order = self.orders[edit.oid]
        order.update(amount=edit.qty, remaining=edit.qty - order["filled"],
                     price=edit.price or order["price"])
        return edit.oid

    def replace(self, edit, ending="canceled"):
        """End the order and put a new one in its place; returns the new id."""
        order = self.orders[edit.oid]
        order["status"] = ending
        return self.book(order["symbol"], qty=edit.qty, price=edit.price, type_=order["type"],
                         side=order["side"])

    def carry_out(self, edit):
        return (self.replace if self.has["editOrder"] == "emulated" else self.amend)(edit)

    def book(self, sym, *, qty=1.0, price=50.0, type_="limit", side="buy"):
        """An order on the exchange that the broker has not been told of."""
        oid = str(self._next_id)
        self._next_id += 1
        self.orders[oid] = {
            "id": oid, "symbol": sym, "type": type_, "side": side, "amount": qty, "price": price,
            "status": "open", "filled": 0.0, "remaining": qty, "average": None,
            "timestamp": 1_700_000_000_000}
        return oid

    # What the broker is told of an edit.
    def answer(self, edit, oid, **fields):
        edit.answer.set_result(dict(self.orders[oid], **fields))

    def answer_id_only(self, edit, oid):
        self.answer_with(edit, {"id": oid})

    def answer_with(self, edit, answer):
        edit.answer.set_result(answer)

    def refuse(self, edit, error=None):
        edit.answer.set_exception(error or RequestTimeout("the edit"))

    def push(self, *oids, **fields):
        """Deliver the present state of the orders, in one message."""
        self.pushed += 1
        self._queue("orders").put_nowait([dict(self.orders[oid], **fields) for oid in oids])

    def drop_orders_stream(self):
        self.pushed += 1
        super().drop_orders_stream()

    def sent(self, call):
        return [c[1:] for c in self.calls if c[0] == call]

    def open(self):
        return [oid for oid, order in self.orders.items() if order["status"] == "open"]


class Listener(lrvx.Strategy):
    def __init__(self, symbols):
        super().__init__(symbols)
        self.heard = []

    def _hear(self, event):
        self.heard.append((event.order_id, str(event.status), round(event.fill_qty, 6),
                           round(event.fill_price, 6)))

    def on_fill(self, ctx, event):
        self._hear(event)

    def on_order_update(self, ctx, event):
        self._hear(event)


class OldForm(Listener):
    def on_order_update(self, sym, status, filled, avg):
        self.heard.append((sym, status, filled, avg))


class Desk:
    """A broker over a HeldExchange with one strategy on two symbols."""

    def __init__(self, exchange_id="aster", *, edit_order="emulated", market="swap",
                 broker_class=CcxtBroker, exchange_class=HeldExchange,
                 strategy_class=Listener, **options):
        self.exchange = exchange_class(edit_order=edit_order, market=market)
        self.errors = []
        options = {"retry_initial_delay": 0.001, "retry_max_delay": 0.001,
                   "orders_check_delay": 0.0, **options}
        self.broker = broker_class(exchange_id, exchange=self.exchange,
                                   on_error=lambda where, e: self.errors.append(
                                       f"{type(e).__name__}: {e}"), **options)
        self._strategy_class = strategy_class

    async def play(self, script):
        syms = [await self.broker.add_symbol(s) for s in (BTC, ETH)]
        self.strategy = self._strategy_class(syms)
        self.broker.add_strategy(self.strategy)
        self._run = asyncio.create_task(self.broker.run(streams=("orders",), reconcile=False))
        await self.until(lambda: self.exchange.orders_watched)
        await self.settle()  # the first check of the stream is over
        await script(self)
        await self.settle()
        assert self.news() == [], "the test did not look at this"
        assert self.problems() == [], "the test did not look at this"
        assert self.signals() == []
        for left in ("_running_edits", "_pending_placements", "_order_requests", "_strangers",
                     "_kept_updates"):
            assert not getattr(self.broker, left, None), left
        await self.broker.stop()
        await asyncio.wait({self._run})

    async def until(self, condition):
        deadline = time.monotonic() + DEADLINE
        while not condition():
            assert time.monotonic() < deadline, "nothing more happens"
            await asyncio.sleep(0)

    async def settle(self):
        """Until every pushed update is taken, or waits for a check that waits
        for the test, and nobody can go on without the test: no callback of the
        loop is due but the one that runs, and no timer is set."""
        loop, x = asyncio.get_running_loop(), self.exchange
        await self.until(lambda: (x.orders_watched > x.pushed or x.waiting("fetch"))
                         and not loop._ready
                         and all(timer.cancelled() for timer in loop._scheduled))

    async def reconnect(self):
        """Break the orders stream and let the broker subscribe again. Returns
        the orders it asks about then."""
        asked = len(self.exchange.sent("fetch"))
        self.exchange.drop_orders_stream()
        await self.settle()
        lost = "ConnectionError: orders stream lost"
        assert lost in self.errors  # once per stream, and some have one per symbol
        self.errors = [e for e in self.errors if e != lost]
        return self.asked()[asked:]

    def asked(self):
        """The orders fetch_order was called for."""
        return [oid for oid, *_ in self.exchange.sent("fetch")]

    def signals(self):
        """The tasks of the signals that are not dealt with yet."""
        tasks = asyncio.all_tasks() - {asyncio.current_task(), self._run}
        return [t for t in tasks - set(self.broker._tasks)
                if t.get_coro().__name__ != "watch_orders"]

    def news(self):
        """What the strategy has heard since the last call."""
        heard, self.strategy.heard = self.strategy.heard, []
        return heard

    def problems(self):
        errors, self.errors = self.errors, []
        return errors

    def tracked(self):
        """The orders the broker keeps, as {lrvx id: exchange id}."""
        broker = self.broker
        orders = dict(broker._lrvx_to_ccxt_order)
        ids = sorted(orders.values())
        assert sorted(broker._placed_orders) == sorted(orders)
        assert sorted(broker._order_progress) == ids
        assert sorted(i for of in broker._ccxt_orders_by_sym.values() for i in of) == ids
        assert all(broker._ccxt_orders_by_sym.values())
        return orders

    async def place(self, emit=lambda s: s.limit_buy(99.0, 1.0)):
        oid = emit(self.strategy)
        await self.settle()
        assert self.news() == [(oid, "ACCEPTED", 0.0, 0.0)]
        return oid

    async def modify(self, oid, price=98.0, qty=1.0):
        """Send a modify and return the edit that now waits for its answer."""
        count = len(self.exchange.edits)
        self.strategy.modify_order(oid, price, qty)
        await self.settle()
        assert len(self.exchange.edits) == count + 1, self.errors
        return self.exchange.edits[-1]

    async def modify_later(self, oid, price=98.0, qty=1.0):
        """Send a modify that has to wait: the exchange hears nothing of it."""
        sent = len(self.exchange.calls)
        self.strategy.modify_order(oid, price, qty)
        await self.settle()
        assert len(self.exchange.calls) == sent

    async def modified(self, oid, price=98.0, qty=1.0):
        """Send a modify and let the exchange carry it out. Returns the
        exchange id the order has then."""
        return await self.carried_out(await self.modify(oid, price, qty))

    async def carried_out(self, edit):
        new = self.exchange.carry_out(edit)
        self.exchange.answer(edit, new)
        await self.settle()
        return new


def play(script, *args, **options):
    desk = Desk(*args, **options)
    asyncio.run(desk.play(script))
    return desk


# ── updates wait for the answer ──────────────────────────────────────


def test_the_end_of_an_order_waits_while_it_is_modified_and_a_fill_does_not():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill("100", 0.3, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]
        # Nothing is left of it, whatever the status says.
        x.fill("100", 0.7, 98.0)
        x.push("100", status="open")
        await desk.settle()
        assert desk.news() == []

        x.answer_id_only(edit, "100")
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 0.7, 98.0)]
        x.push("100")
        await desk.settle()
        assert desk.news() == []

    play(script, **AMENDS)


@both_ways
@pytest.mark.parametrize("remaining", [None, 0.7])
def test_a_fill_that_leaves_the_order_open_is_heard_of_during_an_edit(remaining, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill_unseen("100", 0.3, 99.0)
        x.push("100", remaining=remaining)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]
        x.refuse(edit)
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert desk.news() == []

    play(script, **way)


@both_ways
def test_an_order_with_nothing_left_waits_for_the_edit_under_any_status(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill_unseen("100", 1.0, 99.0)
        x.push("100", status="open")
        await desk.settle()
        assert desk.news() == []
        x.refuse(edit)
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert desk.news() == [(oid, "FILLED", 1.0, 99.0)]

    play(script, **way)


@both_ways
def test_an_older_state_after_the_end_that_waits_is_counted_once(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill_unseen("100", 0.4, 99.0)
        older = dict(x.orders["100"])
        x.fill("100", 0.6, 98.0)
        x._queue("orders").put_nowait([older])
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 99.0)]
        x.refuse(edit)
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert desk.news() == [(oid, "FILLED", 0.6, 98.0)]
        assert desk.strategy.position() == pytest.approx(1.0)
        assert desk.tracked() == {}

    play(script, **way)


@both_ways
def test_updates_of_an_unknown_order_of_the_symbol_wait_for_the_answer(way):
    """It could be the order that takes the place of the old one. This one is
    not: somebody else trades on the account."""
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        stranger = x.book(BTC)
        x.push(stranger)
        x.fill(stranger, 0.4, 50.0)
        x.end(stranger, "canceled")
        await desk.settle()
        assert desk.news() == []

        new = await desk.carried_out(edit)
        assert desk.news() == [(0, "ACCEPTED", 0.0, 0.0), (0, "PARTIALLY_FILLED", 0.4, 50.0),
                               (0, "CANCELED", 0.0, 0.0)]
        assert desk.tracked() == {oid: new}

    play(script, **way)


def test_updates_of_other_orders_do_not_wait():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        second = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        other_symbol = await desk.place(lambda s: s.limit_buy(9.0, 1.0, symbol=ETH))
        stranger = x.book(BTC)
        x.push(stranger)
        await desk.settle()
        assert desk.news() == [(0, "ACCEPTED", 0.0, 0.0)]

        edit = await desk.modify(oid)
        x.fill("100", 1.0, 99.0)
        x.fill("101", 0.2, 101.0)
        x.fill("102", 0.3, 9.0)
        x.fill(stranger, 0.4, 50.0)
        x.push(x.book(ETH))
        await desk.settle()
        assert desk.news() == [
            (second, "PARTIALLY_FILLED", 0.2, 101.0), (other_symbol, "PARTIALLY_FILLED", 0.3, 9.0),
            (0, "PARTIALLY_FILLED", 0.4, 50.0), (0, "ACCEPTED", 0.0, 0.0)]

        x.answer(edit, x.amend(edit))
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 99.0)]

    play(script, **AMENDS)


@pytest.mark.parametrize("symbol", [BTC, ETH])
@pytest.mark.parametrize("answered_first", [0, 1])
def test_two_orders_replaced_at_once_each_get_their_own_updates(answered_first, symbol):
    async def script(desk):
        x = desk.exchange
        orders = [await desk.place(),
                  await desk.place(lambda s: s.limit_sell(101.0, 1.0, symbol=symbol))]
        edits = [await desk.modify(orders[0], 98.0), await desk.modify(orders[1], 102.0)]
        new = [x.replace(edit) for edit in edits]
        x.push("100", new[0], "101", new[1])
        x.fill(new[0], 0.3, 98.0)
        x.fill(new[1], 0.4, 102.0)
        await desk.settle()
        assert desk.news() == []

        fills = [(orders[0], "PARTIALLY_FILLED", 0.3, 98.0),
                 (orders[1], "PARTIALLY_FILLED", 0.4, 102.0)]
        for i in (answered_first, 1 - answered_first):
            x.answer_id_only(edits[i], new[i])
            await desk.settle()
            assert desk.news() == [fills[i]]
        assert desk.tracked() == dict(zip(orders, new))

    play(script, **REPLACES)


def test_an_order_placed_during_an_edit_is_heard_of_when_its_placement_answers():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.hold.add("create")
        x.bare_placement_answer = True
        sell = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.fill("101", 0.4, 101.0)
        x.push("101")
        x.fill("101", 0.6, 102.0)
        await desk.settle()
        assert desk.news() == []
        x.release("create")
        await desk.settle()
        assert desk.news() == [(sell, "PARTIALLY_FILLED", 0.4, 101.0), (sell, "FILLED", 0.6, 102.0)]
        assert desk.tracked() == {oid: "100"}
        await desk.carried_out(edit)

    play(script, **REPLACES)


@both_ways
def test_an_order_of_somebody_else_waits_for_the_edits_that_ran_when_it_was_first_told_of(way):
    async def script(desk):
        x = desk.exchange
        orders = [await desk.place(), await desk.place(lambda s: s.limit_sell(101.0, 1.0))]
        first = await desk.modify(orders[0])
        stranger = x.book(BTC)
        x.push(stranger)
        await desk.settle()
        second = await desk.modify(orders[1], 102.0)
        x.fill(stranger, 0.4, 50.0)
        await desk.settle()
        assert desk.news() == []

        await desk.carried_out(first)
        assert desk.news() == [(0, "ACCEPTED", 0.0, 0.0), (0, "PARTIALLY_FILLED", 0.4, 50.0)]
        x.end(stranger, "canceled")
        await desk.settle()
        assert desk.news() == [(0, "CANCELED", 0.0, 0.0)]
        await desk.carried_out(second)

    play(script, **way)


@both_ways
def test_updates_that_wait_for_the_same_answer_are_reported_in_the_order_they_came(way):
    async def script(desk):
        x = desk.exchange
        buy = await desk.place()
        sell = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        edits = [await desk.modify(buy), await desk.modify(sell, 102.0)]
        stranger = x.book(BTC)
        x.push(stranger)
        x.fill("100", 1.0, 99.0)
        x.fill("101", 1.0, 101.0)
        x.fill(stranger, 0.4, 50.0)
        await desk.settle()
        heard = [desk.news()]
        for edit in edits:
            x.answer_id_only(edit, x.carry_out(edit))
            await desk.settle()
            heard.append(desk.news())
        # A replaced order is not over for the strategy: the new one goes on.
        filled = "PARTIALLY_FILLED" if way is REPLACES else "FILLED"
        assert heard == [
            [], [(buy, filled, 1.0, 99.0)],
            [(0, "ACCEPTED", 0.0, 0.0), (sell, filled, 1.0, 101.0),
             (0, "PARTIALLY_FILLED", 0.4, 50.0)]]

    play(script, **way)


def test_an_update_without_a_symbol_waits_for_the_edits_of_every_symbol():
    async def script(desk):
        x = desk.exchange
        orders = [await desk.place(), await desk.place(lambda s: s.limit_buy(9.0, 1.0, symbol=ETH))]
        edits = [await desk.modify(orders[0], 98.0), await desk.modify(orders[1], 8.0)]
        new = x.replace(edits[1])
        x.fill_unseen(new, 0.3, 8.0)
        x.push(new, symbol=None)
        await desk.settle()
        assert desk.news() == []
        await desk.carried_out(edits[0])
        assert desk.news() == []
        x.answer_id_only(edits[1], new)
        await desk.settle()
        assert desk.news() == [(orders[1], "PARTIALLY_FILLED", 0.3, 8.0)]

    play(script, **REPLACES)


@both_ways
def test_updates_that_wait_are_reported_when_the_task_of_the_edit_is_cancelled(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        await desk.modify(oid)
        x.fill("100", 1.0, 99.0)
        await desk.settle()
        assert desk.news() == []
        task, = desk.signals()
        task.cancel()
        await desk.settle()
        assert task.cancelled()
        assert desk.news() == [(oid, "FILLED", 1.0, 99.0)]
        assert desk.problems() == [cut_short(f"MODIFY of order {oid}")]
        assert desk.tracked() == {}

    play(script, **way)


def test_the_four_argument_on_order_update_hears_every_update_once_and_at_once():
    async def script(desk):
        x = desk.exchange
        oid = desk.strategy.limit_buy(99.0, 1.0)
        await desk.settle()
        edit = await desk.modify(oid)
        new = x.replace(edit)
        x.push("100", new)
        await desk.settle()
        heard = [(BTC, "canceled", 0.0, 99.0), (BTC, "open", 0.0, 98.0)]
        assert desk.news() == heard
        x.answer(edit, new)

    with pytest.warns(DeprecationWarning, match="on_order_update"):
        play(script, **REPLACES, strategy_class=OldForm)


# ── the orders stream breaks ─────────────────────────────────────────


def answering(found):
    """An exchange that answers fetch_order of the order 100 with these fields, or with an error."""
    class Answers(HeldExchange):
        async def fetch_order(self, oid, *args):
            order = await super().fetch_order(oid, *args)
            if oid != "100":
                return order
            if isinstance(found, Exception):
                raise found
            return {**order, **found}
    return Answers


# How an order leaves the broker with no word from the exchange of what was filled last.
LEAVES = ["replaced", *CANCELS]


async def leave(desk, oid, how):
    """Returns the exchange ids of the orders that are live then."""
    if how == "replaced":
        return [await desk.modified(oid)]
    desk.exchange.bare_cancel_answer = True
    CANCELS[how](desk.strategy, oid)
    await desk.settle()
    assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
    return []


@pytest.mark.parametrize("how", LEAVES)
def test_a_fill_lost_with_the_stream_is_found_after_the_order_has_left(how):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.3, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]
        x.fill_unseen("100", 0.2, 98.0)
        live = await leave(desk, oid, how)
        assert desk.news() == []

        assert await desk.reconnect() == [*live, "100"]
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0)]
        assert desk.strategy.position() == pytest.approx(0.5)
        assert sorted(desk.tracked().values()) == live

    play(script, **REPLACES)


# What the exchange answers about an order that has left, what goes to on_error,
# and whether the order is asked about after the next reconnect as well.
ANSWERS = {
    "canceled": ({"status": "canceled"}, [], False),
    "closed": ({"status": "closed"}, [], False),
    "still open": ({"status": "open"}, [], True),
    "no status": ({"status": None}, [], True),
    "not found": (OrderNotFound("100"), [], False),
    "a timeout": (RequestTimeout("the fetch"), ["RequestTimeout: the fetch"], True),
}


@pytest.mark.parametrize("how", LEAVES)
@pytest.mark.parametrize("answer", ANSWERS)
def test_an_order_that_has_left_is_asked_about_until_its_end_is_known(answer, how):
    found, problems, again = ANSWERS[answer]

    async def script(desk):
        live = await leave(desk, await desk.place(), how)
        assert await desk.reconnect() == [*live, "100"]
        assert desk.problems() == problems
        assert await desk.reconnect() == ([*live, "100"] if again else live)
        assert desk.problems() == (problems if again else [])
        assert desk.news() == []

    play(script, **REPLACES, exchange_class=answering(found))


def test_a_live_order_that_the_exchange_does_not_find_is_reported_and_stays():
    async def script(desk):
        oid = await desk.place()
        for _ in range(2):
            assert await desk.reconnect() == ["100"]
            assert desk.problems() == ["OrderNotFound: 100"]
        assert desk.tracked() == {oid: "100"}

    play(script, **REPLACES, exchange_class=answering(OrderNotFound("100")))


@pytest.mark.parametrize("cancelled", [False, True])
def test_a_live_order_that_took_the_place_of_another_is_reported_when_not_found(cancelled):
    class Loses(HeldExchange):
        async def fetch_order(self, oid, *args):
            order = await super().fetch_order(oid, *args)
            if oid == "101":
                raise OrderNotFound(oid)
            return order

    async def script(desk):
        x = desk.exchange
        x.bare_cancel_answer = True
        oid = await desk.place()
        edit = await desk.modify(oid)
        if cancelled:
            desk.strategy.cancel_order(oid)
            await desk.settle()
            assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        x.fail_cancel.add("101")
        await desk.carried_out(edit)
        assert desk.problems() == ["OrderNotFound: 101"] * cancelled
        assert desk.tracked() == {oid: "101"}
        for _ in range(2):
            assert await desk.reconnect()
            assert desk.problems() == ["OrderNotFound: 101"]

    play(script, **REPLACES, exchange_class=Loses)


@pytest.mark.parametrize("filled", [0.0, 0.4])
@pytest.mark.parametrize("told_by", ["the answer", "the stream before it", "the stream after it"])
def test_a_cancelled_order_whose_end_is_known_is_not_asked_about(told_by, filled):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        x.bare_cancel_answer = told_by != "the answer"
        oid = await desk.place()
        if filled:
            x.fill_unseen("100", filled, 99.0)
        desk.strategy.cancel_order(oid)
        await desk.settle()
        if told_by == "the stream before it":
            x.push("100", status="canceled")
            await desk.settle()
        x.release("cancel")
        await desk.settle()
        if told_by == "the stream after it":
            x.push("100")
            await desk.settle()
        fills = [(oid, "PARTIALLY_FILLED", filled, 99.0)] if filled else []
        assert sorted(desk.news()) == [(oid, "CANCELED", 0.0, 0.0), *fills]
        assert await desk.reconnect() == []

    play(script)


def test_a_replaced_order_is_asked_about_though_a_cancel_of_it_is_answered():
    """The answer does not say what the old order filled."""
    class CancelsWhatHasLeft(HeldExchange):
        async def cancel_order(self, oid, sym=None, params=None):
            self.calls.append(("cancel", oid, sym))
            await self._hold("cancel")
            self.orders[oid]["status"] = "canceled"
            return {"id": oid}

    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.hold.add("cancel")
        desk.strategy.cancel_order(oid)
        await desk.settle()
        x.fill_unseen("100", 0.3, 99.0)
        x.answer(edit, x.replace(edit))
        await desk.settle()
        x.hold.clear()
        for _ in x.waiting("cancel"):
            x.release("cancel")
        await desk.settle()
        assert x.sent("cancel") == [("100", BTC), ("101", BTC)]
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert await desk.reconnect() == ["100", "101"]
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]

    play(script, **REPLACES, exchange_class=CancelsWhatHasLeft)


@pytest.mark.parametrize("told", ["during the edit", "after the edit"])
def test_a_replaced_order_whose_end_is_known_is_not_asked_about(told):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        new = x.replace(edit)
        if told == "during the edit":
            x.push("100")
        x.answer(edit, new)
        await desk.settle()
        if told == "after the edit":
            x.push("100")
        await desk.settle()
        assert await desk.reconnect() == [new]
        assert desk.news() == []

    play(script, **REPLACES)


def test_of_the_orders_that_have_left_the_latest_are_asked_about(monkeypatch):
    monkeypatch.setattr(lrvx.ccxt, "_ENDED_ORDERS_ASKED", 2)

    async def script(desk):
        x = desk.exchange
        moved = await desk.place()
        cancelled = await desk.place()
        await desk.place()
        for price, new in ((98.0, "103"), (97.0, "104"), (96.0, "105")):
            assert await desk.modified(moved, price) == new
        await leave(desk, cancelled, "cancel_order")
        x.push("104")
        await desk.settle()
        assert sorted(await desk.reconnect()) == ["101", "102", "103", "105"]
        assert sorted(await desk.reconnect()) == ["100", "102", "105"]
        assert sorted(await desk.reconnect()) == ["102", "105"]
        assert desk.news() == []

    play(script, **REPLACES)


def test_what_a_reconnect_finds_out_about_the_order_waits_as_well():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        new = x.replace(edit)
        x.fill_unseen("100", 0.2, 99.0)
        assert await desk.reconnect() == ["100"]
        assert desk.news() == []

        x.answer(edit, new)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 99.0)]
        assert desk.tracked() == {oid: new}

    play(script, **REPLACES)


@pytest.mark.parametrize("first", ["the check", "the modify"])
def test_a_fill_that_two_answers_tell_of_after_the_order_was_replaced_is_reported_once(first):
    """The check asked while the edit was running, and its answer is late. The
    answer to the edit makes the broker ask again."""
    async def script(desk):
        x = desk.exchange
        x.hold.add("fetch")
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill_unseen("100", 0.2, 99.0)
        assert await desk.reconnect() == ["100"]
        new = await desk.carried_out(edit)
        assert desk.asked() == ["100", new, "100"]
        assert desk.news() == []

        x.release("fetch", 0 if first == "the check" else -1)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 99.0)]
        while x.waiting("fetch"):
            x.release("fetch")
            await desk.settle()
        assert desk.asked() == ["100", new, "100"]
        assert desk.news() == []
        assert desk.tracked() == {oid: new}

    play(script, **REPLACES)


# How much of the order is filled, and what the strategy hears of it.
LOST = pytest.mark.parametrize("qty, status", [(0.4, "PARTIALLY_FILLED"), (1.0, "FILLED")])


@LOST
def test_an_order_placed_while_the_stream_was_down_is_asked_about_when_its_answer_names_it(
        qty, status):
    async def script(desk):
        x = desk.exchange
        await desk.place()
        x.hold.add("create")
        x.bare_placement_answer = True
        sell = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.fill_unseen("101", qty, 101.0)
        assert await desk.reconnect() == ["100"]
        assert desk.news() == []
        x.release("create")
        await desk.settle()
        assert desk.asked() == ["100", "101"]
        assert desk.news() == [(sell, status, qty, 101.0)]
        assert (sell in desk.tracked()) == (status != "FILLED")

        # An order placed after the check is not asked about.
        x.hold.clear()
        desk.strategy.limit_sell(102.0, 1.0)
        await desk.settle()
        assert desk.asked() == ["100", "101"]

    play(script, **REPLACES)


@LOST
def test_an_order_edited_while_the_stream_was_down_is_asked_about_when_the_answer_names_it(
        qty, status):
    async def script(desk):
        x = desk.exchange
        other = await desk.place()
        oid = await desk.place()
        edit = await desk.modify(oid, 98.0)
        new = x.replace(edit)
        x.fill_unseen("101", 0.1, 99.0)
        x.fill_unseen(new, qty, 98.0)
        assert sorted(await desk.reconnect()) == ["100", "101"]
        assert desk.news() == []
        x.answer_id_only(edit, new)
        await desk.settle()
        assert desk.asked()[2:] == [new]
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 99.0), (oid, status, qty, 98.0)]
        assert (oid in desk.tracked()) == (status != "FILLED")
        await desk.modified(other, 97.0)
        assert desk.asked()[2:] == [new]

    play(script, **REPLACES)


def test_a_fill_of_an_order_cancelled_before_its_placement_answered_is_found():
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        x.bare_placement_answer = x.bare_cancel_answer = True
        oid = desk.strategy.limit_buy(99.0, 1.0)
        await desk.settle()
        desk.strategy.cancel_order(oid)
        x.fill_unseen("100", 0.4, 99.0)
        assert await desk.reconnect() == []
        x.release("create")
        await desk.settle()
        assert desk.asked() == ["100"]
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0), (oid, "PARTIALLY_FILLED", 0.4, 99.0)]
        assert desk.tracked() == {}
        assert await desk.reconnect() == []

    play(script)


def test_an_order_that_has_left_is_asked_about_as_a_live_one_is():
    async def script(desk):
        await leave(desk, await desk.place(), "cancel_order")
        assert await desk.reconnect() == ["100"]
        assert desk.exchange.sent("fetch") == [("100", BTC, {"acknowledged": True})]

    play(script, **AMENDS)


def test_an_order_first_told_of_without_its_symbol_has_that_of_its_placement():
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        oid = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.push("100", symbol=None)
        await desk.settle()
        assert desk.news() == []
        x.release("create")
        await desk.settle()
        assert desk.news() == [(oid, "ACCEPTED", 0.0, 0.0)]
        x.fill_unseen("100", 0.4, 101.0)
        x.push("100", symbol=None)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 101.0)]
        new = await desk.modified(oid, 102.0)
        assert await desk.reconnect() == [new, "100"]
        assert [sym for _, sym, _ in x.sent("fetch")] == [BTC, BTC]

    play(script, **REPLACES)


@pytest.mark.parametrize("bare", [False, True])
@pytest.mark.parametrize("filled, ending", [(0.4, "open"), (0.4, "canceled"), (1.0, "closed")])
def test_a_fill_told_of_without_a_symbol_before_the_placement_answers_is_heard(
        bare, filled, ending):
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        oid = desk.strategy.limit_buy(99.0, 1.0)
        await desk.settle()
        x.push("100", symbol=None)
        x.fill_unseen("100", filled, 99.0)
        x.orders["100"]["status"] = ending
        x.push("100", symbol=None)
        await desk.settle()
        assert desk.news() == []

        x.bare_placement_answer = bare
        x.release("create")
        await desk.settle()
        # Kept or not, what else the answer says of the order may come first.
        heard = [event for event in desk.news() if event[1] != "ACCEPTED"]
        assert heard == {
            "open": [(oid, "PARTIALLY_FILLED", 0.4, 99.0)],
            "canceled": [(oid, "PARTIALLY_FILLED", 0.4, 99.0), (oid, "CANCELED", 0.0, 0.0)],
            "closed": [(oid, "FILLED", 1.0, 99.0)]}[ending]
        assert desk.tracked() == ({oid: "100"} if ending == "open" else {})
        x.push("100")
        await desk.settle()
        assert await desk.reconnect() == (["100"] if ending == "open" else [])

    play(script, **REPLACES)


def test_an_order_nobody_placed_here_and_without_a_symbol_is_not_kept_for_ever():
    async def script(desk):
        x = desk.exchange
        other = x.book(BTC)
        x.push(other, symbol=None)
        await desk.settle()
        x.orders[other]["status"] = "canceled"
        x.push(other, symbol=None)
        await desk.settle()
        assert other not in desk.broker._order_progress
        assert await desk.reconnect() == []

    play(script)


def test_an_order_of_somebody_else_is_heard_of_from_the_update_that_names_its_symbol():
    async def script(desk):
        x = desk.exchange
        stranger = x.book(BTC)
        x.fill_unseen(stranger, 0.4, 50.0)
        x.push(stranger, symbol=None)
        await desk.settle()
        assert desk.news() == []
        x.fill(stranger, 0.2, 50.0)
        await desk.settle()
        assert desk.news() == [(0, "PARTIALLY_FILLED", 0.6, 50.0)]

    play(script)


def test_an_exchange_without_fetch_order_is_warned_of_once_whoever_would_ask(caplog):
    async def script(desk):
        desk.exchange.has["fetchOrder"] = False
        edit = await desk.modify(await desk.place())
        assert await desk.reconnect() == []
        await desk.carried_out(edit)
        assert await desk.reconnect() == []

    play(script, **REPLACES)
    assert sum("fetch_order" in r.getMessage() for r in caplog.records) == 1


def test_the_four_argument_on_order_update_does_not_hear_of_a_replaced_order_on_a_reconnect():
    async def script(desk):
        x = desk.exchange
        x.hold.add("fetch")
        oid = desk.strategy.limit_buy(99.0, 1.0)
        await desk.settle()
        edit = await desk.modify(oid)
        assert await desk.reconnect() == ["100"]
        new = await desk.carried_out(edit)
        while x.waiting("fetch"):
            x.release("fetch")
            await desk.settle()
        assert desk.asked() == ["100", new, "100"]
        assert desk.news() == [(BTC, "open", 0.0, 98.0)]

    with pytest.warns(DeprecationWarning, match="on_order_update"):
        play(script, **REPLACES, strategy_class=OldForm)


# ── the answer has a new id ──────────────────────────────────────────

STEPS = [pytest.param(steps, id=", ".join(steps)) for steps in
         itertools.permutations(["answer", "old one ends", "new one opens"])]


@pytest.mark.parametrize("one_by_one", [True, False], ids=["one by one", "at once"])
@pytest.mark.parametrize("ending", ["canceled", "expired"])
@pytest.mark.parametrize("steps", STEPS)
def test_the_end_of_a_replaced_order_is_no_news(steps, ending, one_by_one):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid, 98.0, 0.7)
        new = x.replace(edit, ending)
        for step in steps:
            if step == "answer":
                x.answer(edit, new)
            else:
                x.push("100" if step == "old one ends" else new)
            if one_by_one:
                await desk.settle()
                assert desk.news() == []
        await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {oid: new}

        x.fill(new, 0.2, 98.0)
        x.push("100")
        x.fill(new, 0.5, 97.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0), (oid, "FILLED", 0.5, 97.0)]
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_answers_with_the_id_alone_are_enough_to_follow_an_order():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        for price in (98.0, 97.0):
            edit = await desk.modify(oid, price)
            old, new = edit.oid, x.replace(edit)
            x.push(old)
            await desk.settle()
            x.answer_id_only(edit, new)
            x.push(new)
            await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {oid: "102"}
        x.end("102", "expired")
        await desk.settle()
        assert desk.news() == [(oid, "EXPIRED", 0.0, 0.0)]

    play(script, **REPLACES)


@pytest.mark.parametrize("heard", ["during the edit", "after the edit", "never"])
def test_an_order_whose_placement_answered_with_the_id_alone_is_accepted_once(heard):
    async def script(desk):
        x = desk.exchange
        x.bare_placement_answer = True
        oid = desk.strategy.limit_buy(99.0, 1.0)
        edit = await desk.modify(oid)
        assert desk.news() == []
        if heard == "during the edit":
            x.push("100")
        new = x.replace(edit)
        x.answer_id_only(edit, new)
        await desk.settle()
        if heard == "after the edit":
            x.push("100", status="open")
        x.push("100")
        x.push(new)
        await desk.settle()
        assert desk.news() == [(oid, "ACCEPTED", 0.0, 0.0)]
        assert desk.tracked() == {oid: new}

    play(script, **REPLACES)


def test_the_runner_is_told_that_a_replaced_order_closed_when_the_new_one_does():
    closed = []

    class RunnerSpy:
        def __init__(self, runner):
            self._runner = runner

        def order_closed(self, order_id):
            closed.append(order_id)
            self._runner.order_closed(order_id)

        def __getattr__(self, name):
            return getattr(self._runner, name)

    async def script(desk):
        x = desk.exchange
        desk.broker._runner = RunnerSpy(desk.broker._runner)
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.push("100")
        new = x.replace(edit)
        x.push("100")
        await desk.settle()
        x.answer(edit, new)
        await desk.settle()
        assert closed == []
        x.end(new, "canceled")
        await desk.settle()
        assert closed == [oid]
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, **REPLACES)


def test_an_order_is_followed_when_the_one_it_replaced_is_remembered_no_more(monkeypatch):
    monkeypatch.setattr(lrvx.ccxt, "_FINISHED_ORDERS_KEPT", 1)

    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        other = await desk.place()
        edit = await desk.modify(oid)
        for order in (oid, other):
            desk.strategy.cancel_order(order)
            await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0), (other, "CANCELED", 0.0, 0.0)]
        x.fail_cancel.add("102")
        assert await desk.carried_out(edit) == "102"
        assert desk.problems() == ["OrderNotFound: 102"]
        x.fill("102", 0.3, 98.0)
        await desk.settle()
        assert desk.news()[-1] == (oid, "PARTIALLY_FILLED", 0.3, 98.0)

    play(script, **REPLACES)


# ── an order is told of before its placement answers ─────────────────


def test_an_order_told_of_before_its_placement_answers_is_heard_of_with_its_id():
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        oid = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.push("100")
        x.fill("100", 0.4, 101.0)
        await desk.settle()
        assert desk.news() == []
        x.bare_placement_answer = True
        x.release("create")
        await desk.settle()
        assert desk.news() == [(oid, "ACCEPTED", 0.0, 0.0), (oid, "PARTIALLY_FILLED", 0.4, 101.0)]
        new = await desk.modified(oid, 100.0)
        x.fill(new, 1.0, 100.0)
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 100.0)]

    play(script, **REPLACES)


def test_the_answer_to_a_placement_is_heard_of_before_what_came_after_the_placement():
    class AnswersAsBooked(HeldExchange):
        async def _placed(self, order):
            booked = dict(order)
            await self._hold("create")
            return booked

    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        oid = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.fill("100", 1.0, 101.0)
        await desk.settle()
        x.release("create")
        await desk.settle()
        assert desk.news() == [(oid, "ACCEPTED", 0.0, 0.0), (oid, "FILLED", 1.0, 101.0)]
        assert desk.tracked() == {}

    play(script, exchange_class=AnswersAsBooked)


@pytest.mark.parametrize("searching", [False, True], ids=["search over", "search on"])
@pytest.mark.parametrize("bare", [False, True])
def test_an_order_that_a_second_placement_finds_is_heard_of_with_the_id_of_that_one(
        bare, searching):
    """The answer to the first is lost, and the exchange answers the second,
    with the same client order id, with the order it has. The broker looks for the
    first one: what is told of the order until then waits for the end of that."""
    class Repeats(HeldExchange):
        async def fetch_open_orders(self, *args):
            await self._hold("list")
            return []

        async def _placed(self, order):
            if order["id"] == "100":
                raise RequestTimeout("the placement")
            del self.orders[order["id"]]
            return {"id": "100"} if bare else dict(self.orders["100"])

    async def script(desk):
        x = desk.exchange
        if searching:
            x.hold.add("list")

        def is_unknown(problem):
            return f"not known whether order {lost} was placed" in problem

        lost = desk.strategy.limit_buy(99.0, 1.0)
        await desk.settle()
        error, *unknown = desk.problems()
        assert error == "RequestTimeout: the placement"
        assert [is_unknown(p) for p in unknown] == [True] * (not searching)
        x.fill("100", 0.4, 99.0)
        await desk.settle()
        heard = (0, "PARTIALLY_FILLED", 0.4, 99.0)
        assert desk.news() == [heard] * (not searching)

        oid = desk.strategy.limit_buy(99.0, 1.0)
        await desk.settle()
        assert desk.news() == [(oid, *heard[1:])] * searching
        if searching:
            x.release("list")
            await desk.settle()
            [unknown] = desk.problems()
            assert is_unknown(unknown)
        x.fill("100", 0.1, 98.5)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 98.5)]
        assert desk.tracked() == {oid: "100"}
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, exchange_class=Repeats, placement_search_delays=(0.0,))


@pytest.mark.parametrize("bare", [False, True])
@pytest.mark.parametrize("ending", ["filled", "canceled"])
def test_an_order_that_ended_before_its_placement_answers_is_heard_of_once(ending, bare):
    """And its end is told to the strategy that placed it: one that counts its
    live orders by id must not wait for this one for ever."""
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        x.bare_placement_answer = bare
        oid = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        if ending == "filled":
            x.fill("100", 1.0, 101.0)
        else:
            x.end("100", "canceled")
        await desk.settle()
        assert desk.news() == []
        x.release("create")
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 101.0) if ending == "filled"
                               else (oid, "CANCELED", 0.0, 0.0)]
        x.push("100")
        await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {}
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert x.sent("cancel") == []
        assert desk.problems() == [not_tracked("CANCEL", oid)]

    play(script)


@pytest.mark.parametrize("answered_first", [0, 1])
def test_orders_told_of_while_two_placements_wait_each_get_their_own_id(answered_first):
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        orders = [desk.strategy.limit_sell(101.0, 1.0), desk.strategy.limit_buy(99.0, 1.0)]
        await desk.settle()
        x.fill("101", 0.4, 99.0)
        x.fill("100", 0.3, 101.0)
        await desk.settle()
        assert desk.news() == []
        fills = [(orders[0], "PARTIALLY_FILLED", 0.3, 101.0),
                 (orders[1], "PARTIALLY_FILLED", 0.4, 99.0)]
        x.release("create", answered_first)
        await desk.settle()
        assert desk.news() == [fills[answered_first]]
        x.release("create")
        await desk.settle()
        assert desk.news() == [fills[1 - answered_first]]
        assert desk.tracked() == dict(zip(orders, ("100", "101")))

    play(script)


def test_an_order_of_somebody_else_waits_only_for_the_placements_of_its_symbol():
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        oid = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        here, elsewhere = x.book(BTC), x.book(ETH)
        x.push(elsewhere)
        x.push(here)
        await desk.settle()
        assert desk.news() == [(0, "ACCEPTED", 0.0, 0.0)]
        x.fill(here, 0.4, 50.0)
        await desk.settle()
        assert desk.news() == []

        x.hold.clear()
        later = desk.strategy.limit_sell(102.0, 1.0)
        await desk.settle()
        assert desk.news() == [(later, "ACCEPTED", 0.0, 0.0)]
        x.release("create")
        await desk.settle()
        assert desk.news() == [(oid, "ACCEPTED", 0.0, 0.0), (0, "ACCEPTED", 0.0, 0.0),
                               (0, "PARTIALLY_FILLED", 0.4, 50.0)]
        x.fill(here, 0.6, 50.0)
        await desk.settle()
        assert desk.news() == [(0, "FILLED", 0.6, 50.0)]

    play(script)


class Unanswered(HeldExchange):
    """Books an order and fails to say so."""
    error = RequestTimeout("the placement")

    async def _placed(self, order):
        self.orders[order["id"]]["timestamp"] = int(time.time() * 1000)
        await self._hold("create")
        raise self.error


class Refused(Unanswered):
    error = type("InsufficientFunds", (Exception,), {})("not enough")


@pytest.mark.parametrize("exchange_class", [Unanswered, Refused])
def test_updates_do_not_wait_for_a_placement_that_failed(exchange_class):
    """Where only the answer is lost they are found to be those of the order."""
    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        oid = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.fill("100", 0.4, 101.0)
        await desk.settle()
        assert desk.news() == []
        x.release("create")
        await desk.settle()
        refused = [(oid, "REJECTED", 0.0, 0.0)] if exchange_class is Refused else []
        whose = 0 if refused else oid
        assert desk.news() == [*refused, (whose, "PARTIALLY_FILLED", 0.4, 101.0)]
        assert len(desk.problems()) == 1
        x.fill("100", 0.6, 101.0)
        await desk.settle()
        assert desk.news() == [(whose, "FILLED", 0.6, 101.0)]

    play(script, exchange_class=exchange_class, placement_search_delays=(0.0,))


def test_updates_do_not_wait_for_a_placement_that_never_names_its_order():
    class Silent(CcxtBroker):
        async def _place_limit(self, sym, side, sig):
            await self.exchange.create_limit_sell_order(sym, sig.quantity, sig.price)

    async def script(desk):
        x = desk.exchange
        x.hold.add("create")
        desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.push("100")
        await desk.settle()
        assert desk.news() == []
        x.release("create")
        await desk.settle()
        assert desk.news() == [(0, "ACCEPTED", 0.0, 0.0)]

    play(script, broker_class=Silent)


def test_an_unknown_order_waits_for_the_placements_and_the_edits_alike():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.hold.add("create")
        sell = desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        new, stranger = x.replace(edit), x.book(BTC)
        x.push(stranger)
        x.fill(new, 0.2, 98.0)
        x.fill("101", 0.3, 101.0)
        await desk.settle()
        x.release("create")
        await desk.settle()
        assert desk.news() == [(sell, "PARTIALLY_FILLED", 0.3, 101.0)]
        x.answer(edit, new)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0), (0, "ACCEPTED", 0.0, 0.0)]

    play(script, **REPLACES)


def test_nothing_waits_for_a_placement_when_the_broker_has_stopped():
    desk = Desk()

    async def script():
        x = desk.exchange
        sym = await desk.broker.add_symbol(BTC)
        desk.strategy = Listener([sym])
        desk.broker.add_strategy(desk.strategy)
        desk._run = asyncio.create_task(desk.broker.run(streams=("orders",), reconcile=False))
        await desk.until(lambda: x.orders_watched)
        x.hold.add("create")
        desk.strategy.limit_sell(101.0, 1.0)
        await desk.settle()
        x.push("100")
        await desk.settle()
        await desk.broker.stop()
        await asyncio.wait({desk._run})
        for call in x.waiting("create"):
            call.answer.cancel()
        await asyncio.sleep(0.01)
        for left in ("_pending_placements", "_strangers", "_kept_updates"):
            assert not getattr(desk.broker, left), left

    asyncio.run(script())


# ── a late fill of the replaced order ────────────────────────────────

# How the old order looks when its last 0.2 are heard of.
LATE = {
    "open": dict(status="open"),
    "canceled": dict(status="canceled"),
    "closed": dict(status="closed"),
    "closed with nothing left": dict(status="closed", remaining=0.0),
}


@pytest.mark.parametrize("answered", ["before", "after"])
@pytest.mark.parametrize("state", LATE)
def test_a_late_fill_of_a_replaced_order_is_reported_once(state, answered):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.3, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]

        edit = await desk.modify(oid, 97.0, 0.5)
        new = x.replace(edit)
        if answered == "before":
            x.answer(edit, new)
            await desk.settle()
        x.fill_unseen("100", 0.2, 98.5)
        x.orders["100"].update(LATE[state])
        x.push("100")
        await desk.settle()
        heard = desk.news()
        if answered == "after":
            waits = LATE[state]["status"] != "open"
            assert len(heard) == (0 if waits else 1)
            x.answer(edit, new)
            await desk.settle()
            heard += desk.news()
        assert heard == [(oid, "PARTIALLY_FILLED", 0.2, 98.5)]

        x.push("100")
        x.orders["100"].update(status="canceled")
        x.push("100")
        await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {oid: new}

        # The new order is counted from nothing, and its size is its own.
        x.fill(new, 0.4, 97.0)
        x.fill(new, 0.1, 96.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 97.0), (oid, "FILLED", 0.1, 96.0)]
        assert desk.strategy.position() == pytest.approx(1.0)
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_fills_of_the_old_and_the_new_order_that_waited_are_each_reported():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill("100", 0.2, 99.0)
        new = x.replace(edit)
        x.fill(new, 0.2, 98.0)
        x.fill("100", 0.1, 98.5)
        await desk.settle()
        # The first came before the order was over.
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 99.0)]
        x.answer_id_only(edit, new)
        await desk.settle()
        assert desk.news() == [
            (oid, "PARTIALLY_FILLED", 0.2, 98.0), (oid, "PARTIALLY_FILLED", 0.1, 98.5)]

    play(script, **REPLACES)


def test_a_fill_of_an_order_replaced_twice_is_reported_whichever_order_it_was():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        assert [await desk.modified(oid, price) for price in (98.0, 97.0)] == ["101", "102"]
        x.fill("100", 0.1, 99.0)
        x.fill("102", 0.3, 97.0)
        x.fill("101", 0.2, 98.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 99.0),
                               (oid, "PARTIALLY_FILLED", 0.3, 97.0),
                               (oid, "PARTIALLY_FILLED", 0.2, 98.0)]

    play(script, **REPLACES)


def test_a_fill_after_the_end_of_the_replaced_order_is_reported():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        new = await desk.modified(oid)
        x.push("100")
        x.fill("100", 0.2, 99.0)
        x.push("100")
        x.fill(new, 0.8, 98.0)
        x.fill("100", 0.1, 98.5)
        x.end(new, "canceled")
        x.fill("100", 0.3, 97.0)
        await desk.settle()
        assert desk.news() == [
            (oid, "PARTIALLY_FILLED", 0.2, 99.0), (oid, "PARTIALLY_FILLED", 0.8, 98.0),
            (oid, "PARTIALLY_FILLED", 0.1, 98.5), (oid, "CANCELED", 0.0, 0.0),
            (oid, "PARTIALLY_FILLED", 0.3, 97.0)]
        assert desk.strategy.position() == pytest.approx(1.4)
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_a_late_fill_does_not_wait_for_the_next_edit():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        assert await desk.modified(oid) == "101"
        edit = await desk.modify(oid, 97.0)
        x.fill_unseen("101", 0.2, 98.0)
        x.push("101", status="canceled")
        x.fill("100", 0.1, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 99.0)]
        x.answer(edit, x.replace(edit))
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0)]

    play(script, **REPLACES)


def test_a_fill_of_the_new_order_in_the_answer_and_on_the_stream_is_one_fill():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.6, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.6, 99.0)]
        edit = await desk.modify(oid, 98.0, 0.4)
        new = x.replace(edit)
        x.fill(new, 0.4, 98.0)
        x.push("100")
        await desk.settle()
        assert desk.news() == []
        x.answer(edit, new)
        await desk.settle()
        x.push(new)
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 0.4, 98.0)]
        assert desk.tracked() == {}

    play(script, **REPLACES)


# ── the answer has the same id ───────────────────────────────────────


@pytest.mark.parametrize("ending, status", [
    ("canceled", "CANCELED"), ("expired", "EXPIRED"), ("rejected", "REJECTED")])
def test_the_end_of_an_amended_order_is_its_end(ending, status):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill_unseen("100", 0.4, 99.0)
        x.end("100", ending)
        await desk.settle()
        assert desk.news() == []
        x.answer(edit, "100", status="open", filled=0.0, average=None)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 99.0), (oid, status, 0.0, 0.0)]
        assert desk.tracked() == {}

    play(script, **AMENDS)


def test_a_fill_of_an_amended_order_is_a_fill():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.5, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.5, 99.0)]
        edit = await desk.modify(oid, 98.0, 0.3)
        assert edit.qty == 0.8
        x.amend(edit)
        x.fill("100", 0.1, 98.0)
        x.fill("100", 0.2, 97.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 98.0)]
        # The answer is as old as the first of the two fills.
        x.answer(edit, "100", status="open", filled=0.6, remaining=0.2,
                 average=(0.5 * 99.0 + 0.1 * 98.0) / 0.6)
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 0.2, 97.0)]
        assert desk.tracked() == {}

    play(script, **AMENDS)


def test_an_amended_order_goes_on_under_its_id():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        for price in (98.0, 97.0):
            assert await desk.modified(oid, price) == "100"
            x.push("100")
            await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {oid: "100"}
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert x.sent("cancel") == [("100", BTC)]

    play(script, **AMENDS)


NAMELESS = {
    "id None": {"id": None, "status": "open"}, "no id": {"status": "open"},
    "empty id": {"id": "", "status": "open"}, "empty": {}, "nothing": None,
}


@both_ways
@pytest.mark.parametrize("answer", NAMELESS)
def test_an_answer_that_names_no_order_is_of_the_same_order(answer, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.answer_with(await desk.modify(oid, 97.0, 0.9), NAMELESS[answer])
        await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {oid: "100"}

        edit = await desk.modify(oid, 96.0, 0.8)
        x.fill_unseen("100", 0.3, 99.0)
        x.answer_with(edit, {**(NAMELESS[answer] or {}), "status": "open", "filled": 0.3,
                             "average": 99.0})
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]
        x.push("100")
        await desk.settle()
        assert desk.news() == []
        assert [edit[0] for edit in x.sent("edit")] == ["100", "100"]

    play(script, **way)


# ── the size an edit asks for ────────────────────────────────────────


# A modify gives the quantity left to work. What is sent differs: these take the
# size of the whole order, with what is filled ...
WHOLE_SIZE = [(name, market) for market in ("swap", "spot") for name in (
    "binancecoinm", "binanceusdm", "bitmex", "bitvavo", "blofin", "bybit", "bybiteu", "bybitid",
    "coinbase", "coinbaseadvanced", "coinex", "delta", "deribit", "gate", "gateeu", "gateio",
    "kraken", "lighter", "myokx", "okx", "okxus")] + [("binance", "swap")]

# ... and these what is left, or they place a new order: with the filled part
# added, more would be bought than asked for.
SIZE_LEFT = [(name, market) for market in ("swap", "spot") for name in (
    "binanceus", "bitfinex", "krakenfutures", "kucoin", "bitget", "hyperliquid", "bingx", "htx",
    "mexc", "nado")] + [("binance", "spot")]


@pytest.mark.parametrize("name, market, size",
                         [(*where, 0.3) for where in WHOLE_SIZE]
                         + [(*where, 0.2) for where in SIZE_LEFT])
def test_the_size_of_an_edit_is_the_one_the_exchange_takes(name, market, size):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.1, 99.0)
        await desk.modified(oid, 98.0, 0.2)
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 99.0)]
        assert [edit.qty for edit in x.edits] == [size]

    play(script, name, market=market,
         edit_order="emulated" if name in ("htx", "mexc") else True)


@pytest.mark.parametrize("name, market", WHOLE_SIZE)
def test_an_edit_that_ccxt_makes_of_a_cancel_and_an_order_asks_for_what_is_left(name, market):
    """An older ccxt has no edit of its own for some of the exchanges."""
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.1, 99.0)
        await desk.modified(oid, 98.0, 0.2)
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 99.0)]
        assert [edit.qty for edit in x.edits] == [0.2]

    play(script, name, market=market, edit_order="emulated")


@pytest.mark.parametrize("filled, left, size", [
    (0.7, 0.1, 0.8), (1e-8, 2e-8, 3e-8), (123456.7, 0.12345678, 123456.82345678)])
def test_the_size_with_what_is_filled_is_exact(filled, left, size):
    """As floats, 0.7 + 0.1 is less than 0.8, and ccxt would send 0.7 of a
    market with a step of 0.1."""
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.limit_buy(99.0, 200000.0))
        x.fill("100", filled, 99.0)
        await desk.modified(oid, 98.0, left)
        assert len(desk.news()) == 1
        assert x.edits[0].qty == size

    play(script, **AMENDS)


@both_ways
def test_a_modified_order_fills_for_the_quantity_asked_for(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.4, 99.0)
        now = await desk.modified(oid, 99.0, 0.5)
        x.fill(now, 0.2, 99.0)
        now = await desk.modified(oid, 99.0, 0.6)
        assert x.orders[now]["remaining"] == pytest.approx(0.6)
        x.fill(now, 0.6, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 99.0),
                               (oid, "PARTIALLY_FILLED", 0.2, 99.0), (oid, "FILLED", 0.6, 99.0)]
        assert [edit.qty for edit in x.edits] == ([0.5, 0.6] if way is REPLACES else [0.9, 1.2])
        assert desk.tracked() == {}

    play(script, **way)


def test_the_size_does_not_count_the_fills_of_the_order_that_was_replaced():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill("100", 0.4, 99.0)
        edit = await desk.modify(oid, 98.0, 0.5)
        new = x.replace(edit)
        x.answer(edit, new)
        await desk.settle()
        x.fill(new, 0.2, 98.0)
        await desk.modify(oid, 97.0, 0.3)
        assert [edit.qty for edit in x.edits] == [0.9, 0.5]
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 99.0),
                               (oid, "PARTIALLY_FILLED", 0.2, 98.0)]
        await desk.carried_out(x.edits[1])

    play(script, **AMENDS)


@pytest.mark.parametrize("told_by", ["the answer", "the stream", "both"])
def test_a_modify_that_waited_counts_what_was_filled_meanwhile(told_by):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid, 98.0, 0.9)
        await desk.modify_later(oid, 97.0, 0.5)
        x.amend(edit)
        x.fill_unseen("100", 0.2, 98.0)
        if told_by != "the answer":
            x.push("100")
            await desk.settle()
        if told_by == "the stream":
            x.answer_id_only(edit, "100")
        else:
            x.answer(edit, "100")
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0)]
        assert [edit.qty for edit in x.edits] == [0.9, 0.7]
        await desk.carried_out(x.edits[1])

    play(script, **AMENDS)


# ── the edit fails ───────────────────────────────────────────────────


@pytest.mark.parametrize("told", ["before", "after"])
@pytest.mark.parametrize("ending, status", [("canceled", "CANCELED"), ("expired", "EXPIRED")])
def test_an_edit_that_fails_after_the_cancel_ends_the_order(ending, status, told):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.orders["100"]["status"] = ending
        if told == "before":
            x.push("100")
            await desk.settle()
            assert desk.news() == []
        x.refuse(edit)
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        if told == "after":
            assert desk.news() == []
            x.push("100")
            await desk.settle()
        x.push("100")
        await desk.settle()
        assert desk.news() == [(oid, status, 0.0, 0.0)]
        assert desk.tracked() == {}

        desk.strategy.modify_order(oid, 97.0, 1.0)
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert [p.split(" for ")[0] for p in desk.problems()] == [
            "ValueError: MODIFY: no ccxt order id tracked",
            "ValueError: CANCEL: no ccxt order id tracked"]
        assert (len(x.sent("edit")), x.sent("cancel")) == (1, [])

    play(script, **REPLACES)


@both_ways
def test_an_edit_that_fails_leaves_the_order_as_it_was(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
        edit = await desk.modify(oid, 96.0, 0.5)
        x.fill("100", 0.3, 95.0)
        stranger = x.book(BTC)
        x.push(stranger)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 95.0)]
        x.refuse(edit)
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert desk.news() == [(0, "ACCEPTED", 0.0, 0.0)]
        x.end(stranger, "canceled")
        await desk.settle()
        assert desk.news() == [(0, "CANCELED", 0.0, 0.0)]
        assert desk.tracked() == {oid: "100"}

        # The refused trigger is not the one to go on from.
        new = await desk.modified(oid, 0.0, 0.7)
        size = 0.7 if way is REPLACES else 1.0  # with the 0.3 that are filled
        assert x.sent("edit")[1] == ("100", BTC, "market", "sell", size, None)
        assert x.params[-1] == ("edit", "100", stop_at(95.0, way))
        assert desk.tracked() == {oid: new}

    play(script, **way)


def test_an_order_that_fills_before_it_can_be_replaced_is_filled():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.fill("100", 1.0, 99.0)
        await desk.settle()
        assert desk.news() == []
        x.refuse(edit, OrderNotFound("100"))
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 99.0)]
        assert desk.problems() == ["OrderNotFound: 100"]
        assert desk.tracked() == {}

    play(script, **REPLACES)


# ── a cancel while an edit runs ──────────────────────────────────────


@pytest.mark.parametrize("stream", ["silent", "tells"])
@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_during_an_edit_reaches_the_order_that_replaces_the_old_one(cancel, stream):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        new = x.replace(edit)
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        assert desk.problems() == ["OrderNotFound: 100"]
        if stream == "tells":
            x.push("100", new)
            await desk.settle()
        assert desk.news() == []

        x.answer(edit, new)
        await desk.settle()
        assert x.sent("cancel") == [("100", BTC), (new, BTC)]
        x.push(new)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert x.orders[new]["status"] == "canceled"
        assert desk.tracked() == {}

    play(script, **REPLACES)


@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_answered_after_the_edit_reaches_the_new_order_too(cancel):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.hold.add("cancel")
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        new = x.replace(edit)
        x.answer(edit, new)
        await desk.settle()
        assert x.sent("cancel") == [("100", BTC), (new, BTC)]
        assert desk.news() == []

        x.release("cancel")
        await desk.settle()
        assert desk.problems() == ["OrderNotFound: 100"]
        x.release("cancel")
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.tracked() == {}

    play(script, **REPLACES)


@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_that_wins_against_the_edit_leaves_nothing_on_the_exchange(cancel):
    """The old order is cancelled by the cancel, and the exchange still puts
    the new one on the book."""
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        x.answer(edit, x.replace(edit))
        await desk.settle()
        x.push("100", "101")
        await desk.settle()
        assert x.sent("cancel") == [("100", BTC), ("101", BTC)]
        assert [order["status"] for order in x.orders.values()] == ["canceled", "canceled"]
        assert desk.tracked() == {}
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, **REPLACES)


@pytest.mark.parametrize("ending", ["canceled", "expired", "closed"])
def test_of_the_order_after_a_canceled_one_only_fills_are_news(ending):
    """The cancel wins, the new order comes all the same, and cancelling that
    one fails."""
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        x.fail_cancel.add("101")
        assert await desk.carried_out(edit) == "101"
        assert desk.problems() == ["OrderNotFound: 101"]
        x.push("101")
        x.fill("101", 0.3, 98.0)
        if ending == "closed":
            x.fill("101", 0.7, 97.0)
        else:
            x.end("101", ending)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 98.0)] + (
            [(oid, "PARTIALLY_FILLED", 0.7, 97.0)] if ending == "closed" else [])
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_the_new_order_can_be_cancelled_again_when_its_cancel_failed():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        x.hold.add("cancel")
        desk.strategy.cancel_order(oid)
        await desk.settle()
        new = x.book(BTC, price=98.0)
        x.answer(edit, new)
        await desk.settle()
        assert x.sent("cancel") == [("100", BTC), (new, BTC)]
        x.fail_cancel.add(new)
        # The cancel of the old order succeeds when the new one has its place:
        # the order of the strategy goes on.
        for failed in ([], [f"OrderNotFound: {new}"]):
            x.release("cancel")
            await desk.settle()
            assert desk.problems() == failed
            assert desk.news() == []
            assert desk.tracked() == {oid: new}

        x.hold.clear()
        x.fail_cancel.clear()
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert x.open() == []
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_a_new_order_that_could_not_be_cancelled_can_still_be_modified_and_cancelled():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
        edit = await desk.modify(oid, 94.0)
        desk.strategy.cancel_order(oid)
        await desk.settle()
        x.fail_cancel.add("101")
        x.answer(edit, x.replace(edit))
        await desk.settle()
        assert desk.problems() == ["OrderNotFound: 101"]
        assert desk.tracked() == {oid: "101"}

        x.fail_cancel.clear()
        assert await desk.modified(oid, 93.0, 0.5) == "102"
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert x.sent("edit")[1] == ("101", BTC, "market", "sell", 0.5, None)
        assert x.sent("cancel") == [("100", BTC), ("101", BTC), ("102", BTC)]
        assert desk.tracked() == {}
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, **REPLACES)


@both_ways
@pytest.mark.parametrize("outcome", ["the edit fails", "the edit succeeds"])
@pytest.mark.parametrize("cancel", CANCELS)
@pytest.mark.parametrize("told_of_the_end", [False, True])
def test_a_fill_during_an_edit_survives_a_cancel(told_of_the_end, cancel, outcome, way):
    async def script(desk):
        x = desk.exchange
        x.bare_cancel_answer = True
        oid = await desk.place()
        edit = await desk.modify(oid)
        fill = (oid, "PARTIALLY_FILLED", 0.3, 99.0)
        x.fill_unseen("100", 0.3, 99.0)
        x.push("100", status="canceled" if told_of_the_end else "open")
        await desk.settle()
        assert desk.news() == ([] if told_of_the_end else [fill])
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        if outcome == "the edit fails":
            x.refuse(edit)
            await desk.settle()
            assert desk.problems() == ["RequestTimeout: the edit"]
        else:
            await desk.carried_out(edit)
        x.push("100")
        await desk.settle()
        assert desk.news() == ([fill] if told_of_the_end else [])
        assert desk.strategy.position() == pytest.approx(0.3)
        assert x.open() == []
        assert desk.tracked() == {}

    play(script, **way)


@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_that_makes_the_edit_fail_ends_the_order_once(cancel):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        CANCELS[cancel](desk.strategy, oid)
        x.push("100")
        await desk.settle()
        x.refuse(edit, OrderNotFound("100"))
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.problems() == ["OrderNotFound: 100"]
        assert x.sent("cancel") == [("100", BTC)]
        assert desk.tracked() == {}

    play(script, **REPLACES)


@pytest.mark.parametrize("answered_first", ["cancel", "edit"])
@pytest.mark.parametrize("cancel", CANCELS)
def test_an_amended_order_is_cancelled_once(cancel, answered_first):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        oid = await desk.place()
        edit = await desk.modify(oid)
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        for step in ("cancel", "edit") if answered_first == "cancel" else ("edit", "cancel"):
            if step == "cancel":
                x.release("cancel")
            else:
                x.answer(edit, "100", status="open")
            await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert x.sent("cancel") == [("100", BTC)]
        assert desk.tracked() == {}

    play(script, **AMENDS)


@pytest.mark.parametrize("told_by", ["the answer", "the stream"])
def test_a_new_order_that_is_filled_already_is_not_cancelled(told_by):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        new = x.replace(edit)
        desk.strategy.cancel_order(oid)
        x.fill_unseen(new, 1.0, 98.0)
        if told_by == "the answer":
            x.answer(edit, new)
        else:
            x.push(new)
            await desk.settle()
            x.answer_id_only(edit, new)
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 98.0)]
        assert desk.problems() == ["OrderNotFound: 100"]
        assert x.sent("cancel") == [("100", BTC)]
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_cancel_all_during_an_edit_cancels_the_other_orders_of_the_symbol_too():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        second = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        elsewhere = await desk.place(lambda s: s.limit_buy(9.0, 1.0, symbol=ETH))
        edit = await desk.modify(oid)
        new = x.replace(edit)
        desk.strategy.cancel_all_orders(BTC)
        await desk.settle()
        assert desk.news() == [(second, "CANCELED", 0.0, 0.0)]
        assert desk.problems() == ["OrderNotFound: 100"]
        x.answer(edit, new)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert sorted(x.sent("cancel")) == [("100", BTC), ("101", BTC), (new, BTC)]
        assert desk.tracked() == {elsewhere: "102"}

    play(script, **REPLACES)


def test_cancel_all_reaches_an_order_replaced_before_its_own_cancel_is_sent():
    """The cancels go out one after another. While the first has no answer, the
    edit of the other order has."""
    async def script(desk):
        x = desk.exchange
        orders = {"100": await desk.place(),
                  "101": await desk.place(lambda s: s.limit_sell(101.0, 1.0))}
        edits = {"100": await desk.modify(orders["100"], 98.0),
                 "101": await desk.modify(orders["101"], 102.0)}
        x.hold.add("cancel")
        desk.strategy.cancel_all_orders(BTC)
        await desk.settle()
        (first, _), = x.sent("cancel")
        second, = set(orders) - {first}
        await desk.carried_out(edits[second])
        x.hold.clear()
        while x.waiting("cancel"):
            x.release("cancel")
            await desk.settle()
        x.refuse(edits[first])
        await desk.settle()
        assert desk.problems() == [f"OrderNotFound: {second}", "RequestTimeout: the edit"]
        assert x.open() == []
        assert sorted(desk.news()) == sorted((oid, "CANCELED", 0.0, 0.0)
                                             for oid in orders.values())
        assert desk.tracked() == {}

    play(script, **REPLACES)


def test_a_cancel_of_another_order_does_not_touch_the_new_one():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        second = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        elsewhere = await desk.place(lambda s: s.limit_buy(9.0, 1.0, symbol=ETH))
        edit = await desk.modify(oid)
        desk.strategy.cancel_order(second)
        desk.strategy.cancel_all_orders(ETH)
        await desk.settle()
        assert sorted(desk.news()) == sorted([(second, "CANCELED", 0.0, 0.0),
                                              (elsewhere, "CANCELED", 0.0, 0.0)])
        new = x.replace(edit)
        x.answer(edit, new)
        await desk.settle()
        assert desk.tracked() == {oid: new}
        assert sorted(x.sent("cancel")) == [("101", BTC), ("102", ETH)]

    play(script, **REPLACES)


# ── one modify of an order at a time ─────────────────────────────────


@both_ways
def test_a_modify_waits_for_the_answer_to_the_one_before(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.stop_limit("sell", 95.0, 94.0, 1.0))
        first = await desk.modify(oid, 93.0, 0.9)
        await desk.modify_later(oid, 92.0, 0.8)
        new = await desk.carried_out(first)
        assert x.sent("edit") == [("100", BTC, "limit", "sell", 0.9, 93.0),
                                  (new, BTC, "limit", "sell", 0.8, 92.0)]
        assert x.params[1:] == [("edit", "100", stop_at(95.0, way)),
                                ("edit", new, stop_at(95.0, way))]
        newer = await desk.carried_out(x.edits[1])
        assert desk.news() == []
        assert desk.tracked() == {oid: newer}
        assert x.open() == [newer]

        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert x.sent("cancel") == [(newer, BTC)]
        assert x.open() == []
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, **way)


@both_ways
@pytest.mark.parametrize("waited_for", ["an edit", "an edit that fails", "a cancel that fails"])
def test_a_modify_waits_for_one_that_had_to_wait_itself(waited_for, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        if waited_for == "a cancel that fails":
            x.hold.add("cancel")
            desk.strategy.cancel_order(oid)
            await desk.settle()
            x.fail_cancel.add("100")
        else:
            first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.9)
        if waited_for == "a cancel that fails":
            x.release("cancel")
            await desk.settle()
        elif waited_for == "an edit that fails":
            x.refuse(first)
            await desk.settle()
        else:
            await desk.carried_out(first)
        assert len(desk.problems()) == (waited_for != "an edit")
        second = x.edits[-1]
        assert (second.qty, second.price) == (0.9, 97.0)

        await desk.modify_later(oid, 96.0, 0.8)
        new = await desk.carried_out(second)
        assert x.sent("edit")[-1] == (new, BTC, "limit", "buy", 0.8, 96.0)
        newer = await desk.carried_out(x.edits[-1])
        assert desk.news() == []
        assert desk.tracked() == {oid: newer}
        assert x.open() == [newer]

    play(script, **way)


@both_ways
def test_of_several_modifies_that_wait_only_the_last_is_sent(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        for price, qty in ((97.0, 0.9), (95.0, 0.8), (96.0, 0.7)):
            await desk.modify_later(oid, price, qty)
            assert len(desk.signals()) == 2
        new = await desk.carried_out(first)
        await desk.carried_out(x.edits[1])
        assert x.sent("edit") == [("100", BTC, "limit", "buy", 1.0, 98.0),
                                  (new, BTC, "limit", "buy", 0.7, 96.0)]
        assert desk.news() == []

    play(script, **way)


# What waits while an edit to 98.0 runs, and the price that goes out then.
KEPT_PRICES = {
    "the price of the one it replaces": ([(97.0, 0.9), (0.0, 0.8)], 97.0),
    "through one that has none either": ([(97.0, 0.9), (0.0, 0.8), (0.0, 0.7)], 97.0),
    "a later price": ([(97.0, 0.9), (0.0, 0.8), (96.0, 0.7)], 96.0),
    "nobody waits": ([(0.0, 0.8)], 98.0),
    "none of them has a price": ([(0.0, 0.9), (0.0, 0.8)], 98.0),
}


@both_ways
@pytest.mark.parametrize("type_", ["limit", "stop_market"])
@pytest.mark.parametrize("waiting", KEPT_PRICES)
def test_a_waiting_modify_without_a_price_keeps_the_one_asked_for_last(waiting, type_, way):
    modifies, price = KEPT_PRICES[waiting]

    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: (s.limit_sell(99.0, 1.0) if type_ == "limit"
                                          else s.stop_market("sell", 99.0, 1.0)))
        first = await desk.modify(oid, 98.0)
        for modify in modifies:
            await desk.modify_later(oid, *modify)
        new = await desk.carried_out(first)
        await desk.carried_out(x.edits[1])
        sent, limit, trigger = (("limit", price, None) if type_ == "limit"
                                else ("market", None, stop_at(price, way)))
        assert x.sent("edit")[1:] == [(new, BTC, sent, "sell", modifies[-1][1], limit)]
        assert x.params[-1] == ("edit", new, trigger)

    play(script, **way)


@both_ways
def test_a_modify_that_waited_for_one_that_failed_starts_from_the_order_as_it_was(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
        first = await desk.modify(oid, 94.0, 0.9)
        await desk.modify_later(oid, 0.0, 0.5)
        x.fill("100", 0.2, 95.0)
        x.refuse(first)
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 95.0)]
        size = 0.5 if way is REPLACES else 0.7  # with the 0.2 that are filled
        assert x.sent("edit")[1:] == [("100", BTC, "market", "sell", size, None)]
        assert x.params[-1] == ("edit", "100", stop_at(95.0, way))
        last = await desk.carried_out(x.edits[1])
        assert desk.tracked() == {oid: last}

    play(script, **way)


@both_ways
def test_a_second_modify_that_fails_leaves_the_order_as_the_first_made_it(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
        first = await desk.modify(oid, 94.0, 0.9)
        await desk.modify_later(oid, 93.0, 0.8)
        new = await desk.carried_out(first)
        x.refuse(x.edits[1])
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert desk.tracked() == {oid: new}
        await desk.modified(oid, 0.0, 0.7)
        assert x.params[-1] == ("edit", new, stop_at(94.0, way))
        assert desk.news() == []

    play(script, **way)


@both_ways
def test_a_modify_without_a_price_does_not_take_the_one_of_a_modify_that_failed(way):
    """The one that failed had waited itself, and did no more when the last one came."""
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.9)
        new = await desk.carried_out(first)
        await desk.modify_later(oid, 0.0, 0.8)
        x.refuse(x.edits[1])
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert x.sent("edit")[2:] == [(new, BTC, "limit", "buy", 0.8, 98.0)]
        await desk.carried_out(x.edits[2])

    play(script, **way)


@both_ways
@pytest.mark.parametrize("emit", [lambda s: s.limit_sell(99.0, 1.0),
                                  lambda s: s.stop_limit("sell", 100.0, 99.0, 1.0)],
                         ids=["limit", "stop limit"])
def test_the_price_of_an_edit_that_failed_is_not_the_one_to_go_on_from(emit, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(emit)
        x.refuse(await desk.modify(oid, 98.0, 0.9))
        await desk.settle()
        assert desk.problems() == ["RequestTimeout: the edit"]
        await desk.modified(oid, 0.0, 0.8)
        assert [edit[4:] for edit in x.sent("edit")] == [(0.9, 98.0), (0.8, 99.0)]

    play(script, **way)


@both_ways
@pytest.mark.parametrize("price", [0.0, 96.0], ids=["without a price", "with a price"])
def test_a_modify_sent_on_a_fill_in_the_answer_takes_the_place_of_the_one_that_waits(price, way):
    class ModifiesWhenFilled(Listener):
        def on_fill(self, ctx, event):
            super().on_fill(ctx, event)
            self.modify_order(event.order_id, price, 0.5)

    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.9)
        new = x.carry_out(first)
        x.fill_unseen(new, 0.2, 98.0)
        x.answer(first, new)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0)]
        filled = 0.0 if way is REPLACES else 0.2
        assert x.sent("edit")[1:] == [(new, BTC, "limit", "buy", 0.5 + filled, price or 97.0)]

        # It counts as the one that runs: the next one waits for it.
        await desk.modify_later(oid, 95.0, 0.4)
        newer = await desk.carried_out(x.edits[1])
        assert [(edit[0], edit[-1]) for edit in x.sent("edit")[2:]] == [(newer, 95.0)]
        await desk.carried_out(x.edits[2])

    play(script, **way, strategy_class=ModifiesWhenFilled)


def test_two_modifies_fail_and_the_order_that_is_gone_ends_once():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0)
        x.refuse(first)
        await desk.settle()
        assert [edit.oid for edit in x.edits] == ["100", "100"]
        x.end("100", "canceled")
        await desk.settle()
        assert desk.news() == []
        x.refuse(x.edits[1])
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.problems() == ["RequestTimeout: the edit"] * 2
        assert desk.tracked() == {}

    play(script, **REPLACES)


@pytest.mark.parametrize("told_by", ["the stream", "the answer"])
def test_a_modify_that_waited_for_an_order_that_is_gone_is_refused(told_by):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0)
        if told_by == "the stream":
            x.end("100", "expired")
            x.refuse(first)
            failed = ["RequestTimeout: the edit"]
        else:
            x.fill_unseen("100", 1.0, 99.0)
            x.answer(first, "100")
            failed = []
        await desk.settle()
        assert desk.problems() == failed + [not_tracked("MODIFY", oid)]
        assert desk.news() == [(oid, "EXPIRED", 0.0, 0.0) if failed else
                               (oid, "FILLED", 1.0, 99.0)]
        assert len(x.edits) == 1
        assert desk.tracked() == {}

    play(script, **AMENDS)


def test_modifies_of_different_orders_do_not_wait_for_each_other():
    async def script(desk):
        x = desk.exchange
        buy = await desk.place()
        sell = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        edits = [await desk.modify(buy, 98.0), await desk.modify(sell, 102.0)]
        await desk.modify_later(buy, 97.0, 0.9)
        await desk.modify_later(sell, 0.0, 0.8)
        assert await desk.carried_out(edits[1]) == "102"
        assert x.sent("edit")[2:] == [("102", BTC, "limit", "sell", 0.8, 102.0)]
        assert await desk.carried_out(edits[0]) == "103"
        assert x.sent("edit")[3:] == [("103", BTC, "limit", "buy", 0.9, 97.0)]
        assert await desk.carried_out(x.edits[3]) == "104"
        assert await desk.carried_out(x.edits[2]) == "105"
        assert desk.tracked() == {buy: "104", sell: "105"}
        assert desk.news() == []

    play(script, **REPLACES)


def test_updates_wait_for_the_edit_that_runs_and_not_for_the_one_that_waits():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.9)
        x.fill_unseen("100", 0.2, 99.0)
        x.push("100", status="canceled")
        await desk.settle()
        assert desk.news() == []
        new = await desk.carried_out(first)
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 99.0)]
        x.fill_unseen(new, 0.1, 98.0)
        x.push(new, status="canceled")
        await desk.settle()
        assert desk.news() == []
        await desk.carried_out(x.edits[1])
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 98.0)]

    play(script, **REPLACES)


@pytest.mark.parametrize("qty", [0.0, -1.0])
def test_a_modify_with_a_bad_quantity_is_refused_at_once(qty):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        refused = [f"ValueError: MODIFY: non-positive new_quantity {qty}"]
        await desk.modify_later(oid, 96.0, qty)
        assert desk.problems() == refused
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.9)
        await desk.modify_later(oid, 96.0, qty)
        assert desk.problems() == refused
        assert len(desk.signals()) == 2
        new = await desk.carried_out(first)
        assert x.sent("edit")[1:] == [(new, BTC, "limit", "buy", 0.9, 97.0)]
        await desk.carried_out(x.edits[1])
        assert desk.news() == []

    play(script, **REPLACES)


# ── a cancel and a modify that waits ─────────────────────────────────


@both_ways
@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_goes_out_at_once_and_drops_the_modify_that_waits(cancel, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.5)
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        assert x.sent("cancel") == [("100", BTC)]
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert len(desk.signals()) == 1

        new = await desk.carried_out(first)
        assert len(x.edits) == 1
        assert x.sent("cancel")[1:] == ([(new, BTC)] if way is REPLACES else [])
        assert desk.news() == []
        assert desk.tracked() == {}

    play(script, **way)


@both_ways
@pytest.mark.parametrize("cancel", CANCELS)
def test_a_modify_sent_after_a_cancel_that_succeeds_is_refused(cancel, way):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        oid = await desk.place()
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        await desk.modify_later(oid, 97.0, 0.5)
        x.release("cancel")
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.problems() == [not_tracked("MODIFY", oid)]
        assert x.edits == []
        assert x.open() == []
        assert desk.tracked() == {}

    play(script, **way)


@both_ways
@pytest.mark.parametrize("cancel", CANCELS)
def test_a_modify_sent_after_a_cancel_that_fails_goes_out(cancel, way):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        x.fail_cancel.add("100")
        oid = await desk.place()
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        await desk.modify_later(oid, 97.0, 0.5)
        x.release("cancel")
        await desk.settle()
        assert desk.problems() == ["OrderNotFound: 100"]
        assert x.sent("edit") == [("100", BTC, "limit", "buy", 0.5, 97.0)]
        new = await desk.carried_out(x.edits[0])
        assert desk.tracked() == {oid: new}
        assert x.sent("cancel") == [("100", BTC)]
        assert desk.news() == []

    play(script, **way)


@pytest.mark.parametrize("outcome", ["the new order is cancelled", "its cancel fails"])
def test_a_modify_sent_after_a_cancel_waits_for_the_cancel_of_the_new_order_too(outcome):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0, 0.9)
        desk.strategy.cancel_order(oid)
        await desk.settle()
        await desk.modify_later(oid, 0.0, 0.5)
        assert await desk.carried_out(first) == "101"
        assert x.sent("cancel") == [("100", BTC), ("101", BTC)]
        x.release("cancel")
        await desk.settle()
        assert desk.problems() == ["OrderNotFound: 100"]
        assert len(x.edits) == 1

        if outcome == "its cancel fails":
            x.fail_cancel.add("101")
        x.release("cancel")
        await desk.settle()
        if outcome == "its cancel fails":
            # 97.0 is the price of the modify that the cancel has dropped.
            assert x.sent("edit")[1:] == [("101", BTC, "limit", "buy", 0.5, 98.0)]
            assert await desk.carried_out(x.edits[1]) == "102"
            assert desk.problems() == ["OrderNotFound: 101"]
            assert desk.tracked() == {oid: "102"}
            assert desk.news() == []
        else:
            assert len(x.edits) == 1
            assert desk.problems() == [not_tracked("MODIFY", oid)]
            assert desk.tracked() == {}
            assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, **REPLACES)


def test_a_modify_sent_after_a_cancel_waits_to_see_whether_an_order_comes_in_its_place():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid, 98.0)
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        await desk.modify_later(oid, 97.0, 0.5)
        assert desk.problems() == []
        x.fail_cancel.add("101")
        assert await desk.carried_out(edit) == "101"
        assert desk.problems() == ["OrderNotFound: 101"]
        assert x.sent("edit")[1:] == [("101", BTC, "limit", "buy", 0.5, 97.0)]
        await desk.carried_out(x.edits[1])

    play(script, **REPLACES)


def test_cancel_all_reaches_every_order_whatever_runs_and_waits():
    async def script(desk):
        x = desk.exchange
        waits = await desk.place()
        edited = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        idle = await desk.place(lambda s: s.limit_sell(102.0, 1.0))
        elsewhere = await desk.place(lambda s: s.limit_buy(9.0, 1.0, symbol=ETH))
        edits = [await desk.modify(waits, 98.0), await desk.modify(edited, 100.0),
                 await desk.modify(elsewhere, 8.0)]
        await desk.modify_later(waits, 97.0)
        await desk.modify_later(elsewhere, 7.0, 0.9)
        assert x.replace(edits[1]) == "104"
        desk.strategy.cancel_all_orders(BTC)
        await desk.settle()
        assert sorted(x.sent("cancel")) == [("100", BTC), ("101", BTC), ("102", BTC)]
        assert sorted(desk.news()) == [(waits, "CANCELED", 0.0, 0.0), (idle, "CANCELED", 0.0, 0.0)]
        assert desk.problems() == ["OrderNotFound: 101"]

        x.refuse(edits[0])
        x.answer(edits[1], "104")
        await desk.settle()
        assert x.sent("cancel")[3:] == [("104", BTC)]
        assert desk.news() == [(edited, "CANCELED", 0.0, 0.0)]
        assert desk.problems() == ["RequestTimeout: the edit"]
        assert len(x.edits) == 3

        assert await desk.carried_out(edits[2]) == "105"
        assert x.sent("edit")[3:] == [("105", ETH, "limit", "buy", 0.9, 7.0)]
        last = await desk.carried_out(x.edits[3])
        assert desk.tracked() == {elsewhere: last}
        assert desk.news() == []

    play(script, **REPLACES)


def test_during_cancel_all_a_modify_waits_for_the_cancel_of_its_own_order():
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        orders = {"100": await desk.place(),
                  "101": await desk.place(lambda s: s.limit_sell(101.0, 1.0))}
        desk.strategy.cancel_all_orders(BTC)
        await desk.settle()
        (first, _), = x.sent("cancel")
        second, = set(orders) - {first}
        for oid in orders.values():
            await desk.modify_later(oid, 100.0, 0.5)
        x.release("cancel")
        await desk.settle()
        assert desk.news() == [(orders[first], "CANCELED", 0.0, 0.0)]
        assert desk.problems() == [not_tracked("MODIFY", orders[first])]
        assert x.edits == []

        x.fail_cancel.add(second)
        x.release("cancel")
        await desk.settle()
        assert desk.problems() == [f"OrderNotFound: {second}"]
        assert [(edit.oid, edit.qty, edit.price) for edit in x.edits] == [(second, 0.5, 100.0)]
        last = await desk.carried_out(x.edits[0])
        assert desk.tracked() == {orders[second]: last}
        assert desk.news() == []

    play(script, **REPLACES)


def cancels_when_filled(cancel):
    class CancelsWhenFilled(Listener):
        def on_fill(self, ctx, event):
            super().on_fill(ctx, event)
            CANCELS[cancel](self, event.order_id)
    return CancelsWhenFilled


# The answer to an edit gives the modify that waits its turn, and what the answer
# says reaches the strategy before that modify is sent.
@both_ways
@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_sent_on_a_fill_in_the_answer_drops_the_modify_that_waits(cancel, way):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0)
        new = x.carry_out(first)
        x.fill_unseen(new, 0.2, 98.0)
        x.answer(first, new)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 98.0)]
        assert x.sent("cancel") == [(new, BTC)]
        assert len(x.edits) == 1
        x.release("cancel")
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.tracked() == {}

    play(script, **way, strategy_class=cancels_when_filled(cancel))


# The exchange may carry out an edit before a cancel sent earlier. The order that
# such an edit places would stay on the book with nobody to cancel it.
def test_a_modify_dropped_by_a_cancel_leaves_no_order_on_the_book():
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0)
        new = x.carry_out(first)
        x.fill_unseen(new, 0.2, 98.0)
        x.answer(first, new)
        await desk.settle()
        for edit in x.edits[1:]:
            await desk.carried_out(edit)
        while x.waiting():
            x.release("cancel")
            await desk.settle()
        desk.news()
        assert x.open() == []

    play(script, **REPLACES, strategy_class=cancels_when_filled("cancel_order"))


# Both edits are answered in the same step of the loop, and the strategy cancels
# one order on the fill of the other.
@pytest.mark.parametrize("cancel", CANCELS)
def test_a_cancel_sent_on_a_fill_of_another_order_drops_the_modify_that_waits(cancel):
    class CancelsTheFirst(Listener):
        first = None

        def on_fill(self, ctx, event):
            super().on_fill(ctx, event)
            CANCELS[cancel](self, self.first)

    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        oid = desk.strategy.first = await desk.place()
        other = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
        first = await desk.modify(oid, 98.0)
        await desk.modify_later(oid, 97.0)
        of_other = await desk.modify(other, 102.0)
        x.fill_unseen("101", 0.5, 102.0)
        x.answer(of_other, "101")
        x.answer(first, x.carry_out(first))
        await desk.settle()
        assert desk.news() == [(other, "PARTIALLY_FILLED", 0.5, 102.0)]
        assert len(x.edits) == 2
        while x.waiting():
            x.release("cancel")
            await desk.settle()
        desk.news()

    play(script, **REPLACES, strategy_class=CancelsTheFirst)


# ── news of an order that has ended ──────────────────────────────────


@pytest.mark.parametrize("cancel", CANCELS)
def test_a_fill_told_after_the_answer_to_a_cancel_is_reported(cancel):
    async def script(desk):
        x = desk.exchange
        x.bare_cancel_answer = True
        oid = await desk.place()
        x.fill("100", 0.2, 99.0)
        await desk.settle()
        CANCELS[cancel](desk.strategy, oid)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.2, 99.0), (oid, "CANCELED", 0.0, 0.0)]

        x.push("100")
        x.fill("100", 0.3, 98.0)
        x.push("100")
        x.fill("100", 0.5, 97.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 98.0),
                               (oid, "PARTIALLY_FILLED", 0.5, 97.0)]
        assert desk.strategy.position() == pytest.approx(1.0)
        assert desk.tracked() == {}

    play(script)


def test_a_closed_order_that_does_not_say_what_was_filled_is_filled_when_it_does():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.push("100", status="closed", filled=None)
        await desk.settle()
        assert desk.news() == []
        assert desk.tracked() == {}
        x.fill("100", 1.0, 98.5)
        x.push("100")
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 98.5)]
        assert desk.strategy.position() == pytest.approx(1.0)

    play(script)


@pytest.mark.parametrize("told_by", ["the stream", "the answer"])
@pytest.mark.parametrize("ending, status", [("canceled", "CANCELED"), ("expired", "EXPIRED")])
def test_an_order_that_ended_with_nothing_remaining_is_not_filled(ending, status, told_by):
    """Some exchanges count what was cancelled out of the remaining size."""
    class Ends(HeldExchange):
        async def cancel_order(self, oid, sym=None, params=None):
            return dict(await super().cancel_order(oid, sym), status=ending)

    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill_unseen("100", 0.4, 99.0)
        x.orders["100"]["remaining"] = 0.0
        if told_by == "the stream":
            x.end("100", ending)
        else:
            desk.strategy.cancel_order(oid)
        await desk.settle()
        x.push("100")
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 99.0), (oid, status, 0.0, 0.0)]
        assert desk.tracked() == {}

    play(script, exchange_class=Ends)


def test_the_last_orders_that_ended_keep_their_fill_count(monkeypatch):
    monkeypatch.setattr(lrvx.ccxt, "_FINISHED_ORDERS_KEPT", 3)

    async def script(desk):
        x = desk.exchange
        orders = {}
        for _ in range(5):
            oid = await desk.place()
            ccxt_id = desk.tracked()[oid]
            orders[ccxt_id] = oid
            x.fill(ccxt_id, 0.1, 99.0)
            x.end(ccxt_id, "canceled")
            await desk.settle()
            assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 99.0),
                                   (oid, "CANCELED", 0.0, 0.0)]
        for ccxt_id in ("102", "103", "104"):
            x.fill(ccxt_id, 0.2, 98.0)
        await desk.settle()
        assert desk.news() == [(orders[ccxt_id], "PARTIALLY_FILLED", 0.2, 98.0)
                               for ccxt_id in ("102", "103", "104")]
        assert list(desk.broker._finished_orders) == ["102", "103", "104"]

    play(script)


@pytest.mark.parametrize("status", ["closed", "open"])
def test_after_the_last_fill_only_a_fill_is_news(status):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        x.fill_unseen("100", 1.0, 99.0)
        x.push("100", status=status)
        await desk.settle()
        assert desk.news() == [(oid, "FILLED", 1.0, 99.0)]
        x.push("100", status="canceled")
        await desk.settle()
        assert desk.news() == []
        x.push("100", status="closed", filled=1.5)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.5, 99.0)]
        assert desk.tracked() == {}

    play(script)


# ── what a waiting modify leaves behind ──────────────────────────────


@pytest.mark.parametrize("ending", ["answered", "cancelled"])
@pytest.mark.parametrize("sent", ["one by one", "at once"])
def test_many_modifies_during_one_edit_leave_nothing_behind(sent, ending):
    async def script(desk):
        x, broker = desk.exchange, desk.broker
        oid = await desk.place()
        first = await desk.modify(oid)
        for i in range(300):
            desk.strategy.modify_order(oid, 90.0 + i % 7, 1.0 + i)
            if sent == "one by one":
                await desk.settle()
                assert len(desk.signals()) == 2
        await desk.settle()
        assert len(desk.signals()) == 2
        assert (len(broker._order_requests), len(broker._running_edits)) == (1, 1)
        assert len(x.edits) == 1

        if ending == "cancelled":
            desk.strategy.cancel_order(oid)
            await desk.settle()
        new = await desk.carried_out(first)
        if ending == "answered":
            assert x.sent("edit")[1:] == [(new, BTC, "limit", "buy", 300.0, 95.0)]
            last = await desk.carried_out(x.edits[1])
            assert desk.tracked() == {oid: last}
            assert desk.news() == []
        else:
            assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
            assert (len(x.edits), x.open(), desk.tracked()) == (1, [], {})
        assert desk.signals() == []
        assert (broker._order_requests, broker._running_edits) == ({}, {})

    play(script, **REPLACES)


@pytest.mark.parametrize("stopped", ["as it waits", "as its turn comes"])
def test_a_waiting_modify_whose_task_is_cancelled_does_not_block_the_next(stopped):
    async def script(desk):
        x, broker = desk.exchange, desk.broker
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        running = desk.signals()
        await desk.modify_later(oid, 97.0, 0.9)
        task, = set(desk.signals()) - set(running)
        if stopped == "as it waits":
            task.cancel()
            await desk.settle()
            assert desk.signals() == running
            assert desk.problems() == [cut_short(f"MODIFY of order {oid}")]
            await desk.modify_later(oid, 96.0, 0.8)
            await desk.carried_out(first)
        else:
            # An error is reported when the next modify has been let go.
            broker.on_error = lambda where, e: task.cancel()
            x.refuse(first)
            await desk.settle()
            assert task.cancelled()
            assert len(x.edits) == 1
            assert broker._order_requests == {}
            await desk.modify(oid, 96.0, 0.8)
        assert [(edit.qty, edit.price) for edit in x.edits] == [(1.0, 98.0), (0.8, 96.0)]
        last = await desk.carried_out(x.edits[1])
        assert desk.tracked() == {oid: last}
        assert desk.news() == []

    play(script, **REPLACES)


def test_a_modify_whose_task_is_cancelled_with_nobody_after_it_leaves_nothing():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        running = desk.signals()
        await desk.modify_later(oid, 97.0, 0.9)
        task, = set(desk.signals()) - set(running)
        task.cancel()
        await desk.settle()
        assert desk.problems() == [cut_short(f"MODIFY of order {oid}")]
        await desk.carried_out(first)
        assert len(x.edits) == 1
        assert desk.broker._order_requests == {}
        last = await desk.modified(oid, 96.0)
        assert desk.tracked() == {oid: last}
        assert desk.news() == []

    play(script, **REPLACES)


@both_ways
@pytest.mark.parametrize("waits", [True, False], ids=["one waits", "nobody waits"])
@pytest.mark.parametrize("request_", [*CANCELS, "modify_order"])
def test_a_request_whose_task_is_cancelled_does_not_block_a_modify(request_, waits, way):
    async def script(desk):
        x = desk.exchange
        x.hold.add("cancel")
        orders = [await desk.place(), await desk.place()]
        if request_ == "modify_order":
            await desk.modify(orders[0], 98.0)
        else:
            CANCELS[request_](desk.strategy, orders[0])
            await desk.settle()
            assert len(x.sent("cancel")) == 1
        sent = len(x.edits)
        task, = desk.signals()
        if waits:
            await desk.modify_later(orders[0], 97.0, 0.9)
        task.cancel()
        await desk.settle()
        assert task.cancelled()
        named = {"cancel_order": "CANCEL", "modify_order": "MODIFY"}
        assert desk.problems() == [cut_short(
            f"{named[request_]} of order {orders[0]}" if request_ in named else "CANCEL_ALL")]
        if not waits:
            assert desk.broker._order_requests == {}
            await desk.modify(orders[0], 97.0, 0.9)
        await desk.modify(orders[1], 96.0, 0.8)
        assert x.sent("edit")[sent:] == [("100", BTC, "limit", "buy", 0.9, 97.0),
                                         ("101", BTC, "limit", "buy", 0.8, 96.0)]
        new = [await desk.carried_out(edit) for edit in x.edits[sent:]]
        assert desk.tracked() == dict(zip(orders, new))
        assert desk.news() == []

    play(script, **way)


@pytest.mark.parametrize("edit_first", [True, False], ids=["the edit first", "the other first"])
def test_the_tasks_of_an_edit_and_of_the_modify_that_waits_are_cancelled_at_once(edit_first):
    """As asyncio.run does at the end, in any order."""
    async def script(desk):
        oid = await desk.place()
        await desk.modify(oid, 98.0)
        running, = desk.signals()
        await desk.modify_later(oid, 97.0)
        waits, = set(desk.signals()) - {running}
        for task in (running, waits) if edit_first else (waits, running):
            task.cancel()
        await desk.settle()
        assert running.cancelled() and waits.cancelled()
        assert desk.problems() == [cut_short(f"MODIFY of order {oid}")] * 2

    play(script, **REPLACES)


def test_a_dropped_modify_whose_task_is_cancelled_leaves_the_later_one():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        first = await desk.modify(oid, 98.0)
        running, = desk.signals()
        await desk.modify_later(oid, 97.0, 0.9)
        dropped, = set(desk.signals()) - {running}
        desk.strategy.modify_order(oid, 96.0, 0.8)
        # The later one has taken its place, and it does not know yet.
        await asyncio.sleep(0)
        dropped.cancel()
        await desk.settle()
        assert dropped.cancelled()
        assert desk.problems() == [cut_short(f"MODIFY of order {oid}")]
        new = await desk.carried_out(first)
        assert x.sent("edit")[1:] == [(new, BTC, "limit", "buy", 0.8, 96.0)]
        await desk.carried_out(x.edits[1])

    play(script, **REPLACES)


# ── what the replacing order goes out with ───────────────────────────


def _naming(asked):
    """A broker for an exchange with names of its own for the trigger and the
    distance and a parameter of its own; `asked` gets what order_params was given."""
    names = {"stopPrice": "triggerPx", "trailingDelta": "callbackSpread",
             "callbackRate": "callbackRatio"}

    class Naming(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            asked.append((ccxt_sym, sig.order_id, sig.order_type, sig.side, sig.quantity,
                          sig.price, sig.trigger_price))
            params = super().order_params(ccxt_sym, sig)
            return {**{names.get(k, k): v for k, v in params.items()}, "tdMode": "cross"}
    return Naming


# order: (how it is placed, its ccxt type, the two prices it is moved to, the
# price of each edit, the params of each edit besides tdMode)
ORDERS = {
    "post-only limit": (
        lambda s: s.limit_sell(101.0, 1.0, symbol=ETH, tif="post_only"), "limit", (102.0, 103.0),
        (102.0, 103.0), ({"postOnly": True}, {"postOnly": True})),
    "stop market": (
        lambda s: s.stop_market("sell", 95.0, 1.0, symbol=ETH), "stop_market", (96.0, 97.0),
        (None, None), ({"triggerPx": 96.0}, {"triggerPx": 97.0})),
    "stop limit": (
        lambda s: s.stop_limit("sell", 95.0, 94.0, 1.0, symbol=ETH), "stop_limit", (94.5, 93.5),
        (94.5, 93.5), ({"triggerPx": 95.0}, {"triggerPx": 95.0})),
    "take-profit market": (
        lambda s: s.take_profit_market("sell", 120.0, 1.0, symbol=ETH), "take_profit_market",
        (121.0, 122.0), (None, None), ({"triggerPx": 121.0}, {"triggerPx": 122.0})),
    "take-profit limit": (
        lambda s: s.take_profit_limit("sell", 120.0, 119.0, 1.0, symbol=ETH), "take_profit_limit",
        (119.5, 118.5), (119.5, 118.5), ({"triggerPx": 120.0}, {"triggerPx": 120.0})),
    "trailing stop": (
        lambda s: s.trailing_stop("sell", 5.0, 1.0, symbol=ETH), "trailing_stop_market",
        (96.0, 97.0), (None, None), ({"callbackSpread": 5.0, "stopPrice": 96.0},
                                     {"callbackSpread": 5.0, "stopPrice": 97.0})),
    "trailing stop in percent": (
        lambda s: s.trailing_stop_percent("sell", 150, 1.0, symbol=ETH), "trailing_stop_market",
        (96.0, 97.0), (None, None), ({"callbackRatio": 1.5, "stopPrice": 96.0},
                                     {"callbackRatio": 1.5, "stopPrice": 97.0})),
}


@pytest.mark.parametrize("order", ORDERS)
def test_a_replacing_order_goes_out_with_the_params_of_a_placement(order):
    emit, type_, moves, prices, params = ORDERS[order]

    async def script(desk):
        x = desk.exchange
        oid = await desk.place(emit)
        for price, qty, old in zip(moves, (0.5, 0.4), ("100", "101")):
            edit = await desk.modify(oid, price, qty)
            new = x.replace(edit)
            x.push(old)
            await desk.settle()
            x.answer(edit, new)
            await desk.settle()
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

        assert x.sent("edit") == [("100", ETH, type_, "sell", 0.5, prices[0]),
                                  ("101", ETH, type_, "sell", 0.4, prices[1])]
        assert [p for p in x.params if p[0] == "edit"] == [
            ("edit", "100", {**params[0], "tdMode": "cross"}),
            ("edit", "101", {**params[1], "tdMode": "cross"})]
        assert x.sent("cancel") == [("102", ETH)]

    play(script, **REPLACES, broker_class=_naming([]))


# order: (how it is placed, (its price, its trigger) as placed, after a modify
# to 96.0 and after one that names no price)
SIGNALS = {
    "limit": (lambda s: s.limit_sell(101.0, 1.0), (101.0, 0.0), (96.0, 0.0), (96.0, 0.0)),
    "stop_market": (lambda s: s.stop_market("sell", 95.0, 1.0),
                    (0.0, 95.0), (0.0, 96.0), (0.0, 96.0)),
    "stop_limit": (lambda s: s.stop_limit("sell", 95.0, 94.0, 1.0),
                   (94.0, 95.0), (96.0, 95.0), (96.0, 95.0)),
    "trailing_stop": (lambda s: s.trailing_stop("sell", 5.0, 1.0),
                      (0.0, 0.0), (0.0, 96.0), (0.0, 96.0)),
}


@pytest.mark.parametrize("order_type", SIGNALS)
def test_order_params_is_asked_with_the_order_as_it_becomes(order_type):
    emit, *prices = SIGNALS[order_type]
    asked = []

    async def script(desk):
        oid = await desk.place(emit)
        await desk.modified(oid, 96.0, 0.5)
        await desk.modified(oid, 0.0, 0.4)
        assert asked == [(BTC, oid, order_type, "sell", qty, *price)
                         for qty, price in zip((1.0, 0.5, 0.4), prices)]

    play(script, **REPLACES, broker_class=_naming(asked))


@both_ways
def test_a_modify_without_a_price_keeps_the_trigger_of_the_last_one(way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
        await desk.modified(oid, 96.0, 0.5)
        await desk.modified(oid, 0.0, 0.4)
        assert [c[2:] for c in x.sent("edit")] == [("market", "sell", 0.5, None),
                                                   ("market", "sell", 0.4, None)]
        assert [p[2] for p in x.params[1:]] == [stop_at(96.0, way)] * 2

    play(script, **way)


@both_ways
@pytest.mark.parametrize("emit, price, replaced, amended", [
    (lambda s: s.limit_sell(101.0, 1.0), 101.0, None, None),
    (lambda s: s.stop_limit("sell", 95.0, 101.0, 1.0), 101.0,
     {"stopLossPrice": 95.0}, {"triggerPrice": 95.0}),
    (lambda s: s.take_profit_limit("sell", 105.0, 101.0, 1.0), 101.0,
     {"takeProfitPrice": 105.0}, {"triggerPrice": 105.0}),
    (lambda s: s.market_sell(1.0), None, None, None),
], ids=["limit", "stop limit", "take-profit limit", "market"])
def test_a_modify_without_a_price_sends_the_last_one(emit, price, replaced, amended, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(emit)
        for new_price, qty in ((0.0, 0.9), (96.0, 0.8), (0.0, 0.7), (0.0, 0.6)):
            await desk.modified(oid, new_price, qty)
        assert [edit[4:] for edit in x.sent("edit")] == [
            (0.9, price), (0.8, 96.0), (0.7, 96.0), (0.6, 96.0)]
        assert [p for call, _, p in x.params if call == "edit"] == [
            replaced if way is REPLACES else amended] * 4

    play(script, **way)


@both_ways
@pytest.mark.parametrize("emit, distance", [
    (lambda s: s.trailing_stop("sell", 5.0, 1.0), {"callbackSpread": 5.0}),
    (lambda s: s.trailing_stop_percent("sell", 150, 1.0), {"callbackRatio": 1.5})],
    ids=["offset", "percent"])
def test_a_trailing_stop_that_never_had_a_trigger_gets_none(emit, distance, way):
    async def script(desk):
        x = desk.exchange
        oid = await desk.place(emit)
        await desk.modified(oid, 0.0, 0.5)
        assert x.params[-1] == (
            "edit", "100", {**distance, "tdMode": "cross"} if way is REPLACES else None)

    play(script, **way, broker_class=_naming([]))


def test_order_params_that_raises_on_a_modify_leaves_the_order_as_it_was():
    class Refuses(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            if sig.quantity == 0.5:
                raise ValueError("not this size")
            return super().order_params(ccxt_sym, sig)

    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        desk.strategy.modify_order(oid, 98.0, 0.5)
        await desk.settle()
        assert desk.problems() == ["ValueError: not this size"]
        assert x.edits == []
        x.fill("100", 0.3, 99.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.3, 99.0)]
        await desk.modified(oid, 0.0, 0.6)
        assert x.sent("edit") == [("100", BTC, "limit", "buy", 0.6, 99.0)]

    play(script, **REPLACES, broker_class=Refuses)


@both_ways
def test_signals_made_by_hand_do_not_mislead_an_edit(way):
    """A price on an order that has none, and a modify that names another symbol."""
    async def script(desk):
        x = desk.exchange
        signal = lrvx.Signal()
        signal.symbol, signal.order_id = int(desk.strategy.symbols[0]), 7
        signal.order_type, signal.side, signal.quantity = "stop_market", "sell", 1.0
        signal.price, signal.trigger_price = 50.0, 95.0
        desk.broker._on_signal(signal)
        await desk.settle()
        assert desk.news() == [(7, "ACCEPTED", 0.0, 0.0)]
        change = lrvx.Signal()
        change.symbol, change.order_type = int(desk.strategy.symbols[1]), "modify"
        change.order_id, change.new_price, change.new_quantity = 7, 96.0, 0.5
        desk.broker._on_signal(change)
        await desk.settle()
        assert x.sent("edit") == [("100", BTC, "market", "sell", 0.5, None)]
        assert x.params[-1] == ("edit", "100", stop_at(96.0, way))
        await desk.carried_out(x.edits[0])

    play(script, **way)


def test_a_hand_built_close_position_stays_reduce_only():
    async def script(desk):
        x = desk.exchange
        signal = lrvx.Signal()
        signal.symbol, signal.order_id = int(desk.strategy.symbols[0]), 7
        signal.order_type, signal.side, signal.quantity = "close_position", "sell", 1.0
        desk.broker._on_signal(signal)
        await desk.settle()
        assert desk.news() == [(7, "ACCEPTED", 0.0, 0.0)]
        for qty in (0.5, 0.4):
            change = lrvx.Signal()
            change.order_type, change.order_id = "modify", 7
            change.new_price, change.new_quantity = 98.0, qty
            desk.broker._on_signal(change)
            await desk.settle()
            x.answer(x.edits[-1], x.replace(x.edits[-1]))
            await desk.settle()
        assert x.params == [("create", "100", {"reduceOnly": True}),
                            ("edit", "100", {"reduceOnly": True}),
                            ("edit", "101", {"reduceOnly": True})]

    play(script, **REPLACES)


# ── what an exchange's own edit gets ─────────────────────────────────

BOTH = {"postOnly": True, "reduceOnly": True}
# exchange, market, the flags its edit is told of an order that has both;
# None for an exchange that is in no table.
OWN_EDITS = [
    ("bingx", "swap", {"timeInForce": "PostOnly", "reduceOnly": True}),
    ("bitfinex", "swap", BOTH), ("derive", "swap", BOTH), ("hyperliquid", "swap", BOTH),
    ("nado", "swap", BOTH), ("nado", "spot", BOTH),
    ("bullish", "swap", {"postOnly": True}), ("kraken", "swap", {"postOnly": True}),
    ("modetrade", "swap", {"postOnly": True}), ("poloniex", "swap", {"postOnly": True}),
    ("upbit", "swap", {"postOnly": True}), ("woofipro", "swap", {"postOnly": True}),
    ("binance", "spot", {"postOnly": True}), ("binanceus", "spot", {"postOnly": True}),
    ("binance", "swap", None), ("bybit", "swap", None), ("bybit", "spot", None),
    ("okx", "swap", None), ("gate", "swap", None), ("bitget", "swap", None),
]
EDITED = [(*row, order) for row in OWN_EDITS for order in ("limit", "stop_market")]


@pytest.mark.parametrize("name, market, flags, order", EDITED,
                         ids=[f"{name} {market}-{order}" for name, market, _, order in EDITED])
def test_an_edit_of_the_exchange_gets_the_flags_of_the_tables_alone(name, market, flags, order):
    """The flags are the subclass's here: the signal asks for none."""
    asked = []

    class Adding(_naming(asked)):
        def order_params(self, ccxt_sym, sig):
            return {**super().order_params(ccxt_sym, sig), **BOTH, "timeInForce": "GTX"}

        # A market stop in the words of the user is not placed on some of these.
        async def _place_stop_market(self, sym, side, sig):
            self._track_order(sym, sig, await self.exchange.create_order(
                sym, "stop_market", side, sig.quantity, None, self._params_of(sym, sig)))

    async def script(desk):
        x = desk.exchange
        if order == "limit":
            oid = await desk.place(lambda s: s.limit_sell(101.0, 1.0))
            trigger = {}
        else:
            oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
            trigger = {"stopPrice": 96.0}
        for _ in range(2):
            await desk.modified(oid, 96.0, 0.5)
        want = {**(flags or {}), **trigger} or None
        assert [p[2] for p in x.params if p[0] == "edit"] == [want, want]
        if flags is None:
            assert len(asked) == 1, "asked for the placement only"

    play(script, name, edit_order=True, market=market, broker_class=Adding)


def test_an_order_stays_post_only_when_order_params_has_another_name_for_it():
    class Renames(CcxtBroker):
        def order_params(self, ccxt_sym, sig):
            params = super().order_params(ccxt_sym, sig)
            if params.pop("postOnly", False):
                params["timeInForce"] = "PO"
            return params

    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.limit_buy(99.0, 1.0, tif="post_only"))
        await desk.modified(oid, 98.0)
        assert x.params == [("create", "100", {"timeInForce": "PO"}),
                            ("edit", "100", {"postOnly": True})]

    play(script, "bitfinex", edit_order=True, broker_class=Renames)


def test_order_params_is_given_the_quantity_left_when_the_edit_has_the_whole_size():
    asked = []

    async def script(desk):
        x = desk.exchange
        oid = await desk.place(lambda s: s.limit_sell(101.0, 1.0, tif="post_only"))
        x.fill("100", 0.1, 101.0)
        await desk.modified(oid, 102.0, 0.2)
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.1, 101.0)]
        assert x.edits[0].qty == 0.3
        assert [quantity for *_, quantity, _, _ in asked] == [1.0, 0.2]

    play(script, "kraken", market="spot", edit_order=True, broker_class=_naming(asked))


# ── exchanges that cannot keep an order post-only ────────────────────


def _post_only_warnings(caplog):
    return [r.getMessage() for r in caplog.records
            if r.name == "lrvx.ccxt" and r.levelno == logging.WARNING
            and "post-only" in r.getMessage()]


def _modify_twice(name, market, tif):
    async def script(desk):
        for _ in range(2):
            oid = await desk.place(lambda s: s.limit_buy(99.0, 1.0, tif=tif))
            for price in (98.0, 97.0):
                await desk.modified(oid, price)

    play(script, name, edit_order=True, market=market)


@pytest.mark.parametrize("name", ["bitget", "bitstamp", "foxbit"])
def test_an_edit_that_loses_post_only_is_warned_of_once_per_broker(name, caplog):
    for brokers in (1, 2):
        _modify_twice(name, "spot", "post_only")
        warned = _post_only_warnings(caplog)
        assert len(warned) == brokers
        assert name in warned[-1]


@pytest.mark.parametrize("name, market, tif", [
    ("bitget", "spot", "gtc"), ("bitstamp", "spot", "ioc"), ("foxbit", "spot", "gtc"),
    ("bitget", "swap", "post_only"), ("bybit", "spot", "post_only"), ("okx", "spot", "post_only"),
    ("binance", "spot", "post_only"), ("kraken", "spot", "post_only")])
def test_an_edit_that_loses_nothing_is_not_warned_of(name, market, tif, caplog):
    _modify_twice(name, market, tif)
    assert _post_only_warnings(caplog) == []


def test_an_order_that_is_not_modified_is_not_warned_of(caplog):
    async def script(desk):
        oid = await desk.place(lambda s: s.limit_buy(99.0, 1.0, tif="post_only"))
        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, "bitget", edit_order=True, market="spot")
    assert _post_only_warnings(caplog) == []


# ── all of it at random ──────────────────────────────────────────────


@both_ways
@pytest.mark.parametrize("seed", range(40))
def test_every_fill_is_heard_of_once_whatever_comes_first(seed, way):
    """Calls are answered late, in any order and with the id alone; updates come
    before the answer, or are lost with the stream. An order of the exchange
    fills at a price of its own, 1000 and its id: a fill that is heard of says
    whose it is."""
    rng = random.Random(seed)

    async def script(desk):
        x, strategy = desk.exchange, desk.strategy
        x.hold = {"create", "cancel", "fetch"}
        placed = []           # lrvx ids
        owner = {}            # exchange id: lrvx id
        last, mail = {}, []   # the last update of each order; the updates not delivered yet

        def place():
            emit = rng.choice([strategy.limit_buy, strategy.limit_sell])
            placed.append(emit(99.0, float(rng.randint(1, 9)), symbol=rng.choice([BTC, ETH])))

        def modify():
            strategy.modify_order(rng.choice(placed[-4:]), rng.choice([0.0, 98.0]),
                                  float(rng.randint(1, 9)))

        def cancel():
            strategy.cancel_order(rng.choice(placed[-4:]))

        def fill():
            oid = rng.choice(x.open())
            x.fill_unseen(oid, rng.randint(1, int(x.orders[oid]["remaining"])), 1000.0 + int(oid))

        def deliver():
            update = mail.pop(0)
            x.push(update["id"], **update)

        def lose_the_stream():
            mail.clear()
            x.drop_orders_stream()

        def answer():
            """An edit is first carried out and later answered."""
            call = rng.choice(x.waiting())
            if call in x.held:
                x.bare_placement_answer = x.bare_cancel_answer = rng.random() < 0.5
                call.answer.set_result(None)
            elif hasattr(call, "new"):
                rng.choice([x.answer, x.answer_id_only])(call, call.new)
            elif call.oid in x.open() and call.qty > x.orders[call.oid]["filled"]:
                call.new = x.carry_out(call)
                if call.new != call.oid:
                    owner[call.new] = owner[call.oid]
            else:
                x.refuse(call, OrderNotFound(call.oid))

        async def do(step):
            step()
            await desk.settle()
            for oid, order in x.orders.items():
                owner.setdefault(oid, placed[-1])
                if last.get(oid) != order:
                    last[oid] = dict(order)
                    mail.append(last[oid])

        await do(place)
        for _ in range(50):
            await do(rng.choice(
                [place, modify, modify, cancel, lose_the_stream] + [deliver] * bool(mail)
                + [fill] * 2 * bool(x.open()) + [answer] * 4 * bool(x.waiting())))
        x.hold.clear()
        while x.waiting():
            await do(answer)
        await do(lose_the_stream)

        heard = Counter()
        for order_id, _, qty, price in desk.news():
            if qty:
                oid = str(round(price) - 1000)
                assert order_id == owner[oid]
                heard[oid] += qty
        assert heard == {oid: o["filled"] for oid, o in x.orders.items() if o["filled"]}
        assert desk.tracked() == {owner[oid]: oid for oid in x.open()}
        assert {problem.split(":")[0] for problem in desk.problems()} <= {
            "ConnectionError", "OrderNotFound", "ValueError"}

    play(script, **way)


# ── the memory of the broker ─────────────────────────────────────────


@pytest.mark.parametrize("stream", ["silent", "tells"])
def test_many_modifies_of_one_order_leave_one_order_in_the_broker(stream, monkeypatch):
    kept = 50
    monkeypatch.setattr(lrvx.ccxt, "_FINISHED_ORDERS_KEPT", kept)
    # More than Python nests calls: what an order keeps of its earlier prices
    # must not pile up either.
    count = sys.getrecursionlimit() + 200

    async def script(desk):
        x, broker = desk.exchange, desk.broker
        oid = await desk.place(lambda s: s.stop_market("sell", 95.0, 1.0))
        old = "100"
        for i in range(count):
            new = await desk.modified(oid, 90.0 + i % 7)
            if stream == "tells":
                x.push(old, new)
                await desk.settle()
            assert desk.tracked() == {oid: new}
            assert len(broker._finished_orders) <= kept
            old = new
        assert desk.news() == [] and desk.problems() == []
        assert len(x.sent("edit")) == count
        assert broker._pending_placements == {}

        x.end(new, "canceled")
        await desk.settle()
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]
        assert desk.tracked() == {}
        assert len(broker._finished_orders) <= kept

    play(script, **REPLACES)


# ── an answer that names the amendment ───────────────────────────────


def _amended(desk, edit, amend_id="TJSMEH-AA67V-YUSQ6O"):
    """Carry out an edit the way Kraken does. ccxt gives the id of the
    amendment as that of the order, and nothing else."""
    desk.exchange.amend(edit)
    desk.exchange.answer_with(edit, {"id": amend_id, "info": {"amend_id": amend_id},
                                     "symbol": BTC, "status": None, "filled": None})


def test_an_order_keeps_its_id_when_the_answer_names_the_amendment():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        _amended(desk, await desk.modify(oid, 98.0, 1.0))
        await desk.settle()
        assert desk.tracked() == {oid: "100"}
        x.fill("100", 0.4, 98.0)
        await desk.settle()
        assert desk.news() == [(oid, "PARTIALLY_FILLED", 0.4, 98.0)]

        edit = await desk.modify(oid, 97.0, 0.5)
        assert (edit.oid, edit.qty) == ("100", 0.9), "0.4 filled and 0.5 left"
        _amended(desk, edit, "TJSMEH-AA67V-ZZZZZZ")
        await desk.settle()
        assert await desk.reconnect() == ["100"]

        desk.strategy.cancel_order(oid)
        await desk.settle()
        assert [cancelled for cancelled, *_ in x.sent("cancel")] == ["100"]
        assert x.open() == [] and desk.tracked() == {}
        assert desk.news() == [(oid, "CANCELED", 0.0, 0.0)]

    play(script, "kraken", market="spot", edit_order=True)


def test_an_id_that_is_not_of_the_amendment_is_of_the_order():
    async def script(desk):
        x = desk.exchange
        oid = await desk.place()
        edit = await desk.modify(oid)
        new = x.replace(edit)
        x.answer_with(edit, {"id": new, "info": {"amend_id": "TJSMEH-AA67V-YUSQ6O"}})
        await desk.settle()
        assert desk.tracked() == {oid: new}

    play(script, **REPLACES)
