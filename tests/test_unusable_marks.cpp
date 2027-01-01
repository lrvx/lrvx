/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/backtest/account.h"
#include "lrvx/backtest/liquidation_engine.h"
#include "lrvx/backtest/simulated_clock.h"
#include "lrvx/backtest/simulated_executor.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <iomanip>
#include <limits>
#include <memory_resource>
#include <random>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{
constexpr SymbolId BTC = 1;
constexpr SymbolId ETH = 2;
constexpr SymbolId NEVER_MARKED = 7;

using Marks = std::vector<std::pair<SymbolId, double>>;

struct NamedPrice
{
  const char* name;
  double price;
};

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNan = std::numeric_limits<double>::quiet_NaN();

const NamedPrice kNoMarks[] = {
    {"NaN", kNan},
    {"-NaN", -kNan},
    {"+inf", kInf},
    {"-inf", -kInf},
    {"zero", 0.0},
    {"-zero", -0.0},
    {"-100", -100.0},
    {"-1e-8", -1e-8},
    {"the lowest double", std::numeric_limits<double>::lowest()},
    {"0.49 of 1e-8", 4.9e-9},
    {"1e-300", 1e-300},
    {"the smallest double", std::numeric_limits<double>::denorm_min()},
};

enum class Home
{
  Engine,
  Isolated,
  Cross,
};
constexpr Home kHomes[] = {Home::Engine, Home::Isolated, Home::Cross};
constexpr double kSides[] = {1.0, -1.0};

std::string caseName(const char* mark, Home home, double side)
{
  const char* homes[] = {"position of the engine", "isolated account", "cross account"};
  return std::string(mark) + ", " + homes[static_cast<size_t>(home)] + ", " +
         (side > 0 ? "long" : "short");
}

// Maintenance margin 1 %, no slippage, a fund of 1000.
struct Desk
{
  LiquidationEngine engine;
  std::deque<Account> accounts;

  Desk()
  {
    engine.addTier(0.0, 0.01);
    engine.setLiquidationSlippageBps(0.0);
    engine.setInsuranceFundCapital(1000.0);
  }
  Desk(const Desk&) = delete;
  Desk& operator=(const Desk&) = delete;

  Account& account(uint64_t id, MarginMode mode, double equity)
  {
    Account& a = accounts.emplace_back(id, equity);
    a.setMarginMode(mode);
    engine.attachAccount(&a);
    return a;
  }

  void open(Home home, uint64_t id, SymbolId symbol, double quantity, double entry, double equity)
  {
    switch (home)
    {
      case Home::Engine:
        engine.openPosition(LeveragedPosition{.accountId = id,
                                              .symbol = symbol,
                                              .quantity = Quantity::fromDouble(quantity),
                                              .entryPrice = Price::fromDouble(entry),
                                              .equity = Volume::fromDouble(equity)});
        break;
      case Home::Isolated:
        account(id, MarginMode::Isolated, 0.0).openPosition(symbol, quantity, entry, equity);
        break;
      case Home::Cross:
        account(id, MarginMode::Cross, equity).openPosition(symbol, quantity, entry);
        break;
    }
  }

  size_t openPositions() const
  {
    size_t n = engine.positions().size();
    for (const Account& a : accounts)
    {
      n += a.positionCount();
    }
    return n;
  }
};

void write(std::ostream& os, const std::vector<LeveragedPosition>& positions)
{
  for (const auto& p : positions)
  {
    os << "  position of " << p.accountId << ": symbol " << p.symbol << " quantity " << p.quantity
       << " entry " << p.entryPrice << " equity " << p.equity << "\n";
  }
}

