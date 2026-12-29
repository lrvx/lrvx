#pragma once

#include <cmath>
#include <concepts>
#include <cstdint>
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

// The series of a bar a node can read.
enum class BarField
{
  Close,
  High,
  Low,
  Volume
};

class IndicatorGraph
{
 public:
  using ComputeFn = std::function<std::vector<double>(IndicatorGraph&, SymbolId)>;
  // Runs an indicator over the next stretch of its input, one output per
  // value, and remembers where it stopped.
  using ExtendFn = std::function<void(std::span<const double> input, std::span<double> output)>;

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
    return field(sym, BarField::Close);
  }
  const std::vector<double>& high(SymbolId sym)
  {
    return field(sym, BarField::High);
  }
  const std::vector<double>& low(SymbolId sym)
  {
    return field(sym, BarField::Low);
  }
  const std::vector<double>& volume(SymbolId sym)
  {
    return field(sym, BarField::Volume);
  }

  // One series of the bars. step() makes it longer by one value; it is not
  // built again.
  const std::vector<double>& field(SymbolId symbol, BarField which)
  {
    const auto b = bars(symbol);
    auto& out = _fields[FieldKey{symbol, static_cast<int>(which)}];
    out.reserve(out.empty() ? b.size() : 0);
    for (size_t i = out.size(); i < b.size(); ++i)
    {
      out.push_back(valueOf(b[i], which));
    }
    return out;
  }

  void addNode(const std::string& name, std::vector<std::string> deps, ComputeFn fn)
  {
    setNode(name, Node{std::move(deps), std::move(fn), BarField::Close, {}, ++_lastNodeId});
  }

  // A node that runs an indicator over one series of the bars. After step()
  // only the new bar is computed, so the cost does not depend on the length of
  // the history; the values are those of a node that computes it whole.
  // `start` returns the indicator in its initial state. It is called for every
  // symbol, and again after setBars(), invalidate() or reset().
  void addIndicator(const std::string& name, std::function<ExtendFn()> start,
                    BarField source = BarField::Close)
  {
    setNode(name, Node{{}, {}, source, std::move(start), ++_lastNodeId});
  }

  // addIndicator("ema50", EMA(50)): any indicator with update() and value().
  template <typename Indicator>
    requires requires(Indicator& i) {
      i.update(0.0);
      { i.value() } -> std::convertible_to<double>;
      i.reset();
    }
  void addIndicator(const std::string& name, Indicator indicator,
                    BarField source = BarField::Close)
  {
    indicator.reset();
    addIndicator(
        name,
        [indicator]() -> ExtendFn
        {
          return [state = indicator](std::span<const double> input,
                                     std::span<double> output) mutable
          {
            for (size_t i = 0; i < input.size(); ++i)
            {
              state.update(input[i]);
              output[i] = state.value();
            }
          };
        },
        source);
  }

  const std::vector<double>& require(SymbolId symbol, const std::string& name)
  {
    auto key = CacheKey{symbol, name};
    if (const auto* known = get(symbol, name))
    {
      return *known;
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

    if (nodeIt->second.start)
    {
      return extend(key, nodeIt->second);
    }

    for (const auto& dep : nodeIt->second.deps)
    {
      require(symbol, dep);
    }

    auto values = nodeIt->second.fn(*this, symbol);
    auto& result = _cache[key];
    // Counted after the call: a node may load the bars itself.
    result = {std::move(values), barCount(symbol), {}, 0};
    return result.values;
  }

  const std::vector<double>* get(SymbolId symbol, const std::string& name) const
  {
    auto it = _cache.find(CacheKey{symbol, name});
    return it != _cache.end() && it->second.bars == barCount(symbol) ? &it->second.values : nullptr;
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
  // Append one bar; results computed for that symbol before it are no longer
  // returned. Combines naturally with set_bars: set_bars seeds, then step
  // appends.
  void step(SymbolId symbol, const Bar& bar) { _bars[symbol].push_back(bar); }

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
    BarField source;
    std::function<ExtendFn()> start;  // set for an indicator, empty for a function
    uint64_t id;
  };

  struct Result
  {
    std::vector<double> values;
    size_t bars{0};   // how many bars the values were computed from
    ExtendFn extend;  // an indicator that has seen those bars
    uint64_t node{0};
  };

  // A name that is already there gets the new node. Every cached result is
  // dropped then: any of them may have been computed from the old one.
  void setNode(const std::string& name, Node node)
  {
    if (!_nodes.insert_or_assign(name, std::move(node)).second)
    {
      _cache.clear();
    }
  }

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

  static double valueOf(const Bar& bar, BarField which)
  {
    switch (which)
    {
      case BarField::High:
        return bar.high.toDouble();
      case BarField::Low:
        return bar.low.toDouble();
      case BarField::Volume:
        return bar.volume.toDouble();
      case BarField::Close:
        break;
    }
    return bar.close.toDouble();
  }

  const std::vector<double>& extend(const CacheKey& key, const Node& node)
  {
    const auto& input = field(key.first, node.source);
    auto& result = _cache[key];
    try
    {
      if (result.node != node.id)
      {
        result = {{}, 0, node.start(), node.id};
      }
      const size_t from = result.values.size();
      result.values.resize(input.size());
      result.extend(std::span<const double>(input).subspan(from),
                    std::span<double>(result.values).subspan(from));
      result.bars = input.size();
    }
    catch (...)
    {
      // The indicator may have seen part of the bars.
      _cache.erase(key);
      throw;
    }
    return result.values;
  }

  std::unordered_map<SymbolId, std::vector<Bar>> _bars;
  std::unordered_map<std::string, Node> _nodes;
  std::unordered_map<CacheKey, Result, CacheKeyHash> _cache;
  std::unordered_map<FieldKey, std::vector<double>, FieldKeyHash> _fields;
  std::unordered_set<CacheKey, CacheKeyHash> _computing;
  uint64_t _lastNodeId{0};
};

}  // namespace lrvx::indicator
