/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/messages.h"
#include "lrvx-venue/session.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <set>
#include <variant>

namespace lrvx::venue
{

// Pulls what a session still has at the venue when its connection ends.
//
// Which orders are left is the engine's to say: they carry the number of the
// session that placed them, through every fill, replace and hold, and one
// MassCancel naming that session ends them all. A client that turns
// cancel-on-disconnect off keeps what it has sent: a ReleaseSession takes the
// number off those orders at once. So the end of the connection, a restart and
// a crash all cancel the same orders, the ones that carry a number. What is
// kept here is only the instruments where the session has such orders, since an
// engine serves one of them.
//
// Belongs to the connection's reader thread.
class DisconnectCanceller
{
 public:
  using Responder = std::function<void(const uint8_t*, size_t)>;
  // Third argument: steady-clock receipt time of the frame that carried the
  // command, 0 when there is no frame (the mass cancels from flush). The
  // stamp exists so a shard can decompose latency; a handler that does not
  // care simply ignores it.
  using Handler = std::function<void(const InboundCommand&, const Responder&, int64_t)>;

  explicit DisconnectCanceller(const GatewaySession& session) noexcept : session_(session) {}

  // To be called before the command is handed over: a handler that throws may
  // have placed the order first.
  void track(const InboundCommand& cmd)
  {
    std::visit(
        [this](const auto& c)
        {
          if constexpr (requires { c.symbol; c.session; })
          {
            if (c.session == session_.sessionId())
            {
              symbols_.insert(c.symbol);
            }
          }
        },
        cmd);
  }

  // To be called once the client may have changed the setting.
  void releaseIfOff(const Handler& handler) noexcept
  {
    if (!session_.cancelOnDisconnect())
    {
      settle(handler);
    }
  }

  // The connection is over.
  void flush(const Handler& handler) noexcept { settle(handler); }

 private:
  // One command per instrument: the session's orders go, or with the setting
  // off they are no longer its own. A handler that throws for one of them is
  // reported and does not keep the others from being sent, and that instrument
  // is tried again the next time.
  void settle(const Handler& handler) noexcept
  {
    for (auto it = symbols_.begin(); it != symbols_.end();)
    {
      const SymbolId symbol = *it;
      try
      {
        handler(session_.cancelOnDisconnect() ? InboundCommand{MassCancel{session_.account(), symbol, session_.sessionId()}} : InboundCommand{ReleaseSession{symbol, session_.sessionId()}}, [](const uint8_t*, size_t) {}, 0);
        it = symbols_.erase(it);
        continue;
      }
      catch (const std::exception& e)
      {
        reportFailure(symbol, e.what());
      }
      catch (...)
      {
        reportFailure(symbol, "unknown exception");
      }
      ++it;
    }
  }

  void reportFailure(SymbolId symbol, const char* what) const noexcept
  {
    std::fprintf(stderr, "lrvx-venue: ERROR the orders of session %s on symbol %u could not be %s: %s\n",
                 session_.name().c_str(), static_cast<unsigned>(symbol),
                 session_.cancelOnDisconnect() ? "cancelled at its end" : "released from it", what);
  }

  const GatewaySession& session_;
  std::set<SymbolId> symbols_;
};

}  // namespace lrvx::venue
