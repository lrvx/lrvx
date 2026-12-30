g = lrvx.OrderGroup()
g.add_limit_leg(1, 0, 99.0, 1.0)
g.record_submit(0, order_id=200)
leg_idx = 0
order_id = 201


def leg_has_the_new_id():
    assert leg_idx == 0 and g.leg_order_id(0) == 201


def both_answers_reach_the_group():
    class Requoter(lrvx.Strategy):
        on_order_update = globals()["on_order_update"]
        order = None

        def on_bar(self, ctx, bar):
            if self.order is None:
                self.order = self.limit_buy(bar.close - 10.0, 1.0)
                self.group.record_submit(0, self.order)
            elif not self.seen:
                self.modify_order(self.order, bar.close - 11.0, 1.0)

    class Group(lrvx.OrderGroup):
        def record_replace_accepted(self, leg, order_id):
            strategy.seen.append((leg, order_id))
            super().record_replace_accepted(leg, order_id)

    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)
    strategy = Requoter([btc])
    strategy.seen = []
    strategy.group = Group()
    strategy.group.add_limit_leg(btc.id, 0, 90.0, 1.0)
    given_run(strategy, registry)
    assert strategy.seen == [(0, strategy.order)]


AFTER = {
    "g.record_replace_accepted(leg_idx, new_order_id=201)": leg_has_the_new_id,
    "def on_order_update(self, ctx, ev):": both_answers_reach_the_group,
}