// All a caller can read, so two desks are compared by their texts.
std::string stateOf(const Desk& desk)
{
  const LiquidationEngine& e = desk.engine;
  std::ostringstream os;
  os << std::setprecision(17) << "fund " << e.insuranceFundBalance() << " liquidations "
     << e.liquidationsCount() << " payments " << e.insurancePaymentsCount() << " adl "
     << e.adlCloseoutsCount() << " first adl " << e.ticksToFirstAdl();
  for (const auto* values : {&e.deficitsPaidByFund(), &e.deficitsPaidByAdl(), &e.fundBalanceHistory()})
  {
    os << "\n ";
    for (const double v : *values)
    {
      os << " " << v;
    }
  }
  os << "\n ";
  for (const uint32_t size : e.cascadeSizesPerTick())
  {
    os << " " << size;
  }
  os << "\n";
  write(os, e.positions());
  for (const Account& a : desk.accounts)
  {
    os << "account " << a.accountId() << " equity " << a.equity() << " unrealised "
       << a.totalUnrealisedPnl() << " notional " << a.totalNotional() << "\n";
    for (const SymbolId symbol : {BTC, ETH, NEVER_MARKED})
    {
      os << "  mark of " << symbol << ": " << a.markFor(symbol) << " at " << a.markTsFor(symbol)
         << "\n";
    }
    write(os, a.positions());
  }
  return os.str();
}

std::string textOf(const LiquidationOutcome& out)
{
  std::ostringstream os;
  os << std::setprecision(17) << "fund " << out.insuranceFundDelta << " liquidations "
     << out.liquidationsCount << " payments " << out.insurancePaymentsCount << " adl "
     << out.adlCloseoutsCount << " liquidated";
  for (const uint64_t id : out.liquidated)
  {
    os << " " << id;
  }
  os << " deleveraged";
  for (const uint64_t id : out.adlClosedOut)
  {
    os << " " << id;
  }
  return os.str();
}

const std::string kNothingHappened = textOf(LiquidationOutcome{});

void feedBook(SimulatedExecutor& ex, SymbolId symbol, double bid, double ask)
{
  std::pmr::monotonic_buffer_resource pool(1024);
  std::pmr::vector<BookLevel> bids(&pool);
  std::pmr::vector<BookLevel> asks(&pool);
  bids.emplace_back(Price::fromDouble(bid), Quantity::fromDouble(100.0));
  asks.emplace_back(Price::fromDouble(ask), Quantity::fromDouble(100.0));
  ex.onBookUpdate(symbol, bids, asks);
}
}  // namespace

// 10 at 100 with 300 of margin. 99 costs a long 10; 40 costs it 600, so 300 are
// owed. A short mirrors that at 101 and 160.
TEST(UnusableMarks, OnMarkWalksNothingAndTheNextGoodMarkWorks)
{
  for (const auto& [name, bad] : kNoMarks)
  {
    for (const Home home : kHomes)
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(caseName(name, home, side));
        const double quiet = 100.0 - side;
        const double due = 100.0 - 60.0 * side;
        Desk desk;
        desk.open(home, 42, BTC, 10.0 * side, 100.0, 300.0);

        // Before any mark.
        std::string before = stateOf(desk);
        EXPECT_EQ(textOf(desk.engine.onMark(BTC, bad)), kNothingHappened);
        EXPECT_EQ(stateOf(desk), before);

        desk.engine.onMarks({{BTC, quiet}}, 100);
        EXPECT_EQ(desk.openPositions(), 1u);
        before = stateOf(desk);
        EXPECT_EQ(textOf(desk.engine.onMark(BTC, bad)), kNothingHappened);
        EXPECT_EQ(textOf(desk.engine.onMark(ETH, bad)), kNothingHappened);
        EXPECT_EQ(stateOf(desk), before);

        // Under water at the mark the account holds, and not walked yet.
        for (Account& a : desk.accounts)
        {
          a.setMark(BTC, due, 200);
        }
        before = stateOf(desk);
        EXPECT_EQ(textOf(desk.engine.onMark(BTC, bad)), kNothingHappened);
        EXPECT_EQ(stateOf(desk), before);

        const auto out = desk.engine.onMark(BTC, due);
        EXPECT_EQ(out.liquidated, std::vector<uint64_t>{42});
        EXPECT_DOUBLE_EQ(out.insuranceFundDelta, -300.0);
        EXPECT_DOUBLE_EQ(desk.engine.insuranceFundBalance(), 700.0);
        EXPECT_EQ(desk.engine.liquidationsCount(), 1u);
        EXPECT_EQ(desk.openPositions(), 0u);
      }
    }
  }
}

