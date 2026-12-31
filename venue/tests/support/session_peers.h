/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The client's end of a venue session: a connection over TCP, WebSocket or TLS
 * that is read with a deadline, and on top of it a FIX counterparty and an SBE
 * one. They send what they are told to and hand back what arrives; only what
 * is wrong with every message (a bad checksum, a fragment, a Binary frame) is
 * reported by the peers themselves.
 */
#pragma once

#include "lrvx-venue/fix_codec.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/sbe.h"
#include "lrvx-venue/sbe_order_entry_codec.h"
#include "lrvx-venue/session_registry.h"
#if defined(LRVX_VENUE_TLS)
#include "lrvx-venue/tls_gateway.h"
#endif
#include "lrvx/util/websocket.h"

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lrvx::venue::test
{

using Millis = std::chrono::milliseconds;

constexpr Millis kPatience{5000};  // how long to wait for what has to come
constexpr Millis kSilence{120};    // how long to watch for what must not

inline bool waitFor(const std::function<bool()>& reached, Millis limit = kPatience)
{
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!reached())
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      return reached();
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  return true;
}

enum class Got : uint8_t
{
  Message,
  Nothing,  // the deadline passed
  Closed,
};

inline void PrintTo(Got got, std::ostream* os)
{
  *os << (got == Got::Message ? "a message" : got == Got::Nothing ? "nothing"
                                                                  : "the end of the connection");
}

class Connection
{
 public:
  Connection() { std::signal(SIGPIPE, SIG_IGN); }
  virtual ~Connection() { closeSocket(); }
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  // Ends the connection there was. A small receive buffer makes a client that
  // does not read visible to the venue after a few kilobytes instead of a few
  // hundred.
  bool connectTo(int port, int receiveBuffer = 0)
  {
    close();
    in_.clear();
    used_ = 0;
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (receiveBuffer > 0)
    {
      ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &receiveBuffer, sizeof receiveBuffer);
    }
    const int on = 1;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0)
    {
      return false;
    }
    setReceiveTimeout(kPatience);
    const bool ok = handshake();
    setReceiveTimeout(Millis(10));
    return ok;
  }

  virtual bool send(const uint8_t* p, size_t n) = 0;

  Got read(std::vector<uint8_t>& message, Millis limit = kPatience)
  {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (true)
    {
      if (take(message))
      {
        return Got::Message;
      }
      const long r = receiveSome();
      if (r == 0)
      {
        return Got::Closed;
      }
      if (r < 0 && std::chrono::steady_clock::now() >= deadline)
      {
        return Got::Nothing;
      }
    }
  }

  // Takes at most 16 KB from the socket and leaves them for read(). Returns how
  // many, 0 when the connection is over, -1 when nothing has come yet.
  long receiveSome()
  {
    uint8_t chunk[16384];
    const long r = receive(chunk, sizeof chunk);
    if (r > 0)
    {
      in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(used_));
      used_ = 0;
      in_.insert(in_.end(), chunk, chunk + r);
    }
    return r;
  }

  virtual void close() { closeSocket(); }

  // Ends the connection the way a crashed client does: the venue gets a reset,
  // not an end of the stream.
  void reset()
  {
    const linger now{1, 0};
    ::setsockopt(fd_, SOL_SOCKET, SO_LINGER, &now, sizeof now);
    close();
  }

  // Tells the venue that nothing more will come. What it still has to say can
  // be read.
  virtual bool endSending() { return ::shutdown(fd_, SHUT_WR) == 0; }

  // The start of a message of n bytes, and none of them.
  virtual bool announce(uint32_t n)
  {
    const std::vector<uint8_t> length = lengthPrefixed(nullptr, 0, n);
    return sendAll(length.data(), length.size());
  }

  // Bytes that are not a message of this transport, so the venue has to give
  // the connection up.
  virtual bool sendGarbage() { return announce(0xFFFFFFFF); }

 protected:
  virtual bool handshake() { return true; }
  virtual bool take(std::vector<uint8_t>& message) = 0;  // one message out of the bytes so far

  // Bytes received, 0 when the connection is over, -1 when nothing has come yet.
  virtual long receive(uint8_t* p, size_t n)
  {
    const ssize_t r = ::recv(fd_, p, n, 0);
    if (r >= 0)
    {
      return static_cast<long>(r);
    }
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : 0;
  }

  bool sendAll(const uint8_t* p, size_t n)
  {
    for (size_t done = 0; done < n;)
    {
      const ssize_t w = ::send(fd_, p + done, n - done, 0);
      if (w <= 0)
      {
        return false;
      }
      done += static_cast<size_t>(w);
    }
    return true;
  }

  bool takeLengthPrefixed(std::vector<uint8_t>& message)
  {
    const uint8_t* p = in_.data() + used_;
    const size_t left = in_.size() - used_;
    if (left < 4)
    {
      return false;
    }
    const size_t n = (size_t{p[0]} << 24) | (size_t{p[1]} << 16) | (size_t{p[2]} << 8) | size_t{p[3]};
    if (left < 4 + n)
    {
      return false;
    }
    message.assign(p + 4, p + 4 + n);
    used_ += 4 + n;
    return true;
  }

  static std::vector<uint8_t> lengthPrefixed(const uint8_t* p, size_t n)
  {
    return lengthPrefixed(p, n, static_cast<uint32_t>(n));
  }
  static std::vector<uint8_t> lengthPrefixed(const uint8_t* p, size_t n, uint32_t length)
  {
    std::vector<uint8_t> f{static_cast<uint8_t>(length >> 24), static_cast<uint8_t>(length >> 16),
                           static_cast<uint8_t>(length >> 8), static_cast<uint8_t>(length)};
    f.insert(f.end(), p, p + n);
    return f;
  }

  void setReceiveTimeout(Millis t)
  {
    timeval tv{};
    tv.tv_sec = static_cast<decltype(tv.tv_sec)>(t.count() / 1000);
    tv.tv_usec = static_cast<decltype(tv.tv_usec)>((t.count() % 1000) * 1000);
    ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  }

  void closeSocket()
  {
    if (fd_ >= 0)
    {
      ::close(fd_);
      fd_ = -1;
    }
  }

  int fd_{-1};
  std::vector<uint8_t> in_;
  size_t used_{0};  // the front of in_ that has been handed out
};

