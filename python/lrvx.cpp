// lrvx -- Python bindings for lrvx.

#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "account_bindings.h"
#include "aggregator_bindings.h"
#include "amm_curve_bindings.h"
#include "backtest_bindings.h"
#include "bar_dispatch_bindings.h"
#include "bare_executor_bindings.h"
#include "book_bindings.h"
#include "composite_book_bindings.h"
#include "delta_book_bindings.h"
#include "dex_amount_bindings.h"
#include "execution_algos_bindings.h"
#include "fee_schedule_bindings.h"
#include "feed_clock_bindings.h"
#include "funding_schedule_bindings.h"
#include "graph_bindings.h"
#include "grid_search_bindings.h"
#include "heatmap_bindings.h"
#include "history_bindings.h"
#include "indicator_bindings.h"
#include "last_error.h"
#include "latency_bindings.h"
#include "liquidation_engine_bindings.h"
#include "live_queue_position_bindings.h"
#include "lrvx/backtest/backtest_result.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"
#include "lrvx/common.h"
#include "lrvx/error/lrvx_error.h"
#include "lrvx/util/ohlcv_csv.h"
#include "lrvx/version.h"
#include "optimizer_bindings.h"
#include "order_group_bindings.h"
#include "order_journey_tracer_bindings.h"
#include "order_type_bindings.h"
#include "pool_tape_bindings.h"
#include "portfolio_risk_bindings.h"
#include "position_bindings.h"
#include "pricing_bindings.h"
#include "profile_bindings.h"
#include "rate_limit_bindings.h"
#include "replay_bindings.h"
#include "run_trace_bindings.h"
#include "segment_ops_bindings.h"
#include "strategy_bindings.h"
#include "tape_diff_bindings.h"
#include "target_bindings.h"
#include "venue_availability_bindings.h"
#include "venue_stack_bindings.h"
#include "walk_forward_bindings.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace py = pybind11;
using namespace lrvx;

using contiguous_f64 = py::array_t<double, py::array::c_style | py::array::forcecast>;
using contiguous_i64 = py::array_t<int64_t, py::array::c_style | py::array::forcecast>;

// ── Bar ─────────────────────────────────────────────────────────────

struct OhlcvBar
{
  int64_t timestamp_ns;
  int64_t open_raw;
  int64_t high_raw;
  int64_t low_raw;
  int64_t close_raw;
  int64_t volume_raw;
};

// Best-effort unit guess for genuinely unit-less input: a raw CSV column,
// dict of arrays, or DataFrame column the caller may have populated with
// seconds, milliseconds, microseconds, or nanoseconds -- there is no way to
// know from here. See the matching comment on
// csvTimestamp in util/ohlcv_csv.h: this guess belongs
// only on data whose unit genuinely isn't known, never on a value the API
// contract already declares to be in nanoseconds. Do not retune these
// thresholds -- the unit ranges overlap on real timestamps, so any cutoff
// is a bet on which dates show up.
static int64_t normalizeTimestamp(int64_t t)
{
  if (t < static_cast<int64_t>(1e12))
  {
    return t * 1'000'000'000LL;
  }
  if (t < static_cast<int64_t>(1e15))
  {
    return t * 1'000'000LL;
  }
  if (t < static_cast<int64_t>(1e18))
  {
    return t * 1'000LL;
  }
  return t;
}

static std::vector<OhlcvBar> parseCsv(const std::string& path)
{
  std::vector<OhlcvBar> bars;
  lrvx::util::readOhlcvCsv(path, lrvx::util::CsvColumns::Ohlcv,
                           [&](const lrvx::util::OhlcvCsvRow& row)
                           {
                             bars.push_back({row.timestampNs, Price::fromDouble(row.open).raw(),
                                             Price::fromDouble(row.high).raw(), Price::fromDouble(row.low).raw(),
                                             Price::fromDouble(row.close).raw(), Volume::fromDouble(row.volume).raw()});
                           });
  return bars;
}

