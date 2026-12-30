# mlflow is not installed in CI. This stand-in keeps what lrvx.mlflow sends to it.
import contextlib
import sys
import types

runs, active = [], []


@contextlib.contextmanager
def start_run(run_name=None, nested=False):
    assert nested == bool(active), "mlflow: a run inside a run must be nested"
    run = types.SimpleNamespace(info=types.SimpleNamespace(run_id=f"run-{len(runs)}"),
                                name=run_name, metrics={}, params={}, tags={}, files=[])
    runs.append(run)
    active.append(run)
    yield run
    active.pop()


def log_artifact(path, artifact_path=None):
    assert pathlib.Path(path).stat().st_size
    active[-1].files.append(pathlib.Path(path).name)


sys.modules["mlflow"] = mlflow = types.ModuleType("mlflow")
mlflow.start_run = start_run
mlflow.log_artifact = log_artifact
mlflow.log_params = lambda params: active[-1].params.update(params)
mlflow.log_metric = lambda key, value: active[-1].metrics.update({key: value})
mlflow.set_tag = lambda key, value: active[-1].tags.update({key: value})
mlflow.set_tags = lambda tags: active[-1].tags.update(tags)
mlflow.set_experiment = lambda name: None
mlflow.set_tracking_uri = lambda uri: setattr(mlflow, "uri", uri)

given_csv("btcusdt_1m.csv")
pathlib.Path("debug_plot.png").write_bytes(b"png")


class MyStrategy(lrvx.Strategy):
    def __init__(self, symbols, fast=10, slow=30):
        super().__init__(symbols)
        self.fast, self.slow = lrvx.SMA(int(fast)), lrvx.SMA(int(slow))

    def on_trade(self, ctx, trade):
        fast, slow = self.fast.update(trade.price), self.slow.update(trade.price)
        if slow is None:
            return
        if fast > slow and ctx.is_flat():
            self.market_buy(0.01)
        elif fast < slow and ctx.is_long():
            self.close_position()


def cell_stats(params):
    registry = lrvx.SymbolRegistry()
    btc = registry.add_symbol("exchange", "BTCUSDT", tick_size=0.01)
    runner = lrvx.BacktestRunner(registry, 0.0004, 10_000.0)
    runner.set_strategy(MyStrategy([btc], *params))
    return runner.run_csv("btcusdt_1m.csv", symbol="BTCUSDT")


grid = lrvx.GridSearch()
grid.add_axis([5, 10])
grid.add_axis([20, 30])
grid.set_factory(cell_stats)


def the_run_is_logged():
    run = runs[-1]
    assert run.metrics["total_trades"] > 0 and run.params["fast"] == "10"
    assert {"equity_curve.csv", "trades.csv"} <= set(run.files)


def every_cell_is_logged():
    parent, *cells = runs[-5:]
    assert parent.name == "grid-2025-01"
    assert [c.params["slow"] for c in cells] == ["20.0", "30.0"] * 2
    assert all(c.metrics["total_trades"] > 0 for c in cells)


def tracked_at(uri):
    def check():
        assert mlflow.uri == uri and runs[-1].metrics["total_trades"] > 0
    return check


AFTER = {
    'print(f"logged as run {run_id}")': the_run_is_logged,
    'run.log_artifact("debug_plot.png")': the_run_is_logged,
    'tracking_uri="http://localhost:5000",': tracked_at("http://localhost:5000"),
    'tracking_uri="sqlite:///mlflow.db",': tracked_at("sqlite:///mlflow.db"),
    "results = grid.run()  # list of {index, params, stats}": every_cell_is_logged,
}
