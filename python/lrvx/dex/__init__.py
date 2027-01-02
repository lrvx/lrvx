"""lrvx.dex -- the comfort layer over the exact AMM curves.

The compiled ``lrvx.AmmCurve`` is exact to the wei but low-level: amounts are bare
``int`` wei and swap directions are token indices, so a mis-indexed call returns a
silent wrong answer. This package wraps it in a symbol- and decimals-aware surface:

    from lrvx import dex

    weth, usdc = dex.Token("WETH", 18), dex.Token("USDC", 6)
    pool = dex.UniswapV2(weth, usdc, reserves=("1000 WETH", "2_000_000 USDC"), fee="0.30%")
    pool.spot_price                 # Decimal('2000.00') -- token1 per token0
    pool.quote("50000 USDC")        # Quote(out=24.81 WETH, impact=0.41%, ...)

Human units go in and out, the exact wei math runs underneath, and misuse raises
instead of returning a quiet zero.
"""
from __future__ import annotations

from decimal import Context, Decimal, InvalidOperation, localcontext
from typing import Iterable, List, Optional, Sequence, Tuple, Union

from .. import AmmCurve  # the compiled, exact curve

_DEX_CTX = Context(prec=60)  # plenty for 256-bit values rendered as Decimal

Q96 = 2 ** 96
Numeric = Union[int, float, str, Decimal]


# ── Token / Amount ────────────────────────────────────────────────────

class Token:
    """A token: a symbol and its on-chain decimals."""

    __slots__ = ("symbol", "decimals")

    def __init__(self, symbol: str, decimals: int):
        self.symbol = symbol
        self.decimals = int(decimals)

    def to_wei(self, human: Numeric) -> int:
        with localcontext(_DEX_CTX):
            return int((Decimal(str(human)) * (10 ** self.decimals)).to_integral_value())

    def to_human(self, wei: int) -> Decimal:
        with localcontext(_DEX_CTX):
            return Decimal(int(wei)) / (10 ** self.decimals)

    def amount(self, human: Numeric) -> "Amount":
        return Amount(self, self.to_wei(human))

    def __eq__(self, other):
        return isinstance(other, Token) and (self.symbol, self.decimals) == (other.symbol,
                                                                             other.decimals)

    def __hash__(self):
        return hash((self.symbol, self.decimals))

    def __repr__(self):
        return f"Token({self.symbol!r}, {self.decimals})"


class Amount:
    """A quantity bound to a token. Carries exact wei, renders human."""

    __slots__ = ("token", "wei")

    def __init__(self, token: Token, wei: int):
        self.token = token
        self.wei = int(wei)

    @classmethod
    def parse(cls, spec: Union["Amount", str], tokens: dict) -> "Amount":
        if isinstance(spec, Amount):
            return spec
        if not isinstance(spec, str):
            raise TypeError(f"amount must be 'NUMBER SYMBOL' or an Amount, got {spec!r}")
        parts = spec.replace("_", "").split()
        if len(parts) != 2:
            raise ValueError(f"amount must be 'NUMBER SYMBOL', got {spec!r}")
        num, sym = parts
        if sym not in tokens:
            raise ValueError(f"unknown token {sym!r}; this pool holds {sorted(tokens)}")
        return tokens[sym].amount(num)

    @property
    def human(self) -> Decimal:
        return self.token.to_human(self.wei)

    def __repr__(self):
        with localcontext(_DEX_CTX):
            return f"{self.human.normalize():f} {self.token.symbol}"


class Quote:
    """The result of pricing a swap: human out, impact, fee, and the exact wei."""

    __slots__ = ("amount_in", "out", "fee", "price_impact", "avg_price")

    def __init__(self, amount_in: Amount, out: Amount, fee: Amount, price_impact: Decimal,
                 avg_price: Decimal):
        self.amount_in = amount_in
        self.out = out
        self.fee = fee
        self.price_impact = price_impact
        self.avg_price = avg_price

    @property
    def exact_wei(self) -> int:
        return self.out.wei

    def __repr__(self):
        with localcontext(_DEX_CTX):
            return (f"Quote(out={self.out!r}, impact={self.price_impact:.3%}, "
                    f"avg_px={self.avg_price:.4f}, fee={self.fee!r})")


# ── Pool ──────────────────────────────────────────────────────────────