static std::vector<OhlcvBar> arraysToOhlcv(const char* function, contiguous_i64 timestamps,
                                           contiguous_f64 open, contiguous_f64 high,
                                           contiguous_f64 low, contiguous_f64 close,
                                           contiguous_f64 volume)
{
  auto n = timestamps.size();
  // The bar count comes from the timestamps, so a shorter column would be
  // read past its end.
  for (const auto& column : {open, high, low, close, volume})
  {
    checkSameSize(static_cast<size_t>(column.size()), static_cast<size_t>(n),
                  "ts/open/high/low/close/volume must have the same length");
  }
  requireFiniteRows(function, static_cast<size_t>(n),
                    {{"open", open.data()},
                     {"high", high.data()},
                     {"low", low.data()},
                     {"close", close.data()},
                     {"volume", volume.data()}});
  std::vector<OhlcvBar> bars(n);
  auto ts = timestamps.unchecked<1>();
  auto o = open.unchecked<1>();
  auto h = high.unchecked<1>();
  auto l = low.unchecked<1>();
  auto c = close.unchecked<1>();
  auto v = volume.unchecked<1>();

  for (py::ssize_t i = 0; i < n; ++i)
  {
    bars[i] = {.timestamp_ns = normalizeTimestamp(ts(i)),
               .open_raw = Price::fromDouble(o(i)).raw(),
               .high_raw = Price::fromDouble(h(i)).raw(),
               .low_raw = Price::fromDouble(l(i)).raw(),
               .close_raw = Price::fromDouble(c(i)).raw(),
               .volume_raw = Volume::fromDouble(v(i)).raw()};
  }
  return bars;
}

// ── Resample ────────────────────────────────────────────────────────

// Which end of its interval the timestamp of a bar is.
enum class BarLabel : uint8_t
{
  Start,
  End
};

static std::vector<OhlcvBar> resampleBars(const std::vector<OhlcvBar>& src, BarLabel srcLabel,
                                          int64_t intervalNs, BarLabel label)
{
  if (src.empty() || intervalNs <= 0)
  {
    return {};
  }

  // The end of a bar is already in the next interval, its last nanosecond is not.
  const int64_t toInside = srcLabel == BarLabel::End ? 1 : 0;
  const auto bucketOf = [&](const OhlcvBar& bar)
  { return ((bar.timestamp_ns - toInside) / intervalNs) * intervalNs; };
  const auto timestampOf = [&](int64_t bucket)
  {
    if (label == BarLabel::Start)
    {
      return bucket;
    }
    constexpr int64_t kLast = std::numeric_limits<int64_t>::max();
    return bucket > kLast - intervalNs ? kLast : bucket + intervalNs;
  };

  std::vector<OhlcvBar> out;
  int64_t bucketStart = bucketOf(src[0]);
  OhlcvBar cur = src[0];
  cur.timestamp_ns = timestampOf(bucketStart);

  for (size_t i = 1; i < src.size(); ++i)
  {
    int64_t bucket = bucketOf(src[i]);
    if (bucket != bucketStart)
    {
      out.push_back(cur);
      bucketStart = bucket;
      cur = src[i];
      cur.timestamp_ns = timestampOf(bucket);
    }
    else
    {
      // merge
      if (src[i].high_raw > cur.high_raw)
      {
        cur.high_raw = src[i].high_raw;
      }
      if (src[i].low_raw < cur.low_raw)
      {
        cur.low_raw = src[i].low_raw;
      }
      cur.close_raw = src[i].close_raw;
      cur.volume_raw += src[i].volume_raw;
    }
  }
  out.push_back(cur);
  return out;
}

// ── Signal ──────────────────────────────────────────────────────────

struct InternalSignal
{
  int64_t timestamp_ns;
  int64_t quantity_raw;
  int64_t price_raw;
  uint8_t side;
  uint8_t order_type;
  uint32_t symbol_id;
};

// ── SignalBuilder ───────────────────────────────────────────────────

class SignalBuilder
{
 public:
  void buy(int64_t ts, double qty, const std::string& sym = "")
  {
    add(ts, 0, qty, 0, 0, sym);
  }

  void sell(int64_t ts, double qty, const std::string& sym = "")
  {
    add(ts, 1, qty, 0, 0, sym);
  }

  void limitBuy(int64_t ts, double price, double qty, const std::string& sym = "")
  {
    add(ts, 0, qty, price, 1, sym);
  }

  void limitSell(int64_t ts, double price, double qty, const std::string& sym = "")
  {
    add(ts, 1, qty, price, 1, sym);
  }

  size_t size() const { return _signals.size(); }
  void clear() { _signals.clear(); }

