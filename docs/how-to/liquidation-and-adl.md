# Model liquidation cascades, insurance fund, and ADL

A real perpetual venue has a three-step liquidation pipeline:

1. **Liquidation engine** takes over the underwater position at the
   bankruptcy price and walks the book to close it.
2. If the close generates a loss the trader's posted equity cannot
   cover, the **insurance fund** absorbs the deficit.
3. If the fund is depleted, **ADL** (auto-deleveraging) activates:
   profitable opposite-side traders are force-closed at the
   bankruptcy price, ranked by their PnL ratio.

lrvx's default backtest has no liquidation step. `BacktestRunner`
books positions and PnL from fills and never checks margin, so a
position stays open through any adverse move, however far past its
maintenance margin, and a plain run cannot tell whether a portfolio
survives a 5% adverse move or cascades into a -8% liquidation.
`LiquidationEngine` models the full pipeline. The replay loop does not
call it: the strategy or harness feeds it marks (`on_mark` /
`on_marks`) as the run advances.

## Configure

A worked example (Python):

```python
--8<-- "examples/python_liquidation_engine.py"
```

=== "Python"

    ```python
    import lrvx

    eng = lrvx.LiquidationEngine()
    eng.add_tier(min_notional=0,         mm_fraction=0.005)
    eng.add_tier(min_notional=250_000,   mm_fraction=0.01)
    eng.add_tier(min_notional=1_000_000, mm_fraction=0.025)
    eng.set_insurance_fund_capital(10_000_000)
    eng.set_adl_enabled(True)

    # Open a 5 BTC long at 50k, equity 1000 USDT.
    eng.open_position(account_id=42, symbol=1, quantity=5.0,
                       entry_price=50_000.0, equity=1000.0)

    # On each tick, feed the new mark price.
    outcome = eng.on_mark(symbol=1, mark_price=49_500.0)
    if outcome["liquidated"]:
        print("liquidated:", outcome["liquidated"])
    ```

=== "TypeScript (Node)"

    ```typescript
    import { LiquidationEngine } from "@lrvx/lrvx";

    const eng = new LiquidationEngine();
    eng.addTier(0, 0.005);
    eng.addTier(250_000, 0.01);
    eng.setInsuranceFundCapital(10_000_000);
    eng.setAdlEnabled(true);

    eng.openPosition(42, 1, 5.0, 50_000.0, 1000.0);
    const liquidated = eng.onMark(1, 49_500.0);
    ```

=== "TypeScript (QuickJS)"

    ```typescript
    const eng = __lrvx_liquidation_engine_create();
    __lrvx_liquidation_engine_add_tier(eng, 0, 0.005);
    __lrvx_liquidation_engine_set_insurance_fund_capital(eng, 10_000_000);
    __lrvx_liquidation_engine_open_position(eng, 42, 1, 5.0, 50000.0, 1000.0);
    const n = __lrvx_liquidation_engine_on_mark(eng, 1, 49500.0);
    ```

=== "Codon"

    ```python
    from lrvx.backtest import LiquidationEngine

    eng = LiquidationEngine()
    eng.add_tier(0.0, 0.005)
    eng.set_insurance_fund_capital(10_000_000.0)
    eng.open_position(42, 1, 5.0, 50000.0, 1000.0)
    n = eng.on_mark(1, 49500.0)
    ```

=== "C"

    ```c
    LrvxLiquidationEngineHandle eng = lrvx_liquidation_engine_create();
    lrvx_liquidation_engine_add_tier(eng, 0.0, 0.005);
    lrvx_liquidation_engine_set_insurance_fund_capital(eng, 10000000.0);
    lrvx_liquidation_engine_open_position(eng, 42, 1, 5.0, 50000.0, 1000.0);
    uint32_t n = lrvx_liquidation_engine_on_mark(eng, 1, 49500.0);
    ```

## Multi-symbol marks in one step

`on_mark` walks one symbol. For a cross-margin account holding
several symbols, updating them one at a time means the walk for the
first symbol runs against stale marks for the rest.
`on_marks(marks, ts_ns=0)` takes a sequence of `(symbol, price)`
pairs, updates every attached account's mark for all of them
atomically, then walks liquidations once per symbol. The return
shape is the same aggregated outcome dict.

=== "Python"

    ```python
    outcome = eng.on_marks([(1, 49_500.0), (2, 2_900.0)], ts_ns=now_ns)
    ```

## Fill price of a liquidation

