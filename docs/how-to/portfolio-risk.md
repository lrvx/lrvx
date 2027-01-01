# Aggregate risk across strategies

Per-strategy daily-loss limits are common in trading frameworks. Portfolio-level caps that span strategies and accounts are commercial-only or homegrown. lrvx ships an open-source reference implementation in the C++ engine: a single-process, in-memory aggregator that combines PnL and exposure across N registered strategies, applies portfolio-level rules, and trips a kill switch when any rule is breached. The Python module `lrvx.portfolio_risk` drives the C++ `lrvx::risk::PortfolioRiskAggregator`.

Multi-process aggregation through shared state is a Phase 2 concern. The public API stays the same when that backend lands.

## Quick start

```python
from lrvx.portfolio_risk import (
    PortfolioRiskAggregator, RiskRules,
)

aggregator = PortfolioRiskAggregator(
    rules=RiskRules(
        max_drawdown_pct=0.20,
        max_daily_loss=10_000,
        max_gross_exposure=500_000,
    ),
    initial_equity=100_000,
    on_breach=my_kill_switch.activate,
)

aggregator.update(
    "ema-trend",
    realized_pnl=120.0, unrealized_pnl=-30.0, fees=2.50,
    gross_exposure=5_000.0, net_exposure=4_500.0, trade_count=12,
)

breach = aggregator.check_order(
    strategy="ema-trend", notional=2_500.0, side="buy",
)
if breach is not None:
    reject_order(breach.detail)
```

`fees` is what the strategy has paid, as a positive number, the way a backtest
reports `total_fees`. It lowers the PnL: the daily PnL here is
120.0 - 30.0 - 2.50 = 87.50. Add a rebate to `realized_pnl`. Negative `fees` are
refused with `ValueError` in Python and `std::invalid_argument` in C++, and the
strategy keeps its last good numbers.

Every number given to `update` has to be finite. A NaN or infinite value would
spread into every portfolio total and switch off every limit, so it is refused
before anything is written: `ValueError` in Python, `std::invalid_argument` in
C++. The strategy keeps its last good numbers. A PnL computed from a mark price that has not arrived
yet is the usual way to get one.

## The four rules

| Rule | Trips when |
|---|---|
| `max_drawdown_pct` | `(peak_equity - current_equity) / peak_equity` exceeds the threshold, a fraction: 0.20 is 20 percent. |
| `max_daily_loss` | Combined daily PnL (`realized_pnl + unrealized_pnl - fees`) across every strategy goes more negative than this. The sign you pass carries no meaning: `-10_000` and `10_000` both cap the loss at 10,000. |
| `max_gross_exposure` | Sum of `gross_exposure` across all strategies exceeds this cap. |
| `max_concentration_pct` | Any single strategy holds more than this share of total gross exposure, a fraction: 0.40 is 40 percent. Only fires when two or more strategies actually carry gross exposure. A registered row sitting at zero does not count, so one of a pair flattening out does not turn the other into "100% of gross". The largest of N shares is never below 1/N, so with two active strategies any cap under 0.50 trips at once. The rule is checked at every update, also while the strategies are still opening their positions one after another: a cap of 0.40 trips when the second one opens, even if four equal positions were planned. |

Each rule is independent. Setting any to `None` disables that rule. A rule set to NaN is refused when the aggregator is built, with `ValueError` in Python and `std::invalid_argument` in C++: it would never trip. So is a `max_drawdown_pct` or `max_concentration_pct` below 0, or of 1 and more: `20` is not read as 20 percent. (The `max_drawdown_pct` of a backtest result is in percent.) A breach on any rule trips the kill switch and fires the optional `on_breach` callback once.

### `max_drawdown_pct` needs a capital base

A drawdown is a fraction of something. `initial_equity` is that something, and
a `max_drawdown_pct` rule without a positive one raises `ValueError` in Python
and throws `std::invalid_argument` in C++. Pass the account's starting equity alongside the rule:

```python
from lrvx.portfolio_risk import PortfolioRiskAggregator, RiskRules

aggregator = PortfolioRiskAggregator(
    rules=RiskRules(max_drawdown_pct=0.20),
    initial_equity=100_000,
)
```

## Pre-trade gating

`check_order(strategy, notional, side)` inspects a candidate order against the current aggregate without mutating state. It returns either `None` (allowed) or a `Breach` describing why the order should be rejected. Use it from your `RiskManager` hook; it is cheap to call and thread-safe.

An active kill switch refuses everything. Below that, the gate applies all four
rules to any order that does not reduce risk, and lets risk-reducing orders
through untouched. The reason is in the returned `Breach`: log it there.
`snapshot()` lists only the rules that the present totals break. It does not show
an order that was refused because it would have gone over a cap, an
`invalid_order`, or `kill_switch_active`.

