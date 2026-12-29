#!/usr/bin/env python3
"""RL env → live policy alpha-decay gate.

A policy is trained in ``LrvxTradingEnv`` and then runs live through
``make_rl_policy``. This script checks that both trade the same: it runs
deterministic policies through the env and, as a strategy on the engine,
over one tape and two equal venue stacks, and compares the fills and the
change of equity.

The tape is synthetic and follows from the seed. No market data ships in
the repo. ``--tape`` runs the gate over a private tape instead.

Exit codes:
- 0: the change of equity differs by no more than the cap
- 1: it differs by more, or only one of the two traded
- 2: nothing to compare: neither traded
"""
from __future__ import annotations

import argparse
import random
import sys
import tempfile
from pathlib import Path
from typing import Any, Callable, Dict, List, Sequence, Tuple

REPO_ROOT = Path(__file__).resolve().parents[1]
for cand in ("build/python", "build-py312/python"):
    p = REPO_ROOT / cand
    if p.is_dir():
        sys.path.insert(0, str(p))
        break


def _generate_synthetic_tape(
    seed: int, n_events: int = 4000, anchor_price: float = 50_000.0
) -> List[Tuple[int, float, float, int]]:
    """Deterministic Ornstein-Uhlenbeck price walk with occasional
    jumps. The time between trades is exponential, a second on average:
    a policy that acts on every trade then stays within the order rate
    limits of the venue. The tape has the right shape — float prices,
    positive quantities, alternating sides — without resembling any
    real venue's distribution. The gate only needs the same code path
    to exercise on every run."""
    rng = random.Random(seed)
    trades: List[Tuple[int, float, float, int]] = []
    price = anchor_price
    theta = 0.02  # mean reversion strength
    sigma = 1.5  # tick-scale volatility
    ts_ns = 0
    for i in range(n_events):
        # OU step + occasional jump
        drift = theta * (anchor_price - price)
        shock = rng.gauss(0.0, sigma)
        price += drift + shock
        if rng.random() < 0.001:
            price += rng.gauss(0.0, sigma * 10.0)
        price = max(price, 1.0)

        qty = rng.lognormvariate(-3.0, 1.0)
        side = 0 if rng.random() < 0.5 else 1
        ts_ns += int(rng.expovariate(1.0 / 1_000_000_000.0))
        trades.append((ts_ns, round(price, 1), round(qty, 3), side))
    return trades


Trades = Sequence[Tuple[int, float, float, int]]
Action = List[float]

EQUITY = 10_000.0
TICK_SIZE = 0.1
N_OPEN_SLOTS = 2


def _against_the_move(observation: Sequence[float], window_size: int) -> float:
    """Long after a fall over the window, short after a rise."""
    move = observation[window_size - 1] - observation[0]
    if abs(move) < 1e-4:
        return 0.0
    return -1.0 if move > 0 else 1.0


def _market_policy(observation: Sequence[float], window_size: int) -> Action:
    return [_against_the_move(observation, window_size), 0.0, 0.0]


def _resting_policy(observation: Sequence[float], window_size: int) -> Action:
    """The same positions through limit orders one tick behind the market,
    so orders wait, fill in parts and get canceled."""
    return [_against_the_move(observation, window_size), -1.0, 0.0]


POLICIES: Dict[str, Callable[[Sequence[float], int], Action]] = {
    "market orders": _market_policy,
    "resting orders": _resting_policy,
}


def _stack() -> Any:
    import lrvx

    return lrvx.VenueStack.binance_um_futures(account_id=1, equity=EQUITY)


def _run_env(
    trades: Trades, policy: Callable[[Sequence[float], int], Action], qty: float, window_size: int
) -> Tuple[float, List[dict]]:
    """Returns the change of equity and the fills."""
    from lrvx.rl_env import LrvxTradingEnv

    stack = _stack()
    env = LrvxTradingEnv.from_venue_stack(
        stack, tape=trades, qty=qty, window_size=window_size, n_open_slots=N_OPEN_SLOTS,
        tick_size=TICK_SIZE,
    )
    env.reset(seed=0)
    # The policy has seen no trade before the first one, so it holds.
    observation, _, over, truncated, info = env.step([0.0, 0.0, 0.0])
    while not (over or truncated):
        observation, _, over, truncated, info = env.step(policy(observation, window_size))
    return info["equity_at_mark"] - EQUITY, stack.executor().fills_list()


