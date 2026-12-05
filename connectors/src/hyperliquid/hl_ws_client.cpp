/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_ws_client.h"

#include <lrvx/util/concurrency/thread_body.h>

#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace lrvx::hl
{

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::string_view kRefusalPrefix = "Error parsing JSON into valid websocket request: ";
constexpr std::string_view kPostPrefix = R"({"method":"post","id":)";
constexpr std::string_view kPingFrame = R"({"method":"ping"})";
constexpr size_t kInflateChunk = 16u << 10;

constexpr std::string_view kErrorStopped = "websocket client is stopped";
constexpr std::string_view kErrorNotConnected = "websocket is not connected";
constexpr std::string_view kErrorClosedBeforeAnswer = "websocket closed before the answer arrived";
constexpr std::string_view kErrorStoppedBeforeAnswer =
    "websocket client stopped before the answer arrived";

int base64Value(char c) noexcept
{
  if (c >= 'A' && c <= 'Z')
  {
    return c - 'A';
  }
  if (c >= 'a' && c <= 'z')
  {
    return c - 'a' + 26;
  }
  if (c >= '0' && c <= '9')
  {
    return c - '0' + 52;
  }
  if (c == '+')
  {
    return 62;
  }
  if (c == '/')
  {
    return 63;
  }
  return -1;
}

// Standard alphabet; the padding may be present or left out, but nothing
// else outside the alphabet is accepted, whitespace included.
bool decodeBase64(std::string_view text, std::string& out)
{
  size_t end = text.size();
  size_t padding = 0;
  while (end > 0 && text[end - 1] == '=' && padding < 2)
  {
    --end;
    ++padding;
  }
  if ((padding > 0 && text.size() % 4 != 0) || end % 4 == 1)
  {
    return false;
  }
  out.clear();
  out.reserve(end / 4 * 3 + 2);
  uint32_t acc = 0;
  int bits = 0;
  for (size_t i = 0; i < end; ++i)
  {
    const int v = base64Value(text[i]);
    if (v < 0)
    {
      return false;
    }
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8)
    {
      bits -= 8;
      out.push_back(static_cast<char>((acc >> bits) & 0xFFu));
      acc &= (1u << bits) - 1u;
    }
  }
  return true;
}

std::string subscriptionFrame(std::string_view method, std::string_view subscription)
{
  std::string frame = R"({"method":")";
  frame += method;
  frame += R"(","subscription":)";
  frame += subscription;
  frame += '}';
  return frame;
}

std::string postFrame(uint64_t id, std::string_view type, std::string_view payload)
{
  std::string frame{kPostPrefix};
  frame += std::to_string(id);
  frame += R"(,"request":{"type":")";
  frame += type;
  frame += R"(","payload":)";
  frame += payload;
  frame += "}}";
  return frame;
}

void appendQuoted(std::string& out, std::string_view text)
{
  out += '"';
  for (const char c : text)
  {
    if (c == '"' || c == '\\')
    {
      out += '\\';
      out += c;
    }
    else if (static_cast<unsigned char>(c) < 0x20)
    {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
      out += buf;
    }
    else
    {
      out += c;
    }
  }
  out += '"';
}

void appendCanonical(std::string& out, simdjson::dom::element e)
{
  switch (e.type())
  {
    case simdjson::dom::element_type::OBJECT:
    {
      std::vector<std::pair<std::string_view, std::string>> fields;
      for (const auto field : simdjson::dom::object(e))
      {
        std::string value;
        appendCanonical(value, field.value);
        fields.emplace_back(field.key, std::move(value));
      }
      std::sort(fields.begin(), fields.end());
      out += '{';
      for (size_t i = 0; i < fields.size(); ++i)
      {
        if (i > 0)
        {
          out += ',';
        }
        appendQuoted(out, fields[i].first);
        out += ':';
        out += fields[i].second;
      }
      out += '}';
      return;
    }
    case simdjson::dom::element_type::ARRAY:
    {
      out += '[';
      bool first = true;
      for (const auto item : simdjson::dom::array(e))
      {
        if (!first)
        {
          out += ',';
        }
        first = false;
        appendCanonical(out, item);
      }
      out += ']';
      return;
    }
    case simdjson::dom::element_type::STRING:
      appendQuoted(out, std::string_view(e));
      return;
    case simdjson::dom::element_type::INT64:
      out += std::to_string(int64_t(e));
      return;
    case simdjson::dom::element_type::UINT64:
      out += std::to_string(uint64_t(e));
      return;
    case simdjson::dom::element_type::DOUBLE:
    {
      // 1, 1.0 and 1e0 are one number.
      const double d = double(e);
      constexpr double kInt64Bound = 9223372036854775808.0;
      if (std::isfinite(d) && std::trunc(d) == d && d > -kInt64Bound && d < kInt64Bound)
      {
        out += std::to_string(static_cast<int64_t>(d));
        return;
      }
      char buf[32];
      std::snprintf(buf, sizeof buf, "%.17g", d);
      out += buf;
      return;
    }
    case simdjson::dom::element_type::BOOL:
      out += bool(e) ? "true" : "false";
      return;
    case simdjson::dom::element_type::NULL_VALUE:
      out += "null";
      return;
    default:
      out += simdjson::minify(e);
      return;
  }
}

