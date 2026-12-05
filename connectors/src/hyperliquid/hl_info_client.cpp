/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_info_client.h"

#include "lrvx-connectors/hyperliquid/hl_blocking_call.h"

namespace lrvx::hl
{

InfoClient::InfoClient(std::shared_ptr<ITransport> transport, std::string_view apiUrl)
    : _transport(std::move(transport)), _url(std::string{apiUrl} + "/info")
{
}

void InfoClient::sendRaw(std::string body, Callback<std::string> cb)
{
  if (!_transport)
  {
    cb(Result<std::string>{{}, "no transport"});
    return;
  }
  // One callback object shared by both outcomes: the transport takes two
  // move-only handlers and calls exactly one of them.
  auto shared = std::make_shared<Callback<std::string>>(std::move(cb));
  _transport->post(
      _url, body, {{"Content-Type", "application/json"}},
      [shared](std::string_view response)
      {
        (*shared)(Result<std::string>{std::string{response}, {}});
      },
      [shared](std::string_view error)
      {
        (*shared)(Result<std::string>{
            {}, error.empty() ? std::string{"request failed"} : std::string{error}});
      });
}

Result<std::string> InfoClient::callRaw(std::string body, std::chrono::milliseconds timeout)
{
  return blockingCall<std::string>(
      [&](Callback<std::string> cb)
      {
        sendRaw(std::move(body), std::move(cb));
      },
      timeout);
}

}  // namespace lrvx::hl
