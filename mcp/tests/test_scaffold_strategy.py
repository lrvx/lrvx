"""Run the strategies that ``scaffold_strategy`` returns.

`test_discovery_tools.py` checks the text of every template. A template can
parse and still call something the binding does not have, so here each one
trades: the price goes up and then down, and the strategy has to open a
position and close it.
"""
from __future__ import annotations

import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "mcp"))

from lrvx_mcp.tools import scaffold

lrvx = pytest.importorskip("lrvx")

# 40 one-minute bars up and 40 down, three trades in each.
PRICES = [1000 + i for i in range(120)] + [1120 - i for i in range(120)]
START_NS = 1767225600 * 10**9
STEP_NS = 20 * 10**9


def _strategy(kind: str):
    out = scaffold.scaffold_strategy(kind=kind, name="MyStrat")
    code = out.split("```python\n", 1)[1].split("\n```", 1)[0]
    module: dict = {"__name__": "strategy"}
    exec(compile(code, f"{kind}.py", "exec"), module)
    return module["MyStrat"]


@pytest.mark.parametrize("kind", scaffold.SUPPORTED_KINDS)
def test_scaffold_opens_and_closes_a_position(kind, tmp_path):
    tape = tmp_path / "tape"
    tape.mkdir()
    writer = lrvx.DataWriter(str(tape))
    for i, price in enumerate(PRICES):
        ts = START_NS + i * STEP_NS
        writer.write_trade(ts, ts, float(price), 1.0, i + 1, 1, 0)
    writer.close()

    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("test", "BTCUSDT", 0.01)
    strategy = _strategy(kind)
    positions = []

    class Recorded(strategy):
        def on_fill(self, ctx, event):
            positions.append(ctx.position)

    if kind == "hybrid":
        # No run of the BacktestRunner calls both: the third trade of a
        # minute closes its bar here.
        trades = []

        def on_trade(self, ctx, trade):
            strategy.on_trade(self, ctx, trade)
            trades.append(trade.price)
            if len(trades) % 3 == 0:
                bar = lrvx.BarData()
                bar.close = trade.price
                self.on_bar(ctx, bar)

        Recorded.on_trade = on_trade

    runner = lrvx.BacktestRunner(registry, 0.0, 10_000.0)
    runner.set_strategy(Recorded([symbol]))
    if kind == "bar-driven":
        runner.run_tape_bars_on_ticks(str(tape), interval_seconds=60, symbol="BTCUSDT")
    else:
        runner.run_tape(str(tape))
    assert positions == [0.01, 0.0]
