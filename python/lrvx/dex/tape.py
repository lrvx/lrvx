"""lrvx.dex.tape -- replay a recorded pool history into a backtest.

A pool-state tape is a delta log; the pool's state is derived by replaying the swaps
through the exact curve. This turns the low-level PoolTape / PoolReplay binding into a
quant's workflow: build a tape from swaps or decoded chain logs, then ``replay()`` into
a table of price / reserves / LP value / impermanent loss / drift over time.

    from lrvx import dex

    pool = dex.UniswapV2(weth, usdc, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    tape = dex.Tape(pool)
    tape.from_swaps([(1, "80000 USDC"), (2, "80000 USDC")])
    bt = tape.replay()          # a DataFrame (or list of rows without pandas)
"""
from __future__ import annotations

from decimal import Decimal, localcontext
from typing import List, Optional, Sequence, Tuple, Union

from . import Amount, Pool, Token, UniswapV2, UniswapV3, _DEX_CTX

# topic0 of the swap event of each pool.
# Swap(address,uint256,uint256,uint256,uint256,address)
_V2_SWAP_TOPIC = "0xd78ad95fa46c994b6551d0da85fc275fe613ce37657fb8d5e3d130840159d822"
# Swap(address,address,int256,int256,uint160,uint128,int24)
_V3_SWAP_TOPIC = "0xc42079f94a6350d7e6235f29174924f928cc2ac818eb64fed8004e115fbcca67"

# A swap event: (ts, in_token_index, amount_in_wei, out_token_index).
# A checkpoint event: (ts, reserve0_wei, reserve1_wei).


