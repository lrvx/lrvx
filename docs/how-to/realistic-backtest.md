# Realistic backtest in one call

Start every new backtest from a venue-typed factory. One call
wires the executor, the cross-margin account, the liquidation
engine, the fee schedule, the funding schedule, the rate-limit
policy, and the venue-availability hook to venue-realistic
defaults.

```python
import lrvx

stack = lrvx.VenueStack.binance_um_futures(
    account_id=42, equity=10_000.0)

acct = stack.account()
liq = stack.liquidation()
fees = stack.fees()
funding = stack.funding()
exec_ = stack.executor()
```

## Available venues

| Factory                       | Liquidation profile        | Funding | Fees                  |
| ----------------------------- | -------------------------- | ------- | --------------------- |
| `binance_um_futures`          | Binance UM (Binance ADL)   | 8h      | 10-tier VIP ladder    |
| `bybit_linear`                | Bybit linear (Bybit ADL)   | 8h      | 6-tier VIP ladder     |
| `okx_swap`                    | OKX swap (PnlRatio ADL)    | 8h      | 4-tier VIP ladder     |
| `deribit`                     | Bybit linear (Bybit ADL)   | 8h      | LV1 maker rebate path |

The `deribit` row carries two placeholders: there is no
deribit-specific `FundingSchedule` or `LiquidationEngine` profile
yet, so the factory wires `FundingSchedule::binance_um_futures()`
(8h) and `LiquidationEngine::bybit_linear()`. Fees, rate limits, and
the `pro_rata_with_fifo` queue model are deribit-specific. Override
the funding and liquidation components if the placeholders matter
for your research.

String dispatch via `VenueStack.from_venue("binance", account_id,
equity)` is also available for codegen / agents that pick the
venue programmatically.

## Drive the stack

The factory returns a fully-wired stack. From there:

```python
# Open one or more positions on the cross-margin account.
acct.open_position(symbol=BTC, quantity=5.0, entry_price=50_000.0)

# On every tick of the strategy loop:
#   1) move the stack's clock to the time of the tick. The rate limits
#      count orders per time window on this clock.
#   2) give the executor the price. The engine closes a liquidated
#      position with a market order through it, and an executor that
#      has never seen a price cannot fill one.
#   3) update marks (one per symbol you hold; the engine sets the
#      mark for the called symbol automatically).
#   4) run the liquidation walk.
stack.clock().advance_to(now)
exec_.on_bar(BTC, 48_000.0)
acct.set_mark(BTC, 48_000.0)
outcome = liq.on_mark(BTC, 48_000.0)
if outcome["liquidations_count"] > 0:
    print("liquidated:", outcome["liquidated"])

# Multi-symbol: on_marks updates every attached account's mark for
# each (symbol, price) pair atomically, then walks liquidations once
# per symbol. Same aggregated outcome dict. The executor still
# needs its own price for each symbol.
exec_.on_bar(BTC, 48_000.0)
exec_.on_bar(ETH, 2_900.0)
outcome = liq.on_marks([(BTC, 48_000.0), (ETH, 2_900.0)], ts_ns=now)

# Record fills through the fee schedule so the 30-day VIP tier
# tracks correctly (FeeSchedule reads aggregate notional from the
# account when bound — which the factory does for you).
fees.record_fill(ts_ns=now, notional=100_000.0)
fee_paid = fees.fee_for(ts_ns=now, notional=100_000.0, is_maker=False)
```

Skip step 1 and the clock stays at 0, so every order falls into the same
rate-limit window. On the Binance stack nothing fills after the first 50
orders, and the closing order of a liquidation is refused too.

Skip step 2 and nothing is ever liquidated: the closing order gets no
fill, the position stays open and `liquidations_count` is 0 however far
the mark has fallen. The other way out is `liq.set_executor(None)`,
which makes the engine close at the mark plus the profile's slippage
and ask no executor.

## Why this is the default

There is no useful "unrealistic" backtest — omitting fees, funding,
liquidation, queue model, ack latency, or rate limits silently
produces optimistic numbers that do not survive contact with the
live venue. The bare `SimulatedExecutor()` constructor stays
available for unit tests of the executor itself, but research
backtests always go through a venue factory.

## Attach a VenueStack to BacktestRunner

The examples above drive a `VenueStack` standalone: your own loop
calls `acct.open_position`, `liq.on_mark`, `fees.record_fill`, and so
on directly. `BacktestRunner` can do that for you, inside a replay:

```python
stack = lrvx.VenueStack.binance_um_futures(
    account_id=42, equity=10_000.0)

runner = lrvx.BacktestRunner(registry)
runner.set_strategy(my_strategy)
runner.set_venue_stack(stack)

stats = runner.run_csv("btcusdt.csv", "BTCUSDT")
```

Once `set_venue_stack` is called, `run_csv` / `run_bars` /
`run_tape(s)` feed the stack's own executor instead of the
built-in one, so fills come from the venue's fill mechanics — queue
model and depth, iceberg refresh latency, venue availability, and
rate limits — rather than an instant-fill assumption. Fees come from
the stack's `FeeSchedule` as well: each fill is billed at the tier
the account's 30-day notional resolves to, with the fill's
maker/taker flag picking the side, instead of the flat `fee_rate`.
Pass `None` to revert to the built-in executor.

### Liquidation in a replay

The run keeps the stack's account. It starts flat with the account's
equity, books every fill and fee there, pays funding, and liquidates
the account when it goes under water. The strategy only trades:

```python
--8<-- "examples/python_venue_stack_liquidation.py"
```

The stats and the account show the same numbers. On top of the usual
keys the stats hold `total_funding`, `liquidations` and `covered_loss`:

```
net_pnl = total_pnl - total_fees + total_funding + covered_loss
```

