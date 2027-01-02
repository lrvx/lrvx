# Clearing and the ledger

`Ledger` holds the account balances and settles every fill the engine
produces.

## Model

Double entry, multi-asset. Every account holds, per asset, an `available` and a
`reserved` balance in raw fixed point (1e-8 units) stored as `__int128`. The
width means a notional cannot overflow, and integer money means there is no
rounding drift to accumulate.

```cpp
Ledger led;
led.deposit(acct, USD, amountOf(Volume::fromDouble(10'000)));

led.reserve(acct, USD, amt);        // available -> reserved (fails if short, no partial)
led.release(acct, USD, amt);        // reserved -> available
led.spendReserved(acct, USD, amt);  // reserved is paid out on a fill
led.credit(acct, BTC, amt);         // signed
led.debit(acct, USD, amt);          // all-or-nothing
```

Attach it to the engine and settlement happens automatically:

```cpp
venue.setLedger(&ledger, /*venue account*/ 999);
```

## Lifecycle of buying power

1. **Order entry reserves.** A bid reserves quote (`limitPrice * quantity`), an
   ask reserves base. If the reservation fails the order is rejected; this is
   the pre-trade buying-power gate. A market order is counted at `maxPrice`, or
   at the worst price it is about to trade at when that is higher (see below).
   A linear perp reserves margin on both sides, and a sell order that crosses
   the book is counted at [the bid it meets](#margin-of-a-perp-sale).
2. **A fill settles.** Base and quote change hands, the over-reservation (price
   improvement) is released, fees move to the venue account.
3. **Every exit releases.** Cancel, IOC/FOK/MARKET residual, post-only
   rejection, LULD rejection, GTD expiry, STP, mass-cancel, liquidation,
   last-look reject: each returns the unspent reservation.

That last point is where venues leak. A reservation stranded in `reserved` is
invisible to a conservation-of-total check, because the money stayed in the
account; it is simply frozen. The fuzz therefore asserts a second property:
after the book is drained, every account's `reserved` is zero. See
[Verification](verification.md).

The price written on a market order is not a limit: the match does not read it,
and neither does the reservation. The match does not stop at the band either.
With no band, or with one narrowed over orders that rest already, a market order
can trade above `maxPrice`, so the engine looks through the orders it is about to
meet and counts the whole quantity at the highest price among them:

| Band | Offers | Market buy | Reserved | Spent |
|---|---|---|---|---|
| 90 to 110 | 7 at 104 | 5 | 550 | 520 |
| 97 to 103, narrowed later | 7 at 104 | 5 | 520 | 520 |
| none | 3 at 100, 2 at 104 | 4 | 416 | 404 |
| none | nothing | 5 | 0 | 0, canceled |

A stop is counted the same way when it triggers. A linear perp is margined at
that price on both sides, and with no band it refuses market orders. In an
auction a market buy is counted at the price it waits at, and one that names no
price is refused when there is no band.

### Margin of a perp sale

The price of a buy is the most it pays. The price of a sell order is the least it
takes: it trades at the bid it meets, and a short opened at a higher price needs
more margin. So a sell order that crosses the book is counted, all of it, at the
best bid it can trade with. The part that comes to rest trades at its own price
from then on, and what was set aside above that comes back. With `initialMarginBps`
at 1000:

| Bids | Limit sell | Needs | Then set aside |
|---|---|---|---|
| 5 at 100 | 5 at 1 | 50 | 50 for the position |
| 2 at 100, 3 at 90 | 8 at 50 | 80 | 50 for the position, 15 for the 3 that rest |
| 5 at 100 | 5 at 101 | 50.5 | 50.5 for the order |

An order that does not have it is refused with `InsufficientFunds`. While a part
of the order is in a last-look hold the whole reservation stays, and the
difference comes back when the last hold ends.

A sale that waits for an auction has the margin of its own price, because nobody
knows yet where the auction clears. The uncross takes the difference from the
free balance as the order trades. If there is not enough, the order trades the
lots that its reservation and the free balance pay for, and the rest is canceled
with `InsufficientFunds`. A sale of 3 at 90 has 27 set aside; with 1 more on the
account and a clearing price of 100 it sells 2.8.

Two rules keep step 3 from turning into step 2's problem:

- **A removal resolves last-look holds first.** Every path that pulls an order
  -- including the ones the matcher owns itself, self-trade prevention and a
  fill-time risk block -- resolves that order's open holds before releasing its
  reservation. Releasing first would hand the collateral back while a hold that
  still has to settle from it is open.
- **A leg that cannot pay does not settle.** `Ledger::debit` is all-or-nothing.
  Both unreserved legs of a fill are funded before anything is credited, and if
  either refuses the settlement is abandoned as a unit: nothing moves, the trade
  is counted in `unsettledTrades()`, and the venue does not invent the
  difference. That counter must read zero.

## Conservation

Assets are only ever exchanged, so each asset's total across all accounts plus
the venue account is invariant. The conservation fuzz checks this after every
command, over a random stream covering limits, market and stop orders, GTD,
OCO, pegs, icebergs, modify and cancel, last look under every STP mode, and
perp fills with liquidation and ADL.

What the fuzz does NOT drive, so read its green run accordingly: mass cancel,
market-maker protection, halt-and-cancel-all, Deposit/Withdraw commands,
two-sided quote replace, and engine-level funding application. Those paths have
point tests, not randomized ones.

Cash and inventory are conserved exactly. Total mark-to-market equity moves
with the last price, which is valuation, not a leak; the
[multi-agent demo](multi-agent.md) prints both so the difference is visible.

## Per-symbol scale

The default fixed-point scale (1e8) caps an int64 quantity at about 9.2e10
whole units. That is too small for tokens whose circulating supply runs to
1e14. Such a symbol sets `priceScale`/`qtyScale` on its `SymbolConfig` (and on
`configureSymbol` for cross margin), and its price and quantity raws are then
interpreted in those units end to end: matching, reservation, settlement,
margin, PnL, funding, fees, and metrics.

Two invariants keep the money model simple:

- **Money never changes scale.** Every quote amount in the ledger is at the
  fixed 1e-8 scale (`venue::kMoneyScale`) regardless of the symbol that
  produced it, so balances from symbols with different scales add up safely.
- **A base-asset balance is the symbol's qty raw.** All symbols sharing a base
  asset must therefore use one `qtyScale`.

Scales must be positive, and `qtyScale` must divide or be a multiple of the
money scale; any power of ten works. `venue::scalesValid` checks the pair. At
the default scale every formula is bit-identical to the fixed-scale code it
replaced, so determinism hashes and replays are unaffected.

The text protocols carry decimals, and what a decimal means depends on the
instrument. `SymbolScales` (`lrvx-venue/symbol_scales.h`) is the table that says
so. Fill it from the same `SymbolConfig`s the engines are built from:

```cpp
SymbolScales scales;
for (const SymbolConfig& c : instruments)
{
  scales.add(c);
}

FixSessionHost host{scales, fixCfg};
InstrumentRegistry registry{scales};
MdDistributionServer dist{scales, &counters};
auto cmd = RestJson::decode(scales, body);
```

The table is the first argument of `FixCodec`, `FixSession`, `FixSessionHost`,
`RestJson`, `FixMdEncoder`, `MdDistributionServer`, `InstrumentRegistry` and
[`CollateralSchedule`](risk.md#multi-asset-collateral), and none of them has a
form without it. Where every instrument is at 1e8, pass
`SymbolScales{}`. `add` throws `std::invalid_argument` for a scale that is not a
power of ten and for two instruments that count one asset in different units. An
instrument missing from the table is read at 1e8, so `listInstrument` of the
registry throws `std::invalid_argument` for a `SymbolConfig` whose scales are not
the ones in the table: an instrument with a scale of its own that was left out is
found at startup and not by its first order.

The metrics do not take the table. `Metrics::setSymbolScales` sets the scale of
an instrument there, and without it the traded volume is counted at 1e8.

The binary protocols (SBE order entry and market data) carry raws, so their
client needs the scale of each instrument from the venue. So does a client of the
text protocols that wants the same raws: the FIX client of lrvx takes them in
[`FixInitiatorConfig::scales`](fix-initiator.md#instruments-with-their-own-scale).

## Fees

Fees flow through `lrvx::FeeSchedule` (maker rebate / taker fee, volume tiers),
but only the tier lookup does: the arithmetic is fixed point. The active tier's
maker and taker rates are converted from basis points to raws at
`kFeeRateScale` once, rounded to nearest, and the fee is
`mulDivI64(notionalRaw, rateRaw, kFeeRateScale)` -- the same notional raw the
reservations and the margin use, truncated toward zero, and the same number on
the native and the portable 128-bit path. `FeeSchedule::feeFor` is not on the
venue path; it prices a notional that has been divided down into a `double`,
which stops being exact past 2^53 raw (about 9e7 quote units).

The venue gate reserves the notional, and the taker fee is charged
post-settlement. A taker holding exactly the notional therefore ends fee-sized
negative instead of being pre-rejected. Conservation still holds, the venue
still collects, and the deficit is bounded by the fee; a test pins this
behaviour as the intended policy.

## Two margin models

`lrvx::venue::CrossMarginManager` and `lrvx::LiquidationEngine`
(`lrvx/backtest/`) both liquidate. They answer different questions:

| | `LiquidationEngine` (backtest) | `CrossMarginManager` (venue) |
|---|---|---|
| Money | `double` equity | `Ledger`-backed `__int128` |
| Driven by | a mark tape | live venue state |
| Optimised for | speed, cascade modelling, ADL ranking, mark impact | exactness: conservation per asset, multi-asset collateral haircuts, segregation |

Collapsing them would either put `double` money on the venue path or force
ledger machinery into backtests. It is the same split lrvx makes between
`SimulatedClock` and `SystemClock`: one concept, two drivers. Pick by what you
are building, and keep one account on one model.

## Segregation

`SegregationReport` answers the compliance question: is client money fully
backed by the segregated custody balance?

```cpp
SegregationReport seg(ledger, /*house accounts*/ {VENUE, INSURANCE});
seg.clientTotal(USD);              // sum of each client's POSITIVE balance
seg.fullyBacked(USD, custody);
seg.shortfall(USD, custody);       // > 0 is a reportable breach
```

Client money owed is the sum of positive obligations per account. A client's
debit balance is the firm's receivable; netting it against other clients'
balances would understate the requirement and let a real custody shortfall
report as fully backed.