class Pool:
    """A two-token AMM pool. token0/token1 match the curve's indices 0/1."""

    venue = "amm"
    address: Optional[str] = None  # on chain, when the pool was read from there

    def __init__(self, token0: Token, token1: Token, curve: AmmCurve):
        self.token0 = token0
        self.token1 = token1
        self._c = curve
        self._tokens = {token0.symbol: token0, token1.symbol: token1}

    # -- direction helpers --
    def _index(self, token: Token) -> int:
        if token == self.token0:
            return 0
        if token == self.token1:
            return 1
        raise ValueError(f"{token.symbol} is not in this pool ({self.token0.symbol}/"
                         f"{self.token1.symbol})")

    def _other(self, token: Token) -> Token:
        return self.token1 if token == self.token0 else self.token0

    def _resolve(self, amount, into):
        amt = Amount.parse(amount, self._tokens)
        if into is None:
            out_tok = self._other(amt.token)
        else:
            out_tok = into if isinstance(into, Token) else self._tokens.get(into)
            if out_tok is None:
                raise ValueError(f"unknown out-token {into!r}")
        return amt, out_tok

    # -- pricing --
    def quote(self, amount, into=None) -> Quote:
        amt, out_tok = self._resolve(amount, into)
        i, j = self._index(amt.token), self._index(out_tok)
        out_wei = self._c.amount_out(i, j, amt.wei)
        # Guard-rail: a non-zero input into a funded pool must not vanish to ~0.
        if amt.wei > 0 and out_wei == 0 and min(self._c.balances()) > 0:
            raise ValueError(
                f"swap of {amt!r} -> {out_tok.symbol} returned 0 -- check token order / "
                f"decimals (amount is {amt.token.symbol}, {amt.token.decimals} decimals)")
        return self._priced(amt, Amount(out_tok, out_wei), self._mid(i, j))

    def swap(self, amount, into=None) -> Quote:
        """Like quote(), but moves the pool."""
        amt, out_tok = self._resolve(amount, into)
        i, j = self._index(amt.token), self._index(out_tok)
        mid = self._mid(i, j)  # the price before the swap, which quote() measures against
        out_wei = self._c.apply_swap(i, j, amt.wei)
        return self._priced(amt, Amount(out_tok, out_wei), mid)

    def _priced(self, amt: Amount, out: Amount, mid: Decimal) -> Quote:
        with localcontext(_DEX_CTX):
            avg = (out.human / amt.human) if amt.human > 0 else Decimal(0)
            impact = (1 - avg / mid) if mid > 0 else Decimal(0)
        return Quote(amt, out, Amount(amt.token, self._fee_wei(amt.wei)), impact, avg)

    # -- state --
    @property
    def reserves(self) -> Tuple[Amount, Amount]:
        b = self._c.balances()
        return Amount(self.token0, b[0]), Amount(self.token1, b[1])

    @property
    def spot_price(self) -> Decimal:
        """Marginal price of token0 quoted in token1 (e.g. WETH priced in USDC)."""
        return self._mid(0, 1)

    def price(self, of: Token, in_: Token) -> Decimal:
        return self._mid(self._index(of), self._index(in_))

    def depth(self, sizes: Sequence[Union[str, Amount]]):
        """A slippage table: for each size, the realized average price and impact."""
        rows = []
        with localcontext(_DEX_CTX):
            for s in sizes:
                q = self.quote(s)
                rows.append({"in": repr(q.amount_in), "out": repr(q.out),
                             "avg_price": float(q.avg_price), "impact_pct": float(q.price_impact * 100)})
        try:
            import pandas as pd  # optional
            return pd.DataFrame(rows)
        except ImportError:
            return rows

    def clone(self) -> "Pool":
        return self._with_curve(self._c.clone())

    def _with_reserves(self, r0_wei: int, r1_wei: int) -> Optional["Pool"]:
        """This pool with other reserves and the same fee.

        None for a venue that two reserves do not describe.
        """
        return None

    def _with_curve(self, curve: AmmCurve) -> "Pool":
        p = object.__new__(type(self))
        p.__dict__.update(self.__dict__)  # keep venue-specific fee fields
        p._c = curve
        return p

    # -- mid price (token j per token i), exact-ish via the curve --
    def _mid(self, i: int, j: int) -> Decimal:
        # A constant-product / Raydium mid is the reserve ratio; a CLMM mid is the sqrt
        # price squared. Both derived from the exact state.
        sp = self._c.sqrt_price()
        with localcontext(_DEX_CTX):
            if sp is not None:
                # v3: (sqrtP/2^96)^2 = token1_wei per token0_wei.
                raw = (Decimal(sp) / Q96) ** 2
                t0, t1 = self.token0, self.token1
                price0_in_1 = raw * (Decimal(10) ** t0.decimals) / (Decimal(10) ** t1.decimals)
                return price0_in_1 if (i, j) == (0, 1) else (1 / price0_in_1 if price0_in_1 else Decimal(0))
            b = self._c.balances()
            if b[i] == 0:
                return Decimal(0)
            hi = self.token0.to_human(b[i]) if i == 0 else self.token1.to_human(b[i])
            hj = self.token0.to_human(b[j]) if j == 0 else self.token1.to_human(b[j])
            return hj / hi if hi > 0 else Decimal(0)

    def _fee_wei(self, amount_in_wei: int) -> int:
        return 0  # overridden per venue

    def __repr__(self):
        with localcontext(_DEX_CTX):
            r0, r1 = self.reserves
            return (f"<{self.venue} {self.token0.symbol}/{self.token1.symbol}  "
                    f"px={self.spot_price:.2f}  reserves=({r0!r}, {r1!r})>")

    def _repr_html_(self):
        with localcontext(_DEX_CTX):
            r0, r1 = self.reserves
            return (f"<table><tr><th>{self.venue}</th><th>{self.token0.symbol}/"
                    f"{self.token1.symbol}</th></tr>"
                    f"<tr><td>spot</td><td>{self.spot_price:.4f} {self.token1.symbol}/"
                    f"{self.token0.symbol}</td></tr>"
                    f"<tr><td>reserves</td><td>{r0!r} &nbsp; {r1!r}</td></tr></table>")