`set_liquidation_slippage_bps(bps)` sets how far through the mark a
forced close is assumed to fill (default 25 bps). It applies only
when no executor is attached; with `set_executor(...)` the closeout
routes through the executor as a market order and takes that
executor's fill price instead. The canned profiles override the
default: 15 bps for `binance_um_futures`, 20 bps for `bybit_linear`
and `okx_swap`.

## Canned profiles

| Profile               | Tiers | Insurance fund cap | Slippage |
|-----------------------|-------|--------------------|----------|
| `binance_um_futures`  | 6     | 900M USDT          | 15 bps   |
| `bybit_linear`        | 4     | 100M USDT          | 20 bps   |
| `okx_swap`            | 3     | 150M USDT          | 20 bps   |

Numbers approximate the published values; tune for your engagement.

## What the engine does on each tick

For every open position on the symbol being marked:

1. Compute notional = `|quantity| * mark_price` and resolve the
   maintenance-margin rate from the tier ladder.
2. If `equity + unrealized_PnL < notional * mm_fraction`, the
   position is liquidated: at `mark * (1 - sign(qty) * slippage_bps/10000)`,
   or by a market order when an
   [executor is attached](#integrate-with-the-order-book).
3. Compute realized loss vs entry; the deficit beyond posted equity is
   added up by contract and side.
4. Insurance fund pays as much of the total deficit as it can. When it is
   short, every contract and side gets its share.
5. If `adl_enabled` and a deficit remains, rank the profitable positions
   on the opposite side of that contract by the configured **ADL ranking
   strategy** (default PnL ratio) and force-close from the top until the
   deficit is absorbed. A deficit left by longs is never paid by other
   longs: when no position on the opposite side is in profit, the rest
   stays unpaid.

## ADL ranking strategies

Real venues compute the ADL queue with different formulas; pick the
one that matches the venue being modeled. Each canned profile sets
the strategy its venue actually uses.

| Strategy        | Formula                            | Used by                |
|-----------------|------------------------------------|------------------------|
| `pnl_ratio`     | `upnl / equity`                    | default; OKX preset    |
| `binance`       | `upnl × leverage` (lev = notional/equity) | Binance UM preset |
| `bybit`         | same as `binance` (alias)          | Bybit linear preset    |
| `position_size` | `|quantity|`                       | small DEX perps        |

Higher score = closer to the front of the ADL queue. Set via
`set_adl_ranking(...)` with a string name or the `AdlRanking` enum:

=== "Python"

    ```python
    liq.set_adl_ranking("binance")
    # or
    liq.set_adl_ranking(lrvx.AdlRanking.PositionSize)
    ```

=== "TypeScript (Node)"

    ```typescript
    liq.setAdlRanking("position_size");
    // or numeric: 0=pnl_ratio, 1=binance, 2=bybit, 3=position_size
    ```

Cumulative counters track liquidations / insurance payments / ADL
closeouts across the engine's lifetime.

## Cascade modelling

To reproduce a flash-crash cascade:

1. Open a portfolio of leveraged positions at various entry prices
   and equity levels.
2. Step the mark price down (or up) in small increments, calling
   `on_mark` each step.
3. Watch the cumulative counters: each tick that liquidates
   positions feeds back into the next as the insurance fund drains
   and ADL activates.

## Integrate with the order book

By default the engine closes underwater positions at a flat-bps
slippage from the mark — fine for portfolio-level research, but
the close price ignores the actual book depth.

Attach a `SimulatedExecutor` to route liquidation orders through
the matching engine. The liquidation becomes a real market order
that consumes book liquidity, pays venue fees, and samples
configured latency:

=== "Python"

    ```python
    exec = lrvx.SimulatedExecutor()
    # ... set up book updates, fees, latency on exec ...
    liq = lrvx.LiquidationEngine.binance_um_futures()
    liq.set_executor(exec)  # detach: pass None
    ```

=== "TypeScript (Node)"

    ```typescript
    const exec = new SimulatedExecutor();
    const liq = new LiquidationEngine();
    liq.loadProfile("binance_um_futures");
    liq.setExecutor(exec);
    ```

With an executor attached, the close price is what the order traded
at instead of a flat-bps haircut. A position has one liquidation order
at a time:

- While the order waits, for its latency, for a market or for the end
  of an outage, no other is sent.
- What it traded is booked by the next `on_mark` of the symbol, even
  when the position is above its margin again by then. `liquidated` and
  the counters report it there. Without a latency that is the call that
  sent the order; with one, keep feeding marks after the last fill.
- When the order ended and left a part of the position, the next
  `on_mark` that finds the rest under water sends another.
- When the position is gone, closed by you or by ADL, the order is
  canceled.
- A cross-margin account has one order for all its legs. The next leg is
  closed after the first one is booked and the account is checked again.

`reset()` of the executor, or another executor, starts afresh: orders
sent before are forgotten and what they traded is not booked.

Detach by passing `None` / `null`; engine falls back to flat-bps
behaviour.

## Mark-impact feedback and intra-tick cascades

When liquidation orders walk a thin book, the realized close-price
drifts away from the tape mark. On real venues that drift feeds
back into the mark-price formula and can underwater positions that
were healthy at the tape input. The engine models this via
`set_mark_impact_model`:

=== "Python"

    ```python
    liq.set_executor(exec)
    liq.set_mark_impact_model("book_anchored", weight=0.3)
    liq.set_max_cascade_depth(5)
    ```

=== "TypeScript"

    ```typescript
    liq.setExecutor(exec);
    liq.setMarkImpactModel("book_anchored", 0.3);
    liq.setMaxCascadeDepth(5);
    ```

| Model           | Formula                                          | Notes                                         |
| --------------- | ------------------------------------------------ | --------------------------------------------- |
| `none`          | mark = tape input                                | Default. No feedback.         |
| `book_anchored` | mark = (1 − w) · tape + w · book_mid             | Matches Binance's index/mark blend.           |
| `book_only`     | mark = book_mid                                  | Worst-case cascade test; falls back to tape when the book mid is unavailable. |

After each liquidation round the engine queries the executor's
post-fill `book_mid_price(symbol)`, recomputes the mark per the
selected model, and re-runs maintenance-margin checks. If new
positions go underwater, the engine cascades within the same
`on_mark` call up to `max_cascade_depth` rounds (default 5). Set
the depth to `0` to disable cascading; without an executor the
model is a no-op (no book mid available).

The per-round count is recorded in `cascade_sizes_per_tick`, so
distribution-level reports can separate first-order from
second-order liquidations.

## Cross-margin accounts

For account-level cross-margin (the real-world default on most
prop accounts), attach a [`lrvx.Account`](cross-margin.md) so the
engine walks aggregate equity + uPnL across all symbols and closes
the worst-PnL leg first when underwater.

=== "Python"

    ```python
    acct = lrvx.Account(account_id=42, equity=10_000.0)
    acct.open_position(1, 5.0, 50_000.0)
    acct.open_position(2, -30.0, 3_000.0)

    liq = lrvx.LiquidationEngine.binance_um_futures()
    liq.attach_account(acct)
    ```

=== "TypeScript"

    ```typescript
    const acct = new lrvx.Account(42, 10_000);
    acct.openPosition(1, 5.0, 50_000);
    acct.openPosition(2, -30.0, 3_000);
    liq.attachAccount(acct);
    ```

A cross-margin account has a deficit when the engine closed its last
leg and the balance is below zero. While the account holds another leg
nobody pays: the profit of that leg may cover the balance. Long options
are paid for up front, so they are never closed and do not count as a
leg here.

The deficit belongs to the contracts whose closing lost money since the
account was last above its margin, in proportion to those losses. It
goes through the same two steps as the deficit of an orphan position:

1. Insurance fund covers what it can.
2. If `set_adl_enabled(True)` and a residual remains, ADL runs for each
   of those contracts at its own mark. It scans every profitable
   position on the opposite side of the contract **across every attached
   account plus the orphan position book**, ranks them by the
   configured `AdlRanking`, and force-closes from the top until the
   deficit is absorbed. The gain above the bankruptcy price, and the
   posted margin of an isolated leg, go to the balance of the account
   that held the position.

A leg that was never marked is valued, and closed, at its entry price.
An account whose legs you closed yourself keeps its balance, below zero
too: the engine settles only what it closed.

See [Cross-margin accounts](cross-margin.md) for the full guide.

## Notes

- The engine is per-venue (per-margin-pool). For cross-margin or
  multi-asset accounts, instantiate one engine per pool.
- Liquidating an isolated leg of an attached account returns what the
  slice still holds -- posted margin less the realised loss and the
  liquidation fee -- to the account's free balance, and sends a negative
  remainder to the insurance fund with the account left at zero (isolated
  margin caps the loss at the margin posted). Orphan positions in the
  engine's own book have no account to credit, so their remainder is not
  returned anywhere.
- The slippage knob is a flat bps haircut on the mark
  price; for venue-specific book-walk simulation, layer the
  existing `SlippageProfile` on top.
- ADL ranking is configurable per-engine; see the ranking table
  above. Custom ranking via a user-supplied callback is not in scope.
