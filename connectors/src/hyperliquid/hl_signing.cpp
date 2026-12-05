/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx-connectors/hyperliquid/hl_crypto.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"

#include <climits>
#include <cstring>
#include <utility>
#include <vector>

namespace lrvx::hl
{

namespace
{

// The key as 32 bytes for exactly as long as this object lives.
struct KeyBytes
{
  Bytes32 bytes{};
  bool ok{false};

  explicit KeyBytes(std::string_view hex) noexcept : ok(detail::privateKeyFromHex(hex, bytes)) {}
  ~KeyBytes() { detail::cleanse(bytes.data(), bytes.size()); }
  KeyBytes(const KeyBytes&) = delete;
  KeyBytes& operator=(const KeyBytes&) = delete;
};

void appendBigEndian(std::vector<uint8_t>& out, uint64_t v)
{
  for (int shift = 56; shift >= 0; shift -= 8)
  {
    out.push_back(static_cast<uint8_t>(v >> shift));
  }
}

Bytes32 wordOf(uint64_t v) noexcept
{
  Bytes32 w{};
  for (size_t i = 0; i < 8; ++i)
  {
    w[31 - i] = static_cast<uint8_t>(v >> (8 * i));
  }
  return w;
}

// Exactly 2 * n hex digits after an optional "0x".
bool fixedHex(std::string_view text, uint8_t* out, size_t n)
{
  const auto bytes = fromHex(text);
  if (!bytes || bytes->size() != n)
  {
    return false;
  }
  std::memcpy(out, bytes->data(), n);
  return true;
}

bool hasHexPrefix(std::string_view s) noexcept
{
  return s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
}

// Concatenation of 32-byte words, hashed as one EIP-712 encodeData.
class Words
{
 public:
  void add(const Bytes32& w) { _bytes.insert(_bytes.end(), w.begin(), w.end()); }
  void add(std::string_view text) { add(keccak256(text)); }
  Bytes32 hash() const { return keccak256(_bytes); }