// 1000 of equity, 10 BTC from 100 and 10 ETH from 200: at 600 and 80 the legs
// make +5000 and -1200.
TEST(UnusableMarks, OnMarksKeepsTheMarkOfASkippedLegOfACrossAccount)
{
  struct Case
  {
    const char* name;
    std::function<Marks(double)> marks;
    int64_t btcTs;
    int64_t ethTs;
  };
  const Case cases[] = {
      {"first", [](double bad)
       { return Marks{{BTC, bad}, {ETH, 80.0}}; }, 100, 200},
      {"last", [](double bad)
       { return Marks{{ETH, 80.0}, {BTC, bad}}; }, 100, 200},
      {"alone", [](double bad)
       { return Marks{{BTC, bad}}; }, 100, 100},
      {"both", [](double bad)
       { return Marks{{BTC, bad}, {ETH, bad}}; }, 100, 100},
      {"after a good one of its symbol", [](double bad)
       { return Marks{{BTC, 600.0}, {BTC, bad}, {ETH, 80.0}}; }, 200, 200},
      {"before a good one of its symbol", [](double bad)
       { return Marks{{BTC, bad}, {BTC, 600.0}, {ETH, 80.0}}; }, 200, 200},
      {"of a symbol nobody holds", [](double bad)
       { return Marks{{NEVER_MARKED, bad}, {BTC, 600.0}, {ETH, 80.0}}; }, 200, 200},
  };
  for (const auto& [name, bad] : kNoMarks)
  {
    for (const Case& c : cases)
    {
      SCOPED_TRACE(std::string(name) + ", " + c.name);
      Desk desk;
      Account& a = desk.account(1, MarginMode::Cross, 1000.0);
      a.openPosition(BTC, 10.0, 100.0);
      a.openPosition(ETH, 10.0, 200.0);
      ASSERT_EQ(textOf(desk.engine.onMarks({{BTC, 600.0}, {ETH, 80.0}}, 100)), kNothingHappened);

      EXPECT_EQ(textOf(desk.engine.onMarks(c.marks(bad), 200)), kNothingHappened);

      EXPECT_EQ(a.positionCount(), 2u);
      EXPECT_EQ(a.equity(), Volume::fromDouble(1000.0));
      EXPECT_EQ(a.totalUnrealisedPnl(), Volume::fromDouble(3800.0));
      EXPECT_EQ(a.markFor(BTC), Price::fromDouble(600.0));
      EXPECT_EQ(a.markFor(ETH), Price::fromDouble(80.0));
      EXPECT_EQ(a.markTsFor(BTC), c.btcTs);
      EXPECT_EQ(a.markTsFor(ETH), c.ethTs);
      EXPECT_EQ(a.markFor(NEVER_MARKED), Price{});
      EXPECT_EQ(a.markTsFor(NEVER_MARKED), INT64_MIN);
      EXPECT_EQ(a.hasStaleMarks(/*nowNs=*/250, /*budgetNs=*/60), c.btcTs == 100);

      // Without the gain of BTC the account owes 200.
      const auto out = desk.engine.onMarks({{BTC, 100.0}, {ETH, 80.0}}, 300);
      EXPECT_EQ(a.positionCount(), 0u);
      EXPECT_DOUBLE_EQ(out.insuranceFundDelta, -200.0);
      EXPECT_DOUBLE_EQ(desk.engine.insuranceFundBalance(), 800.0);
    }
  }
}

