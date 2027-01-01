/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * What CurlTransport puts on the wire and what it says when that fails, against
 * a keep-alive HTTP server on 127.0.0.1. Covered here: GET, a POST that reaches
 * the server at most once, its body and length, and which errors carry the
 * prefix that proves the server did not receive the request.
 */

#include "loopback_ws_server.h"

#include "lrvx-connectors/net/curl_transport.h"

#include <gtest/gtest.h>

#include <poll.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace lrvx;

namespace
{

struct Received
{
  std::string method;
  std::string target;
  std::map<std::string, std::string> headers;  // names in lower case
  std::string body;
  int connection{0};

  std::string header(const std::string& name) const
  {
    const auto it = headers.find(name);
    return it == headers.end() ? "(none)" : it->second;
  }
};

struct Action
{
  enum class Kind
  {
    Answer,
    AnswerAndClose,  // without announcing it
    Close,
    Reset,
    GoAway,  // stops listening, then closes
    Silence
  };

  Kind kind{Kind::Answer};
  int status{200};
  std::string body{"ok"};
};

// Reads whole requests off each connection and does what the script says.
class HttpServer
{
 public:
  using Script = std::function<Action(const Received&)>;

  explicit HttpServer(Script script) : _script(std::move(script))
  {
    _fd = test::bindLoopback(_port);
    ::listen(_fd, 16);
    _thread = std::thread(
        [this]
        {
          serve();
        });
  }

  ~HttpServer()
  {
    _stop = true;
    _thread.join();
    for (std::thread& t : _connections)
    {
      t.join();
    }
    stopListening();
  }

  std::string url(const std::string& target = "/order") const
  {
    return "http://127.0.0.1:" + std::to_string(_port) + target;
  }

  std::vector<Received> received() const
  {
    std::lock_guard lock(_m);
    return _received;
  }

  std::size_t closedConnections() const { return _closed.load(); }

 private:
  void serve()
  {
    int connections = 0;
    while (!_stop)
    {
      if (_goAway)
      {
        stopListening();
        return;
      }
      if (!readable(_fd))
      {
        continue;
      }
      const int fd = ::accept(_fd, nullptr, nullptr);
      if (fd < 0)
      {
        continue;
      }
#ifdef SO_NOSIGPIPE
      int one = 1;
      ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
      _connections.emplace_back(
          [this, fd, n = connections++]
          {
            talk(fd, n);
            ::close(fd);
            ++_closed;
          });
    }
  }

  void stopListening()
  {
    if (_listening)
    {
      ::close(_fd);
      _listening = false;
    }
  }

  void talk(int fd, int connection)
  {
    std::string buffer;
    while (auto request = read(fd, buffer))
    {
      request->connection = connection;
      {
        std::lock_guard lock(_m);
        _received.push_back(*request);
      }
      const Action action = _script(*request);
      switch (action.kind)
      {
        case Action::Kind::Answer:
        case Action::Kind::AnswerAndClose:
          write(fd, "HTTP/1.1 " + std::to_string(action.status) + " X\r\nContent-Length: " +
                        std::to_string(action.body.size()) + "\r\n\r\n" + action.body);
          if (action.kind == Action::Kind::AnswerAndClose)
          {
            return;
          }
          break;
        case Action::Kind::Close:
          return;
        case Action::Kind::Reset:
        {
          const linger now{1, 0};
          ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof(now));
          return;
        }
        case Action::Kind::GoAway:
          _goAway = true;
          while (_listening && !_stop)
          {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          return;
        case Action::Kind::Silence:
          while (!_stop)
          {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
          }
          return;
      }
    }
  }

  std::optional<Received> read(int fd, std::string& buffer)
  {
    std::size_t end = 0;
    while ((end = buffer.find("\r\n\r\n")) == std::string::npos)
    {
      if (!more(fd, buffer))
      {
        return std::nullopt;
      }
    }
    Received request;
    const std::string head = buffer.substr(0, end + 2);
    buffer.erase(0, end + 4);
    std::size_t line = head.find("\r\n");
    const std::string first = head.substr(0, line);
    const auto space = first.find(' ');
    request.method = first.substr(0, space);
    request.target = first.substr(space + 1, first.rfind(' ') - space - 1);
    while (line + 2 < head.size())
    {
      const std::size_t next = head.find("\r\n", line + 2);
      const std::string field = head.substr(line + 2, next - line - 2);
      const auto colon = field.find(':');
      std::string name = field.substr(0, colon);
      std::transform(name.begin(), name.end(), name.begin(), ::tolower);
      const auto value = field.find_first_not_of(' ', colon + 1);
      request.headers[name] = value == std::string::npos ? "" : field.substr(value);
      line = next;
    }
    if (request.headers.contains("expect"))
    {
      write(fd, "HTTP/1.1 100 Continue\r\n\r\n");
    }
    const auto length = request.headers.find("content-length");
    const std::size_t size =
        length == request.headers.end() ? 0 : std::strtoull(length->second.c_str(), nullptr, 10);
    while (buffer.size() < size)
    {
      if (!more(fd, buffer))
      {
        return std::nullopt;
      }
    }
    request.body = buffer.substr(0, size);
    buffer.erase(0, size);
    return request;
  }

