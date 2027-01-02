"""Stops, take-profits and trailing orders that CcxtBroker has on an exchange.

Most exchanges keep such an order apart from the others, under an id of its own.
When it fires, the exchange sends another order, and that is the one that is
filled. The strategy knows of one order only: it hears ``TRIGGERED``, then the
fills, all under the id its emit has returned, in whatever order the exchange
tells of them. What the broker asks the exchange for is in
test_ccxt_conditional_requests.

The strategy here is long 1 and has a sell stop for it. The buy is the order
"100" of the exchange, the stop "101", and what it sends "102".
"""
from __future__ import annotations

import asyncio
import copy
import dataclasses
import os
import sys
from itertools import permutations
from types import SimpleNamespace
from unittest import mock

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx.ccxt  # noqa: E402
import test_ccxt_unknown_placement as placement  # noqa: E402
from support.fake_ccxt import (  # noqa: E402
    ConditionalExchange, OrderNotFound, can_be_asked, flag_of)

SPOT, SWAP, OTHER_SWAP = "BTC/USDT", "BTC/USDT:USDT", "ETH/USDT:USDT"
STOP, SENT = "101", "102"

STOP_MARKET = "stop_market"
ORDERS = {
    STOP_MARKET: lambda s: s.stop_market("sell", 95.0, 1.0),
    "stop_limit": lambda s: s.stop_limit("sell", 95.0, 94.0, 1.0),
    "take_profit_market": lambda s: s.take_profit_market("sell", 105.0, 1.0),
    "take_profit_limit": lambda s: s.take_profit_limit("sell", 105.0, 104.0, 1.0),
    "trailing_stop_market": lambda s: s.trailing_stop("sell", 5.0, 1.0),
}

# Every exchange that has conditional orders apart somewhere, and some that do not.
APART = ("okx", "okxus", "myokx", "gate", "gateeu", "bitget", "deepcoin", "woo", "woofipro",
         "modetrade", "derive", "binance", "binanceusdm", "binancecoinm", "blofin", "htx", "mexc",
         "weex", "xt", "kucoin", "poloniex", "bybit", "bybiteu", "bybitid", "okcoin", "exmo", "dydx",
         "nado", "pacifica", "bydfi", "hashkey")
TOGETHER = ("binanceus", "bitfinex", "bitmex", "coinbase", "deribit", "hyperliquid", "kraken",
            "krakenfutures", "kucoinfutures", "phemex")


def exchanges_with(symbol):
    """dYdX has no spot."""
    return [name for name in APART + TOGETHER if (name, symbol) != ("dydx", SPOT)]


# KuCoin does not say of a stop on spot whether it keeps its id when it fires, nor
# whether the order it sends if it does not has its client order id.
kucoin_spot = pytest.mark.parametrize("speech", [
    {"same_id": True}, {"same_id": False, "same_name": True}, {"same_id": False}], ids=str)


def on(*exchange_ids):
    return pytest.mark.parametrize("exchange_id", exchange_ids)


def play(script, exchange_id, symbol=SWAP, *others, listener=placement.Listener, has=None,
         speech=None, **options):
    """Run `script(session, exchange)`. The exchange has `others` beside the symbol."""
    x = ConditionalExchange(exchange_id, symbol, *others)
    if speech:
        x.speech = dataclasses.replace(x.speech, **speech)
    x.has.update(has or {})
    x.symbol = symbol
    with mock.patch.object(placement, "Listener", listener):
        placement.play(lambda s: script(s, x), exchange_id, x, **options)


async def long_with(s, x, *orders, qty=1.0):
    """Get long and place the orders, a stop unless told otherwise. Returns their
    ids once every stream is open and has been checked."""
    buy = await s.buy(qty, symbol=x.symbol)
    ids = [await s.send(order) for order in orders or (ORDERS[STOP_MARKET],)]
    x.fill("100", qty, 99.0)
    for i in range(len(ids)):
        x.tell(str(101 + i))
    await s.later(10)
    # Only the test of the acceptance itself looks at what is heard of the others.
    assert [e for e in s.news() if e[0] == buy] == [(buy, "ACCEPTED"), (buy, "FILLED", qty, 99.0)]
    assert s.position(x.symbol) == qty and s.closed == [buy]
    s.problems()
    s.closed.clear()
    x.asked()
    return ids[0] if len(ids) == 1 else ids


def flag(x, type_=STOP_MARKET):
    name = flag_of(x.exchange_id, x.symbol, type_)
    return {name: True} if name else {}


def cancels(x):
    return [request[1:] for request in x.asked() if request[0] == "cancel"]


class Story:
    """What happens to a stop, told word by word in the order it happens."""

    def __init__(self, x, stop=STOP):
        self.x, self.stop, self.words = x, stop, []
        self.sent = x.fire(stop)
        self.fires_aloud = x.speech.streamed and not x.speech.same_id
        self._fired = x.says(stop)
        if self.fires_aloud:
            self._note(stop)
        self._note(self.sent)

    def _note(self, oid):
        x = self.x
        self.words.append(SimpleNamespace(
            oid=oid, said=x.says(oid), then=copy.deepcopy((x.orders, x.waiting, x.sent_by))))

    def fill(self, qty, price):
        self.x.fill_unseen(self.sent, qty, price)
        self._note(self.sent)

    def cancel(self):
        self.x.orders[self.sent]["status"] = "canceled"
        self._note(self.sent)

    def finish(self):
        self.x.finish(self.stop)
        if self.fires_aloud and self.x.says(self.stop) != self._fired:
            self._note(self.stop)
        return self

    def tell(self, *words):
        """Deliver all of the words, or these."""
        for word in words or self.words:
            self.x.tell(word.oid, word.said)

    async def happen(self, s, *words):
        """The same, one by one. If the exchange is asked meanwhile, it knows of no
        more than it has told."""
        told = -1
        for word in words or self.words:
            told = max(told, self.words.index(word))
            x = self.x
            x.orders, x.waiting, x.sent_by = copy.deepcopy(self.words[told].then)
            self.tell(word)
            await s.quiet()


def fires_and_is_filled(x, stop=STOP):
    story = Story(x, stop)
    story.fill(0.4, 95.0)
    story.fill(0.6, 94.0)
    return story.finish()


def fires_and_is_cancelled(x):
    """A stop-limit, whose limit order somebody cancels when a part is filled."""
    story = Story(x)
    story.fill(0.4, 94.0)
    story.cancel()
    return story.finish()


def fires_for_nothing(x):
    story = Story(x)
    story.cancel()
    return story.finish()


def is_filled(s, x, order, *, triggered=True, qty=1.0, cost=94.4, ends=("FILLED",)):
    """The strategy has heard of these fills, once, and of one end, all under the
    id of the order and in the right order."""
    news = s.news()
    names = [name for _, name, *_ in news]
    fills = [fill for _, _, *fill in news if fill]
    assert {oid for oid, *_ in news} == {order}, news
    in_order = ["ACCEPTED", "TRIGGERED", "PARTIALLY_FILLED", names[-1]]
    assert names == [name for name in in_order if name in names] and names[-1] in ends, news
    assert "TRIGGERED" in names or not triggered, news
    assert sum(part for part, _ in fills) == pytest.approx(qty), news
    assert sum(part * price for part, price in fills) == pytest.approx(cost), news
    assert s.position(x.symbol) == pytest.approx(1.0 - qty) and s.closed == [order]


# ── a stop that fires ────────────────────────────────────────────────


@pytest.mark.parametrize("symbol", [SPOT, SWAP])
@pytest.mark.parametrize("type_", [STOP_MARKET, "trailing_stop_market"])
def test_a_stop_that_waits_is_accepted_once(symbol, type_):
    async def script(s, x):
        stop = await s.send(ORDERS[type_])
        x.tell("100")
        await s.later(10)
        assert s.closed == []
        heard = s.news(), s.problems()
        if heard != ([(stop, "ACCEPTED")], []):
            wrong[x.exchange_id] = heard

    wrong = {}
    for exchange_id in exchanges_with(symbol):
        play(script, exchange_id, symbol)
    assert not wrong, f"{len(wrong)} exchanges (events, errors): {wrong}"


@pytest.mark.parametrize("symbol", [SPOT, SWAP])
@pytest.mark.parametrize("type_", [STOP_MARKET, "trailing_stop_market"])
def test_a_stop_is_accepted_by_the_answer_to_its_placement(symbol, type_):
    """Some exchanges send no other word of it until it fires. Where it stays the
    same order the answer says only that the request has come."""
    async def script(s, x):
        await s.buy(1.0, symbol=symbol)
        x.fill("100", 1.0, 99.0)
        await s.later(10)
        s.news()
        stop = await s.send(ORDERS[type_])
        by_the_answer = s.news()
        x.tell(STOP)
        await s.later(10)
        s.closed.clear()
        heard = by_the_answer, s.news()
        accepted = [(stop, "ACCEPTED")]
        apart = flag(x, type_) and not x.speech.same_id
        if heard != ((accepted, []) if apart else ([], accepted)):
            wrong[x.exchange_id] = heard

    wrong = {}
    for exchange_id in exchanges_with(symbol):
        x = ConditionalExchange(exchange_id, symbol)
        x.symbol = symbol
        if flag(x) or exchange_id in TOGETHER:
            play(script, exchange_id, symbol, has={"fetchOrder": False})
    assert not wrong, f"{len(wrong)} exchanges (by the answer, later): {wrong}"


@on("okx", "htx", "weex")
@pytest.mark.parametrize("status, end", [("rejected", "REJECTED"), ("canceled", "CANCELED")])
def test_a_stop_may_be_over_by_the_answer_to_its_placement(exchange_id, status, end):
    async def script(s, x):
        await s.buy(1.0, symbol=SWAP)
        x.fill("100", 1.0, 99.0)
        await s.later(10)
        s.news()
        s.closed.clear()
        bare = x._bare
        x._bare = lambda oid: {**bare(oid), "status": status}
        stop = await s.send(ORDERS[STOP_MARKET])
        assert s.news() == [(stop, end)] and s.closed == [stop]

    play(script, exchange_id)


