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

#include <lrvx/log/abstract_logger.h>
#include <lrvx/net/abstract_transport.h>
#include <lrvx/net/abstract_websocket_client.h>

#include <chrono>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <typeinfo>

namespace lrvx::hl
{

// Decodes base64 text holding a raw DEFLATE stream (RFC 1951, no zlib or gzip
// header), as the compressed channels carry. nullopt when the text is not
// base64, the stream does not inflate, or the output would exceed maxBytes.
std::optional<std::string> inflateBase64(std::string_view base64, size_t maxBytes = 64u << 20);

// True for the error a post fails with when no open connection carried it:
// not connected or stopped when posted, or closed before the answer came. An
// info request that failed so can be retried once the connection is open.
bool isConnectionError(std::string_view error) noexcept;

// A subscription to one websocket feed: the feed's parameters and the type
// its messages decode into. The structs live in hl_ws_subscriptions.h.
//
// channel is the "channel" value of the feed's messages, which is not always
// the subscription type (userEvents arrives on "user"). A message names only
// its channel, so subscriptions on one channel are told apart by key();
// keyOf() derives the same key from a decoded message. An empty key() matches
// every message of the channel. compressed marks a feed whose data goes
// through inflateBase64 before JSON decoding.
template <typename S>
concept Subscription = requires(const S& s, const typename S::Data& data) {
  typename S::Data;
  { S::channel } -> std::convertible_to<std::string_view>;
  { S::compressed } -> std::convertible_to<bool>;
  { s.json() } -> std::convertible_to<std::string>;
  { s.key() } -> std::convertible_to<std::string>;
  { S::keyOf(data) } -> std::convertible_to<std::string>;
};

using SubscriptionId = uint64_t;

struct WsClientConfig
{
  // The venue closes a connection that sends nothing for 60 s.
  std::chrono::milliseconds pingInterval{20000};
  std::chrono::milliseconds postTimeout{10000};
  // The venue's limit on posts in flight; a post beyond it fails locally.
  size_t maxInflightPosts{100};
};

// One websocket connection to the venue: typed subscriptions, and info and
// exchange requests posted over the socket.
//
// Every live subscription is sent again, in subscribe order, each time the
// connection opens. Time-series feeds answer with an isSnapshot message,
// delivered like any other. Subscription acks are ignored.
//
// The venue answers a request it cannot read on channel "error", echoing the
// request. A post whose "id" matches the echo fails with the venue's text. A
// subscribe whose object matches is reported to the onError of its holders
// and stays registered. Other errors are logged.
//
// Subscription objects are compared as JSON values: spacing, key order and
// number spelling do not matter. Equal objects share one venue subscription.
//
// pollTimers() may be called from any thread; the client's timer calls it
// about once a second. A ping goes out every pingInterval whether or not
// pongs arrive. A post that cannot be sent fails before postInfo/postAction
// returns. A close fails every post in flight; posts are never resent. Ids
// are never reused.
//
// Handlers run on the socket's delivery thread, one message at a time.
// subscribe(), unsubscribe() and the posts may be called from any thread,
// including from a handler.
class WsClient
{
 public:
  template <typename T>
  using Callback = std::function<void(Result<T>)>;

  // data is the message's "data" element, valid only during the call.
  using RawHandler = std::function<void(simdjson::dom::element data)>;
  // Gets a message that did not decode (the error, the data as JSON), or the
  // venue's refusal of the subscription (its text, the subscription JSON).
  using ErrorHandler = std::function<void(std::string_view error, std::string_view data)>;

  WsClient(std::unique_ptr<IWebSocketClient> socket, std::shared_ptr<ILogger> logger,
           WsClientConfig config = {});
  ~WsClient();

  WsClient(const WsClient&) = delete;
  WsClient& operator=(const WsClient&) = delete;

  // Subscriptions made before start() are sent when the connection opens.
  void start();
  // Fails every post in flight and returns once no handler is running.
  // Called from a handler, it requests the stop and returns at once.
  void stop();

  // True from stop() until the next start().
  bool stopping() const noexcept;

  // Lets a handler that waits on the thread calling stop() be released. The
  // listener runs on that thread once per stop() (the destructor's included),
  // after stopping() is true and before stop() waits for handlers, outside
  // the client's locks; it must not call stop(). Returns an id, never 0. A
  // listener removed during a concurrent stop() may still run once.
  uint64_t addStopListener(std::function<void()> listener);
  void removeStopListener(uint64_t id);

