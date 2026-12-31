/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * A shard's files as a test sees them: a directory of its own, whose whole
 * contents can be read, compared and put back, the engine state a list of
 * journaled commands leads to, and a shard small enough to be started
 * thousands of times. For the tests that break those files.
 */
#pragma once

#include "lrvx-venue/journal.h"
#include "lrvx-venue/matching_book.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/sequenced_shard.h"
#include "tmp_path.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace lrvx::venue::test
{

using TimedCommands = std::vector<std::pair<int64_t, InboundCommand>>;
using FileSet = std::map<std::string, std::string>;  // file name -> contents

constexpr SymbolId kJournalSymbol = 1;

inline venue::SymbolConfig journalConfig()
{
  venue::SymbolConfig c;
  c.id = kJournalSymbol;
  c.tickSize = Price::fromDouble(0.01);
  c.minPrice = Price::fromDouble(50.0);
  c.maxPrice = Price::fromDouble(150.0);
  return c;
}

// Odd ids buy below 100 and even ids sell above it, so nothing ever trades and
// every accepted order can be found in the book afterwards.
inline NewOrder restingOrder(OrderId id)
{
  NewOrder o;
  o.id = id;
  o.symbol = kJournalSymbol;
  o.side = id % 2 == 1 ? Side::BUY : Side::SELL;
  o.type = OrderType::LIMIT;
  const double off = 1.0 + 0.01 * static_cast<double>(id % 500);
  o.price = Price::fromDouble(id % 2 == 1 ? 100.0 - off : 100.0 + off);
  o.quantity = Quantity::fromDouble(1.0);
  o.accountId = 1;
  return o;
}

inline InboundCommand order(OrderId id) { return InboundCommand{restingOrder(id)}; }

inline InboundCommand timeTick() { return InboundCommand{TimeTick{kJournalSymbol}}; }

// Three rungs of the eight a ladder can have: the one command whose record is
// shorter than its type.
inline InboundCommand ladder(OrderId idBase)
{
  QuoteLadder l;
  l.accountId = 2;
  l.bidIdBase = idBase;
  l.askIdBase = idBase + 100;
  l.symbol = kJournalSymbol;
  l.levels = 3;
  for (int i = 0; i < 3; ++i)
  {
    l.level[i].bidPrice = Price::fromDouble(80.0 - i);
    l.level[i].bidQty = Quantity::fromDouble(1.0 + i);
    l.level[i].askPrice = Price::fromDouble(120.0 + i);
    l.level[i].askQty = Quantity::fromDouble(1.0 + i);
  }
  return InboundCommand{l};
}

inline size_t recordSize(const InboundCommand& c)
{
  const size_t body = std::visit([](const auto& v)
                                 { return journaledBodySize(v); }, c);
  return Journal::kHeaderSize + body + sizeof(uint32_t);
}

// Where record `n` begins; with n == commands.size(), where the file ends.
inline uint64_t offsetOf(const TimedCommands& commands, size_t n)
{
  uint64_t off = 0;
  for (size_t i = 0; i < n; ++i)
  {
    off += recordSize(commands[i].second);
  }
  return off;
}

// The state an engine reaches on exactly these commands, applied without a
// shard or a file. Every command moves it, a TimeTick included, because the
// hash folds the engine's time.
inline uint64_t stateAfter(const TimedCommands& commands)
{
  MatchingEngine<MatchingBook> eng(journalConfig(), [](const OutboundEvent&) {});
  for (const auto& [ts, cmd] : commands)
  {
    eng.submit(cmd, ts);
  }
  return eng.stateHash();
}

inline TimedCommands joined(TimedCommands a, const TimedCommands& b)
{
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

inline TimedCommands firstOf(const TimedCommands& all, size_t n)
{
  return TimedCommands(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(n));
}

// One test's directory, empty at the start and gone at the end. It also keeps
// the time: the clock goes on across restarts, as a venue's does.
class JournalDir
{
 public:
  explicit JournalDir(const std::string& stem) : dir_(tmpPath("venue_" + stem))
  {
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }
  ~JournalDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }
  JournalDir(const JournalDir&) = delete;
  JournalDir& operator=(const JournalDir&) = delete;

  std::string path(const std::string& name) const { return (dir_ / name).string(); }
  std::string base() const { return path("shard"); }

  static std::string snapshotName(int64_t ts) { return "shard.snapshot." + std::to_string(ts); }
  static std::string segmentName(int64_t ts) { return "shard.journal." + std::to_string(ts); }

  std::string read(const std::string& name) const
  {
    std::ifstream in(path(name), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }

  void write(const std::string& name, const std::string& bytes) const
  {
    std::ofstream out(path(name), std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  }

  FileSet files() const
  {
    FileSet all;
    for (const auto& e : std::filesystem::directory_iterator(dir_))
    {
      const std::string name = e.path().filename().string();
      all[name] = e.is_regular_file() ? read(name) : "(not a file)";
    }
    return all;
  }

  // Makes these files the whole contents of the directory.
  void put(const FileSet& all) const
  {
    for (const auto& [name, bytes] : files())
    {
      if (all.count(name) == 0)
      {
        std::filesystem::remove_all(path(name));
      }
    }
    for (const auto& [name, bytes] : all)
    {
      write(name, bytes);
    }
  }

  TimedCommands commandsIn(const std::string& name) const { return Journal::loadTimed(path(name)); }

  static constexpr int64_t kTick = 1000;
  std::function<int64_t()> clock() const
  {
    return [t = now_]()
    { return t->fetch_add(kTick) + kTick; };
  }
  // The timestamp the next accepted command gets, and so the name of the
  // segment a checkpoint on it opens.
  int64_t nextTs() const { return now_->load() + kTick; }

 private:
  std::filesystem::path dir_;
  std::shared_ptr<std::atomic<int64_t>> now_{std::make_shared<std::atomic<int64_t>>(1'000'000)};
};

inline const char* nameOf(Journal::Sync s)
{
  return s == Journal::Sync::Off ? "Off" : s == Journal::Sync::Full ? "Full"
                                                                    : "Group";
}

// For INSTANTIATE_TEST_SUITE_P over the modes.
inline auto everySync()
{
  return ::testing::Values(Journal::Sync::Off, Journal::Sync::Group, Journal::Sync::Full);
}
inline std::string syncName(const ::testing::TestParamInfo<Journal::Sync>& info)
{
  return nameOf(info.param);
}

// The bytes of one record.
inline std::string recordBytes(const JournalDir& dir, const InboundCommand& cmd, int64_t ts)
{
  const std::string name = "one-record";
  {
    Journal j(dir.path(name), Journal::Sync::Off, Journal::OpenMode::Truncate);
    j.append(cmd, ts);
  }
  std::string bytes = dir.read(name);
  std::filesystem::remove(dir.path(name));
  return bytes;
}

struct Reports : IEngineEventListener
{
  uint64_t events{0};
  std::set<OrderId> accepted;
  void onEngineEvent(const EngineEventMsg& e) override
  {
    ++events;
    if (const auto* a = std::get_if<OrderAccepted>(&e.event))
    {
      accepted.insert(a->id);
    }
  }
};

// Every generation stays on disk, so a test can choose what is missing.
inline CheckpointConfig keepEverything()
{
  CheckpointConfig c;
  c.retainGenerations = 100;
  return c;
}

// A shard on the files of a JournalDir, stepped by the test unless it is asked
// to run its own threads. The rings are cut down from 65536 slots: a sweep
// makes thousands of these.
template <class Book = MatchingBook>
class ShardOn
{
 public:
  using Shard = SequencedShard<Book, 1u << 8, 1u << 8>;

  explicit ShardOn(const JournalDir& dir, Journal::Sync sync = Journal::Sync::Off,
                   bool ownThreads = false, CheckpointConfig checkpoints = keepEverything(),
                   Book book = Book{}, const SymbolConfig& config = journalConfig())
      : shard_(std::make_unique<Shard>(config, dir.base(), std::move(book), sync, dir.clock(), 0,
                                       checkpoints))
  {
    shard_->setOwnThreads(ownThreads);
    shard_->subscribeOutbound(&reports);
  }

  Shard* operator->() { return shard_.get(); }

  // Submits one command and waits until it is through. False when the shard
  // did not take it.
  bool send(const InboundCommand& cmd)
  {
    const bool taken = shard_->submit(cmd) != Shard::kSubmitRejected;
    shard_->flush();
    return taken;
  }

  uint64_t state() { return shard_->engine().stateHash(); }
  bool rests(OrderId id) { return shard_->engine().book().find(id) != nullptr; }

  Reports reports;  // before the shard, which holds a pointer to it

 private:
  std::unique_ptr<Shard> shard_;
};

// What the tests do inside the book: `onCancel` runs when an order leaves it,
// `onWalk` whenever its orders are gone through, which is how a snapshot reads
// it. Shared, because the shard copies the book.
struct Hooks
{
  std::function<void()> onCancel;
  std::function<void()> onWalk;
  std::optional<OrderId> refuses;  // adding this order throws
};

class HookedBook : public MatchingBook
{
 public:
  HookedBook() : hooks_(std::make_shared<Hooks>()) {}
  explicit HookedBook(std::shared_ptr<Hooks> hooks) : hooks_(std::move(hooks)) {}

  [[nodiscard]] BookAddResult addResting(Side side, const RestingOrder& o)
  {
    if (hooks_->refuses == o.id)
    {
      throw std::runtime_error("the book refused the order");
    }
    return MatchingBook::addResting(side, o);
  }

  std::optional<RestingOrder> cancel(OrderId id)
  {
    if (hooks_->onCancel)
    {
      hooks_->onCancel();
    }
    return MatchingBook::cancel(id);
  }

  template <class Fn>
  void forEachOrder(Fn&& fn) const
  {
    if (hooks_->onWalk)
    {
      hooks_->onWalk();
    }
    MatchingBook::forEachOrder(std::forward<Fn>(fn));
  }

 private:
  std::shared_ptr<Hooks> hooks_;
};

// Every order that was reported accepted is in the book.
template <class ShardA, class ShardB>
void expectHasAllReportedBy(ShardA& restarted, const ShardB& before)
{
  for (const OrderId id : before.reports.accepted)
  {
    EXPECT_TRUE(restarted.rests(id)) << "order " << id << " was reported and is gone";
  }
}

// Two starts after a failure. The first has everything `before` reported and
// takes new orders, the second has those too.
template <class ShardT>
void expectRestartsSoundly(const JournalDir& dir, Journal::Sync sync, const std::string& live,
                           const ShardT& before, std::optional<OrderId> refused = std::nullopt)
{
  uint64_t state = 0;
  {
    ShardOn<> first(dir, sync);
    first->start();
    ASSERT_NO_FATAL_FAILURE(expectHasAllReportedBy(first, before));
    if (refused)
    {
      ASSERT_FALSE(first.rests(*refused)) << "a command that was refused is in the history";
    }
    ASSERT_TRUE(first.send(order(301)));
    ASSERT_TRUE(first.send(order(302)));
    ASSERT_EQ(first.reports.accepted, (std::set<OrderId>{301, 302}));
    state = first.state();
    first->stop();
    ASSERT_FALSE(first->failed());
  }
  ASSERT_EQ(Journal::loadReported(dir.path(live)).tail, Journal::Tail::Intact);
  ShardOn<> second(dir, sync);
  second->start();
  ASSERT_EQ(second.state(), state) << "the second start lost something";
  ASSERT_TRUE(second.rests(301) && second.rests(302));
  ASSERT_NO_FATAL_FAILURE(expectHasAllReportedBy(second, before));
}

inline std::string zeroes(size_t n) { return std::string(n, '\0'); }

inline std::string flipped(std::string bytes, size_t at)
{
  bytes[at] = static_cast<char>(bytes[at] ^ 0x5A);
  return bytes;
}

// The record with a checksum that covers whatever was done to it.
inline std::string resigned(std::string record)
{
  const size_t covered = record.size() - sizeof(uint32_t);
  const uint32_t crc =
      util::Crc32::compute(reinterpret_cast<const uint8_t*>(record.data()), covered);
  record.replace(covered, sizeof(crc), reinterpret_cast<const char*>(&crc), sizeof(crc));
  return record;
}

// Two records that verify and have a length their command cannot have: a body
// with one byte more, and a ladder of three rungs that says it has four.
inline std::string oneByteLonger(std::string record)
{
  uint32_t len = 0;
  std::memcpy(&len, record.data() + 10, sizeof(len));
  ++len;
  record.replace(10, sizeof(len), reinterpret_cast<const char*>(&len), sizeof(len));
  record.insert(record.size() - sizeof(uint32_t), 1, '\0');
  return resigned(std::move(record));
}
inline std::string miscountedLadder(const JournalDir& dir, OrderId idBase, int64_t ts)
{
  std::string record = recordBytes(dir, ladder(idBase), ts);
  record[Journal::kHeaderSize + offsetof(QuoteLadder, levels)] = 4;
  return resigned(std::move(record));
}

// Whether some one line of `text` has all of `words` and, once the paths are
// taken out of it, all of `numbers` as whole numbers.
inline bool aLineHas(const std::string& text, const std::vector<std::string>& words,
                     std::initializer_list<uint64_t> numbers = {},
                     const std::vector<std::string>& paths = {})
{
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line))
  {
    bool all = true;
    for (const std::string& w : words)
    {
      all = all && line.find(w) != std::string::npos;
    }
    for (const std::string& p : paths)
    {
      for (size_t at = line.find(p); at != std::string::npos; at = line.find(p))
      {
        line.replace(at, p.size(), " ");
      }
    }
    std::set<std::string> found;
    std::string digits;
    for (const char ch : line + " ")
    {
      if (std::isdigit(static_cast<unsigned char>(ch)) != 0)
      {
        digits += ch;
      }
      else if (!digits.empty())
      {
        found.insert(digits);
        digits.clear();
      }
    }
    for (const uint64_t n : numbers)
    {
      all = all && found.count(std::to_string(n)) != 0;
    }
    if (all)
    {
      return true;
    }
  }
  return false;
}

// start() with stderr captured and an exception turned into a failure.
template <class Shard>
bool startsWith(Shard& shard, std::string& err)
{
  ::testing::internal::CaptureStderr();
  std::string thrown;
  try
  {
    shard->start();
  }
  catch (const std::exception& e)
  {
    thrown = e.what();
  }
  err = ::testing::internal::GetCapturedStderr();
  EXPECT_EQ(thrown, "") << "start() threw";
  EXPECT_EQ(shard->ready(), thrown.empty());
  return thrown.empty();
}

// Starts the shard, takes two new orders and stops; then starts it again. The
// new orders have to follow `history` in `live`, and the second start has to
// arrive at the same state without a word about damage. `kept` is how many
// records of the history are in `live` itself.
inline void expectGoesOnFrom(const JournalDir& dir, Journal::Sync sync, const TimedCommands& history,
                             const std::string& live, size_t kept, std::string& err,
                             bool allowDamaged = false)
{
  uint64_t after = 0;
  {
    ShardOn<> shard(dir, sync);
    if (allowDamaged)
    {
      shard->allowDamagedHistory(true);
    }
    const std::string before = dir.read(live);
    ASSERT_TRUE(startsWith(shard, err));
    ASSERT_EQ(dir.read(live), before.substr(0, offsetOf(dir.commandsIn(live), kept)))
        << "the file still holds bytes that are no record when commands are let in";
    ASSERT_EQ(shard.state(), stateAfter(history)) << "not the state of the records kept";
    ASSERT_TRUE(shard.send(order(301)));
    ASSERT_TRUE(shard.send(order(302)));
    ASSERT_EQ(shard.reports.accepted, (std::set<OrderId>{301, 302}));
    after = shard.state();
    shard->stop();
    ASSERT_FALSE(shard->failed());
  }

  const Journal::LoadReport onDisk = Journal::loadReported(dir.path(live));
  ASSERT_EQ(onDisk.tail, Journal::Tail::Intact);
  ASSERT_EQ(onDisk.records.size(), kept + 2) << "records accepted after the start cannot be read";
  const TimedCommands added(onDisk.records.end() - 2, onDisk.records.end());
  ASSERT_EQ(after, stateAfter(joined(history, added)));

  ShardOn<> again(dir, sync);
  std::string secondErr;
  ASSERT_TRUE(startsWith(again, secondErr));
  ASSERT_EQ(again.state(), after) << "the second start lost something";
  ASSERT_TRUE(again.rests(301) && again.rests(302));
  ASSERT_FALSE(aLineHas(secondErr, {"WARN", live})) << "the damage is still there: " << secondErr;
}

}  // namespace lrvx::venue::test
