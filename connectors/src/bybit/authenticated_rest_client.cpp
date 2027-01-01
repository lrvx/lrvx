/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/bybit/authenticated_rest_client.h"

#include <openssl/hmac.h>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace lrvx
{

AuthenticatedRestClient::AuthenticatedRestClient(std::string apiKey, std::string apiSecret,
                                                 std::string endpoint, ITransport* transport)
    : _apiKey(std::move(apiKey)),
      _apiSecret(std::move(apiSecret)),
      _endpoint(std::move(endpoint)),
      _transport(transport)
{
}

namespace
{
constexpr std::string_view kRecvWindow{"10000"};
}

AuthenticatedRestClient::Signed AuthenticatedRestClient::sign(std::string_view payload) const
{
  using namespace std::chrono;

  Signed s;
  s.timestamp =
      std::to_string(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());

  std::string toSign;
  toSign.reserve(s.timestamp.size() + _apiKey.size() + kRecvWindow.size() + payload.size());
  toSign.append(s.timestamp).append(_apiKey).append(kRecvWindow).append(payload);

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int hashLen = 0;
  HMAC(EVP_sha256(), _apiSecret.data(), static_cast<int>(_apiSecret.size()),
       reinterpret_cast<const unsigned char*>(toSign.data()), toSign.size(), hash, &hashLen);

  char hex[EVP_MAX_MD_SIZE * 2 + 1];
  for (unsigned i = 0; i < hashLen; ++i)
  {
    std::snprintf(hex + i * 2, 3, "%02x", hash[i]);
  }
  s.signature.assign(hex, hashLen * 2);
  return s;
}

std::vector<std::pair<std::string_view, std::string_view>> AuthenticatedRestClient::headers(
    const Signed& s) const
{
  return {{"Content-Type", "application/json"}, {"X-BAPI-API-KEY", _apiKey},
          {"X-BAPI-SIGN", s.signature},         {"X-BAPI-SIGN-TYPE", "2"},
          {"X-BAPI-TIMESTAMP", s.timestamp},    {"X-BAPI-RECV-WINDOW", kRecvWindow}};
}

void AuthenticatedRestClient::post(std::string_view path, std::string_view body,
                                   MoveOnlyFunction<void(std::string_view)> onSuccess,
                                   MoveOnlyFunction<void(std::string_view)> onError)
{
  const Signed s = sign(body);
  std::string url = _endpoint;
  url.append(path);
  _transport->post(url, body, headers(s), std::move(onSuccess), std::move(onError));
}

void AuthenticatedRestClient::get(std::string_view path, std::string_view query,
                                  MoveOnlyFunction<void(std::string_view)> onSuccess,
                                  MoveOnlyFunction<void(std::string_view)> onError)
{
  const Signed s = sign(query);
  std::string url = _endpoint;
  url.append(path).append("?").append(query);
  _transport->get(url, headers(s), std::move(onSuccess), std::move(onError));
}

}  // namespace lrvx
