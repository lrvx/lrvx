#pragma once

#include <cmath>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lrvx/aggregator/bar.h"
#include "lrvx/common.h"
#include "lrvx/error/lrvx_error.h"

namespace lrvx::indicator
{

// Indicator computation graph with dependency resolution.
//
// Register nodes with dependencies. require() computes only what's needed,
// in the right order, caching results.
//
//   IndicatorGraph g;
//   g.setBars(0, myBars);
//
//   g.addNode("atr14", {}, [](auto& g, auto sym) {
//       return ATR(14).compute(g.high(sym), g.low(sym), g.close(sym));
//   });
//   g.addNode("ema50", {}, [](auto& g, auto sym) {
//       return EMA(50).compute(g.close(sym));
//   });
//   g.addNode("norm_slope", {"ema50", "atr14"}, [](auto& g, auto sym) {
//       auto slope = Slope(1).compute(*g.get(sym, "ema50"));
//       auto& atr = *g.get(sym, "atr14");
//       // ...
//   });
//
//   auto& ns = g.require(0, "norm_slope");
//   // computed: ema50, atr14, norm_slope (only what's needed)

class IndicatorGraph
{
 public:
  using ComputeFn = std::function<std::vector<double>(IndicatorGraph&, SymbolId)>;

  void setBars(SymbolId symbol, std::span<const Bar> bars)
  {
    _bars[symbol] = {bars.begin(), bars.end()};
    invalidate(symbol);
  }

  std::span<const Bar> bars(SymbolId symbol) const
  {
    auto it = _bars.find(symbol);
    return it != _bars.end() ? std::span<const Bar>(it->second) : std::span<const Bar>{};
  }

  const std::vector<double>& close(SymbolId sym)
  {
    return fieldCache(sym, 0, [](const Bar& b)
                      { return b.close.toDouble(); });
  }
  const std::vector<double>& high(SymbolId sym)
  {
    return fieldCache(sym, 1, [](const Bar& b)
                      { return b.high.toDouble(); });
  }
  const std::vector<double>& low(SymbolId sym)
  {
    return fieldCache(sym, 2, [](const Bar& b)
                      { return b.low.toDouble(); });
  }
  const std::vector<double>& volume(SymbolId sym)
  {
    return fieldCache(sym, 3, [](const Bar& b)
                      { return b.volume.toDouble(); });
  }

  // A name that is already there gets the new node. Every cached result is
  // dropped then: any of them may have been computed from the old one.
  void addNode(const std::string& name, std::vector<std::string> deps, ComputeFn fn)
  {
    if (!_nodes.insert_or_assign(name, Node{std::move(deps), std::move(fn)}).second)
    {
      _cache.clear();
    }
  }

  const std::vector<double>& require(SymbolId symbol, const std::string& name)
  {
    auto key = CacheKey{symbol, name};
    auto it = _cache.find(key);
    if (it != _cache.end())
    {
      return it->second;
    }

    auto nodeIt = _nodes.find(name);
    if (nodeIt == _nodes.end())
    {
      throwUnknownNode(name);
    }

    auto cycleKey = CacheKey{symbol, name};
    if (_computing.count(cycleKey))
    {
      throwCircularDependency(name);
    }
    // Scope guard: erase cycleKey on every exit path, including an exception
    // thrown by a dependency or by this node's own compute function. Without
    // this, a node that throws once stays marked "in progress" forever --
    // every later require() for it reports a phantom circular dependency
    // instead of retrying the computation.
    _computing.insert(cycleKey);
    ComputingGuard computingGuard{_computing, cycleKey};

    for (const auto& dep : nodeIt->second.deps)
    {
      require(symbol, dep);
    }

    auto result = nodeIt->second.fn(*this, symbol);
    return _cache.emplace(key, std::move(result)).first->second;
  }

  const std::vector<double>* get(SymbolId symbol, const std::string& name) const
  {
    auto it = _cache.find(CacheKey{symbol, name});
    return it != _cache.end() ? &it->second : nullptr;
  }

  void invalidate(SymbolId symbol)
  {
    for (auto it = _cache.begin(); it != _cache.end();)
    {
      if (it->first.first == symbol)
      {
        it = _cache.erase(it);
      }
      else
      {
        ++it;
      }
    }
    for (auto it = _fields.begin(); it != _fields.end();)
    {
      if (it->first.first == symbol)
      {
        it = _fields.erase(it);
      }
      else
      {
        ++it;
      }
    }
    // Defense in depth alongside the ComputingGuard in require(): a stray
    // "in progress" marker for this symbol should not survive an
    // invalidation either. In normal operation the guard already erases
    // every key it inserts, so this is a no-op; it only matters if some
    // future caller re-enters the graph in a way the guard doesn't see.
    for (auto it = _computing.begin(); it != _computing.end();)
    {
      if (it->first == symbol)
      {
        it = _computing.erase(it);
      }
      else
      {
        ++it;
      }
    }
  }

