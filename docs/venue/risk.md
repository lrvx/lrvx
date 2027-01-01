# Derivatives risk

A spot venue only moves assets that exist. A derivatives venue extends credit,
so it needs margin, a defensible mark, a liquidation path, and a backstop for
when liquidation is not enough.

## Isolated margin (in the engine)

Set `SymbolConfig::linearPerp` and the engine clears a linear perpetual:

- **Initial margin on entry.** `notional * initialMarginBps` is reserved in
  quote collateral; insufficient margin rejects the order. An order with no
  price of its own (market, triggered stop) is margined at the top of the price
  band on **both** sides -- a perp delivers nothing, so its notional grows with
  price whether the account ends long or short.
- **Netting positions** with an average entry price.
- **Mark-to-market PnL** realised into collateral through the venue clearing
  pool: a long's profit is funded by a short's loss, so value is conserved.
- **Reduce-only** orders are capped to the opposing position on submit, on stop
  trigger and on modify -- and re-measured **at fill time**, against the position
  as it is then. A resting order is sized against the position it saw when it
  was admitted; by the time it trades that position may be smaller or gone, so
  only the part that still reduces executes and the rest is canceled
  (`ReduceOnlyNotReducing`). That is what makes "never opens or flips" true of
  the fill and not just of the submit -- and it matters because a reduce-only
  order reserves no margin, so any part of it that opened a position would open
  one with none.
- **`maxPositionQty`** is enforced against the **resulting** position at fill
  time, not only against the incoming order: orders that each pass the cap
  individually cannot settle into a position past it together. The bite that
  would breach it is cut, and a maker with no room left is pulled
  (`PositionLimitExceeded`).
- **Maintenance sweep.** `setMarkPrice` walks every position; anything whose
  equity (posted margin + unrealised PnL, plus a negative wallet if the account
  is overdrawn) falls under the maintenance requirement is force-closed.

```cpp
cfg.linearPerp = true;
cfg.initialMarginBps = 1000;      // 10x
cfg.maintenanceMarginBps = 500;
cfg.autoDeleverage = true;

venue.submit(InboundCommand{SetMark{SYM, Price::fromDouble(49'500)}}, tsNs);
```

`SetMark` and `ApplyFunding` are commands in the sequenced stream, so a replay
reproduces every mark-driven liquidation and funding payment exactly.

## Liquidation waterfall

1. **Cancel the account's orders.** The initial margin of the resting ones is
   the account's own collateral; freeing it first means a total-equity-solvent
   account covers its own shortfall before the insurance fund pays anything.
   Stops that have not fired go too, or one could open a position again in the
   account that was just closed out.
2. **Force-close at the mark** through the clearing pool.
3. **Insurance fund** (the venue account) absorbs a negative-equity deficit.
4. **ADL** claws the remainder from the most profitable opposite-side
   positions: each winner is closed at the bankruptcy price, giving up exactly
   the gain that absorbs the deficit and keeping the excess. Victim selection
   uses a total order (`uPnl desc, then account, then symbol`), so it does not
   depend on hash iteration or an unstable sort and a replica picks the same
   victim.

## Portfolio (cross) margin

`CrossMarginManager` runs margin across an account's whole book, so a profit
on one symbol offsets a loss on another.

```cpp
CrossMarginManager cm(ledger, /*collateral asset*/ USD, VENUE, onLiquidation, /*adl*/ true);
cm.configureSymbol(BTC, /*imBps*/ 1000, /*mmBps*/ 500);
cm.setMark(BTC, Price::fromDouble(50'000));

cm.canOpen(acct, BTC, Side::BUY, qtyRaw, priceRaw);  // pre-trade gate
cm.applyFill(acct, BTC, Side::BUY, qtyRaw, priceRaw);
cm.equity(acct);            // collateral basket + unrealised PnL
cm.withdrawable(acct);      // never lets collateral behind open positions leave
cm.openInterestRaw();       // venue-wide risk gauge
```

`setLiquidationsPaused(true)` is the operator's switch that stops liquidations.
Each price feed has a pause of its own; see the circuit breaker below.

### A symbol with no profile is not tradable