  const std::vector<InternalSignal>& signals() const { return _signals; }
  const std::vector<std::string>& symbolNames() const { return _symbolNames; }

 private:
  void add(int64_t ts, uint8_t side, double qty, double price, uint8_t type,
           const std::string& sym)
  {
    requireFinite("SignalBuilder", {{"price", price}, {"qty", qty}});
    _signals.push_back({.timestamp_ns = normalizeTimestamp(ts),
                        .quantity_raw = Quantity::fromDouble(qty).raw(),
                        .price_raw = price > 0 ? Price::fromDouble(price).raw() : 0,
                        .side = side,
                        .order_type = type,
                        .symbol_id = 0});  // resolved at run time
    _symbolNames.push_back(sym);
  }

  std::vector<InternalSignal> _signals;
  std::vector<std::string> _symbolNames;
};

// ── Stats ───────────────────────────────────────────────────────────

struct PyStats
{
  size_t total_trades, winning_trades, losing_trades;
  double initial_capital, final_capital, total_pnl, total_fees, net_pnl;
  double gross_profit, gross_loss, max_drawdown, max_drawdown_pct;
  double win_rate, profit_factor, avg_win, avg_loss;
  double sharpe_ratio, sortino_ratio, calmar_ratio, return_pct;
  // The position still open at the end, marked at the last close the run
  // replayed; net_pnl, final_capital and return_pct leave it out.
  double unrealized_pnl, final_equity;

  static PyStats fromBacktest(const BacktestStats& s)
  {
    return {s.totalTrades, s.winningTrades, s.losingTrades, s.initialCapital,
            s.finalCapital, s.totalPnl, s.totalFees, s.netPnl,
            s.grossProfit, s.grossLoss, s.maxDrawdown, s.maxDrawdownPct,
            s.winRate, s.profitFactor, s.avgWin, s.avgLoss,
            s.sharpeRatio, s.sortinoRatio, s.calmarRatio, s.returnPct,
            s.unrealizedPnl, s.finalEquity};
  }

  py::dict toDict() const
  {
    py::dict d;
    d["total_trades"] = total_trades;
    d["winning_trades"] = winning_trades;
    d["losing_trades"] = losing_trades;
    d["initial_capital"] = initial_capital;
    d["final_capital"] = final_capital;
    d["total_pnl"] = total_pnl;
    d["total_fees"] = total_fees;
    d["net_pnl"] = net_pnl;
    d["gross_profit"] = gross_profit;
    d["gross_loss"] = gross_loss;
    d["max_drawdown"] = max_drawdown;
    d["max_drawdown_pct"] = max_drawdown_pct;
    d["win_rate"] = win_rate;
    d["profit_factor"] = profit_factor;
    d["avg_win"] = avg_win;
    d["avg_loss"] = avg_loss;
    d["sharpe_ratio"] = sharpe_ratio;
    d["sortino_ratio"] = sortino_ratio;
    d["calmar_ratio"] = calmar_ratio;
    d["return_pct"] = return_pct;
    d["unrealized_pnl"] = unrealized_pnl;
    d["final_equity"] = final_equity;
    return d;
  }

  std::string repr() const
  {
    std::ostringstream os;
    os << "Stats(trades=" << total_trades << " pnl=" << net_pnl << " ret=" << return_pct
       << "% sharpe_ratio=" << sharpe_ratio << " dd=" << max_drawdown_pct << "%)";
    return os.str();
  }
};

// ── SymbolData ──────────────────────────────────────────────────────

struct SymbolData
{
  uint32_t id;
  std::vector<OhlcvBar> bars;
  BarLabel label{BarLabel::Start};
};

// ── Merged event for multi-symbol backtest ──────────────────────────

struct MergedBar
{
  int64_t timestamp_ns;
  int64_t close_raw;
  uint32_t symbol_id;
};

// ── Engine ──────────────────────────────────────────────────────────

class Engine
{
 public:
  Engine(double initialCapital = 100000.0, double feeRate = 0.0001)
  {
    _config.initialCapital = initialCapital;
    _config.feeRate = feeRate;
    _config.usePercentageFee = true;
  }

  // -- Loading --

  void loadCsv(const std::string& path, const std::string& symbol = "")
  {
    std::string sym = symbol.empty() ? inferSymbol(path) : symbol;
    setBars(sym, parseCsv(path), BarLabel::Start);
  }