class TcpConnection : public Connection
{
 public:
  bool send(const uint8_t* p, size_t n) override
  {
    const std::vector<uint8_t> f = lengthPrefixed(p, n);
    return sendAll(f.data(), f.size());
  }

 protected:
  bool take(std::vector<uint8_t>& message) override { return takeLengthPrefixed(message); }
};

class WsConnection : public Connection
{
 public:
  bool send(const uint8_t* p, size_t n) override
  {
    std::vector<uint8_t> f{0x81};  // a complete Text frame
    if (n < 126)
    {
      f.push_back(static_cast<uint8_t>(0x80 | n));
    }
    else
    {
      f.push_back(0x80 | 126);
      f.push_back(static_cast<uint8_t>(n >> 8));
      f.push_back(static_cast<uint8_t>(n));
    }
    const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
    f.insert(f.end(), mask, mask + 4);
    for (size_t i = 0; i < n; ++i)
    {
      f.push_back(static_cast<uint8_t>(p[i] ^ mask[i & 3]));
    }
    return sendAll(f.data(), f.size());
  }

  bool endSending() override
  {
    const uint8_t close[6] = {0x88, 0x80, 0, 0, 0, 0};
    return sendAll(close, sizeof close);
  }

  bool announce(uint32_t n) override
  {
    const uint8_t start[14] = {0x81, 0x80 | 127, 0, 0, 0, 0, static_cast<uint8_t>(n >> 24),
                               static_cast<uint8_t>(n >> 16), static_cast<uint8_t>(n >> 8),
                               static_cast<uint8_t>(n), 0, 0, 0, 0};
    return sendAll(start, sizeof start);
  }

  bool sendGarbage() override
  {
    const uint8_t continuationOfNothing[6] = {0x80, 0x80, 0, 0, 0, 0};
    return sendAll(continuationOfNothing, sizeof continuationOfNothing);
  }

