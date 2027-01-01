"""Paper mode and a tick-replay backtest are the same run.

One strategy class runs twice over the same recorded trades: once through
``BacktestRunner.run_tape`` (the tape replay), once through ``PaperBroker``
fed the trades read back from that tape, one ``observe_trade`` each. The
strategy exercises what used to differ in paper mode: it arms a stop and a
take-profit from ``on_fill``, modifies and cancels a resting limit, and sends
an off-tick limit that the tick rule refuses. Both runs must hand the strategy
the same order events, with the same fields, in the same order, the same
``ctx.position`` and ``position()`` inside each callback, and the same final
position and fills.
"""
from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

import lrvx
from lrvx import paper, tape

NS = 1_000_000_000
TICK = 0.01


def _price_path() -> list[float]:
    # Up through the take-profit at 101.00, back down through the stop at
    # 99.00, and on down past the resting buy's price. Every price is on the
    # 0.01 tick.
    up = [100.00 + 0.05 * i for i in range(25)]          # 100.00 .. 101.20
    down = [101.20 - 0.10 * i for i in range(1, 45)]     # 101.10 .. 96.80
    return [round(p, 2) for p in up + down]


def _record_tape(work: Path, sym_name: str) -> Path:
    out = work / "tape"
    out.mkdir()
    registry = lrvx.SymbolRegistry()
    sym = int(registry.add_symbol("sim", sym_name, tick_size=TICK))
    recorder = tape.make_recorder_hook(out)
    runner = lrvx.Runner(registry, on_signal=lambda _: None)
    runner.set_market_data_recorder(recorder)
    runner.start()
    for i, px in enumerate(_price_path()):
        runner.on_trade(sym, px, 1.0 + (i % 3), i % 2 == 0, (i + 1) * NS)
    runner.stop()
    recorder.close()
    return out


def _trades_from_tape(path: Path) -> list[tuple[int, float, float, bool]]:
    rows = lrvx.DataReader(str(path)).read_trades()
    return [
        (int(r["exchange_ts_ns"]), int(r["price_raw"]) / 1e8, int(r["qty_raw"]) / 1e8,
         int(r["side"]) == 0)
        for r in rows
    ]


class _Exercise(lrvx.Strategy):
    """Enters on the first trade and manages the position from callbacks."""

    def __init__(self, symbols):
        super().__init__(symbols)
        self.log: list[tuple] = []
        self.trades_seen = 0
        self.resting = None
        self.parked = None
        self.armed = False

    def _record(self, kind, ctx, ev):
        self.log.append((
            kind, ev.order_id, ev.status, ev.side, ev.order_type, ev.fill_qty,
            ev.fill_price, ev.reject_reason, ev.exchange_ts_ns, ev.submitted_at_ns,
            ev.accepted_at_ns, ev.first_fill_at_ns, ev.canceled_at_ns, ev.rejected_at_ns,
            ev.triggered_at_ns, ev.is_maker, ctx.position, self.position(),
        ))

    def on_trade(self, ctx, trade):
        self.trades_seen += 1
        if self.trades_seen == 1:
            self.market_buy(1.0)
            self.limit_buy(99.995, 1.0)          # off the 0.01 tick: refused
            self.resting = self.limit_buy(97.50, 1.0)
            self.parked = self.limit_buy(95.00, 1.0)
        elif self.trades_seen == 6:
            self.modify_order(self.resting, 97.60, 1.0)
        elif self.trades_seen == 50:
            self.cancel_order(self.parked)
        self.log.append(("trade", self.trades_seen, ctx.position))

    def on_fill(self, ctx, ev):
        self._record("fill", ctx, ev)
        if not self.armed and ev.order_type == "market" and ev.status == "FILLED":
            # Protect the entry from inside the fill callback, the case
            # paper mode used to drop entirely.
            self.armed = True
            self.stop_market("sell", 99.00, 0.5)
            self.take_profit_market("sell", 101.00, 0.5)

    def on_order_update(self, ctx, ev):
        self._record("update", ctx, ev)