def _run_live(
    trades: Trades, policy: Callable[[Sequence[float], int], Action], qty: float, window_size: int
) -> Tuple[float, List[dict]]:
    """The same through ``make_rl_policy`` on the engine."""
    import lrvx
    from lrvx.rl_env import ActionDecoder, ObservationBuilder, make_rl_policy

    class Model:
        seen = 0
        action = [0.0, 0.0, 0.0]

        def predict(self, observation: Any, deterministic: bool = True) -> Tuple[Action, None]:
            self.seen += 1
            # An episode is over at the last trade, so nothing is decided there.
            if self.seen < len(trades):
                self.action = policy(observation, window_size)
            return self.action, None

    registry = lrvx.SymbolRegistry()
    symbol = registry.add_symbol("gate", "SYNTHETIC", tick_size=TICK_SIZE)
    stack = _stack()
    runner = lrvx.BacktestRunner(registry, 0.0, EQUITY)
    runner.set_venue_stack(stack)
    runner.set_strategy(make_rl_policy(
        Model(), int(symbol),
        observation_builder=ObservationBuilder(
            window_size=window_size, n_open_slots=N_OPEN_SLOTS, tick_size=TICK_SIZE,
            max_position=qty,
        ),
        action_decoder=ActionDecoder(max_position=qty, tick_size=TICK_SIZE),
    ))
    with tempfile.TemporaryDirectory() as folder:
        writer = lrvx.DataWriter(folder, 256, 0)
        for i, (ts_ns, price, trade_qty, side) in enumerate(trades):
            writer.write_trade(ts_ns, ts_ns, price, trade_qty, i, int(symbol), side)
        writer.close()
        stats = runner.run_tape(folder)
    return stats["final_equity"] - EQUITY, stack.executor().fills_list()


def decay(change_env: float, change_live: float) -> float:
    """The difference as a fraction of the larger change."""
    scale = max(abs(change_env), abs(change_live))
    return abs(change_env - change_live) / scale if scale else 0.0


def check(
    name: str, env: Tuple[float, List[dict]], live: Tuple[float, List[dict]], max_decay: float
) -> int:
    """Compare two runs and say what was found. Returns the exit code."""
    (change_env, fills_env), (change_live, fills_live) = env, live
    share = decay(change_env, change_live)
    print(f"{name}: fills env={len(fills_env)} live={len(fills_live)}, "
          f"change of equity env={change_env:+.4f} live={change_live:+.4f}, "
          f"decay={share:.4%} (cap={max_decay:.4%})")
    if not fills_env and not fills_live:
        print("ERROR: neither path traded, so nothing was compared")
        return 2
    if not fills_env or not fills_live:
        print(f"FAIL: the {'env' if not fills_env else 'live'} path did not trade")
        return 1
    if not share <= max_decay:  # NaN fails too
        print(f"FAIL: decay {share:.4%} exceeds cap {max_decay:.4%}")
        return 1
    return 0


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--max-decay", type=float, default=1e-6,
        help="Largest difference between the changes of equity, as a fraction of the larger one.",
    )
    parser.add_argument(
        "--seed", type=int, default=42,
        help="Seed for the synthetic tape generator.",
    )
    parser.add_argument(
        "--n-events", type=int, default=4000,
        help="Number of synthetic trades in the tape.",
    )
    parser.add_argument("--qty", type=float, default=0.1, help="Largest position.")
    parser.add_argument(
        "--window-size", type=int, default=8,
        help="Observation window size. Matches default env window.",
    )
    parser.add_argument(
        "--tape", type=str, default="",
        help="Path to a .lrvx tape to run over instead. Local use only: do "
             "not publish what the gate prints about private data.",
    )
    args = parser.parse_args(argv)

    if args.tape:
        from lrvx.rl_env import _load_tape_trades

        trades = _load_tape_trades(args.tape)
        print(f"# loaded {len(trades)} trades from {args.tape}")
    else:
        trades = _generate_synthetic_tape(args.seed, args.n_events)
        print(f"# generated {len(trades)} synthetic trades (seed={args.seed})")

    codes = [
        check(
            name,
            _run_env(trades, policy, args.qty, args.window_size),
            _run_live(trades, policy, args.qty, args.window_size),
            args.max_decay,
        )
        for name, policy in POLICIES.items()
    ]
    if any(codes):
        return 1 if 1 in codes else 2
    print("PASS: decay within cap")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
