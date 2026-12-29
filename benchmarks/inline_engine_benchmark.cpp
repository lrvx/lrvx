/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Tick-to-order latency, from the socket to the order's send(), for the ways
// of hosting one strategy:
//
//   bus            the ingest thread publishes to a TradeBus, the strategy runs
//                  on its consumer thread (Engine's shape, default backoff)
//   bus-spin       the same with BackoffMode::AGGRESSIVE
//   bus-stepped    the ingest thread publishes and steps the consumer itself
//                  (setOwnConsumerThreads(false) + pollConsumer)
//   inline-virtual InlineEngine over the interfaces
//   inline-static  InlineEngine over the concrete types
//
// Everything else is the same code: TCP loopback, a busy-polling reader, a
// parser for a Bybit-like publicTrade frame, one strategy that sends one IOC
// order per trade, a risk check, a JSON order body, send(). Not here, because
// it would be the same for all: TLS, WebSocket and HTTP framing, signing, and
// a network. Add them to judge what a gain is worth.
//
// Two spans per event:
//   engine  recv() returned the frame -> the call to send() for its order
//   wire    the peer is about to send the frame -> the peer has the order
//
// The bus rows are given their best case: one bus and one consumer, where a
// live strategy has one per event type.
//
// A percentile bench, so not on google-benchmark. Linux, 4 cores or more.
// Usage: inline_engine_benchmark [rounds] [ingest cpu] [consumer cpu] [peer cpu]

#include "lrvx/book/bus/trade_bus.h"
#include "lrvx/engine/inline_engine.h"
#include "lrvx/engine/symbol_registry.h"
#include "lrvx/risk/abstract_risk_manager.h"
#include "lrvx/strategy/strategy.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef __linux__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace lrvx;

namespace
{

int64_t monoNs() { return nowNsMonotonic(); }

[[noreturn]] void die(const char* what)
{
  std::perror(what);
  std::exit(1);
}

void pinSelf(int cpu)
{
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0)
  {
    die("pthread_setaffinity_np");
  }
}

void spinFor(int64_t ns)
{
  const int64_t until = monoNs() + ns;
  while (monoNs() < until)
  {
  }
}

struct SocketPair
{
  int engine{-1};
  int peer{-1};

