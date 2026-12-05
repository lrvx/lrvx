/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace lrvx::hl
{

struct HlSig
{
  std::string r, s;
  int v;
};

struct HlSignParams
{
  std::string actionJson;
  long long nonceMs;
  std::string privateKeyHex;
  bool isMainnet{true};

  std::optional<std::string> activePoolJson;
  std::optional<long long> expiresAfterMs;
};

std::optional<HlSig> hl_sign_with_sdk(const HlSignParams& p);

// Nonce for an L1 action: the wall clock in milliseconds, bumped past the
// last value this process handed out. The venue rejects a nonce it has
// already seen for the signer, so two actions signed in the same millisecond
// (from two threads, or from two signers in one process) need distinct
// values. Process-wide and lock-free; never returns the same value twice and
// never goes backwards.
uint64_t nextNonceMs();

// In-process signing. Hyperliquid has two signing schemes, and which one an
// action takes is a property of the action:
//  - an L1 action (orders, cancels, leverage, most of the exchange endpoint)
//    is hashed over its msgpack encoding with the nonce, the vault address and
//    the expiry, and the hash is signed as the connectionId of a phantom
//    "Agent" struct in the "Exchange" EIP-712 domain, chain id 1337. An API
//    wallet may sign these.
//  - a user-signed action (transfers, withdrawals, approvals) is signed as its
//    own EIP-712 struct, "HyperliquidTransaction:<Name>", in the
//    "HyperliquidSignTransaction" domain, with the chain id the action names
//    in signatureChainId. Only the account's own key may sign these.

// One field of an EIP-712 struct. type is one of "string", "address", "bool",
// "uint32", "uint64", "uint256", "bytes32", "bytes". In the action JSON an
// integer type takes a JSON number up to 2^64-1 or a decimal string (a wider
// JSON integer fails the whole document), "address" and "bytes32" a
// 0x-prefixed hex string of 20 and 32 bytes, "bytes" a 0x-prefixed hex string
// of any even length.
struct TypedField
{
  std::string_view name;
  std::string_view type;
};

// The hash an L1 action is signed under: keccak256 of msgpack(action), the
// nonce as 8 big-endian bytes, then 0x00 or 0x01 and the 20 vault address
// bytes, then, only when expiresAfterMs is given, 0x00 and it as 8 big-endian
// bytes. nullopt when actionJson is not JSON or vaultAddress is not an
// address.
std::optional<std::array<uint8_t, 32>> l1ActionHash(std::string_view actionJson, uint64_t nonceMs,
                                                    std::optional<std::string_view> vaultAddress,
                                                    std::optional<uint64_t> expiresAfterMs);

// Signs an L1 action. nullopt when the action cannot be hashed (see
// l1ActionHash) or privateKeyHex is not a usable key.
std::optional<HlSig> signL1Action(std::string_view privateKeyHex, std::string_view actionJson,
                                  uint64_t nonceMs, std::optional<std::string_view> vaultAddress,
                                  std::optional<uint64_t> expiresAfterMs, bool isMainnet);

// Signs a user-signed action. actionJson is the action as it will be posted:
// it must carry "signatureChainId" (hex, e.g. "0x66eee"), which becomes the
// chain id of the signing domain, and a value for every field. The chain id
// is hex digits with or without "0x", any number of leading zeros; a value
// wider than 256 bits, an empty one or a non-hex character gives nullopt.
// primaryType is the struct name, e.g. "HyperliquidTransaction:UsdSend", and
// fields are its members in order. nullopt when a field is missing from the
// action or its value does not fit the field's type.
std::optional<HlSig> signUserSignedAction(std::string_view privateKeyHex,
                                          std::string_view actionJson, std::string_view primaryType,
                                          std::span<const TypedField> fields);

// Who signs for a client. An executor or exchange client holds one of these
// instead of a key, so where the key lives is the embedding program's choice.
class ISigner
{
 public:
  virtual ~ISigner() = default;

  // The address the venue will recover from this signer's signatures,
  // lowercase with "0x"; empty when it is not known.
  virtual std::string address() const = 0;

  virtual std::optional<HlSig> signL1(std::string_view actionJson, uint64_t nonceMs,
                                      std::optional<std::string_view> vaultAddress,
                                      std::optional<uint64_t> expiresAfterMs, bool isMainnet) = 0;

  virtual std::optional<HlSig> signUserSigned(std::string_view actionJson,
                                              std::string_view primaryType,
                                              std::span<const TypedField> fields) = 0;
};

// Signs in this process with the given key. nullptr when privateKeyHex is not
// 32 bytes of hex or not a valid secp256k1 key.
std::shared_ptr<ISigner> makeLocalSigner(std::string_view privateKeyHex);

// Signs L1 actions through hl_signerd (hl_sign_with_sdk above), for a setup
// that keeps signing out of the trading process. The daemon speaks the L1
// scheme only, so signUserSigned returns nullopt. address() is derived from
// the key locally.
std::shared_ptr<ISigner> makeDaemonSigner(std::string privateKeyHex);

}  // namespace lrvx::hl
