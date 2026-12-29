# Control a running engine over HTTP

`lrvx.control_server.ControlServer` is a small HTTP server that you start inside your own lrvx process. Through it a script, a dashboard or an AI agent can place and cancel orders, flatten positions, flip the kill switch and read what the strategies are doing. It listens on localhost, every request carries a token, and by default a request that would change something is only a dry run.

[`lrvx engine sim`](engine-sim.md) starts one for you. This page is about adding it to your own app.

## Start the server

```python
import secrets
from pathlib import Path

import lrvx
from lrvx.control_server import ControlServer

executor = lrvx.SimulatedExecutor()  # or your own executor
kill_switch = MyKillSwitch()         # any object with .set(active, reason)

read_token = secrets.token_urlsafe(32)
paper_token = secrets.token_urlsafe(32)

server = ControlServer(
    tokens={read_token: "read", paper_token: "paper"},
    executor=executor,
    kill_switch=kill_switch,
    audit_sink=Path("control-audit.jsonl"),
    host="127.0.0.1",
    port=8765,
)
server.start()

# ... your runner loop ...

server.stop()
```

The executor needs `submit_order(id, side, price, quantity, type=, symbol=)`, `cancel_order(id)` and `cancel_all(symbol)`, which is what `lrvx.SimulatedExecutor` has.

Keep the tokens out of source control.

## Call it

Every request needs the token in the `Authorization` header:

```bash
curl -H "Authorization: Bearer $TOKEN" http://127.0.0.1:8765/health
```

`/health` is the only `GET`. Everything else is a `POST` with a JSON object as its body:

```bash
curl -H "Authorization: Bearer $TOKEN" http://127.0.0.1:8765/place_order \
  -d '{"account": "paper-1", "symbol": 1, "side": "buy", "qty": 0.1, "type": "market"}'
```

```json
{"accepted": true, "dry_run": true, "order_id": 1, "reason": "", "effects": [], "audit_id": "fc7e8e1a0792498584ef587a05f98dac"}
```

This was a dry run, so nothing was sent. Add `"dry_run": false` to send the order.

A refused request answers with `error` and one of these codes: `400` for a bad argument, `401` for a missing or unknown token, `403` for a token that may not do this, `404` for an unknown path, `429` for too many requests, `500` when the code behind the server failed.

## What each token may do

| Scope | Reads | Changes |
|---|---|---|
| `read` | everything | nothing |
| `paper` | everything | orders for the account `paper` and accounts whose name starts with `paper-` |
| `live` | everything | orders for any account, and the kill switch |

The server compares the account name in the request with the scope of the token. It does not route by account: every order goes to the one executor you gave it, whatever the account is called. Do not give a `paper` token to a server whose executor trades real money.

## Requests that change something

| Path | Arguments | What it does |
|---|---|---|
| `/place_order` | `account`, `symbol`, `side` (`buy` or `sell`), `qty`, `type` (`market` or `limit`), `price`, `reason`, `approve_token` | Sends one order. With a `live` token it needs an `approve_token`, see below |
| `/cancel_order` | `account`, `order_id` | Cancels one order |
| `/cancel_all` | `account`, `symbol` | Cancels every open order of one symbol. Always pass `symbol`: without it the executor is asked to cancel symbol 0 |
| `/flatten_positions` | `account`, `symbol` | Closes positions with market orders in the opposite direction, all of them or those of one symbol. Needs a `positions` callable that returns rows with `symbol`, `qty` and, if you have several accounts, `account` |
| `/set_kill_switch` | `active`, `reason` | Calls `set(active, reason)` on your kill switch. `live` tokens only |

`symbol` is the numeric symbol id. `account` is required everywhere except in `/set_kill_switch`.

The server passes the kill switch on to your engine and does not look at it again, so `/place_order` still sends orders while the switch is on. If it has to stop those too, check it in your executor.

### Dry run