 private:
  std::vector<uint8_t> _bytes;
};

// keccak256(0x19 0x01 || domainSeparator || structHash) under the domain both
// schemes use: version "1" and the zero verifying contract.
Bytes32 typedDataDigest(std::string_view domainName, const Bytes32& chainId,
                        const Bytes32& structHash)
{
  Words domain;
  domain.add("EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)");
  domain.add(domainName);
  domain.add(std::string_view("1"));
  domain.add(chainId);
  domain.add(Bytes32{});
  const Bytes32 separator = domain.hash();

  std::vector<uint8_t> preimage{0x19, 0x01};
  preimage.insert(preimage.end(), separator.begin(), separator.end());
  preimage.insert(preimage.end(), structHash.begin(), structHash.end());
  return keccak256(preimage);
}

std::optional<HlSig> signDigestAsSdk(const Bytes32& digest, const Bytes32& key)
{
  const auto sig = signDigest(digest, key);
  if (!sig)
  {
    return std::nullopt;
  }
  return HlSig{toQuantityHex(sig->r), toQuantityHex(sig->s), sig->v};
}

std::optional<HlSig> signL1WithKey(const Bytes32& key, std::string_view actionJson,
                                   uint64_t nonceMs, std::optional<std::string_view> vaultAddress,
                                   std::optional<uint64_t> expiresAfterMs, bool isMainnet)
{
  const auto connectionId = l1ActionHash(actionJson, nonceMs, vaultAddress, expiresAfterMs);
  if (!connectionId)
  {
    return std::nullopt;
  }
  Words agent;
  agent.add(std::string_view("Agent(string source,bytes32 connectionId)"));
  agent.add(std::string_view(isMainnet ? "a" : "b"));
  agent.add(*connectionId);
  return signDigestAsSdk(typedDataDigest("Exchange", wordOf(1337), agent.hash()), key);
}

// An unsigned integer as a 256-bit word: a JSON number, or a string of
// decimal digits. false when it is neither or does not fit in maxBytes.
bool unsignedWord(simdjson::dom::element e, size_t maxBytes, Bytes32& out)
{
  out.fill(0);
  switch (e.type())
  {
    case simdjson::dom::element_type::INT64:
    {
      const int64_t v = e.get_int64().value_unsafe();
      if (v < 0)
      {
        return false;
      }
      out = wordOf(static_cast<uint64_t>(v));
      break;
    }
    case simdjson::dom::element_type::UINT64:
      out = wordOf(e.get_uint64().value_unsafe());
      break;
    case simdjson::dom::element_type::STRING:
    {
      const std::string_view text = e.get_string().value_unsafe();
      if (text.empty())
      {
        return false;
      }
      for (const char c : text)
      {
        if (c < '0' || c > '9')
        {
          return false;
        }
        unsigned carry = static_cast<unsigned>(c - '0');
        for (size_t i = out.size(); i-- > 0;)
        {
          const unsigned v = out[i] * 10u + carry;
          out[i] = static_cast<uint8_t>(v & 0xff);
          carry = v >> 8;
        }
        if (carry != 0)
        {
          return false;
        }
      }
      break;
    }
    default:
      return false;
  }
  for (size_t i = 0; i < out.size() - maxBytes; ++i)
  {
    if (out[i] != 0)
    {
      return false;
    }
  }
  return true;
}

// One member of encodeData. The rules per type are those of TypedField.
bool encodeField(std::string_view type, simdjson::dom::element e, Words& words)
{
  if (type == "bool")
  {
    bool b = false;
    if (e.get(b) != simdjson::SUCCESS)
    {
      return false;
    }
    words.add(wordOf(b ? 1 : 0));
    return true;
  }
  if (type == "uint32" || type == "uint64" || type == "uint256")
  {
    const size_t maxBytes = type == "uint32" ? 4 : type == "uint64" ? 8 : 32;
    Bytes32 w;
    if (!unsignedWord(e, maxBytes, w))
    {
      return false;
    }
    words.add(w);
    return true;
  }

  std::string_view text;
  if (e.get(text) != simdjson::SUCCESS)
  {
    return false;
  }
  if (type == "string")
  {
    words.add(text);
    return true;
  }
  if (!hasHexPrefix(text))
  {
    return false;
  }
  if (type == "address")
  {
    Bytes32 w{};
    if (!fixedHex(text, w.data() + 12, 20))
    {
      return false;
    }
    words.add(w);
    return true;
  }
  if (type == "bytes32")
  {
    Bytes32 w{};
    if (!fixedHex(text, w.data(), 32))
    {
      return false;
    }
    words.add(w);
    return true;
  }
  if (type == "bytes")
  {
    const auto bytes = fromHex(text);
    if (!bytes)
    {
      return false;
    }
    words.add(keccak256(*bytes));
    return true;
  }
  return false;
}

// The member named key; when a key repeats, the last one wins.
bool member(simdjson::dom::object obj, std::string_view key, simdjson::dom::element& out)
{
  bool found = false;
  for (const simdjson::dom::key_value_pair kv : obj)
  {
    if (kv.key == key)
    {
      out = kv.value;
      found = true;
    }
  }
  return found;
}

// signatureChainId: hex digits with an optional "0x", any number of leading
// zeros, a value of at most 256 bits.
bool chainIdWord(simdjson::dom::element e, Bytes32& out)
{
  std::string_view text;
  if (e.get(text) != simdjson::SUCCESS)
  {
    return false;
  }
  if (hasHexPrefix(text))
  {
    text.remove_prefix(2);
  }
  if (text.empty())
  {
    return false;
  }
  while (text.size() > 64 && text.front() == '0')
  {
    text.remove_prefix(1);
  }
  if (text.size() > 64)
  {
    return false;
  }
  std::string padded(64 - text.size(), '0');
  padded.append(text);
  return fixedHex(padded, out.data(), 32);
}

std::optional<Bytes32> userSignedDigest(std::string_view actionJson, std::string_view primaryType,
                                        std::span<const TypedField> fields)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  simdjson::dom::object obj;
  if (parser.parse(actionJson.data(), actionJson.size()).get(root) != simdjson::SUCCESS ||
      root.get(obj) != simdjson::SUCCESS)
  {
    return std::nullopt;
  }

  simdjson::dom::element chainElement;
  Bytes32 chainId{};
  if (!member(obj, "signatureChainId", chainElement) || !chainIdWord(chainElement, chainId))
  {
    return std::nullopt;
  }

  std::string typeString(primaryType);
  typeString += '(';
  for (size_t i = 0; i < fields.size(); ++i)
  {
    if (i != 0)
    {
      typeString += ',';
    }
    typeString += fields[i].type;
    typeString += ' ';
    typeString += fields[i].name;
  }
  typeString += ')';

  Words message;
  message.add(std::string_view(typeString));
  for (const TypedField& field : fields)
  {
    simdjson::dom::element value;
    if (!member(obj, field.name, value) || !encodeField(field.type, value, message))
    {
      return std::nullopt;
    }
  }
  return typedDataDigest("HyperliquidSignTransaction", chainId, message.hash());
}

class LocalSigner final : public ISigner
{
 public:
  LocalSigner(const Bytes32& key, std::string address) : _key(key), _address(std::move(address)) {}

  ~LocalSigner() override { detail::cleanse(_key.data(), _key.size()); }

  LocalSigner(const LocalSigner&) = delete;
  LocalSigner& operator=(const LocalSigner&) = delete;

  std::string address() const override { return _address; }

  std::optional<HlSig> signL1(std::string_view actionJson, uint64_t nonceMs,
                              std::optional<std::string_view> vaultAddress,
                              std::optional<uint64_t> expiresAfterMs, bool isMainnet) override
  {
    return signL1WithKey(_key, actionJson, nonceMs, vaultAddress, expiresAfterMs, isMainnet);
  }

