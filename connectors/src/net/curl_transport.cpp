/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/net/curl_transport.h"

#include <lrvx/log/log.h>

#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lrvx
{

namespace
{
size_t writeCallback(char* ptr, size_t size, size_t nmemb, void* userdata)
{
  auto* str = static_cast<std::string*>(userdata);
  str->append(ptr, size * nmemb);
  return size * nmemb;
}

// The body of a POST, handed to libcurl once. There is deliberately no seek
// callback: libcurl can only repeat a request whose body it can rewind.
struct BodyReader
{
  std::string_view rest;
  bool isTaken{false};
};

size_t readCallback(char* out, size_t size, size_t nmemb, void* userdata)
{
  auto* body = static_cast<BodyReader*>(userdata);
  body->isTaken = true;
  const size_t n = body->rest.copy(out, size * nmemb);
  body->rest.remove_prefix(n);
  return n;
}

std::string notSent(std::string_view why) { return std::string(kRequestNotSent).append(why); }

// The completion callbacks run on a sender thread, inside curl_easy_perform's
// stack frame. Every caller in this codebase parses the response with simdjson
// in "exceptions on" mode (the default), and none of the five REST callbacks
// across the connectors guarded against that -- a malformed or unexpected
// response (e.g. HTTP 200 with a body that has no "retCode") threw out of the
// callback. On a sender thread an escaping exception is std::terminate, so the
// guard matters more here than it did when the callback ran on the caller's
// stack. One guard protects every current and future caller instead of
// wrapping each callback individually.
void invokeSafely(MoveOnlyFunction<void(std::string_view)>& fn, std::string_view arg,
                  const char* which)
{
  if (!fn)
  {
    return;
  }
  try
  {
    fn(arg);
  }
  catch (const std::exception& e)
  {
    LRVX_LOG_ERROR("[CurlTransport] " << which << " handler threw: " << e.what());
  }
  catch (...)
  {
    LRVX_LOG_ERROR("[CurlTransport] " << which << " handler threw a non-standard exception");
  }
}
}  // namespace

CurlTransport::CurlTransport(std::size_t poolSize, CurlTimeoutConfig timeoutConfig,
                             CurlDispatchConfig dispatchConfig)
    : _pool(poolSize), _timeoutConfig(timeoutConfig), _dispatchConfig(dispatchConfig)
{
  if (!_timeoutConfig.isValid())
  {
    throw std::invalid_argument("Invalid CurlTimeoutConfig");
  }
  if (!_dispatchConfig.isValid())
  {
    throw std::invalid_argument("Invalid CurlDispatchConfig");
  }
  startSenders();
}

CurlTransport::CurlTransport(CurlSessionPoolConfig poolConfig, CurlTimeoutConfig timeoutConfig,
                             CurlDispatchConfig dispatchConfig)
    : _pool(poolConfig), _timeoutConfig(timeoutConfig), _dispatchConfig(dispatchConfig)
{
  if (!_timeoutConfig.isValid())
  {
    throw std::invalid_argument("Invalid CurlTimeoutConfig");
  }
  if (!_dispatchConfig.isValid())
  {
    throw std::invalid_argument("Invalid CurlDispatchConfig");
  }
  startSenders();
}

CurlTransport::~CurlTransport() { stop(); }

void CurlTransport::startSenders()
{
  _senders.reserve(_dispatchConfig.senderThreads);
  for (std::size_t i = 0; i < _dispatchConfig.senderThreads; ++i)
  {
    _senders.emplace_back(
        [this]
        {
          senderLoop();
        });
  }
}

void CurlTransport::stop()
{
  {
    std::lock_guard<std::mutex> lk(_queueMutex);
    _stopping = true;
  }
  _queueCv.notify_all();

  for (auto& t : _senders)
  {
    if (t.joinable())
    {
      t.join();
    }
  }
  _senders.clear();

  // Whatever was still queued never reached the venue, and a caller waiting
  // on an outcome has to be told so rather than left with an order it
  // believes is in flight.
  std::deque<Request> leftovers;
  {
    std::lock_guard<std::mutex> lk(_queueMutex);
    leftovers.swap(_queue);
  }
  for (auto& req : leftovers)
  {
    invokeSafely(req.onError, notSent("Transport stopped"), "onError");
  }
}

void CurlTransport::post(std::string_view url, std::string_view body,
                         const std::vector<std::pair<std::string_view, std::string_view>>& headers,
                         MoveOnlyFunction<void(std::string_view)> onSuccess,
                         MoveOnlyFunction<void(std::string_view)> onError)
{
  submit(false, url, body, headers, std::move(onSuccess), std::move(onError),
         _timeoutConfig.connectTimeoutMs, _timeoutConfig.requestTimeoutMs);
}

void CurlTransport::get(std::string_view url,
                        const std::vector<std::pair<std::string_view, std::string_view>>& headers,
                        MoveOnlyFunction<void(std::string_view)> onSuccess,
                        MoveOnlyFunction<void(std::string_view)> onError)
{
  submit(true, url, {}, headers, std::move(onSuccess), std::move(onError),
         _timeoutConfig.connectTimeoutMs, _timeoutConfig.requestTimeoutMs);
}

void CurlTransport::postWithTimeout(
    std::string_view url, std::string_view body,
    const std::vector<std::pair<std::string_view, std::string_view>>& headers,
    MoveOnlyFunction<void(std::string_view)> onSuccess,
    MoveOnlyFunction<void(std::string_view)> onError, int requestTimeoutMs)
{
  submit(false, url, body, headers, std::move(onSuccess), std::move(onError),
         _timeoutConfig.connectTimeoutMs, requestTimeoutMs);
}

void CurlTransport::submit(
    bool isGet, std::string_view url, std::string_view body,
    const std::vector<std::pair<std::string_view, std::string_view>>& headers,
    MoveOnlyFunction<void(std::string_view)> onSuccess,
    MoveOnlyFunction<void(std::string_view)> onError, long connectTimeoutMs, long requestTimeoutMs)
{
  Request req;
  req.isGet = isGet;
  req.url.assign(url);
  req.body.assign(body);
  req.headers.reserve(headers.size());
  for (const auto& [k, v] : headers)
  {
    req.headers.emplace_back(std::string(k), std::string(v));
  }
  req.onSuccess = std::move(onSuccess);
  req.onError = std::move(onError);
  req.connectTimeoutMs = connectTimeoutMs;
  req.requestTimeoutMs = requestTimeoutMs;

  {
    std::unique_lock<std::mutex> lk(_queueMutex);
    if (_stopping)
    {
      lk.unlock();
      invokeSafely(req.onError, notSent("Transport is stopped"), "onError");
      return;
    }
    if (_queue.size() >= _dispatchConfig.maxQueueDepth)
    {
      lk.unlock();
      LRVX_LOG_ERROR("[CurlTransport] send queue full (" << _dispatchConfig.maxQueueDepth
                                                         << "), refusing request to " << req.url);
      invokeSafely(req.onError, notSent("Transport send queue is full"), "onError");
      return;
    }
    _queue.push_back(std::move(req));
  }
  _queueCv.notify_one();
}

void CurlTransport::senderLoop()
{
  for (;;)
  {
    Request req;
    {
      std::unique_lock<std::mutex> lk(_queueMutex);
      _queueCv.wait(lk,
                    [this]
                    {
                      return _stopping || !_queue.empty();
                    });
      if (_stopping)
      {
        return;
      }
      req = std::move(_queue.front());
      _queue.pop_front();
    }

    perform(req);
  }
}

void CurlTransport::perform(Request& req)
{
  CURL* h = _pool.acquire();
  if (!h)
  {
    invokeSafely(req.onError, notSent("Connection pool exhausted or timeout"), "onError");
    return;
  }
  curl_easy_reset(h);

  curl_easy_setopt(h, CURLOPT_URL, req.url.c_str());
  BodyReader body{.rest = req.body};
  if (!req.isGet)
  {
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(req.body.size()));
    curl_easy_setopt(h, CURLOPT_READFUNCTION, readCallback);
    curl_easy_setopt(h, CURLOPT_READDATA, &body);
  }

  // Millisecond timeouts, as the configuration and postWithTimeout() have
  // always claimed to take: the second-resolution options truncated 1500 ms to
  // one second and raised 250 ms to the same, which is the whole resolution
  // the order path needs. NOSIGNAL goes with them -- libcurl's signal-based
  // timeout path has one-second granularity and is not safe to use from
  // several threads.
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, req.connectTimeoutMs);
  curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, req.requestTimeoutMs);

  // Connection reuse
  curl_easy_setopt(h, CURLOPT_FORBID_REUSE, 0L);
  // libcurl sends a request again when a kept connection turns out to be closed.
  // A POST with a body is safe: readCallback gives the body out once. An empty
  // one is never read, so it goes on a connection of its own.
  curl_easy_setopt(h, CURLOPT_FRESH_CONNECT, !req.isGet && req.body.empty() ? 1L : 0L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPIDLE, 30L);
  curl_easy_setopt(h, CURLOPT_TCP_KEEPINTVL, 15L);

  curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);

  std::string response;
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, writeCallback);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &response);

  struct curl_slist* hdrs = nullptr;
  hdrs = curl_slist_append(hdrs, "Connection: keep-alive");
  for (const auto& [k, v] : req.headers)
  {
    std::string hv;
    hv.reserve(k.size() + v.size() + 3);
    hv.append(k);
    hv.append(": ");
    hv.append(v);
    hdrs = curl_slist_append(hdrs, hv.c_str());
  }
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);

  CURLcode res = curl_easy_perform(h);

  long httpCode = 0;
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &httpCode);

  curl_slist_free_all(hdrs);
  _pool.release(h);

  if (res == CURLE_OK)
  {
    if (httpCode >= 200 && httpCode < 300)
    {
      invokeSafely(req.onSuccess, response, "onSuccess");
    }
    else
    {
      std::string errMsg = "HTTP " + std::to_string(httpCode);
      if (!response.empty())
      {
        if (response.size() > 1024)
        {
          errMsg += ": " + response.substr(0, 1024) + "...";
        }
        else
        {
          errMsg += ": " + response;
        }
      }
      invokeSafely(req.onError, errMsg, "onError");
    }
  }
  else
  {
    // A POST whose body libcurl never asked for did not reach the venue whole.
    // CURLINFO_REQUEST_SIZE cannot tell: it stays 0 after a timeout.
    const bool isUnsent = !req.body.empty() && !body.isTaken;
    // libcurl's own words for a repeat it could not make are about a local file.
    const bool isRepeatRefused = res == CURLE_READ_ERROR || res == CURLE_SEND_FAIL_REWIND;
    const char* why =
        isRepeatRefused ? "The connection was closed without an answer" : curl_easy_strerror(res);
    invokeSafely(req.onError, isUnsent ? notSent(why) : std::string(why), "onError");
  }
}

}  // namespace lrvx
