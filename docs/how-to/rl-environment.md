# Train a reinforcement-learning agent on a lrvx tape

`lrvx.rl_env.LrvxTradingEnv` is an environment that drives an agent through the trades in a captured `.lrvx` tape. When `gymnasium` is installed, it is a `gymnasium.Env` with `gymnasium.spaces`, so `stable_baselines3`, `RLlib` and `CleanRL` take it as it is. lrvx does not depend on gymnasium: without it the env has the same methods and small spaces of its own, enough to step it by hand.

Two construction paths are available. `LrvxTradingEnv.from_tape(...)` is the lightweight path — trade-by-trade replay with ideal fills, no fees, no funding, no liquidation. `LrvxTradingEnv.from_venue_stack(stack, tape=...)` plugs the env on top of a `VenueStack` so every action routes through the same simulated executor used in backtest and paper trading; fees and funding feed back into the reward via the cross-margin Account, and liquidation terminates the episode. The venue-stack path also carries the continuous action space, limit-order semantics, and multi-symbol portfolios documented below.

## Quick start

```python
from lrvx.rl_env import LrvxTradingEnv

env = LrvxTradingEnv.from_tape(
    "./tapes/bybit-btc-2026-05-07",
    qty=0.01,
    window_size=16,
)

obs, info = env.reset(seed=42)
total_reward = 0.0
done = False
while not done:
    action = env.action_space.sample()  # plug in your policy here
    obs, reward, terminated, truncated, info = env.step(action)
    total_reward += reward
    done = terminated or truncated

print(total_reward, info["realized_pnl"], info["position"])
```

`from_tape` loads the entire tape into memory at construction time. For long captures, slice the tape upstream; the env constructor also accepts a plain list of `(ts_ns, price, qty, side)` tuples if you want to drive it from a non-tape source.

## Action and observation spaces

The default action space is `Discrete(3)`:

| Action | Meaning |
|---|---|
| 0 | Hold (no order). |
| 1 | Go long `qty` (or stay long if already there). |
| 2 | Go short `qty` (or stay short if already there). |

Switching position closes the existing one at the current price (realizes PnL) and opens the new one.

The default observation is a `Box` of shape `(window_size + 2,)`:

- The first `window_size` entries are the most recent prices, divided by the price of the first trade of the episode (so the values stay around 1.0).
- One entry for current position quantity (signed).
- One entry for the unrealized PnL of the position against its average entry price.

Observations are numpy arrays of `float64`.

Override `window_size` at construction. If you want a different observation, subclass `LrvxTradingEnv` and override `_observation`.

## Reward

The default reward is the change in total PnL (realized plus unrealized) since the previous step. Pass `reward_fn=lambda env, ctx: ...` to compute your own; the callback receives the env and a context dict (`ts_ns`, `price`, `position`, `realized_pnl`, `unrealized_pnl`, `step`, and in `reward` the default reward of this step) and returns a float.

```python
def risk_adjusted_reward(env, ctx):
    drawdown_penalty = max(0.0, -ctx["unrealized_pnl"]) * 0.1
    return ctx["reward"] - drawdown_penalty

env = LrvxTradingEnv.from_tape(path, reward_fn=risk_adjusted_reward)
```

The default in the `from_tape` path ignores transaction costs entirely. For honest training, switch to `from_venue_stack` — the venue-stack path computes reward as the change in account equity at mark, with the fee of each fill deducted via the stack's fee schedule. An order that was resting on the book pays the maker fee, any other the taker fee; `is_maker=True` or `is_maker=False` charges every fill the same way. Funding accrued by the schedule and realized PnL on close are folded into equity automatically.

An episode is over at the last trade of the tape (`truncated`) or at a liquidation (`terminated`). A `step()` past the last trade, or before the first `reset()`, raises `RuntimeError`.

## Venue-stack backed env