class Tape:
    """A recorded pool history -- swaps and optional checkpoints -- to replay."""

    def __init__(self, pool: Pool):
        self.pool = pool
        self._swaps: List[Tuple[int, int, int, int]] = []
        self._checkpoints: dict = {}  # ts -> (r0_wei, r1_wei)

    # -- building --
    def swap(self, ts: int, amount, into=None) -> "Tape":
        amt, out_tok = self.pool._resolve(amount, into)
        i, j = self.pool._index(amt.token), self.pool._index(out_tok)
        self._swaps.append((int(ts), i, amt.wei, j))
        return self

    def swap_wei(self, ts: int, amount_in_wei: int, base_for_quote: bool) -> "Tape":
        """A swap straight in wei (e.g. from a decoded log). base_for_quote sells token0."""
        i, j = (0, 1) if base_for_quote else (1, 0)
        self._swaps.append((int(ts), i, int(amount_in_wei), j))
        return self

    def checkpoint(self, ts: int, reserve0, reserve1) -> "Tape":
        """The reserves the chain had at ``ts``.

        ``replay()`` compares them with the replayed ones, flags a difference as drift and
        goes on from the recorded reserves, with the pool's fee. A ``UniswapV3`` pool cannot
        be rebuilt from two reserves: there a checkpoint is only compared, and the replay
        goes on from the replayed state.
        """
        self._checkpoints[int(ts)] = (self._to_wei(reserve0, self.pool.token0),
                                      self._to_wei(reserve1, self.pool.token1))
        return self

    @staticmethod
    def _to_wei(value, token: Token) -> int:
        """A reserve as an Amount, a "NUMBER SYMBOL" string, or a bare number in `token`."""
        if isinstance(value, Amount):
            return value.wei
        if isinstance(value, str) and any(c.isalpha() and c not in "eE" for c in value):
            return Amount.parse(value, {token.symbol: token}).wei
        return token.to_wei(value)

    def from_swaps(self, swaps: Sequence) -> "Tape":
        """swaps: a list of (ts, amount, into=None) human swaps."""
        for s in swaps:
            ts, amount = s[0], s[1]
            into = s[2] if len(s) > 2 else None
            self.swap(ts, amount, into)
        return self

    @classmethod
    def from_evm_logs(cls, pool: Pool, swap_logs: Sequence[dict]) -> "Tape":
        """Build from the Swap logs of a UniswapV2 or a UniswapV3 pool.

        Each log is the eth_getLogs dict. The data words of v2 are (amount0In, amount1In,
        amount0Out, amount1Out); those of v3 start with amount0 and amount1, signed, and the
        positive one is the input. token0/token1 of `pool` must match the pool's on-chain
        token order. A log with ``removed: true``, from a block that was rolled back, is
        skipped.
        """
        v3 = _swap_topic(pool) == _V3_SWAP_TOPIC
        tape = cls(pool)
        for lg in swap_logs:
            if lg.get("removed"):
                continue
            data = lg["data"][2:] if lg["data"].startswith("0x") else lg["data"]
            words = [int(data[k:k + 64], 16) for k in range(0, len(data), 64)]
            if v3:
                in0, in1 = _signed(words[0]), _signed(words[1])
            else:
                # Both inputs can be above 0, when a swap also returns some of its output.
                in0, in1 = words[0] - words[2], words[1] - words[3]
            ts = int(lg.get("blockNumber", lg.get("ts", 0)), 16) if isinstance(
                lg.get("blockNumber", lg.get("ts", 0)), str) else int(lg.get("blockNumber",
                                                                              lg.get("ts", 0)))
            if in0 > 0:
                tape.swap_wei(ts, in0, base_for_quote=True)
            elif in1 > 0:
                tape.swap_wei(ts, in1, base_for_quote=False)
        return tape

    # -- replay --
    def replay(self):
        """Replay through the exact curve, returning a table over time.

        Columns: ts, price (token0 in token1), reserve0, reserve1, lp_value (in token1),
        il (impermanent loss vs holding the starting mix), drift (a checkpoint that
        disagreed with the replayed state).

        After a checkpoint the pool has the recorded reserves, see ``checkpoint()``. The
        starting mix grows or shrinks with them, by sqrt(reserve0 * reserve1), so that added
        or removed liquidity is no gain or loss in ``il``.

        On a ``UniswapV3`` pool ``lp_value`` and ``il`` are None: what a position there is
        worth depends on its price range, see ``LpPosition``.
        """
        work = self.pool.clone()
        t0, t1 = self.pool.token0, self.pool.token1
        b0 = work._c.balances()
        start0, start1 = t0.to_human(b0[0]), t1.to_human(b0[1])
        ranged = _has_ranges(self.pool)

        rows = []
        events = ([("swap", *s) for s in self._swaps]
                  + [("checkpoint", ts, r0, r1) for ts, (r0, r1) in self._checkpoints.items()])
        events.sort(key=lambda e: e[1])  # by ts

        drift_count = 0
        for ev in events:
            if ev[0] == "swap":
                _, ts, i, amt_wei, j = ev
                work._c.apply_swap(i, j, amt_wei)
                bal = work._c.balances()
                price = work.spot_price
                lp_value = il = None
                if not ranged:
                    r0h, r1h = t0.to_human(bal[0]), t1.to_human(bal[1])
                    with localcontext(_DEX_CTX):
                        whole = r0h * price + r1h
                        hodl = start0 * price + start1
                        lp_value = float(whole)
                        il = float((whole / hodl - 1) if hodl > 0 else Decimal(0))
                rows.append({"ts": ts, "price": float(price), "reserve0": int(bal[0]),
                             "reserve1": int(bal[1]), "lp_value": lp_value,
                             "il": il, "drift": False, "trade": True})
            else:
                _, ts, r0, r1 = ev
                bal = work._c.balances()
                mismatch = (bal[0] != r0 or bal[1] != r1)
                drift_count += int(mismatch)
                anchored = work._with_reserves(r0, r1) if mismatch else None
                if anchored is not None:
                    with localcontext(_DEX_CTX):
                        before = (Decimal(int(bal[0])) * Decimal(int(bal[1]))).sqrt()
                        if before > 0:
                            scale = (Decimal(r0) * Decimal(r1)).sqrt() / before
                            start0, start1 = start0 * scale, start1 * scale
                    work = anchored
                    bal = work._c.balances()
                rows.append({"ts": ts, "price": float(work.spot_price), "reserve0": int(bal[0]),
                             "reserve1": int(bal[1]), "lp_value": None, "il": None,
                             "drift": mismatch, "trade": False})

        try:
            import pandas as pd
            df = pd.DataFrame(rows)
            # attrs must stay plain: pandas deepcopies them on most ops, and a live
            # curve handle is not picklable. The final pool is reachable via reserves.
            df.attrs["drift_count"] = drift_count
            df.attrs["final_reserve0"] = int(work._c.balances()[0])
            df.attrs["final_reserve1"] = int(work._c.balances()[1])
            return df
        except ImportError:
            return rows


def _swap_topic(pool: Pool) -> str:
    """topic0 of the event that an EVM pool logs for a swap."""
    if isinstance(pool, UniswapV3):
        return _V3_SWAP_TOPIC
    if isinstance(pool, UniswapV2):
        return _V2_SWAP_TOPIC
    raise ValueError(f"no swap logs for a {pool.venue} pool (use UniswapV2 or UniswapV3)")


def _signed(word: int) -> int:
    """A 256-bit word as a signed number."""
    return word - (1 << 256) if word >> 255 else word


def _has_ranges(pool: Pool) -> bool:
    """Whether a position in this pool covers a range of prices, as in Uniswap v3.

    The balances of such a pool are its virtual reserves, far more than it holds.
    """
    return pool._c.sqrt_price() is not None


