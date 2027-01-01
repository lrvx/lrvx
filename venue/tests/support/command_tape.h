/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What the gateways hand to the venue, in order, a line for each command:
 *
 *   A: order 1 on 3      -: order 2 on 3      A: quotes on 3
 *   cancel 1 on 3        replace 1 on 3       all of account 7 on 3
 *   end of A on 3        end of every connection on 3
 *   A lets go on 3
 *
 * A letter is a connection. They are given out as the connections turn up on
 * the tape; a dash is none.
 */
#pragma once

#include "journal_files.h"
#include "lrvx-venue/messages.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <variant>
#include <vector>

namespace lrvx::venue::test
{

using Lines = std::vector<std::string>;

class CommandTape
{
 public:
  using Clock = std::chrono::steady_clock;

  void add(const InboundCommand& cmd)
  {
    std::lock_guard<std::mutex> lk(m_);
    lines_.push_back(lineOf(cmd));
    at_.push_back(Clock::now());
  }

  Lines lines() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return lines_;
  }
  size_t size() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return lines_.size();
  }
  bool has(const std::string& line) const
  {
    std::lock_guard<std::mutex> lk(m_);
    return std::find(lines_.begin(), lines_.end(), line) != lines_.end();
  }
  Clock::time_point lastAt() const
  {
    std::lock_guard<std::mutex> lk(m_);
    return at_.empty() ? Clock::time_point{} : at_.back();
  }

 private:
  std::string lineOf(const InboundCommand& cmd)
  {
    const auto on = [](SymbolId symbol)
    { return " on " + std::to_string(symbol); };
    if (const auto* o = std::get_if<NewOrder>(&cmd))
    {
      return name(o->session) + ": order " + std::to_string(o->id) + on(o->symbol);
    }
    if (const auto* q = std::get_if<Quote>(&cmd))
    {
      return name(q->session) + ": quotes" + on(q->symbol);
    }
    if (const auto* l = std::get_if<QuoteLadder>(&cmd))
    {
      return name(l->session) + ": quotes" + on(l->symbol);
    }
    if (const auto* c = std::get_if<CancelOrder>(&cmd))
    {
      return "cancel " + std::to_string(c->id) + on(c->symbol);
    }
    if (const auto* m = std::get_if<ModifyOrder>(&cmd))
    {
      return "replace " + std::to_string(m->id) + on(m->symbol);
    }
    if (const auto* m = std::get_if<MassCancel>(&cmd))
    {
      return (m->session == 0 ? "all of account " + std::to_string(m->accountId)
                              : "end of " + name(m->session)) +
             on(m->symbol);
    }
    if (const auto* r = std::get_if<ReleaseSession>(&cmd))
    {
      return name(r->session) + " lets go" + on(r->symbol);
    }
    return "command " + std::to_string(cmd.index());
  }

  std::string name(uint32_t session)
  {
    if (session == 0)
    {
      return "-";
    }
    if (session == kEverySession)
    {
      return "every connection";
    }
    const auto [it, isNew] = names_.try_emplace(session, static_cast<char>('A' + names_.size()));
    return std::string(1, it->second);
  }

  mutable std::mutex m_;
  Lines lines_;
  std::vector<Clock::time_point> at_;
  std::map<uint32_t, char> names_;
};

// Everything the journal holds, oldest first.
inline Lines journaled(const JournalDir& dir)
{
  CommandTape tape;
  for (const auto& [name, bytes] : dir.files())
  {
    if (name == "shard" || name.rfind("shard.journal.", 0) == 0)
    {
      for (const auto& [ts, cmd] : dir.commandsIn(name))
      {
        tape.add(cmd);
      }
    }
  }
  return tape.lines();
}

}  // namespace lrvx::venue::test