`canOpen` refuses to increase exposure on a symbol that never went through
`configureSymbol`. There is no initial-margin rate for it, and an absent rate
is not a rate of zero -- read that way, one listing that reached a matching
engine ahead of the risk configuration would have backed any notional at all
with any collateral at all.

A leg that exists anyway, because a fill was reported before the symbol was
configured, is charged its full notional as margin, so the account is closed
out while the position is still covered instead of after the collateral is
gone. `setUnconfiguredSymbolMargin(imBps, mmBps)` moves that rate for an
integrator whose house rule differs; it stays a rate someone chose.

### A symbol with no mark is priced at entry

Nothing here invents a price. Where a position has to be valued and the symbol
has no published mark -- unrealised PnL, the margin requirement, the
liquidation close, ADL ranking and the price on the emitted `Liquidation` --
the leg's own entry price stands in, which values it at no gain and no loss.
A zero would not be a missing price but a price, and it turns a short into the
winner of its whole notional: the fund pays out the invention, and the public
tape prints a trade at zero on an instrument trading near its mark.

An instrument nobody has marked yet is a normal state, not a broken one.
[Market data](market-data.md) publishes nothing rather than publish a zero for
it; clearing follows the same rule.

## Handing risk to an owner outside the engine

Isolated margin is the engine's own business: it sees one instrument and the
collateral behind it, so it can decide alone. Portfolio margin cannot work that
way -- a hedge only nets across instruments, and the engines are per symbol. So
the decision moves out and the engine executes it, over three seams.

**Permission on entry.** `setCreditCheck` is asked before an order is funded,
whether or not this engine posts collateral of its own. The request names the
instrument (the owner serves many), the order type and whether it reduces
exposure; the answer carries a reject reason, so a client refused by portfolio
margin is told that, not a flat funds error.

**Fills.** Every outbound event carries its owner account, so the risk layer
rebuilds each account's basket by subscribing to the same stream everyone else
reads. Nothing extra is needed.

**Closing.** `ForceClosePosition` closes a position, or a part of it, at the
mark on the owner's decision. The control-plane verb `forceClosePosition` sends
it from outside the process:
`{"method":"forceClosePosition","symbol":1,"account":7,"qty":2.0}`. The quantity
is a size, the same for a long and a short:

| `qty` | Result |
|---|---|
| absent or 0 | The whole position closes. With no position open nothing happens. |
| below the position | That much closes and the rest stays open. |
| equal to the position | The whole position closes, exactly as with no `qty`. |
| above the position, or no position is open | `OrderRejected` with `InvalidQuantity`. Nothing changes. |

A whole close settles through exactly the path the engine's own sweep uses, so
the events and the replay are identical either way. It cancels the account's
resting orders first.

A partial close settles as a reducing trade at the mark does. The PnL of the
closed part is realized and its share of the margin is released. The entry price
of the rest does not change. The account's resting orders stay. The quantity is
not checked against the lot size, so the rest may not be a whole number of lots.
The insurance fund pays nothing, even if the loss takes the available balance
below zero: the rest of the position still has its margin, and the next
liquidation check, the engine's or the owner's, counts the negative balance.

Pair the command with `SymbolConfig::externalLiquidation`, which stops the
engine liquidating on its own: two systems closing the same position from
different numbers is worse than either doing it alone.

What stays outside: how the requirement is computed, which positions net, what
haircuts collateral takes, when to close and in what order. Those differ per
venue and are the owner's to define.

## Multi-asset collateral

`CollateralSchedule` values a basket with per-asset haircuts. An unconfigured
asset is valued at zero, so a forgotten entry under-counts collateral instead
of extending credit against it. During liquidation the venue buys the
non-quote collateral and the insurance fund only covers the remainder; every
conversion is balanced per asset.

```cpp
CollateralSchedule collateral{scales};            // the venue's SymbolScales
collateral.configure(USD, Price::fromDouble(1).raw(), /*haircutBps*/ 0);
collateral.configure(BTC, Price::fromDouble(60000).raw(), /*haircutBps*/ 2000);
cm.setCollateralSchedule(&collateral);
```

The schedule takes the venue's [`SymbolScales`](clearing.md#per-symbol-scale),
because the ledger counts a coin in the quantity units of the instrument that
trades it. Two instruments cannot give one coin two scales, the table refuses
the second. A coin that no spot instrument trades, a perpetual's base included,
is counted at 1e8, and its deposits have to be made in those units. The price in
`configure` and `setPrice` is the price of one whole coin at 1e8, so convert the
mark of an instrument that has its own `priceScale`.