class LpPosition:
    """A liquidity position pinned to its entry, tracked as the pool moves.

    Construct it against a pool at entry; the entry reserves and price are snapshotted.
    As the *same* pool object is swapped through (or you pass a moved clone to value()),
    ``value()`` and ``impermanent_loss()`` compare the LP's holdings to having simply
    held the entry token mix.

        pos = dex.LpPosition(pool, value="100000 USDC")   # a 100k-USDC-worth stake
        pool.swap("80000 USDC")                            # price moves
        pos.impermanent_loss()                             # < 0

    A position in a ``UniswapV3`` pool covers a range of prices, and there ``lower`` and
    ``upper`` are required: two prices of token0 in token1. ``value`` then gives the
    liquidity of the position; without it that is the current liquidity of the pool.

        pos = dex.LpPosition(v3_pool, value="100000 USDC", lower=1800, upper=2200)

    Outside the range the amounts stop changing. Below it the position is all token0, so
    its value still follows the price; above it the position is all token1, and its value
    stays the same.

    The fees a v3 position earns are not included.
    """

    def __init__(self, pool: Pool, value=None, *, lower=None, upper=None):
        self.pool = pool
        self._t0, self._t1 = pool.token0, pool.token1
        self._range: Optional[Tuple[Decimal, Decimal]] = None  # sqrt of the two prices
        if _has_ranges(pool):
            self._enter_range(value, lower, upper)
            return
        if lower is not None or upper is not None:
            raise ValueError(f"lower and upper are for a UniswapV3 pool; a position in a "
                             f"{pool.venue} pool covers every price")
        r0, r1 = pool.reserves
        self._entry0, self._entry1 = r0.human, r1.human          # whole-pool reserves at entry
        self._entry_price = pool.spot_price
        with localcontext(_DEX_CTX):
            pool_value = self._entry0 * self._entry_price + self._entry1
            # `value` is the position's worth in token1 at entry; default = the whole pool.
            if value is None:
                self.share = Decimal(1)
            else:
                self.share = self._value_in_token1(value) / pool_value

    def _enter_range(self, value, lower, upper) -> None:
        """Snapshot a position that covers the prices from ``lower`` to ``upper``."""
        if lower is None or upper is None:
            raise ValueError("a position in a UniswapV3 pool needs lower and upper, the prices "
                             f"of {self._t0.symbol} in {self._t1.symbol} that it covers")
        with localcontext(_DEX_CTX):
            low, high = Decimal(str(lower)), Decimal(str(upper))
            if not (low.is_finite() and high.is_finite() and 0 < low < high):
                raise ValueError(f"lower and upper must be prices with 0 < lower < upper, "
                                 f"got {lower} and {upper}")
            self._range = (low.sqrt(), high.sqrt())
            # Liquidity for human amounts and prices: the raw one over sqrt(10^d0 * 10^d1).
            if value is None:
                unit = (Decimal(10) ** (self._t0.decimals + self._t1.decimals)).sqrt()
                self._liquidity = Decimal(self.pool._c.liquidity()) / unit
            else:
                price = self.pool.spot_price
                one0, one1 = self._amounts_in_range(price, Decimal(1))
                self._liquidity = self._value_in_token1(value) / (one0 * price + one1)
            self._entry0, self._entry1 = self._amounts_in_range(self.pool.spot_price,
                                                                self._liquidity)
        self.share = Decimal(1)  # the entry amounts are the position's own, not the pool's

    def _amounts_in_range(self, price: Decimal, liquidity: Decimal) -> Tuple[Decimal, Decimal]:
        """The token0 and token1 that ``liquidity`` over the range holds at ``price``."""
        low, high = self._range
        with localcontext(_DEX_CTX):
            root = min(max(price.sqrt(), low), high)
            return liquidity * (1 / root - 1 / high), liquidity * (root - low)

    def _value_in_token1(self, value) -> Decimal:
        """Coerce a stake to a token1-denominated human amount.

        Accepts an Amount, a "NUMBER SYMBOL" string, or a bare number (already token1).
        A symboled value must be in token1 -- the pool's value currency.
        """
        if isinstance(value, Amount):
            amt = value
        elif isinstance(value, str) and any(c.isalpha() for c in value):
            amt = Amount.parse(value, {self._t0.symbol: self._t0, self._t1.symbol: self._t1})
        else:
            return Decimal(str(value))
        if amt.token is not self._t1:
            raise ValueError(f"position value must be in {self._t1.symbol} "
                             f"(the value currency), got {amt.token.symbol}")
        return amt.human

    def value(self, at: Optional[Pool] = None) -> Decimal:
        """Position value in token1 at the pool's current spot (or `at` a given pool state)."""
        p = at if at is not None else self.pool
        if self._range is not None:
            price = p.spot_price
            amount0, amount1 = self._amounts_in_range(price, self._liquidity)
            with localcontext(_DEX_CTX):
                return amount0 * price + amount1
        r0, r1 = p.reserves
        with localcontext(_DEX_CTX):
            return (r0.human * p.spot_price + r1.human) * self.share

    def hodl_value(self, at: Optional[Pool] = None) -> Decimal:
        """What the entry token mix would be worth now -- the HODL benchmark."""
        p = at if at is not None else self.pool
        with localcontext(_DEX_CTX):
            return (self._entry0 * p.spot_price + self._entry1) * self.share

    def impermanent_loss(self, at: Optional[Pool] = None) -> Decimal:
        """LP value vs HODL of the entry mix, at the current price.

        Negative when the LP underperforms holding (the usual case after a price move);
        zero when the price has not moved since entry.
        """
        with localcontext(_DEX_CTX):
            hodl = self.hodl_value(at)
            return (self.value(at) / hodl - 1) if hodl > 0 else Decimal(0)
