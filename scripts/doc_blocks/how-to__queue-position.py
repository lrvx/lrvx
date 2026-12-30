registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)

# Ten lots rest at the best bid and melt away a bit on every step.
writer = lrvx.DataWriter("tape")
for i in range(60):
    bids, asks = _levels(100.05, side=0), _levels(100.05, side=1)
    bids["qty_raw"][0] = (100 - i) * 10**7
    ts = T0 + i * 1_000_000_000
    writer.write_book(ts, ts, i, int(btc), True, bids, asks)
writer.close()


def watcher_cancels():
    class Bidder(QueueWatcher):
        """Joins the end of the queue once."""
        order, queue_events, statuses = None, 0, []

        def on_book_update(self, ctx):
            if self.order is None:
                self.order = self.limit_buy(100.0, 1.0)

        def on_queue_position_change(self, ctx, ev):
            self.queue_events += 1
            super().on_queue_position_change(ctx, ev)

        def on_order_update(self, ctx, ev):
            self.statuses.append(ev.status)

    bidder = Bidder([btc])
    runner.set_strategy(bidder)
    runner.run_tape("tape")
    assert bidder.queue_events > 0 and "CANCELED" in bidder.statuses, bidder.statuses


AFTER = {"class QueueWatcher(lrvx.Strategy):": watcher_cancels}