  bool more(int fd, std::string& buffer)
  {
    while (!_stop)
    {
      if (!readable(fd))
      {
        continue;
      }
      char chunk[65536];
      const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
      if (n <= 0)
      {
        return false;
      }
      buffer.append(chunk, static_cast<std::size_t>(n));
      return true;
    }
    return false;
  }

  static bool readable(int fd)
  {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, 5) > 0;
  }

  static void write(int fd, const std::string& text)
  {
    std::size_t done = 0;
    while (done < text.size())
    {
      const ssize_t n = ::send(fd, text.data() + done, text.size() - done, 0);
      if (n <= 0)
      {
        return;
      }
      done += static_cast<std::size_t>(n);
    }
  }

  Script _script;
  uint16_t _port{0};
  int _fd{-1};
  std::atomic<bool> _stop{false};
  std::atomic<bool> _goAway{false};
  std::atomic<bool> _listening{true};
  std::atomic<std::size_t> _closed{0};
  std::thread _thread;
  std::vector<std::thread> _connections;
  mutable std::mutex _m;
  std::vector<Received> _received;
};

HttpServer::Script always(Action action)
{
  return [action = std::move(action)](const Received&)
  {
    return action;
  };
}

// The first request on a connection is answered, so the next one reuses it.
HttpServer::Script answerThen(Action::Kind kind)
{
  return [kind](const Received& r)
  {
    return r.body == "first" ? Action{} : Action{.kind = kind};
  };
}

// The outcome of one request. A second call of either callback is counted.
class Outcome
{
 public:
  MoveOnlyFunction<void(std::string_view)> onSuccess()
  {
    return [this](std::string_view text)
    {
      set(false, text);
    };
  }
  MoveOnlyFunction<void(std::string_view)> onError()
  {
    return [this](std::string_view text)
    {
      set(true, text);
    };
  }

  // The time only bounds a failure.
  bool wait()
  {
    std::unique_lock lock(_m);
    return _cv.wait_for(lock, std::chrono::seconds(30),
                        [&]
                        {
                          return _calls > 0;
                        });
  }

  int calls() const
  {
    std::lock_guard lock(_m);
    return _calls;
  }
  bool failed() const
  {
    std::lock_guard lock(_m);
    return _failed;
  }
  std::string text() const
  {
    std::lock_guard lock(_m);
    return _text;
  }

 private:
  void set(bool failed, std::string_view text)
  {
    {
      std::lock_guard lock(_m);
      ++_calls;
      _failed = failed;
      _text = text;
    }
    _cv.notify_all();
  }

  mutable std::mutex _m;
  std::condition_variable _cv;
  int _calls{0};
  bool _failed{false};
  std::string _text;
};

using Headers = std::vector<std::pair<std::string_view, std::string_view>>;

void post(CurlTransport& transport, const std::string& url, const std::string& body, Outcome& out)
{
  transport.post(url, body, {{"Content-Type", "application/json"}}, out.onSuccess(), out.onError());
}

// Posts "first" and waits for its answer, which leaves an open connection.
void openConnection(CurlTransport& transport, const HttpServer& server)
{
  Outcome first;
  post(transport, server.url(), "first", first);
  ASSERT_TRUE(first.wait());
  ASSERT_FALSE(first.failed()) << first.text();
}

CurlTimeoutConfig timeouts(int requestMs)
{
  CurlTimeoutConfig cfg;
  cfg.requestTimeoutMs = requestMs;
  return cfg;
}

// Far more than a passing test needs.
constexpr int kLongMs = 30000;