def _backtest(tape_dir: Path, sym_name: str):
    registry = lrvx.SymbolRegistry()
    sym = int(registry.add_symbol("sim", sym_name, tick_size=TICK))
    runner = lrvx.BacktestRunner(registry, 0.0, 100_000.0)
    strat = _Exercise([sym])
    runner.set_strategy(strat)
    runner.run_tape(str(tape_dir))
    return strat, strat.position()


def _paper(trades, sym_name: str):
    registry = lrvx.SymbolRegistry()
    sym = int(registry.add_symbol("sim", sym_name, tick_size=TICK))
    broker = paper.PaperBroker(registry=registry)
    strat = _Exercise([sym])
    broker.runner.add_strategy(strat)
    broker.start()
    for ts, px, qty, is_buy in trades:
        broker.observe_trade(sym, px, qty, is_buy, ts)
    broker.stop()
    return strat, strat.position(), broker


def _columns(arrays) -> dict[str, list]:
    return {name: arrays[name].tolist() for name in arrays}


class PaperBacktestEquivalence(unittest.TestCase):
    def setUp(self) -> None:
        self.work = Path(tempfile.mkdtemp(prefix="lrvx_paper_eq_"))
        self.tape = _record_tape(self.work, "BTCUSDT")
        self.trades = _trades_from_tape(self.tape)

    def tearDown(self) -> None:
        shutil.rmtree(self.work, ignore_errors=True)

    def test_same_events_fills_and_position(self) -> None:
        bt, bt_pos = _backtest(self.tape, "BTCUSDT")
        pp, pp_pos, broker = _paper(self.trades, "BTCUSDT")

        self.assertEqual(len(self.trades), len(_price_path()))
        self.assertEqual(pp.log, bt.log)
        self.assertEqual(pp_pos, bt_pos)

        events = [e for e in bt.log if e[0] != "trade"]
        statuses = [(e[0], e[2], e[4]) for e in events]
        # The run is not vacuous: each path that used to differ shows up.
        self.assertIn(("fill", "FILLED", "market"), statuses)
        self.assertIn(("update", "PENDING_TRIGGER", "stop_market"), statuses)
        self.assertIn(("fill", "FILLED", "stop_market"), statuses)
        self.assertIn(("fill", "FILLED", "tp_market"), statuses)
        self.assertIn(("update", "REPLACED", "limit"), statuses)
        self.assertIn(("fill", "FILLED", "limit"), statuses)
        self.assertIn(("update", "CANCELED", "limit"), statuses)
        self.assertTrue(any(e[2] == "REJECTED" and e[7] == "price_off_tick" for e in events),
                        "the off-tick limit is refused by the tick rule in both runs")

        # The runner's position tracker sees a fill before the strategy does,
        # in both runs: position() inside the entry's on_fill counts it.
        entry = next(e for e in events if e[0] == "fill" and e[4] == "market")
        self.assertEqual(entry[-1], 1.0)
        self.assertEqual(pp_pos, 1.0)
        # Entry, take-profit, stop, and the resting buy the price came down to.
        self.assertEqual(len(broker.fills_list()), 4)

    def test_an_open_position_is_valued_the_same_in_paper_and_backtest(self) -> None:
        # _Exercise ends the path long 1, bought on the way down, with the
        # last trade below its price.
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("sim", "BTCUSDT", tick_size=TICK))
        runner = lrvx.BacktestRunner(registry, 0.0004, 100_000.0)
        runner.set_strategy(_Exercise([sym]))
        bt_stats = runner.run_tape(str(self.tape))

        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("sim", "BTCUSDT", tick_size=TICK))
        broker = paper.PaperBroker(registry=registry, fee_rate=0.0004,
                                   initial_capital=100_000.0)
        broker.runner.add_strategy(_Exercise([sym]))
        broker.start()
        for ts, px, qty, is_buy in self.trades:
            broker.observe_trade(sym, px, qty, is_buy, ts)
        pp_stats = broker.stop()

        # run_tape also counts the records it skipped.
        self.assertEqual(pp_stats, {k: bt_stats[k] for k in pp_stats})
        self.assertLess(pp_stats["unrealized_pnl"], 0.0)
        pp_runner = broker.backtest_runner
        self.assertEqual(_columns(pp_runner.open_positions()), _columns(runner.open_positions()))
        self.assertEqual(_columns(pp_runner.equity_curve()), _columns(runner.equity_curve()))

    def test_every_symbol_is_valued_at_its_own_last_trade(self) -> None:
        # 300 is past the 256 symbols the runner keeps in a flat table.
        registry = lrvx.SymbolRegistry()
        syms = [int(registry.add_symbol("sim", f"S{i}", tick_size=TICK)) for i in range(300)]
        held = [syms[0], syms[299]]

        class BuyOnce(lrvx.Strategy):
            def on_trade(self, ctx, trade):
                if self.position(ctx.symbol_id) == 0.0:
                    self.market_buy(1.0, ctx.symbol_id)

        broker = paper.PaperBroker(registry=registry, fee_rate=0.0, initial_capital=1_000.0)
        broker.runner.add_strategy(BuyOnce(held))
        broker.start()
        for i, (sym, px) in enumerate([(held[0], 100.0), (held[1], 50.0), (held[0], 130.0),
                                       (held[1], 45.0)]):
            broker.observe_trade(sym, px, 5.0, True, (i + 1) * NS)
        # A book does not move the price, as in run_tape.
        broker.observe_book_snapshot(held[0], [(199.0, 1.0)], [(201.0, 1.0)], 5 * NS)
        stats = broker.stop()

        opened = broker.backtest_runner.open_positions()
        self.assertEqual(list(opened["symbol"]), held)
        self.assertEqual(list(opened["mark_price"]), [130.0, 45.0])
        self.assertEqual(stats["unrealized_pnl"], 25.0)
        self.assertEqual(stats["final_equity"], 1_025.0)

    def test_default_fee_is_charged_the_same_in_paper_and_backtest(self) -> None:
        # Both runners take their default fee: no fee_rate is passed, so the
        # check fails if the two defaults ever differ again.
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("sim", "BTCUSDT", tick_size=TICK))
        runner = lrvx.BacktestRunner(registry, initial_capital=100_000.0)
        strat = _Exercise([sym])
        runner.set_strategy(strat)
        bt_stats = runner.run_tape(str(self.tape))

        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("sim", "BTCUSDT", tick_size=TICK))
        broker = paper.PaperBroker(registry=registry)
        broker.runner.add_strategy(_Exercise([sym]))
        broker.start()
        for ts, px, qty, is_buy in self.trades:
            broker.observe_trade(sym, px, qty, is_buy, ts)
        pp_stats = broker.stop()

        self.assertGreater(bt_stats["total_fees"], 0.0)
        self.assertEqual(pp_stats["total_fees"], bt_stats["total_fees"])
        self.assertEqual(pp_stats["net_pnl"], bt_stats["net_pnl"])

    def test_zero_fee_rate_charges_no_fee_in_paper(self) -> None:
        registry = lrvx.SymbolRegistry()
        sym = int(registry.add_symbol("sim", "BTCUSDT", tick_size=TICK))
        broker = paper.PaperBroker(registry=registry, fee_rate=0.0)
        broker.runner.add_strategy(_Exercise([sym]))
        broker.start()
        for ts, px, qty, is_buy in self.trades:
            broker.observe_trade(sym, px, qty, is_buy, ts)
        stats = broker.stop()
        self.assertEqual(stats["total_fees"], 0.0)
        self.assertEqual(len(broker.fills_list()), 4)


if __name__ == "__main__":
    unittest.main()