```python
import lrvx
from lrvx.rl_env import LrvxTradingEnv

stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0)

env = LrvxTradingEnv.from_venue_stack(
    stack,
    tape="./tapes/btc-2026-05-07",
    qty=0.01,
    window_size=16,
    symbol_id=1,
)
```

What changes versus `from_tape`:

- `step()` moves `stack.clock()` to the time of the current trade, submits orders through `stack.executor()` (the same `VenueExecutor` returned to any other Python caller of the stack), feeds the current trade tick to the matching engine, and drains the resulting fills. Rate limits and outages are therefore counted in the time of the tape. The order of an action goes out at the time of the trade after the observation it answers, before that trade is matched; the live policy sends it at the time of the observation.
- Funding is charged at the times of `stack.funding()`, to the position held before the order of the step and at the price of the current trade. The venue profiles have a rate of zero: set one with `stack.funding().set_constant_rate(rate)`.
- Fees come from `stack.fees().fee_for(...)` and are deducted from account equity on every fill. The fee schedule's 30d rolling notional advances on each fill, so the tier moves with the traded volume. The volume of a fill counts towards the fees of the later ones, as in a backtest.
- The cross-margin Account's `set_mark` is called every step, and `stack.liquidation().on_mark(...)` runs the liquidation walk. Episodes terminate on the first liquidation event.
- Reward is the change in `account.equity() + account.total_unrealised_pnl()` since the previous step. Fees, funding accruals, realized PnL on close, and unrealized PnL on mark all fold in naturally.
- `info` gains `equity`, `unrealized_pnl`, `equity_at_mark`, `fee_tier`, `funding` (what this step added to the equity, negative when the account paid), and `liquidation_outcome` fields so the agent's training loop can log the venue-side state. `reset()` puts the starting `equity_at_mark` into its `info` too.
- `reset()` brings the whole stack back to the start: the account and the insurance fund as they were when the env was constructed, no orders, fills or last prices in the executor, the rate limit as it was installed, and the clock at the first trade. The same actions give the same observations, rewards and fills in every episode.

Same strategy class, same data, the only thing that differs from `from_tape` is the realism around the fills. Pick this path for any training that will hand the trained policy to `PaperBroker` or `CcxtBroker` — the physics will match.

## Continuous actions

`from_venue_stack` defaults to a continuous action space — a `Box((3,))` with one axis for signed quantity, one for price offset in ticks, one for time-in-force. Discrete(3) stays available as `action_mode="discrete"`.

| Axis | Range | Meaning |
|---|---|---|
| 0 | `[-1.0, +1.0]` | The wanted position as a fraction of `max_position`. `+1.0` = full long, `-1.0` = full short, `0.0` = flat |
| 1 | `[-N, +N]` ticks (`N = max_price_offset_ticks`, default 50) | Limit price offset from the last trade. Positive is towards the other side of the book, negative away from it. `0` means market |
| 2 | `[0.0, 2.0]` | TIF, rounded to int: `0=GTC`, `1=IOC`, `2=Post-only` |

```python
env = LrvxTradingEnv.from_venue_stack(
    stack, tape=tape,
    qty=0.01, max_position=0.05,
    tick_size=0.01,
    max_price_offset_ticks=50,
    # action_mode="continuous" is the default
)
# action: [signed_qty_fraction, price_offset_ticks, tif_flag]
obs, info = env.reset()
obs, reward, term, trunc, info = env.step([0.5, 0.0, 0.0])    # to 50% of max_position at the market
obs, reward, term, trunc, info = env.step([-1.0, -2.0, 2.0])  # to full short: post-only sell 2 ticks above the last trade
```

Decode rules:

- `price_offset_ticks == 0` (after rounding) means **market order** — TIF axis is ignored, the order routes through the executor at the most recent trade price.
- `price_offset_ticks != 0` means **limit order**. The price is `last + offset * tick_size * side_sign`, where `last` is the price of the last trade the agent has seen (the env does not read the best bid and ask) and `side_sign` is `+1` for buys, `-1` for sells. A buy at `-2` waits two ticks below the last trade, a sell at `-2` two ticks above it.
- The TIF axis rounds to the nearest int. Out-of-range values are clipped to the box bounds.
- Out-of-bounds actions are **clipped** (not raised). A `RuntimeWarning` is emitted and `info["action_clipped"] = True` so a learner that occasionally samples outside the box does not crash the env. An action with NaN or infinity in it raises `ValueError`: the model has diverged.

Pass `action_mode="discrete"` to keep the `Discrete(3)` interface instead. Multi-symbol mode requires `action_mode="continuous"`.

### Orders on the way

The first axis is a position, not an order size, and an order can take many steps to fill. Each step therefore works with the orders that are already out:

- Orders towards the wanted position stay and count. Only what is still missing is sent, so repeating an action does not repeat the order.
- Orders in the other direction, and orders that go further than the wanted position, are canceled.
- A market action cancels the resting limit orders and sends the whole difference at once.
- An order counts until the venue confirms that it has ended. If a cancel gets no answer, it is asked for again after a second.
- A resting order keeps its price for as long as the wanted position stays the same. To move it, ask for a different position first.
- In the discrete action space `0` does nothing: it sends no order and cancels none.

However the orders fill, the position never goes beyond the wanted ones.

## Open-order observation slots

In venue-stack mode the observation gains a configurable bank of open-order slots. Each slot is four floats — signed qty remaining (as a fraction of `max_position`), age in steps (as a fraction of `window_size`), distance from the latest price in ticks (as a fraction of `max_price_offset_ticks`, clipped to `[-1, 1]`), and a queue position proxy in `[0, 1]`. Unused slots are zero-padded so the observation shape stays constant.

`n_open_slots` defaults to 4 in single-symbol venue-stack mode, 2 *per symbol* in multi-symbol mode, and 0 in the bare `from_tape` path (no executor → no resting orders to track). Set it explicitly to override:

```python
env = LrvxTradingEnv.from_venue_stack(
    stack, tape=tape, qty=0.01,
    n_open_slots=8,   # carry up to 8 resting orders in the obs
)
# observation_space.shape == (window_size + 2 + 4 * 8,)
```

When the agent submits a non-market order through the venue executor it is recorded; fills bump down the remaining quantity, and the entry drops off when `qty_remaining ≤ 0` or the order is canceled. The slot ordering is stable by submit step, so the same resting order keeps the same slot index across observations.

`info["open_orders"]` exposes the count of currently-resting orders for logging.

## Reject penalty

`info["rejected"]` is `True` when the venue refused an order of this step, for example because of the rate limit or because a post-only order would have crossed. It is read from the order events of the executor. An order the venue canceled, such as an IOC order without a fill, is not a refused one; both leave the open orders.

An order sent during an outage is not refused either. The executor holds it back and sends it after the outage, so until then it counts as open.

Set `reject_penalty=...` at construction to subtract that amount from the reward for each refused order. In multi-symbol mode one step can send several.

```python
env = LrvxTradingEnv.from_venue_stack(
    stack, tape=tape, qty=0.01,
    reject_penalty=10.0,   # subtract 10 from reward on each rejected submit
)
```

Default `0.0` leaves the behaviour untouched. The penalty is on top of the usual equity-delta reward, not a replacement.

## One policy, three deployment modes

The venue-stack-backed env exists to produce a policy you can then run unchanged through `PaperBroker` and `CcxtBroker`. `lrvx.rl_env` ships three small pieces to close that loop:

- `ObservationBuilder` — stateful builder that turns a stream of trades plus a current position into the same observation vector the env uses. Plug live ticks via `on_trade(price)`, update position via `set_position`, and call `build()` whenever the model needs an input.
- `ActionDecoder` — pure function that maps a continuous `Box((3,))` action to a structured intent (market or limit, side, quantity, price, TIF). Same decode logic the env uses internally.
- `make_rl_policy` — produces a `lrvx.Strategy` subclass that on every `on_trade` updates the builder, runs `model.predict(obs)`, decodes, and emits the corresponding order through the runner's signal callback.