  SocketPair()
  {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    if (listener < 0 || ::bind(listener, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
        ::listen(listener, 1) != 0 ||
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0)
    {
      die("listen");
    }
    engine = ::socket(AF_INET, SOCK_STREAM, 0);
    if (::connect(engine, reinterpret_cast<sockaddr*>(&addr), len) != 0)
    {
      die("connect");
    }
    peer = ::accept(listener, nullptr, nullptr);
    ::close(listener);
    const int one = 1;
    ::setsockopt(engine, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    ::setsockopt(peer, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  }
  ~SocketPair()
  {
    ::close(engine);
    ::close(peer);
  }
  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;
};

void sendAll(int fd, const char* data, size_t size)
{
  while (size > 0)
  {
    const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
    if (n <= 0)
    {
      die("send");
    }
    data += n;
    size -= static_cast<size_t>(n);
  }
}

// Per event, indexed by its number on the tape. Each array has one writer and
// is read after the threads are joined.
struct Stamps
{
  explicit Stamps(size_t n) : peerSent(n), received(n), ordered(n), peerGot(n) {}
  std::vector<int64_t> peerSent;
  std::vector<int64_t> received;
  std::vector<int64_t> ordered;
  std::vector<int64_t> peerGot;
};

int64_t decimalRaw(std::string_view text)
{
  int64_t raw = 0;
  int decimals = -1;
  for (const char c : text)
  {
    if (c == '.')
    {
      decimals = 0;
      continue;
    }
    raw = raw * 10 + (c - '0');
    decimals += decimals >= 0 ? 1 : 0;
  }
  for (int d = std::max(decimals, 0); d < 8; ++d)
  {
    raw *= 10;
  }
  return raw;
}

std::string_view field(std::string_view frame, std::string_view key)
{
  const size_t from = frame.find(key);
  if (from == std::string_view::npos)
  {
    std::fprintf(stderr, "bad frame: %.*s\n", int(frame.size()), frame.data());
    std::exit(1);
  }
  const size_t begin = from + key.size();
  return frame.substr(begin, frame.find('"', begin) - begin);
}

TradeEvent parseTrade(std::string_view frame, SymbolId symbol)
{
  TradeEvent ev;
  ev.trade.symbol = symbol;
  ev.trade.isBuy = field(frame, "\"S\":\"") == "Buy";
  ev.trade.quantity = Quantity::fromRaw(decimalRaw(field(frame, "\"v\":\"")));
  ev.trade.price = Price::fromRaw(decimalRaw(field(frame, "\"p\":\"")));
  const std::string_view id = field(frame, "\"i\":\"");
  std::from_chars(id.data(), id.data() + id.size(), ev.seq);
  return ev;
}

class SocketExecutor final : public IOrderExecutor
{
 public:
  SocketExecutor(int fd, Stamps& stamps) : _fd(fd), _stamps(&stamps) { _body.reserve(512); }

  // One order per trade, in order, so the n-th order answers the n-th trade.
  void submitOrder(const Order& order) override
  {
    char num[32];
    _body.assign("{\"category\":\"linear\",\"symbol\":\"BTCUSDT\",\"orderLinkId\":\"");
    append(num, order.id);
    _body.append(order.side == Side::BUY ? "\",\"side\":\"Buy\"" : "\",\"side\":\"Sell\"");
    _body.append(",\"orderType\":\"Limit\",\"timeInForce\":\"IOC\",\"price\":\"");
    appendDecimal(num, order.price.raw());
    _body.append("\",\"qty\":\"");
    appendDecimal(num, order.quantity.raw());
    _body.append("\"}\n");
    _stamps->ordered[_sent++] = monoNs();
    sendAll(_fd, _body.data(), _body.size());
  }

 private:
  template <typename Int>
  void append(char (&buf)[32], Int value)
  {
    _body.append(buf, std::to_chars(buf, buf + sizeof(buf), value).ptr);
  }
  void appendDecimal(char (&buf)[32], int64_t raw)
  {
    append(buf, raw / 100'000'000);
    _body.push_back('.');
    char* const end = std::to_chars(buf, buf + sizeof(buf), 100'000'000 + raw % 100'000'000).ptr;
    _body.append(buf + 1, end);
  }

  int _fd;
  Stamps* _stamps;
  size_t _sent{0};
  std::string _body;
};

class LimitRisk final : public IRiskManager
{
 public:
  bool allow(const Order& order) const override
  {
    return order.quantity <= _maxQty && order.price > Price{} && order.price < _maxPrice;
  }

 private:
  Quantity _maxQty{Quantity::fromDouble(10.0)};
  Price _maxPrice{Price::fromDouble(1'000'000.0)};
};

class EmaTaker final : public Strategy
{
 public:
  EmaTaker(SymbolId symbol, const SymbolRegistry& registry, int64_t workNs, int consumerCpu)
      : Strategy(1, symbol, registry), _workNs(workNs), _consumerCpu(consumerCpu)
  {
  }

  void onSymbolTrade(SymbolContext&, const TradeEvent& ev) override
  {
    if (_consumerCpu >= 0)
    {
      // The first event arrives on the bus's own thread: the one to pin.
      pinSelf(_consumerCpu);
      _consumerCpu = -1;
    }
    const int64_t p = ev.trade.price.raw();
    _fast += (p - _fast) >> 4;
    _slow += (p - _slow) >> 7;
    if (_workNs > 0)
    {
      spinFor(_workNs);
    }
    const Quantity qty = Quantity::fromRaw(1'000'000);
    if (_fast > _slow)
    {
      emitLimitBuy(ev.trade.symbol, ev.trade.price, qty, TimeInForce::IOC);
    }
    else
    {
      emitLimitSell(ev.trade.symbol, ev.trade.price, qty, TimeInForce::IOC);
    }
  }

 private:
  int64_t _fast{0};
  int64_t _slow{0};
  int64_t _workNs;
  int _consumerCpu;
};

struct Scenario
{
  const char* name;
  size_t events;
  size_t burst;      // frames in one send()
  int64_t periodNs;  // between sends
  int64_t workNs;    // extra work in the strategy's hook
};

enum class Host
{
  BUS,
  BUS_SPIN,
  BUS_STEPPED,
  INLINE_VIRTUAL,
  INLINE_STATIC
};
constexpr std::array kHosts{Host::BUS, Host::BUS_SPIN, Host::BUS_STEPPED, Host::INLINE_VIRTUAL,
                            Host::INLINE_STATIC};
constexpr std::array<const char*, 5> kHostNames{"bus", "bus-spin", "bus-stepped",
                                                "inline-virtual", "inline-static"};

struct Cpus
{
  int ingest{1};
  int consumer{2};
  int peer{3};
};

// Reads frames until `events` of them have been delivered.
template <typename Deliver>
void ingest(int fd, size_t events, SymbolId symbol, Stamps& stamps, Deliver&& deliver)
{
  std::vector<char> buffer(1 << 20);
  size_t held = 0;
  size_t seen = 0;
  while (seen < events)
  {
    const ssize_t n = ::recv(fd, buffer.data() + held, buffer.size() - held, MSG_DONTWAIT);
    if (n <= 0)
    {
      continue;
    }
    const int64_t now = monoNs();
    held += static_cast<size_t>(n);
    // Every frame this recv() completed arrived now, however long it then
    // waits its turn.
    const size_t complete =
        static_cast<size_t>(std::count(buffer.data() + held - n, buffer.data() + held, '\n'));
    std::fill_n(stamps.received.begin() + static_cast<ptrdiff_t>(seen), complete, now);
    size_t begin = 0;
    for (size_t i = 0; i < complete; ++i)
    {
      const char* const start = buffer.data() + begin;
      const char* const end = static_cast<const char*>(std::memchr(start, '\n', held - begin));
      deliver(parseTrade({start, end}, symbol));
      begin = static_cast<size_t>(end - buffer.data()) + 1;
    }
    std::memmove(buffer.data(), buffer.data() + begin, held - begin);
    held -= begin;
    seen += complete;
  }
}

// Sends the tape on schedule, whatever the engine is doing, and stamps the
// orders as they come back.
void runPeer(int marketFd, int orderFd, const Scenario& sc, Stamps& stamps)
{
  std::vector<std::string> sends;
  uint64_t rng = 0x9E3779B97F4A7C15ull;
  int64_t cents = 6'000'000;
  for (size_t i = 0; i < sc.events; ++i)
  {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    cents += static_cast<int64_t>(rng % 401) - 200;
    char frame[256];
    std::snprintf(frame, sizeof(frame),
                  "{\"topic\":\"publicTrade.BTCUSDT\",\"type\":\"snapshot\",\"ts\":1672304486868,"
                  "\"data\":[{\"T\":1672304486865,\"s\":\"BTCUSDT\",\"S\":\"%s\",\"v\":\"0.%03u\","
                  "\"p\":\"%lld.%02lld\",\"L\":\"PlusTick\",\"i\":\"%zu\",\"BT\":false}]}\n",
                  (rng & 1) != 0 ? "Buy" : "Sell", unsigned(rng >> 40) % 1000,
                  static_cast<long long>(cents / 100), static_cast<long long>(cents % 100), i);
    if (i % sc.burst == 0)
    {
      sends.emplace_back();
    }
    sends.back() += frame;
  }

  std::array<char, 65536> in{};
  size_t got = 0;
  const int64_t start = monoNs() + 1'000'000;
  for (size_t s = 0; got < sc.events;)
  {
    if (s < sends.size() && monoNs() >= start + static_cast<int64_t>(s) * sc.periodNs)
    {
      const size_t first = s * sc.burst;
      const size_t count = std::min(sc.burst, sc.events - first);
      std::fill_n(stamps.peerSent.begin() + static_cast<ptrdiff_t>(first), count, monoNs());
      sendAll(marketFd, sends[s].data(), sends[s].size());
      ++s;
    }
    const ssize_t n = ::recv(orderFd, in.data(), in.size(), MSG_DONTWAIT);
    if (n > 0)
    {
      const auto orders = static_cast<size_t>(std::count(in.data(), in.data() + n, '\n'));
      std::fill_n(stamps.peerGot.begin() + static_cast<ptrdiff_t>(got), orders, monoNs());
      got += orders;
    }
  }
}

struct Percentiles
{
  double p50, p99, p999;
};

Percentiles spans(const std::vector<int64_t>& from, const std::vector<int64_t>& to, size_t skip)
{
  std::vector<int64_t> d;
  d.reserve(from.size());
  for (size_t i = skip; i < from.size(); ++i)
  {
    d.push_back(to[i] - from[i]);
  }
  std::sort(d.begin(), d.end());
  const auto at = [&](double q)
  { return double(d[size_t(q * double(d.size() - 1))]) / 1000.0; };
  return {at(0.50), at(0.99), at(0.999)};
}

struct RunResult
{
  Percentiles engine, wire;
};

RunResult run(Host host, const Scenario& sc, const Cpus& cpus)
{
  // Two connections, as with a venue. On one, a bus's consumer sending an order
  // would fight the reader polling the same socket for the socket's lock, and
  // the bench would charge the bus for it.
  SocketPair market;
  SocketPair orders;
  Stamps stamps(sc.events);
  SymbolRegistry registry;
  const SymbolId symbol = registry.registerSymbol("bybit", "BTCUSDT");
  SocketExecutor executor(orders.engine, stamps);
  LimitRisk risk;
  const bool ownThread = host == Host::BUS || host == Host::BUS_SPIN;
  EmaTaker strategy(symbol, registry, sc.workNs, ownThread ? cpus.consumer : -1);

  std::thread peer;
  const auto startPeer = [&]
  {
    peer = std::thread(
        [&]
        {
          pinSelf(cpus.peer);
          runPeer(market.peer, orders.peer, sc, stamps);
        });
  };

  std::thread engineThread(
      [&]
      {
        // The bus's consumer inherits this mask until its first event.
        if (!ownThread)
        {
          pinSelf(cpus.ingest);
        }
        if (host == Host::INLINE_STATIC || host == Host::INLINE_VIRTUAL)
        {
          const auto drive = [&](auto& engine)
          {
            engine.start();
            startPeer();
            ingest(market.engine, sc.events, symbol, stamps,
                   [&](const TradeEvent& ev)
                   { engine.onTrade(ev); });
            engine.stop();
          };
          if (host == Host::INLINE_STATIC)
          {
            InlineEngine<EmaTaker, SocketExecutor, LimitRisk> engine(strategy, executor, risk);
            drive(engine);
          }
          else
          {
            InlineEngine<IStrategy, IOrderExecutor, IRiskManager> engine(strategy, executor, risk);
            drive(engine);
          }
          return;
        }

        InlineSignalGateway<IOrderExecutor, IRiskManager> gateway(executor, risk);
        strategy.setSignalHandler(&gateway);
        auto bus = std::make_unique<TradeBus>();
        bus->subscribe(&strategy);
        bus->setOwnConsumerThreads(ownThread);
        bus->enableDrainOnStop();
        if (host == Host::BUS_SPIN)
        {
          bus->setBackoffMode(BackoffMode::AGGRESSIVE);
        }
        bus->start();
        if (ownThread)
        {
          pinSelf(cpus.ingest);
        }
        startPeer();
        ingest(market.engine, sc.events, symbol, stamps,
               [&](const TradeEvent& ev)
               {
                 bus->publish(ev);
                 if (!ownThread)
                 {
                   while (bus->pollConsumer(0))
                   {
                   }
                 }
               });
        bus->stop();
      });
  engineThread.join();
  peer.join();

  // The first events pay for cold caches and for pinning the consumer.
  const size_t skip = sc.events / 50;
  return {spans(stamps.received, stamps.ordered, skip), spans(stamps.peerSent, stamps.peerGot, skip)};
}

// Median over the rounds, with the range the rounds covered.
struct Summary
{
  double median, low, high;
};
Summary summarize(std::vector<double> v)
{
  std::sort(v.begin(), v.end());
  return {v[v.size() / 2], v.front(), v.back()};
}

}  // namespace

int main(int argc, char** argv)
{
  const auto arg = [&](int i, int fallback)
  { return argc > i ? std::atoi(argv[i]) : fallback; };
  const int rounds = std::max(1, arg(1, 5));
  const Cpus cpus{arg(2, 1), arg(3, 2), arg(4, 3)};
  if (std::thread::hardware_concurrency() < 4)
  {
    // Three spinning threads and the rest of the system: on fewer cores the
    // numbers would be the scheduler's.
    std::puts("inline_engine_benchmark needs 4 cores, skipped");
    return 0;
  }

  constexpr std::array kScenarios{
      Scenario{"steady: 1 trade every 20 us", 20'000, 1, 20'000, 0},
      Scenario{"sparse: 1 trade every 500 us", 1'500, 1, 500'000, 0},
      Scenario{"burst: 32 trades every 1 ms", 16'000, 32, 1'000'000, 0},
      Scenario{"burst, hook works 5 us", 16'000, 32, 1'000'000, 5'000},
  };

  for (const Scenario& sc : kScenarios)
  {
    std::array<std::vector<RunResult>, kHosts.size()> results;
    for (int r = 0; r < rounds; ++r)
    {
      for (size_t h = 0; h < kHosts.size(); ++h)
      {
        // A different first host each round, so none always follows the same one.
        const size_t which = (h + static_cast<size_t>(r)) % kHosts.size();
        results[which].push_back(run(kHosts[which], sc, cpus));
      }
    }
    std::printf("\n%s (us; median of %d rounds, p99 with its range)\n", sc.name, rounds);
    std::printf("%-15s | %7s %7s %17s %8s | %7s %7s %17s %8s\n", "", "eng p50", "p99", "[range]",
                "p99.9", "wire50", "p99", "[range]", "p99.9");
    for (size_t h = 0; h < kHosts.size(); ++h)
    {
      const auto column = [&](auto get)
      {
        std::vector<double> v;
        for (const RunResult& r : results[h])
        {
          v.push_back(get(r));
        }
        return summarize(std::move(v));
      };
      std::printf("%-15s", kHostNames[h]);
      for (const auto span : {&RunResult::engine, &RunResult::wire})
      {
        const Summary p50 = column([&](const RunResult& r)
                                   { return (r.*span).p50; });
        const Summary p99 = column([&](const RunResult& r)
                                   { return (r.*span).p99; });
        const Summary p999 = column([&](const RunResult& r)
                                    { return (r.*span).p999; });
        std::printf(" | %7.2f %7.2f [%7.2f,%7.2f] %8.2f", p50.median, p99.median, p99.low,
                    p99.high, p999.median);
      }
      std::printf("\n");
    }
    std::fflush(stdout);
  }
  return 0;
}
#else
int main()
{
  std::puts("inline_engine_benchmark needs Linux");
  return 0;
}
#endif