# ── venue helpers ─────────────────────────────────────────────────────

def _pct(spec: Union[str, float, Decimal]) -> Decimal:
    with localcontext(_DEX_CTX):
        if isinstance(spec, str):
            return Decimal(spec.strip().rstrip("%")) / 100
        return Decimal(str(spec))


def _checked_fee(name: str, fee: Union[str, float, Decimal]) -> Decimal:
    """The fee as a fraction, refused outside ``0% <= fee < 100%``."""
    try:
        value = _pct(fee)
    except InvalidOperation:
        value = Decimal("NaN")
    if not value.is_finite():
        raise ValueError(f"{name} {fee!r} is not a number or a percentage such as '0.30%'")
    if not 0 <= value < 1:
        raise ValueError(f"{name} {fee!r} is outside the allowed range: at least 0% and below 100%")
    return value


def _fee_pips(name: str, fee: Union[str, float, Decimal]) -> int:
    """The fee in millionths, the unit of Uniswap v3 and Raydium. Exact or refused."""
    with localcontext(_DEX_CTX):
        pips = _checked_fee(name, fee) * 1_000_000
        if pips != pips.to_integral_value():
            raise ValueError(f"{name} {fee!r} cannot be written exactly: the pool keeps it in "
                             "steps of 0.0001%")
        return int(pips)


def _fee_fraction(fee: Union[str, float], fee_den: Optional[int]) -> Tuple[int, int]:
    """The part of the input a V2 pool keeps, as ``(fee_num, fee_den)``.

    Exact or refused, never rounded: ``0.25%`` with ``fee_den=1000`` would
    need 997.5. With no ``fee_den`` the denominator is 1000 when the fee is
    a whole number of tenths of a percent (``0.30%`` stays 997/1000) and
    10000 when it is in hundredths (``0.25%`` is 9975/10000).
    """
    with localcontext(_DEX_CTX):
        keep = 1 - _checked_fee("fee", fee)          # 0.30% -> keep 99.70%
        for den in (fee_den,) if fee_den is not None else (1000, 10000):
            num = keep * den
            if num == num.to_integral_value():
                return int(num), den
        if fee_den is not None:
            raise ValueError(f"fee {fee!r} cannot be written with fee_den={fee_den}; "
                             f"it would need fee_num={num.normalize()}")
    raise ValueError(f"fee {fee!r} is finer than 0.01% and cannot be written with fee_den=10000; "
                     "pass a fee_den that writes it exactly")


class UniswapV2(Pool):
    venue = "UniswapV2"

    def __init__(self, token0: Token, token1: Token, reserves, fee: Union[str, float] = "0.30%",
                 fee_den: Optional[int] = None):
        r0, r1 = (Amount.parse(r, {token0.symbol: token0, token1.symbol: token1})
                  for r in reserves)
        self._fee_num, self._fee_den = _fee_fraction(fee, fee_den)
        super().__init__(token0, token1,
                         AmmCurve.constant_product(r0.wei, r1.wei, self._fee_num, self._fee_den))

    def _with_reserves(self, r0_wei: int, r1_wei: int) -> "UniswapV2":
        return self._with_curve(
            AmmCurve.constant_product(r0_wei, r1_wei, self._fee_num, self._fee_den))

    def _fee_wei(self, amount_in_wei: int) -> int:
        return amount_in_wei - amount_in_wei * self._fee_num // self._fee_den