```python
import asyncio
import lrvx
from lrvx.rl_env import (
    LrvxTradingEnv, ObservationBuilder, ActionDecoder, make_rl_policy,
)
from stable_baselines3 import PPO

# 1. Train on a tape via the venue-stack-backed env
stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0)
env = LrvxTradingEnv.from_venue_stack(
    stack, tape="./tapes/btc-2026-05-07",
    qty=0.01, max_position=0.05,
    tick_size=0.01, max_price_offset_ticks=50,
    n_open_slots=4,
)
model = PPO("MlpPolicy", env, verbose=1).learn(total_timesteps=100_000)

# 2. Wrap it as a lrvx.Strategy via the shared builder + decoder
builder = ObservationBuilder(
    window_size=env.window_size, n_open_slots=env.n_open_slots,
    tick_size=env.tick_size,
    max_price_offset_ticks=env.max_price_offset_ticks,
    max_position=env.max_position,
)
decoder = ActionDecoder(
    max_position=env.max_position,
    tick_size=env.tick_size,
    max_price_offset_ticks=env.max_price_offset_ticks,
)
policy = make_rl_policy(
    model, symbol_id=1,
    observation_builder=builder, action_decoder=decoder,
)

# 3a. Paper trading — same policy, live feed, simulated fills
from lrvx.paper import PaperBroker

broker = PaperBroker(registry=registry)
broker.set_strategy(policy)   # the broker owns its BacktestRunner session
broker.start()
# feed trades from your live source:
#   broker.observe_trade(symbol_id, price, qty, is_buy, ts_ns)

# 3b. Live — swap PaperBroker for CcxtBroker, the policy is unchanged
from lrvx.ccxt import CcxtBroker

async def live():
    async with CcxtBroker("binanceusdm", api_key="...", secret="...") as broker:
        await broker.add_symbol("BTC/USDT:USDT")   # tick size from the market
        broker.add_strategy(policy)
        await broker.run()

asyncio.run(live())
```

`PaperBroker` and `CcxtBroker` are in `lrvx.paper` and
`lrvx.ccxt`; neither is re-exported at the top level. Each owns
its own `Runner` (and `CcxtBroker` its own `SymbolRegistry`), so
there is no separate `Runner` to construct. `CcxtBroker`'s first
argument is a ccxt.pro exchange *id* string, not an exchange object;
pass a constructed exchange through `exchange=` only for tests.