// ETH falls from 200 to 40 and leaves 1500 - 1600 = -100.
TEST(UnusableMarks, OnMarksWalksTheGoodPairs)
{
  for (const auto& [name, bad] : kNoMarks)
  {
    for (const Home home : {Home::Engine, Home::Isolated})
    {
      for (const bool badFirst : {true, false})
      {
        SCOPED_TRACE(caseName(name, home, 1.0) + (badFirst ? ", first" : ", last"));
        Desk desk;
        desk.open(home, 1, BTC, 10.0, 100.0, 500.0);
        desk.open(home, 2, ETH, 10.0, 200.0, 1500.0);
        desk.open(home, 3, BTC, -10.0, 100.0, 500.0);

        const auto out = desk.engine.onMarks(
            badFirst ? Marks{{BTC, bad}, {ETH, 40.0}} : Marks{{ETH, 40.0}, {BTC, bad}}, 100);

        EXPECT_EQ(out.liquidated, std::vector<uint64_t>{2});
        EXPECT_DOUBLE_EQ(out.insuranceFundDelta, -100.0);
        EXPECT_EQ(desk.openPositions(), 2u);
        for (const Account& a : desk.accounts)
        {
          EXPECT_EQ(a.markTsFor(BTC), INT64_MIN);
          EXPECT_EQ(a.markTsFor(ETH), 100);
        }
      }
    }
  }
}

