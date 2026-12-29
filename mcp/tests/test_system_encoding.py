"""The MCP server reads and writes UTF-8, whatever the system encoding is.

Each case runs in a separate process with the encoding of the system set to
ASCII. On Windows the same files are read in cp932, gbk or cp1252.
"""
from __future__ import annotations

import json
import os
import subprocess
import sys
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
_BUILD_PY = REPO_ROOT / "build" / "python"

try:
    import lrvx.dex  # noqa: F401
    HAS_LRVX = True
except ImportError:
    HAS_LRVX = False


def _run(code: str, cwd: Path) -> str:
    paths = [str(REPO_ROOT / "mcp"), str(_BUILD_PY), *(p for p in sys.path if p)]
    env = {
        **os.environ,
        "LC_ALL": "C",
        "PYTHONUTF8": "0",
        "PYTHONCOERCECLOCALE": "0",
        "PYTHONPATH": os.pathsep.join(paths),
    }
    result = subprocess.run(
        [sys.executable, "-c", code], cwd=cwd, env=env, capture_output=True, text=True,
    )
    assert result.returncode == 0, result.stderr
    return result.stdout


@pytest.mark.parametrize("call", [
    "indicators.list_indicators()",
    "events.explain_event('TradeData')",
    "lookup.lookup_symbol('EMA')",
    "errors.lookup_error_code('E_DATA_001')",
    "examples.get_example('backtest')",
])
def test_tool_reads_utf8(call, tmp_path):
    out = _run(
        f"from lrvx_mcp.tools import errors, events, examples, indicators, lookup\n"
        f"print(ascii({call}))",
        tmp_path,
    )
    assert out.strip()


def test_init_keeps_other_servers(tmp_path):
    config = tmp_path / ".mcp.json"
    name = "\u0424 \u2014 server"
    config.write_text(
        json.dumps({"mcpServers": {name: {"command": "x"}}}, ensure_ascii=False),
        encoding="utf-8",
    )
    _run("import sys\nfrom lrvx_mcp.cli import main\nsys.exit(main(['init']))", tmp_path)
    servers = json.loads(config.read_text(encoding="utf-8"))["mcpServers"]
    assert set(servers) == {name, "lrvx"}


def _run_backtest(strategy: str, cwd: Path) -> str:
    dataset = REPO_ROOT / "docs" / "examples" / "data" / "btcusdt_1m.csv"
    return _run(
        f"from lrvx_mcp.tools import runtime\n"
        f"print(ascii(runtime.run_backtest(strategy_code={ascii(strategy)}, "
        f"dataset_path={str(dataset)!r}, wall_timeout_s=30)))",
        cwd,
    )


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_run_backtest_takes_a_comment_in_russian(tmp_path):
    strategy = (
        "import lrvx\n"
        "# \u041f\u0440\u043e\u0441\u0442\u0430\u044f "
        "\u0441\u0442\u0440\u0430\u0442\u0435\u0433\u0438\u044f\n"
        "class S(lrvx.Strategy):\n"
        "    def on_trade(self, ctx, trade):\n"
        "        pass\n"
        "STRATEGY = S\n"
    )
    out = _run_backtest(strategy, tmp_path)
    assert "run_backtest: OK" in out, out


@pytest.mark.skipif(not HAS_LRVX, reason="lrvx not importable")
def test_run_backtest_reports_an_exception_in_russian(tmp_path):
    message = "\u041e\u0448\u0438\u0431\u043a\u0430 \u0410"
    strategy = (
        "import lrvx\n"
        "class S(lrvx.Strategy):\n"
        "    def on_bar(self, ctx, bar):\n"
        f"        raise ValueError({message!r})\n"
        "STRATEGY = S\n"
    )
    out = _run_backtest(strategy, tmp_path)
    assert out.startswith("'# run_backtest:"), out