  void loadOhlcv(py::dict d, const std::string& symbol = "")
  {
    auto get = [&](const char* key) -> contiguous_f64
    {
      if (!d.contains(key))
      {
        throw lrvx::LrvxError(
            "E_KEY_001",
            std::string("Required key '") + key +
                "' is missing from the OHLCV dict. Expected keys: "
                "'ts' (or 'timestamp'), 'open', 'high', 'low', 'close', 'volume'.");
      }
      return d[key].cast<contiguous_f64>();
    };

    contiguous_i64 timestamps;
    for (const char* key : {"ts", "timestamp"})
    {
      if (d.contains(key))
      {
        timestamps = d[key].cast<contiguous_i64>();
        break;
      }
    }
    if (timestamps.size() == 0)
    {
      throw lrvx::LrvxError(
          "E_KEY_001",
          "OHLCV dict is missing both 'ts' and 'timestamp' keys. "
          "Provide one of them as an int64 array of nanosecond timestamps.");
    }

    // Read before setBars: a refused call adds no symbol.
    auto bars = arraysToOhlcv("load_ohlcv", timestamps, get("open"), get("high"), get("low"),
                              get("close"), get("volume"));
    setBars(symbol.empty() ? "default" : symbol, std::move(bars), BarLabel::Start);
  }

  void loadDf(py::object df, const std::string& symbol = "")
  {
    auto cols = df.attr("columns").attr("tolist")().cast<py::list>();
    auto colSet = py::set(cols);

    contiguous_i64 timestamps;
    for (const char* key : {"ts", "timestamp", "open_time", "time"})
    {
      if (colSet.contains(key))
      {
        timestamps = df.attr("__getitem__")(key).attr("values").cast<contiguous_i64>();
        break;
      }
    }
    if (timestamps.size() == 0)
    {
      timestamps = df.attr("index").attr("values").cast<contiguous_i64>();
    }

    auto col = [&](const char* key) -> contiguous_f64
    { return df.attr("__getitem__")(key).attr("values").cast<contiguous_f64>(); };

    auto bars = arraysToOhlcv("load_df", timestamps, col("open"), col("high"), col("low"),
                              col("close"), col("volume"));
    setBars(symbol.empty() ? "default" : symbol, std::move(bars), BarLabel::Start);
  }

  // -- Accessors --

  py::list symbolList() const
  {
    py::list out;
    for (auto& [name, _] : _symbols)
    {
      out.append(name);
    }
    return out;
  }

  size_t barCount(const std::string& symbol = "") const
  {
    return resolve(symbol).bars.size();
  }

  // int64, not float64: a nanosecond timestamp today is ~1.78e18, far past
  // the 2^53 where a double still holds every integer, so a float64 array
  // rounded every value it handed back (256 ns spacing at that magnitude).
  // The OHLCV columns stay float64 -- those are converted out of fixed
  // point for the caller.
  py::array_t<int64_t> timestamps(const std::string& symbol = "") const
  {
    auto& bars = resolve(symbol).bars;
    py::array_t<int64_t> out(bars.size());
    auto* p = out.mutable_data();
    for (size_t i = 0; i < bars.size(); ++i)
    {
      p[i] = bars[i].timestamp_ns;
    }
    return out;
  }

  using OhlcvField = int64_t OhlcvBar::*;
  py::array_t<double> field(const std::string& symbol, OhlcvField f) const
  {
    auto& bars = resolve(symbol).bars;
    py::array_t<double> out(bars.size());
    auto* p = out.mutable_data();
    for (size_t i = 0; i < bars.size(); ++i)
    {
      p[i] = Price::fromRaw(bars[i].*f).toDouble();
    }
    return out;
  }

  py::array_t<double> opens(const std::string& s = "") const { return field(s, &OhlcvBar::open_raw); }
  py::array_t<double> highs(const std::string& s = "") const { return field(s, &OhlcvBar::high_raw); }
  py::array_t<double> lows(const std::string& s = "") const { return field(s, &OhlcvBar::low_raw); }
  py::array_t<double> closes(const std::string& s = "") const { return field(s, &OhlcvBar::close_raw); }
  py::array_t<double> volumes(const std::string& s = "") const { return field(s, &OhlcvBar::volume_raw); }