### How the gate decides an order reduces risk

`side` is `"buy"`, `"sell"` or `"reduce"`:

* `"reduce"` always counts as risk-reducing, whatever the book looks like. Use
  it when you know the order closes something and do not want to reason about
  direction.
* `"buy"`, `"sell"`, and `"reduce"` are accepted case-insensitively.
  Any other side returns an `invalid_order` breach; it is never interpreted as
  a buy.
* A non-finite `notional` (NaN or positive/negative infinity) also returns an
  `invalid_order` breach. The breach detail identifies the invalid input.
* `"buy"` and `"sell"` are read against the strategy's `net_exposure`. An order
  that shrinks `|net|` reduces risk.
* If you have never reported a `net_exposure` for that strategy, its gross
  exposure is read as a long position of that size. A `"sell"` below twice the
  gross reduces risk: it closes the position, in part or whole, or turns it into
  a smaller short. From twice the gross on it does not reduce risk, and it adds
  only the part above twice the gross: with a gross of 9,000, a sell of 19,500
  leaves a short of 10,500 and adds 1,500.

Feed `net_exposure` through `update` if you want direction handled precisely.
Without it the gate falls back to the gross heuristic above, which is right for
a strategy that only holds long positions and wrong for one that is short, or
long and short at once.

## Reading the aggregate

`snapshot()` returns a `PortfolioSnapshot` with totals, every per-strategy row (deep-copied so the caller can hold it past the snapshot lock), the current peak equity, the active drawdown, and the list of currently breached rules.

```python
snap = aggregator.snapshot()
print(snap.to_dict())
# {
#   "total_realized_pnl": ...,
#   "total_daily_pnl": ...,
#   "total_gross_exposure": ...,
#   "drawdown_pct": ...,
#   "kill_switch_active": ...,
#   "breaches": [{"rule": "...", "value": ..., "limit": ..., "detail": "..."}, ...],
#   "accounts": [...],
# }
```

The result of `to_dict()` can be written as JSON, so you can save it to a file or send it to your own dashboard to show the state of the whole portfolio.

## Retiring a strategy

`remove(name)` drops a strategy's row from the aggregate and
re-evaluates immediately. Use it when a strategy is stopped for the
session rather than leaving a stale row inflating gross exposure.

Re-evaluation is one-directional: it can raise peak equity and it can
trip the kill switch, but it never lowers peak equity and never
clears an already-active switch. Dropping the row that caused a
breach removes the breach from the next `snapshot()`, but trading
stays halted until `reset_kill_switch()`.

## After a breach

`reset_kill_switch()` is the explicit operator action that re-enables trading. The aggregator does not auto-reset; that is intentional. The next `update` re-evaluates and re-trips the switch if the underlying cause (drawdown, gross exposure, concentration) is still present, so resetting without addressing the cause buys you nothing. Read the breach detail, decide whether to flatten manually, and only then reset.

If `on_breach` is configured, the callback is considered handled only after it
returns normally. If it raises an exception, the aggregator logs the exception
with its traceback at error level and retains the breach payload passed to that
attempt. While the kill switch remains active, the next `update()` or
`remove()` retries the callback with the current breaches, or with the retained
payload when the current breach list is empty. The callback exception does not
propagate from `update()` or `remove()`. A successful return clears the
retained payload and prevents another callback for that kill-switch activation.
Calling `reset_kill_switch()` clears any retained retry payload.

Because a callback may fail after performing some side effects, make it
idempotent where possible. For example, a retry of a kill-switch callback
should tolerate orders that were already cancelled during an earlier attempt.

## Thread safety

Every public method takes the aggregator's internal lock. Update from inside `on_fill` callbacks, `check_order` from inside `RiskManager.preTradeCheck`, and `snapshot` from a background reporter thread; none of those need extra synchronization on the call site.

The optional `on_breach` callback runs after the native state update completes and
without holding the Python callback lock. The callback guard prevents overlapping
attempts until `reset_kill_switch()` is called. A reset during a slow callback
re-arms the callback, so a later update can start another attempt before the
earlier callback returns. Callbacks should therefore be safe to run concurrently
when a reset occurs. They still run inline on the thread that called `update()`
or `remove()`, so keep work bounded; enqueue slower work separately.

## What's not here

- **Multi-process aggregation.** Phase 1 is single-process. Phase 2 will plug in shared state (Redis, file-locked JSON, or a small RPC) without changing the public API.
- **Per-symbol concentration limits.** The current concentration rule is per-strategy. Per-symbol is a sensible follow-up when a real user hits the limitation.
- **Time-window PnL.** The aggregator carries the values you push in. If you want rolling 1-hour or week-to-date PnL, compute it in your update loop and feed it through one of the existing fields.