@on("kraken", "deribit", "bitfinex")
def test_a_word_that_ccxt_does_not_know_is_not_the_end_of_a_stop(exchange_id):
    """ccxt passes such a word on as it is."""
    async def script(s, x):
        await s.buy(1.0, symbol=x.symbol)
        x.fill("100", 1.0, 99.0)
        await s.later(10)
        s.news()
        s.closed.clear()
        stop = await s.send(ORDERS[STOP_MARKET])
        x.tell(STOP, {**x.says(STOP), "status": "being placed"})
        await s.quiet()
        assert s.news() == [(stop, "ACCEPTED")] and s.closed == []
        x.tell(STOP, {**x.says(STOP), "status": "closed", "filled": 1.0, "average": 94.4})
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


@pytest.mark.parametrize("exchange_id, symbol", [
    *((name, SWAP) for name in ("binance", "binanceusdm", "binancecoinm", "okx", "okxus", "myokx",
                                "okcoin", "gate", "gateeu", "htx", "bitget", "blofin", "weex",
                                "bybit")),
    *((name, SPOT) for name in ("okx", "gate", "bybit", "kucoin"))])
def test_a_stop_that_fires_is_filled_under_its_own_id(exchange_id, symbol):
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        await story.happen(s, *(word for word in story.words for _ in range(2)))
        news = s.news()
        if x.speech.same_id and (stop, "TRIGGERED") not in news:
            # ccxt says that it is open, before and after.
            news.insert(0, (stop, "TRIGGERED"))
        assert news == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0),
                        (stop, "FILLED", 0.6, 94.0)]
        assert s.position(symbol) == 0 and s.closed == [stop]
        await s.act(lambda st: st.close_position())  # sends nothing, `play` counts the orders
        assert x.asked("cancel", "edit") == []

    play(script, exchange_id, symbol)


@on("binance", "okx", "okcoin", "gate", "blofin")
@pytest.mark.parametrize("type_", ORDERS)
def test_every_kind_of_conditional_order_is_followed(exchange_id, type_):
    async def script(s, x):
        order = await long_with(s, x, ORDERS[type_])
        await fires_and_is_filled(x).happen(s)
        is_filled(s, x, order)

    play(script, exchange_id)


@on("binance", "okx", "gate", "bitget", "blofin", "weex")
def test_a_stop_may_fire_before_its_placement_is_answered(exchange_id):
    async def script(s, x):
        await long_with(s, x, lambda st: st.limit_sell(120.0, 0.5))
        x.hold = {"create"}
        stop = await s.send(ORDERS[STOP_MARKET])
        await fires_and_is_filled(x, "102").happen(s)
        x.hold = set()
        x.release("create")
        await s.later(10)
        is_filled(s, x, stop)

    play(script, exchange_id)


async def answer_the_questions(s, x):
    x.hold = set()
    while x.held("fetch"):
        x.release("fetch")
        await s.quiet()


# What the exchange answers when it is asked. "as told": no more than what it has
# told; "late": the same, but every answer comes last; "ahead": all of the story has
# happened by then.
def in_any_order(exchange_id, count, tell, check, answers, *symbol, speech=None):
    """Tell the `count` words of a story in every order there is."""
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        story = tell(x)
        assert len(story.words) == count
        words = [story.words[i] for i in order]
        x.hold = {"fetch"} if answers == "late" else set()
        if answers == "ahead":
            for word in words:
                story.tell(word)
                await s.quiet()
        else:
            await story.happen(s, *words)
        await answer_the_questions(s, x)
        await s.later(10)
        # TRIGGERED is no news once a fill or the end has been heard.
        news = [word for word in words if word.said["filled"] or word.said["status"] == "canceled"]
        check(s, x, stop, triggered=story.fires_aloud and (
            words.index(story.words[0]) <= words.index(news[0])))
        assert x.asked("cancel", "edit") == []

    wrong = []
    for order in permutations(range(count)):
        try:
            play(script, exchange_id, *symbol, speech=speech)
        except AssertionError as e:
            wrong.append((order, str(e).split("\n")[0]))
    assert not wrong, f"{len(wrong)} orders of the words, the first is {wrong[0]}"


@pytest.mark.parametrize("exchange_id, count, answers", [
    *((*exchange, answers) for exchange in (("binance", 5), ("okx", 4), ("gate", 4), ("htx", 3))
      for answers in ("as told", "late", "ahead")),
    # These are not asked, or have nothing to answer.
    ("bitget", 5, "as told"), ("blofin", 4, "as told"), ("weex", 4, "as told"),
    ("bybit", 3, "as told")])
def test_a_fill_counts_once_in_whatever_order_it_is_told(exchange_id, count, answers):
    in_any_order(exchange_id, count, fires_and_is_filled, is_filled, answers)


@pytest.mark.parametrize("answers", ["as told", "late", "ahead"])
@pytest.mark.parametrize("tell, qty, cost, end", [
    (fires_and_is_filled, 1.0, 94.4, "FILLED"), (fires_and_is_cancelled, 0.4, 37.6, "CANCELED")])
@kucoin_spot
def test_a_stop_of_kucoin_is_followed_whatever_id_its_order_has(speech, tell, qty, cost, end,
                                                                answers):
    def check(s, x, stop, triggered):
        is_filled(s, x, stop, triggered=triggered, qty=qty, cost=cost, ends=(end,))

    in_any_order("kucoin", 3 if speech["same_id"] else 4, tell, check, answers, SPOT,
                 speech=speech)


@pytest.mark.parametrize("symbol", [SPOT, SWAP])
@pytest.mark.parametrize("speech", [
    {"same_id": True}, {"same_id": False, "same_name": True}], ids=str)
def test_a_stop_of_a_unified_account_of_kucoin_is_followed(speech, symbol):
    async def script(s, x):
        async def unified():
            return True
        x.is_uta_enabled = unified
        x._place_of = lambda sym, kind, params: None  # its stops are among the other orders
        x.tell = x.push = lambda oid, said=None: x._send_orders(
            [said or x.says(oid)], trigger=False)
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await fires_and_is_filled(x).happen(s)
        await s.later(30)
        is_filled(s, x, stop, triggered=False)

    play(script, "kucoin", symbol, speech=speech)


@pytest.mark.parametrize("answers", ["as told", "late", "ahead"])
def test_a_stop_limit_cancelled_after_the_trigger_ends_once(answers):
    def check(s, x, stop, triggered):
        # ccxt says of a stop that is over "closed", and what is filled.
        is_filled(s, x, stop, triggered=triggered, qty=0.4, cost=37.6, ends=("CANCELED", "FILLED"))

    in_any_order("binance", 5, fires_and_is_cancelled, check, answers)


@pytest.mark.parametrize("answers", ["as told", "late", "ahead"])
def test_a_stop_limit_that_fires_for_nothing_ends_once(answers):
    def check(s, x, stop, triggered):
        is_filled(s, x, stop, triggered=triggered, qty=0, cost=0, ends=("CANCELED",))

    in_any_order("binance", 4, fires_for_nothing, check, answers)


@on("binance", "okx", "gate", "bitget", "blofin", "weex", "bybit")
def test_what_the_strategy_hears_of_a_stop_limit_cancelled_after_the_trigger(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await fires_and_is_cancelled(x).happen(s)
        assert [e for e in s.news() if e[1] != "TRIGGERED"] == [
            (stop, "PARTIALLY_FILLED", 0.4, 94.0), (stop, "CANCELED")]
        assert s.position(SWAP) == 0.6 and s.closed == [stop]

    play(script, exchange_id)


def test_the_last_word_of_the_stop_alone_says_that_it_has_fired():
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        story.tell(story.words[-1])
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        story.tell(*story.words[1:-1])
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, "bitget")


@on("binance", "gate")
def test_the_stop_itself_ends_nothing_once_its_order_is_there(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        story = Story(x)
        story.fill(0.4, 95.0)
        await story.happen(s)
        x.tell(STOP, {**x.says(STOP), "status": "canceled"})
        await s.quiet()
        assert s.closed == []
        x.fill(SENT, 0.6, 94.0)
        await s.quiet()
        is_filled(s, x, stop)

    play(script, exchange_id)


@pytest.mark.parametrize("exchange_id, end", [
    ("binance", "REJECTED"), ("weex", "REJECTED"), ("okx", "CANCELED"), ("gate", "CANCELED"),
    ("blofin", "CANCELED"), ("bitget", None)])
@pytest.mark.parametrize("type_", [STOP_MARKET, "trailing_stop_market"])
def test_a_stop_that_the_exchange_refuses_when_it_fires_is_over(exchange_id, end, type_):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS[type_])
        x.refuse(STOP)
        x.tell(STOP)
        await s.quiet()
        [heard] = s.news()
        assert heard in ([(stop, end)] if end else [(stop, "REJECTED"), (stop, "CANCELED")])
        assert s.position(SWAP) == 1.0 and s.closed == [stop]

    play(script, exchange_id)


# ── whose order it is ────────────────────────────────────────────────


def book_alike(x, **fields):
    """Somebody else sends what the stop would send."""
    return x.book(x.symbol, **{"type_": "market", "side": "sell", "price": None, **fields})


async def is_filled_for_nobody(s, x, oid, qty=1.0):
    """The strategy hears of the order, and that it is not one of its own."""
    before = s.position(x.symbol)
    x.fill(oid, qty, 95.0)
    await s.quiet()
    assert s.news() == [(0, "FILLED", qty, 95.0)]
    assert s.position(x.symbol) == before and s.closed == []


@pytest.mark.parametrize("exchange_id, has", [
    *((name, {}) for name in ("binance", "okx", "gate", "htx", "bitget", "blofin", "weex")),
    ("gate", {"fetchOrder": False})])
def test_an_order_of_somebody_else_is_theirs_while_the_stop_waits(exchange_id, has):
    async def script(s, x):
        stop = await long_with(s, x)
        other = book_alike(x)
        x.tell(other)
        await s.quiet()
        if can_be_asked(exchange_id, SWAP, STOP_MARKET) and not has:
            assert x.asked() in ([("fetch", STOP, flag(x))], [])
            if exchange_id == "htx":  # nothing else would correct an answer that is too old
                assert s.news() == []
                await s.later(5)
                assert x.asked() == [("fetch", STOP, flag(x))]
        else:
            await s.later(5)
            assert x.asked() == []
        assert s.news() == [(0, "ACCEPTED")]
        await is_filled_for_nobody(s, x, other)
        await fires_and_is_filled(x).happen(s)
        is_filled(s, x, stop)

    play(script, exchange_id, has=has)


