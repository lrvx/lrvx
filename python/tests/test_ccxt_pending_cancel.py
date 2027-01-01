"""A cancel sent before the exchange answers the placement is not lost.

CcxtBroker learns an order's exchange id from the answer to its placement.
A ``cancel_order`` sent before that answer had nothing to refer to: it was
reported as ``CANCEL: no ccxt order id tracked`` and nothing was sent, and a
``cancel_all`` sent nothing and reported nothing. The order was accepted a
moment later and stayed on the book while the strategy believed it was
cancelled. The broker now remembers the cancel and sends it as soon as the id
is known; an order that comes back filled, or a placement that fails, drops
it. A subclass that keeps the answer to itself is warned about. The fake exchange here answers a placement 50 ms after it is sent.
"""
from __future__ import annotations

import asyncio
import functools
import os
import sys

import pytest

sys.path.insert(0, os.path.dirname(__file__))

import lrvx  # noqa: E402
from lrvx.ccxt import CcxtBroker  # noqa: E402
from support.fake_ccxt import FakeOrderExchange  # noqa: E402

DELAY = 0.05


# ccxt's error classes, by name, as the broker recognizes them without ccxt.
class ExchangeError(Exception):
    pass


class InsufficientFunds(ExchangeError):
    pass


class NetworkError(Exception):
    pass


class RequestTimeout(NetworkError):
    pass


class SlowExchange(FakeOrderExchange):
    """Answers each placement DELAY seconds after it is sent."""

    def __init__(self, *, fail_placement=None, answer_without_id=False,
                 fill_before_answer=False, **kw):
        super().__init__(**kw)
        self.fail_placement = fail_placement
        self.answer_without_id = answer_without_id
        self.fill_before_answer = fill_before_answer

    async def _slow(self, params, *order):
        place = functools.partial(self._create, params, *order)
        if self.fill_before_answer:
            # The order goes on the book and fills at once; the orders stream
            # says so before the placement's own answer (still "open") comes.
            answer = place()
            self.fill(answer["id"], answer["amount"], answer["price"] or 100.0)
            await asyncio.sleep(DELAY)
            return answer
        await asyncio.sleep(DELAY)
        if self.fail_placement is not None:
            raise self.fail_placement
        answer = place()
        if self.answer_without_id:
            answer.pop("id")
        return answer

    async def create_limit_buy_order(self, sym, qty, price, *params):
        return await self._slow(params, sym, "limit", "buy", qty, price)

    async def create_limit_sell_order(self, sym, qty, price, *params):
        return await self._slow(params, sym, "limit", "sell", qty, price)

    async def create_market_buy_order(self, sym, qty, *params):
        return await self._slow(params, sym, "market", "buy", qty, None)


def _run(fake, script, symbols=("BTC/USDT",), broker_class=CcxtBroker):
    """Run a broker over `fake` with no market data; `script(strategy, broker)`
    places and cancels orders, then the broker runs until every answer is in."""
    errors = []
    broker = broker_class("binance", exchange=fake,
                          on_error=lambda where, e: errors.append((where, repr(e))))

    async def go():
        syms = [await broker.add_symbol(s) for s in symbols]
        strategy = lrvx.Strategy(syms)
        broker.add_strategy(strategy)
        run = asyncio.create_task(broker.run(streams=(), reconcile=False))
        await asyncio.sleep(0)
        await script(strategy, broker)
        await asyncio.sleep(DELAY * 3)
        await broker.stop()
        try:
            await run
        except asyncio.CancelledError:
            pass

    asyncio.run(go())
    return broker, errors


def _cancels(fake):
    return [c for c in fake.calls if c[0] == "cancel"]


