/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <lrvx/net/abstract_transport.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace lrvx
{

// What became of a request that acts on an order.
enum class RequestOutcome : uint8_t
{
  Accepted,
  Refused,  // the venue said no, or the request never left
  Unknown,  // the answer was lost, or says the venue itself does not know
};

struct VenueAck
{
  RequestOutcome outcome{RequestOutcome::Unknown};
  std::string code;  // the venue's own code; empty when the answer has none
  std::string reason;
  std::string orderId;

  bool accepted() const { return outcome == RequestOutcome::Accepted; }
};

struct HttpError
{
  int status{0};
  std::string_view body;
};

// The transport reports an HTTP error as "HTTP <status>: <body>".
inline std::optional<HttpError> readHttpError(std::string_view error)
{
  constexpr std::string_view kPrefix = "HTTP ";
  if (!error.starts_with(kPrefix))
  {
    return std::nullopt;
  }
  error.remove_prefix(kPrefix.size());
  HttpError out;
  const auto [end, ec] = std::from_chars(error.data(), error.data() + error.size(), out.status);
  if (ec != std::errc{})
  {
    return std::nullopt;
  }
  error.remove_prefix(static_cast<size_t>(end - error.data()));
  if (error.starts_with(": "))
  {
    out.body = error.substr(2);
  }
  return out;
}

// 4xx is the venue's refusal, except 408, which says it gave up waiting for the
// request. After 5xx the order may be working.
inline bool isHttpRefusal(const HttpError& e)
{
  return e.status >= 400 && e.status < 500 && e.status != 408;
}

// Tells an error reported from inside post() itself, which means the request
// never left, from one that came later. Copies share their state.
class PostCall
{
 public:
  void returned() const { _returned->store(true); }
  bool isInside() const { return !_returned->load() && std::this_thread::get_id() == _caller; }

 private:
  std::shared_ptr<std::atomic<bool>> _returned{std::make_shared<std::atomic<bool>>(false)};
  std::thread::id _caller{std::this_thread::get_id()};
};

// What a transport error says about the request. `readAnswer` reads an answer of
// the venue: many of its refusals come as a 4xx with the usual body.
template <typename ReadAnswer>
VenueAck readSendError(std::string_view error, const PostCall& call, const ReadAnswer& readAnswer)
{
  VenueAck out;
  out.reason = "transport error: " + std::string(error);
  if (call.isInside() || requestNotSent(error))
  {
    out.outcome = RequestOutcome::Refused;
    return out;
  }
  if (const auto http = readHttpError(error); http && isHttpRefusal(*http))
  {
    if (VenueAck answer = readAnswer(http->body); !answer.code.empty() && !answer.accepted())
    {
      return answer;
    }
    out.outcome = RequestOutcome::Refused;
  }
  return out;
}

}  // namespace lrvx
