/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"

#include "lrvx-connectors/hyperliquid/hl_blocking_call.h"

namespace lrvx::hl
{

namespace detail
{

bool exchangeData(simdjson::dom::parser& parser, std::string_view text,
                  simdjson::dom::element& data, bool wantData, std::string& err)
{
  simdjson::dom::element root;
  if (const auto code = parser.parse(text.data(), text.size()).get(root); code != simdjson::SUCCESS)
  {
    err = parseFailure(text, code);
    return false;
  }
  std::string_view status;
  if (root["status"].get(status) != simdjson::SUCCESS)
  {
    err = "no status in the answer: ";
    err.append(text.substr(0, 200));
    return false;
  }
  simdjson::dom::element response;
  const bool hasResponse = root["response"].get(response) == simdjson::SUCCESS;
  if (status != "ok")
  {
    // The venue puts the reason in "response" as a plain string. Anything
    // else there is passed on as its JSON text, so a refusal always carries
    // the venue's own words.
    std::string_view reason;
    if (hasResponse && response.get(reason) == simdjson::SUCCESS)
    {
      err.assign(reason);
    }
    else if (hasResponse)
    {
      err = simdjson::minify(response);
    }
    if (err.empty())
    {
      err = "status ";
      err.append(status);
    }
    return false;
  }
  if (!wantData)
  {
    return true;
  }
  if (!hasResponse || response["data"].get(data) != simdjson::SUCCESS)
  {
    err = "no response.data in the answer: ";
    err.append(text.substr(0, 200));
    return false;
  }
  return true;
}

}  // namespace detail

Result<DefaultResponse> decodeDefaultResponse(std::string_view text)
{
  Result<DefaultResponse> r;
  simdjson::dom::parser parser;
  simdjson::dom::element data;
  detail::exchangeData(parser, text, data, false, r.error);
  return r;
}

ExchangeClient::ExchangeClient(std::shared_ptr<ITransport> transport, std::string_view apiUrl,
                               std::shared_ptr<ISigner> signer, bool isMainnet)
    : _transport(std::move(transport)),
      _url(std::string{apiUrl} + "/exchange"),
      _signer(std::move(signer)),
      _isMainnet(isMainnet)
{
}

ActionContext ExchangeClient::context(const SendOptions& options) const
{
  ActionContext ctx;
  ctx.isMainnet = _isMainnet;
  ctx.signatureChainId = _signatureChainId;
  ctx.nonceMs = options.nonceMs ? *options.nonceMs : nextNonceMs();
  return ctx;
}

namespace
{

void appendSignature(std::string& body, const HlSig& sig)
{
  body += ",\"signature\":{\"r\":\"";
  body += sig.r;
  body += "\",\"s\":\"";
  body += sig.s;
  body += "\",\"v\":";
  body += std::to_string(sig.v);
  body += "}";
}

}  // namespace

Result<std::string> ExchangeClient::l1Body(const std::string& actionJson, uint64_t nonceMs,
                                           const SendOptions& options) const
{
  if (!_signer)
  {
    return Result<std::string>{{}, "no signer"};
  }
  // The vault address and the expiry go into both the signature and the body,
  // or into neither: the venue hashes them with the action to recover the
  // signer, so a body and a signature that disagree recover another address.
  const bool hasVault = options.vaultAddress && !options.vaultAddress->empty();
  const auto sig = _signer->signL1(
      actionJson, nonceMs,
      hasVault ? std::optional<std::string_view>{*options.vaultAddress} : std::nullopt,
      options.expiresAfterMs, _isMainnet);
  if (!sig)
  {
    return Result<std::string>{{}, "signing failed"};
  }

  std::string body;
  body.reserve(actionJson.size() + 320);
  body += "{\"action\":";
  body += actionJson;
  body += ",\"nonce\":";
  body += std::to_string(nonceMs);
  appendSignature(body, *sig);
  if (hasVault)
  {
    body += ",\"vaultAddress\":\"";
    appendEscaped(body, *options.vaultAddress);
    body += "\"";
  }
  if (options.expiresAfterMs)
  {
    body += ",\"expiresAfter\":";
    body += std::to_string(*options.expiresAfterMs);
  }
  body += "}";
  return Result<std::string>{std::move(body), {}};
}

Result<std::string> ExchangeClient::userSignedBody(const std::string& actionJson, uint64_t nonceMs,
                                                   std::string_view primaryType,
                                                   std::span<const TypedField> fields) const
{
  if (!_signer)
  {
    return Result<std::string>{{}, "no signer"};
  }
  const auto sig = _signer->signUserSigned(actionJson, primaryType, fields);
  if (!sig)
  {
    return Result<std::string>{{}, "signing failed"};
  }
  std::string body;
  body.reserve(actionJson.size() + 256);
  body += "{\"action\":";
  body += actionJson;
  body += ",\"nonce\":";
  body += std::to_string(nonceMs);
  appendSignature(body, *sig);
  body += "}";
  return Result<std::string>{std::move(body), {}};
}

void ExchangeClient::post(std::string body, Callback<std::string> cb)
{
  if (!_transport)
  {
    cb(Result<std::string>{{}, "no transport"});
    return;
  }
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

Result<std::string> ExchangeClient::postAndWait(std::string body, std::chrono::milliseconds timeout)
{
  return blockingCall<std::string>(
      [&](Callback<std::string> cb)
      {
        post(std::move(body), std::move(cb));
      },
      timeout);
}

}  // namespace lrvx::hl