// Spacing dropped, object keys sorted, numbers written by value. The venue
// reads subscription objects as values, so every text of one value, and the
// venue's echo of it, is one topic.
std::string canonicalJson(simdjson::dom::element e)
{
  std::string out;
  appendCanonical(out, e);
  return out;
}

std::string canonicalJson(std::string_view json)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (parser.parse(json.data(), json.size()).get(root) != simdjson::SUCCESS)
  {
    return std::string{json};
  }
  return canonicalJson(root);
}

// The id of a post frame this client built, read off the front of the text,
// for an echo that is not JSON because the payload handed to post was not.
std::optional<uint64_t> postIdOfOwnFrame(std::string_view text)
{
  if (!text.starts_with(kPostPrefix))
  {
    return std::nullopt;
  }
  text.remove_prefix(kPostPrefix.size());
  uint64_t id = 0;
  size_t digits = 0;
  while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9' && digits < 20)
  {
    id = id * 10 + static_cast<uint64_t>(text[digits] - '0');
    ++digits;
  }
  if (digits == 0 || digits >= text.size() || text[digits] != ',')
  {
    return std::nullopt;
  }
  return id;
}

bool sameType(const std::type_info* a, const std::type_info* b) noexcept
{
  if (a == nullptr || b == nullptr)
  {
    return a == b;
  }
  return *a == *b;
}

}  // namespace

bool isConnectionError(std::string_view error) noexcept
{
  return error == kErrorStopped || error == kErrorNotConnected ||
         error.starts_with(kErrorClosedBeforeAnswer) || error == kErrorStoppedBeforeAnswer;
}

std::optional<std::string> inflateBase64(std::string_view base64, size_t maxBytes)
{
  std::string compressed;
  if (!decodeBase64(base64, compressed) || compressed.empty() ||
      compressed.size() > std::numeric_limits<uInt>::max())
  {
    return std::nullopt;
  }

  z_stream zs{};
  if (inflateInit2(&zs, -15) != Z_OK)
  {
    return std::nullopt;
  }
  zs.next_in = reinterpret_cast<Bytef*>(compressed.data());
  zs.avail_in = static_cast<uInt>(compressed.size());

  // One byte of room past the limit tells "exactly maxBytes" from "more".
  const size_t limit = maxBytes == std::numeric_limits<size_t>::max() ? maxBytes : maxBytes + 1;
  std::string out;
  int ret = Z_OK;
  while (ret == Z_OK)
  {
    const size_t room = std::min(kInflateChunk, limit - out.size());
    if (room == 0)
    {
      break;
    }
    const size_t used = out.size();
    out.resize(used + room);
    zs.next_out = reinterpret_cast<Bytef*>(out.data() + used);
    zs.avail_out = static_cast<uInt>(room);
    ret = inflate(&zs, Z_NO_FLUSH);
    out.resize(used + room - zs.avail_out);
  }
  const bool trailing = zs.avail_in != 0;
  inflateEnd(&zs);

  if (ret != Z_STREAM_END || trailing || out.size() > maxBytes)
  {
    return std::nullopt;
  }
  return out;
}

struct WsClient::Impl
{
  struct Holder
  {
    SubscriptionId id{0};
    Entry entry;
    // The topic it holds (canonicalJson of its subscription object).
    std::string canonical;
    std::atomic<bool> alive{true};
  };
  using HolderList = std::vector<std::shared_ptr<Holder>>;

  struct Channel
  {
    const std::type_info* dataType{nullptr};
    bool compressed{false};
    // Replaced, never modified, so a message in delivery keeps the list it
    // started with while subscriptions change under it.
    std::shared_ptr<const HolderList> holders;
  };

  // One distinct subscription object, shared by all its holders.
  struct Topic
  {
    uint64_t seq{0};
    // The first holder's text, sent for subscribe and unsubscribe alike.
    std::string json;
    size_t holders{0};
  };