  bool connected() const noexcept;

  // Set before start(). onConnected runs after the subscriptions are sent
  // again, with connected() true; onDisconnected runs with it false.
  void onConnected(std::function<void()> cb);
  void onDisconnected(std::function<void(int code, std::string_view reason)> cb);

  // Runs on the delivery thread on each open, after onConnected, outside the
  // client's locks. Returns an id, never 0. A removed listener may still be
  // running for an open already in progress.
  uint64_t addConnectListener(std::function<void()> listener);
  void removeConnectListener(uint64_t id);

  // A channel is decoded once, so all its subscriptions must share one type
  // S. Returns 0, sends nothing and logs a warning for a second type on the
  // channel, or for an empty-key subscription on a channel already holding a
  // different empty-key object: their messages could not be told apart.
  template <Subscription S>
  SubscriptionId subscribe(const S& subscription,
                           std::function<void(const typename S::Data&)> onData,
                           ErrorHandler onError = {})
  {
    using Data = typename S::Data;
    Entry entry;
    entry.subscriptionJson = subscription.json();
    entry.channel = std::string{std::string_view{S::channel}};
    entry.key = subscription.key();
    entry.compressed = S::compressed;
    entry.dataType = &typeid(Data);
    entry.decode = [](simdjson::dom::element e, std::string& err) -> std::shared_ptr<const void>
    {
      auto value = std::make_shared<Data>();
      if (!hl::decode(e, *value, err))
      {
        return nullptr;
      }
      return value;
    };
    entry.keyOf = [](const void* data)
    {
      return std::string{S::keyOf(*static_cast<const Data*>(data))};
    };
    entry.deliver = [onData = std::move(onData)](const void* data)
    {
      onData(*static_cast<const Data*>(data));
    };
    entry.onError = std::move(onError);
    return addSubscription(std::move(entry));
  }

  // For a feed the typed set does not cover. An empty key receives every
  // message of the channel, and keyOf may then be empty. For a compressed
  // feed the handler gets the inflated document.
  SubscriptionId subscribeRaw(std::string subscriptionJson, std::string channel, std::string key,
                              std::function<std::string(simdjson::dom::element)> keyOf,
                              RawHandler handler, bool compressed = false);

  // The venue is told only when the last holder of the subscription object
  // goes. Called from a handler, no handler call of this subscription begins
  // after it returns. Called from another thread, a delivery already under
  // way may still run; synchronise with the handler or call stop().
  void unsubscribe(SubscriptionId id);

  // Distinct subscription objects, compared as JSON values.
  size_t subscriptionCount() const;

  // payload and the answer are the bodies of the HTTP /info endpoint.
  void postInfo(std::string payload, Callback<std::string> cb);
  // payload is the complete signed body ({"action":...,"nonce":...,"signature":...}).
  void postAction(std::string payload, Callback<std::string> cb);

  // The post channel as a transport, so InfoClient and ExchangeClient run
  // over the socket: URLs ending in "/info" go to postInfo, "/exchange" to
  // postAction, anything else fails. Holds the client weakly: once the client
  // is gone a post fails, and a pending post gets at most one onError.
  std::shared_ptr<ITransport> postTransport();

  // Public so tests can feed frames without a live socket.
  void handleMessage(std::string_view frame);
  void handleOpen();
  void handleClose(int code, std::string_view reason);
  // Sends a due ping and fails posts that have waited longer than postTimeout.
  void pollTimers(std::chrono::steady_clock::time_point now);

  // A subscription with its types erased; public for the subscribe template.
  struct Entry
  {
    std::string subscriptionJson;
    std::string channel;
    std::string key;
    bool compressed{false};
    // nullptr for a raw subscription.
    const std::type_info* dataType{nullptr};
    // Returns nullptr and sets err when the data does not decode.
    std::function<std::shared_ptr<const void>(simdjson::dom::element, std::string& err)> decode;
    std::function<std::string(const void* data)> keyOf;
    std::function<void(const void* data)> deliver;
    // Raw subscriptions only.
    std::function<std::string(simdjson::dom::element)> rawKeyOf;
    RawHandler rawHandler;
    ErrorHandler onError;
  };

 private:
  SubscriptionId addSubscription(Entry entry);

  struct Impl;
  std::shared_ptr<Impl> _impl;
};

}  // namespace lrvx::hl