The env and the live policy share the code that builds the observation, reads the action and follows the orders. Over the same trades and the same venue settings they send the same orders; the [alpha-decay gate](#alpha-decay-gate) checks that. What differs live is the venue: a real exchange has its own latency, queue and fills, and a trade can arrive before the answer to an order.

Things to know when the policy runs live:

- Every start of the strategy begins a new episode: the position is taken from the runner, the open orders and the price window start empty. Cancel what an earlier run left on the book first: the policy does not know those orders.
- An order that a risk manager or another check dropped before it reached the venue is not counted, and the next trade decides again.
- When the outcome of an order is unknown, for example after a network error, it counts as open until an order event says otherwise. The policy does not send it a second time.

## Walk-forward training

Training on the whole tape and reporting that number is the most common way RL trading projects fool themselves. `WalkForwardRL` ships the same anchored / sliding window discipline `WalkForwardRunner` uses for supervised backtests, with a fresh `VenueStack` per fold so no fee tier, rolling notional, or insurance fund state leaks across folds.

```python
import lrvx
from lrvx.rl_env import WalkForwardRL
from stable_baselines3 import PPO

wf = WalkForwardRL(
    venue_stack_factory=lambda: lrvx.VenueStack.binance_um_futures(42, 10_000.0),
    tape="./tapes/btc-2026-05",
    train_window_days=14,
    test_window_days=3,
    n_folds=6,
    mode="anchored",     # or "sliding"
    env_kwargs={
        "qty": 0.01, "max_position": 0.05,
        "window_size": 32, "tick_size": 0.01,
        "max_price_offset_ticks": 50,
        "n_open_slots": 4,
    },
)

for train_env, test_env in wf:
    model = PPO("MlpPolicy", train_env, verbose=0).learn(100_000)
    metrics = wf.evaluate(model, test_env)
    print(f"  fold return {metrics['return_pct']:+.2f}% "
          f"sharpe {metrics['sharpe']:+.2f} "
          f"dd {metrics['max_drawdown_pct']:.2f}%")

agg = wf.aggregate()
print(
    f"\nfolds={agg['n_folds']}  "
    f"mean={agg['mean_return_pct']:+.2f}%  std={agg['std_return_pct']:.2f}  "
    f"sign-match={agg['sign_match']:.0%}  worst={agg['worst_return_pct']:+.2f}%"
)
```

What the modes do:

- **`anchored`** — the train window starts at the first trade and expands fold by fold. Test windows tile forward in `test_window_days` steps. Models trained on every fold see all prior history.
- **`sliding`** — both windows slide forward together by `test_window_days` per fold. Each model sees only the most recent `train_window_days` of history. Use this when you suspect regime drift.

The aggregate schema (`mean_return_pct`, `std_return_pct`, `sign_match`, `worst_return_pct`, `mean_sharpe`, `mean_max_drawdown_pct`, `n_folds`) matches the supervised walk-forward output, so RL and non-RL sweeps land in one comparison table.

## Multi-symbol portfolios

Pass `tapes={symbol_id: tape, ...}` instead of `tape=...` to switch the env into multi-symbol mode. Observation and action spaces become Dict-shaped, the cross-margin Account walks every event's mark, and the agent sees an account-level slot alongside the per-symbol slots.

```python
import lrvx
from lrvx.rl_env import LrvxTradingEnv

stack = lrvx.VenueStack.binance_um_futures(account_id=1, equity=10_000.0)

env = LrvxTradingEnv.from_venue_stack(
    stack,
    tapes={
        1: "./tapes/btcusdt-2026-05-07",   # symbol id 1
        2: "./tapes/ethusdt-2026-05-07",   # symbol id 2
    },
    qty=0.01,
    max_position=0.05,
    window_size=32,
    tick_size=0.01,
    n_open_slots=2,           # per symbol; 2 is also the multi-symbol default
)

# Dict observation: {"1": Box((window+2+4*n_open,)), "2": Box(...), "account": Box((3,))}
# Dict action:      {"1": Box((3,)), "2": Box((3,))}
obs, info = env.reset(seed=0)

# Long BTC, short ETH market orders
action = {"1": [+1.0, 0.0, 0.0], "2": [-1.0, 0.0, 0.0]}
obs, reward, terminated, truncated, info = env.step(action)
```

What the multi-symbol path does:

- All per-symbol tapes are sorted into a single event stream by `ts_ns`. One env step consumes exactly one event; the event's symbol gets its mark and price-window updated.
- Positions, entry prices, open orders, and observation builders are tracked separately for each symbol. Switching one symbol's position has no effect on another's bookkeeping.
- All positions share the stack's single cross-margin Account. After every event the liquidation engine walks; the first liquidation event terminates the episode.
- The `"account"` observation key carries `[equity, total_notional, total_unrealized_pnl]`. The agent learns portfolio-level risk through this slot.
- Multi-symbol mode requires `action_mode="continuous"`. The Discrete(3) shorthand does not generalise meaningfully to a dict-of-actions.

Stable-Baselines3 takes a Dict observation with `MultiInputPolicy`, but no Dict action. Give it one flat `Box` instead:

```python
import gymnasium as gym
import numpy as np
from stable_baselines3 import PPO

class FlatActions(gym.ActionWrapper):
    def __init__(self, env):
        super().__init__(env)
        boxes = env.action_space.spaces
        self.symbols = list(boxes)
        self.action_space = gym.spaces.Box(
            np.concatenate([box.low for box in boxes.values()]),
            np.concatenate([box.high for box in boxes.values()]),
            dtype=np.float32,
        )

    def action(self, action):
        return dict(zip(self.symbols, np.split(action, len(self.symbols))))

env = gym.wrappers.RescaleAction(FlatActions(env), -1.0, 1.0)
model = PPO("MultiInputPolicy", env, verbose=1).learn(total_timesteps=100_000)
```

For RLlib see their `Multi-Agent` and `Dict` guides.

## Alpha-decay gate

`scripts/rl_alpha_decay_gate.py` checks that the env and the live policy trade the same. It runs two fixed policies, one with market orders and one with resting orders, through `LrvxTradingEnv` and, as a strategy made by `make_rl_policy`, through `BacktestRunner`, over the same tape and two equal venue stacks. Then it compares the changes of equity.

```bash
python scripts/rl_alpha_decay_gate.py
```

Output:

```
# generated 4000 synthetic trades (seed=42)
market orders: fills env=619 live=619, change of equity env=-1208.6832 live=-1208.6832, decay=0.0000% (cap=0.0001%)
resting orders: fills env=296 live=296, change of equity env=-270.4762 live=-270.4762, decay=0.0000% (cap=0.0001%)
PASS: decay within cap
```

The decay is the difference as a fraction of the larger of the two changes. The gate exits with 1 when it exceeds `--max-decay` or when only one of the two traded, and with 2 when neither did, since then nothing was compared.

The gate runs in CI. A failure means that a change moved the env and the live policy apart, so what a model learned in one no longer holds in the other. It does not measure whether a policy makes money: the two fixed ones lose.

The tape is synthetic and follows from `--seed`, so no market data is in the repo. `--tape /path/to/real.lrvx` runs the gate over a tape of your own.

## stable_baselines3

```python
import gymnasium as gym
from stable_baselines3 import PPO
from lrvx.rl_env import LrvxTradingEnv

env = LrvxTradingEnv.from_venue_stack(stack, tape=tape, qty=0.01)
env = gym.wrappers.RescaleAction(env, -1.0, 1.0)
model = PPO("MlpPolicy", env, verbose=1)
model.learn(total_timesteps=100_000)
```

`MlpPolicy` handles the `Box` action space. PPO and other algorithms for continuous actions expect every axis to be between -1 and 1, which `RescaleAction` does; without it the price offset would hardly leave zero.

A model trained behind a wrapper returns the actions of the wrapper. To run it with `make_rl_policy`, scale them back:

```python
class Rescaled:
    def __init__(self, model, env):
        self.model, self.env = model, env

    def predict(self, observation, deterministic=True):
        action, state = self.model.predict(observation, deterministic=deterministic)
        return self.env.action(action), state

policy = make_rl_policy(
    Rescaled(model, env), symbol_id=1,
    observation_builder=builder, action_decoder=decoder,
)
```

For algorithms with discrete actions only, such as DQN, use `action_mode="discrete"` or `from_tape`, whose action space is `Discrete(3)`.

## What this is not

- A live agent runtime. The env consumes a captured tape; for live RL you need an outer loop that feeds new trades and re-runs the policy. The same `step` / `reset` API applies, but the data plumbing is up to you.
- A multi-symbol simulator in the bare `from_tape` path. `from_tape` is single-symbol and `Discrete(3)` only; multi-symbol portfolios and the continuous `Box` action space require `from_venue_stack`.

## See also

* [Record and replay tapes](tape-record.md). The format the env consumes.
* [Backtest with realistic fills](backtest-realistic-fills.md). Slippage and queue knobs on the simulator side.
* [Backtest with latency](backtest-with-latency.md). Latency primitives that pair with the env when you want fill realism.