  struct Pending
  {
    Callback<std::string> cb;
    Clock::time_point sentAt;
  };
  using PendingMap = std::map<uint64_t, Pending>;

  class Transport;

  Impl(std::shared_ptr<ILogger> logger, WsClientConfig config)
      : logger(std::move(logger)), config(config)
  {
  }

  ~Impl()
  {
    if (timer.joinable())
    {
      if (timer.get_id() == std::this_thread::get_id())
      {
        timer.detach();
      }
      else
      {
        timer.join();
      }
    }
  }

  void warn(std::string_view msg) const
  {
    if (logger)
    {
      logger->warn(msg);
    }
  }

  void info(std::string_view msg) const
  {
    if (logger)
    {
      logger->info(msg);
    }
  }

  bool insideDelivery() const noexcept
  {
    return deliveryThread.load() == std::this_thread::get_id();
  }

  // Marks the calling thread as the one running handlers, so a stop() from a
  // handler knows not to wait for itself.
  class DeliveryScope
  {
   public:
    explicit DeliveryScope(Impl& impl)
        : _impl(impl), _previous(impl.deliveryThread.exchange(std::this_thread::get_id()))
    {
    }
    ~DeliveryScope() { _impl.deliveryThread.store(_previous); }
    DeliveryScope(const DeliveryScope&) = delete;
    DeliveryScope& operator=(const DeliveryScope&) = delete;

   private:
    Impl& _impl;
    std::thread::id _previous;
  };

  static void fail(PendingMap& posts, const std::string& error)
  {
    for (auto& [id, post] : posts)
    {
      if (post.cb)
      {
        post.cb(Result<std::string>{{}, error});
      }
    }
  }

  // Caller holds mutex.
  void sendLocked(const std::string& frame, std::string_view what)
  {
    if (!socket->send(frame))
    {
      std::string msg = "hyperliquid ws: send of ";
      msg += what;
      msg += " failed";
      warn(msg);
    }
  }