  // -- Resample --

  void addResample(const std::string& symbol, const std::string& targetName,
                   const std::string& interval, const std::string& label)
  {
    const int64_t intervalNs = parseInterval(interval);
    const BarLabel dstLabel = parseLabel(label);
    const auto& src = resolve(symbol);
    setBars(targetName, resampleBars(src.bars, src.label, intervalNs, dstLabel), dstLabel);
  }

  // -- Run --

  PyStats run(const SignalBuilder& builder, uint32_t defaultSymbol = 0)
  {
    // Resolve signal symbols
    auto sigs = builder.signals();
    const auto& names = builder.symbolNames();
    uint32_t defSym = defaultSymbol > 0 ? defaultSymbol : firstSymbolId();

    for (size_t i = 0; i < sigs.size(); ++i)
    {
      if (names[i].empty())
      {
        sigs[i].symbol_id = defSym;
      }
      else
      {
        auto it = _symbols.find(names[i]);
        if (it == _symbols.end())
        {
          throw lrvx::LrvxError("E_SYM_001",
                                "Symbol '" + names[i] +
                                    "' is not registered: no data is loaded for it. Load it with "
                                    "Engine.load_csv(..., symbol=...) first.");
        }
        sigs[i].symbol_id = it->second.id;
      }
    }

    // Signals in time order, those of one moment in the order they were added
    const auto earlier = [](const auto& a, const auto& b)
    { return a.timestamp_ns < b.timestamp_ns; };
    if (!std::is_sorted(sigs.begin(), sigs.end(), earlier))
    {
      std::stable_sort(sigs.begin(), sigs.end(), earlier);
    }

    // A signal is sent on the first bar of its own symbol that is not earlier
    // than the signal, so a symbol trades the same alone and next to others.
    struct SignalQueue
    {
      std::vector<size_t> signals;
      size_t next{0};
    };
    std::map<uint32_t, SignalQueue> queues;
    for (size_t i = 0; i < sigs.size(); ++i)
    {
      queues[sigs[i].symbol_id].signals.push_back(i);
    }

    // Merge all bars across symbols by timestamp
    std::vector<MergedBar> merged;
    for (auto& [_, sd] : _symbols)
    {
      for (auto& bar : sd.bars)
      {
        merged.push_back({bar.timestamp_ns, bar.close_raw, sd.id});
      }
    }
    if (!std::is_sorted(merged.begin(), merged.end(), earlier))
    {
      std::stable_sort(merged.begin(), merged.end(), earlier);
    }

    // Execute
    SimulatedClock clock;
    SimulatedExecutor executor(clock);
    OrderId nextOrderId = 1;
    std::map<uint32_t, int64_t> lastClose;

    for (const auto& mb : merged)
    {
      clock.advanceTo(UnixNanos::fromRaw(mb.timestamp_ns));
      executor.onBar(mb.symbol_id, Price::fromRaw(mb.close_raw));
      lastClose[mb.symbol_id] = mb.close_raw;

      auto& queue = queues[mb.symbol_id];
      while (queue.next < queue.signals.size() &&
             sigs[queue.signals[queue.next]].timestamp_ns <= mb.timestamp_ns)
      {
        const auto& sig = sigs[queue.signals[queue.next]];
        Order order{.id = nextOrderId++,
                    .side = sig.side == 0 ? Side::BUY : Side::SELL,
                    .price = Price::fromRaw(sig.price_raw),
                    .quantity = Quantity::fromRaw(sig.quantity_raw),
                    .type = sig.order_type == 0 ? OrderType::MARKET : OrderType::LIMIT,
                    .symbol = sig.symbol_id};
        executor.submitOrder(order);
        ++queue.next;
      }
    }

    BacktestResult result(_config, executor.fills().size());
    for (const auto& fill : executor.fills())
    {
      result.recordFill(fill);
    }
    // An open position is valued at the last close the run replayed.
    for (const auto& [sym, close] : lastClose)
    {
      result.markPrice(sym, Price::fromRaw(close));
    }
    return PyStats::fromBacktest(result.computeStats());
  }

