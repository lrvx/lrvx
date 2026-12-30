// python/symbol_names.h
//
// Turns what Python passes as a symbol into the symbol's id. A number is the
// id, and a Symbol goes through as its number. A name is the symbol's own
// ("BTCUSDT") or the same with its exchange in front ("binance:BTCUSDT"), which
// it has to be when two exchanges list one name.

#pragma once

#include "lrvx/engine/symbol_registry.h"
#include "lrvx/error/lrvx_error.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace lrvx
{

using SymbolArg = std::variant<std::string, SymbolId>;

class SymbolNames
{
 public:
  void add(SymbolId id, const std::string& exchange, const std::string& symbol)
  {
    const std::string fullName = exchange.empty() ? symbol : exchange + ":" + symbol;
    put(symbol, id, fullName);
    if (fullName != symbol)
    {
      put(fullName, id, fullName);
    }
  }

  void clear() { _byName.clear(); }

  // `unknown` ends the message about a name nobody has: what to do about it.
  SymbolId idOf(const std::string& name, const std::string& unknown) const
  {
    const auto it = _byName.find(name);
    if (it == _byName.end())
    {
      throw LrvxError("E_SYM_001", "Symbol '" + name + "' is not registered" + unknown);
    }
    const std::vector<Named>& found = it->second;
    if (found.size() == 1)
    {
      return found.front().id;
    }
    std::string choices;
    for (const Named& named : found)
    {
      choices += (choices.empty() ? "" : ", ") + named.fullName + " (id " +
                 std::to_string(named.id) + ")";
    }
    throw LrvxError("E_SYM_002", "Symbol '" + name + "' names more than one symbol: " + choices +
                                     ". Pass the name with its exchange, or the id.");
  }

 private:
  struct Named
  {
    SymbolId id;
    std::string fullName;
  };

  void put(const std::string& name, SymbolId id, const std::string& fullName)
  {
    std::vector<Named>& named = _byName[name];
    if (std::ranges::find(named, id, &Named::id) == named.end())
    {
      named.push_back({id, fullName});
    }
  }

  std::unordered_map<std::string, std::vector<Named>> _byName;
};

// A registered symbol, for the runners that take one per run.
inline SymbolId registeredSymbol(const SymbolRegistry& registry, const SymbolArg& symbol)
{
  const std::string unknown =
      ". Add it to the runner's registry with SymbolRegistry.add_symbol() before running.";
  if (const SymbolId* id = std::get_if<SymbolId>(&symbol))
  {
    if (!registry.getSymbolInfo(*id))
    {
      throw LrvxError("E_SYM_001",
                      "Symbol id " + std::to_string(*id) + " is not registered" + unknown);
    }
    return *id;
  }
  SymbolNames names;
  for (const SymbolInfo& info : registry.getAllSymbols())
  {
    names.add(info.id, info.exchange, info.symbol);
  }
  return names.idOf(std::get<std::string>(symbol), unknown);
}

}  // namespace lrvx