TEST(UnusableMarks, AnAccountKeepsItsLastMark)
{
  struct Setter
  {
    std::string name;
    std::function<void(Account&, SymbolId, int64_t)> set;
  };
  std::vector<Setter> setters;
  for (const auto& [name, bad] : kNoMarks)
  {
    setters.push_back({std::string("double ") + name, [bad = bad](Account& a, SymbolId s, int64_t ts)
                       { a.setMark(s, bad, ts); }});
  }
  for (const int64_t raw : {int64_t{0}, int64_t{-1}, int64_t{-10'000'000'000}, INT64_MIN})
  {
    setters.push_back({"Price of raw " + std::to_string(raw), [raw](Account& a, SymbolId s, int64_t ts)
                       { a.setMark(s, Price::fromRaw(raw), ts); }});
  }

  for (const Setter& bad : setters)
  {
    for (const MarginMode mode : {MarginMode::Cross, MarginMode::Isolated})
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(bad.name + (mode == MarginMode::Cross ? ", cross" : ", isolated") +
                     (side > 0 ? ", long" : ", short"));
        Account a(1, 1000.0);
        a.setMarginMode(mode);
        a.openPosition(BTC, 2.0 * side, 100.0, 50.0);

        bad.set(a, BTC, 100);
        EXPECT_EQ(a.markFor(BTC), Price{});
        EXPECT_EQ(a.markTsFor(BTC), INT64_MIN);
        EXPECT_TRUE(a.hasStaleMarks(100, 1'000'000));
        EXPECT_EQ(a.totalUnrealisedPnl(), Volume{});
        EXPECT_EQ(a.totalNotional(), Volume::fromDouble(200.0));

        a.setMark(BTC, 110.0, 200);
        for (const int64_t ts : {int64_t{300}, int64_t{150}, int64_t{0}})
        {
          bad.set(a, BTC, ts);
          EXPECT_EQ(a.markFor(BTC), Price::fromDouble(110.0));
          EXPECT_EQ(a.markTsFor(BTC), 200);
          EXPECT_EQ(a.totalUnrealisedPnl(), Volume::fromDouble(20.0 * side));
          EXPECT_EQ(a.totalNotional(), Volume::fromDouble(220.0));
          EXPECT_FALSE(a.hasStaleMarks(300, 100));
          EXPECT_TRUE(a.hasStaleMarks(301, 100));
        }

        a.setMark(BTC, Price::fromDouble(120.0), 400);
        EXPECT_EQ(a.markFor(BTC), Price::fromDouble(120.0));
        EXPECT_EQ(a.markTsFor(BTC), 400);
        EXPECT_FALSE(a.hasStaleMarks(500, 100));

        bad.set(a, BTC, 500);
        a.closePosition(BTC);
        EXPECT_EQ(a.equity(), Volume::fromDouble(1000.0 + 40.0 * side));
      }
    }
  }
}

// The smallest prices that are not zero in fixed point.
TEST(UnusableMarks, ATinyPriceIsAMark)
{
  for (const double price : {1e-8, 6e-9})
  {
    for (const Home home : kHomes)
    {
      SCOPED_TRACE(caseName(price == 1e-8 ? "1e-8" : "6e-9", home, 1.0));
      Desk desk;
      desk.open(home, 42, BTC, 10.0, 100.0, 300.0);
      const auto out = desk.engine.onMark(BTC, price);
      EXPECT_EQ(out.liquidated, std::vector<uint64_t>{42});
      EXPECT_NEAR(out.insuranceFundDelta, -700.0, 1e-6);
      for (const Account& a : desk.accounts)
      {
        EXPECT_EQ(a.markFor(BTC), Price::fromRaw(1));
      }
    }
  }
}

// Two books, a fund that runs out and winners on both sides to deleverage. One
// desk gets the good marks only, the other the bad ones between them.
TEST(UnusableMarks, ADeskThatGetsThemEndsLikeOneThatDoesNot)
{
  const auto fill = [](Desk& desk)
  {
    desk.engine.setInsuranceFundCapital(150.0);
    uint64_t id = 0;
    for (const SymbolId symbol : {BTC, ETH})
    {
      for (const Home home : kHomes)
      {
        for (const double side : kSides)
        {
          for (const double equity : {100.0, 400.0})
          {
            desk.open(home, ++id, symbol, 10.0 * side, 100.0, equity);
          }
        }
      }
    }
    Account& both = desk.account(++id, MarginMode::Cross, 300.0);
    both.openPosition(BTC, 10.0, 100.0);
    both.openPosition(ETH, -10.0, 100.0);
  };

  std::mt19937 rng(7);
  const auto below = [&rng](uint32_t n)
  { return static_cast<uint32_t>(rng() % n); };
  const auto anyBad = [&]
  { return kNoMarks[below(std::size(kNoMarks))].price; };
  size_t liquidations = 0;
  size_t closeouts = 0;
  for (int round = 0; round < 100; ++round)
  {
    SCOPED_TRACE("round " + std::to_string(round));
    Desk clean;
    Desk fed;
    fill(clean);
    fill(fed);
    double price[] = {0.0, 100.0, 100.0};
    for (int64_t ts = 1; ts <= 25; ++ts)
    {
      const SymbolId symbol = below(2) == 0 ? BTC : ETH;
      price[symbol] += static_cast<double>(below(17)) - 8.0;
      const SymbolId badSymbol = below(2) == 0 ? BTC : ETH;
      switch (below(3))
      {
        case 0:
          fed.engine.onMark(badSymbol, anyBad());
          EXPECT_EQ(textOf(fed.engine.onMark(symbol, price[symbol])),
                    textOf(clean.engine.onMark(symbol, price[symbol])));
          break;
        case 1:
          for (Account& a : fed.accounts)
          {
            a.setMark(badSymbol, anyBad(), ts);
          }
          EXPECT_EQ(textOf(fed.engine.onMarks({{symbol, price[symbol]}}, ts)),
                    textOf(clean.engine.onMarks({{symbol, price[symbol]}}, ts)));
          break;
        default:
        {
          const Marks good{{BTC, price[BTC]}, {ETH, price[ETH]}};
          Marks mixed = good;
          for (uint32_t i = 1 + below(3); i > 0; --i)
          {
            mixed.insert(mixed.begin() + below(static_cast<uint32_t>(mixed.size() + 1)),
                         {badSymbol, anyBad()});
          }
          EXPECT_EQ(textOf(fed.engine.onMarks(mixed, ts)), textOf(clean.engine.onMarks(good, ts)));
          break;
        }
      }
      ASSERT_EQ(stateOf(fed), stateOf(clean)) << "step " << ts;
    }
    liquidations += clean.engine.liquidationsCount();
    closeouts += clean.engine.adlCloseoutsCount();
  }
  EXPECT_GT(liquidations, 100u);
  EXPECT_GT(closeouts, 20u);
}

// === With an executor ===

// 10 from 100 with 10 of margin, under water at 80. The book trades at 80.
TEST(UnusableMarks, SendsNoClosingOrder)
{
  for (const auto& [name, bad] : kNoMarks)
  {
    for (const Home home : kHomes)
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(caseName(name, home, side));
        const double due = 100.0 - 20.0 * side;
        SimulatedClock clock;
        SimulatedExecutor executor(clock);
        Desk desk;
        desk.engine.setExecutor(&executor);
        desk.open(home, 42, BTC, 10.0 * side, 100.0, 10.0);
        feedBook(executor, BTC, due - 0.5, due + 0.5);

        const std::string before = stateOf(desk);
        EXPECT_EQ(textOf(desk.engine.onMark(BTC, bad)), kNothingHappened);
        EXPECT_EQ(textOf(desk.engine.onMarks({{BTC, bad}}, 5)), kNothingHappened);
        EXPECT_TRUE(executor.fills().empty());
        EXPECT_EQ(stateOf(desk), before);

        EXPECT_EQ(desk.engine.onMark(BTC, due).liquidationsCount, 1u);
        EXPECT_EQ(executor.fills().size(), 1u);
        EXPECT_EQ(desk.openPositions(), 0u);
      }
    }
  }
}

