"""An order that a pre-trade gate refuses is not sent to the exchange, and the
strategy of a CcxtBroker hears so as it does of a refusal by the exchange."""
from __future__ import annotations

import asyncio

import pytest

pytest.importorskip("ccxt")

import lrvx  # noqa: E402

from test_ccxt_start_stop import BTC, Session, play, sent  # noqa: E402


class Risk(lrvx.RiskManager):
    def allow(self, signal):
        return signal.quantity <= 1.0


class Gated(Session):
    risk = None

    async def start(self):
        await super().start()
        self.risk = Risk()
        self.broker.runner.set_risk_manager(self.risk)


def session(**does):
    from test_ccxt_start_stop import Exchange
    return Gated(Exchange(fill_market_at=None), does)


def test_a_refused_order_is_told_of_and_not_sent():
    seen = []

    def buys(s):
        order_id = s.limit_buy(90.0, 5.0)
        seen.append(list(s.called))
        return order_id

    s = session(on_trade=buys)

    async def script(s):
        s.trade()
        await asyncio.sleep(1)

    play(script, session=s)
    assert sent(s.exchange) == []
    assert s.errors == []
    assert seen == [["on_start", "on_trade"]], "not from inside the emit"
    assert s.strategy.called[:3] == ["on_start", "on_trade", "REJECTED"]


def test_a_refused_modify_leaves_the_order_at_the_exchange_as_it_was():
    ids = []

    def trades(s):
        if not ids:
            ids.append(s.limit_buy(90.0, 1.0))
        else:
            s.modify_order(ids[0], 91.0, 5.0)

    s = session(on_trade=trades)

    async def script(s):
        s.trade()
        await asyncio.sleep(1)
        s.trade()
        await asyncio.sleep(1)

    play(script, session=s)
    assert sent(s.exchange) == [("create", "limit", "buy", 1.0)]
    assert s.errors == []
    assert "REPLACE_REJECTED" in s.strategy.called


def test_a_strategy_that_sends_it_again_waits_for_the_next_event():
    s = session(on_trade=lambda s: s.limit_buy(90.0, 5.0),
                REJECTED=lambda s: s.limit_buy(90.0, 5.0))

    async def script(s):
        s.trade()
        await asyncio.sleep(5)
        assert s.strategy.called.count("REJECTED") == 1

    play(script, session=s)
    assert sent(s.exchange) == []
    assert BTC in s.exchange.markets
