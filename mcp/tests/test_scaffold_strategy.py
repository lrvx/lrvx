"""Run the Node and QuickJS strategies that ``scaffold_strategy`` returns.

`test_polyglot_tools.py` checks the text of every template. A template can
parse and still call something the binding does not have, so here each one
trades: the price goes up and then down, and the strategy has to open a
position and close it.
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "mcp"))

from lrvx_mcp.tools import scaffold

NODE_ADDON = REPO_ROOT / "node" / "build" / "Release" / "lrvx_node.node"
JS_RUNNER = REPO_ROOT / "build" / "src" / "quickjs" / "lrvx_js_runner"

# 40 one-minute bars up and 40 down, three trades in each.
PRICES = [1000 + i for i in range(120)] + [1120 - i for i in range(120)]

NODE_DRIVER = """
import fs from 'node:fs';
import lrvx from '@lrvx/lrvx';
import { MyStrat } from './strategy.mjs';

const prices = PRICES;
const start = 1767225600n * 1000000000n;
fs.mkdirSync('tape');
const writer = new lrvx.DataWriter('tape');
prices.forEach((price, i) => {
  const ts = start + BigInt(i) * 20n * 1000000000n;
  writer.writeTrade(ts, ts, price, 1, i + 1, 1, 0);
});
writer.close();

const registry = new lrvx.SymbolRegistry();
const strategy = new MyStrat([registry.addSymbol('test', 'BTCUSDT', 0.01)]);
const positions = [];
strategy.onFill = (ctx) => positions.push(ctx.position);
const { onTrade, onBar } = strategy;
if (onTrade && onBar) {
  // No run of the BacktestRunner calls both: the third trade of a minute
  // closes its bar here.
  let count = 0;
  strategy.onTrade = (ctx, trade, emit) => {
    onTrade(ctx, trade, emit);
    if (++count % 3 === 0) onBar(ctx, { close: trade.price }, emit);
  };
}
const runner = new lrvx.BacktestRunner(registry, 0, 10000);
runner.setStrategy(strategy);
if (onTrade) runner.runTape('tape');
else runner.runTapeBarsOnTicks('tape', 60, 'BTCUSDT');
console.log('positions ' + JSON.stringify(positions));
"""

# The runner starts and stops a strategy but gives it no data, so the script
# calls the callbacks itself and keeps the position, as
# quickjs/examples/pairs_strategy_smoke.js does.
QUICKJS_DRIVER = """
var strategy = __lrvx_registered_strategy;
var position = 0;
var positions = [];
strategy.marketBuy = function(opts) { position += opts.qty; positions.push(position); };
strategy.marketSell = function(opts) { position -= opts.qty; positions.push(position); };
PRICES.forEach(function(price, i) {
    strategy.onTrade({ position: position }, { price: price });
    if (i % 3 === 2) strategy.onBar({ position: position }, { close: price });
});
console.log('positions ' + JSON.stringify(positions));
"""


def _code(language: str, kind: str) -> str:
    out = scaffold.scaffold_strategy(language=language, kind=kind, name="MyStrat")
    return out.split("```javascript\n", 1)[1].split("\n```", 1)[0] + "\n"


def _positions(cmd: list[str], cwd: Path) -> list[float]:
    """The position after each fill, as the driver printed it."""
    result = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True,
                            encoding="utf-8", timeout=120)
    assert result.returncode == 0, f"{result.stdout}\n{result.stderr}"
    lines = [line for line in result.stdout.splitlines() if "positions " in line]
    assert len(lines) == 1, f"{result.stdout}\n{result.stderr}"
    return json.loads(lines[0].split("positions ", 1)[1])


@pytest.mark.parametrize("kind", scaffold.SUPPORTED_KINDS)
def test_scaffold_node_opens_and_closes_a_position(kind, tmp_path):
    if shutil.which("node") is None or not NODE_ADDON.exists():
        pytest.skip("the Node addon is not built in this tree")
    package = tmp_path / "node_modules" / "@lrvx" / "lrvx"
    package.mkdir(parents=True)
    (package / "index.js").write_text(
        f"module.exports = require({json.dumps(str(REPO_ROOT / 'node'))});\n", encoding="utf-8")
    (tmp_path / "strategy.mjs").write_text(_code("node", kind), encoding="utf-8")
    (tmp_path / "run.mjs").write_text(
        NODE_DRIVER.replace("PRICES", json.dumps(PRICES)), encoding="utf-8")

    assert _positions(["node", "run.mjs"], tmp_path) == [0.01, 0]


@pytest.mark.parametrize("kind", scaffold.SUPPORTED_KINDS)
def test_scaffold_quickjs_opens_and_closes_a_position(kind, tmp_path):
    if not JS_RUNNER.exists():
        pytest.skip("lrvx_js_runner is not built in this tree")
    script = tmp_path / "strategy.js"
    script.write_text(
        _code("quickjs", kind) + QUICKJS_DRIVER.replace("PRICES", json.dumps(PRICES)),
        encoding="utf-8")

    assert _positions([str(JS_RUNNER), str(script)], REPO_ROOT) == [0.01, 0]