@on("binance", "okx", "gate", "htx", "bitget", "blofin", "weex")
def test_an_order_of_somebody_else_is_theirs_after_the_stop_has_fired(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        await Story(x).happen(s)
        assert s.news() == [(stop, "TRIGGERED")]
        other = book_alike(x)
        x.tell(other)
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")]
        await is_filled_for_nobody(s, x, other)
        x.fill(SENT, 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


@kucoin_spot
@pytest.mark.parametrize("fired", [False, True])
def test_an_order_of_somebody_else_is_not_that_of_a_stop_of_kucoin(speech, fired):
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x) if fired else None
        if fired:
            await story.happen(s, *story.words[:-2])
            assert s.news() == [(stop, "TRIGGERED")]
        other = book_alike(x, clientOrderId="somebody's")
        x.tell(other)
        await s.later(0.1 if fired else 6)
        assert s.news() == [(0, "ACCEPTED")]
        await is_filled_for_nobody(s, x, other)
        story = story or fires_and_is_filled(x)
        await story.happen(s, *story.words[-2 if fired else 0:])
        is_filled(s, x, stop, triggered=not fired)

    play(script, "kucoin", SPOT, speech=speech)


LIMIT_AT_94 = {"type_": "limit", "price": 94.0}


@on("binance", "gate", "htx", "blofin")
@pytest.mark.parametrize("order, other", [
    (STOP_MARKET, {"side": "buy"}), (STOP_MARKET, {"qty": 2.0}), (STOP_MARKET, LIMIT_AT_94),
    ("take_profit_market", LIMIT_AT_94), ("trailing_stop_market", LIMIT_AT_94),
    ("stop_limit", {}), ("stop_limit", {**LIMIT_AT_94, "price": 93.0}),
    ("take_profit_limit", LIMIT_AT_94)], ids=str)
def test_an_order_that_the_stop_would_not_send_does_not_wait(exchange_id, order, other):
    async def script(s, x):
        await long_with(s, x, ORDERS[order])
        x.tell(book_alike(x, **other))
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")]
        await is_filled_for_nobody(s, x, SENT, other.get("qty", 1.0))
        assert x.asked() == []

    play(script, exchange_id)


@on("binance", "gate", "htx", "blofin")
def test_an_order_of_the_strategy_is_not_taken_for_that_of_the_stop(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        x.hold = {"create"}
        own = await s.send(lambda st: st.limit_sell(95.0, 1.0))
        x.tell(SENT)
        x.fill(SENT, 0.4, 95.0)
        await s.quiet()
        x.hold = set()
        x.release("create")
        await s.quiet()
        assert s.news() == [(own, "ACCEPTED"), (own, "PARTIALLY_FILLED", 0.4, 95.0)]
        assert s.position(SWAP) == 0.6
        x.asked()
        await s.act(lambda st: st.cancel_order(stop))
        assert cancels(x) == [(STOP, flag(x))]
        assert s.news() == [(stop, "CANCELED")]

    play(script, exchange_id)


def test_no_update_is_lost_when_the_question_fails():
    async def script(s, x):
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        x.fail_fetch = {STOP}
        story.tell(*story.words[1:])
        await s.later(1)
        story.tell(story.words[0])
        await s.later(10)
        assert {text for _, text in s.problems()} <= {f"RuntimeError: fetch of {STOP} failed"}
        is_filled(s, x, stop)

    play(script, "gate")


@on("binance", "okx", "gate", "htx", "bitget", "blofin", "weex")
def test_every_update_of_an_order_that_waits_is_heard(exchange_id):
    async def script(s, x):
        await long_with(s, x)
        x.hold = {"fetch"}
        other = book_alike(x)
        x.tell(other)
        x.fill(other, 0.4, 95.0)
        x.fill(other, 0.6, 94.0)
        await s.quiet()
        await answer_the_questions(s, x)
        await s.later(10)
        assert s.news() == [(0, "ACCEPTED"), (0, "PARTIALLY_FILLED", 0.4, 95.0),
                            (0, "FILLED", 0.6, 94.0)]
        assert s.position(SWAP) == 1.0 and s.closed == []

    play(script, exchange_id)


@on("gate", "blofin")
def test_the_broker_can_be_stopped_while_an_order_waits(exchange_id):
    async def script(s, x):
        await long_with(s, x)
        x.hold = {"fetch"}
        x.tell(book_alike(x))
        await s.quiet()
        await s.end("stop")  # looks at what is left
        s.news()

    play(script, exchange_id)


@pytest.mark.parametrize("exchange_id, symbol, has", [
    *((name, SWAP, {}) for name in ("binance", "okx", "gate", "bitget", "weex")),
    *(("gate", symbol, {"fetchOrder": False}) for symbol in (SPOT, SWAP))])
def test_two_stops_alike_are_told_apart_by_what_the_exchange_says(exchange_id, symbol, has):
    async def script(s, x):
        first, second = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        stories = Story(x, "101"), Story(x, "102")
        for story, price in zip(stories, (95.0, 94.0)):
            story.fill(1.0, price)
        for step in (1, 2, 0):
            for story in reversed(stories):
                story.tell(story.words[step])
                await s.quiet()
        await s.later(10)
        news = s.news()
        assert [e for e in news if e[1] == "FILLED"] in (
            [(second, "FILLED", 1.0, 94.0), (first, "FILLED", 1.0, 95.0)],
            [(first, "FILLED", 1.0, 95.0), (second, "FILLED", 1.0, 94.0)])
        assert {oid for oid, *_ in news} == {first, second}
        assert s.position(symbol) == 0 and sorted(s.closed) == [first, second]

    play(script, exchange_id, symbol, has=has)


@on("blofin", "htx")
def test_of_two_stops_alike_the_one_that_has_fired_is_filled(exchange_id):
    async def script(s, x):
        first, second = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        story = Story(x, "102")
        story.fill(1.0, 95.0)
        await story.happen(s)
        assert s.news() == [(second, "TRIGGERED"), (second, "FILLED", 1.0, 95.0)]
        assert s.position(SWAP) == 1.0 and s.closed == [second]
        x.asked()
        await s.act(lambda st: st.cancel_order(first))
        assert cancels(x) == [("101", flag(x))]
        assert s.news() == [(first, "CANCELED")]

    play(script, exchange_id)


def knows(x):
    return copy.deepcopy((x.orders, x.waiting, x.sent_by))


@pytest.mark.parametrize("exchange_id", ["htx", "xt"])
@pytest.mark.parametrize("stops", [1, 2])
def test_an_answer_may_be_older_than_what_the_stream_has_told(exchange_id, stops):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, streamed=False)
        ids = await long_with(s, x, *[ORDERS[STOP_MARKET]] * stops, qty=float(stops))
        last = ids if stops == 1 else ids[-1]
        before = knows(x)
        story = Story(x, str(100 + stops))
        story.fill(1.0, 94.4)
        story.finish()
        after = knows(x)
        x.orders, x.waiting, x.sent_by = before
        story.tell()
        await s.later(3)
        assert s.news() == [] and s.position(SWAP) == stops
        x.orders, x.waiting, x.sent_by = after
        await s.later(3)
        assert s.news() == [(last, "TRIGGERED"), (last, "FILLED", 1.0, 94.4)]
        assert s.position(SWAP) == stops - 1 and s.closed == [last]
        assert x.asked() == [("fetch", str(101 + i), flag(x)) for i in range(stops)] * 2

    play(script, exchange_id)


@on("htx", "xt")
def test_an_answer_that_a_stop_has_fired_is_the_last(exchange_id):
    """There is another like it, which waits."""
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, streamed=False)
        _, second = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        story = Story(x, "102")
        story.fill(1.0, 94.4)
        story.finish().tell()
        await s.quiet()
        assert s.news() == [(second, "TRIGGERED"), (second, "FILLED", 1.0, 94.4)]
        await s.later(20)
        assert x.asked() == [("fetch", "101", flag(x)), ("fetch", "102", flag(x))]

    play(script, exchange_id)


@on("htx", "xt")
def test_an_order_waits_for_so_many_questions_and_no_longer(exchange_id):
    async def script(s, x):
        await long_with(s, x)
        x.fail_fetch = {STOP}
        other = book_alike(x)
        x.fill(other, 1.0, 95.0)
        await s.later(29)
        assert s.news() == []
        await s.later(2)
        assert s.news() == [(0, "FILLED", 1.0, 95.0)] and s.position(SWAP) == 1.0
        assert x.asked() == [("fetch", STOP, flag(x))] * 6
        s.problems()

    play(script, exchange_id)