 protected:
  bool handshake() override
  {
    const std::string hello =
        "GET /fix HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    if (!sendAll(reinterpret_cast<const uint8_t*>(hello.data()), hello.size()))
    {
      return false;
    }
    std::string answer;
    char c = 0;
    while (answer.find("\r\n\r\n") == std::string::npos)
    {
      if (::recv(fd_, &c, 1, 0) != 1)
      {
        return false;
      }
      answer += c;
    }
    return answer.find("101 Switching Protocols") != std::string::npos;
  }

  bool take(std::vector<uint8_t>& message) override
  {
    while (true)
    {
      ws::Opcode op{};
      bool fin = false;
      const size_t n = ws::parseFrame(in_.data() + used_, in_.size() - used_, op, message, &fin);
      if (n == 0)
      {
        return false;
      }
      if (n == ws::kParseError)
      {
        ADD_FAILURE() << "not a WebSocket frame";
        return false;
      }
      used_ += n;
      if (op == ws::Opcode::Ping || op == ws::Opcode::Pong || op == ws::Opcode::Close)
      {
        continue;
      }
      EXPECT_TRUE(op == ws::Opcode::Text && fin)
          << "a message that is not one complete Text frame, opcode " << static_cast<int>(op);
      return true;
    }
  }
};

#if defined(LRVX_VENUE_TLS)
class TlsConnection : public Connection
{
 public:
  ~TlsConnection() override { release(); }

  bool send(const uint8_t* p, size_t n) override
  {
    const std::vector<uint8_t> f = lengthPrefixed(p, n);
    return ssl_ != nullptr && tls::writeAll(ssl_, f.data(), f.size());
  }

  void close() override
  {
    release();
    closeSocket();
  }

  bool endSending() override { return ssl_ != nullptr && SSL_shutdown(ssl_) >= 0; }

  bool announce(uint32_t n) override
  {
    const std::vector<uint8_t> length = lengthPrefixed(nullptr, 0, n);
    return ssl_ != nullptr && tls::writeAll(ssl_, length.data(), length.size());
  }

 protected:
  bool handshake() override
  {
    ctx_ = tls::clientCtx();
    ssl_ = SSL_new(ctx_);
    SSL_set_fd(ssl_, fd_);
    return SSL_connect(ssl_) == 1;
  }

  bool take(std::vector<uint8_t>& message) override { return takeLengthPrefixed(message); }

  long receive(uint8_t* p, size_t n) override
  {
    if (ssl_ == nullptr)
    {
      return 0;
    }
    const int r = SSL_read(ssl_, p, static_cast<int>(n));
    if (r > 0)
    {
      return r;
    }
    const int why = SSL_get_error(ssl_, r);
    return why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE ? -1 : 0;
  }

 private:
  void release()
  {
    if (ssl_ != nullptr)
    {
      SSL_free(ssl_);
      SSL_CTX_free(ctx_);
      ssl_ = nullptr;
      ctx_ = nullptr;
    }
  }

  SSL_CTX* ctx_{nullptr};
  SSL* ssl_{nullptr};
};
#endif

using FixFields = std::vector<std::pair<int, std::string>>;

struct FixMessage
{
  std::unordered_map<int, std::string> fields;

  bool has(int tag) const { return fields.count(tag) != 0; }
  std::string operator[](int tag) const
  {
    const auto it = fields.find(tag);
    return it == fields.end() ? std::string{} : it->second;
  }
  uint64_t number(int tag) const { return std::strtoull((*this)[tag].c_str(), nullptr, 10); }

  std::string type() const { return (*this)[35]; }
  uint64_t seq() const { return number(34); }
  uint64_t orderId() const { return number(37); }
  bool possDup() const { return (*this)[43] == "Y"; }
};

// 34=<number> 35=<type> and what tells one message of a type from another.
inline void PrintTo(const FixMessage& m, std::ostream* out)
{
  *out << "{" << m.seq() << " 35=" << m.type();
  for (const int tag : {37, 36, 43, 58, 112, 141})
  {
    if (m.has(tag))
    {
      *out << " " << tag << "=" << m[tag];
    }
  }
  *out << "}";
}

