# Log a backtest to MLflow

`lrvx.mlflow` writes lrvx backtest output into [MLflow](https://mlflow.org)
runs so they show up in the MLflow UI. `mlflow` is an optional
dependency:

```bash
pip install mlflow
```

## One-shot logging

Run a backtest, then log it.

```python
import lrvx
from lrvx import mlflow as lrvx_mlflow

registry = lrvx.SymbolRegistry()
btc = registry.add_symbol("exchange", "BTCUSDT", tick_size=0.01)

bt = lrvx.BacktestRunner(registry, fee_rate=0.0004, initial_capital=10_000)
bt.set_strategy(MyStrategy([btc]))
stats = bt.run_csv("btcusdt_1m.csv", symbol="BTCUSDT")

run_id = lrvx_mlflow.log_backtest(
    stats=stats,
    equity_curve=bt.equity_curve(),
    trades=bt.trades(),
    params={"fast": 10, "slow": 30, "fee": 0.0004},
    run_name="sma-crossover-2025-01",
    experiment="my-strategy",
)
print(f"logged as run {run_id}")
```

What ends up where:

| Source | MLflow field |
|---|---|
| Finite numbers from `BacktestRunner`, including `total_pnl`, `total_fees` and `final_equity` | `metrics` |
| Finite numbers under the additional names `expectancy`, `gross_pnl`, `fees_paid`, `avg_win`, `avg_loss`, `avg_trade_duration_seconds`, `longest_win_streak` and `longest_loss_streak` | `metrics` |
| Other stats, including booleans, NaN, infinities and unrecognized keys | `tags` |
| `params` | `params` |
| `equity_curve` | `equity_curve.csv` artifact, plus `equity_curve.png` when matplotlib is installed |
| `trades` | `trades.csv` artifact |
| `html_report` (path to a file) | the file attached as an artifact |
| `tags` | run tags |

`equity_curve` and `trades` take what `bt.equity_curve()` and `bt.trades()`
return, a dict of columns. A list of dicts, one per row, works too. When
there are no rows, no artifact is written.

NaN and Inf are not valid MLflow metrics. The integration records
them as tag strings instead so the value is still visible in the UI.

## Context-manager flow

`log_to_mlflow` opens a run, yields a logger, and closes the run on
block exit. Use it when you want extra params, tags, or artifacts in
the same run.

```python
with lrvx_mlflow.log_to_mlflow(
    run_name="grid-cell-fast=10-slow=30",
    experiment="my-strategy",
) as run:
    run.log_params({"fast": 10, "slow": 30})
    run.log_tags({"data": "btcusdt_1m_2024Q4"})
    # A new object: the old one still holds the state of the first run.
    bt.set_strategy(MyStrategy([btc]))
    stats = bt.run_csv("btcusdt_1m.csv", symbol="BTCUSDT")
    run.log_backtest(
        stats=stats,
        equity_curve=bt.equity_curve(),
        trades=bt.trades(),
    )
    run.log_artifact("debug_plot.png")
```

The yielded `run.run_id` is the MLflow run ID — pass it on if you
need to nest other work under this run.

## Pointing at a tracking server

The default tracking URI is whatever `mlflow.get_tracking_uri()`
already returns, which honours the `MLFLOW_TRACKING_URI` env var and
any prior `mlflow.set_tracking_uri(...)` call.

Inline override:

```python
lrvx_mlflow.log_backtest(
    stats=stats,
    tracking_uri="http://localhost:5000",
    experiment="my-strategy",
)
```

Local SQLite file (no server):

```bash
mlflow ui --backend-store-uri sqlite:///mlflow.db
```

```python
lrvx_mlflow.log_backtest(
    stats=stats,
    tracking_uri="sqlite:///mlflow.db",
    experiment="my-strategy",
)
```

Instead of passing `tracking_uri`, you can
`export MLFLOW_TRACKING_URI=sqlite:///mlflow.db` before running the script.
The path is relative, so run the script and `mlflow ui` in the same directory.
The UI at <http://localhost:5000> picks the runs up.

## Use it inside a grid search

`GridSearch` returns one stats dict per parameter cell. Wrap the
sweep in a parent run and each cell in a nested child run:

```python
import lrvx
from lrvx import mlflow as lrvx_mlflow

with lrvx_mlflow.log_to_mlflow(run_name="grid-2025-01",
                               experiment="my-strategy") as parent:
    parent.log_params({"data": "btcusdt_1m_2024Q4"})

    results = grid.run()  # list of {index, params, stats}
    for cell in results:
        with lrvx_mlflow.log_to_mlflow(
            run_name=f"cell-{cell['params']}",
            experiment="my-strategy",
            nested=True,
        ) as child:
            child.log_backtest(
                stats=cell["stats"],
                # cell["params"] is a list, in the order of the axes
                params=dict(zip(("fast", "slow"), cell["params"])),
            )
```

The UI groups the children under the parent, so a 64-cell grid is
one row with a chevron instead of 64 separate rows.
