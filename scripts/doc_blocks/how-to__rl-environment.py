import asyncio
import random
import sys
import types

try:
    import gymnasium            # CI has it, a developer may not
except ImportError:
    gymnasium = None

random.seed(1)                  # action_space.sample()
HOUR = 60 * MINUTE
for name in ("bybit-btc-2026-05-07", "btc-2026-05-07", "btcusdt-2026-05-07"):
    given_tape(f"tapes/{name}")
given_tape("tapes/ethusdt-2026-05-07", symbols=(2,), seed=2)
given_tape("tapes/btc-2026-05", rows=33 * 24, step=HOUR)
path = "tapes/btc-2026-05-07"
# Two flat prices: a limit order two ticks away rests, then the lower price fills it.
tape = [(T0 + i * 1_000_000_000, 100.0 if i < 100 else 99.9, 1.0, i % 2) for i in range(600)]
registry = lrvx.SymbolRegistry()
registry.add_symbol("binance", "BTCUSDT", tick_size=0.01)


class PPO:
    """Stands in for stable_baselines3.PPO, which CI does not have: always long.
    It refuses what the real one refuses."""
    seen = []

    def __init__(self, policy, env, verbose=0):
        if gymnasium and not isinstance(env, gymnasium.Env):
            raise ValueError(f"The environment is of type {type(env)}, not a Gymnasium environment.")
        self.env = env

    def learn(self, total_timesteps):
        self.env.reset(seed=1)
        for _ in range(20):
            self.env.step(self.env.action_space.sample())
        return self

    def predict(self, obs, deterministic=True):
        self.seen.append(list(obs))
        return np.array([1.0, 0.0, 0.0], dtype=np.float32), None


class Exchange:
    """Stands in for ccxt.pro, which CI does not have: 100 trades, then the end."""
    bought = []

    def __init__(self, config):
        self.prices = iter(given_closes(100))

    async def load_markets(self):
        self.markets = {"BTC/USDT:USDT": {"precision": {"price": 0.01}}}

    async def watch_trades(self, symbol):
        await asyncio.sleep(0)
        for self.last in self.prices:
            return [{"price": self.last, "amount": 1.0, "side": "buy", "timestamp": 1}]
        raise asyncio.CancelledError

    async def wait(self, *args):
        await asyncio.sleep(3600)

    async def nothing(self):
        return []

    async def create_market_buy_order(self, symbol, amount, params=None):
        self.bought.append(amount)
        return {"id": str(len(self.bought)), "symbol": symbol, "side": "buy",
                "status": "closed", "filled": amount, "average": self.last}

    watch_order_book = watch_orders = wait
    fetch_balance = fetch_positions = close = nothing


sys.modules["stable_baselines3"] = types.SimpleNamespace(PPO=PPO)
sys.modules["ccxt"] = types.ModuleType("ccxt")
sys.modules["ccxt"].pro = sys.modules["ccxt.pro"] = types.SimpleNamespace(binanceusdm=Exchange)


def whole_tape_is_played():
    assert info["step"] == 600
    assert abs(total_reward - (info["realized_pnl"] + info["unrealized_pnl"])) < 1e-9


def rewards_add_up():
    env.reset()
    total = penalty = 0.0
    for _ in range(600):
        _, reward, _, _, info = env.step(1)
        total += reward
        penalty += 0.1 * max(0.0, -info["unrealized_pnl"])
    pnl = info["realized_pnl"] + info["unrealized_pnl"]
    assert abs(total + penalty - pnl) < 1e-6, f"rewards {total + penalty:.4f}, PnL {pnl:.4f}"


def orders_are_as_described():
    assert info["position"] == 0.025                                # 50% of 0.05
    assert not info["rejected"] and info["open_orders"] == 1, "the post-only sell was refused"
    assert (len(obs),) == env.observation_space.shape


def position_stays_in_its_limit():
    env.reset()
    for _ in range(300):
        info = env.step([1.0, -2.0, 0.0])[-1]
        assert info["position"] <= 0.05 + 1e-9, f"position {info['position']}, max_position 0.05"


def slots_are_in_the_observation():
    shape = (env.window_size + 2 + 4 * 8,)
    assert env.observation_space.shape == shape == (len(env.reset()[0]),)


def refused_order_costs_the_penalty():
    env.reset()
    env.step([0.0, 0.0, 0.0])
    _, reward, _, _, info = env.step([1.0, 50.0, 2.0])              # a post-only buy that crosses
    assert info["rejected"] and reward == -10.0


def policy_sees_what_it_was_trained_on():
    assert Exchange.bought == [0.05]
    PPO.seen.clear()
    paper = PaperBroker(registry=registry)
    paper.set_strategy(make_rl_policy(model, symbol_id=1, observation_builder=builder,
                                      action_decoder=decoder))
    paper.start()
    for i, price in enumerate(given_closes(50)):
        paper.observe_trade(1, price, 1.0, True, T0 + i * MINUTE)
    fill, = paper.fills_list()
    position, unrealized = PPO.seen[-1][env.window_size:env.window_size + 2]
    right = (price - fill["price"]) * 0.05
    assert abs(unrealized - right) < 1e-9, f"unrealized PnL {unrealized:.4f}, not {right:.4f}"


def actions_are_scaled_back():
    if gymnasium:
        low, high = env.unwrapped.action_space.low, env.unwrapped.action_space.high
        action, _ = Rescaled(model, env).predict([0.0])
        assert np.allclose(action, [high[0], *(low + high)[1:] / 2]), action


def folds_are_scored():
    assert agg["n_folds"] == 6
    right = metrics["total_reward"] / 10_000.0 * 100
    assert abs(metrics["return_pct"] - right) < 1e-9, f"{metrics['return_pct']}%, not {right}%"


def long_btc_short_eth():
    info = {}
    for _ in range(100):
        info = env.step(action)[-1]
        assert abs(info["positions"][2]) <= 0.05 + 1e-9, f"{info['positions']}, max_position 0.05"
    assert info["positions"] == {1: 0.05, 2: -0.05}


AFTER = {
    '"./tapes/bybit-btc-2026-05-07",': whole_tape_is_played,
    "def risk_adjusted_reward(env, ctx):": rewards_add_up,
    "# action: [signed_qty_fraction, price_offset_ticks, tif_flag]":
        lambda: (orders_are_as_described(), position_stays_in_its_limit()),
    "n_open_slots=8,   # carry up to 8 resting orders in the obs": slots_are_in_the_observation,
    "reject_penalty=10.0,   # subtract 10 from reward on each rejected submit":
        refused_order_costs_the_penalty,
    "asyncio.run(live())": policy_sees_what_it_was_trained_on,
    "agg = wf.aggregate()": folds_are_scored,
    "# Long BTC, short ETH market orders": long_btc_short_eth,
    "class Rescaled:": actions_are_scaled_back,
}
RAISES = {"asyncio.run(live())": asyncio.CancelledError}
SKIP = {} if gymnasium else {
    "class FlatActions(gym.ActionWrapper):": "gymnasium is not installed",
    "env = gym.wrappers.RescaleAction(env, -1.0, 1.0)": "gymnasium is not installed",
}
