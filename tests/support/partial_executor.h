// tests/support/partial_executor.h
//
// An order executor that leaves some of its calls out, like the adapter of a
// venue that has no request for them.

#pragma once

#include "lrvx/common.h"
#include "lrvx/execution/abstract_executor.h"

#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace lrvx::test_support
{

class PartialExecutor : public IOrderExecutor
{
 public:
  explicit PartialExecutor(std::initializer_list<ExecutorCall> calls) : implemented(calls) {}

  // May be changed while the executor is attached.
  std::set<ExecutorCall> implemented;

  // What it was asked to do, in order. A call it leaves out is written down
  // too: it should not have come.
  std::vector<std::string> asked;
  std::vector<Order> replacements;
  std::vector<OCOParams> ocos;

  bool implements(ExecutorCall call) const override { return implemented.contains(call); }

  void submitOrder(const Order& order) override { note("submit", order.id); }
  void cancelOrder(OrderId id) override { note("cancel", id); }
  void cancelAllOrders(SymbolId symbol) override { note("cancel all of", symbol); }
  void replaceOrder(OrderId replaced, const Order& order) override
  {
    note("replace", replaced);
    replacements.push_back(order);
  }
  void submitOCO(const OCOParams& params) override
  {
    note("submit oco", params.order1.id);
    ocos.push_back(params);
  }

  // The requests since the last call of this.
  std::vector<std::string> takeAsked() { return std::exchange(asked, {}); }

 private:
  void note(const std::string& what, uint64_t which)
  {
    asked.push_back(what + " " + std::to_string(which));
  }
};

}  // namespace lrvx::test_support