Each of these requests takes `dry_run`, which is `true` when you leave it out. A dry run goes through all the checks, is written to the audit log and uses up the rate limit and the approval, but sends nothing. `effects` is empty, except for `/flatten_positions`, where it lists the orders that would be sent.

Only the JSON value `false` turns the dry run off. `null`, `0` and `"false"` are refused with `400`. To make real requests the default, create the server with `require_dry_run_default=False`.

### Approval for live orders

`/place_order` with a `live` token is refused without an `approve_token`, on a dry run too. Your app issues one for the person who approves the order:

```python
print(server.issue_approval())
```

It works once and for 60 seconds (`approval_ttl_s`). Show it to the operator in a channel that the program calling the server cannot read. Otherwise that program approves its own orders.

The other requests need no approval, `/flatten_positions` included: a `live` token alone can close every position.

### Rate limits

Each token may send one order request per second (`/place_order` and `/flatten_positions` count together), 100 cancels per second, and five kill switch requests in a row, then one every two seconds. Change them with `rate_limits`.

## Requests that only read

Any token can call these. The answers come from callables that you pass when you create the server. If you leave one out, its request answers with empty data and a `note`.

| Path | Arguments | Answered by |
|---|---|---|
| `/list_strategies` | | `strategies()`, rows with `name`, `status` and `symbols` |
| `/get_strategy_state` | `name` | `strategy_state_provider(name)` |
| `/get_indicator_values` | `strategy`, `name` | `indicator_provider(strategy, name)` |
| `/get_event_log` | `strategy`, `type`, `from_ts_ns`, `to_ts_ns`, `limit` (100) | `event_log` |
| `/explain_decision` | `event_id`, `max_depth` (32) | `event_log` |
| `/replay_window`, `/whatif` | anything | `replay_callback(args)` |

```python
from lrvx.event_log import EventLog

event_log = EventLog(capacity=10_000)

server = ControlServer(
    tokens={read_token: "read"},
    strategies=lambda: [
        {"name": name, "status": "running", "symbols": [1]} for name in my_strategies
    ],
    strategy_state_provider=lambda name: (
        my_strategies[name].get_state() if name in my_strategies else None
    ),
    indicator_provider=lambda strategy, name: [
        {"name": ind.name, "value": ind.value}
        for ind in my_strategies[strategy].indicators
        if name is None or ind.name == name
    ],
    event_log=event_log,
    replay_callback=run_replay,
)
```

`replay_callback` gets the body of the request as a dict and returns a dict that can be written as JSON. It runs inside the request, so the caller waits until it is done.

### Why did this order go out?

The server does not fill the event log. Write to it from your own callbacks, and name the event that caused each new one:

```python
signal = event_log.emit("signal", strategy="ema-trend", payload={"side": "buy", "price": 67432.10})
order = event_log.emit("order", strategy="ema-trend", causal_parent_id=signal.event_id,
                       payload={"order_id": 1234, "qty": 0.1})
fill = event_log.emit("fill", strategy="ema-trend", causal_parent_id=order.event_id,
                      payload={"price": 67432.50, "qty": 0.1})
```

`/explain_decision` with the id of the fill then returns the fill, the order and the signal, in that order. The log keeps the last `capacity` events in memory, and a restart clears it.

`/get_event_log` lists events from the oldest to the newest and stops at `limit`. To get recent ones, pass `from_ts_ns`.

## The audit log

Every `POST` to one of the paths above with a valid token is recorded, refused ones included. A record holds the scope, the arguments, whether the request was a dry run, its effects and the error. `approve_token` is hidden, and only the first characters of the caller's token are kept. With `audit_sink` the records go to that file, one JSON object per line. Without it they go to the `lrvx.control_server` logger at the `INFO` level.

## See also

- [Run a paper engine with `lrvx engine sim`](engine-sim.md), which starts this server around a recorded tape
- [Paper trading](paper-trading.md), to run a strategy on a live feed without sending orders to the exchange
- [Portfolio-level risk](portfolio-risk.md), for a kill switch that trips by itself