def test_a_cancel_before_the_answer_is_sent_once_the_id_is_known():
    fake = SlowExchange()

    async def script(strategy, broker):
        oid = strategy.limit_sell(101.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert errors == []
    assert _cancels(fake) == [("cancel", "100", "BTC/USDT")]
    assert fake.orders["100"]["status"] == "canceled"
    assert broker._lrvx_to_ccxt_order == {}
    assert broker._placed_orders == {}
    assert broker._ccxt_orders_by_sym == {}
    assert broker._pending_placements == {}


def test_cancel_all_covers_a_resting_and_a_waiting_order():
    fake = SlowExchange()

    async def script(strategy, broker):
        strategy.limit_buy(99.0, 0.5)
        await asyncio.sleep(DELAY * 2)  # the first one is on the book
        assert broker._ccxt_orders_by_sym == {"BTC/USDT": {"100"}}
        strategy.limit_buy(98.0, 0.5)
        await asyncio.sleep(0.01)  # the second one waits for its answer
        strategy.cancel_all_orders()

    broker, errors = _run(fake, script)
    assert errors == []
    assert sorted(c[1] for c in _cancels(fake)) == ["100", "101"]
    assert fake.orders["100"]["status"] == "canceled"
    assert fake.orders["101"]["status"] == "canceled"
    assert broker._lrvx_to_ccxt_order == {}
    assert broker._ccxt_orders_by_sym == {}
    assert broker._pending_placements == {}


def test_an_order_that_fills_at_once_drops_the_cancel():
    fake = SlowExchange(fill_market_at=100.0)

    async def script(strategy, broker):
        oid = strategy.market_buy(0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert errors == []
    assert _cancels(fake) == []
    assert broker._lrvx_to_ccxt_order == {}
    assert broker._pending_placements == {}


def test_a_refused_placement_drops_the_cancel():
    """The exchange refused the order, so it is not on the book: the cancel has
    nothing to do, and only the refusal is reported."""
    fake = SlowExchange(fail_placement=InsufficientFunds("not enough USDT"))

    async def script(strategy, broker):
        oid = strategy.limit_sell(101.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert _cancels(fake) == []
    assert len(errors) == 1, errors
    assert "not enough USDT" in errors[0][1]
    assert broker._pending_placements == {}
    assert broker._lrvx_to_ccxt_order == {}


def test_a_placement_that_times_out_reports_the_cancel_it_cannot_send():
    """A timeout leaves the outcome unknown: the order may be on the book with
    nothing to cancel it by, so the strategy hears that the cancel was not
    sent, besides the timeout itself."""
    fake = SlowExchange(fail_placement=RequestTimeout("timed out"))

    async def script(strategy, broker):
        oid = strategy.limit_sell(101.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert _cancels(fake) == []
    assert len(errors) == 3, errors
    assert "timed out" in errors[0][1]
    assert "the broker has stopped and does not look for it" in errors[1][1]
    assert "no ccxt order id tracked" in errors[2][1]
    assert broker._pending_placements == {}


def test_cancel_all_leaves_another_symbols_waiting_order_alone():
    fake = SlowExchange()

    async def script(strategy, broker):
        strategy.limit_buy(99.0, 0.5, symbol="BTC/USDT")
        strategy.limit_buy(1999.0, 0.5, symbol="ETH/USDT")
        await asyncio.sleep(0.01)  # both wait for their answer
        strategy.cancel_all_orders(symbol="BTC/USDT")

    broker, errors = _run(fake, script, symbols=("BTC/USDT", "ETH/USDT"))
    assert errors == []
    cancelled = [c[1] for c in _cancels(fake)]
    eth = [oid for oid, o in fake.orders.items() if o["symbol"] == "ETH/USDT"]
    btc = [oid for oid, o in fake.orders.items() if o["symbol"] == "BTC/USDT"]
    assert cancelled == btc, (cancelled, fake.orders)
    assert fake.orders[eth[0]]["status"] == "open"
    assert broker._ccxt_orders_by_sym == {"ETH/USDT": set(eth)}


def test_a_remembered_cancel_the_exchange_refuses_is_reported():
    fake = SlowExchange()
    fake.fail_cancel = {"100"}

    async def script(strategy, broker):
        oid = strategy.limit_sell(101.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert _cancels(fake) == [("cancel", "100", "BTC/USDT")]
    assert len(errors) == 1, errors
    assert "cancel of 100 failed" in errors[0][1]
    # Still on the book as far as anyone knows: kept, so a later cancel works.
    assert broker._ccxt_orders_by_sym == {"BTC/USDT": {"100"}}


def test_a_fill_reported_before_the_answer_drops_the_cancel():
    """The stream reports the order filled before its placement answers: no
    cancel goes out for a filled order, and it leaves the broker's maps."""
    fake = SlowExchange(fill_before_answer=True)

    async def script(strategy, broker):
        oid = strategy.limit_sell(101.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert errors == []
    assert _cancels(fake) == []
    assert broker._lrvx_to_ccxt_order == {}
    assert broker._placed_orders == {}
    assert broker._ccxt_orders_by_sym == {}
    assert broker._pending_placements == {}


def test_an_answer_without_an_id_reports_the_cancel_it_cannot_send():
    """The order may be on the book with nothing to cancel it by, so the
    strategy hears that the cancel was not sent."""
    fake = SlowExchange(answer_without_id=True)

    async def script(strategy, broker):
        oid = strategy.limit_sell(101.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    broker, errors = _run(fake, script)
    assert _cancels(fake) == []
    assert len(errors) == 3, errors
    assert "without an order id" in errors[0][1]
    assert "the broker has stopped and does not look for it" in errors[1][1]
    assert "no ccxt order id tracked" in errors[2][1]
    assert broker._pending_placements == {}


def test_a_cancel_for_an_unknown_order_is_still_an_error():
    fake = SlowExchange()

    async def script(strategy, broker):
        strategy.cancel_order(424242)

    _, errors = _run(fake, script)
    assert _cancels(fake) == []
    assert len(errors) == 1, errors
    assert "no ccxt order id tracked" in errors[0][1]


# ── a subclass that places orders itself ─────────────────────────────


class KeepsTheAnswer(CcxtBroker):
    """Its placements do not hand the exchange's answer to the broker."""

    async def _place_limit(self, sym, side, sig):
        await self.exchange.create_limit_buy_order(sym, sig.quantity, sig.price)

    async def _place_market(self, sym, side, sig):
        await self.exchange.create_market_buy_order(sym, sig.quantity)


class HandsItOver(CcxtBroker):
    async def _place_limit(self, sym, side, sig):
        res = await self.exchange.create_limit_buy_order(sym, sig.quantity, sig.price)
        self._track_order(sym, sig, res)


def _untracked_warnings(caplog):
    return [r.getMessage() for r in caplog.records if "_track_order" in r.getMessage()]


def test_an_override_that_keeps_the_answer_is_warned_about_once_per_order_type(caplog):
    async def script(strategy, broker):
        for price in (99.0, 98.0, 97.0):
            strategy.limit_buy(price, 0.5)
        await asyncio.sleep(DELAY * 2)
        strategy.market_buy(0.5)
        strategy.market_buy(0.5)
        strategy.limit_buy(96.0, 0.5)

    broker, errors = _run(SlowExchange(), script, broker_class=KeepsTheAnswer)
    assert errors == []
    warned = _untracked_warnings(caplog)
    assert len(warned) == 2, warned
    assert "LIMIT" in warned[0] and "MARKET" in warned[1]
    assert broker._pending_placements == {}


def test_every_broker_gives_the_warning_of_its_own(caplog):
    async def script(strategy, broker):
        strategy.limit_buy(99.0, 0.5)

    for count in (1, 2):
        _run(SlowExchange(), script, broker_class=KeepsTheAnswer)
        assert len(_untracked_warnings(caplog)) == count


@pytest.mark.parametrize("all_orders", [False, True])
def test_a_cancel_of_an_order_whose_answer_was_kept_is_reported(all_orders):
    """The order is on the book and the broker cannot name it: the strategy
    hears that its cancel was not sent instead of believing it was."""
    fake = SlowExchange()

    async def script(strategy, broker):
        oid = strategy.limit_buy(99.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_all_orders() if all_orders else strategy.cancel_order(oid)

    broker, errors = _run(fake, script, broker_class=KeepsTheAnswer)
    assert fake.orders["100"]["status"] == "open"
    assert _cancels(fake) == []
    assert len(errors) == 1, errors
    assert errors[0][0] == "BTC/USDT" and "no ccxt order id tracked" in errors[0][1]
    assert broker._pending_placements == {}


def test_an_override_that_hands_the_answer_over_keeps_its_cancel(caplog):
    fake = SlowExchange()

    async def script(strategy, broker):
        oid = strategy.limit_buy(99.0, 0.5)
        await asyncio.sleep(0.01)
        strategy.cancel_order(oid)

    _, errors = _run(fake, script, broker_class=HandsItOver)
    assert errors == []
    assert _cancels(fake) == [("cancel", "100", "BTC/USDT")]
    assert _untracked_warnings(caplog) == []


@pytest.mark.parametrize("options", [
    dict(), dict(answer_without_id=True), dict(fill_market_at=100.0),
    dict(fill_before_answer=True), dict(fail_placement=InsufficientFunds("not enough")),
    dict(fail_placement=RequestTimeout("timed out"))], ids=lambda o: next(iter(o), "accepted"))
def test_the_brokers_own_placements_are_not_warned_about(options, caplog):
    async def script(strategy, broker):
        strategy.limit_buy(99.0, 0.5)
        strategy.market_buy(0.5)

    _run(SlowExchange(**options), script)
    assert _untracked_warnings(caplog) == []


def test_an_override_whose_placement_fails_is_not_warned_about(caplog):
    async def script(strategy, broker):
        strategy.limit_buy(99.0, 0.5)

    _, errors = _run(SlowExchange(fail_placement=InsufficientFunds("not enough")), script,
                     broker_class=KeepsTheAnswer)
    assert len(errors) == 1, errors
    assert _untracked_warnings(caplog) == []