std::string pattern(std::size_t size)
{
  std::string s(size, '\0');
  for (std::size_t i = 0; i < size; ++i)
  {
    s[i] = static_cast<char>((i * 31 + i / 251) & 0xff);
  }
  return s;
}

class PostOnlyTransport final : public ITransport
{
 public:
  void post(std::string_view, std::string_view, const Headers&,
            MoveOnlyFunction<void(std::string_view)>,
            MoveOnlyFunction<void(std::string_view)>) override
  {
  }
};

}  // namespace

// ----- The interface -----

TEST(TransportGet, ATransportWithoutGetSaysAtOnceThatNothingWasSent)
{
  PostOnlyTransport transport;
  std::vector<std::string> errors;
  bool succeeded = false;

  transport.get(
      "http://unused.invalid/", {},
      [&](std::string_view)
      {
        succeeded = true;
      },
      [&](std::string_view e)
      {
        errors.emplace_back(e);
      });

  ASSERT_EQ(errors.size(), 1u);
  EXPECT_TRUE(errors[0].starts_with(kRequestNotSent)) << errors[0];
  EXPECT_TRUE(requestNotSent(errors[0]));
  EXPECT_FALSE(succeeded);
  transport.get("http://unused.invalid/", {}, nullptr, nullptr);
}

TEST(TransportGet, ThePrefixCountsOnlyAtTheStart)
{
  EXPECT_TRUE(requestNotSent("request not sent: "));
  EXPECT_TRUE(requestNotSent("request not sent: queue full"));
  EXPECT_FALSE(requestNotSent(""));
  EXPECT_FALSE(requestNotSent("request not sent"));
  EXPECT_FALSE(requestNotSent(" request not sent: queue full"));
  EXPECT_FALSE(requestNotSent("HTTP 500: request not sent: queue full"));
  EXPECT_FALSE(requestNotSent("Request not sent: queue full"));
}

// ----- GET -----

TEST(CurlTransportGet, SendsTheHeadersTheQueryAndNoBody)
{
  HttpServer server(always({.body = R"({"code":0})"}));
  CurlTransport transport(1, timeouts(kLongMs));
  Outcome out;

  transport.get(server.url("/v5/order/realtime?category=linear&orderLinkId=7"),
                {{"X-First", "one"}, {"X-Second", "two words"}}, out.onSuccess(), out.onError());

  ASSERT_TRUE(out.wait());
  EXPECT_FALSE(out.failed());
  EXPECT_EQ(out.text(), R"({"code":0})");
  const auto received = server.received();
  ASSERT_EQ(received.size(), 1u);
  EXPECT_EQ(received[0].method, "GET");
  EXPECT_EQ(received[0].target, "/v5/order/realtime?category=linear&orderLinkId=7");
  EXPECT_EQ(received[0].header("x-first"), "one");
  EXPECT_EQ(received[0].header("x-second"), "two words");
  EXPECT_EQ(received[0].header("transfer-encoding"), "(none)");
  const std::string length = received[0].header("content-length");
  EXPECT_TRUE(length == "(none)" || length == "0") << length;
}

TEST(CurlTransportGet, AnyOtherStatusIsAnErrorWithTheCodeAndTheBody)
{
  for (const int status : {400, 401, 404, 408, 429, 500, 503})
  {
    SCOPED_TRACE(status);
    HttpServer server(always({.status = status, .body = "the reason"}));
    CurlTransport transport(1, timeouts(kLongMs));
    Outcome got;
    Outcome posted;

    transport.get(server.url(), {}, got.onSuccess(), got.onError());
    ASSERT_TRUE(got.wait());
    EXPECT_TRUE(got.failed());
    EXPECT_EQ(got.text(), "HTTP " + std::to_string(status) + ": the reason");

    post(transport, server.url(), "{}", posted);
    ASSERT_TRUE(posted.wait());
    EXPECT_TRUE(posted.failed());
    EXPECT_EQ(posted.text(), "HTTP " + std::to_string(status) + ": the reason");
  }
}

TEST(CurlTransportGet, AnyStatusInThe200sIsASuccess)
{
  for (const int status : {200, 201, 299, 300, 404, 500})
  {
    SCOPED_TRACE(status);
    HttpServer server(always({.status = status, .body = "text"}));
    CurlTransport transport(1, timeouts(kLongMs));
    Outcome got;

    transport.get(server.url(), {}, got.onSuccess(), got.onError());

    ASSERT_TRUE(got.wait());
    EXPECT_EQ(got.failed(), status >= 300);
    EXPECT_EQ(got.text(), status < 300 ? "text" : "HTTP " + std::to_string(status) + ": text");
  }
}