// The closing order waits for a market and trades when a book comes. What it
// traded is booked by the next good mark.
TEST(UnusableMarks, BooksNothingOfAClosingOrderAtWork)
{
  for (const auto& [name, bad] : kNoMarks)
  {
    for (const Home home : kHomes)
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(caseName(name, home, side));
        const double due = 100.0 - 20.0 * side;
        SimulatedClock clock;
        SimulatedExecutor executor(clock);
        Desk desk;
        desk.engine.setExecutor(&executor);
        desk.open(home, 42, BTC, 10.0 * side, 100.0, 10.0);
        ASSERT_EQ(desk.engine.onMark(BTC, due).liquidationsCount, 0u);
        feedBook(executor, BTC, due - 0.5, due + 0.5);
        ASSERT_EQ(executor.fills().size(), 1u);

        const std::string before = stateOf(desk);
        EXPECT_EQ(textOf(desk.engine.onMark(BTC, bad)), kNothingHappened);
        EXPECT_EQ(stateOf(desk), before);

        // Sold at 79.5: 10 - 205 = -195, the mirror image for a short.
        const auto out = desk.engine.onMark(BTC, due);
        EXPECT_EQ(out.liquidated, std::vector<uint64_t>{42});
        EXPECT_DOUBLE_EQ(out.insuranceFundDelta, -195.0);
        EXPECT_EQ(executor.fills().size(), 1u);
        EXPECT_EQ(desk.openPositions(), 0u);
      }
    }
  }
}

namespace
{
// Two holders of 10 from 100: the first is under water at 80, the second has
// 220 of margin and is not. The book is at 40, so a mark taken from it sinks
// the second as well. Mirrored at 100 for shorts.
struct Cascade
{
  SimulatedClock clock;
  SimulatedExecutor executor{clock};
  Desk desk;
  double mark;
  double bookMid;

  Cascade(Home home, double side) : mark(100.0 - 20.0 * side), bookMid(100.0 - 60.0 * side)
  {
    desk.engine.setAdlEnabled(false);
    desk.engine.setExecutor(&executor);
    desk.open(home, 1, BTC, 10.0 * side, 100.0, 10.0);
    desk.open(home, 2, BTC, 10.0 * side, 100.0, 220.0);
    feedBook(executor, BTC, bookMid - 0.5, bookMid + 0.5);
  }
};
}  // namespace