class RaydiumCp(Pool):
    venue = "RaydiumCp"

    def __init__(self, token0: Token, token1: Token, reserves, trade_fee: Union[str, float] = "0.25%",
                 creator_fee: Union[str, float] = "0%", creator_fee_on_input: bool = True,
                 protocol_fee: Union[str, float] = "12%", fund_fee: Union[str, float] = "4%"):
        """``protocol_fee`` and ``fund_fee`` are the shares of the trade fee that the
        pool sets aside, as in its AmmConfig; the rest of the trade fee stays in the
        pool for the liquidity providers."""
        r0, r1 = (Amount.parse(r, {token0.symbol: token0, token1.symbol: token1})
                  for r in reserves)
        self._trade = _fee_pips("trade_fee", trade_fee)
        self._creator = _fee_pips("creator_fee", creator_fee)
        if creator_fee_on_input and self._trade + self._creator >= 1_000_000:
            raise ValueError(f"trade_fee {trade_fee!r} and creator_fee {creator_fee!r} are both "
                             "taken from the input, so their sum has to be below 100%")
        self._protocol = _fee_pips("protocol_fee", protocol_fee)
        self._fund = _fee_pips("fund_fee", fund_fee)
        if self._protocol + self._fund > 1_000_000:
            raise ValueError(f"protocol_fee {protocol_fee!r} and fund_fee {fund_fee!r} are both "
                             "shares of the trade fee, so their sum can be at most 100%")
        self._creator_on_input = creator_fee_on_input
        super().__init__(token0, token1, self._curve(r0.wei, r1.wei))

    def _curve(self, r0_wei: int, r1_wei: int) -> AmmCurve:
        return AmmCurve.raydium_cp(r0_wei, r1_wei, self._trade, self._creator,
                                   self._creator_on_input, self._protocol, self._fund)

    def _with_reserves(self, r0_wei: int, r1_wei: int) -> "RaydiumCp":
        return self._with_curve(self._curve(r0_wei, r1_wei))

    def _fee_wei(self, amount_in_wei: int) -> int:
        return -(-amount_in_wei * self._trade // 1_000_000)  # ceil-div, trade fee


class UniswapV3(Pool):
    venue = "UniswapV3"

    def __init__(self, token0: Token, token1: Token, sqrt_price_x96: int, liquidity: int,
                 fee: Union[str, float] = "0.05%", ticks: Iterable[Tuple[int, int]] = ()):
        self._fee_pips = _fee_pips("fee", fee)
        super().__init__(token0, token1,
                         AmmCurve.uniswap_v3(int(sqrt_price_x96), int(liquidity), self._fee_pips,
                                             [(int(s), int(n)) for s, n in ticks]))

    @classmethod
    def from_price(cls, token0: Token, token1: Token, price: Numeric, liquidity: int,
                   fee: Union[str, float] = "0.05%", ticks: Iterable[Tuple[int, int]] = ()):
        """Build a v3 pool from a human price (token1 per token0) instead of a raw Q64.96."""
        # price = token1_human / token0_human; raw = token1_wei / token0_wei.
        with localcontext(_DEX_CTX):
            raw = Decimal(str(price)) * (Decimal(10) ** token1.decimals) / (Decimal(10) ** token0.decimals)
            sqrt_x96 = int((raw.sqrt() * Q96).to_integral_value())
        return cls(token0, token1, sqrt_x96, liquidity, fee, ticks)

    @property
    def sqrt_price(self) -> Optional[int]:
        return self._c.sqrt_price()

    @property
    def liquidity(self) -> Optional[int]:
        return self._c.liquidity()

    def _fee_wei(self, amount_in_wei: int) -> int:
        return amount_in_wei * self._fee_pips // 1_000_000


# Imported at the bottom so these submodules can pull Token/Amount/Pool from this
# already-populated module without a circular-import dance.
from .tape import Tape, LpPosition  # noqa: E402
from .router import Router, Arb, arb  # noqa: E402
from .ingest import from_evm_pool, tape_from_evm_logs, tape_from_solana  # noqa: E402

__all__ = ["Token", "Amount", "Quote", "Pool", "UniswapV2", "RaydiumCp", "UniswapV3",
           "Tape", "LpPosition", "Router", "Arb", "arb",
           "from_evm_pool", "tape_from_evm_logs", "tape_from_solana"]
