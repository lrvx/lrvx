/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * "What happened to account N between t1 and t2."
 *
 * The journal already replays end to end, and the recovery path proves it. The
 * question an operator actually arrives with is narrower and has a deadline: a
 * counterparty disputes a fill, and the answer has to be the venue's own
 * history rather than a reconstruction from reports the counterparty also
 * holds.
 *
 * This replays a snapshot plus its segments into a fresh engine and hands back
 * the events inside a window, with the sequencer timestamps they were produced
 * under. Three properties make the answer usable as evidence:
 *
 *  - the digest covers EVERY event replayed, not only the ones in the window.
 *    It is the same fold the engine's own determinism tests use, so it can be
 *    compared against a live run's digest: equal digests mean this replay took
 *    the same path the venue did, which is what makes the windowed extract
 *    worth anything. A digest over the window alone would agree with a run
 *    that diverged before the window opened and converged again inside it.
 *
 *  - the engine is wired as the venue's was. A ledger, a fee schedule, market
 *    maker protection and a credit check decide what happens to an order, and
 *    the journal holds none of them: the caller installs them (WindowSetup). A
 *    history that moves money is refused without it -- with no ledger an order
 *    the venue turned down for lack of funds would fill here.
 *
 *  - a foreign format version throws, by name, from the load underneath, and
 *    so does a missing file or one damaged in the middle. Not caught here: an
 *    operator investigating a dispute must not be handed a short history that
 *    looks complete. That is the same refusal recovery makes, for the same
 *    reason.
 *
 * Replay is engine-side: no sockets, no gateway, nothing from the perimeter.
 */
#pragma once

