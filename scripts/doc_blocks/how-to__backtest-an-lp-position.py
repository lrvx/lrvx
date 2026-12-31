import sys
import types
from decimal import Decimal


class Frame(list):
    """What the replay needs of pandas: CI has no pandas."""

    def __init__(self, rows):
        super().__init__(rows)
        self.attrs = {}


sys.modules["pandas"] = types.SimpleNamespace(DataFrame=Frame)

# One Uniswap v2 Swap event: 50 WETH in, 90000 USDC out.
swap_logs = [{
    "topics": ["0xd78ad95fa46c994b6551d0da85fc275fe613ce37657fb8d5e3d130840159d822"],
    "data": "0x" + "".join(f"{word:064x}" for word in (50 * 10**18, 0, 0, 90_000 * 10**6)),
    "blockNumber": "0x10", "logIndex": "0x0", "timeStamp": "0x64",
}]


def table_is_the_printed_one():
    first = bt[0]
    assert len(bt) == 3 and bt.attrs["drift_count"] == 0
    assert (first["ts"], round(first["price"], 2)) == (1, 1814.32)
    assert int(first["reserve1"]) == 1905034052484
    assert round(first["lp_value"], 2) == 3810068.10
    assert round(first["il"], 4) == -0.0011


def log_is_a_swap():
    assert [row["trade"] for row in bt] == [True]


def lp_underperforms():
    assert pos.value() < pos.hodl_value() and pos.impermanent_loss() < 0


def v3_position_is_the_printed_one():
    assert round(v3.spot_price, 2) == Decimal("1832.52")
    assert round(pos.value(), 2) == Decimal("94146.56")
    assert round(pos.hodl_value(), 2) == Decimal("96017.39")
    assert round(pos.impermanent_loss(), 4) == Decimal("-0.0195")


def checkpoint_did_not_match():
    assert bt.attrs["drift_count"] == 1


AFTER = {
    "tape = dex.Tape(pool).from_swaps([": table_is_the_printed_one,
    "tape = dex.Tape.from_evm_logs(pool, swap_logs)   # swap_logs from your RPC provider":
        log_is_a_swap,
    'pool.swap("200 WETH")            # price drops': lp_underperforms,
    'v3 = dex.UniswapV3.from_price(weth, usdc, 2000, 10**18, fee="0.05%")':
        v3_position_is_the_printed_one,
    'tape.checkpoint(2, "999 WETH", "2_000_000 USDC")': checkpoint_did_not_match,
}
