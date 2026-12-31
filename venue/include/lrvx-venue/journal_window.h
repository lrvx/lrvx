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
 * under. Two properties make the answer usable as evidence:
 *
 *  - the digest covers EVERY event replayed, not only the ones in the window.
 *    It is the same fold the engine's own determinism tests use, so it can be
 *    compared against a live run's digest: equal digests mean this replay took
 *    the same path the venue did, which is what makes the windowed extract
 *    worth anything. A digest over the window alone would agree with a run
 *    that diverged before the window opened and converged again inside it.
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

#include "lrvx-venue/event_hash.h"
#include "lrvx-venue/journal.h"
#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/messages.h"

#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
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
  // 0 = every account. An event that names no account (market data, trades
  // between two other parties) is never attributed to a filtered account.
  uint64_t account{0};
};

// The account an event belongs to, or 0 when it belongs to nobody in
// particular. Only the order-lifecycle reports carry one; a public trade
// print does not, and attributing it to one of its two sides would be a
// guess that reads as fact in a dispute.
inline uint64_t accountOf(const OutboundEvent& e) noexcept
{
  if (const auto* x = std::get_if<OrderAccepted>(&e))
  {
    return x->account;
  }
  if (const auto* x = std::get_if<OrderRejected>(&e))
  {
    return x->account;
  }
  if (const auto* x = std::get_if<OrderExecuted>(&e))
  {
    return x->account;
  }
  if (const auto* x = std::get_if<OrderCanceled>(&e))
  {
    return x->account;
  }
  if (const auto* x = std::get_if<OrderModified>(&e))
  {
    return x->account;
  }
  return 0;
}

// Replay `snapshot` (may be empty) then `segments`, in the order given, and
// collect what falls inside the query.
//
// Throws JournalFormatError from the load underneath when any file carries a
// format version this build does not read, and JournalDamageError when the
// history has a hole. Only the last segment may end in a torn record: that is
// how a live file reads while its writer is in the middle of one.
template <class Book = MatchingBook>
WindowResult replayWindow(const SymbolConfig& cfg, const std::string& snapshot,
                          const std::vector<std::string>& segments, const WindowQuery& q)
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
                             if (q.account != 0 && accountOf(e) != q.account)
                             {
                               return;
                             }
                             out.events.push_back(WindowEvent{eventTs, e}); }, Book{}, cfg.matchPolicy);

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
      eng.submit(cmd, ts);
      ++out.recordsReplayed;
    }
  }
  return out;
}

}  // namespace lrvx::venue
