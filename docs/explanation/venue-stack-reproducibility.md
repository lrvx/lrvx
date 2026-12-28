# Venue-stack reproducibility

Backtest results are only useful if they are reproducible. A
strategy backtested today must produce the same numbers when
re-run tomorrow on identical input. Silent non-determinism is the
worst class of backtest bug — results look plausible, decisions
get made, then re-runs disagree and every prior result becomes
suspect.

This page is the audit trail for every potential
non-determinism source introduced across the venue-stack
subsystems, with the resolution for each.

## Potential sources, audited

### 1. Iceberg refresh jitter

`SimulatedExecutor::IcebergState` carries a per-engine RNG used
to randomise slice size when `setIcebergSizeRandomisationPct` is
non-zero. The seed is set via `setIcebergJitterSeed(seed)`, and
both the executor and the strategy author control it.

**Resolution:** deterministic — same seed → same jitter sequence.
Default seed when none is set is a stable constant
(`0xC0FFEEC0FFEEULL`).

### 2. Cross-margin liquidation worst-leg ranking

`LiquidationEngine::walkCrossAccount` ranks attached-account
positions by uPnL (ascending) with a deterministic tie-breaker
(absolute notional descending). Both the input vector and the
sort are stable.

**Resolution:** deterministic. No `unordered_map` lookups in the
ranking path; positions iterate from `account.positionsMut()`
which is a `std::vector` — insertion-ordered.

### 3. Mark-impact cascade

`LiquidationEngine::onMark` recomputes the mark from the post-fill
book mid and recurses. The recursion bound `_maxCascadeDepth` is
configurable; mark recomputation is a pure function of
`(tape_mark, book_mid, model, weight)`.

**Resolution:** deterministic. Identical book state → identical
recomputed mark → identical next-round behaviour.

### 4. Cross-account ADL candidate pool

`autoDeleverage` builds a `std::vector<AdlCandidate>` from the
orphan `_positions` followed by every attached account's positions in
attach order, for one contract and one side at a time. Ranking is
`std::stable_sort` by score descending, then by account id and position
index.

**Resolution:** deterministic. Equal scores keep one order on every
platform. Deficits are settled in the order they came up,
and the maps the engine keeps (`_closedLegs`, the trades of its orders)
are only looked up by key, never walked.

### 5. Funding settlement timestamps

`FundingSchedule::tick` walks settlement boundaries in
`(lastTickNs, nowNs]` deterministically.

**Resolution:** deterministic. No RNG; pure timer arithmetic.

### 6. Rate-limit policy

`RateLimitPolicy::tryConsume` checks bucket capacities against a
deterministic clock. Ban state is recorded with the timestamp of
the triggering action.

**Resolution:** deterministic given identical input action stream.

### 7. Venue-availability outage policy

`VenueAvailability` supports scheduled + random outages. Scheduled
mode is purely table-driven. The random outages of a day are drawn
from the seed and the number of the day, in integer arithmetic, so
they do not depend on when or how often the venue is asked.

**Resolution:** deterministic. Default seed when none is given is a
stable constant (`0xC0FFEE`).

### 8. 30-day rolling notional eviction

`Account::evictExpired` and `FeeSchedule::evictExpired` evict
fills with `tsNs <= cutoff`. Comparison is `<=` (deterministic
boundary behaviour); fills are stored in a `std::deque` insertion-
ordered.

**Resolution:** deterministic.

## Regression test

`tests/test_venue_stack_reproducibility.cpp` (gated under
`LRVX_ENABLE_BACKTEST`) runs every VenueStack twice with identical
inputs and asserts every captured engine stat is bit-identical.
Scenarios:

- `HealthyWalkBitIdenticalAcrossRuns` — multi-symbol calm walk;
  100 ticks; no liquidations.
- `CascadeScenarioBitIdenticalAcrossRuns` — underwater account
  with opposing-side counterparty; cascade triggers liquidation +
  insurance + ADL.
- `MultipleVenuesEachReproducible` — same check across all four
  venue factories.

If the test fails, the failure surface narrows the regression to a
specific stat (`liquidations_count`, `insurance_fund_balance`,
etc.) which points at the responsible subsystem.

## Caveats

- The static `g_liquidationOrderIdCounter` in
  `liquidation_engine.cpp` is process-global. Within one process,
  consecutive runs see different liquidation order IDs. This does
  NOT affect the captured snapshot (we record stats, not order
  IDs), but it would matter for cross-process determinism. File
  a follow-up if needed.

- Strategy order IDs do not have that problem. Each `Strategy`
  numbers its own orders from 1 and prefixes them with its
  subscriber id. A second run of the same tape in the same process,
  under a grid search or a batch runner, hands out the same IDs as
  the first, so two traces of an identical run compare equal byte
  for byte. The subscriber id is the namespace, so it has to be
  unique across the strategies in a process: two built with the
  same one emit colliding order ids, and nothing checks it.

- Floating-point operations use IEEE 754; results are deterministic
  on a single ISA / compiler. Different compilers or vector-width
  flags can produce different rounding. Builds on the same host
  configuration are guaranteed reproducible.
