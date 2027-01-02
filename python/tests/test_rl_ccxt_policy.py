"""The policy of make_rl_policy trading through CcxtBroker.

The exchange here is in process and keeps a position of its own, so a test can
compare what the model asked for with what the account holds. It delivers an
order on the private stream before or after it answers the call that placed the
order: real exchanges do both.
"""
from __future__ import annotations

import asyncio
import random
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from lrvx.ccxt import CcxtBroker  # noqa: E402
from lrvx.rl_env import ActionDecoder, ObservationBuilder, make_rl_policy  # noqa: E402
from support.fake_ccxt import FakeOrderExchange, without_client_id  # noqa: E402

TICK = 0.01
GTC, IOC, POST_ONLY = 0.0, 1.0, 2.0


async def turns(count):
    for _ in range(count):
        await asyncio.sleep(0)


class Exchange(FakeOrderExchange):
    """`order_of_news` picks, for each call, how many turns of the event loop
    pass before the stream and before the answer."""

    def __init__(self, order_of_news):
        super().__init__()
        self.order_of_news = order_of_news
        self.price = 100.0
        self.position = 0.0
        self._deliveries = []

    def _apply_fill(self, order, qty, price):
        super()._apply_fill(order, qty, price)
        self.position += qty if order["side"] == "buy" else -qty

    def _crosses(self, order):
        if order["type"] == "market":
            return True
        if order["side"] == "buy":
            return order["price"] >= self.price
        return order["price"] <= self.price

    async def _tell(self, order):
        stream, answer = self.order_of_news()
        news = dict(order)

        async def deliver():
            await turns(stream)
            self._queue("orders").put_nowait([news])

        self._deliveries.append(asyncio.create_task(deliver()))
        await turns(answer)
        return dict(news)

    async def _trade(self, params, *order):
        placed = self.orders[self._create(params, *order)["id"]]
        if self._crosses(placed):
            self._apply_fill(placed, placed["amount"], self.price)
        elif params and params[0].get("timeInForce") == "IOC":
            placed["status"] = "canceled"
        return await self._tell(placed)

    async def create_market_buy_order(self, sym, qty, *params):
        return await self._trade(params, sym, "market", "buy", qty, None)

    async def create_market_sell_order(self, sym, qty, *params):
        return await self._trade(params, sym, "market", "sell", qty, None)

    async def create_limit_buy_order(self, sym, qty, price, *params):
        return await self._trade(params, sym, "limit", "buy", qty, price)

    async def create_limit_sell_order(self, sym, qty, price, *params):
        return await self._trade(params, sym, "limit", "sell", qty, price)

    async def cancel_order(self, oid, sym=None, params=None):
        if self.orders[oid]["status"] != "open":
            raise RuntimeError(f"order {oid} is not open")
        await super().cancel_order(oid, sym)
        return await self._tell(self.orders[oid])

    @property
    def open_orders(self):
        return [o for o in self.orders.values() if o["status"] == "open"]

    def fill_some(self, part):
        """Fill `part` of what is left of every open order."""
        for order in self.open_orders:
            self.fill(order["id"], part * order["remaining"], order["price"])


class Desk:
    def __init__(self, order_of_news):
        self.exchange = Exchange(order_of_news)
        self.errors = []
        self.action = [0.0, 0.0, GTC]
        self.now_ms = 4_000_000_000_000  # after the call of run()

    def predict(self, observation, deterministic=True):
        return self.action, None

    async def trade(self, action, wait=30):
        """The model wants `action` at the next trade, two seconds later."""
        self.action = action
        self.now_ms += 2_000
        self.exchange.feed_trades([{"price": self.exchange.price, "amount": 1.0,
                                    "side": "buy", "timestamp": self.now_ms}])
        await turns(wait)

    def run(self, script):
        async def go():
            broker = CcxtBroker("binance", exchange=self.exchange,
                                on_error=lambda where, e: self.errors.append((where, repr(e))))
            symbol = int(await broker.add_symbol("BTC/USDT"))
            broker.add_strategy(make_rl_policy(
                self, symbol,
                observation_builder=ObservationBuilder(
                    window_size=2, n_open_slots=2, tick_size=TICK),
                action_decoder=ActionDecoder(tick_size=TICK),
            ))
            running = asyncio.create_task(broker.run(streams=("trades",), reconcile=False))
            await turns(30)
            await script(self, self.exchange)
            await broker.stop()
            await asyncio.gather(running, return_exceptions=True)

        asyncio.run(go())
        return self.exchange