A conversion sells whole raw units and rounds them up. The account is paid the
haircut value of what was sold, so the part of the last unit above the deficit
comes back to it in quote.

The haircut applies to a positive balance only. A wallet can go negative --
funding alone drives one there -- and that balance is a debt. Discounting a
debt writes the liability down: a coin owed under a 20% haircut would count as
four fifths of itself, and the missing fifth reads as equity, which the account
can then withdraw or trade against. A debt is worth its full size.

## Mark and index price

A mark you can push is a mark someone will push. `index_feed.h` builds one
that resists that:

```cpp
IndexAggregator idx(/*stalenessNs*/ 5'000'000'000, /*maxDeviationBps*/ 500, /*minSources*/ 3);
idx.update(sourceId, price, tsNs);   // several external spot venues
idx.hasIndex(nowNs);                 // enough fresh sources?
idx.index(nowNs);                    // median, stale sources and outliers dropped
```

The mark is the median of `{index, last trade, impact-mid}`, clamped into a
band around the index. Impact-mid is a VWAP walked into the live book to a
notional depth, so dust or a spoofed top level cannot move the mark.

## Feed circuit breaker

`MarkFeedDriver` watches the feed and pauses liquidations when it goes stale:

```cpp
MarkFeedDriver driver(...);
const bool publish = driver.onTick(nowNs, lastTradeRaw, impactMidRaw);
driver.paused();          // liquidations halted while the index is not fresh
driver.markAgeNs(nowNs);  // export as a health gauge
```

Liquidating traders on a frozen price is how venues turn an outage into an
incident. The breaker makes that failure mode explicit and observable.

There are two kinds of pause in `CrossMarginManager`, and each side lifts only
its own:

| Pause | Who sets and lifts it |
|---|---|
| `setLiquidationsPaused(paused)` | The operator. No driver touches it. |
| `setFeedPaused(symbol, paused)` | The `MarkFeedDriver` of that instrument. |

`liquidationsPaused()` is true while the operator's switch is on or at least one
instrument is paused. No account is liquidated during that time, on any
instrument, because a portfolio's equity depends on every price. Lifting the
last pause liquidates nobody by itself. The next `setMark` or `applyFunding`
runs the check.

A driver sets or lifts the pause of its instrument on every tick, so a driver you
start in place of another also lifts the pause that one left, and to pause by
hand you use the operator's switch. If you take an instrument off the venue while
its feed is stale, its driver no longer runs, so call
`setFeedPaused(symbol, false)` yourself. Otherwise liquidations stay paused for
everyone.

`MarkFeedDriver<Risk>` accepts your own risk class. It needs `setMark` and
`setFeedPaused`.

## Funding

Two sources behind one settlement path:

- **`FundingSchedule`** (`lrvx/backtest/`) replays a recorded rate tape.
- **`FundingCalculator`** (`lrvx-venue/funding_rate.h`) computes the rate live:
  premium (mark vs index) plus a clamped interest component, capped.

The live path is TWAP by default: sample the premium across the interval and
settle on the average, so a momentary dislocation cannot swing the payment.

```cpp
FundingCalculator f;
f.sample(mark, index);          // repeatedly across the interval
const double rate = f.intervalRate();
f.resetSamples();
```

`FundingScheduler` closes the loop (sample, settle at the boundary, reset).
Settlement is zero-sum: longs pay shorts or the reverse, and the charges
across a balanced book sum to zero.

The rate is a `double` as far as the journaled `ApplyFunding` body -- that is
what a calculator produces and what an operator types, and it replays bit for
bit -- and becomes an integer exactly once, at the boundary of the settlement
path: `fundingRateRawOf` rounds it to nearest at `kFundingRateScale`, so 0.0003
means 30000 rather than the 29999 truncation used to publish. Every payment
after that is `mulDivI64(notionalRaw, rateRaw, kFundingRateScale)`, truncated
toward zero and mirrored between the two legs. The clearing path and the
portfolio-margin path (`CrossMarginManager::applyFunding`) take the same
conversion and the same multiply, so the two books cannot settle one interval
differently.