  void start(const std::shared_ptr<Impl>& self)
  {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (started)
      {
        return;
      }
      started = true;
      stopped.store(false);
    }
    startTimer(self);
    socket->start();
  }

  void stop()
  {
    const bool inside = insideDelivery();
    PendingMap failed;
    std::vector<std::function<void()>> listeners;
    {
      std::lock_guard<std::mutex> lock(mutex);
      stopped.store(true);
      started = false;
      connected.store(false);
      failed.swap(pending);
      listeners.reserve(stopListeners.size());
      for (const auto& [id, listener] : stopListeners)
      {
        listeners.push_back(listener);
      }
    }
    for (const auto& listener : listeners)
    {
      listener();
    }
    stopTimer();
    socket->stop();
    if (!inside)
    {
      std::lock_guard<std::mutex> wait(deliveryMutex);
    }
    fail(failed, std::string{kErrorStoppedBeforeAnswer});
  }

  void startTimer(const std::shared_ptr<Impl>& self)
  {
    std::thread previous;
    {
      std::lock_guard<std::mutex> lock(lifecycleMutex);
      uint64_t generation = 0;
      {
        std::lock_guard<std::mutex> timerLock(timerMutex);
        generation = ++timerGeneration;
      }
      previous = std::move(timer);
      // The thread co-owns the state: the last owner may be released from a
      // callback the timer itself runs.
      timer =
          makeThread("hl-ws-timer",
                     [self, generation]
                     {
                       std::unique_lock<std::mutex> lock(self->timerMutex);
                       while (!self->timerCv.wait_for(lock, std::chrono::seconds(1),
                                                      [&]
                                                      {
                                                        return self->timerGeneration != generation;
                                                      }))
                       {
                         lock.unlock();
                         self->pollTimers(Clock::now());
                         lock.lock();
                       }
                     });
    }
    joinOrDetach(previous);
  }

  void stopTimer()
  {
    std::thread running;
    {
      std::lock_guard<std::mutex> lock(lifecycleMutex);
      {
        std::lock_guard<std::mutex> timerLock(timerMutex);
        ++timerGeneration;
      }
      running = std::move(timer);
    }
    timerCv.notify_all();
    joinOrDetach(running);
  }

  static void joinOrDetach(std::thread& t)
  {
    if (!t.joinable())
    {
      return;
    }
    if (t.get_id() == std::this_thread::get_id())
    {
      t.detach();
    }
    else
    {
      t.join();
    }
  }

  SubscriptionId add(Entry entry)
  {
    std::string canonical = canonicalJson(entry.subscriptionJson);
    std::lock_guard<std::mutex> lock(mutex);

    auto channelIt = channels.find(entry.channel);
    if (channelIt != channels.end() && (!sameType(channelIt->second.dataType, entry.dataType) ||
                                        channelIt->second.compressed != entry.compressed))
    {
      warn("hyperliquid ws: channel " + entry.channel +
           " already carries another data type; subscription refused");
      return 0;
    }
    if (channelIt != channels.end() && entry.key.empty())
    {
      for (const auto& h : *channelIt->second.holders)
      {
        if (!h->entry.key.empty())
        {
          continue;
        }
        if (h->canonical != canonical)
        {
          warn("hyperliquid ws: channel " + entry.channel + " already carries " +
               h->entry.subscriptionJson +
               ", and its messages do not say which subscription they answer; " +
               entry.subscriptionJson + " refused");
          return 0;
        }
      }
    }

    auto holder = std::make_shared<Holder>();
    holder->id = nextSubscriptionId++;
    holder->entry = std::move(entry);
    holder->canonical = std::move(canonical);
    const Entry& e = holder->entry;

    if (channelIt == channels.end())
    {
      Channel channel;
      channel.dataType = e.dataType;
      channel.compressed = e.compressed;
      channel.holders = std::make_shared<const HolderList>(HolderList{holder});
      channels.emplace(e.channel, std::move(channel));
    }
    else
    {
      auto list = std::make_shared<HolderList>(*channelIt->second.holders);
      list->push_back(holder);
      channelIt->second.holders = std::move(list);
    }
    holders.emplace(holder->id, holder);

    auto [topicIt, inserted] = topics.try_emplace(holder->canonical);
    Topic& topic = topicIt->second;
    if (inserted)
    {
      topic.seq = nextTopicSeq++;
      topic.json = e.subscriptionJson;
      if (connected.load())
      {
        sendLocked(subscriptionFrame("subscribe", topic.json), "a subscribe");
      }
    }
    ++topic.holders;
    return holder->id;
  }

  void unsubscribe(SubscriptionId id)
  {
    // Released after the lock: a handler's captures may call back in when
    // they are destroyed.
    std::shared_ptr<Holder> removed;
    std::shared_ptr<const HolderList> oldList;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = holders.find(id);
      if (it == holders.end())
      {
        return;
      }
      removed = std::move(it->second);
      holders.erase(it);
      removed->alive.store(false);
      const Entry& e = removed->entry;

      if (auto channelIt = channels.find(e.channel); channelIt != channels.end())
      {
        oldList = channelIt->second.holders;
        auto list = std::make_shared<HolderList>();
        list->reserve(oldList->size());
        for (const auto& h : *oldList)
        {
          if (h != removed)
          {
            list->push_back(h);
          }
        }
        if (list->empty())
        {
          channels.erase(channelIt);
        }
        else
        {
          channelIt->second.holders = std::move(list);
        }
      }

      if (auto topicIt = topics.find(removed->canonical); topicIt != topics.end())
      {
        if (--topicIt->second.holders == 0)
        {
          const std::string json = std::move(topicIt->second.json);
          topics.erase(topicIt);
          if (connected.load())
          {
            sendLocked(subscriptionFrame("unsubscribe", json), "an unsubscribe");
          }
        }
      }
    }
  }

  size_t subscriptionCount() const
  {
    std::lock_guard<std::mutex> lock(mutex);
    return topics.size();
  }

  void post(std::string_view type, std::string payload, Callback<std::string> cb)
  {
    std::string error;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (stopped.load())
      {
        error = kErrorStopped;
      }
      else if (!connected.load())
      {
        error = kErrorNotConnected;
      }
      else if (pending.size() >= config.maxInflightPosts)
      {
        error = "too many post requests in flight (limit " +
                std::to_string(config.maxInflightPosts) + ")";
      }
      else
      {
        const uint64_t id = nextPostId++;
        const std::string frame = postFrame(id, type, payload);
        auto [it, inserted] = pending.emplace(id, Pending{std::move(cb), Clock::now()});
        if (socket->send(frame))
        {
          return;
        }
        cb = std::move(it->second.cb);
        pending.erase(it);
        error = "websocket send of the post request failed";
      }
    }
    if (cb)
    {
      cb(Result<std::string>{{}, std::move(error)});
    }
  }

  void pollTimers(Clock::time_point now)
  {
    PendingMap expired;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (connected.load() && now - lastPing >= config.pingInterval)
      {
        lastPing = now;
        sendLocked(std::string{kPingFrame}, "a ping");
      }
      for (auto it = pending.begin(); it != pending.end();)
      {
        if (now - it->second.sentAt > config.postTimeout)
        {
          expired.insert(pending.extract(it++));
        }
        else
        {
          ++it;
        }
      }
    }
    if (!expired.empty())
    {
      fail(expired,
           "post request timed out after " + std::to_string(config.postTimeout.count()) + " ms");
    }
  }

  void handleOpen()
  {
    if (stopped.load())
    {
      return;
    }
    std::lock_guard<std::mutex> delivery(deliveryMutex);
    DeliveryScope scope(*this);
    std::function<void()> cb;
    std::vector<std::function<void()>> listeners;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (stopped.load())
      {
        return;
      }
      connected.store(true);
      lastPing = Clock::now();
      std::vector<std::pair<uint64_t, const std::string*>> order;
      order.reserve(topics.size());
      for (const auto& [canonical, topic] : topics)
      {
        order.emplace_back(topic.seq, &topic.json);
      }
      std::sort(order.begin(), order.end());
      for (const auto& [seq, json] : order)
      {
        sendLocked(subscriptionFrame("subscribe", *json), "a subscribe");
      }
      cb = onConnected;
      listeners.reserve(connectListeners.size());
      for (const auto& [id, listener] : connectListeners)
      {
        listeners.push_back(listener);
      }
    }
    if (cb)
    {
      cb();
    }
    for (const auto& listener : listeners)
    {
      listener();
    }
  }

  void handleClose(int code, std::string_view reason)
  {
    if (stopped.load())
    {
      return;
    }
    std::lock_guard<std::mutex> delivery(deliveryMutex);
    DeliveryScope scope(*this);
    PendingMap failed;
    std::function<void(int, std::string_view)> cb;
    bool wasConnected = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (stopped.load())
      {
        return;
      }
      wasConnected = connected.exchange(false);
      failed.swap(pending);
      cb = onDisconnected;
    }
    if (!failed.empty())
    {
      std::string error{kErrorClosedBeforeAnswer};
      error += " (code ";
      error += std::to_string(code);
      if (!reason.empty())
      {
        error += ", ";
        error += reason;
      }
      error += ")";
      fail(failed, error);
    }
    if (wasConnected && cb)
    {
      cb(code, reason);
    }
  }

  void handleMessage(std::string_view frame)
  {
    if (stopped.load())
    {
      return;
    }
    std::lock_guard<std::mutex> delivery(deliveryMutex);
    DeliveryScope scope(*this);
    if (stopped.load())
    {
      return;
    }

    simdjson::dom::element root;
    simdjson::dom::object object;
    std::string_view channel;
    if (frame.empty() ||
        frameParser.parse(frame.data(), frame.size()).get(root) != simdjson::SUCCESS ||
        root.get(object) != simdjson::SUCCESS ||
        object.at_key("channel").get(channel) != simdjson::SUCCESS)
    {
      std::string msg = "hyperliquid ws: ignored a frame that is not a channel message: ";
      msg += frame.substr(0, 120);
      info(msg);
      return;
    }
    simdjson::dom::element data;
    const bool hasData = object.at_key("data").get(data) == simdjson::SUCCESS;

    if (channel == "subscriptionResponse" || channel == "pong")
    {
      return;
    }
    if (!hasData)
    {
      warn("hyperliquid ws: message without data on channel " + std::string{channel});
      return;
    }
    if (channel == "post")
    {
      handlePostAnswer(data);
    }
    else if (channel == "error")
    {
      handleVenueError(data);
    }
    else
    {
      deliver(channel, data);
    }
  }

  bool live(const Holder& h) const noexcept { return h.alive.load() && !stopped.load(); }

  void reportError(const HolderList& list, std::string_view error, std::string_view text)
  {
    for (const auto& h : list)
    {
      if (live(*h) && h->entry.onError)
      {
        h->entry.onError(error, text);
      }
    }
  }

  void deliver(std::string_view channelName, simdjson::dom::element data)
  {
    std::shared_ptr<const HolderList> list;
    const std::type_info* dataType = nullptr;
    bool compressed = false;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = channels.find(channelName);
      if (it == channels.end())
      {
        return;
      }
      list = it->second.holders;
      dataType = it->second.dataType;
      compressed = it->second.compressed;
    }
    if (list->empty())
    {
      return;
    }

    simdjson::dom::element value = data;
    if (compressed)
    {
      std::string_view base64;
      if (data.get(base64) != simdjson::SUCCESS)
      {
        reportError(*list, "compressed data is not a string", simdjson::minify(data));
        return;
      }
      const std::optional<std::string> text = inflateBase64(base64);
      if (!text)
      {
        reportError(*list, "compressed data is not base64 of a DEFLATE stream",
                    simdjson::minify(data));
        return;
      }
      if (inflatedParser.parse(*text).get(value) != simdjson::SUCCESS)
      {
        reportError(*list, "inflated data is not JSON", *text);
        return;
      }
    }

    if (dataType == nullptr)
    {
      for (const auto& h : *list)
      {
        if (!live(*h) || !h->entry.rawHandler)
        {
          continue;
        }
        if (h->entry.key.empty() || (h->entry.rawKeyOf && h->entry.rawKeyOf(value) == h->entry.key))
        {
          h->entry.rawHandler(value);
        }
      }
      return;
    }

    std::string err;
    const std::shared_ptr<const void> decoded = list->front()->entry.decode(value, err);
    if (!decoded)
    {
      if (err.empty())
      {
        err = "decode failed";
      }
      reportError(*list, err, simdjson::minify(value));
      return;
    }

    std::optional<std::string> key;
    for (const auto& h : *list)
    {
      if (!live(*h))
      {
        continue;
      }
      if (!h->entry.key.empty())
      {
        if (!key)
        {
          key = h->entry.keyOf(decoded.get());
        }
        if (*key != h->entry.key)
        {
          continue;
        }
      }
      h->entry.deliver(decoded.get());
    }
  }

  void handlePostAnswer(simdjson::dom::element data)
  {
    uint64_t id = 0;
    if (data.at_key("id").get(id) != simdjson::SUCCESS)
    {
      return;
    }

    Result<std::string> result;
    simdjson::dom::element response;
    std::string_view type;
    simdjson::dom::element payload;
    if (data.at_key("response").get(response) != simdjson::SUCCESS ||
        response.at_key("type").get(type) != simdjson::SUCCESS ||
        response.at_key("payload").get(payload) != simdjson::SUCCESS)
    {
      result.error = "malformed post answer";
    }
    else if (type == "info")
    {
      simdjson::dom::element body;
      if (payload.at_key("data").get(body) == simdjson::SUCCESS)
      {
        result.value = simdjson::minify(body);
      }
      else
      {
        result.error = "post answer of type info without payload.data";
      }
    }
    else if (type == "action")
    {
      result.value = simdjson::minify(payload);
    }
    else if (type == "error")
    {
      std::string_view text;
      if (payload.get(text) == simdjson::SUCCESS)
      {
        result.error = text.empty() ? std::string{"post request failed"} : std::string{text};
      }
      else
      {
        result.error = simdjson::minify(payload);
      }
    }
    else
    {
      result.error = "post answer of unknown type " + std::string{type};
    }

    complete(id, std::move(result));
  }

  void complete(uint64_t id, Result<std::string> result)
  {
    Callback<std::string> cb;
    {
      std::lock_guard<std::mutex> lock(mutex);
      auto it = pending.find(id);
      if (it == pending.end())
      {
        return;
      }
      cb = std::move(it->second.cb);
      pending.erase(it);
    }
    if (cb)
    {
      cb(std::move(result));
    }
  }

  void handleVenueError(simdjson::dom::element data)
  {
    std::string_view text;
    if (data.get(text) != simdjson::SUCCESS)
    {
      warn("hyperliquid ws: venue error " + simdjson::minify(data));
      return;
    }
    if (!text.starts_with(kRefusalPrefix))
    {
      warn("hyperliquid ws: venue error: " + std::string{text});
      return;
    }
    const std::string_view echo = text.substr(kRefusalPrefix.size());

    simdjson::dom::element request;
    if (echoParser.parse(echo.data(), echo.size()).get(request) != simdjson::SUCCESS)
    {
      if (const std::optional<uint64_t> id = postIdOfOwnFrame(echo))
      {
        complete(*id, Result<std::string>{{}, std::string{text}});
        return;
      }
      warn("hyperliquid ws: venue refused a request: " + std::string{text});
      return;
    }

    std::string_view method;
    if (request.at_key("method").get(method) == simdjson::SUCCESS)
    {
      uint64_t id = 0;
      simdjson::dom::element subscription;
      if (method == "post" && request.at_key("id").get(id) == simdjson::SUCCESS)
      {
        complete(id, Result<std::string>{{}, std::string{text}});
        return;
      }
      if (method == "subscribe" &&
          request.at_key("subscription").get(subscription) == simdjson::SUCCESS)
      {
        refuseSubscription(canonicalJson(subscription), text);
        return;
      }
    }
    warn("hyperliquid ws: venue refused a request: " + std::string{text});
  }

  void refuseSubscription(const std::string& canonical, std::string_view text)
  {
    std::vector<std::shared_ptr<Holder>> refused;
    {
      std::lock_guard<std::mutex> lock(mutex);
      for (const auto& [id, h] : holders)
      {
        if (h->canonical == canonical)
        {
          refused.push_back(h);
        }
      }
    }
    if (refused.empty())
    {
      warn("hyperliquid ws: venue refused a subscription that is not ours: " + std::string{text});
      return;
    }
    for (const auto& h : refused)
    {
      if (live(*h) && h->entry.onError)
      {
        h->entry.onError(text, h->entry.subscriptionJson);
      }
    }
  }

  std::shared_ptr<ILogger> logger;
  WsClientConfig config;

  mutable std::mutex mutex;
  bool started{false};
  std::map<SubscriptionId, std::shared_ptr<Holder>> holders;
  std::map<std::string, Topic, std::less<>> topics;
  std::map<std::string, Channel, std::less<>> channels;
  SubscriptionId nextSubscriptionId{1};
  uint64_t nextTopicSeq{0};
  PendingMap pending;
  uint64_t nextPostId{1};
  Clock::time_point lastPing{};
  std::function<void()> onConnected;
  std::function<void(int, std::string_view)> onDisconnected;
  std::map<uint64_t, std::function<void()>> stopListeners;
  uint64_t nextStopListenerId{1};
  std::map<uint64_t, std::function<void()>> connectListeners;
  uint64_t nextConnectListenerId{1};

  std::atomic<bool> connected{false};
  std::atomic<bool> stopped{false};

  // Serialises message handling, so handlers run one message at a time and
  // stop() can wait for the one running.
  std::mutex deliveryMutex;
  std::atomic<std::thread::id> deliveryThread{};
  simdjson::dom::parser frameParser;
  simdjson::dom::parser inflatedParser;
  simdjson::dom::parser echoParser;

  std::mutex lifecycleMutex;
  std::mutex timerMutex;
  std::condition_variable timerCv;
  uint64_t timerGeneration{0};
  std::thread timer;

  // Last, so it is destroyed first: nothing it may still call into is gone
  // before it is.
  std::unique_ptr<IWebSocketClient> socket;
};