template <class Conn>
class FixPeer
{
 public:
  uint64_t next{1};  // the number of the next message this side sends

  [[nodiscard]] bool connectTo(int port, int receiveBuffer = 0)
  {
    return conn_.connectTo(port, receiveBuffer);
  }
  void close() { conn_.close(); }
  Conn& connection() { return conn_; }

  bool admin(const std::string& type, const FixFields& fields = {})
  {
    return send(FixCodec::encodeAdmin(type, next++, "CLIENT", "VENUE", now(), fields));
  }
  bool logon(FixFields fields = {})
  {
    fields.insert(fields.begin(), {108, "30"});
    return admin("A", fields);
  }
  bool logonWithReset() { return logon({{141, "Y"}}); }
  bool resendRequest(uint64_t from, uint64_t to = 0)
  {
    return admin("2", {{7, std::to_string(from)}, {16, std::to_string(to)}});
  }

  bool order(OrderId id, Side side, const std::string& price, const std::string& quantity,
             uint64_t account = 0)
  {
    return application("D", id, side, price, quantity, account);
  }
  bool replace(OrderId id, Side side, const std::string& price, const std::string& quantity)
  {
    return application("G", id, side, price, quantity, 0);
  }
  bool cancel(OrderId id, Side side) { return application("F", id, side, "100", "1", 0); }

  bool send(const std::string& message)
  {
    return conn_.send(reinterpret_cast<const uint8_t*>(message.data()), message.size());
  }

  Got read(FixMessage& m, Millis limit = kPatience)
  {
    std::vector<uint8_t> bytes;
    const Got got = conn_.read(bytes, limit);
    if (got == Got::Message)
    {
      const std::string text(bytes.begin(), bytes.end());
      EXPECT_TRUE(FixCodec::checksumValid(text)) << "not one whole FIX message: " << text;
      m.fields = FixCodec::parseFields(text);
    }
    return got;
  }

  // The next message, whatever it is. A message without fields when there is
  // none, so that a check on it fails and says so.
  FixMessage read(Millis limit = kPatience)
  {
    FixMessage m;
    const Got got = read(m, limit);
    EXPECT_EQ(got, Got::Message) << (got == Got::Closed ? "the venue closed the connection"
                                                        : "nothing came");
    return m;
  }

  std::vector<FixMessage> read(size_t n)
  {
    std::vector<FixMessage> all;
    FixMessage m;
    while (all.size() < n && read(m, kPatience) == Got::Message)
    {
      all.push_back(m);
    }
    EXPECT_EQ(all.size(), n) << "messages are missing";
    return all;
  }

  // Everything the venue has sent so far: asks for a Heartbeat and reads up to
  // the answer, which is the last one returned.
  std::vector<FixMessage> readAll()
  {
    const std::string mark = "mark-" + std::to_string(next);
    admin("1", {{112, mark}});
    std::vector<FixMessage> all;
    FixMessage m;
    while (read(m, kPatience) == Got::Message)
    {
      all.push_back(m);
      if (m.type() == "0" && m[112] == mark)
      {
        return all;
      }
    }
    ADD_FAILURE() << "no Heartbeat after " << all.size() << " messages: "
                  << ::testing::PrintToString(all);
    all.emplace_back();
    return all;
  }

  bool isSilent(Millis time = kSilence)
  {
    FixMessage m;
    const Got got = read(m, time);
    if (got == Got::Message)
    {
      ADD_FAILURE() << "unexpected " << ::testing::PrintToString(m);
    }
    return got == Got::Nothing;
  }

  // Reads until the connection is over.
  bool isClosed(Millis limit = kPatience)
  {
    FixMessage m;
    Got got = Got::Message;
    while (got == Got::Message)
    {
      got = read(m, limit);
    }
    return got == Got::Closed;
  }

 private:
  static std::string now() { return FixSession::sendingTime(wallClockNs()); }