  std::optional<HlSig> signUserSigned(std::string_view actionJson, std::string_view primaryType,
                                      std::span<const TypedField> fields) override
  {
    const auto digest = userSignedDigest(actionJson, primaryType, fields);
    if (!digest)
    {
      return std::nullopt;
    }
    return signDigestAsSdk(*digest, _key);
  }

 private:
  Bytes32 _key;
  const std::string _address;
};

class DaemonSigner final : public ISigner
{
 public:
  explicit DaemonSigner(std::string privateKeyHex)
      : _privateKeyHex(std::move(privateKeyHex)),
        _address(addressOfPrivateKeyHex(_privateKeyHex).value_or(std::string()))
  {
  }

  ~DaemonSigner() override { detail::cleanse(_privateKeyHex.data(), _privateKeyHex.size()); }

  DaemonSigner(const DaemonSigner&) = delete;
  DaemonSigner& operator=(const DaemonSigner&) = delete;

  std::string address() const override { return _address; }

  std::optional<HlSig> signL1(std::string_view actionJson, uint64_t nonceMs,
                              std::optional<std::string_view> vaultAddress,
                              std::optional<uint64_t> expiresAfterMs, bool isMainnet) override
  {
    if (nonceMs > static_cast<uint64_t>(LLONG_MAX) ||
        (expiresAfterMs && *expiresAfterMs > static_cast<uint64_t>(LLONG_MAX)))
    {
      return std::nullopt;
    }
    HlSignParams p;
    // The address is spliced into the daemon's request as a JSON string, so
    // only text that is an address goes in.
    if (vaultAddress)
    {
      uint8_t raw[20];
      if (!fixedHex(*vaultAddress, raw, sizeof(raw)))
      {
        return std::nullopt;
      }
      p.activePoolJson = "\"" + std::string(*vaultAddress) + "\"";
    }
    p.actionJson = std::string(actionJson);
    p.nonceMs = static_cast<long long>(nonceMs);
    p.privateKeyHex = _privateKeyHex;
    p.isMainnet = isMainnet;
    if (expiresAfterMs)
    {
      p.expiresAfterMs = static_cast<long long>(*expiresAfterMs);
    }
    auto sig = hl_sign_with_sdk(p);
    detail::cleanse(p.privateKeyHex.data(), p.privateKeyHex.size());
    return sig;
  }

  std::optional<HlSig> signUserSigned(std::string_view, std::string_view,
                                      std::span<const TypedField>) override
  {
    return std::nullopt;
  }

 private:
  std::string _privateKeyHex;
  const std::string _address;
};

}  // namespace

std::optional<std::array<uint8_t, 32>> l1ActionHash(std::string_view actionJson, uint64_t nonceMs,
                                                    std::optional<std::string_view> vaultAddress,
                                                    std::optional<uint64_t> expiresAfterMs)
{
  auto data = msgpackFromJson(actionJson);
  if (!data)
  {
    return std::nullopt;
  }
  appendBigEndian(*data, nonceMs);
  if (vaultAddress)
  {
    uint8_t raw[20];
    if (!fixedHex(*vaultAddress, raw, sizeof(raw)))
    {
      return std::nullopt;
    }
    data->push_back(0x01);
    data->insert(data->end(), raw, raw + sizeof(raw));
  }
  else
  {
    data->push_back(0x00);
  }
  if (expiresAfterMs)
  {
    data->push_back(0x00);
    appendBigEndian(*data, *expiresAfterMs);
  }
  return keccak256(*data);
}

std::optional<HlSig> signL1Action(std::string_view privateKeyHex, std::string_view actionJson,
                                  uint64_t nonceMs, std::optional<std::string_view> vaultAddress,
                                  std::optional<uint64_t> expiresAfterMs, bool isMainnet)
{
  const KeyBytes key(privateKeyHex);
  if (!key.ok)
  {
    return std::nullopt;
  }
  return signL1WithKey(key.bytes, actionJson, nonceMs, vaultAddress, expiresAfterMs, isMainnet);
}

std::optional<HlSig> signUserSignedAction(std::string_view privateKeyHex,
                                          std::string_view actionJson, std::string_view primaryType,
                                          std::span<const TypedField> fields)
{
  const KeyBytes key(privateKeyHex);
  if (!key.ok)
  {
    return std::nullopt;
  }
  const auto digest = userSignedDigest(actionJson, primaryType, fields);
  if (!digest)
  {
    return std::nullopt;
  }
  return signDigestAsSdk(*digest, key.bytes);
}

std::shared_ptr<ISigner> makeLocalSigner(std::string_view privateKeyHex)
{
  const KeyBytes key(privateKeyHex);
  if (!key.ok)
  {
    return nullptr;
  }
  auto address = addressOf(key.bytes);
  if (!address)
  {
    return nullptr;
  }
  return std::make_shared<LocalSigner>(key.bytes, std::move(*address));
}

std::shared_ptr<ISigner> makeDaemonSigner(std::string privateKeyHex)
{
  return std::make_shared<DaemonSigner>(std::move(privateKeyHex));
}

}  // namespace lrvx::hl