 private:
  SymbolData& getOrCreate(const std::string& name)
  {
    auto it = _symbols.find(name);
    if (it != _symbols.end())
    {
      return it->second;
    }
    uint32_t id = static_cast<uint32_t>(_symbols.size()) + 1;
    auto [jt, _] = _symbols.emplace(name, SymbolData{id, {}});
    if (_insertOrder.empty() || _insertOrder.back() != name)
    {
      _insertOrder.push_back(name);
    }
    return jt->second;
  }

  void setBars(const std::string& name, std::vector<OhlcvBar> bars, BarLabel label)
  {
    auto& symbol = getOrCreate(name);
    symbol.bars = std::move(bars);
    symbol.label = label;
  }

  const SymbolData& resolve(const std::string& symbol) const
  {
    if (symbol.empty())
    {
      if (_insertOrder.empty())
      {
        throw lrvx::LrvxError(
            "E_RUN_002",
            "No market data has been loaded into the engine. Call "
            "Engine.load_csv(...) or load_ohlcv(...) before run().");
      }
      return _symbols.at(_insertOrder.front());
    }
    auto it = _symbols.find(symbol);
    if (it == _symbols.end())
    {
      throw lrvx::LrvxError("E_SYM_001",
                            "Symbol '" + symbol +
                                "' is not registered: no data is loaded for it. Load it with "
                                "Engine.load_csv(..., symbol=...) first.");
    }
    return it->second;
  }

  uint32_t firstSymbolId() const
  {
    if (_insertOrder.empty())
    {
      return 1;
    }
    return _symbols.at(_insertOrder.front()).id;
  }

