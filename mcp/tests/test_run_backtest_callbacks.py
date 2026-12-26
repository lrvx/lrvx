from pathlib import Path

from lrvx_mcp.tools import runtime

DATA = Path(__file__).resolve().parents[2] / "docs/examples/data/btcusdt_1m.csv"

CODE = """
import lrvx

class S(lrvx.Strategy):
    def on_bar(self, ctx, bar):
        raise ValueError("broken strategy")

STRATEGY = S
"""


def test_on_bar_error_is_reported():
    result = runtime.run_backtest(strategy_code=CODE, dataset_path=str(DATA))
    first_line = result.splitlines()[0]

    assert "on_bar" in first_line
    assert "ValueError: broken strategy" in result
    assert '"total_trades"' in result