class WsClient::Impl::Transport : public ITransport
{
 public:
  explicit Transport(std::weak_ptr<Impl> impl) : _impl(std::move(impl)) {}

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>&,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    const std::shared_ptr<Impl> impl = _impl.lock();
    if (!impl)
    {
      onError("websocket client is gone");
      return;
    }
    std::string_view type;
    if (url.ends_with("/info"))
    {
      type = "info";
    }
    else if (url.ends_with("/exchange"))
    {
      type = "action";
    }
    else
    {
      onError("websocket post transport cannot serve " + std::string{url});
      return;
    }

    // Callback is copyable and the handlers are not.
    auto handlers = std::make_shared<std::pair<MoveOnlyFunction<void(std::string_view)>,
                                               MoveOnlyFunction<void(std::string_view)>>>(
        std::move(onSuccess), std::move(onError));
    impl->post(type, std::string{body},
               [handlers](Result<std::string> r)
               {
                 if (r.ok())
                 {
                   handlers->first(r.value);
                 }
                 else
                 {
                   handlers->second(r.error);
                 }
               });
  }

 private:
  std::weak_ptr<Impl> _impl;
};

WsClient::WsClient(std::unique_ptr<IWebSocketClient> socket, std::shared_ptr<ILogger> logger,
                   WsClientConfig config)
    : _impl(std::make_shared<Impl>(std::move(logger), config))
{
  _impl->socket = std::move(socket);
  // Weak, and locked for each callback: an owner may destroy the client from
  // one of its own handlers, and the state must outlive that callback.
  std::weak_ptr<Impl> weak = _impl;
  _impl->socket->onOpen(
      [weak]
      {
        if (auto impl = weak.lock())
        {
          impl->handleOpen();
        }
      });
  _impl->socket->onMessage(
      [weak](std::string_view frame)
      {
        if (auto impl = weak.lock())
        {
          impl->handleMessage(frame);
        }
      });
  _impl->socket->onClose(
      [weak](int code, std::string_view reason)
      {
        if (auto impl = weak.lock())
        {
          impl->handleClose(code, reason);
        }
      });
}