@on("htx", "xt")
def test_an_order_does_not_wait_for_a_stop_that_is_over(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        x.fail_fetch = {STOP}
        other = book_alike(x)
        x.fill(other, 1.0, 95.0)
        await s.later(1)
        await s.act(lambda st: st.cancel_order(stop))
        assert s.news() == [(stop, "CANCELED")]
        await s.later(5)
        assert s.news() == [(0, "FILLED", 1.0, 95.0)] and s.position(SWAP) == 1.0
        s.problems()
        s.closed.clear()

    play(script, exchange_id)


@on("blofin", "htx")
def test_the_broker_does_not_guess_which_of_two_stops_alike_is_filled(exchange_id):
    async def script(s, x):
        stops = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        stories = Story(x, "101"), Story(x, "102")
        for step in (0, 1):
            for story in stories:
                story.tell(*story.words[step:step + 1])
            await s.quiet()
        for sent in ("103", "104"):
            x.fill(sent, 1.0, 95.0)
        await s.later(10)
        news = s.news()
        assert {e for e in news if e[0]} == {(stop, "TRIGGERED") for stop in stops}
        assert [e for e in news if e[1] == "FILLED"] == [(0, "FILLED", 1.0, 95.0)] * 2
        problems = "; ".join(text for _, text in s.problems())
        assert all(oid in problems for oid in ("101", "102", "103", "104")), problems
        assert s.closed == []

    play(script, exchange_id)


@pytest.mark.parametrize("order", [(1, 2, 0), (0, 1, 2)])
def test_the_broker_does_not_guess_which_of_two_orders_alike_the_stop_has_sent(order):
    async def script(s, x):
        stop = await long_with(s, x)
        other = book_alike(x)
        x.tell(other)
        story = Story(x)
        story.fill(1.0, 95.0)
        await story.happen(s, *(story.words[i] for i in order))
        await s.later(10)
        news = s.news()
        assert [e for e in news if e[0]] == [(stop, "TRIGGERED")]
        assert [e for e in news if e[1] == "FILLED"] == [(0, "FILLED", 1.0, 95.0)]
        problems = "; ".join(text for _, text in s.problems())
        assert all(oid in problems for oid in (STOP, other, story.sent)), problems

    play(script, "blofin")


@pytest.mark.parametrize("exchange_id, symbol, speech", [
    ("blofin", SWAP, {}), ("htx", SWAP, {}), ("bitget", SWAP, {}), ("weex", SWAP, {}),
    *(("kucoin", SPOT, {"same_id": False, "same_name": named}) for named in (True, False))],
    ids=str)
@pytest.mark.parametrize("order, other", [
    (STOP_MARKET, LIMIT_AT_94), ("stop_limit", {}),
    ("stop_limit", {**LIMIT_AT_94, "price": 93.0})], ids=str)
@pytest.mark.parametrize("told_first", ["the other", "the stop"])
def test_an_order_of_another_kind_or_price_is_not_that_of_the_stop(
        exchange_id, symbol, speech, order, other, told_first):
    """The other one is there when the stop fires, and the stop is cancelled then."""
    async def script(s, x):
        stop = await long_with(s, x, ORDERS[order])
        story = Story(x)
        other_id = book_alike(x, **other)
        told = [lambda: x.tell(other_id), lambda: story.tell(story.words[0])]
        for tell in told if told_first == "the other" else reversed(told):
            tell()
            await s.quiet()
        story.tell(story.words[-1])
        await s.later(10)
        assert sorted(s.news()) == [(0, "ACCEPTED"), (stop, "TRIGGERED")]
        x.fill(story.sent, 0.4, 94.0)
        await s.quiet()
        assert s.news() == [(stop, "PARTIALLY_FILLED", 0.4, 94.0)]
        await is_filled_for_nobody(s, x, other_id)
        x.asked()
        await s.act(lambda st: st.cancel_order(stop))
        assert cancels(x) == [(story.sent, {})]
        assert s.news() == [(stop, "CANCELED")] and s.position(symbol) == 0.6

    play(script, exchange_id, symbol, speech=speech)


@on("blofin", "htx")
@pytest.mark.parametrize("second", [
    ORDERS[STOP_MARKET], lambda s: s.stop_limit("sell", 95.0, 93.0, 1.0)])
def test_stops_of_another_kind_or_price_are_told_apart(exchange_id, second):
    async def script(s, x):
        stops = await long_with(s, x, ORDERS["stop_limit"], second, qty=2.0)
        stories = Story(x, "101"), Story(x, "102")
        for story, price in zip(stories, (94.0, 93.0)):
            story.fill(1.0, price)
        for step in range(max(len(story.words) for story in stories)):
            for story in reversed(stories):
                story.tell(*story.words[step:step + 1])
            await s.quiet()
        await s.later(10)
        news = s.news()
        assert sorted(e for e in news if e[1] != "TRIGGERED") == [
            (stops[0], "FILLED", 1.0, 94.0), (stops[1], "FILLED", 1.0, 93.0)]
        assert s.position(SWAP) == 0 and sorted(s.closed) == stops

    play(script, exchange_id)


class OldForm(placement.Listener):
    """on_order_update(ccxt symbol, status, filled, average price)"""

    def __init__(self, symbols):
        super().__init__(symbols)
        self.called = []

    def on_order_update(self, ccxt_sym, status, filled, avg_price):
        self.called.append((ccxt_sym, status, filled, avg_price))


@on("binance", "bitget")
def test_the_old_form_of_on_order_update_hears_the_words_of_ccxt(exchange_id):
    async def script(s, x):
        await s.buy(symbol=SWAP)
        x.fill("100", 1.0, 99.0)
        stop = await s.send(ORDERS[STOP_MARKET])
        await s.later(10)
        s.news(), s.closed.clear(), s.strategy.called.clear()
        story = fires_and_is_filled(x)
        await story.happen(s)
        said = [word.said for word in story.words]
        told = [(SWAP, o["status"], o["filled"] or 0.0, o["average"] or o["price"] or 0.0)
                for o in said]
        called = list(s.strategy.called)
        assert set(called) == set(told)
        rest = iter(called)
        assert all(call in rest for call in told), "nothing is left out, and in this order"
        assert s.news() == [(stop, "PARTIALLY_FILLED", 0.4, 95.0), (stop, "FILLED", 0.6, 94.0)]
        assert s.position(SWAP) == 0

    play(script, exchange_id, listener=OldForm)


# ── what the exchange says of the stop itself ────────────────────────


def tell_that_it_fired(x, stop=STOP):
    """The stop has fired, and nobody knows yet which order it has sent."""
    x.waiting[stop][1] = "fired"
    x.tell(stop)


def tell_that_a_stop_of_kucoin_fired(x):
    """The word is the same whether the stop keeps its id or not."""
    x.tell(STOP, {**x.orders[STOP], "status": "triggered", "info": {
        "orderId": STOP, "orderType": "stop", "stop": "loss", "type": "triggered"}})


@on("binance", "okx", "gate", "bitget", "blofin", "weex")
def test_a_stop_that_has_fired_is_heard_of_before_its_order(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        for _ in range(2):
            tell_that_it_fired(x)
            await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        x.fill(x.fire(STOP), 1.0, 94.4)
        await s.later(5)
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


@pytest.mark.parametrize("exchange_id, symbol, said", [
    *((name, SPOT, {"info": {"orderStatus": word}}) for name in ("bybit", "bybiteu", "bybitid")
      for word in ("Triggered", "New")),
    ("bybit", SWAP, {"info": {"orderStatus": "New"}}),
    ("kucoin", SWAP, {"status": "triggered"}), ("kucoinfutures", SWAP, {"status": "triggered"}),
    ("kucoin", SWAP, {"info": {"status": "TRIGGERED"}}),
    ("kucoin", SPOT, {"info": {"status": "open", "filledSize": "0"}})])
def test_a_stop_that_goes_on_as_the_same_order_is_cancelled_as_a_usual_one(
        exchange_id, symbol, said):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, same_id=True)
        stop = await long_with(s, x)
        x.fire(STOP)
        x.tell(STOP, {**x.orders[STOP], **said})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        await s.act(lambda st: st.cancel_order(stop))
        assert cancels(x) == [(STOP, {})]
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, exchange_id, symbol)


def test_a_new_stop_of_kucoin_has_not_fired():
    async def script(s, x):
        stop = await long_with(s, x)
        x.tell(STOP, {**x.orders[STOP], "info": {"status": "NEW"}})
        await s.quiet()
        assert s.news() == []
        await s.act(lambda st: st.cancel_order(stop))
        assert cancels(x) == [(STOP, {"trigger": True})]
        assert s.news() == [(stop, "CANCELED")]

    play(script, "kucoin", SPOT)


@pytest.mark.parametrize("qty, steps", [(1.0, None), (1.05, (0.1, 0.1))])
def test_the_last_word_of_the_stop_is_enough_if_it_has_the_fills(qty, steps):
    async def script(s, x):
        x.steps = {SWAP: steps} if steps else {}
        stop = await long_with(s, x, lambda st: st.stop_market("sell", 95.0, qty))
        story = fires_and_is_filled(x)
        story.tell(story.words[-1])
        await s.quiet()
        is_filled(s, x, stop)
        story.tell()  # late, and no news
        await s.quiet()

    play(script, "binance")


# Where an answer about a stop has what is filled of it.
@pytest.mark.parametrize("exchange_id, name", [
    ("binance", "aq"), ("binance", "actualQty"), ("bitget", "accBaseVolume"),
    ("bitget", "cumExecQty"), ("blofin", "filledSize"), ("deepcoin", "VT"),
    ("deepcoin", "accFillSz"), ("derive", "filled_amount"), ("htx", "trade_volume"),
    ("mexc", "dealVol"), ("modetrade", "totalExecutedQuantity"), ("poloniex", "filledQuantity"),
    ("weex", "cumFillSize"), ("weex", "executedQty"), ("woo", "executed"),
    ("woofipro", "total_executed_quantity"), ("xt", "eq")])
@pytest.mark.parametrize("says", ["1.0", "0", None])
def test_a_stop_is_filled_only_if_the_exchange_says_how_much(exchange_id, name, says):
    """ccxt takes any closed order for a filled one."""
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, streamed=True)
        stop = await long_with(s, x)
        sent = x.fire(STOP)
        x.tell(STOP, {**x.orders[STOP], "status": "closed", "filled": 1.0, "remaining": 0.0,
                      "average": 94.4, "info": {"id": STOP, "status": "done", name: says}})
        await s.quiet()
        if says != "1.0":
            assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
            x.fill(sent, 1.0, 94.4)
            await s.later(5)
        is_filled(s, x, stop, triggered=says == "1.0")

    play(script, exchange_id, SPOT if exchange_id == "poloniex" else SWAP)


@on(*(name for name in TOGETHER if name != "kucoinfutures"))
def test_a_stop_among_the_usual_orders_is_filled_under_its_own_id(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)

        async def says(**fields):
            x.tell(STOP, {**x.orders[STOP], "info": {"id": STOP, "status": "open"}, **fields})
            await s.quiet()

        x.fill_unseen(STOP, 0.4, 95.0)
        await says()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0)]
        x.fill_unseen(STOP, 0.6, 94.0)
        await says(status="open")
        assert s.news() == [(stop, "FILLED", 0.6, 94.0)]
        await says()
        assert s.position(SWAP) == 0 and s.closed == [stop] and x.asked() == []

    play(script, exchange_id)


@on("kraken", "bitmex")
def test_a_stop_among_the_usual_orders_may_end_with_a_part_filled(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        x.fill_unseen(STOP, 0.4, 95.0)
        x.tell(STOP, {**x.orders[STOP], "status": "closed", "info": {"status": "closed"}})
        await s.quiet()
        is_filled(s, x, stop, qty=0.4, cost=38.0)

    play(script, exchange_id)


def test_a_part_of_a_stop_is_filled_even_if_the_exchange_calls_the_fill_its_own_way():
    async def script(s, x):
        stop = await long_with(s, x)
        x.fill_unseen(STOP, 0.4, 95.0)
        x.tell(STOP, {**x.orders[STOP], "info": {"OrderSysID": STOP, "some": "0.4"}})
        await s.quiet()
        assert [e for e in s.news() if e[1] != "TRIGGERED"] == [
            (stop, "PARTIALLY_FILLED", 0.4, 95.0)]
        x.tell(STOP, {**x.orders[STOP], "status": "canceled"})
        await s.quiet()
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, "deepcoin")


