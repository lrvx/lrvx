/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/bitget/authenticated_rest_client.h"

#include <openssl/hmac.h>

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

namespace lrvx
{

static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(const unsigned char* data, size_t len)
{
  std::string out((len + 2) / 3 * 4, '=');
  size_t out_idx = 0;
  for (size_t i = 0; i < len; i += 3)
  {
    int val =
        (data[i] << 16) + ((i + 1 < len ? data[i + 1] : 0) << 8) + (i + 2 < len ? data[i + 2] : 0);
    out[out_idx++] = b64_table[(val >> 18) & 0x3F];
    out[out_idx++] = b64_table[(val >> 12) & 0x3F];
    out[out_idx++] = b64_table[(val >> 6) & 0x3F];
    out[out_idx++] = b64_table[val & 0x3F];
  }

  // padding correction
  size_t mod = len % 3;
  if (mod)
  {
    out[out.size() - (3 - mod)] = '=';
  }
  if (mod == 1)
  {
    out[out.size() - 2] = '=';
  }
  return out;
}

BitgetAuthenticatedRestClient::BitgetAuthenticatedRestClient(std::string apiKey,
                                                             std::string apiSecret,
                                                             std::string passphrase,
                                                             std::string endpoint,
                                                             ITransport* transport)
    : _apiKey(std::move(apiKey)),
      _apiSecret(std::move(apiSecret)),
      _passphrase(std::move(passphrase)),
      _endpoint(std::move(endpoint)),
      _transport(transport)
{
}

BitgetAuthenticatedRestClient::Signed BitgetAuthenticatedRestClient::sign(
    std::string_view method, std::string_view target, std::string_view body) const
{
  using namespace std::chrono;

  Signed s;
  s.timestamp =
      std::to_string(duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());

  std::string toSign;
  toSign.reserve(s.timestamp.size() + method.size() + target.size() + body.size());
  toSign.append(s.timestamp).append(method).append(target).append(body);

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int hashLen = 0;
  HMAC(EVP_sha256(), _apiSecret.data(), static_cast<int>(_apiSecret.size()),
       reinterpret_cast<const unsigned char*>(toSign.data()), toSign.size(), hash, &hashLen);

  s.signature = base64_encode(hash, hashLen);
  return s;
}

std::vector<std::pair<std::string_view, std::string_view>> BitgetAuthenticatedRestClient::headers(
    const Signed& s) const
{
  return {{"Content-Type", "application/json"},
          {"ACCESS-KEY", _apiKey},
          {"ACCESS-SIGN", s.signature},
          {"ACCESS-TIMESTAMP", s.timestamp},
          {"ACCESS-PASSPHRASE", _passphrase}};
}

void BitgetAuthenticatedRestClient::post(std::string_view path, std::string_view body,
                                         MoveOnlyFunction<void(std::string_view)> onSuccess,
                                         MoveOnlyFunction<void(std::string_view)> onError)
{
  const Signed s = sign("POST", path, body);
  std::string url = _endpoint;
  url.append(path);
  _transport->post(url, body, headers(s), std::move(onSuccess), std::move(onError));
}

void BitgetAuthenticatedRestClient::get(std::string_view path, std::string_view query,
                                        MoveOnlyFunction<void(std::string_view)> onSuccess,
                                        MoveOnlyFunction<void(std::string_view)> onError)
{
  std::string target(path);
  target.append("?").append(query);
  const Signed s = sign("GET", target, {});
  _transport->get(_endpoint + target, headers(s), std::move(onSuccess), std::move(onError));
}

}  // namespace lrvx