WsClient::~WsClient()
{
  if (!_impl)
  {
    return;
  }
  _impl->stop();
  std::map<SubscriptionId, std::shared_ptr<Impl::Holder>> holders;
  std::map<std::string, Impl::Channel, std::less<>> channels;
  std::function<void()> onConnected;
  std::function<void(int, std::string_view)> onDisconnected;
  {
    std::lock_guard<std::mutex> lock(_impl->mutex);
    holders.swap(_impl->holders);
    channels.swap(_impl->channels);
    _impl->topics.clear();
    onConnected.swap(_impl->onConnected);
    onDisconnected.swap(_impl->onDisconnected);
  }
  for (auto& [id, h] : holders)
  {
    h->alive.store(false);
  }
}

void WsClient::start() { _impl->start(_impl); }

void WsClient::stop()
{
  const std::shared_ptr<Impl> impl = _impl;
  impl->stop();
}

bool WsClient::stopping() const noexcept { return _impl->stopped.load(); }

uint64_t WsClient::addStopListener(std::function<void()> listener)
{
  std::lock_guard<std::mutex> lock(_impl->mutex);
  const uint64_t id = _impl->nextStopListenerId++;
  _impl->stopListeners.emplace(id, std::move(listener));
  return id;
}

void WsClient::removeStopListener(uint64_t id)
{
  // Destroyed after the lock is released: what it captured may own
  // something whose destructor calls into this client.
  std::function<void()> removed;
  {
    std::lock_guard<std::mutex> lock(_impl->mutex);
    const auto it = _impl->stopListeners.find(id);
    if (it == _impl->stopListeners.end())
    {
      return;
    }
    removed = std::move(it->second);
    _impl->stopListeners.erase(it);
  }
}

