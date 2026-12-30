// python/types_bindings.h
//
// Pythonic mirrors of small engine structs. Used by both strategy_bindings.h
// and hook_bindings.h; broken out to avoid the circular include that would
// otherwise arise when hook trampolines receive PySignal / PyTradeData
// arguments.

#pragma once

#include "lrvx/book/events/trade_event.h"
#include "lrvx/strategy/signal.h"

#include <cstdint>
#include <iterator>
#include <string>

namespace
{

struct PyTradeData
{
  uint32_t symbol{0};
  std::string symbol_name;
  double price{0.0};
  double quantity{0.0};
  bool is_buy{false};
  std::string side;
  int64_t timestamp_ns{0};
  int64_t exchange_ts_ns{0};
};

// The name the Python side knows a TimeInForce code by.
inline const char* timeInForceName(uint8_t code)
{
  static constexpr const char* kNames[] = {"gtc", "ioc", "fok", "gtd", "post_only"};
  return code < std::size(kNames) ? kNames[code] : "unknown";
}

struct PySignal
{
  uint64_t order_id{0};
  uint32_t symbol{0};
  std::string side;
  std::string order_type;
  double price{0.0};
  double quantity{0.0};
  double trigger_price{0.0};
  double trailing_offset{0.0};
  int32_t trailing_bps{0};
  double new_price{0.0};
  double new_quantity{0.0};
  double range_lower{0.0};
  double range_upper{0.0};
  double liquidity{0.0};
  std::string time_in_force{"gtc"};
  bool reduce_only{false};
  // True for either way of asking for a maker-only order: the flag, or the
  // time in force "post_only".
  bool post_only{false};
};

// The engine spells the take-profit types out; Python has always read tp_*.
inline const char* pySignalTypeName(lrvx::SignalType type)
{
  switch (type)
  {
    case lrvx::SignalType::TakeProfitMarket:
      return "tp_market";
    case lrvx::SignalType::TakeProfitLimit:
      return "tp_limit";
    default:
      return lrvx::signalTypeName(type);
  }
}

inline PyTradeData toPyTrade(const lrvx::TradeEvent& event, const std::string& symbolName)
{
  const lrvx::Trade& trade = event.trade;
  PyTradeData pt{};
  pt.symbol = trade.symbol;
  pt.symbol_name = symbolName;
  pt.price = trade.price.toDouble();
  pt.quantity = trade.quantity.toDouble();
  pt.is_buy = trade.isBuy;
  pt.side = trade.isBuy ? "buy" : "sell";
  pt.timestamp_ns = trade.exchangeTsNs.raw();
  pt.exchange_ts_ns = trade.exchangeTsNs.raw();
  return pt;
}

inline void setOrderFlags(PySignal& ps, uint8_t timeInForce, bool reduceOnly, bool postOnly)
{
  ps.time_in_force = timeInForceName(timeInForce);
  ps.reduce_only = reduceOnly;
  ps.post_only =
      postOnly || timeInForce == static_cast<uint8_t>(lrvx::TimeInForce::POST_ONLY);
}

inline PySignal pySignalFromCxx(const lrvx::Signal& s)
{
  PySignal ps{};
  ps.order_id = s.orderId;
  ps.symbol = s.symbol;
  ps.side = s.side == lrvx::Side::BUY ? "buy" : "sell";
  ps.order_type = pySignalTypeName(s.type);
  ps.price = s.price.toDouble();
  ps.quantity = s.quantity.toDouble();
  ps.trigger_price = s.triggerPrice.toDouble();
  ps.trailing_offset = s.trailingOffset.toDouble();
  ps.trailing_bps = s.trailingCallbackRate;
  ps.new_price = s.newPrice.toDouble();
  ps.new_quantity = s.newQuantity.toDouble();
  ps.range_lower = s.priceLower.toDouble();
  ps.range_upper = s.priceUpper.toDouble();
  ps.liquidity = s.liquidity.toDouble();
  setOrderFlags(ps, static_cast<uint8_t>(s.timeInForce), s.reduceOnly, s.postOnly);
  return ps;
}

}  // namespace