@pytest.mark.parametrize("exchange_id, end", [
    ("bitget", "REJECTED"), ("okx", "CANCELED"), ("blofin", "CANCELED"), ("weex", "REJECTED")])
def test_a_stop_that_is_refused_after_it_has_fired_is_over(exchange_id, end):
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        x.refuse(STOP)
        x.tell(STOP)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, end)]
        assert s.position(SWAP) == 1.0 and s.closed == [stop]
        await s.later(60)
        assert s.problems() == [], "there is no order to look for"

    play(script, exchange_id)


@on("okx", "okxus", "myokx", "okcoin")
def test_the_order_a_stop_has_sent_tells_of_the_end_even_if_the_stop_has_failed(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await Story(x).happen(s)
        x.fill(SENT, 0.4, 94.0)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 94.0)]
        said = x.says(STOP)
        assert said["info"]["ordId"] == SENT
        x.tell(STOP, {**said, "status": "canceled", "filled": None, "remaining": None,
                      "info": {**said["info"], "state": "order_failed"}})
        await s.quiet()
        assert s.news() == [] and s.closed == []
        x.fill(SENT, 0.6, 94.0)
        await s.quiet()
        assert s.news() == [(stop, "FILLED", 0.6, 94.0)] and s.closed == [stop]

    play(script, exchange_id)


@on("okx", "okxus", "myokx", "okcoin")
def test_the_order_of_a_stop_limit_ends_under_the_id_of_the_stop(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await fires_and_is_cancelled(x).happen(s)
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 94.0),
                            (stop, "CANCELED")]
        assert s.closed == [stop]

    play(script, exchange_id)


@on("binance", "binanceusdm", "binancecoinm", "okx", "gate", "deepcoin")
@pytest.mark.parametrize("before", [0.0, 0.3])
@pytest.mark.parametrize("left", [0.4, 0.7, 1.5])
@pytest.mark.parametrize("last", ["stop", "order"])
def test_a_stop_limit_modified_after_the_trigger_is_filled_at_its_new_size(
        exchange_id, before, left, last):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)
        fired = Story(x)
        if before:
            fired.fill(before, 94.0)
        fired.tell()
        await s.quiet()
        s.news()
        await s.act(lambda st: st.modify_order(stop, 93.0, left))
        x.orders[SENT].update(amount=before + left, remaining=left)
        assert [e for e in s.news() if e[0]] == [] and s.problems() == []

        x.fill_unseen(SENT, left, 93.0)
        assert x.orders[SENT]["status"] == "closed"
        x.finish(STOP)
        words = {"order": (SENT, x.says(SENT)), "stop": (STOP, x.says(STOP))}
        assert words["stop"][1]["amount"] == 1.0
        for name in sorted(words, key=[last].__contains__):
            x.tell(*words[name])
            await s.quiet()
        [(order, end, qty, price)] = [e for e in s.news() if e[0]]
        assert (order, end) == (stop, "FILLED")
        assert (qty, price) == (pytest.approx(left), pytest.approx(93.0))
        assert s.position(x.symbol) == pytest.approx(3.0 - before - left) and s.closed == [stop]

    play(script, exchange_id)


@on("binance", "binanceusdm", "binancecoinm", "okx", "gate", "deepcoin")
@pytest.mark.parametrize("before", [0.0, 0.3])
@pytest.mark.parametrize("left, taken", [(0.4, True), (1.5, True), (0.4, False), (1.5, False)])
@pytest.mark.parametrize("last", ["stop", "order"])
def test_a_stop_limit_is_filled_before_the_answer_to_its_edit(
        exchange_id, before, left, taken, last):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)
        fired = Story(x)
        if before:
            fired.fill(before, 94.0)
        fired.tell()
        await s.quiet()
        s.news()
        x.hold = {"edit"}
        x.fail_edit = None if taken else OrderNotFound(SENT)
        await s.act(lambda st: st.modify_order(stop, 93.0, left))
        whole = before + left if taken else 1.0
        x.orders[SENT].update(amount=whole, remaining=whole - before)

        x.fill_unseen(SENT, whole - before, 93.0)
        assert x.orders[SENT]["status"] == "closed"
        x.finish(STOP)
        words = {"order": (SENT, x.says(SENT)), "stop": (STOP, x.says(STOP))}
        for name in sorted(words, key=[last].__contains__):
            x.tell(*words[name])
            await s.quiet()
        early = [e for e in s.news() if e[0]]
        assert [e[1] for e in early] in ([], ["FILLED"])
        x.release("edit")
        await s.quiet()
        [(order, end, qty, price)] = early + [e for e in s.news() if e[0]]
        assert (order, end) == (stop, "FILLED")
        assert (qty, price) == (pytest.approx(whole - before), pytest.approx(93.0))
        assert s.position(x.symbol) == pytest.approx(3.0 - whole) and s.closed == [stop]
        assert len(s.problems()) == (not taken)

    play(script, exchange_id)


@on("binance", "binanceusdm", "binancecoinm")
def test_a_stop_that_says_all_of_it_is_filled_is_believed_when_the_edit_has_failed(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)
        Story(x).tell()
        await s.quiet()
        s.news()
        x.hold, x.fail_edit = {"edit"}, OrderNotFound(SENT)
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.4))
        x.fill_unseen(SENT, 1.0, 94.0)
        x.finish(STOP)
        x.tell(STOP, x.says(STOP))
        await s.quiet()
        x.release("edit")
        await s.quiet()
        assert [e for e in s.news() if e[0]] == [
            (stop, "FILLED", pytest.approx(1.0), pytest.approx(94.0))]
        assert s.position(x.symbol) == pytest.approx(2.0) and s.closed == [stop]
        assert len(s.problems()) == 1  # the edit

    play(script, exchange_id)


@pytest.mark.parametrize("before", [0.0, 0.3])
def test_a_stop_limit_made_larger_after_the_trigger_is_not_over_at_its_first_size(before):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)
        fired = Story(x)
        if before:
            fired.fill(before, 94.0)
        fired.tell()
        await s.quiet()
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.5))
        x.orders[SENT].update(amount=before + 1.5, remaining=1.5)
        s.news()
        x.fill_unseen(SENT, 1.0 - before, 93.0)
        x.orders[SENT]["status"] = "canceled"
        x.finish(STOP)
        for oid in (STOP, SENT):
            x.tell(oid)
            await s.quiet()
        assert [e[:2] for e in s.news() if e[0]] == [(stop, "PARTIALLY_FILLED"), (stop, "CANCELED")]
        assert s.position(x.symbol) == pytest.approx(2.0) and s.closed == [stop]

    play(script, "binance")


def last_word(x, **fields):
    """The stop says what of its order is filled."""
    return {**x.says(STOP), "status": "closed", "average": 93.0,
            "info": {"aid": STOP, "ai": SENT, "X": "FINISHED", "aq": "1", "algoId": STOP}, **fields}


@pytest.mark.parametrize("sizes, whole", [((0.7, 0.4), 0.4), ((0.46,), 0.4), ((0.4, 2.0), 2.0)])
def test_a_stop_limit_has_the_size_of_its_last_edit_as_the_exchange_can_do_it(sizes, whole):
    async def script(s, x):
        x.steps = {SWAP: (0.1, 0.1)}
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)
        Story(x).tell()
        for size in sizes:
            await s.act(lambda st: st.modify_order(stop, 93.0, size))
        s.news()
        x.tell(STOP, last_word(x, filled=whole - 0.1, remaining=1.1 - whole))
        await s.quiet()
        assert [e[1] for e in s.news() if e[0]] == ["PARTIALLY_FILLED"] and s.closed == []
        x.tell(STOP, last_word(x, filled=whole, remaining=1.0 - whole))
        await s.quiet()
        assert [e[1] for e in s.news() if e[0]] == ["FILLED"] and s.closed == [stop]

    play(script, "binance")


def test_a_stop_limit_that_was_filled_in_part_has_the_size_of_its_edit_on_top_of_that():
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)
        fired = Story(x)
        fired.fill(0.3, 94.0)
        fired.tell()
        await s.quiet()
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.4))
        s.news()
        x.tell(STOP, last_word(x, filled=0.5, remaining=0.5))
        await s.quiet()
        assert [e[1] for e in s.news() if e[0]] == ["PARTIALLY_FILLED"] and s.closed == []
        x.tell(STOP, last_word(x, filled=0.7, remaining=0.3))
        await s.quiet()
        assert [e[1] for e in s.news() if e[0]] == ["FILLED"] and s.closed == [stop]

    play(script, "binance")


@pytest.mark.parametrize("status, end", [
    ("open", "PARTIALLY_FILLED"), ("canceled", "PARTIALLY_FILLED"), ("closed", "FILLED")])
def test_a_stop_ends_its_order_only_when_it_says_that_it_is_over(status, end):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        Story(x).tell()
        await s.quiet()
        s.news()
        x.tell(STOP, last_word(x, status=status, filled=1.0, remaining=0.0))
        await s.quiet()
        assert s.news() == [(stop, end, 1.0, 93.0)]
        assert s.closed == [stop] * (end == "FILLED")

    play(script, "binance")


@on("kraken", "bitmex", "krakenfutures")
def test_a_stop_filled_under_its_own_id_is_modified_as_any_order(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"], qty=3.0)

        async def says(**fields):
            x.tell(STOP, {**x.orders[STOP], "info": {"id": STOP, "status": "open"}, **fields})
            await s.quiet()

        x.fill_unseen(STOP, 0.3, 94.0)
        await says()
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.4))
        assert s.problems() == []
        x.orders[STOP].update(amount=0.7, remaining=0.4)
        s.news()
        x.fill_unseen(STOP, 0.4, 93.0)
        await says(status="open")
        assert s.news() == [(stop, "FILLED", pytest.approx(0.4), pytest.approx(93.0))]
        await says()
        assert s.news() == [] and s.closed == [stop]

    play(script, exchange_id)