#include "lrvx-venue/event_accounts.h"
#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/messages.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace lrvx::venue
{

struct WindowEvent
{
  int64_t ts{0};  // sequencer time the event was produced under
  OutboundEvent event;
};

struct WindowResult
{
  std::vector<WindowEvent> events;  // inside the window, after the account filter
  // Over every event the replay produced, in order -- comparable with a live
  // run's digest. See the header comment for why it is not the window's own.
  uint64_t streamDigest{0};
  uint64_t recordsReplayed{0};
  uint64_t eventsTotal{0};     // before the window and account filters
  uint64_t eventsInWindow{0};  // after the window, before the account filter
  // Where the last segment ends in a record that is not all there, which is how
  // it reads after a crash or while its writer is in the middle of one. Empty
  // when every record of every file was replayed.
  std::string tornTail;
};

struct WindowQuery
{
  int64_t fromNs{0};
  int64_t toNs{0};
  // 0 = every account. Otherwise an event is kept when it concerns the account
  // (see concerns()).
  uint64_t account{0};
};

// The wiring of the venue that wrote the history: what it did to its engine
// before start() -- setLedger, setFeeSchedule, setMmp, setCreditCheck. Money
// that the venue put into its ledger directly, and not with a Deposit, has to be
// put there again. A Ledger bound here belongs to the caller and must outlive
// the call.
template <class Book = MatchingBook>
using WindowSetup = std::function<void(MatchingEngine<Book>&)>;

// The history moves money and no WindowSetup was given.
struct WindowWiringError : std::runtime_error
{
  using std::runtime_error::runtime_error;
};

// The account an event belongs to, or 0 when it belongs to nobody in
// particular or to two sides at once.
inline uint64_t accountOf(const OutboundEvent& e) noexcept
{
  uint64_t accounts[2] = {0, 0};
  int n = 0;
  accountsOf(e, accounts, n);
  static_assert(std::variant_size_v<OutboundEvent> == 17,
                "a new event: accountsOf() has to say whose it is before this can");
  return n == 1 ? accounts[0] : 0;
}

// Whether an event goes into the extract of `account`: the events the venue
// delivers to it, except the public trade print. Each side of a trade has its
// own OrderExecuted, and the print attributed to one of them would read as a
// second fill in a dispute.
inline bool concerns(const OutboundEvent& e, uint64_t account) noexcept
{
  if (std::holds_alternative<Trade>(e))
  {
    return false;
  }
  uint64_t accounts[2] = {0, 0};
  int n = 0;
  accountsOf(e, accounts, n);
  return (n > 0 && accounts[0] == account) || (n > 1 && accounts[1] == account);
}

// Whether this record moves money on an engine with a ledger. Without one the
// command is refused, the restored amount is left out, and a funding payment
// only publishes its rate.
inline bool movesMoney(const InboundCommand& c) noexcept
{
  static_assert(std::variant_size_v<InboundCommand> == 38,
                "a new command: if it moves the money of a ledger, name it here");
  if (const auto* p = std::get_if<RestorePosition>(&c))
  {
    return p->marginRaw != 0;
  }
  return std::holds_alternative<Deposit>(c) || std::holds_alternative<Withdraw>(c) ||
         std::holds_alternative<RestoreBalance>(c) ||
         std::holds_alternative<RestoreReservation>(c) ||
         std::holds_alternative<ForceClosePosition>(c) ||
         std::holds_alternative<ApplyFunding>(c);
}

// Replay `snapshot` (may be empty) then `segments`, in the order given, and
// collect what falls inside the query. `setup` runs once, on the fresh engine,
// before the first record.
//
// Throws JournalFormatError from the load underneath when any file carries a
// format version this build does not read, and JournalDamageError when the
// history has a hole. Only the last segment may end in a torn record: that is
// how a live file reads while its writer is in the middle of one. Throws
// WindowWiringError when the history moves money and there is no `setup`; one
// that binds no ledger says the venue ran without one, and is obeyed.
template <class Book = MatchingBook>
WindowResult replayWindow(const SymbolConfig& cfg, const std::string& snapshot,
                          const std::vector<std::string>& segments, const WindowQuery& q,
                          const std::type_identity_t<WindowSetup<Book>>& setup = {})
{
  WindowResult out;
  int64_t eventTs = 0;  // the timestamp of the command being applied

  MatchingEngine<Book> eng(cfg, [&](const OutboundEvent& e)
                           {
                             ++out.eventsTotal;
                             out.streamDigest = hashEvent(out.streamDigest, e);
                             if (eventTs < q.fromNs || eventTs > q.toNs)
                             {
                               return;
                             }
                             ++out.eventsInWindow;
                             if (q.account != 0 && !concerns(e, q.account))
                             {
                               return;
                             }
                             out.events.push_back(WindowEvent{eventTs, e}); }, Book{}, cfg.matchPolicy);
  if (setup)
  {
    setup(eng);
  }
  const auto checkWiring = [&](const InboundCommand& cmd, const std::string& file)
  {
    if (!setup && movesMoney(cmd))
    {
      throw WindowWiringError("the history in '" + file +
                              "' moves money, and a replay without the venue's wiring would answer " +
                              "orders differently: give the setup that binds its ledger and fees, " +
                              "or one that binds none if it ran without a ledger");
    }
  };

  if (!snapshot.empty())
  {
    if (!std::filesystem::exists(snapshot))
    {
      throw std::runtime_error("snapshot '" + snapshot + "' does not exist");
    }
    const Journal::LoadReport file = Journal::loadReported(snapshot);
    if (file.records.empty() || !std::holds_alternative<SnapshotEnd>(file.records.back().second))
    {
      throw JournalDamageError("snapshot '" + snapshot + "' ends without its last record, so what " +
                               "it holds is not a whole state");
    }
    for (const auto& [ts, cmd] : file.records)
    {
      eventTs = ts;
      checkWiring(cmd, snapshot);
      eng.applySnapshotRecord(cmd, ts);
      ++out.recordsReplayed;
    }
  }
  for (const std::string& seg : segments)
  {
    if (!std::filesystem::exists(seg))
    {
      throw std::runtime_error("journal segment '" + seg + "' does not exist");
    }
    const Journal::LoadReport file = Journal::loadReported(seg);
    if (file.tail != Journal::Tail::Intact)
    {
      const std::string where = Journal::stopMessage(seg, file);
      if (file.tail == Journal::Tail::Corrupt || &seg != &segments.back())
      {
        throw JournalDamageError(where);
      }
      out.tornTail = where;
    }
    for (const auto& [ts, cmd] : file.records)
    {
      eventTs = ts;
      checkWiring(cmd, seg);
      eng.submit(cmd, ts);
      ++out.recordsReplayed;
    }
  }
  return out;
}

}  // namespace lrvx::venue