**Capital.** The run starts with the account's equity. Leave
`initial_capital` out of the runner: a number that differs from the
equity raises `ValueError`.

**Funding.** The rates come from `stack.funding()`. The canned venues
come with a rate of 0, so funding is 0 until you set one with
`set_constant_rate` or load a tape of rates. A payment uses the position
held before the record of that moment and the last price of the symbol.
`runner.funding_payments()` lists every payment.

**Liquidation.** The account is checked after each record, before the
strategy sees it. Under water, all open orders of the run are canceled
and the engine closes the position with a market order. With several
positions it closes the one with the biggest loss first, and goes on
only while the account is still under water. Orders sent since the last
closing order are canceled before the next one. The cancels and the
closings reach the strategy as ordinary order events. On bars the closing order trades at
the first price of the way (open, low, high, close) at which the account
is under water, not at the low. When several symbols are held, bars do
not say which low came first, so the account is checked at the closes.
The closing order is the venue's own: order latency does not delay it, an
outage that only stops submits does not hold it, and it never closes more
than is held. While the venue is down nothing is liquidated.

**Loss beyond the balance.** The insurance fund and auto-deleveraging
pay it, and the account stays at 0. The stats show the sum as
`covered_loss`.

**Reruns.** Each run starts from what the stack was before the last one:
the balance and the insurance fund go back, positions are cleared. A
balance or fund that you set between two runs is the new start.

### Keep the account yourself

`runner.set_venue_stack(stack, track_account=False)` uses the stack's
fills and fees alone. The account stays as you left it, and funding and
liquidation run only when your strategy calls `funding.tick(...)` and
`liq.on_mark(...)` and writes its fills to the account. The runner's
stats know nothing of either then.

With `track_account=True` the account belongs to the run. A strategy
that writes to it stops the run with a `RuntimeError`. A run also
refuses an account on isolated margin and one that holds a position you
opened.

`BacktestRunner.set_executor(...)` refuses a bare venue executor
(`lrvx.VenueExecutor`) with a pointer back to this page: the executor
alone does not carry the clock the runner has to advance to make ack
latency and queue timing progress, so `set_venue_stack(stack)` — which
hands over the whole stack — is the only supported path.

In C++ the same attach is `runner.setVenueStack(&stack)`, or
`runner.setVenueStack(&stack, /*trackAccount=*/false)`.

## Custom venues / overrides

The factory wires defaults. Each accessor returns the live
component, so mutations after construction stick:

```python
# Switch ADL ranking strategy.
stack.liquidation().set_adl_ranking("position_size")
# Lower insurance fund to test cascade behaviour.
stack.liquidation().set_insurance_fund_capital(1_000.0)
# Override the placeholder funding rate.
stack.funding().set_constant_rate(0.0001)
```

`stack.executor()` returns a `VenueExecutor`, not a
`SimulatedExecutor`. Its full surface is `submit_order`,
`cancel_order`, `cancel_all`, `on_bar`, `on_trade`, `on_trade_qty`,
`fills_list`, `fill_count`, `set_rate_limit_policy`,
`clear_rate_limit_policy`, and `set_venue_availability`. The queue,
slippage, iceberg, latency, and STP knobs are fixed by the factory
and are not reachable through it — build a `SimulatedExecutor`
directly (or use `assemble_custom_venue` below) when you need them.

## Fully custom venue

For venues outside the canned set — or configurations where one
subsystem (fees, funding cadence, MM ladder) needs full
replacement rather than tuning — `assemble_custom_venue` wires
user-built subsystems into a venue-stack-shaped bundle:

```python
import lrvx

acct = lrvx.Account(account_id=42, equity=10_000)
fees = lrvx.FeeSchedule()
fees.add_tier(0, 1.0, 3.0)
fees.add_tier(50_000, 0.5, 2.5)
# 4h cadence; interval is fixed at construction, there is no setter.
funding = lrvx.FundingSchedule.constant(4 * 3600 * 1_000_000_000, 0.0)
liq = lrvx.LiquidationEngine()
liq.add_tier(0.0, 0.004)
rate_limits = lrvx.RateLimitPolicy()
rate_limits.add_bucket("trading", 1_000_000_000, 50)

custom = lrvx.assemble_custom_venue(
    account=acct, fees=fees, funding=funding, liquidation=liq,
    rate_limits=rate_limits, venue_name="my_exchange",
)
# custom.executor(), custom.account(), custom.liquidation(), ...
```

The helper:

- Creates a fresh executor and installs the rate limits + venue
  availability on it
- Binds fees to the account so 30d notional aggregates correctly
- Attaches the account to liquidation and routes liquidation
  orders through the executor

`CustomVenue` mirrors most of `VenueStack`'s accessors
(`.executor()`, `.account()`, `.fees()`, `.funding()`,
`.liquidation()`) but is not a drop-in replacement: it has no
`.clock()`, its availability accessor is `.venue_availability()`
rather than `.venue()`, and `.executor()` hands back a
`SimulatedExecutor` rather than a stack-owned `VenueExecutor`.

It also takes `queue_model` / `queue_depth` (default `"full"` / 8,
matching the built-in presets). Passing `"none"` models no queue: a
resting order fills as soon as the price reaches it, ahead of everyone
who was there before.

The C++ escape hatch is `VenueStack::assemble(AssembleArgs&&)`.

## See also

- [Cross-margin accounts](cross-margin.md) — Account API details
- [Liquidation and ADL](liquidation-and-adl.md) — engine internals
- [Perpetual funding](perpetual-funding.md) — funding tape options
- [Rate limits](rate-limits.md) — per-endpoint budgets
- [Venue downtime](venue-downtime.md) — outage policies