TEST(UnusableMarks, AnImpactThatGivesNoneEndsTheCascade)
{
  for (const double weight : {kNan, -kNan})
  {
    for (const Home home : kHomes)
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(caseName("a NaN weight", home, side));
        Cascade c(home, side);
        LiquidationEngine& engine = c.desk.engine;
        engine.setMarkImpactModel(LiquidationEngine::MarkImpactModel::BookAnchored, weight);

        EXPECT_EQ(engine.onMark(BTC, c.mark).liquidated, std::vector<uint64_t>{1});
        EXPECT_EQ(engine.cascadeSizesPerTick(), std::vector<uint32_t>{1});
        EXPECT_EQ(c.executor.fills().size(), 1u);
        EXPECT_EQ(c.desk.openPositions(), 1u);
        for (const Account& a : c.desk.accounts)
        {
          EXPECT_EQ(a.markFor(BTC), Price::fromDouble(c.mark));
        }

        EXPECT_EQ(engine.onMark(BTC, c.bookMid).liquidated, std::vector<uint64_t>{2});
        EXPECT_EQ(c.desk.openPositions(), 0u);
      }
    }
  }
}

TEST(UnusableMarks, AnImpactThatGivesAMarkCascades)
{
  using Model = LiquidationEngine::MarkImpactModel;
  const std::pair<Model, double> impacts[] = {
      {Model::BookAnchored, 1.0},
      {Model::BookAnchored, kInf},  // clamped to 1
      {Model::BookOnly, 0.3},
      {Model::BookOnly, kNan},  // does not use the weight
  };
  for (const auto& [model, weight] : impacts)
  {
    for (const Home home : kHomes)
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(caseName(std::to_string(weight).c_str(), home, side));
        Cascade c(home, side);
        c.desk.engine.setMarkImpactModel(model, weight);
        EXPECT_EQ(c.desk.engine.onMark(BTC, c.mark).liquidated, (std::vector<uint64_t>{1, 2}));
        EXPECT_EQ(c.desk.engine.cascadeSizesPerTick(), (std::vector<uint32_t>{1, 1}));
        for (const Account& a : c.desk.accounts)
        {
          EXPECT_EQ(a.markFor(BTC), Price::fromDouble(c.bookMid));
        }
      }
    }
  }
}

// 1 goes under water and is sold for 195 less than it has, with no fund to pay.
// The other side of the market is 2: paying leaves it 15 against a loss of 150
// on ETH. The next round would find it, and the mark of that round is none.
TEST(UnusableMarks, AnAccountSunkByTheFirstRoundWaitsForTheNextMark)
{
  for (const double weight : {kNan, -kNan})
  {
    for (const Home home : kHomes)
    {
      for (const double side : kSides)
      {
        SCOPED_TRACE(caseName("a NaN weight", home, side));
        const double due = 100.0 - 20.0 * side;
        SimulatedClock clock;
        SimulatedExecutor executor(clock);
        Desk desk;
        LiquidationEngine& engine = desk.engine;
        engine.setInsuranceFundCapital(0.0);
        engine.setExecutor(&executor);
        engine.setMarkImpactModel(LiquidationEngine::MarkImpactModel::BookAnchored, weight);
        desk.open(home, 1, BTC, 10.0 * side, 100.0, 10.0);
        Account& payer = desk.account(2, MarginMode::Cross, 10.0);
        payer.openPosition(BTC, -10.0 * side, 100.0);
        payer.openPosition(ETH, 10.0, 100.0);
        payer.setMark(ETH, 85.0);
        desk.open(home, 3, BTC, 10.0 * side, 100.0, 300.0);
        feedBook(executor, BTC, due - 0.5, due + 0.5);
        feedBook(executor, ETH, 84.5, 85.5);

        const auto out = engine.onMark(BTC, due);
        EXPECT_EQ(out.liquidated, std::vector<uint64_t>{1});
        EXPECT_EQ(out.adlClosedOut, std::vector<uint64_t>{2});
        EXPECT_EQ(engine.cascadeSizesPerTick(), std::vector<uint32_t>{1});
        EXPECT_EQ(executor.fills().size(), 1u);
        EXPECT_EQ(payer.positionCount(), 1u);
        EXPECT_EQ(desk.openPositions(), 2u);

        EXPECT_EQ(engine.onMark(ETH, 85.0).liquidated, std::vector<uint64_t>{2});
        EXPECT_EQ(desk.openPositions(), 1u);
      }
    }
  }
}
