/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/net/curl_session_pool.h"

#include <lrvx/net/abstract_transport.h>
#include <lrvx/util/base/move_only_function.h>

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lrvx
{

struct CurlTimeoutConfig
{
  int connectTimeoutMs{10000};  // 10s default
  int requestTimeoutMs{30000};  // 30s default

  bool isValid() const { return connectTimeoutMs > 0 && requestTimeoutMs > 0; }
};

// How the transport gets the request onto the wire.
//
// Threading model: post() copies the request, hands it to a sender thread and
// returns; curl_easy_perform and both completion callbacks run on that thread,
// never on the caller's. The order path calls post() from the strategy /
// event-bus consumer thread, and a venue that accepts the connection and then
// says nothing is indistinguishable from a healthy one until the request
// timeout fires -- performing the request inline stopped that thread from
// processing anything, market data included, for the whole round trip (30 s
// with the default configuration). The outcome reaches the strategy the same
// way it always did, as an OrderEvent on the OrderExecutionBus published from
// the callback.
//
// One sender thread by default, so requests leave in the order they were
// handed over: a cancel submitted after a place is sent after it. Raising the
// count raises throughput against a slow venue and gives that ordering up.
//
// The handoff is bounded. A full queue means the venue is not draining
// requests as fast as the strategy produces them; the request is refused
// through onError rather than growing the queue without limit, so the caller
// publishes a rejection instead of believing an order is in flight.
//
// A POST goes onto the wire at most once. libcurl would otherwise repeat it by
// itself when a reused connection closes without an answer, and a venue that
// had already filled the first copy would fill the second one too.
//
// An error starts with kRequestNotSent when the venue cannot have received the
// request: a stopped transport, a full queue, no free session, a connection that
// could not be made before a POST was written to it.
struct CurlDispatchConfig
{
  std::size_t senderThreads{1};
  std::size_t maxQueueDepth{1024};

  bool isValid() const { return senderThreads > 0 && maxQueueDepth > 0; }
};

class CurlTransport : public ITransport
{
 public:
  explicit CurlTransport(std::size_t poolSize = 4, CurlTimeoutConfig timeoutConfig = {},
                         CurlDispatchConfig dispatchConfig = {});
  explicit CurlTransport(CurlSessionPoolConfig poolConfig, CurlTimeoutConfig timeoutConfig = {},
                         CurlDispatchConfig dispatchConfig = {});
  ~CurlTransport() override;

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override;

  void get(std::string_view url,
           const std::vector<std::pair<std::string_view, std::string_view>>& headers,
           MoveOnlyFunction<void(std::string_view)> onSuccess,
           MoveOnlyFunction<void(std::string_view)> onError) override;

  void postWithTimeout(std::string_view url, std::string_view body,
                       const std::vector<std::pair<std::string_view, std::string_view>>& headers,
                       MoveOnlyFunction<void(std::string_view)> onSuccess,
                       MoveOnlyFunction<void(std::string_view)> onError, int requestTimeoutMs);

  // Joins the sender threads and answers everything still queued through
  // onError. Called by the destructor too; safe to call twice.
  void stop() override;

 private:
  // Owns every byte it needs: the caller's string_views are gone by the time
  // the sender thread picks the request up.
  struct Request
  {
    bool isGet{false};
    std::string url;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    MoveOnlyFunction<void(std::string_view)> onSuccess;
    MoveOnlyFunction<void(std::string_view)> onError;
    long connectTimeoutMs{0};
    long requestTimeoutMs{0};
  };

  void submit(bool isGet, std::string_view url, std::string_view body,
              const std::vector<std::pair<std::string_view, std::string_view>>& headers,
              MoveOnlyFunction<void(std::string_view)> onSuccess,
              MoveOnlyFunction<void(std::string_view)> onError, long connectTimeoutMs,
              long requestTimeoutMs);

  void startSenders();
  void senderLoop();
  void perform(Request& req);

  CurlSessionPool _pool;
  CurlTimeoutConfig _timeoutConfig;
  CurlDispatchConfig _dispatchConfig;

  std::mutex _queueMutex;
  std::condition_variable _queueCv;
  std::deque<Request> _queue;
  bool _stopping{false};
  std::vector<std::thread> _senders;
};

}  // namespace lrvx