TEST(CurlTransportGet, ASilentServerIsAnErrorAfterTheTimeout)
{
  HttpServer server(always({.kind = Action::Kind::Silence}));
  CurlTransport transport(1, timeouts(100));
  Outcome out;

  transport.get(server.url(), {}, out.onSuccess(), out.onError());

  ASSERT_TRUE(out.wait());
  EXPECT_TRUE(out.failed());
  EXPECT_FALSE(out.text().empty());
}

// One curl session serves both kinds in turn; nothing of one may show up in the
// other.
TEST(CurlTransportGet, GetAndPostTakeTurnsOnOneSession)
{
  HttpServer server(
      [](const Received& r)
      {
        return Action{.body = r.method + " " + r.target + " " + std::to_string(r.body.size())};
      });
  CurlTransport transport(1, timeouts(kLongMs));

  for (int i = 0; i < 6; ++i)
  {
    SCOPED_TRACE(i);
    const std::string target = "/n" + std::to_string(i);
    Outcome out;
    if (i % 2)
    {
      transport.get(server.url(target), {{"X-Kind", "get"}}, out.onSuccess(), out.onError());
    }
    else
    {
      transport.post(server.url(target), std::string(static_cast<std::size_t>(100 + i), 'x'),
                     {{"X-Post", "yes"}}, out.onSuccess(), out.onError());
    }
    ASSERT_TRUE(out.wait());
    EXPECT_FALSE(out.failed());
    EXPECT_EQ(out.text(),
              i % 2 ? "GET " + target + " 0" : "POST " + target + " " + std::to_string(100 + i));
  }
  const auto received = server.received();
  ASSERT_EQ(received.size(), 6u);
  EXPECT_EQ(received[1].header("x-post"), "(none)");
  EXPECT_EQ(received[2].header("x-kind"), "(none)");
}

// ----- A POST reaches the server at most once -----

// The server took the order and closed the connection. A second copy would be a
// second order.
namespace
{

// Posts `size` bytes over a connection the server has already answered on, and
// the server drops the connection in place of an answer.
void expectOneCopy(Action::Kind kind, std::size_t size)
{
  SCOPED_TRACE((kind == Action::Kind::Close ? "closed, " : "reset, ") + std::to_string(size));
  HttpServer server(answerThen(kind));
  CurlTransport transport(1, timeouts(kLongMs));
  ASSERT_NO_FATAL_FAILURE(openConnection(transport, server));

  Outcome out;
  post(transport, server.url(), std::string(size, 'x'), out);

  ASSERT_TRUE(out.wait());
  EXPECT_TRUE(out.failed());
  EXPECT_FALSE(requestNotSent(out.text())) << out.text();
  // A repeat would come before the outcome is known, or right after a request
  // that follows it.
  Outcome next;
  transport.get(server.url("/next"), {}, next.onSuccess(), next.onError());
  ASSERT_TRUE(next.wait());
  const auto received = server.received();
  EXPECT_EQ(std::count_if(received.begin(), received.end(),
                          [](const Received& r)
                          {
                            return r.method == "POST";
                          }),
            2)
      << "the first request and one copy of the second";
  ASSERT_GE(received.size(), 2u);
  if (size > 0)
  {
    EXPECT_EQ(received[1].connection, received[0].connection)
        << "the second request did not reuse the connection, so this shows nothing";
  }
  EXPECT_EQ(out.calls(), 1);
}

}  // namespace