def test_a_stop_that_fires_in_parts_has_fired():
    async def script(s, x):
        stop = await long_with(s, x)
        x.tell(STOP, {**x.says(STOP), "info": {
            "algoId": STOP, "ordId": SENT, "state": "partially_effective"}})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        x.fill(x.fire(STOP), 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, "okx")


def test_a_stop_limit_that_is_over_ends_as_its_order_does():
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        story = fires_and_is_cancelled(x)
        fired, new, partly, cancelled, over = story.words
        await story.happen(s, fired, new, partly, over)
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 94.0)]
        assert s.closed == []
        await story.happen(s, cancelled)
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]

    play(script, "binance")


def test_the_price_of_a_fill_is_that_of_the_order_the_stop_has_sent():
    """Asked about the stop, Binance says what is filled and not at what price."""
    async def script(s, x):
        def says(oid, streamed=True):
            said = ConditionalExchange.says(x, oid, streamed)
            if oid == STOP:
                said["info"]["actualQty"] = str(said["filled"])
            return said

        stop = await long_with(s, x)
        fires_and_is_filled(x)
        x.says = says
        x.drop_orders_stream()
        await s.later(10)
        s.problems()
        is_filled(s, x, stop)

    play(script, "binance")


def test_a_stop_found_after_its_placement_failed_is_not_over_when_it_has_fired():
    async def script(s, x):
        await s.buy(symbol=SPOT)
        x.fill("100", 1.0, 99.0)
        await s.quiet()
        s.news(), s.closed.clear()
        stop = await s.lose("the answer", ORDERS[STOP_MARKET])
        tell_that_it_fired(x)
        await s.quiet()
        assert s.news() == [(stop, "ACCEPTED"), (stop, "TRIGGERED")] and s.closed == []
        x.fill(x.fire(STOP), 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, "bitget", SPOT)


@pytest.mark.parametrize("listens", [True, False])
def test_a_stop_that_fires_in_spite_of_its_cancel_moves_the_position(listens):
    """OKX answers that it has taken the request."""
    async def script(s, x):
        stop = await long_with(s, x)
        x.empty_answers = [{**x.not_cancelled, "id": STOP}]
        await s.act(lambda st: st.cancel_order(stop))
        assert s.news() == [(stop, "CANCELED")] and s.closed == [stop]
        if not listens:
            x.drop_orders_stream()
            await s.quiet()
        story = fires_and_is_filled(x)
        if listens:
            story.tell()
        await s.later(10)
        s.problems()
        news = s.news()
        assert {name for _, name, *_ in news} == {"PARTIALLY_FILLED"}, "it was over"
        assert {oid for oid, *_ in news} == {stop} and s.position(SWAP) == pytest.approx(0)
        assert s.closed == [stop]

    play(script, "okx")


# ── which order the stop has sent ────────────────────────────────────


NAMES_THE_STOP = {"usual_info": lambda o, sender, state, streamed: {
    "orderId": o["id"], "algoOrderId": sender or "", "status": state}}


@on("woo", "woofipro", "modetrade")
def test_an_order_may_say_which_stop_has_sent_it(exchange_id):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, **NAMES_THE_STOP)
        stop = await long_with(s, x)
        story = fires_and_is_filled(x)
        story.tell(*story.words[1:4])
        await s.quiet()
        is_filled(s, x, stop)
        assert x.asked() == []

    play(script, exchange_id)


@on("woo", "woofipro", "modetrade")
def test_an_order_may_say_that_no_stop_has_sent_it(exchange_id):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, **NAMES_THE_STOP)
        await long_with(s, x)
        other = book_alike(x)
        x.sent_by[other] = "100"  # which is no stop
        x.tell(other)
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")]
        await is_filled_for_nobody(s, x, other)

    play(script, exchange_id)


@on("woo", "woofipro", "modetrade")
@pytest.mark.parametrize("status", ["open", "closed"])
def test_a_stop_may_be_filled_part_by_part(exchange_id, status):
    async def script(s, x):
        stop = await long_with(s, x)

        async def says(status, filled, average):
            x.tell(STOP, {**x.orders[STOP], "status": status, "filled": filled,
                          "remaining": 1.0 - filled, "average": average, "info": {
                              "algoOrderId": STOP, "isTriggered": True, "status": "",
                              "totalExecutedQuantity": str(filled)}})
            await s.quiet()

        await says("open", 0.0, None)
        assert s.news() == [(stop, "TRIGGERED")]
        await says(status, 0.4, 95.0)
        assert s.news() == [(stop, "PARTIALLY_FILLED", 0.4, 95.0)] and s.closed == []
        await says("closed", 1.0, 94.4)
        assert s.news() == [(stop, "FILLED", 0.6, 94.0)]
        assert s.position(SWAP) == pytest.approx(0) and s.closed == [stop]

    play(script, exchange_id)


@pytest.mark.parametrize("tell", [
    fires_and_is_filled, fires_and_is_cancelled, fires_for_nothing, None])
@pytest.mark.parametrize("cancelled", [False, True])
def test_the_stop_takes_over_an_order_that_was_taken_for_somebody_elses(tell, cancelled):
    """Nobody can be asked, and the word about the stop itself comes last."""
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        x.waiting[STOP][1] = "fired"
        unnamed = x.says(STOP)
        if tell is None:
            story = Story(x)
            story.fill(0.4, 95.0)
        else:
            story = tell(x)
        story.tell(*(word for word in story.words if word.oid == SENT))
        await s.later(6)
        heard = s.news()
        assert {oid for oid, *_ in heard} == {0} and s.position(SWAP) == 1.0
        if cancelled:
            x.tell(STOP, unnamed)
            await s.quiet()
            assert s.news() == [(stop, "TRIGGERED")]
            await s.act(lambda st: st.cancel_order(stop))
            assert cancels(x) == []
        x.tell(STOP, x.says(STOP))
        await s.quiet()
        if cancelled and tell is None:
            assert cancels(x) == [(SENT, {})]
            is_filled(s, x, stop, triggered=False, qty=0.4, cost=38.0, ends=("CANCELED",))
            return
        assert cancels(x) == [], "the order is over"
        if tell is None:
            assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0)]
            assert s.position(SWAP) == 0.6 and s.closed == []
            x.fill(SENT, 0.6, 94.0)
            await s.quiet()
            assert s.news() == [(stop, "FILLED", 0.6, 94.0)] and s.closed == [stop]
            assert s.broker._order_progress == {}
            return
        assert s.broker._order_progress == {}
        qty, cost, end = {fires_and_is_filled: (1.0, 94.4, "FILLED"), fires_for_nothing: (
            0, 0, "CANCELED"), fires_and_is_cancelled: (0.4, 37.6, "CANCELED")}[tell]
        is_filled(s, x, stop, triggered=not cancelled, qty=qty, cost=cost, ends=(end,))

    play(script, "gate", has={"fetchOrder": False})


def test_a_cancel_that_waited_for_the_order_of_the_stop_is_answered_before_the_broker_closes():
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        x.waiting[STOP][1] = "fired"
        unnamed = x.says(STOP)
        Story(x).fill(0.4, 95.0)
        x.tell(STOP, unnamed)
        await s.quiet()
        await s.act(lambda st: st.cancel_order(stop))
        x.hold = {"cancel"}
        x.tell(STOP, x.says(STOP))
        await s.quiet()
        closing = asyncio.create_task(s.broker.close())
        await s.quiet()
        assert cancels(x) == [(SENT, {})] and not closing.done()
        x.release("cancel")
        await closing
        assert s.news()[-1] == (stop, "CANCELED")

    play(script, "gate", has={"fetchOrder": False})


def test_the_word_about_the_stop_lets_the_updates_of_its_order_go():
    async def script(s, x):
        stop = await long_with(s, x)
        x.hold = {"fetch"}
        story = fires_and_is_filled(x)
        story.tell(*story.words[1:4])
        await s.quiet()
        assert s.news() == []
        story.tell(story.words[0])
        await s.quiet()
        is_filled(s, x, stop)
        await answer_the_questions(s, x)

    play(script, "gate")


def test_an_order_of_the_strategy_is_never_that_of_the_stop():
    async def script(s, x):
        stop = await long_with(s, x)
        own = await s.send(lambda st: st.limit_sell(120.0, 1.0))
        x.tell("102")
        await s.quiet()
        assert s.news() == [(own, "ACCEPTED")]
        x.waiting[STOP][1] = "fired"
        x.tell(STOP, {**x.says(STOP), "info": {
            "id": STOP, "trade_id": "102", "status": "finished"}})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        x.fill("102", 0.4, 120.0)
        await s.quiet()
        assert s.news() == [(own, "PARTIALLY_FILLED", 0.4, 120.0)]
        x.fill(x.fire(STOP), 1.0, 94.4)
        await s.later(5)
        assert s.news() == [(stop, "FILLED", 1.0, 94.4)] and s.closed == [stop]

    play(script, "gate")


