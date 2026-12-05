/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The primitives a Hyperliquid signature is made of: Keccak-256, secp256k1
// ECDSA with a recoverable signature, and the msgpack encoding of an action.
// Hyperliquid signs like an Ethereum wallet, so these are the Ethereum
// definitions, not the NIST ones: Keccak-256 is the original Keccak padding
// (not SHA3-256), and the signature is (r, s, v) with v = 27 + recovery id.

namespace lrvx::hl
{

using Bytes32 = std::array<uint8_t, 32>;

// Keccak-256 of data.
Bytes32 keccak256(std::span<const uint8_t> data);
Bytes32 keccak256(std::string_view data);

// Lowercase hex of data, with a leading "0x".
std::string toHex(std::span<const uint8_t> data);

// Hex of data as an integer: "0x", then the digits with leading zeros
// dropped ("0x0" for zero). r and s go on the wire in this form.
std::string toQuantityHex(std::span<const uint8_t> data);

// Bytes of a hex string, with or without a leading "0x", either case.
// nullopt on an odd number of digits or a character that is not a hex digit.
std::optional<std::vector<uint8_t>> fromHex(std::string_view hex);

struct RecoverableSignature
{
  Bytes32 r{};
  Bytes32 s{};
  int v{0};  // 27 or 28
};

// ECDSA over secp256k1 of a 32-byte digest. The nonce is the deterministic
// one of RFC 6979 with HMAC-SHA256, so the same key and digest always give
// the same signature, the one an Ethereum wallet gives. s is normalised to
// the lower half of the curve order (EIP-2), with v flipped to match.
// nullopt when privateKey is zero or not below the curve order.
std::optional<RecoverableSignature> signDigest(const Bytes32& digest, const Bytes32& privateKey);

// The Ethereum address of a private key: "0x" and the last 20 bytes of the
// Keccak-256 of the uncompressed public key, lowercase. nullopt on a key
// signDigest would refuse, or on text that is not 32 bytes of hex.
std::optional<std::string> addressOf(const Bytes32& privateKey);
std::optional<std::string> addressOfPrivateKeyHex(std::string_view privateKeyHex);

// The address whose key produced sig over digest, lowercase with "0x".
// nullopt when the signature does not recover to a point on the curve.
std::optional<std::string> recoverAddress(const Bytes32& digest, const RecoverableSignature& sig);

// msgpack encoding of a JSON document, byte for byte as the venue hashes it:
//  - object keys stay in document order;
//  - an integer takes the shortest encoding that holds it (fixint, uint8/16/
//    32/64 for non-negative values, int8/16/32/64 for negative ones);
//  - a string is fixstr / str8 / str16 / str32 by its UTF-8 length;
//  - a number written with a fraction or an exponent is a float64;
//  - true, false and null are their one-byte forms.
// nullopt, with the reason in err when it is given, on text that is not JSON.
std::optional<std::vector<uint8_t>> msgpackFromJson(std::string_view json,
                                                    std::string* err = nullptr);

namespace detail
{
// Exactly 64 hex digits, with or without "0x", into out, without passing the
// key through a heap buffer. On false out is zeroed. Says nothing about
// whether the value is a usable key.
bool privateKeyFromHex(std::string_view hex, Bytes32& out) noexcept;

// Overwrites memory that held a key or a nonce in a way the optimiser keeps.
void cleanse(void* p, size_t n) noexcept;

// The calling thread's OpenSSL error queue, which every function above leaves
// as it found it: whether it holds no entry, and emptying it. For tests,
// which then need no OpenSSL headers or import library of their own.
bool openSslErrorQueueEmpty() noexcept;
void clearOpenSslErrorQueue() noexcept;
}  // namespace detail

}  // namespace lrvx::hl
