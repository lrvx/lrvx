---
code: E_GRAPH_001
title: Unknown indicator graph node
severity: error
since: 0.5.7
---

# E_GRAPH_001 — Unknown indicator graph node

The indicator pipeline asked for a node by name, but no node with that
name has been registered. The error message includes the missing
node name. `require()` and `current()` both raise it.

## How to fix

Register every node before requiring it:

```python
from lrvx import IndicatorGraph, ema

g = IndicatorGraph()
g.add_node("close", deps=[], fn=lambda g, s: g.close(s))
g.add_node("ema_fast", deps=["close"], fn=lambda g, s: ema(g.get(s, "close"), 12))
g.add_node("ema_slow", deps=["close"], fn=lambda g, s: ema(g.get(s, "close"), 26))
g.add_node("macd", deps=["ema_fast", "ema_slow"],
           fn=lambda g, s: g.get(s, "ema_fast") - g.get(s, "ema_slow"))
# macd → ema_fast → close — all required nodes exist
```

Each `fn` is called as `fn(graph, symbol)` and reads its dependencies with
`graph.get(symbol, name)`.

## Common causes

- Typo in a `deps=[...]` list — case-sensitive.
- Forgetting to register a feature column that the strategy uses.
- Renaming a node and missing one of its dependents.
