"""None in place of a strategy or a symbol registry is a TypeError.

A function that builds the strategy and forgets to return it hands None to the
runner. That used to end the process with a segmentation fault, so each call
runs in a process of its own.
"""
from __future__ import annotations

import subprocess
import sys

import pytest

SETUP = """
import lrvx

registry = lrvx.SymbolRegistry()
registry.add_symbol("t", "A", tick_size=0.01)


class Quiet(lrvx.Strategy):
    pass


def runner(**kw):
    return lrvx.Runner(registry, lambda signal: None, **kw)


def refused(call):
    try:
        call()
    except TypeError:
        return
    raise SystemExit("no TypeError")

"""

CALLS = {
    "Runner": "refused(lambda: lrvx.Runner(None, lambda signal: None))",
    "Runner threaded": "refused(lambda: lrvx.Runner(None, lambda signal: None, threaded=True))",
    "BacktestRunner": "refused(lambda: lrvx.BacktestRunner(None, 0.0, 1000.0))",
    "WalkForwardRunner": "refused(lambda: lrvx.WalkForwardRunner(None, train_size=2, test_size=1))",
    "add_strategy": "refused(lambda: runner().add_strategy(None))",
    "add_strategy threaded": "refused(lambda: runner(threaded=True).add_strategy(None))",
    "set_strategy": "refused(lambda: lrvx.BacktestRunner(registry, 0.0, 1000.0).set_strategy(None))",
    "replace_strategy": """
heard = []


class Listening(lrvx.Strategy):
    def on_trade(self, ctx, trade):
        heard.append(trade.price)

    def on_stop(self):
        heard.append("stopped")


r = runner()
r.add_strategy(Listening([1]))
r.start()
refused(lambda: r.replace_strategy(0, None))
r.on_trade(1, 100.0, 1.0, True)
assert heard == [100.0], heard
r.stop()
""",
}


@pytest.mark.parametrize("call", CALLS.values(), ids=CALLS.keys())
def test_none_is_a_type_error(call):
    done = subprocess.run([sys.executable, "-c", SETUP + call],
                          capture_output=True, text=True, timeout=60)
    assert done.returncode == 0, (done.returncode, done.stderr[-2000:])
