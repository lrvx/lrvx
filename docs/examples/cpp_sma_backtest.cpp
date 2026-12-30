// SMA(10/30) crossover over one-minute bars: long while the fast average is above the slow one,
// flat otherwise.
//
//   cmake -B build -DLRVX_BUILD_DEMO=ON -DLRVX_ENABLE_BACKTEST=ON -DCMAKE_BUILD_TYPE=Release
//   cmake --build build --target cpp_sma_backtest
//   ./build/demo/cpp_sma_backtest docs/examples/data/btcusdt_1m.csv

#include "lrvx/aggregator/events/bar_event.h"
#include "lrvx/backtest/backtest_config.h"
#include "lrvx/backtest/backtest_runner.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/indicator/sma.h"
#include "lrvx/strategy/strategy.h"
#include "lrvx/util/ohlcv_csv.h"

#include <chrono>
#include <iostream>
#include <string>
#include <vector>

using namespace lrvx;

class SmaCrossover : public Strategy
{
 public:
  SmaCrossover(SymbolId symbol, const SymbolRegistry& registry)
      : Strategy(/*id=*/1, symbol, registry)
  {
  }

 protected:
  void onSymbolBar(SymbolContext& ctx, const BarEvent& ev) override
  {
    const double close = ev.bar.close.toDouble();
    _fast.update(close);
    _slow.update(close);
    if (!_slow.ready())
    {
      return;
    }

    const bool above = _fast.value() > _slow.value();
    if (above && ctx.isFlat())
    {
      emitMarketBuy(ev.symbol, Quantity::fromDouble(0.01));
    }
    else if (!above && ctx.isLong())
    {
      emitClosePosition(ev.symbol);
    }
  }

 private:
  indicator::SMA _fast{10};
  indicator::SMA _slow{30};
};

std::vector<BarEvent> loadBars(const std::string& path, SymbolId symbol)
{
  constexpr auto interval = std::chrono::minutes(1);
  std::vector<BarEvent> bars;
  util::readOhlcvCsv(path, util::CsvColumns::Ohlcv,
                     [&](const util::OhlcvCsvRow& row)
                     {
                       BarEvent ev;
                       ev.symbol = symbol;
                       ev.barType = BarType::Time;
                       ev.barTypeParam = std::chrono::nanoseconds(interval).count();
                       ev.bar.open = Price::fromDouble(row.open);
                       ev.bar.high = Price::fromDouble(row.high);
                       ev.bar.low = Price::fromDouble(row.low);
                       ev.bar.close = Price::fromDouble(row.close);
                       ev.bar.volume = Volume::fromDouble(row.volume);
                       ev.bar.startTime = fromUnixNs(row.timestampNs);
                       ev.bar.endTime = ev.bar.startTime + interval;
                       bars.push_back(ev);
                     });
  return bars;
}

int main(int argc, char** argv)
{
  if (argc != 2)
  {
    std::cerr << "usage: " << argv[0] << " <csv>\n";
    return 1;
  }

  SymbolRegistry registry;
  SymbolInfo info;
  info.exchange = "binance";
  info.symbol = "BTCUSDT";
  info.tickSize = Price::fromDouble(0.01);
  const SymbolId btc = registry.registerSymbol(info);

  BacktestConfig config;
  config.initialCapital = 10'000.0;
  config.feeRate = 0.0004;
  BacktestRunner runner(config);

  SmaCrossover strategy(btc, registry);
  runner.setStrategy(&strategy);
  const BacktestStats stats = runner.runBars(loadBars(argv[1], btc)).computeStats();

  std::cout << "Return : " << stats.returnPct << "%\n"
            << "Trades : " << stats.totalTrades << ", won " << stats.winRate * 100.0 << "%\n"
            << "Sharpe : " << stats.sharpeRatio << "\n"
            << "Max DD : " << stats.maxDrawdownPct << "%\n"
            << "Net PnL: " << stats.netPnl << "\n";
  return 0;
}