uint64_t WsClient::addConnectListener(std::function<void()> listener)
{
  std::lock_guard<std::mutex> lock(_impl->mutex);
  const uint64_t id = _impl->nextConnectListenerId++;
  _impl->connectListeners.emplace(id, std::move(listener));
  return id;
}

void WsClient::removeConnectListener(uint64_t id)
{
  std::function<void()> removed;
  {
    std::lock_guard<std::mutex> lock(_impl->mutex);
    const auto it = _impl->connectListeners.find(id);
    if (it == _impl->connectListeners.end())
    {
      return;
    }
    removed = std::move(it->second);
    _impl->connectListeners.erase(it);
  }
}

bool WsClient::connected() const noexcept { return _impl->connected.load(); }

void WsClient::onConnected(std::function<void()> cb)
{
  std::lock_guard<std::mutex> lock(_impl->mutex);
  _impl->onConnected = std::move(cb);
}

void WsClient::onDisconnected(std::function<void(int code, std::string_view reason)> cb)
{
  std::lock_guard<std::mutex> lock(_impl->mutex);
  _impl->onDisconnected = std::move(cb);
}

SubscriptionId WsClient::addSubscription(Entry entry) { return _impl->add(std::move(entry)); }

SubscriptionId WsClient::subscribeRaw(std::string subscriptionJson, std::string channel,
                                      std::string key,
                                      std::function<std::string(simdjson::dom::element)> keyOf,
                                      RawHandler handler, bool compressed)
{
  Entry entry;
  entry.subscriptionJson = std::move(subscriptionJson);
  entry.channel = std::move(channel);
  entry.key = std::move(key);
  entry.compressed = compressed;
  entry.dataType = nullptr;
  entry.rawKeyOf = std::move(keyOf);
  entry.rawHandler = std::move(handler);
  return _impl->add(std::move(entry));
}

void WsClient::unsubscribe(SubscriptionId id) { _impl->unsubscribe(id); }

size_t WsClient::subscriptionCount() const { return _impl->subscriptionCount(); }

void WsClient::postInfo(std::string payload, Callback<std::string> cb)
{
  _impl->post("info", std::move(payload), std::move(cb));
}

void WsClient::postAction(std::string payload, Callback<std::string> cb)
{
  _impl->post("action", std::move(payload), std::move(cb));
}

std::shared_ptr<ITransport> WsClient::postTransport()
{
  return std::make_shared<Impl::Transport>(_impl);
}

void WsClient::handleMessage(std::string_view frame)
{
  const std::shared_ptr<Impl> impl = _impl;
  impl->handleMessage(frame);
}

void WsClient::handleOpen()
{
  const std::shared_ptr<Impl> impl = _impl;
  impl->handleOpen();
}

void WsClient::handleClose(int code, std::string_view reason)
{
  const std::shared_ptr<Impl> impl = _impl;
  impl->handleClose(code, reason);
}

void WsClient::pollTimers(std::chrono::steady_clock::time_point now) { _impl->pollTimers(now); }

}  // namespace lrvx::hl