  void invalidateAll()
  {
    _cache.clear();
    _fields.clear();
    _computing.clear();
  }

  // ── Streaming path ─────────────────────────────────────────────────
  // Append one bar; cached node results for that symbol are invalidated.
  // Combines naturally with set_bars: set_bars seeds, then step appends.
  void step(SymbolId symbol, const Bar& bar)
  {
    _bars[symbol].push_back(bar);
    invalidate(symbol);
  }

  // Latest value of a given node for the symbol. NaN if no bars yet, if the
  // node hasn't warmed up, or if a compute function throws. Triggers compute
  // on first access for the current bar. Throws what require() throws for an
  // unknown name or dependency (E_GRAPH_001) and for a cycle (E_GRAPH_002).
  double current(SymbolId symbol, const std::string& name)
  {
    if (get(symbol, name) == nullptr)
    {
      std::unordered_map<std::string, bool> checked;
      checkDependencies(name, checked);
    }
    try
    {
      const auto& v = require(symbol, name);
      return v.empty() ? std::nan("") : v.back();
    }
    catch (...)
    {
      return std::nan("");
    }
  }

  size_t barCount(SymbolId symbol) const
  {
    auto it = _bars.find(symbol);
    return it != _bars.end() ? it->second.size() : 0;
  }

  void reset(SymbolId symbol)
  {
    _bars.erase(symbol);
    invalidate(symbol);
  }

  void resetAll()
  {
    _bars.clear();
    invalidateAll();
  }

  // Compatibility shim for code that used the old StreamingIndicatorGraph
  // pattern of "batch graph held inside streaming graph". Now the same
  // object IS the batch graph.
  IndicatorGraph& batchGraph() { return *this; }
  const IndicatorGraph& batchGraph() const { return *this; }

 private:
  struct Node
  {
    std::vector<std::string> deps;
    ComputeFn fn;
  };

  [[noreturn]] static void throwUnknownNode(const std::string& name)
  {
    throw lrvx::LrvxError(
        "E_GRAPH_001",
        "Indicator graph: unknown node '" + name +
            "'. Make sure every dependency is added with add_node() before use.");
  }

  [[noreturn]] static void throwCircularDependency(const std::string& name)
  {
    throw lrvx::LrvxError(
        "E_GRAPH_002",
        "Indicator graph: circular dependency at '" + name +
            "'. A node depends on itself transitively; break the cycle.");
  }

  // Walks the declared dependencies without computing anything. `checked`
  // holds false for a node whose dependencies are being walked, true after.
  void checkDependencies(const std::string& name,
                         std::unordered_map<std::string, bool>& checked) const
  {
    const auto [it, isNew] = checked.emplace(name, false);
    if (!isNew)
    {
      if (!it->second)
      {
        throwCircularDependency(name);
      }
      return;
    }
    auto nodeIt = _nodes.find(name);
    if (nodeIt == _nodes.end())
    {
      throwUnknownNode(name);
    }
    for (const auto& dep : nodeIt->second.deps)
    {
      checkDependencies(dep, checked);
    }
    checked[name] = true;
  }

  using CacheKey = std::pair<SymbolId, std::string>;
  struct CacheKeyHash
  {
    size_t operator()(const CacheKey& k) const
    {
      return std::hash<SymbolId>{}(k.first) ^ (std::hash<std::string>{}(k.second) * 2654435761u);
    }
  };

  using FieldKey = std::pair<SymbolId, int>;
  struct FieldKeyHash
  {
    size_t operator()(const FieldKey& k) const
    {
      return std::hash<SymbolId>{}(k.first) ^ (std::hash<int>{}(k.second) * 2654435761u);
    }
  };

  // RAII guard used by require() to erase a _computing entry on every exit
  // path (normal return or exception), so a node that throws once does not
  // stay marked "in progress" forever.
  struct ComputingGuard
  {
    std::unordered_set<CacheKey, CacheKeyHash>& set;
    const CacheKey& key;
    ~ComputingGuard() { set.erase(key); }
  };

  template <typename Fn>
  const std::vector<double>& fieldCache(SymbolId symbol, int fieldIdx, Fn fn)
  {
    auto key = FieldKey{symbol, fieldIdx};
    auto it = _fields.find(key);
    if (it != _fields.end())
    {
      return it->second;
    }
    auto b = bars(symbol);
    std::vector<double> out(b.size());
    for (size_t i = 0; i < b.size(); ++i)
    {
      out[i] = fn(b[i]);
    }
    return _fields.emplace(key, std::move(out)).first->second;
  }

  std::unordered_map<SymbolId, std::vector<Bar>> _bars;
  std::unordered_map<std::string, Node> _nodes;
  std::unordered_map<CacheKey, std::vector<double>, CacheKeyHash> _cache;
  std::unordered_map<FieldKey, std::vector<double>, FieldKeyHash> _fields;
  std::unordered_set<CacheKey, CacheKeyHash> _computing;
};

}  // namespace lrvx::indicator
