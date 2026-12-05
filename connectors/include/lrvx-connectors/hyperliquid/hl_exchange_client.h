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
#include "lrvx-connectors/hyperliquid/hl_signer.h"

#include <lrvx/net/abstract_transport.h>

#include <chrono>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace lrvx::hl
{

// Which of the venue's two signing schemes an action takes; see hl_signer.h.
enum class Signing
{
  L1,
  UserSigned,
};

// What an action needs to know about the request it is part of.
struct ActionContext
{
  bool isMainnet{true};
  // Chain id of the signing domain of a user-signed action, as the hex string
  // the action carries in "signatureChainId". The venue accepts any chain id
  // as long as the signature was made under the same one.
  std::string signatureChainId{"0x66eee"};
  // The request's nonce. A user-signed action repeats it inside the action
  // (as "nonce" or "time", depending on the action), and the two must match.
  uint64_t nonceMs{0};

  std::string_view hyperliquidChain() const noexcept { return isMainnet ? "Mainnet" : "Testnet"; }
};

// An action of the exchange endpoint: a struct holding its parameters, naming
// its signing scheme and the type its answer decodes into (Response), and
// writing the action JSON. Key order in that JSON is part of the signature, so
// json() is the one place it is decided. The actions live in hl_actions.h.
// Optional members:
//  - forbidsVault = true: an L1 action the venue accepts only for the account
//    itself; signedBody() refuses it when SendOptions carries a vault address.
//  - primaryType and fields(): the EIP-712 struct, required when user-signed.
//  - validate(): why the action cannot be sent, or nullopt when it can.
//    signedBody() runs it after the vault check and before signing.
template <typename A>
concept ExchangeAction = requires(const A& a, const ActionContext& ctx) {
  typename A::Response;
  { A::signing } -> std::convertible_to<Signing>;
  { a.json(ctx) } -> std::convertible_to<std::string>;
};

template <typename A>
constexpr bool forbidsVault() noexcept
{
  if constexpr (requires { A::forbidsVault; })
  {
    return A::forbidsVault;
  }
  else
  {
    return false;
  }
}

// The action's validate(), or nullopt when it has none.
template <typename A>
std::optional<std::string> validationError(const A& action)
{
  if constexpr (requires {
                  { action.validate() } -> std::convertible_to<std::optional<std::string>>;
                })
  {
    return action.validate();
  }
  else
  {
    return std::nullopt;
  }
}

template <typename A>
concept UserSignedAction = ExchangeAction<A> && requires {
  { A::primaryType } -> std::convertible_to<std::string_view>;
  { A::fields() } -> std::convertible_to<std::span<const TypedField>>;
};

// The answer to an action that returns nothing beyond success:
// {"status":"ok","response":{"type":"default"}}.
struct DefaultResponse
{
};

struct SendOptions
{
  // The vault or subaccount the action is for. L1 actions only: it is part of
  // what is signed. A user-signed action ignores it.
  std::optional<std::string> vaultAddress;
  // Unix time in milliseconds, not a duration, after which the venue rejects
  // the action. L1 actions only. An action rejected for a stale expiry costs
  // five times the usual address-based rate limit.
  std::optional<uint64_t> expiresAfterMs;
  // The nonce to send. Unset takes the next one from hl::nextNonceMs().
  std::optional<uint64_t> nonceMs;
};

// Decodes the venue's answer to an action. Every answer is wrapped:
// {"status":"ok","response":{"type":"...","data":{...}}} on success, decoded
// into R, or {"status":"err","response":"<text>"} when the whole action was
// refused, which becomes a Result with the venue's text as the error.
Result<DefaultResponse> decodeDefaultResponse(std::string_view text);

namespace detail
{
// The "response.data" element of a successful answer, or the error. The
// parser must outlive the element.
bool exchangeData(simdjson::dom::parser& parser, std::string_view text,
                  simdjson::dom::element& data, bool wantData, std::string& err);
}  // namespace detail

template <typename R>
Result<R> decodeExchangeResponse(std::string_view text)
{
  if constexpr (std::is_same_v<R, DefaultResponse>)
  {
    return decodeDefaultResponse(text);
  }
  else
  {
    Result<R> r;
    simdjson::dom::parser parser;
    simdjson::dom::element data;
    if (!detail::exchangeData(parser, text, data, true, r.error))
    {
      return r;
    }
    if (!decode(data, r.value, r.error))
    {
      r.value = R{};
    }
    return r;
  }
}

// Client of POST <apiUrl>/exchange: signs an action and sends it. The
// transport and the signer are injected, so the client runs over HTTPS or the
// websocket's post channel, with any signer, or offline against fakes.
class ExchangeClient
{
 public:
  template <typename T>
  using Callback = std::function<void(Result<T>)>;

  static constexpr std::chrono::milliseconds kDefaultTimeout{10000};

  // apiUrl is the base without the path, e.g. kMainnetApiUrl.
  ExchangeClient(std::shared_ptr<ITransport> transport, std::string_view apiUrl,
                 std::shared_ptr<ISigner> signer, bool isMainnet);

  const std::string& url() const noexcept { return _url; }
  bool isMainnet() const noexcept { return _isMainnet; }

  // Chain id put in "signatureChainId" of user-signed actions.
  void setSignatureChainId(std::string chainIdHex) { _signatureChainId = std::move(chainIdHex); }

  // The complete request body for an action: the action, the nonce, the
  // signature, and for an L1 action the vault address and expiry when given.
  // Result's error is set when signing failed. Public so the exact bytes that
  // would be sent can be inspected without sending them.
  template <ExchangeAction A>
  Result<std::string> signedBody(const A& action, const SendOptions& options = {}) const
  {
    if constexpr (!UserSignedAction<A>)
    {
      static_assert(A::signing == Signing::L1,
                    "a user-signed action must declare primaryType and fields()");
      if (forbidsVault<A>() && options.vaultAddress && !options.vaultAddress->empty())
      {
        return Result<std::string>{{}, "this action cannot be signed for a vault"};
      }
    }
    if (std::optional<std::string> problem = validationError(action))
    {
      return Result<std::string>{{}, std::move(*problem)};
    }
    ActionContext ctx = context(options);
    const std::string actionJson = action.json(ctx);
    if constexpr (UserSignedAction<A>)
    {
      return userSignedBody(actionJson, ctx.nonceMs, A::primaryType, A::fields());
    }
    else
    {
      return l1Body(actionJson, ctx.nonceMs, options);
    }
  }

  template <ExchangeAction A>
  void send(const A& action, Callback<typename A::Response> cb, const SendOptions& options = {})
  {
    Result<std::string> body = signedBody(action, options);
    if (!body)
    {
      cb(Result<typename A::Response>{{}, std::move(body.error)});
      return;
    }
    post(std::move(body.value),
         [cb = std::move(cb)](Result<std::string> raw)
         {
           if (!raw)
           {
             cb(Result<typename A::Response>{{}, std::move(raw.error)});
             return;
           }
           cb(decodeExchangeResponse<typename A::Response>(raw.value));
         });
  }

  // send, waiting up to timeout for the answer. Must not be called from the
  // transport's own callback thread.
  template <ExchangeAction A>
  Result<typename A::Response> call(const A& action, const SendOptions& options = {},
                                    std::chrono::milliseconds timeout = kDefaultTimeout)
  {
    Result<std::string> body = signedBody(action, options);
    if (!body)
    {
      return Result<typename A::Response>{{}, std::move(body.error)};
    }
    Result<std::string> raw = postAndWait(std::move(body.value), timeout);
    if (!raw)
    {
      return Result<typename A::Response>{{}, std::move(raw.error)};
    }
    return decodeExchangeResponse<typename A::Response>(raw.value);
  }

  // Posts an already signed body and hands back the response text.
  void post(std::string body, Callback<std::string> cb);
  Result<std::string> postAndWait(std::string body, std::chrono::milliseconds timeout);

 private:
  ActionContext context(const SendOptions& options) const;
  Result<std::string> l1Body(const std::string& actionJson, uint64_t nonceMs,
                             const SendOptions& options) const;
  Result<std::string> userSignedBody(const std::string& actionJson, uint64_t nonceMs,
                                     std::string_view primaryType,
                                     std::span<const TypedField> fields) const;

  std::shared_ptr<ITransport> _transport;
  std::string _url;
  std::shared_ptr<ISigner> _signer;
  bool _isMainnet{true};
  std::string _signatureChainId{"0x66eee"};
};

}  // namespace lrvx::hl