@on("binance", "okx", "gate")
def test_the_exchange_is_asked_whose_order_it_is_if_it_can_say(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        other = book_alike(x)
        sent = x.fire(STOP)
        x.tell(other)
        await s.quiet()
        assert x.asked()[0] == ("fetch", STOP, flag(x))
        assert s.news() == [(0, "ACCEPTED")]
        await is_filled_for_nobody(s, x, other)
        x.fill(sent, 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


@on("blofin", "weex")
def test_an_order_that_waits_for_its_price_is_not_that_of_the_stop(exchange_id):
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        x.tell(book_alike(x, triggerPrice=95.0))
        await s.later(5)
        assert s.news() == [(stop, "TRIGGERED"), (0, "ACCEPTED")]
        x.fill(x.fire(STOP), 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


@pytest.mark.parametrize("tell, qty, cost, end", [
    (fires_and_is_filled, 1.0, 94.4, "FILLED"), (fires_for_nothing, 0, 0, "CANCELED")])
def test_the_order_of_a_stop_may_name_the_trigger_price(tell, qty, cost, end):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        story = tell(x)
        fired, _, *rest = story.words
        for word in (fired, *rest):
            x.tell(word.oid, {**word.said, "triggerPrice": 95.0})
            await s.quiet()
        is_filled(s, x, stop, qty=qty, cost=cost, ends=(end,))

    play(script, "blofin")


def test_the_last_that_was_said_of_an_order_counts():
    """It has waited for its price once, and does so no more."""
    async def script(s, x):
        stop = await long_with(s, x)
        story = Story(x)
        fired, sent = story.words
        x.tell(SENT, {**sent.said, "triggerPrice": 95.0})
        x.fill(SENT, 1.0, 94.4)
        await s.quiet()
        assert s.news() == []
        story.tell(fired)
        await s.later(5)
        is_filled(s, x, stop)

    play(script, "blofin")


def long_with_two(s, x):
    return long_with(s, x, ORDERS[STOP_MARKET], lambda st: st.stop_market("sell", 90.0, 0.5),
                     qty=1.5)


@pytest.mark.parametrize("fired_first", [True, False])
def test_an_order_that_only_another_stop_may_have_sent_is_in_nobodys_way(fired_first):
    async def script(s, x):
        first, _ = await long_with_two(s, x)
        story = Story(x, "101")
        story.fill(1.0, 95.0)
        other = book_alike(x, qty=0.5)
        if fired_first:
            x.tell(other)
            await story.happen(s)
            heard = s.news()
            await s.later(5)
        else:
            story.tell(*story.words[1:])
            await s.later(1)
            x.tell(other)
            await s.quiet()
            assert s.news() == []
            story.tell(story.words[0])
            await s.later(4)
            heard = s.news()
            await s.later(1)
        assert heard == [(first, "TRIGGERED"), (first, "FILLED", 1.0, 95.0)]
        assert s.news() == [(0, "ACCEPTED")]
        assert s.position(SWAP) == 0.5 and s.closed == [first]

    play(script, "blofin")


def test_the_broker_does_not_guess_which_of_two_stops_has_sent_the_order():
    async def script(s, x):
        stops = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        for stop in ("101", "102"):
            tell_that_it_fired(x, stop)
        sent = x.fire("101")
        x.fill(sent, 1.0, 95.0)
        await s.later(10)
        assert s.news() == [*((stop, "TRIGGERED") for stop in stops), (0, "FILLED", 1.0, 95.0)]
        [(_, problem)] = s.problems()
        assert all(oid in problem for oid in ("101", "102", sent)), problem
        assert s.closed == []

    play(script, "blofin")


@pytest.mark.parametrize("exchange_id, says", [
    ("blofin", {"symbol": None}), ("blofin", {"side": "SELL"}), ("gate", {"side": "SELL"}),
    ("gate", {"side": None}), ("gate", {"amount": None}),
    *((name, {"symbol": None}) for name in ("binance", "gate", "htx", "bitget", "weex"))], ids=str)
def test_the_order_of_a_stop_is_known_by_what_the_exchange_says_of_it(exchange_id, says):
    async def script(s, x):
        stop = await long_with(s, x)
        fired, *sent = fires_and_is_filled(x).words
        for word in (fired, *sent) if exchange_id == "blofin" else (*sent, fired):
            x.tell(word.oid, {**word.said, **(says if word.oid == SENT else {})})
            await s.quiet()
        is_filled(s, x, stop)

    play(script, exchange_id)


@pytest.mark.parametrize("exchange_id", ["gate", "blofin"])
@pytest.mark.parametrize("fired_first", [True, False])
def test_the_order_of_a_stop_has_the_size_the_exchange_can_do(exchange_id, fired_first):
    async def script(s, x):
        x.steps = {SWAP: (0.1, 0.1)}
        stop = await long_with(s, x, lambda st: st.stop_market("sell", 95.0, 1.05))
        story = fires_and_is_filled(x)
        assert story.words[1].said["amount"] == 1.0
        words = story.words if fired_first else [*story.words[1:], story.words[0]]
        await story.happen(s, *words)
        await s.later(5)
        is_filled(s, x, stop)

    play(script, exchange_id)


@pytest.mark.parametrize("order, says", [
    *((STOP_MARKET, says) for says in (
        {"type": None}, {"type": "limit", "price": 0.0}, {"type": "limit", "price": None},
        {"type": "optimal_20"}, {"type": None, "price": 94.4}, {"price": 94.4})),
    *(("stop_limit", says) for says in (
        {"type": None}, {"price": None}, {"price": 0.0}, {"type": "post_only"}))], ids=str)
def test_the_order_of_a_stop_need_not_name_its_kind_or_price(order, says):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS[order])
        for word in fires_and_is_filled(x).words:
            x.tell(word.oid, {**word.said, **(says if word.oid == SENT else {})})
            await s.quiet()
        is_filled(s, x, stop)

    play(script, "blofin")


def test_the_order_of_a_stop_limit_has_the_price_the_exchange_can_do():
    async def script(s, x):
        x.steps = {SWAP: (0.1, 0.1)}
        stop = await long_with(s, x, lambda st: st.stop_limit("sell", 95.0, 94.04, 1.0))
        story = fires_and_is_filled(x)
        assert story.words[1].said["price"] == 94.0
        await story.happen(s)
        is_filled(s, x, stop)

    play(script, "blofin")


@pytest.mark.parametrize("sent_at", [93.0, 94.0])
def test_the_order_of_a_stop_limit_has_the_price_it_was_modified_to(sent_at):
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await s.act(lambda st: st.modify_order(stop, 93.0, 1.0))
        assert x.orders[STOP]["price"] == 93.0
        x.orders[STOP]["price"] = sent_at
        s.news()
        await fires_and_is_filled(x).happen(s)
        if sent_at == 93.0:
            is_filled(s, x, stop)
            return
        assert {e for e in s.news() if e[0]} == {(stop, "TRIGGERED")} and s.closed == []
        await s.later(30)
        [(_, problem)] = s.problems()
        assert "was not found" in problem

    play(script, "blofin")


# Bitget tells which order the stop has sent by its name, WEEX when it tells of the
# stop, and KuCoin by its name or its id.
NAMED_LATER = pytest.mark.parametrize("exchange_id, symbol, speech", [
    ("bitget", SWAP, {}), ("weex", SWAP, {}),
    ("kucoin", SPOT, {"same_id": False, "same_name": True}), ("kucoin", SPOT, {})], ids=str)


async def takes_another_for_its_own(s, x):
    """The stop, which has fired, and an order like the one it has sent: the
    exchange has not told of that one yet."""
    stop = await long_with(s, x)
    if x.exchange_id == "kucoin":
        tell_that_a_stop_of_kucoin_fired(x)
        x.has["fetchOrder"] = False
    else:
        tell_that_it_fired(x)
    other = book_alike(x)
    x.tell(other)
    await s.later(5)
    assert s.news() == [(stop, "TRIGGERED")]
    return stop, other


async def sends_its_own(s, x):
    sent = x.fire(STOP)
    if x.exchange_id == "weex":
        x.tell(STOP)
    x.tell(sent)
    await s.quiet()
    return sent


@NAMED_LATER
def test_what_the_exchange_says_goes_before_what_the_broker_has_guessed(
        exchange_id, symbol, speech):
    async def script(s, x):
        stop, other = await takes_another_for_its_own(s, x)
        sent = await sends_its_own(s, x)
        assert s.news() == []
        x.fill(sent, 0.4, 95.0)
        await s.quiet()
        assert s.news() == [(stop, "PARTIALLY_FILLED", 0.4, 95.0)]
        await is_filled_for_nobody(s, x, other)
        x.asked()
        await s.act(lambda st: st.cancel_order(stop))
        assert cancels(x) == [(sent, {})]
        assert s.news() == [(stop, "CANCELED")] and s.position(symbol) == 0.6

    play(script, exchange_id, symbol, speech=speech)


@on("bitget", "weex")
def test_the_size_of_an_order_that_was_not_that_of_the_stop_is_forgotten(exchange_id):
    async def script(s, x):
        stop, other = await takes_another_for_its_own(s, x)
        await s.act(lambda st: st.modify_order(stop, 93.0, 0.4))
        assert x.orders[other]["amount"] == 0.4
        sent = await sends_its_own(s, x)
        s.news()
        x.fill_unseen(sent, 0.4, 93.0)
        x.orders[sent]["status"] = "canceled"
        x.tell(STOP, last_word(x, filled=0.4, remaining=0.6))
        x.tell(sent)
        await s.quiet()
        assert [e[1] for e in s.news() if e[0]] == ["PARTIALLY_FILLED", "CANCELED"]

    play(script, exchange_id)


@NAMED_LATER
@pytest.mark.parametrize("qty", [0.4, 1.0])
def test_a_fill_of_an_order_that_was_not_that_of_the_stop_is_a_problem(
        exchange_id, symbol, speech, qty):
    async def script(s, x):
        stop, other = await takes_another_for_its_own(s, x)
        x.fill(other, qty, 95.0)
        await s.quiet()
        end = "FILLED" if qty == 1.0 else "PARTIALLY_FILLED"
        assert s.news() == [(stop, end, qty, 95.0)]
        sent = await sends_its_own(s, x)
        x.tell(sent)
        await s.quiet()
        [(_, problem)] = s.problems()
        assert all(oid in problem for oid in (STOP, other, sent)), problem
        x.fill(sent, 1.0, 95.0)
        await s.quiet()
        assert s.news() == ([] if qty == 1.0 else [(stop, "FILLED", 0.6, 95.0)])
        assert s.position(symbol) == pytest.approx(0) and s.closed == [stop]

    play(script, exchange_id, symbol, speech=speech)


@NAMED_LATER
def test_a_cancel_of_an_order_that_was_not_that_of_the_stop_is_a_problem(
        exchange_id, symbol, speech):
    async def script(s, x):
        stop, other = await takes_another_for_its_own(s, x)
        await s.act(lambda st: st.cancel_order(stop))
        assert cancels(x) == [(other, {})] and s.news() == [(stop, "CANCELED")]
        sent = await sends_its_own(s, x)
        x.fill(sent, 1.0, 95.0)
        await s.quiet()
        [(_, problem)] = s.problems()
        assert all(oid in problem for oid in (STOP, other, sent)), problem
        assert s.position(symbol) == 0
        assert s.news() == [(stop, "PARTIALLY_FILLED", 1.0, 95.0)] and s.closed == [stop]

    play(script, exchange_id, symbol, speech=speech)


def test_the_exchange_may_confirm_what_the_broker_has_guessed():
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        sent = x.fire(STOP)
        x.tell(sent)
        await s.later(5)
        x.fill(sent, 0.4, 95.0)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED"), (stop, "PARTIALLY_FILLED", 0.4, 95.0)]
        x.tell(STOP)
        await s.quiet()
        x.fill(sent, 0.6, 95.0)
        await s.quiet()
        assert s.news() == [(stop, "FILLED", 0.6, 95.0)] and s.position(SWAP) == 0

    play(script, "weex")


def test_which_order_the_stop_has_sent_is_told_once():
    async def script(s, x):
        stop, _ = await takes_another_for_its_own(s, x)
        sent = await sends_its_own(s, x)
        said = x.says(STOP)
        x.fill(sent, 0.4, 95.0)
        await s.quiet()
        assert s.news() == [(stop, "PARTIALLY_FILLED", 0.4, 95.0)]
        for other in (book_alike(x), book_alike(x)):
            x.tell(STOP, {**said, "info": {
                field: other if value == sent else value for field, value in said["info"].items()}})
            await s.quiet()
        x.fill(sent, 0.6, 95.0)
        await s.quiet()
        assert s.news() == [(stop, "FILLED", 0.6, 95.0)] and s.position(SWAP) == 0

    play(script, "weex")


def test_an_order_whose_size_is_not_told_is_not_taken_for_that_of_the_stop():
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        x.fire(STOP)
        x.tell(SENT, {**x.says(SENT), "amount": None})
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        await s.later(5)
        assert s.news() == [(0, "ACCEPTED")]
        await s.later(30)
        [(_, problem)] = s.problems()
        assert "was not found" in problem

    play(script, "blofin")


@on("binance", "blofin")
def test_an_order_with_no_id_does_not_wait(exchange_id):
    async def script(s, x):
        await long_with(s, x)
        other = book_alike(x)
        x.tell(other, {**x.says(other), "id": None})
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")] and x.asked() == []

    play(script, exchange_id)


@on("gate", "blofin")
def test_an_order_on_another_symbol_does_not_wait(exchange_id):
    async def script(s, x):
        await long_with(s, x)
        x.tell(x.book(OTHER_SWAP, type_="market", side="sell", price=None))
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")] and x.asked() == []

    play(script, exchange_id, SWAP, OTHER_SWAP)


@pytest.mark.parametrize("exchange_id, symbol", [
    ("bybit", SPOT), ("bybit", SWAP), ("kucoin", SWAP), ("kucoinfutures", SWAP)])
def test_an_order_does_not_wait_where_a_stop_sends_none(exchange_id, symbol):
    async def script(s, x):
        await long_with(s, x)
        x.tell(book_alike(x))
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")] and x.asked() == []

    play(script, exchange_id, symbol)


@pytest.mark.parametrize("can_ask", [True, False])
def test_an_order_does_not_wait_for_a_stop_that_has_its_own(can_ask):
    async def script(s, x):
        await long_with(s, x)
        await Story(x).happen(s)
        s.news(), x.asked()
        x.tell(book_alike(x))
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")] and x.asked() == []

    play(script, "gate", has={"fetchOrder": can_ask})


def test_an_order_does_not_wait_for_a_stop_that_is_filled():
    """The exchange has yet to say that the stop is closed."""
    async def script(s, x):
        stop = await long_with(s, x)
        x.fill_unseen(STOP, 1.0, 94.4)
        x.tell(STOP, {**x.orders[STOP], "status": "open", "info": {"status": "open"}})
        await s.quiet()
        assert s.news()[-1] == (stop, "FILLED", 1.0, 94.4)
        x.tell(book_alike(x))
        await s.quiet()
        assert s.news() == [(0, "ACCEPTED")]

    play(script, "kraken", has={"fetchOrder": False})


def test_the_updates_that_wait_are_those_that_were_told():
    """ccxt writes every update of an order into the same dict."""
    async def script(s, x):
        await long_with(s, x)
        x.hold = {"fetch"}
        other = book_alike(x)
        said = x.says(other)
        for update in ({}, {"filled": 0.4, "remaining": 0.6, "average": 95.0},
                       {"filled": 1.0, "remaining": 0.0, "average": 94.4, "status": "closed"}):
            said.update(update)
            x.tell(other, said)
            await s.quiet()
        await answer_the_questions(s, x)
        assert s.news() == [(0, "ACCEPTED"), (0, "PARTIALLY_FILLED", 0.4, 95.0),
                            (0, "FILLED", 0.6, 94.0)]

    play(script, "gate")


def test_an_order_waits_for_all_of_the_stops_at_once():
    async def script(s, x):
        await long_with(s, x, *[ORDERS[STOP_MARKET]] * 3, qty=3.0)
        x.tell(book_alike(x))
        await s.later(5)
        assert s.news() == [(0, "ACCEPTED")]

    play(script, "blofin")


class OneName(lrvx.ccxt.CcxtBroker):
    def order_params(self, ccxt_sym, sig):
        return {"clientOid": "mine"}


def test_a_name_that_several_orders_have_names_none():
    async def script(s, x):
        stops = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 2, qty=2.0)
        story = Story(x, "101")
        story.fill(1.0, 95.0)
        story.tell(*story.words[1:])
        await s.later(5)
        news = s.news()
        assert [e for e in news if e[0]] == [] and s.closed == []
        assert news[-1] == (0, "FILLED", 1.0, 95.0)
        story.tell(story.words[0])
        await s.quiet()
        assert s.news() == [(stops[0], "TRIGGERED")]
        await s.later(30)
        [(_, problem)] = s.problems()
        assert "was not found" in problem

    play(script, "bitget", broker_class=OneName)


def test_an_order_with_the_name_of_a_stop_that_has_its_own_is_another():
    async def script(s, x):
        stop = await long_with(s, x)
        await Story(x).happen(s)
        assert s.news() == [(stop, "TRIGGERED")]
        x.hold = {"create"}
        own = await s.send(lambda st: st.limit_sell(120.0, 0.5))
        x.fill("103", 0.2, 120.0)
        await s.quiet()
        x.hold = set()
        x.release("create")
        await s.quiet()
        assert s.news() == [(own, "ACCEPTED"), (own, "PARTIALLY_FILLED", 0.2, 120.0)]

    play(script, "bitget", broker_class=OneName)


@on("blofin", "binance")
def test_an_order_that_the_stop_has_sent_is_looked_for_no_longer(exchange_id):
    """The order is open for long. Nothing is wrong with that."""
    async def script(s, x):
        stop = await long_with(s, x, ORDERS["stop_limit"])
        await Story(x).happen(s)
        assert s.news() == [(stop, "TRIGGERED")]
        await s.later(60)
        assert s.problems() == []

    play(script, exchange_id)


def test_a_broker_that_was_stopped_looks_for_no_order():
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        await s.end("stop")

    play(script, "blofin")


@on("kraken", "deribit", "hyperliquid")
def test_a_stop_among_the_usual_orders_may_send_another(exchange_id):
    async def script(s, x):
        x.speech = dataclasses.replace(x.speech, counts=True)
        stop = await long_with(s, x)
        sent = x.fire(STOP)
        x.tell(STOP)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")] and s.closed == []
        x.fill(sent, 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, exchange_id)


def test_the_order_of_a_stop_is_not_one_that_got_lost():
    async def script(s, x):
        await s.buy(symbol=SPOT)
        x.fill("100", 1.0, 99.0)
        stop = await s.send(ORDERS["stop_limit"])
        x.tell(STOP)
        story = Story(x)
        await story.happen(s)
        assert s.news()[-1] == (stop, "TRIGGERED")
        s.closed.clear()
        lost = await s.lose("the order", lambda st: st.limit_sell(94.0, 1.0))
        await s.later(30)
        assert s.news() == [(lost, "REJECTED")] and s.closed == [lost]
        s.closed.clear()
        x.fill(SENT, 1.0, 94.4)
        await s.quiet()
        is_filled(s, x, stop, triggered=False)

    play(script, "woo", SPOT)


def test_the_orders_that_stops_have_sent_are_not_kept_for_ever():
    async def script(s, x):
        stops = await long_with(s, x, *[ORDERS[STOP_MARKET]] * 4, qty=4.0)
        for i in range(4):
            await fires_and_is_filled(x, str(101 + i)).happen(s)
        assert [e[0] for e in s.news() if e[1] == "FILLED"] == stops
        assert len(s.broker._placed_by) == 2

    with mock.patch.object(lrvx.ccxt, "_FINISHED_ORDERS_KEPT", 2):
        play(script, "binance")


@on("gate", "blofin")
@pytest.mark.parametrize("how", ["stop", "close", "cancel run"])
def test_a_broker_that_was_stopped_waits_for_nothing(exchange_id, how):
    """An order may be the one that is being placed, or that of the stop."""
    async def script(s, x):
        await long_with(s, x)
        x.hold = {"create"}
        await s.send(lambda st: st.limit_sell(95.0, 1.0))
        x.tell(book_alike(x))
        await s.quiet()
        assert s.news() == []
        if how == "cancel run":
            s.run.cancel()
        else:
            asyncio.ensure_future(getattr(s.broker, how)())  # close() waits for the answer
        await s.quiet()
        x.release("create")
        await s.end(how)
        s.news()

    play(script, exchange_id)


@on("binance", "okx", "gate")
def test_a_stop_is_asked_again_what_it_has_sent_if_the_question_fails(exchange_id):
    """Somebody else's order that looks like the one of the stop is not taken for
    it while the exchange can still name the right one."""
    async def script(s, x):
        stop = await long_with(s, x)
        tell_that_it_fired(x)
        await s.quiet()
        x.fail_fetch.add(STOP)
        other = book_alike(x)
        x.tell(other)
        await s.quiet()
        assert s.news() == [(stop, "TRIGGERED")]
        assert [text for _, text in s.problems()] == [f"RuntimeError: fetch of {STOP} failed"]
        x.fail_fetch.clear()
        story = fires_and_is_filled(x)
        await s.later(5)
        assert s.news() == [(stop, "FILLED", 1.0, 94.4), (0, "ACCEPTED")]
        assert s.position(SWAP) == 0 and s.closed == [stop]
        s.closed.clear()
        story.tell()
        await is_filled_for_nobody(s, x, other)

    play(script, exchange_id)
