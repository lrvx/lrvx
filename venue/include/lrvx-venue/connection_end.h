/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/cancel_on_disconnect.h"
#include "lrvx-venue/session.h"
#include "lrvx-venue/session_registry.h"

#include <functional>
#include <memory>
#include <utility>

namespace lrvx::venue
{

// How every gateway connection ends, whichever way it got there: the peer
// left, the session timed out, the gateway is stopping, a handler threw.
//
// 1. The session is taken off the registry. From here on its accounts' reports
//    are kept for the next connection, those of step 2 included: written to
//    this one they would count as delivered to a client that is gone.
// 2. Its orders are cancelled. Nothing before this step waits for the socket.
// 3. What was queued for the client gets a moment to leave (the answer to a
//    Logout is in there), and the writer thread is joined.
// 4. `close` ends the transport.
class ConnectionEnd
{
 public:
  ConnectionEnd(const GatewaySession& session, const DisconnectCanceller::Handler& handler,
                std::function<void()> close)
      : cod_(session), handler_(handler), close_(std::move(close))
  {
  }

  ~ConnectionEnd()
  {
    if (writer_ != nullptr)
    {
      registry_->detach(writer_);
    }
    cod_.flush(handler_);
    if (writer_ != nullptr)
    {
      writer_->stop();
    }
    close_();
  }

  ConnectionEnd(const ConnectionEnd&) = delete;
  ConnectionEnd& operator=(const ConnectionEnd&) = delete;

  void attached(SessionRegistry& registry, std::shared_ptr<SessionWriter> writer)
  {
    registry_ = &registry;
    writer_ = std::move(writer);
  }

  // Every command, before it goes to the handler.
  void placing(const InboundCommand& cmd) { cod_.track(cmd); }

  // Every frame that may have changed cancel-on-disconnect, once it is handled.
  void configured() { cod_.releaseIfOff(handler_); }

 private:
  DisconnectCanceller cod_;
  const DisconnectCanceller::Handler& handler_;
  std::function<void()> close_;
  SessionRegistry* registry_{nullptr};
  std::shared_ptr<SessionWriter> writer_;
};

}  // namespace lrvx::venue
