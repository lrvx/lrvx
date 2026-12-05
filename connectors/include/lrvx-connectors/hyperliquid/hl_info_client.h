/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <lrvx/net/abstract_transport.h>

#include <chrono>
#include <concepts>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace lrvx::hl
{

inline constexpr std::string_view kMainnetApiUrl = "https://api.hyperliquid.xyz";
inline constexpr std::string_view kTestnetApiUrl = "https://api.hyperliquid-testnet.xyz";
inline constexpr std::string_view kMainnetWsUrl = "wss://api.hyperliquid.xyz/ws";
inline constexpr std::string_view kTestnetWsUrl = "wss://api.hyperliquid-testnet.xyz/ws";

// A request to the info endpoint: its parameters, the type its answer decodes
// into, its wire type, its rate-limit weight and its request body. The
// requests live in hl_info_requests_*.h, namespace hl::info.
//
//   struct ClearinghouseState
//   {
//     std::string user;
//     std::string dex;                 // "" is the first perp dex
//     using Response = hl::ClearinghouseState;
//     static constexpr std::string_view type = "clearinghouseState";
//     static constexpr int weight = 2;
//     std::string body() const;        // {"type":"clearinghouseState",...}
//   };
//
// weight is the base weight in the venue's per-IP budget; requests that cost
// more per item returned say so in their own comment.
template <typename R>
concept InfoRequest = requires(const R& r) {
  typename R::Response;
  { R::type } -> std::convertible_to<std::string_view>;
  { R::weight } -> std::convertible_to<int>;
  { r.body() } -> std::convertible_to<std::string>;
};

// Client of POST <apiUrl>/info over any ITransport (HTTPS, the websocket post
// channel, or a fake). send() returns at once and delivers the answer on the
// transport's thread; call() blocks until it arrives.
//
// A failed request is a Result with the error set: the transport's error (for
// HTTP, including a non-2xx status and its body), or the path of the field
// that did not decode.
class InfoClient
{
 public:
  template <typename T>
  using Callback = std::function<void(Result<T>)>;

  static constexpr std::chrono::milliseconds kDefaultTimeout{10000};

  // apiUrl is the base without the path, e.g. kMainnetApiUrl.
  InfoClient(std::shared_ptr<ITransport> transport, std::string_view apiUrl);

  const std::string& url() const noexcept { return _url; }

  // Posts body as is and hands back the response text.
  void sendRaw(std::string body, Callback<std::string> cb);

  // Blocks up to timeout. Must not be called from the transport's callback
  // thread: the answer could never arrive.
  Result<std::string> callRaw(std::string body,
                              std::chrono::milliseconds timeout = kDefaultTimeout);

  template <InfoRequest R>
  void send(const R& request, Callback<typename R::Response> cb)
  {
    sendRaw(request.body(),
            [cb = std::move(cb)](Result<std::string> raw)
            {
              if (!raw)
              {
                cb(Result<typename R::Response>{{}, std::move(raw.error)});
                return;
              }
              cb(parse<typename R::Response>(raw.value));
            });
  }

  template <InfoRequest R>
  Result<typename R::Response> call(const R& request,
                                    std::chrono::milliseconds timeout = kDefaultTimeout)
  {
    Result<std::string> raw = callRaw(request.body(), timeout);
    if (!raw)
    {
      return Result<typename R::Response>{{}, std::move(raw.error)};
    }
    return parse<typename R::Response>(raw.value);
  }

 private:
  std::shared_ptr<ITransport> _transport;
  std::string _url;
};

}  // namespace lrvx::hl