ANSWER_FIRST, STREAM_FIRST, TOGETHER = (5, 0), (0, 5), (0, 0)


class PolicyOverCcxtTests(unittest.TestCase):
    def in_every_order(self, script):
        for name, news in (("answer first", ANSWER_FIRST), ("stream first", STREAM_FIRST),
                           ("together", TOGETHER)):
            with self.subTest(name):
                desk = Desk(lambda news=news: news)
                desk.run(script)
                self.assertEqual(desk.errors, [])

    def test_the_account_holds_what_the_model_wants(self) -> None:
        async def script(desk, exchange):
            for wanted in (1.0, -1.0, 1.0, 0.0, 0.5):
                await desk.trade([wanted, 0.0, GTC])
                self.assertAlmostEqual(exchange.position, wanted)
                # The order is over: the same wish sends nothing more.
                sent = len(exchange.calls)
                await desk.trade([wanted, 0.0, GTC])
                self.assertEqual(len(exchange.calls), sent)

        self.in_every_order(script)

    def test_a_limit_order_filled_in_parts_is_followed_to_its_end(self) -> None:
        async def script(desk, exchange):
            await desk.trade([1.0, -5.0, GTC])
            self.assertEqual(len(exchange.open_orders), 1)
            exchange.fill_some(0.4)
            await turns(30)
            await desk.trade([1.0, -5.0, GTC])
            self.assertEqual(len(exchange.orders), 1)
            # Now the other way: the rest of the buy goes, 0.4 is held.
            await desk.trade([-1.0, 0.0, GTC])
            await desk.trade([-1.0, 0.0, GTC])
            self.assertEqual(exchange.open_orders, [])
            self.assertAlmostEqual(exchange.position, -1.0)

        self.in_every_order(script)

    def test_the_time_in_force_of_the_model_reaches_the_exchange(self) -> None:
        async def script(desk, exchange):
            await desk.trade([1.0, -5.0, IOC])
            self.assertEqual(without_client_id(exchange.params[-1][2]), {"timeInForce": "IOC"})
            self.assertEqual((exchange.open_orders, exchange.position), ([], 0.0))
            # It ended without a fill, so the policy may try again.
            await desk.trade([1.0, 5.0, IOC])
            self.assertAlmostEqual(exchange.position, 1.0)
            await desk.trade([0.0, 5.0, POST_ONLY])
            self.assertEqual(without_client_id(exchange.params[-1][2]), {"postOnly": True})

        self.in_every_order(script)

    def test_any_order_of_answers_fills_and_news(self) -> None:
        for seed in range(40):
            rng = random.Random(seed)

            async def script(desk, exchange, rng=rng):
                for _ in range(25):
                    exchange.price = round(exchange.price + rng.randint(-3, 3) * TICK, 2)
                    await desk.trade([rng.choice((-1.0, -0.5, 0.0, 0.5, 1.0)),
                                      float(rng.randint(-5, 5)), rng.choice((GTC, IOC, POST_ONLY))],
                                     wait=rng.randrange(16))
                    if rng.random() < 0.5:
                        exchange.fill_some(rng.choice((0.3, 1.0)))
                        await turns(rng.randrange(8))
                await turns(30)
                for _ in range(3):
                    await desk.trade([0.25, 0.0, GTC])
                self.assertEqual(exchange.open_orders, [])
                self.assertAlmostEqual(exchange.position, 0.25)

            with self.subTest(seed=seed):
                desk = Desk(lambda rng=rng: (rng.randrange(6), rng.randrange(6)))
                desk.run(script)
                # A cancel may meet an order that has just filled or that the
                # exchange has not answered yet. The policy asks again.
                for _, error in desk.errors:
                    self.assertRegex(error, "is not open|CANCEL: no ccxt order id tracked")


if __name__ == "__main__":
    unittest.main()
