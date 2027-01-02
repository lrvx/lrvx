# Route, arb, and ingest DEX pools

`lrvx.dex` prices one pool. The desk tools work across pools: route a notional to the
venue that fills it best, size the arb between two pools, and read a live pool (or its
swap history) straight off the chain into the comfort layer. Everything stays wei-exact —
routing and arb price through `quote`, which leaves the pools untouched.

```python
from lrvx import dex

weth, usdc = dex.Token("WETH", 18), dex.Token("USDC", 6)
uni = dex.UniswapV2(weth, usdc, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
ray = dex.RaydiumCp(weth, usdc, reserves=("1000 WETH", "2_000_000 USDC"), trade_fee="0.25%")
```

## Best execution

`Router.best` returns the `(pool, Quote)` that fills the most. `table` ranks every venue.

```python
r = dex.Router([uni, ray])
pool, q = r.best("50000 USDC", into="WETH")    # the venue that returns the most WETH
r.table("50000 USDC", into="WETH")
#   venue       out_human   impact_pct
#   RaydiumCp   24.3308     2.677
#   UniswapV2   24.3189     2.725
```

A pool that cannot price the swap (an unknown token, a vanishing output) is skipped, so a
mixed router still routes through the venues that can fill.

## Size an arb

`arb` finds the input size that maximises the spread between two pools on the same pair. It
spends token1 on the cheaper pool to buy token0, sells that token0 on the dearer pool, and
returns the size and the token1 profit. Profit is concave in size, so the optimum is
interior; the figure matches running the two legs for real. A v3 pool is searched across all
its ticks, not only the liquidity at the current price, so a size far beyond that liquidity is
found too.

```python
cheap = dex.UniswapV2(weth, usdc, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
dear  = dex.UniswapV2(weth, usdc, reserves=("1000 WETH", "2_100_000 USDC"), fee="0.30%")

a = dex.arb(cheap, dear)
a.size            # 21717.774391 USDC   -- the profit-maximising input
a.profit          # 469.578256 USDC     -- net, after both pools' fees and slippage
a.route           # ('UniswapV2', 'UniswapV2')  buy on cheap, sell on dear
a.profitable      # True
```

When the two pools agree on price there is no edge and `route` is `None`.

## From a chain address

The ingest adapters read state over a JSON-RPC endpoint, injected as a plain callable
`rpc(method, params)` — a live provider, a cached fixture, or a test double all fit the
same shape.

```python
pool = dex.from_evm_pool("0x88e6...5640", usdc, weth, rpc, kind="v3", fee="0.05%")
pool.spot_price       # read from slot0() + liquidity()

# v2 reads getReserves(). In this pool token0 is USDC too.
v2 = dex.from_evm_pool("0xB4e1...c0Dc", usdc, weth, rpc, kind="v2", fee="0.30%")
```

Pass the tokens in the pool's on-chain order: `token0()`, then `token1()`. They carry the
decimals, and a wrong order gives an absurd price, not an error. `spot_price` is token1 per
token0, so both pools above are priced in WETH per USDC.

For v3, `from_evm_pool` reads the price and the liquidity at that price, not the ticks. The
pool you get has that liquidity at every price. It quotes a swap correctly while the swap
stays between the two initialized ticks around the price. Beyond them the liquidity on chain
is different, often much lower, and the quote is then better than what the pool pays. For
larger swaps read the initialized ticks as well (`liquidityNet` from the pool's `ticks()`)
and pass them to `UniswapV3`:

```python
# (sqrt(1.0001 ** tick) * 2 ** 96, liquidityNet) of ticks 202220 and 202430
ticks = [(1948998690519230386569575487476125, 2322627226782266378),
         (1969569958391030488157807573945566, -2322627226782266378)]
with_ticks = dex.UniswapV3(usdc, weth, pool.sqrt_price, pool.liquidity,
                           fee="0.05%", ticks=ticks)

pool.quote("2000000 USDC").out         # 1199.298504904092913028 WETH
with_ticks.quote("2000000 USDC").out   # 1103.723231793456950185 WETH
```

`tape_from_evm_logs` turns the swap logs of a block range into a tape. It supports
`UniswapV2` and `UniswapV3` pools and asks for the `Swap` event of the pool you pass; another
pool raises `ValueError`. A pool from `from_evm_pool` keeps its address, for any other pass
`address`. Logs with `removed: true`, from a block that was rolled back, are skipped.

A v3 pool from `from_evm_pool` has no ticks, as above, so a long v3 tape can move away from
the real pool.

The replay starts from the state of the pool you pass, and `from_evm_pool` reads the latest
block. For a past range, read the pool one block before the range:

```python
def rpc_at(block):
    """The same rpc, with every eth_call read at `block`."""
    def call(method, params):
        if method == "eth_call":
            params = [params[0], hex(block)]
        return rpc(method, params)
    return call

start = dex.from_evm_pool("0xB4e1...c0Dc", usdc, weth, rpc_at(18_999_999),
                          kind="v2", fee="0.30%")
tape = dex.tape_from_evm_logs(start, rpc, from_block=19_000_000, to_block=19_000_500,
                              address="0xB4e1...c0Dc")
bt = tape.replay()    # the price / reserves / IL table from "Backtest an LP position"
```

An old block needs an endpoint that serves historical state (an archive node).

On Solana, `tape_from_solana` reads each transaction's vault balance deltas — the amount
in and out and the direction come straight from the pre/post token balances, so it is
venue-agnostic and exact.

```python
found = rpc("getSignaturesForAddress", [pool_address, {"limit": 1000}])
signatures = [s["signature"] for s in found]    # from new to old
tape = dex.tape_from_solana(ray, signatures, rpc, vault0=base_vault, vault1=quote_vault)
```

Pass the signatures as the node lists them, from new to old. The tape has the swaps from
old to new. Don't sort them by time: a block time is in whole seconds, so several swaps
can share one. A transaction with several swaps in the pool gives one swap with the total
amounts.
