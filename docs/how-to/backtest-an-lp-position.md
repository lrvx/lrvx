# Backtest an LP position

A pool-state tape is a delta log: a list of swaps, optionally with checkpoints. Replay
it through the exact curve and you get a table over time — price, reserves, LP value,
impermanent loss — that a quant can hand straight to pandas. The curve does the wei-exact
math; `lrvx.dex.Tape` carries the decimals and turns the low-level pool tape into a
backtest.

```python
from lrvx import dex

weth = dex.Token("WETH", 18)
usdc = dex.Token("USDC", 6)
pool = dex.UniswapV2(weth, usdc, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
```

## Build and replay a tape

Add swaps as `(ts, amount, into=None)` — same human `"NUMBER SYMBOL"` form as `quote`.
`replay` runs them through a clone of the pool (the source pool is untouched) and returns
a `DataFrame`, or a list of dicts when pandas is not installed.

```python
tape = dex.Tape(pool).from_swaps([
    (1, "50 WETH"),
    (2, "50 WETH"),
    (3, "100000 USDC"),
])
bt = tape.replay()
#   ts   price      reserve0              reserve1        lp_value      il         trade
#   1    1814.32    1050000000000000...   1905034052484   3810068.10    -0.0011    True
#   ...
bt.attrs["drift_count"]        # checkpoints that disagreed with the replayed state
# without pandas: sum(row["drift"] for row in bt)
```

Each swap row carries the realized `price`, the post-swap `reserve0` / `reserve1` in wei,
the `lp_value` of the whole pool in token1, and `il` — the pool's value against holding
the starting token mix at that step's price.

## From decoded chain logs

`from_evm_logs` takes decoded Uniswap v2 `Swap` logs (the `eth_getLogs` dicts, data word
order `amount0In, amount1In, amount0Out, amount1Out`) and builds the tape directly. The
`pool`'s `token0` / `token1` must match the on-chain order.

```python
tape = dex.Tape.from_evm_logs(pool, swap_logs)   # swap_logs from your RPC provider
bt = tape.replay()
```

## Impermanent loss on a position

`LpPosition` pins to its entry. Snapshot it against a pool, move the pool, and read the
loss against HODL of the entry mix. The value is share-scaled, so it works for a stake of
any size; pass `value` as a token1 amount.

```python
pos = dex.LpPosition(pool, value="100000 USDC")   # a 100k-USDC stake
pos.impermanent_loss()           # Decimal('0') -- nothing has moved yet

pool.swap("200 WETH")            # price drops
pos.value()                      # current worth in USDC
pos.hodl_value()                 # what holding the entry mix is worth now
pos.impermanent_loss()           # < 0 -- the LP underperforms holding
```

For a fee-free constant-product pool the loss matches the closed form
`2 * sqrt(r) / (1 + r) - 1`, where `r` is the price ratio since entry.

## A Uniswap v3 position

A v3 position covers a range of prices. Give the range as `lower` and `upper`, two prices of
token0 in token1. `value` sets the liquidity of the position; without it that is the current
liquidity of the pool.

```python
v3 = dex.UniswapV3.from_price(weth, usdc, 2000, 10**18, fee="0.05%")
pos = dex.LpPosition(v3, value="100000 USDC", lower=1800, upper=2200)

v3.swap("1000 WETH")             # the price drops to 1832.52
pos.value()                      # 94146.56
pos.hodl_value()                 # 96017.39
pos.impermanent_loss()           # -0.0195
```

At a price `p` inside the range from `a` to `b`, liquidity `L` holds
`L * (1/sqrt(p) - 1/sqrt(b))` of token0 and `L * (sqrt(p) - sqrt(a))` of token1. Outside the
range the amounts stop changing. Below it the position is all token0, and its value still
follows the price. Above it the position is all token1, and its value stays the same.

The fees the position earns are not included.

A v3 pool without a range is a `ValueError`, and so is a range for a `UniswapV2` or a
`RaydiumCp` pool. `Tape.replay` knows no range, so on a v3 pool `lp_value` and `il` are
`None`.

## Checkpoints and drift

A checkpoint asserts the pool's reserves at a timestamp. If the replayed state disagrees —
a missed swap, a wrong fee, a reordered tape — the row is flagged and counted, so a tape
that does not reconstruct the on-chain pool is caught rather than silently believed.

```python
tape.checkpoint(2, "999 WETH", "2_000_000 USDC")
bt = tape.replay()
bt.attrs["drift_count"]          # 1 if the checkpoint did not match
```

After the checkpoint the pool has the recorded reserves and the fee it had before. The
row of the checkpoint shows them, the later swaps start from them, and so do
`final_reserve0` and `final_reserve1`. One difference is counted once: the next checkpoint
is compared with the state that follows from this one.

The recorded reserves can differ because liquidity was added or removed, and that is not a
gain or a loss. So the starting mix that `il` compares with is scaled at the checkpoint, by
`sqrt(reserve0 * reserve1)` after it divided by the same before it.

A `UniswapV3` pool cannot be rebuilt from two reserves. There a checkpoint only sets
`drift`, and the replay goes on from the replayed state.