TEST(CurlTransportPost, IsNotRepeatedWhenAReusedConnectionClosesWithoutAnAnswer)
{
  for (const Action::Kind kind : {Action::Kind::Close, Action::Kind::Reset})
  {
    expectOneCopy(kind, 2);
    expectOneCopy(kind, 300'000);
  }
}

// It never goes on a connection that was used before.
TEST(CurlTransportPost, WithoutABodyIsNotRepeatedEither)
{
  for (const Action::Kind kind : {Action::Kind::Close, Action::Kind::Reset})
  {
    expectOneCopy(kind, 0);
  }
}

TEST(CurlTransportPost, IsNotRepeatedWithATimeoutOfItsOwn)
{
  HttpServer server(answerThen(Action::Kind::Close));
  CurlTransport transport(1, timeouts(kLongMs));
  ASSERT_NO_FATAL_FAILURE(openConnection(transport, server));

  Outcome out;
  transport.postWithTimeout(server.url(), "second", {}, out.onSuccess(), out.onError(), kLongMs);

  ASSERT_TRUE(out.wait());
  EXPECT_TRUE(out.failed());
  EXPECT_FALSE(requestNotSent(out.text())) << out.text();
  EXPECT_EQ(server.received().size(), 2u);
}

TEST(CurlTransportPost, IsNotRepeatedWhenANewConnectionClosesWithoutAnAnswer)
{
  for (const Action::Kind kind : {Action::Kind::Close, Action::Kind::Reset})
  {
    HttpServer server(always({.kind = kind}));
    CurlTransport transport(1, timeouts(kLongMs));
    Outcome out;

    post(transport, server.url(), "{}", out);

    ASSERT_TRUE(out.wait());
    EXPECT_TRUE(out.failed());
    EXPECT_FALSE(requestNotSent(out.text())) << out.text();
    EXPECT_EQ(server.received().size(), 1u);
  }
}

// The server dropped the idle connection between two orders. The second order
// still gets there, once.
TEST(CurlTransportPost, AnIdleConnectionTheServerDroppedDoesNotCostTheNextRequest)
{
  HttpServer server(always({.kind = Action::Kind::AnswerAndClose}));
  CurlTransport transport(1, timeouts(kLongMs));

  for (std::size_t i = 1; i <= 5; ++i)
  {
    Outcome out;
    post(transport, server.url(), "order " + std::to_string(i), out);
    ASSERT_TRUE(out.wait());
    EXPECT_FALSE(out.failed()) << out.text();
    EXPECT_EQ(server.received().size(), i);
    while (server.closedConnections() < i)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
}

TEST(CurlTransportPost, ABodyOfAnySizeArrivesWhole)
{
  HttpServer server(always({}));
  CurlTransport transport(1, timeouts(kLongMs));
  std::size_t n = 0;
  for (const std::size_t size : {0, 1, 1024, 65'536, 300'000, 900'000, 1, 1'500'000, 0})
  {
    SCOPED_TRACE(size);
    const std::string body = pattern(size);
    Outcome out;

    post(transport, server.url(), body, out);

    ASSERT_TRUE(out.wait());
    EXPECT_FALSE(out.failed()) << out.text();
    const auto received = server.received();
    ASSERT_EQ(received.size(), ++n);
    EXPECT_EQ(received.back().method, "POST");
    EXPECT_EQ(received.back().header("content-length"), std::to_string(size));
    EXPECT_EQ(received.back().header("content-type"), "application/json");
    EXPECT_TRUE(received.back().body == body);
  }
}

// ----- Which errors prove that nothing was sent -----

TEST(CurlTransportNotSent, ARefusedConnection)
{
  uint16_t port = 0;
  ::close(test::bindLoopback(port));
  CurlTransport transport(1, timeouts(kLongMs));
  Outcome out;

  post(transport, "http://127.0.0.1:" + std::to_string(port) + "/order", "{}", out);

  ASSERT_TRUE(out.wait());
  EXPECT_TRUE(out.failed());
  EXPECT_TRUE(requestNotSent(out.text())) << out.text();
}

TEST(CurlTransportNotSent, AServerThatHasGoneAwaySinceTheLastRequest)
{
  auto server = std::make_unique<HttpServer>(always({}));
  const std::string url = server->url();
  CurlTransport transport(1, timeouts(kLongMs));
  ASSERT_NO_FATAL_FAILURE(openConnection(transport, *server));
  server.reset();

  // The first request may still go out on the old connection, before the news
  // of its end is in. The next one has to open a new one.
  Outcome first;
  Outcome second;
  post(transport, url, "{}", first);
  post(transport, url, "{}", second);

  ASSERT_TRUE(first.wait());
  ASSERT_TRUE(second.wait());
  EXPECT_TRUE(first.failed());
  EXPECT_TRUE(second.failed());
  EXPECT_TRUE(requestNotSent(second.text())) << second.text();
}

// The server has the request, and nobody can connect to it any more: a refused
// connection afterwards says nothing about the request.
TEST(CurlTransportNotSent, NotARequestTheServerReadBeforeItWentAway)
{
  for (const std::size_t size : {std::size_t{2}, std::size_t{300'000}})
  {
    for (const bool reused : {true, false})
    {
      SCOPED_TRACE((reused ? "reused connection, " : "new connection, ") + std::to_string(size));
      HttpServer server(answerThen(Action::Kind::GoAway));
      CurlTransport transport(1, timeouts(kLongMs));
      if (reused)
      {
        ASSERT_NO_FATAL_FAILURE(openConnection(transport, server));
      }

      Outcome out;
      post(transport, server.url(), std::string(size, 'x'), out);

      ASSERT_TRUE(out.wait());
      EXPECT_TRUE(out.failed());
      ASSERT_EQ(server.received().size(), reused ? 2u : 1u);
      EXPECT_FALSE(requestNotSent(out.text())) << out.text();
    }
  }
}

TEST(CurlTransportNotSent, AStoppedTransport)
{
  HttpServer server(always({}));
  CurlTransport transport(1, timeouts(kLongMs));
  transport.stop();
  Outcome posted;
  Outcome got;

  post(transport, server.url(), "{}", posted);
  transport.get(server.url(), {}, got.onSuccess(), got.onError());

  ASSERT_TRUE(posted.wait());
  ASSERT_TRUE(got.wait());
  EXPECT_TRUE(posted.failed());
  EXPECT_TRUE(got.failed());
  EXPECT_TRUE(requestNotSent(posted.text())) << posted.text();
  EXPECT_TRUE(requestNotSent(got.text())) << got.text();
  EXPECT_TRUE(server.received().empty());
}

// A full queue refuses the next request, and a stop refuses what is still
// queued. Either way each request is answered once, and the prefix is there
// exactly for the ones the server never saw.
TEST(CurlTransportNotSent, AFullQueueAndTheRestOfTheQueueAtAStop)
{
  constexpr std::size_t kQueued = 10;
  HttpServer server(always({.kind = Action::Kind::Silence}));
  CurlTransport transport(1, timeouts(150), {.senderThreads = 1, .maxQueueDepth = kQueued});
  std::vector<Outcome> outcomes(1 + kQueued);
  Outcome refused;

  post(transport, server.url(), "0", outcomes[0]);
  while (server.received().empty())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  for (std::size_t i = 1; i < outcomes.size(); ++i)
  {
    post(transport, server.url(), std::to_string(i), outcomes[i]);
  }
  // The queue has no room as long as the first request is not over. On a
  // stalled machine it may be, so keep it full.
  for (int extra = 0; extra < 1000 && refused.calls() == 0; ++extra)
  {
    transport.post(server.url(), "refused", {}, nullptr, refused.onError());
  }

  transport.stop();

  ASSERT_GT(refused.calls(), 0);
  EXPECT_TRUE(requestNotSent(refused.text())) << refused.text();
  const auto received = server.received();
  std::size_t unsent = 0;
  for (std::size_t i = 0; i < outcomes.size(); ++i)
  {
    SCOPED_TRACE("request " + std::to_string(i));
    EXPECT_EQ(outcomes[i].calls(), 1) << "stop() returned";
    EXPECT_TRUE(outcomes[i].failed());
    const bool seen = std::any_of(received.begin(), received.end(),
                                  [&](const Received& r)
                                  {
                                    return r.body == std::to_string(i);
                                  });
    EXPECT_EQ(requestNotSent(outcomes[i].text()), !seen) << outcomes[i].text();
    unsent += !seen;
  }
  EXPECT_GT(unsent, 0u) << "nothing was left in the queue, so this shows nothing";
}

TEST(CurlTransportNotSent, NotATimeoutAfterTheServerReadTheRequest)
{
  HttpServer server(always({.kind = Action::Kind::Silence}));
  CurlTransport transport(1, timeouts(kLongMs));
  Outcome out;

  transport.postWithTimeout(server.url(), "{}", {}, out.onSuccess(), out.onError(), 300);

  ASSERT_TRUE(out.wait());
  EXPECT_TRUE(out.failed());
  ASSERT_EQ(server.received().size(), 1u);
  EXPECT_FALSE(requestNotSent(out.text())) << out.text();
}

TEST(CurlTransportNotSent, NotAnAnswerThatQuotesThePrefix)
{
  HttpServer server(always({.status = 500, .body = "request not sent: upstream"}));
  CurlTransport transport(1, timeouts(kLongMs));
  Outcome out;

  post(transport, server.url(), "{}", out);

  ASSERT_TRUE(out.wait());
  EXPECT_TRUE(out.failed());
  EXPECT_FALSE(requestNotSent(out.text())) << out.text();
}