  bool application(const char* type, OrderId id, Side side, const std::string& price,
                   const std::string& quantity, uint64_t account)
  {
    std::string body;
    const auto add = [&](int tag, const std::string& value)
    { body += std::to_string(tag) + "=" + value + std::string(1, FixCodec::SOH); };
    add(35, type);
    add(34, std::to_string(next++));
    add(49, "CLIENT");
    add(56, "VENUE");
    add(52, now());
    if (*type != 'D')
    {
      add(41, std::to_string(id));
    }
    if (account != 0)
    {
      add(1, std::to_string(account));
    }
    add(11, std::to_string(id));
    add(55, "1");
    add(54, side == Side::BUY ? "1" : "2");
    add(38, quantity);
    add(44, price);
    add(40, "2");
    return send(FixCodec::frame(body));
  }

  Conn conn_;
};

inline std::vector<uint64_t> numbersOf(const std::vector<FixMessage>& all)
{
  std::vector<uint64_t> n;
  for (const FixMessage& m : all)
  {
    n.push_back(m.seq());
  }
  return n;
}

inline std::vector<uint64_t> ordersOf(const std::vector<FixMessage>& all)
{
  std::vector<uint64_t> n;
  for (const FixMessage& m : all)
  {
    n.push_back(m.orderId());
  }
  return n;
}

inline std::vector<uint64_t> range(uint64_t first, uint64_t last)
{
  std::vector<uint64_t> n;
  for (uint64_t i = first; i <= last; ++i)
  {
    n.push_back(i);
  }
  return n;
}

template <class Conn>
class SbePeerOver
{
 public:
  using Out = SbeOrderEntryCodec::OutTmpl;

  struct Frame
  {
    std::vector<uint8_t> bytes;
    bool is(Out t) const
    {
      return !bytes.empty() && SbeOrderEntryCodec::templateId(bytes.data(), bytes.size()) ==
                                   static_cast<uint16_t>(t);
    }
    uint64_t seq() const { return SbeOrderEntryCodec::seqOf(bytes.data(), bytes.size()); }
    // The order id, first in the body of every report about an order.
    uint64_t orderId() const { return sbe::getU64(bytes.data() + sbe::kHeaderSize); }
  };

  [[nodiscard]] bool connectTo(int port, int receiveBuffer = 0)
  {
    return conn_.connectTo(port, receiveBuffer);
  }
  void close() { conn_.close(); }
  Conn& connection() { return conn_; }

  bool send(const InboundCommand& cmd)
  {
    std::vector<uint8_t> f;
    SbeOrderEntryCodec::encode(cmd, f);
    return conn_.send(f.data(), f.size());
  }
  bool resendRequest(uint64_t from)
  {
    std::vector<uint8_t> f;
    SbeOrderEntryCodec::encodeResendRequest(from, f);
    return conn_.send(f.data(), f.size());
  }
  bool cancelOnDisconnect(bool on)
  {
    std::vector<uint8_t> f;
    SbeOrderEntryCodec::encodeSetSessionConfig(on, f);
    return conn_.send(f.data(), f.size());
  }
  bool snapshotRequest()
  {
    std::vector<uint8_t> f;
    SbeOrderEntryCodec::encodeSnapshotRequest(f);
    return conn_.send(f.data(), f.size());
  }

  Got read(Frame& f, Millis limit = kPatience) { return conn_.read(f.bytes, limit); }

  // The next frame. An empty one, and a failure, when there is none.
  Frame read(Millis limit = kPatience)
  {
    Frame f;
    const Got got = read(f, limit);
    EXPECT_EQ(got, Got::Message) << (got == Got::Closed ? "the venue closed the connection"
                                                        : "nothing came");
    if (got != Got::Message)
    {
      f.bytes.assign(256, 0);
    }
    return f;
  }

  bool isClosed(Millis limit = kPatience)
  {
    Frame f;
    Got got = Got::Message;
    while (got == Got::Message)
    {
      got = read(f, limit);
    }
    return got == Got::Closed;
  }

  bool isSilent(Millis time = kSilence)
  {
    Frame f;
    const Got got = read(f, time);
    EXPECT_NE(got, Got::Message) << "an unexpected frame";
    return got == Got::Nothing;
  }

 private:
  Conn conn_;
};

using SbePeer = SbePeerOver<TcpConnection>;

}  // namespace lrvx::venue::test