  static std::string inferSymbol(const std::string& path)
  {
    auto pos = path.find_last_of('/');
    std::string filename = (pos != std::string::npos) ? path.substr(pos + 1) : path;
    auto dot = filename.find('.');
    if (dot != std::string::npos)
    {
      filename = filename.substr(0, dot);
    }
    // Remove common suffixes like _1m, _5m, _1h
    for (const char* suf : {"_1m", "_5m", "_15m", "_1h", "_4h", "_1d"})
    {
      size_t sl = std::strlen(suf);
      if (filename.size() > sl && filename.substr(filename.size() - sl) == suf)
      {
        filename = filename.substr(0, filename.size() - sl);
        break;
      }
    }
    // uppercase
    for (auto& c : filename)
    {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return filename;
  }

  static int64_t parseInterval(const std::string& s)
  {
    const auto refuse = [&s](const std::string& why)
    {
      throw lrvx::LrvxError("E_TIME_001", "Interval '" + s + "': " + why);
    };

    size_t numEnd = 0;
    int64_t val = 0;
    try
    {
      val = std::stoll(s, &numEnd);
    }
    catch (const std::invalid_argument&)
    {
      refuse("expected a number and a unit, for example '5m'.");
    }
    catch (const std::out_of_range&)
    {
      refuse("the number is too large.");
    }

    const std::string unit = s.substr(numEnd);
    int64_t unitNs = 0;
    if (unit == "s")
    {
      unitNs = 1'000'000'000LL;
    }
    else if (unit == "m")
    {
      unitNs = 60'000'000'000LL;
    }
    else if (unit == "h")
    {
      unitNs = 3'600'000'000'000LL;
    }
    else if (unit == "d")
    {
      unitNs = 86'400'000'000'000LL;
    }
    else
    {
      refuse("unknown interval unit '" + unit +
             "'. Expected one of: 's', 'm', 'h', 'd' "
             "(seconds, minutes, hours, days).");
    }

    if (val <= 0)
    {
      refuse("the number must be above zero.");
    }
    if (val > std::numeric_limits<int64_t>::max() / unitNs)
    {
      refuse("longer than 64-bit nanoseconds can hold (about 292 years).");
    }
    return val * unitNs;
  }

  static BarLabel parseLabel(const std::string& s)
  {
    if (s == "start")
    {
      return BarLabel::Start;
    }
    if (s == "end")
    {
      return BarLabel::End;
    }
    throw lrvx::LrvxError("E_VAL_002",
                          "Engine.resample: label must be one of 'start', 'end'; got '" + s + "'");
  }

  BacktestConfig _config;
  std::map<std::string, SymbolData> _symbols;
  std::vector<std::string> _insertOrder;
};

// ── Module ──────────────────────────────────────────────────────────

#pragma pack(push, 1)
struct PyBar
{
  int64_t timestamp_ns;
  int64_t open_raw;
  int64_t high_raw;
  int64_t low_raw;
  int64_t close_raw;
  int64_t volume_raw;
};
#pragma pack(pop)

PYBIND11_MODULE(_lrvx, m)
{
  m.doc() = "lrvx -- Python bindings";

  m.def("version", []()
        { return std::string(lrvx::projectVersion()); },
        "The release the compiled library was built from, the same string\n"
        "as lrvx.__version__.");
  m.def(
      "last_error", []()
      { return lrvx::lastErrorText(); },
      "Why the last call that reports failure through its return value\n"
      "failed: FundingSchedule.load_tape returning False, recompress\n"
      "returning False, extract_symbols / extract_time_range returning 0.\n"
      "Each clears it on entry, so '' after one means it did not fail (an\n"
      "extract that matched nothing returns 0 with ''). The text opens with\n"
      "the name of the function. Strategy.modify_order clears it too, and\n"
      "a live Runner that refuses the modify (an id it has no order on record\n"
      "for) leaves the reason here, ending in [unknown_order]. Per thread.");

  lrvx::bindOrderTypes(m);

  PYBIND11_NUMPY_DTYPE(PyBar, timestamp_ns, open_raw, high_raw, low_raw, close_raw, volume_raw);

  // LrvxError — structured exception. New throw sites in C++ raise
  // lrvx::LrvxError; this translator surfaces them in Python with the
  // `code`, `message`, `help_url` attributes intact. Pre-existing
  // std::invalid_argument / std::runtime_error throws keep their default
  // pybind11 → ValueError / RuntimeError mapping (incremental migration).
  static py::exception<lrvx::LrvxError> lrvxError(m, "LrvxError");
  py::register_exception_translator(
      [](std::exception_ptr p)
      {
        try
        {
          if (p)
          {
            std::rethrow_exception(p);
          }
        }
        catch (const lrvx::replay::TapeDirectoryNotFoundError& e)
        {
          errno = ENOENT;
          PyErr_SetFromErrnoWithFilename(PyExc_FileNotFoundError, e.path().string().c_str());
        }
        catch (const lrvx::LrvxError& e)
        {
          PyObject* excTypePtr = lrvxError.ptr();
          py::object excType = py::reinterpret_borrow<py::object>(excTypePtr);
          py::object inst = excType(e.message());
          inst.attr("code") = e.code();
          inst.attr("message") = e.message();
          inst.attr("help_url") = e.helpUrl();
          PyErr_SetObject(excTypePtr, inst.ptr());
        }
      });

  // Stats
  py::class_<PyStats>(m, "Stats")
      .def_readonly("total_trades", &PyStats::total_trades)
      .def_readonly("winning_trades", &PyStats::winning_trades)
      .def_readonly("losing_trades", &PyStats::losing_trades)
      .def_readonly("initial_capital", &PyStats::initial_capital)
      .def_readonly("final_capital", &PyStats::final_capital)
      .def_readonly("total_pnl", &PyStats::total_pnl)
      .def_readonly("total_fees", &PyStats::total_fees)
      .def_readonly("net_pnl", &PyStats::net_pnl)
      .def_readonly("gross_profit", &PyStats::gross_profit)
      .def_readonly("gross_loss", &PyStats::gross_loss)
      .def_readonly("max_drawdown", &PyStats::max_drawdown)
      .def_readonly("max_drawdown_pct", &PyStats::max_drawdown_pct)
      .def_readonly("win_rate", &PyStats::win_rate)
      .def_readonly("profit_factor", &PyStats::profit_factor)
      .def_readonly("avg_win", &PyStats::avg_win)
      .def_readonly("avg_loss", &PyStats::avg_loss)
      .def_readonly("sharpe_ratio", &PyStats::sharpe_ratio)
      .def_readonly("sortino_ratio", &PyStats::sortino_ratio)
      .def_readonly("calmar_ratio", &PyStats::calmar_ratio)
      .def_readonly("return_pct", &PyStats::return_pct)
      .def_readonly("unrealized_pnl", &PyStats::unrealized_pnl)
      .def_readonly("final_equity", &PyStats::final_equity)
      .def("to_dict", &PyStats::toDict)
      .def("__repr__", &PyStats::repr)
      .def("__getitem__",
           [](const PyStats& s, const std::string& key) -> py::object
           { return s.toDict()[py::str(key)]; });

  // SignalBuilder
  py::class_<SignalBuilder>(m, "SignalBuilder")
      .def(py::init<>())
      .def("buy", &SignalBuilder::buy, py::arg("ts"), py::arg("qty"),
           py::arg("symbol") = "")
      .def("sell", &SignalBuilder::sell, py::arg("ts"), py::arg("qty"),
           py::arg("symbol") = "")
      .def("limit_buy", &SignalBuilder::limitBuy, py::arg("ts"), py::arg("price"),
           py::arg("qty"), py::arg("symbol") = "")
      .def("limit_sell", &SignalBuilder::limitSell, py::arg("ts"), py::arg("price"),
           py::arg("qty"), py::arg("symbol") = "")
      .def("__len__", &SignalBuilder::size)
      .def("clear", &SignalBuilder::clear);

  // Engine
  py::class_<Engine>(m, "Engine")
      .def(py::init<double, double>(), py::arg("initial_capital") = 100000.0,
           py::arg("fee_rate") = 0.0001)
      .def("load_csv", &Engine::loadCsv, py::arg("path"), py::arg("symbol") = "")
      .def("load_ohlcv", &Engine::loadOhlcv, py::arg("data"), py::arg("symbol") = "")
      .def("load_df", &Engine::loadDf, py::arg("df"), py::arg("symbol") = "")
      .def("resample", &Engine::addResample, py::arg("symbol"), py::arg("target"),
           py::arg("interval"), py::arg("label") = "start")
      .def("run", &Engine::run, py::arg("signals"), py::arg("default_symbol") = 0)
      .def_property_readonly("symbols", &Engine::symbolList)
      .def("bar_count", &Engine::barCount, py::arg("symbol") = "")
      .def("ts", &Engine::timestamps, py::arg("symbol") = "")
      .def("open", &Engine::opens, py::arg("symbol") = "")
      .def("high", &Engine::highs, py::arg("symbol") = "")
      .def("low", &Engine::lows, py::arg("symbol") = "")
      .def("close", &Engine::closes, py::arg("symbol") = "")
      .def("volume", &Engine::volumes, py::arg("symbol") = "");

  bindIndicators(m);
  bindPricing(m);
  bindAggregators(m);
  bindBooks(m);
  bindProfiles(m);
  bindPositions(m);
  bindReplay(m);
  lrvx::bindTapeAggregators(m);
  bindSegmentOps(m);
  lrvx::bindRateLimitPolicy(m);
  bindBacktest(m);
  lrvx::bindWalkForward(m);
  lrvx::bindGridSearch(m);
  lrvx::bindHeatmap(m);
  lrvx::bindLatencyModels(m);
  lrvx::bindTapeDiff(m);
  lrvx::bindPortfolioRisk(m);
  lrvx::bindOrderGroup(m);
  lrvx::bindVenueAvailability(m);
  lrvx::bindFundingSchedule(m);
  lrvx::bindAccount(m);
  lrvx::bindFeeSchedule(m);
  lrvx::bindLiquidationEngine(m);
  lrvx::bindBareExecutor(m);
  lrvx::bindVenueStack(m);
  lrvx::bindLiveQueuePositionEstimator(m);
  lrvx::bindBarDispatchRecorder(m);
  lrvx::bindFeedClock(m);
  lrvx::bindHistory(m);
  lrvx::bindExecutionAlgos(m);
  lrvx::bindDeltaBook(m);
  lrvx::bindDexAmount(m);
  lrvx::bindAmmCurve(m);
  lrvx::bindPoolTape(m);
  lrvx::bindRunTrace(m);
  bindOptimizer(m);
  bindCompositeBook(m);
  bindStrategy(m);
  bindTargets(m);
  bindIndicatorGraph(m);
  registerOrderJourneyTracer(m);

  // Slippage model constants
  m.attr("SLIPPAGE_NONE") = 0;
  m.attr("SLIPPAGE_FIXED_TICKS") = 1;
  m.attr("SLIPPAGE_FIXED_BPS") = 2;
  m.attr("SLIPPAGE_VOLUME_IMPACT") = 3;

  // Queue model constants
  m.attr("QUEUE_NONE") = 0;
  m.attr("QUEUE_TOB") = 1;
  m.attr("QUEUE_FULL") = 2;
}
