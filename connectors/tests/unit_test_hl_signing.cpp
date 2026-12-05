/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * In-process Hyperliquid signing: the L1 action hash, the two signing
 * schemes, and the ISigner a client holds instead of a key.
 *
 * The venue recovers the signer from the signature, so a signature wrong in
 * any byte reads as a valid signature of some other account. Every vector
 * from the official SDK's tests is reproduced here, keys in the same order.
 * Where there is no such vector, the expected signature is the one over the
 * EIP-712 digest, which the tests rebuild from its definition.
 */

#include "lrvx-connectors/hyperliquid/hl_signer.h"

#include "lrvx-connectors/hyperliquid/hl_crypto.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using namespace lrvx::hl;

namespace
{

// The key of every vector from the official SDK's tests, and its address.
constexpr const char* kKey = "0x0123456789012345678901234567890123456789012345678901234567890123";
constexpr const char* kAddress = "0x14791697260e4c9a71f18484c9f997b308e59325";

constexpr const char* kOtherKey =
    "0x0000000000000000000000000000000000000000000000000000000000000001";
constexpr const char* kOtherAddress = "0x7e5f4552091a69125d5dfcb7b8c2659029395bdf";

constexpr const char* kVault = "0x1719884eb866cb12b2287399b15f7db5e7d775ea";

// Actions of the official SDK's test vectors. num is 1000 scaled by 1e8.
constexpr const char* kDummyAction = R"({"type":"dummy","num":100000000000})";

constexpr const char* kOrderIocAction =
    R"({"type":"order","orders":[{"a":4,"b":true,"p":"1670.1","s":"0.0147","r":false,)"
    R"("t":{"limit":{"tif":"Ioc"}}}],"grouping":"na"})";

constexpr const char* kOrderAction =
    R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,)"
    R"("t":{"limit":{"tif":"Gtc"}}}],"grouping":"na"})";

constexpr const char* kOrderWithCloidAction =
    R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,)"
    R"("t":{"limit":{"tif":"Gtc"}},"c":"0x00000000000000000000000000000001"}],"grouping":"na"})";

constexpr const char* kTpslOrderAction =
    R"({"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,)"
    R"("t":{"trigger":{"isMarket":true,"triggerPx":"103","tpsl":"sl"}}}],"grouping":"na"})";

constexpr const char* kCreateSubAccountAction = R"({"type":"createSubAccount","name":"example"})";

constexpr const char* kSubAccountTransferAction =
    R"({"type":"subAccountTransfer","subAccountUser":"0x1d9470d4b963f552e6f671a81619d395877bf409",)"
    R"("isDeposit":true,"usd":10})";

constexpr const char* kScheduleCancelAction = R"({"type":"scheduleCancel"})";
constexpr const char* kScheduleCancelWithTimeAction =
    R"({"type":"scheduleCancel","time":123456789})";

constexpr TypedField kUsdSendFields[] = {
    {"hyperliquidChain", "string"},
    {"destination", "string"},
    {"amount", "string"},
    {"time", "uint64"},
};
constexpr TypedField kUsdClassTransferFields[] = {
    {"hyperliquidChain", "string"},
    {"amount", "string"},
    {"toPerp", "bool"},
    {"nonce", "uint64"},
};
constexpr TypedField kApproveAgentFields[] = {
    {"hyperliquidChain", "string"},
    {"agentAddress", "address"},
    {"agentName", "string"},
    {"nonce", "uint64"},
};
constexpr TypedField kTokenDelegateFields[] = {
    {"hyperliquidChain", "string"}, {"validator", "address"}, {"wei", "uint64"},
    {"isUndelegate", "bool"},       {"nonce", "uint64"},
};

constexpr const char* kUsdSend = "HyperliquidTransaction:UsdSend";
constexpr const char* kWithdraw = "HyperliquidTransaction:Withdraw";
constexpr const char* kUsdClassTransfer = "HyperliquidTransaction:UsdClassTransfer";
constexpr const char* kApproveAgent = "HyperliquidTransaction:ApproveAgent";
constexpr const char* kTokenDelegate = "HyperliquidTransaction:TokenDelegate";

// A JSON object as an ordered list of members, the value already JSON, so a
// test can drop or replace one member and leave the rest as they were.
using Members = std::vector<std::pair<std::string, std::string>>;

std::string object(const Members& members)
{
  std::string out = "{";
  for (size_t i = 0; i < members.size(); ++i)
  {
    out += (i == 0 ? "\"" : ",\"") + members[i].first + "\":" + members[i].second;
  }
  return out + "}";
}

Members without(Members members, std::string_view key)
{
  const auto it = std::find_if(members.begin(), members.end(),
                               [key](const auto& m)
                               {
                                 return m.first == key;
                               });
  EXPECT_NE(it, members.end()) << "no member " << key;
  if (it != members.end())
  {
    members.erase(it);
  }
  return members;
}

Members with(Members members, std::string_view key, std::string_view value)
{
  const auto it = std::find_if(members.begin(), members.end(),
                               [key](const auto& m)
                               {
                                 return m.first == key;
                               });
  EXPECT_NE(it, members.end()) << "no member " << key;
  if (it != members.end())
  {
    it->second = std::string(value);
  }
  return members;
}

// The message of the official SDK's usdSend and withdraw vectors, with
// signatureChainId and hyperliquidChain added (testnet).
Members usdSendMembers()
{
  return {
      {"destination", "\"0x5e9ee1089755c3435139848e47e6635505d5a13a\""},
      {"amount", "\"1\""},
      {"time", "1687816341423"},
      {"signatureChainId", "\"0x66eee\""},
      {"hyperliquidChain", "\"Testnet\""},
  };
}

// usdClassTransfer, approveAgent and tokenDelegate actions, with
// signatureChainId and hyperliquidChain appended.
Members usdClassTransferMembers()
{
  return {
      {"type", "\"usdClassTransfer\""},
      {"amount", "\"100.5\""},
      {"toPerp", "true"},
      {"nonce", "1700000000000"},
      {"signatureChainId", "\"0x66eee\""},
      {"hyperliquidChain", "\"Mainnet\""},
  };
}

Members approveAgentMembers()
{
  return {
      {"type", "\"approveAgent\""},
      {"agentAddress", "\"0x7e5f4552091a69125d5dfcb7b8c2659029395bdf\""},
      {"agentName", "\"bot\""},
      {"nonce", "1700000000000"},
      {"signatureChainId", "\"0x66eee\""},
      {"hyperliquidChain", "\"Mainnet\""},
  };
}

Members tokenDelegateMembers()
{
  return {
      {"validator", "\"0x2b5ad5c4795c026514f8317c7a215e218dccd6cf\""},
      {"wei", "18446744073709551615"},
      {"isUndelegate", "false"},
      {"nonce", "1700000000000"},
      {"type", "\"tokenDelegate\""},
      {"signatureChainId", "\"0x66eee\""},
      {"hyperliquidChain", "\"Testnet\""},
  };
}

struct UserSignedCase
{
  const char* name;
  const char* primaryType;
  std::span<const TypedField> fields;
  Members members;
};

std::vector<UserSignedCase> userSignedCases()
{
  return {
      {"UsdSend", kUsdSend, kUsdSendFields, usdSendMembers()},
      {"UsdClassTransfer", kUsdClassTransfer, kUsdClassTransferFields, usdClassTransferMembers()},
      {"ApproveAgent", kApproveAgent, kApproveAgentFields, approveAgentMembers()},
      {"TokenDelegate", kTokenDelegate, kTokenDelegateFields, tokenDelegateMembers()},
  };
}

std::string hexOf(std::span<const uint8_t> data)
{
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  for (const uint8_t b : data)
  {
    out += kDigits[b >> 4];
    out += kDigits[b & 15];
  }
  return out;
}

int nibble(char c)
{
  if (c >= '0' && c <= '9')
  {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f')
  {
    return c - 'a' + 10;
  }
  ADD_FAILURE() << "bad hex digit: " << c;
  return 0;
}

std::vector<uint8_t> unhex(std::string_view hex)
{
  EXPECT_EQ(hex.size() % 2, 0u) << hex;
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
  {
    out.push_back(static_cast<uint8_t>(nibble(hex[i]) * 16 + nibble(hex[i + 1])));
  }
  return out;
}

// "0x" and up to 64 digits without leading zeros, as HlSig carries r and s.
Bytes32 b32FromQuantity(std::string_view quantity)
{
  EXPECT_EQ(quantity.substr(0, 2), "0x") << quantity;
  std::string digits(quantity.size() >= 2 ? quantity.substr(2) : quantity);
  EXPECT_LE(digits.size(), 64u) << quantity;
  digits.insert(0, 64 - std::min<size_t>(digits.size(), 64), '0');
  const std::vector<uint8_t> bytes = unhex(digits);
  Bytes32 out{};
  std::copy_n(bytes.begin(), std::min<size_t>(bytes.size(), out.size()), out.begin());
  return out;
}

Bytes32 keyBytes(std::string_view keyHex) { return b32FromQuantity(keyHex); }

void appendUint64(std::vector<uint8_t>& out, uint64_t v)
{
  for (int shift = 56; shift >= 0; shift -= 8)
  {
    out.push_back(static_cast<uint8_t>(v >> shift));
  }
}

// EIP-712 encodeData: one 32-byte word per member. Atomic values are
// left-padded to the word, a string is the Keccak of its bytes.
class Words
{
 public:
  Words& word(const Bytes32& w)
  {
    _bytes.insert(_bytes.end(), w.begin(), w.end());
    return *this;
  }

  Words& number(uint64_t v)
  {
    _bytes.insert(_bytes.end(), 24, 0x00);
    appendUint64(_bytes, v);
    return *this;
  }

  Words& boolean(bool v) { return number(v ? 1 : 0); }

  Words& text(std::string_view s) { return word(keccak256(s)); }

  Words& address(std::string_view hex40)
  {
    const std::vector<uint8_t> raw = unhex(hex40);
    EXPECT_EQ(raw.size(), 20u);
    _bytes.insert(_bytes.end(), 12, 0x00);
    _bytes.insert(_bytes.end(), raw.begin(), raw.end());
    return *this;
  }

  Bytes32 hash() const { return keccak256(_bytes); }

 private:
  std::vector<uint8_t> _bytes;
};

// keccak256(0x19 0x01 || domainSeparator || hashStruct(message)), with the
// domain both schemes use: version "1" and the zero verifying contract.
Bytes32 typedDataDigest(std::string_view domainName, uint64_t chainId, const Bytes32& structHash)
{
  const Bytes32 domain =
      Words()
          .text(
              "EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)")
          .text(domainName)
          .text("1")
          .number(chainId)
          .number(0)
          .hash();
  std::vector<uint8_t> preimage{0x19, 0x01};
  preimage.insert(preimage.end(), domain.begin(), domain.end());
  preimage.insert(preimage.end(), structHash.begin(), structHash.end());
  return keccak256(preimage);
}

// The digest of the phantom agent an L1 action is signed as.
Bytes32 agentDigest(const Bytes32& connectionId, bool isMainnet)
{
  const Bytes32 structHash = Words()
                                 .text("Agent(string source,bytes32 connectionId)")
                                 .text(isMainnet ? "a" : "b")
                                 .word(connectionId)
                                 .hash();
  return typedDataDigest("Exchange", 1337, structHash);
}

Bytes32 userSignedDigest(uint64_t chainId, const Bytes32& structHash)
{
  return typedDataDigest("HyperliquidSignTransaction", chainId, structHash);
}

std::string show(const std::optional<HlSig>& sig)
{
  if (!sig)
  {
    return "nullopt";
  }
  return sig->r + " " + sig->s + " " + std::to_string(sig->v);
}

std::string show(const std::optional<RecoverableSignature>& sig)
{
  if (!sig)
  {
    return "nullopt";
  }
  return toQuantityHex(sig->r) + " " + toQuantityHex(sig->s) + " " + std::to_string(sig->v);
}

std::string sdkSig(std::string_view r, std::string_view s, int v)
{
  return std::string(r) + " " + std::string(s) + " " + std::to_string(v);
}

std::optional<std::string> recoveredFrom(const Bytes32& digest, const std::optional<HlSig>& sig)
{
  if (!sig)
  {
    ADD_FAILURE() << "no signature to recover from";
    return std::nullopt;
  }
  RecoverableSignature raw;
  raw.r = b32FromQuantity(sig->r);
  raw.s = b32FromQuantity(sig->s);
  raw.v = sig->v;
  return recoverAddress(digest, raw);
}

std::string hashHex(std::string_view action, uint64_t nonce,
                    std::optional<std::string_view> vault = std::nullopt,
                    std::optional<uint64_t> expiresAfter = std::nullopt)
{
  const auto hash = l1ActionHash(action, nonce, vault, expiresAfter);
  return hash ? hexOf(*hash) : std::string("nullopt");
}

std::string signL1(std::string_view action, bool isMainnet,
                   std::optional<std::string_view> vault = std::nullopt, uint64_t nonce = 0,
                   std::optional<uint64_t> expiresAfter = std::nullopt)
{
  return show(signL1Action(kKey, action, nonce, vault, expiresAfter, isMainnet));
}

// Keys no signer may accept: not 32 bytes of hex, or not a secp256k1 scalar.
std::vector<std::string> unusableKeys()
{
  const std::string digits = "0123456789012345678901234567890123456789012345678901234567890123";
  return {
      "",
      "0x",
      "0x01",
      "1",
      "0x" + digits.substr(2),            // 31 bytes
      digits.substr(2),                   // 31 bytes
      "0x" + digits.substr(1),            // 63 digits
      "0x" + digits + "45",               // 33 bytes
      digits + "45",                      // 33 bytes
      "0x" + digits.substr(0, 63) + "g",  // not hex
      "0x" + digits.substr(0, 62) + " 3",
      " 0x" + digits,
      "0x" + digits + "\n",
      "0x" + std::string(64, '0'),
      "0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141",  // the group order
      "0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364142",
      "0x" + std::string(64, 'f'),
      "not a key",
  };
}

std::vector<std::string> malformedVaultAddresses()
{
  return {
      "",
      "0x",
      "0x1234",
      "0x1719884eb866cb12b2287399b15f7db5e7d775",      // 19 bytes
      "0x1719884eb866cb12b2287399b15f7db5e7d775ea00",  // 21 bytes
      "0x1719884eb866cb12b2287399b15f7db5e7d775e",     // 39 digits
      "0x1719884eb866cb12b2287399b15f7db5e7d775eg",    // not hex
      "0x1719884eb866cb12b2287399b15f7db5e7d775 a",
      " 0x1719884eb866cb12b2287399b15f7db5e7d775ea",
      "0x1719884eb866cb12b2287399b15f7db5e7d775ea ",
      "vault",
  };
}

}  // namespace

TEST(HlL1ActionHash, PhantomAgentConnectionIdMatchesTheSdk)
{
  EXPECT_EQ(hashHex(kOrderIocAction, 1677777606040ULL),
            "0fcbeda5ae3c4950a548021552a4fea2226858c4453571bf3f24ba017eac2908");
}

// The connectionIds under two of the official SDK's L1 vectors: no other hash
// gives their signatures.
TEST(HlL1ActionHash, HashesUnderTheSdkSignatures)
{
  EXPECT_EQ(hashHex(kDummyAction, 0),
            "f528daee6a0bd11407b483cfcd9a48c56884180b70ee86f124053e5fc1bf4d57");
  EXPECT_EQ(hashHex(kDummyAction, 0, kVault),
            "de9e09a7a3da45cc694096d4bfdcd89bc1b892d05497c5ecc1f56c335945184c");
}

TEST(HlL1ActionHash, IsKeccakOfThePackedActionNonceVaultAndExpiry)
{
  const std::vector<uint8_t> vaultBytes = unhex(std::string_view(kVault).substr(2));
  const uint64_t nonces[] = {0,
                             1,
                             255,
                             256,
                             0xffffffffULL,
                             0x100000000ULL,
                             1677777606040ULL,
                             0x0102030405060708ULL,
                             0xffffffffffffffffULL};
  const std::optional<uint64_t> expiries[] = {std::nullopt, 0, 1, 1700000060000ULL,
                                              0x0807060504030201ULL};
  for (const char* action : {kDummyAction, kOrderAction, kScheduleCancelAction})
  {
    const auto packed = msgpackFromJson(action);
    ASSERT_TRUE(packed.has_value());
    for (const uint64_t nonce : nonces)
    {
      for (const bool withVault : {false, true})
      {
        for (const auto& expiry : expiries)
        {
          std::vector<uint8_t> preimage = *packed;
          appendUint64(preimage, nonce);
          preimage.push_back(withVault ? 0x01 : 0x00);
          if (withVault)
          {
            preimage.insert(preimage.end(), vaultBytes.begin(), vaultBytes.end());
          }
          if (expiry)
          {
            preimage.push_back(0x00);
            appendUint64(preimage, *expiry);
          }
          const auto got = l1ActionHash(
              action, nonce, withVault ? std::optional<std::string_view>(kVault) : std::nullopt,
              expiry);
          ASSERT_TRUE(got.has_value());
          EXPECT_EQ(hexOf(*got), hexOf(keccak256(preimage)))
              << action << " nonce=" << nonce << " vault=" << withVault
              << " expiry=" << (expiry ? std::to_string(*expiry) : "none");
        }
      }
    }
  }
}

TEST(HlL1ActionHash, EveryNonceBitIsHashed)
{
  std::set<std::string> hashes;
  hashes.insert(hashHex(kDummyAction, 0));
  for (int bit = 0; bit < 64; ++bit)
  {
    hashes.insert(hashHex(kDummyAction, uint64_t{1} << bit));
  }
  EXPECT_EQ(hashes.size(), 65u);
  EXPECT_EQ(hashes.count("nullopt"), 0u);
}

TEST(HlL1ActionHash, TheVaultAddressIsHashed)
{
  const std::string none = hashHex(kDummyAction, 0);
  const std::string vault = hashHex(kDummyAction, 0, kVault);
  // The zero address is still a vault: flag 0x01 and twenty zero bytes.
  const std::string zero = hashHex(kDummyAction, 0, "0x0000000000000000000000000000000000000000");
  const std::string other = hashHex(kDummyAction, 0, "0x1719884eb866cb12b2287399b15f7db5e7d775eb");
  const std::string first = hashHex(kDummyAction, 0, "0x0719884eb866cb12b2287399b15f7db5e7d775ea");
  EXPECT_EQ(std::set<std::string>({none, vault, zero, other, first}).size(), 5u);
  EXPECT_NE(none, "nullopt");
}

// The address is hashed as its twenty bytes, with or without "0x"; how it was
// spelled does not reach the hash.
TEST(HlL1ActionHash, TheVaultAddressIsHashedAsBytes)
{
  const std::string lower = hashHex(kDummyAction, 0, kVault);
  EXPECT_EQ(lower, "de9e09a7a3da45cc694096d4bfdcd89bc1b892d05497c5ecc1f56c335945184c");
  EXPECT_EQ(hashHex(kDummyAction, 0, "0x1719884EB866CB12B2287399B15F7DB5E7D775EA"), lower);
  EXPECT_EQ(hashHex(kDummyAction, 0, "0x1719884eB866cb12b2287399b15f7dB5e7D775Ea"), lower);
  EXPECT_EQ(hashHex(kDummyAction, 0, "1719884eb866cb12b2287399b15f7db5e7d775ea"), lower);
}

// An expiry of zero is still an expiry: nine more bytes in the preimage.
TEST(HlL1ActionHash, TheExpiryIsHashedOnlyWhenGiven)
{
  const std::string none = hashHex(kDummyAction, 0);
  const std::string zero = hashHex(kDummyAction, 0, std::nullopt, 0);
  const std::string one = hashHex(kDummyAction, 0, std::nullopt, 1);
  const std::string later = hashHex(kDummyAction, 0, std::nullopt, 1700000060000ULL);
  const std::string high = hashHex(kDummyAction, 0, std::nullopt, uint64_t{1} << 63);
  EXPECT_EQ(std::set<std::string>({none, zero, one, later, high}).size(), 5u);
  EXPECT_NE(none, "nullopt");

  const std::string vaultNone = hashHex(kDummyAction, 0, kVault);
  const std::string vaultLater = hashHex(kDummyAction, 0, kVault, 1700000060000ULL);
  EXPECT_NE(vaultNone, vaultLater);
  EXPECT_NE(vaultLater, later);
}

// A nonce and an expiry are separate fields: swapping them is another hash.
TEST(HlL1ActionHash, NonceAndExpiryAreNotInterchangeable)
{
  EXPECT_NE(hashHex(kDummyAction, 5, std::nullopt, 9), hashHex(kDummyAction, 9, std::nullopt, 5));
}

TEST(HlL1ActionHash, TheActionIsHashedInItsKeyOrder)
{
  EXPECT_NE(hashHex(R"({"type":"dummy","num":100000000000})", 0),
            hashHex(R"({"num":100000000000,"type":"dummy"})", 0));
  EXPECT_EQ(hashHex(R"({"type":"dummy","num":100000000000})", 0),
            "f528daee6a0bd11407b483cfcd9a48c56884180b70ee86f124053e5fc1bf4d57");
}

TEST(HlL1ActionHash, WhitespaceInTheActionIsNotHashed)
{
  EXPECT_EQ(hashHex(" {\n  \"type\" : \"dummy\",\n  \"num\" : 100000000000\n}\n", 0),
            "f528daee6a0bd11407b483cfcd9a48c56884180b70ee86f124053e5fc1bf4d57");
}

// "100" and 100 and 100.0 are three different msgpack values; a price that
// loses its quotes or gains a fraction on the way in signs another action.
TEST(HlL1ActionHash, HowAValueIsWrittenIsHashed)
{
  const std::string asInteger = hashHex(R"({"type":"dummy","num":100})", 0);
  const std::string asFloat = hashHex(R"({"type":"dummy","num":100.0})", 0);
  const std::string asText = hashHex(R"({"type":"dummy","num":"100"})", 0);
  const std::string trailingZero = hashHex(R"({"type":"dummy","num":"100.0"})", 0);
  EXPECT_EQ(std::set<std::string>({asInteger, asFloat, asText, trailingZero}).size(), 4u);
  EXPECT_NE(asInteger, "nullopt");
}

TEST(HlL1ActionHash, ActionThatIsNotJsonGivesNullopt)
{
  for (const char* action :
       {"", "{", "{\"type\":\"dummy\",}", "{type:dummy}", "{\"type\":\"dummy\"} x", "nope"})
  {
    EXPECT_FALSE(l1ActionHash(action, 0, std::nullopt, std::nullopt).has_value()) << action;
    EXPECT_FALSE(l1ActionHash(action, 0, kVault, 1700000060000ULL).has_value()) << action;
  }
}

TEST(HlL1ActionHash, MalformedVaultAddressGivesNullopt)
{
  for (const std::string& vault : malformedVaultAddresses())
  {
    EXPECT_FALSE(l1ActionHash(kDummyAction, 0, vault, std::nullopt).has_value())
        << "'" << vault << "'";
    EXPECT_FALSE(l1ActionHash(kDummyAction, 0, vault, 1700000060000ULL).has_value())
        << "'" << vault << "'";
  }
}

// Vectors from the official SDK's tests.

TEST(HlSignL1Action, DummyActionMatchesTheSdk)
{
  EXPECT_EQ(signL1(kDummyAction, true),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));
  EXPECT_EQ(signL1(kDummyAction, false),
            sdkSig("0x542af61ef1f429707e3c76c5293c80d01f74ef853e34b76efffcb57e574f9510",
                   "0x17b8b32f086e8cdede991f1e2c529f5dd5297cbe8128500e00cbaf766204a613", 28));
}

TEST(HlSignL1Action, OrderMatchesTheSdk)
{
  EXPECT_EQ(signL1(kOrderAction, true),
            sdkSig("0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e",
                   "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e", 28));
  EXPECT_EQ(signL1(kOrderAction, false),
            sdkSig("0x82b2ba28e76b3d761093aaded1b1cdad4960b3af30212b343fb2e6cdfa4e3d54",
                   "0x6b53878fc99d26047f4d7e8c90eb98955a109f44209163f52d8dc4278cbbd9f5", 27));
}

TEST(HlSignL1Action, OrderWithCloidMatchesTheSdk)
{
  EXPECT_EQ(signL1(kOrderWithCloidAction, true),
            sdkSig("0x41ae18e8239a56cacbc5dad94d45d0b747e5da11ad564077fcac71277a946e3",
                   "0x3c61f667e747404fe7eea8f90ab0e76cc12ce60270438b2058324681a00116da", 27));
  EXPECT_EQ(signL1(kOrderWithCloidAction, false),
            sdkSig("0xeba0664bed2676fc4e5a743bf89e5c7501aa6d870bdb9446e122c9466c5cd16d",
                   "0x7f3e74825c9114bc59086f1eebea2928c190fdfbfde144827cb02b85bbe90988", 28));
}

TEST(HlSignL1Action, DummyActionWithVaultMatchesTheSdk)
{
  EXPECT_EQ(signL1(kDummyAction, true, kVault),
            sdkSig("0x3c548db75e479f8012acf3000ca3a6b05606bc2ec0c29c50c515066a326239",
                   "0x4d402be7396ce74fbba3795769cda45aec00dc3125a984f2a9f23177b190da2c", 28));
  EXPECT_EQ(signL1(kDummyAction, false, kVault),
            sdkSig("0xe281d2fb5c6e25ca01601f878e4d69c965bb598b88fac58e475dd1f5e56c362b",
                   "0x7ddad27e9a238d045c035bc606349d075d5c5cd00a6cd1da23ab5c39d4ef0f60", 27));
}

TEST(HlSignL1Action, TpslOrderMatchesTheSdk)
{
  EXPECT_EQ(signL1(kTpslOrderAction, true),
            sdkSig("0x98343f2b5ae8e26bb2587daad3863bc70d8792b09af1841b6fdd530a2065a3f9",
                   "0x6b5bb6bb0633b710aa22b721dd9dee6d083646a5f8e581a20b545be6c1feb405", 27));
  EXPECT_EQ(signL1(kTpslOrderAction, false),
            sdkSig("0x971c554d917c44e0e1b6cc45d8f9404f32172a9d3b3566262347d0302896a2e4",
                   "0x206257b104788f80450f8e786c329daa589aa0b32ba96948201ae556d5637eac", 28));
}

TEST(HlSignL1Action, CreateSubAccountMatchesTheSdk)
{
  EXPECT_EQ(signL1(kCreateSubAccountAction, true),
            sdkSig("0x51096fe3239421d16b671e192f574ae24ae14329099b6db28e479b86cdd6caa7",
                   "0xb71f7d293af92d3772572afb8b102d167a7cef7473388286bc01f52a5c5b423", 27));
  EXPECT_EQ(signL1(kCreateSubAccountAction, false),
            sdkSig("0xa699e3ed5c2b89628c746d3298b5dc1cca604694c2c855da8bb8250ec8014a5b",
                   "0x53f1b8153a301c72ecc655b1c315d64e1dcea3ee58921fd7507e35818fcc1584", 28));
}

TEST(HlSignL1Action, SubAccountTransferMatchesTheSdk)
{
  EXPECT_EQ(signL1(kSubAccountTransferAction, true),
            sdkSig("0x43592d7c6c7d816ece2e206f174be61249d651944932b13343f4d13f306ae602",
                   "0x71a926cb5c9a7c01c3359ec4c4c34c16ff8107d610994d4de0e6430e5cc0f4c9", 28));
  EXPECT_EQ(signL1(kSubAccountTransferAction, false),
            sdkSig("0xe26574013395ad55ee2f4e0575310f003c5bb3351b5425482e2969fa51543927",
                   "0xefb08999196366871f919fd0e138b3a7f30ee33e678df7cfaf203e25f0a4278", 28));
}

TEST(HlSignL1Action, ScheduleCancelMatchesTheSdk)
{
  EXPECT_EQ(signL1(kScheduleCancelAction, true),
            sdkSig("0x6cdfb286702f5917e76cd9b3b8bf678fcc49aec194c02a73e6d4f16891195df9",
                   "0x6557ac307fa05d25b8d61f21fb8a938e703b3d9bf575f6717ba21ec61261b2a0", 27));
  EXPECT_EQ(signL1(kScheduleCancelAction, false),
            sdkSig("0xc75bb195c3f6a4e06b7d395acc20bbb224f6d23ccff7c6a26d327304e6efaeed",
                   "0x342f8ede109a29f2c0723bd5efb9e9100e3bbb493f8fb5164ee3d385908233df", 28));
}

TEST(HlSignL1Action, ScheduleCancelWithTimeMatchesTheSdk)
{
  EXPECT_EQ(signL1(kScheduleCancelWithTimeAction, true),
            sdkSig("0x609cb20c737945d070716dcc696ba030e9976fcf5edad87afa7d877493109d55",
                   "0x16c685d63b5c7a04512d73f183b3d7a00da5406ff1f8aad33f8ae2163bab758b", 28));
  EXPECT_EQ(signL1(kScheduleCancelWithTimeAction, false),
            sdkSig("0x4e4f2dbd4107c69783e251b7e1057d9f2b9d11cee213441ccfa2be63516dc5bc",
                   "0x706c656b23428c8ba356d68db207e11139ede1670481a9e01ae2dfcdb0e1a678", 27));
}

// No official SDK vector has an expiry or a non-zero nonce. The signature is
// then pinned by construction: it is the signature of the agent digest built
// from l1ActionHash, which the tests above pin for those inputs.
TEST(HlSignL1Action, IsTheSignatureOfTheAgentDigestOfTheActionHash)
{
  const Bytes32 key = keyBytes(kKey);
  // The digest built here gives the official SDK's signature.
  const auto sdkHash = l1ActionHash(kDummyAction, 0, std::nullopt, std::nullopt);
  ASSERT_TRUE(sdkHash.has_value());
  ASSERT_EQ(show(signDigest(agentDigest(*sdkHash, true), key)),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));

  const std::optional<std::string_view> vaults[] = {std::nullopt, kVault};
  const std::optional<uint64_t> expiries[] = {std::nullopt, 0, 1700000060000ULL};
  for (const char* action : {kDummyAction, kOrderAction, kTpslOrderAction})
  {
    for (const uint64_t nonce : {uint64_t{0}, uint64_t{1700000000123ULL}, ~uint64_t{0}})
    {
      for (const auto& vault : vaults)
      {
        for (const auto& expiry : expiries)
        {
          for (const bool isMainnet : {true, false})
          {
            SCOPED_TRACE(std::string(action) + " nonce=" + std::to_string(nonce) +
                         " vault=" + (vault ? "yes" : "no") +
                         " expiry=" + (expiry ? std::to_string(*expiry) : "none") +
                         (isMainnet ? " mainnet" : " testnet"));
            const auto hash = l1ActionHash(action, nonce, vault, expiry);
            ASSERT_TRUE(hash.has_value());
            const Bytes32 digest = agentDigest(*hash, isMainnet);

            const auto sig = signL1Action(kKey, action, nonce, vault, expiry, isMainnet);
            ASSERT_TRUE(sig.has_value());
            EXPECT_EQ(show(sig), show(signDigest(digest, key)));

            const auto signer = recoveredFrom(digest, sig);
            ASSERT_TRUE(signer.has_value());
            EXPECT_EQ(*signer, kAddress);

            // Signed for one network, it is not a signature for the other.
            const auto elsewhere = recoveredFrom(agentDigest(*hash, !isMainnet), sig);
            if (elsewhere.has_value())
            {
              EXPECT_NE(*elsewhere, kAddress);
            }
          }
        }
      }
    }
  }
}

TEST(HlSignL1Action, EveryInputChangesTheSignature)
{
  const std::set<std::string> signatures{
      signL1(kDummyAction, true),
      signL1(kDummyAction, false),
      signL1(kDummyAction, true, kVault),
      signL1(kDummyAction, true, std::nullopt, 1),
      signL1(kDummyAction, true, std::nullopt, 0, 0),
      signL1(kDummyAction, true, std::nullopt, 0, 1),
      signL1(R"({"type":"dummy","num":100000000001})", true),
      signL1(R"({"num":100000000000,"type":"dummy"})", true),
      show(signL1Action(kOtherKey, kDummyAction, 0, std::nullopt, std::nullopt, true)),
  };
  EXPECT_EQ(signatures.size(), 9u);
  EXPECT_EQ(signatures.count("nullopt"), 0u);
}

TEST(HlSignL1Action, IsDeterministic)
{
  const std::string first = signL1(kOrderAction, true, kVault, 1700000000123ULL, 1700000060000ULL);
  ASSERT_NE(first, "nullopt");
  for (int i = 0; i < 3; ++i)
  {
    ASSERT_NE(signL1(kDummyAction, i % 2 == 0), "nullopt");
    EXPECT_EQ(signL1(kOrderAction, true, kVault, 1700000000123ULL, 1700000060000ULL), first);
  }
}

// r and s go on the wire as "0x" and the digits of the number, lowercase,
// without leading zeros.
TEST(HlSignL1Action, RAndSAreQuantitiesWithoutLeadingZeros)
{
  const std::optional<std::string_view> vaults[] = {std::nullopt, kVault};
  for (const char* action : {kDummyAction, kOrderWithCloidAction, kCreateSubAccountAction})
  {
    for (const auto& vault : vaults)
    {
      const auto sig = signL1Action(kKey, action, 0, vault, std::nullopt, true);
      ASSERT_TRUE(sig.has_value());
      for (const std::string& part : {sig->r, sig->s})
      {
        ASSERT_GT(part.size(), 2u);
        EXPECT_LE(part.size(), 66u);
        EXPECT_EQ(part.substr(0, 2), "0x");
        EXPECT_NE(part[2], '0') << part;
        EXPECT_EQ(part.find_first_not_of("0123456789abcdef", 2), std::string::npos) << part;
      }
      EXPECT_TRUE(sig->v == 27 || sig->v == 28) << sig->v;
    }
  }
}

TEST(HlSignL1Action, TheKeyMayComeWithoutPrefixOrInUppercase)
{
  const std::string lower = "0xabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcdefabcd";
  const std::string upper = "0xABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCDEFABCD";
  const auto want = signL1Action(lower, kDummyAction, 0, std::nullopt, std::nullopt, true);
  ASSERT_TRUE(want.has_value());
  EXPECT_EQ(show(signL1Action(upper, kDummyAction, 0, std::nullopt, std::nullopt, true)),
            show(want));
  EXPECT_EQ(show(signL1Action(lower.substr(2), kDummyAction, 0, std::nullopt, std::nullopt, true)),
            show(want));
  EXPECT_EQ(show(signL1Action(upper.substr(2), kDummyAction, 0, std::nullopt, std::nullopt, true)),
            show(want));

  EXPECT_EQ(show(signL1Action(std::string_view(kKey).substr(2), kDummyAction, 0, std::nullopt,
                              std::nullopt, true)),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));
}

// The arguments are string_views: ranges, not C strings. What follows them
// in memory is not part of the action, the key or the address.
TEST(HlSignL1Action, ReadsOnlyTheViewsItIsGiven)
{
  const std::string action = std::string(kDummyAction) + ",\"more\":1}";
  const std::string key = std::string(kKey) + "45";
  const std::string vault = std::string(kVault) + "00";
  const std::string_view actionView =
      std::string_view(action).substr(0, std::string_view(kDummyAction).size());
  const std::string_view keyView = std::string_view(key).substr(0, 66);
  const std::string_view vaultView = std::string_view(vault).substr(0, 42);

  EXPECT_EQ(show(signL1Action(keyView, actionView, 0, std::nullopt, std::nullopt, true)),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));
  EXPECT_EQ(show(signL1Action(keyView, actionView, 0, vaultView, std::nullopt, true)),
            sdkSig("0x3c548db75e479f8012acf3000ca3a6b05606bc2ec0c29c50c515066a326239",
                   "0x4d402be7396ce74fbba3795769cda45aec00dc3125a984f2a9f23177b190da2c", 28));
  EXPECT_EQ(hashHex(actionView, 0, vaultView),
            "de9e09a7a3da45cc694096d4bfdcd89bc1b892d05497c5ecc1f56c335945184c");
}

TEST(HlSignL1Action, ActionThatIsNotJsonGivesNullopt)
{
  for (const char* action : {"", "{", "{\"type\":\"dummy\",}", "{type:dummy}", "nope"})
  {
    EXPECT_FALSE(signL1Action(kKey, action, 0, std::nullopt, std::nullopt, true).has_value())
        << action;
  }
}

TEST(HlSignL1Action, MalformedVaultAddressGivesNullopt)
{
  for (const std::string& vault : malformedVaultAddresses())
  {
    EXPECT_FALSE(signL1Action(kKey, kDummyAction, 0, vault, std::nullopt, true).has_value())
        << "'" << vault << "'";
  }
}

TEST(HlSignL1Action, UnusableKeyGivesNullopt)
{
  for (const std::string& key : unusableKeys())
  {
    EXPECT_FALSE(signL1Action(key, kDummyAction, 0, std::nullopt, std::nullopt, true).has_value())
        << "'" << key << "'";
  }
}

namespace
{

std::string signUser(const Members& members, std::string_view primaryType,
                     std::span<const TypedField> fields, std::string_view key = kKey)
{
  return show(signUserSignedAction(key, object(members), primaryType, fields));
}

std::string signUser(const UserSignedCase& c)
{
  return signUser(c.members, c.primaryType, c.fields);
}

}  // namespace

TEST(HlSignUserSignedAction, UsdTransferMatchesTheSdk)
{
  EXPECT_EQ(signUser(usdSendMembers(), kUsdSend, kUsdSendFields),
            sdkSig("0x637b37dd731507cdd24f46532ca8ba6eec616952c56218baeff04144e4a77073",
                   "0x11a6a24900e6e314136d2592e2f8d502cd89b7c15b198e1bee043c9589f9fad7", 27));
}

// The same message and members as the transfer; only the struct name
// differs.
TEST(HlSignUserSignedAction, WithdrawMatchesTheSdk)
{
  EXPECT_EQ(signUser(usdSendMembers(), kWithdraw, kUsdSendFields),
            sdkSig("0x8363524c799e90ce9bc41022f7c39b4e9bdba786e5f9c72b20e43e1462c37cf9",
                   "0x58b1411a775938b83e29182e8ef74975f9054c8e97ebf5ec2dc8d51bfc893881", 28));
}

// What is posted carries "type" as well, and the struct is encoded member by
// member, so neither an extra key nor the order of the keys reaches the hash.
TEST(HlSignUserSignedAction, TheActionAsPostedSignsTheSame)
{
  const std::string want =
      sdkSig("0x637b37dd731507cdd24f46532ca8ba6eec616952c56218baeff04144e4a77073",
             "0x11a6a24900e6e314136d2592e2f8d502cd89b7c15b198e1bee043c9589f9fad7", 27);

  const char* asPosted =
      R"({"destination":"0x5e9ee1089755c3435139848e47e6635505d5a13a","amount":"1",)"
      R"("time":1687816341423,"type":"usdSend","signatureChainId":"0x66eee",)"
      R"("hyperliquidChain":"Testnet"})";
  EXPECT_EQ(show(signUserSignedAction(kKey, asPosted, kUsdSend, kUsdSendFields)), want);

  const char* reordered =
      R"({"type":"usdSend","hyperliquidChain":"Testnet","signatureChainId":"0x66eee",)"
      R"("time":1687816341423,"amount":"1",)"
      R"("destination":"0x5e9ee1089755c3435139848e47e6635505d5a13a"})";
  EXPECT_EQ(show(signUserSignedAction(kKey, reordered, kUsdSend, kUsdSendFields)), want);

  const char* spaced =
      "{ \"destination\" : \"0x5e9ee1089755c3435139848e47e6635505d5a13a\",\n"
      "  \"amount\" : \"1\",\n  \"time\" : 1687816341423,\n"
      "  \"signatureChainId\" : \"0x66eee\",\n  \"hyperliquidChain\" : \"Testnet\" }\n";
  EXPECT_EQ(show(signUserSignedAction(kKey, spaced, kUsdSend, kUsdSendFields)), want);

  Members extra = usdSendMembers();
  extra.push_back({"note", "{\"nested\":[1,2,3]}"});
  EXPECT_EQ(signUser(extra, kUsdSend, kUsdSendFields), want);
}

// The digest written out from the EIP-712 definition, for one struct of each
// field type. An address is its 20 bytes left-padded to a word, a bool is 0
// or 1, a uint64 is the number, a string is the Keccak of its bytes.
TEST(HlSignUserSignedAction, IsTheSignatureOfTheTypedDataDigest)
{
  const Bytes32 key = keyBytes(kKey);
  const uint64_t chainId = 0x66eee;

  const Bytes32 usdSend =
      Words()
          .text(
              "HyperliquidTransaction:UsdSend(string hyperliquidChain,string destination,"
              "string amount,uint64 time)")
          .text("Testnet")
          .text("0x5e9ee1089755c3435139848e47e6635505d5a13a")
          .text("1")
          .number(1687816341423ULL)
          .hash();
  const Bytes32 usdClassTransfer =
      Words()
          .text(
              "HyperliquidTransaction:UsdClassTransfer(string hyperliquidChain,string amount,"
              "bool toPerp,uint64 nonce)")
          .text("Mainnet")
          .text("100.5")
          .boolean(true)
          .number(1700000000000ULL)
          .hash();
  const Bytes32 approveAgent =
      Words()
          .text(
              "HyperliquidTransaction:ApproveAgent(string hyperliquidChain,address agentAddress,"
              "string agentName,uint64 nonce)")
          .text("Mainnet")
          .address("7e5f4552091a69125d5dfcb7b8c2659029395bdf")
          .text("bot")
          .number(1700000000000ULL)
          .hash();
  const Bytes32 tokenDelegate =
      Words()
          .text(
              "HyperliquidTransaction:TokenDelegate(string hyperliquidChain,address validator,"
              "uint64 wei,bool isUndelegate,uint64 nonce)")
          .text("Testnet")
          .address("2b5ad5c4795c026514f8317c7a215e218dccd6cf")
          .number(0xffffffffffffffffULL)
          .boolean(false)
          .number(1700000000000ULL)
          .hash();

  // The digest built here gives the official SDK's signature.
  ASSERT_EQ(show(signDigest(userSignedDigest(chainId, usdSend), key)),
            sdkSig("0x637b37dd731507cdd24f46532ca8ba6eec616952c56218baeff04144e4a77073",
                   "0x11a6a24900e6e314136d2592e2f8d502cd89b7c15b198e1bee043c9589f9fad7", 27));

  const Bytes32 structHashes[] = {usdSend, usdClassTransfer, approveAgent, tokenDelegate};
  const std::vector<UserSignedCase> cases = userSignedCases();
  ASSERT_EQ(cases.size(), std::size(structHashes));
  for (size_t i = 0; i < cases.size(); ++i)
  {
    SCOPED_TRACE(cases[i].name);
    const Bytes32 digest = userSignedDigest(chainId, structHashes[i]);
    const auto sig =
        signUserSignedAction(kKey, object(cases[i].members), cases[i].primaryType, cases[i].fields);
    ASSERT_TRUE(sig.has_value());
    EXPECT_EQ(show(sig), show(signDigest(digest, key)));
    const auto signer = recoveredFrom(digest, sig);
    ASSERT_TRUE(signer.has_value());
    EXPECT_EQ(*signer, kAddress);
  }
}

// signatureChainId is the chain id of the signing domain. 0xa4b1 is Arbitrum
// One, which a wallet connected there signs under.
TEST(HlSignUserSignedAction, SignatureChainIdIsTheDomainChainId)
{
  const Members members = with(usdSendMembers(), "signatureChainId", "\"0xa4b1\"");
  const std::string sig = signUser(members, kUsdSend, kUsdSendFields);
  ASSERT_NE(sig, "nullopt");
  EXPECT_NE(sig, signUser(usdSendMembers(), kUsdSend, kUsdSendFields));

  const Bytes32 structHash =
      Words()
          .text(
              "HyperliquidTransaction:UsdSend(string hyperliquidChain,string destination,"
              "string amount,uint64 time)")
          .text("Testnet")
          .text("0x5e9ee1089755c3435139848e47e6635505d5a13a")
          .text("1")
          .number(1687816341423ULL)
          .hash();
  EXPECT_EQ(sig, show(signDigest(userSignedDigest(0xa4b1, structHash), keyBytes(kKey))));
}

// A wallet may give the checksummed spelling. An address is twenty bytes
// whatever the case of its digits.
TEST(HlSignUserSignedAction, AnAddressSignsTheSameInAnyCase)
{
  const std::string lower = signUser(approveAgentMembers(), kApproveAgent, kApproveAgentFields);
  ASSERT_NE(lower, "nullopt");
  for (const char* spelling : {"\"0x7E5F4552091A69125d5DfCb7b8C2659029395Bdf\"",
                               "\"0x7E5F4552091A69125D5DFCB7B8C2659029395BDF\""})
  {
    EXPECT_EQ(signUser(with(approveAgentMembers(), "agentAddress", spelling), kApproveAgent,
                       kApproveAgentFields),
              lower)
        << spelling;
  }
}

TEST(HlSignUserSignedAction, IsDeterministic)
{
  for (const UserSignedCase& c : userSignedCases())
  {
    const std::string first = signUser(c);
    ASSERT_NE(first, "nullopt") << c.name;
    EXPECT_EQ(signUser(c), first) << c.name;
  }
}

TEST(HlSignUserSignedAction, EveryFieldValueChangesTheSignature)
{
  for (const UserSignedCase& c : userSignedCases())
  {
    SCOPED_TRACE(c.name);
    std::set<std::string> signatures{signUser(c)};
    for (const TypedField& field : c.fields)
    {
      std::string changed;
      if (field.type == "string")
      {
        changed = "\"changed\"";
      }
      else if (field.type == "uint64")
      {
        changed = "7";
      }
      else if (field.type == "address")
      {
        changed = "\"0x6813eb9362372eef6200f3b1dbc3f819671cba69\"";
      }
      else
      {
        ASSERT_EQ(field.type, "bool");
        const auto current = std::find_if(c.members.begin(), c.members.end(),
                                          [&field](const auto& m)
                                          {
                                            return m.first == field.name;
                                          });
        ASSERT_NE(current, c.members.end());
        changed = current->second == "true" ? "false" : "true";
      }
      const std::string sig =
          signUser(with(c.members, field.name, changed), c.primaryType, c.fields);
      EXPECT_NE(sig, "nullopt") << field.name;
      EXPECT_TRUE(signatures.insert(sig).second)
          << "changing " << field.name << " gave a signature already seen";
    }
    EXPECT_EQ(signatures.size(), c.fields.size() + 1);
  }
}

// A one-character or one-unit difference is a different message.
TEST(HlSignUserSignedAction, SmallValueChangesChangeTheSignature)
{
  const std::set<std::string> signatures{
      signUser(usdSendMembers(), kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "amount", "\"1.0\""), kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "amount", "\"10\""), kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "amount", "\"\""), kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "time", "1687816341424"), kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "time", "0"), kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "hyperliquidChain", "\"Mainnet\""), kUsdSend, kUsdSendFields),
      // destination is a string member of this struct, so its case is data.
      signUser(
          with(usdSendMembers(), "destination", "\"0x5E9EE1089755C3435139848E47E6635505D5A13A\""),
          kUsdSend, kUsdSendFields),
      signUser(with(usdSendMembers(), "signatureChainId", "\"0x66eef\""), kUsdSend, kUsdSendFields),
      signUser(usdSendMembers(), kUsdSend, kUsdSendFields, kOtherKey),
  };
  EXPECT_EQ(signatures.size(), 10u);
  EXPECT_EQ(signatures.count("nullopt"), 0u);
}

// The struct name and the members, with their order and types, are hashed
// into the type hash.
TEST(HlSignUserSignedAction, TheStructDefinitionChangesTheSignature)
{
  const Members members = usdSendMembers();
  const TypedField reordered[] = {
      {"hyperliquidChain", "string"},
      {"amount", "string"},
      {"destination", "string"},
      {"time", "uint64"},
  };
  const TypedField shorter[] = {
      {"hyperliquidChain", "string"},
      {"destination", "string"},
      {"amount", "string"},
  };
  const std::set<std::string> signatures{
      signUser(members, kUsdSend, kUsdSendFields),
      signUser(members, kWithdraw, kUsdSendFields),
      signUser(members, "HyperliquidTransaction:UsdSen", kUsdSendFields),
      signUser(members, kUsdSend, reordered),
      signUser(members, kUsdSend, shorter),
  };
  EXPECT_EQ(signatures.size(), 5u);
  EXPECT_EQ(signatures.count("nullopt"), 0u);
}

TEST(HlSignUserSignedAction, MissingFieldGivesNullopt)
{
  for (const UserSignedCase& c : userSignedCases())
  {
    ASSERT_NE(signUser(c), "nullopt") << c.name;
    for (const TypedField& field : c.fields)
    {
      EXPECT_EQ(signUser(without(c.members, field.name), c.primaryType, c.fields), "nullopt")
          << c.name << " without " << field.name;
    }
  }
}

TEST(HlSignUserSignedAction, MissingOrMalformedSignatureChainIdGivesNullopt)
{
  EXPECT_EQ(signUser(without(usdSendMembers(), "signatureChainId"), kUsdSend, kUsdSendFields),
            "nullopt");
  for (const char* chainId : {"\"\"", "\"0x\"", "\"0xzz\"", "\"chain\"", "null", "true", "[]"})
  {
    EXPECT_EQ(
        signUser(with(usdSendMembers(), "signatureChainId", chainId), kUsdSend, kUsdSendFields),
        "nullopt")
        << chainId;
  }
}

// Any number of leading zeros is accepted: what counts is the value, which
// must fit 256 bits.
TEST(HlSignUserSignedAction, SignatureChainIdMayCarryLeadingZerosBeyondSixtyFourDigits)
{
  const std::string plain = signUser(usdSendMembers(), kUsdSend, kUsdSendFields);
  ASSERT_NE(plain, "nullopt");
  for (const std::string& chainId :
       {"\"0x" + std::string(64, '0') + "66eee\"", "\"" + std::string(100, '0') + "66eee\"",
        "\"0x" + std::string(59, '0') + "66eee\""})
  {
    EXPECT_EQ(
        signUser(with(usdSendMembers(), "signatureChainId", chainId), kUsdSend, kUsdSendFields),
        plain)
        << chainId;
  }

  // The widest value that fits, with zeros in front of it, still signs.
  const std::string widest = "\"0x000" + std::string(64, 'f') + "\"";
  EXPECT_NE(signUser(with(usdSendMembers(), "signatureChainId", widest), kUsdSend, kUsdSendFields),
            "nullopt");

  // Wider than 256 bits, with or without zeros in front; a bad digit behind
  // the zeros.
  for (const std::string& chainId :
       {"\"0x1" + std::string(64, '0') + "\"", "\"0x0001" + std::string(64, '0') + "\"",
        "\"0x" + std::string(70, '0') + "zz\""})
  {
    EXPECT_EQ(
        signUser(with(usdSendMembers(), "signatureChainId", chainId), kUsdSend, kUsdSendFields),
        "nullopt")
        << chainId;
  }
}

TEST(HlSignUserSignedAction, ValueThatDoesNotFitItsTypeGivesNullopt)
{
  const struct
  {
    const char* note;
    const char* primaryType;
    std::span<const TypedField> fields;
    Members members;
    const char* field;
    std::vector<const char*> values;
  } cases[] = {
      {"string",
       kUsdSend,
       kUsdSendFields,
       usdSendMembers(),
       "amount",
       {"1", "1.5", "true", "null", "{\"a\":1}", "[\"1\"]"}},
      {"string",
       kUsdSend,
       kUsdSendFields,
       usdSendMembers(),
       "hyperliquidChain",
       {"1", "false", "null", "[]"}},
      {"uint64",
       kUsdSend,
       kUsdSendFields,
       usdSendMembers(),
       "time",
       {"-1", "1.5", "18446744073709551616", "\"soon\"", "true", "null", "[1]", "{}"}},
      {"bool",
       kUsdClassTransfer,
       kUsdClassTransferFields,
       usdClassTransferMembers(),
       "toPerp",
       {"1", "0", "\"true\"", "null", "[]", "{}"}},
      {"address",
       kApproveAgent,
       kApproveAgentFields,
       approveAgentMembers(),
       "agentAddress",
       {"1", "true", "null", "\"\"", "\"0x\"", "\"0x1234\"", "\"agent\"",
        "\"0x7e5f4552091a69125d5dfcb7b8c2659029395b\"",      // 19 bytes
        "\"0x7e5f4552091a69125d5dfcb7b8c2659029395bdf00\"",  // 21 bytes
        "\"0x7e5f4552091a69125d5dfcb7b8c2659029395bdg\"",    // not hex
        "[\"0x7e5f4552091a69125d5dfcb7b8c2659029395bdf\"]"}},
  };
  for (const auto& c : cases)
  {
    ASSERT_NE(signUser(c.members, c.primaryType, c.fields), "nullopt") << c.field;
    for (const char* value : c.values)
    {
      EXPECT_EQ(signUser(with(c.members, c.field, value), c.primaryType, c.fields), "nullopt")
          << c.note << " field " << c.field << " = " << value;
    }
  }
}

// Field names, field types and the struct name are string_views too.
TEST(HlSignUserSignedAction, ReadsOnlyTheViewsItIsGiven)
{
  const std::string names = "hyperliquidChainXdestinationXamountXtimeX";
  const std::string types = "stringuint64bool";
  const std::string_view n(names);
  const std::string_view t(types);
  const TypedField fields[] = {
      {n.substr(0, 16), t.substr(0, 6)},
      {n.substr(17, 11), t.substr(0, 6)},
      {n.substr(29, 6), t.substr(0, 6)},
      {n.substr(36, 4), t.substr(6, 6)},
  };
  const std::string primaryType = std::string(kUsdSend) + "Extra";
  const std::string action = object(usdSendMembers()) + ",{}";
  const std::string key = std::string(kKey) + "45";

  EXPECT_EQ(
      show(signUserSignedAction(
          std::string_view(key).substr(0, 66),
          std::string_view(action).substr(0, action.size() - 3),
          std::string_view(primaryType).substr(0, std::string_view(kUsdSend).size()), fields)),
      sdkSig("0x637b37dd731507cdd24f46532ca8ba6eec616952c56218baeff04144e4a77073",
             "0x11a6a24900e6e314136d2592e2f8d502cd89b7c15b198e1bee043c9589f9fad7", 27));
}

TEST(HlSignUserSignedAction, ActionThatIsNotAJsonObjectGivesNullopt)
{
  for (const char* action :
       {"", "{", "nope", "[]", "5", "\"0x66eee\"", "null", "{\"signatureChainId\":\"0x66eee\",}"})
  {
    EXPECT_FALSE(signUserSignedAction(kKey, action, kUsdSend, kUsdSendFields).has_value())
        << action;
  }
}

TEST(HlSignUserSignedAction, UnusableKeyGivesNullopt)
{
  for (const std::string& key : unusableKeys())
  {
    EXPECT_EQ(signUser(usdSendMembers(), kUsdSend, kUsdSendFields, key), "nullopt")
        << "'" << key << "'";
  }
}

// The field types no official SDK vector covers: uint32, uint256, bytes32,
// bytes. EIP-712 encodes an unsigned integer as a big-endian 256-bit word, a
// bytes32 as its 32 bytes, and bytes as the Keccak of its contents. The
// expected signatures below come from an independent implementation of
// Keccak-256, secp256k1 with RFC 6979 and EIP-712, checked against every
// official SDK vector; none comes from this library.

namespace
{

struct ExampleStruct
{
  std::string_view type;
  std::string_view primaryType;
};

constexpr ExampleStruct kUint32Example{"uint32", "HyperliquidTransaction:Uint32Example"};
constexpr ExampleStruct kUint256Example{"uint256", "HyperliquidTransaction:Uint256Example"};
constexpr ExampleStruct kBytes32Example{"bytes32", "HyperliquidTransaction:Bytes32Example"};
constexpr ExampleStruct kBytesExample{"bytes", "HyperliquidTransaction:BytesExample"};

// Field list of HyperliquidTransaction:SendToEvmWithData as the actions
// declare it.
constexpr TypedField kSendToEvmWithDataFields[] = {
    {"hyperliquidChain", "string"},
    {"token", "string"},
    {"amount", "string"},
    {"sourceDex", "string"},
    {"destinationRecipient", "string"},
    {"addressEncoding", "string"},
    {"destinationChainId", "uint32"},
    {"gasLimit", "uint64"},
    {"data", "bytes"},
    {"nonce", "uint64"},
};
constexpr const char* kSendToEvmWithData = "HyperliquidTransaction:SendToEvmWithData";

// The member of the type under test sits between two types the official SDK
// vectors cover, so an encoding of the wrong width shifts the nonce too.
// hashStruct is over
//   <primaryType>(string hyperliquidChain,<type> value,uint64 nonce)
// with hyperliquidChain "Mainnet", nonce 1700000000000, chain id 0x66eee.
std::string signExample(const ExampleStruct& s, std::string_view value)
{
  const TypedField fields[] = {
      {"hyperliquidChain", "string"},
      {"value", s.type},
      {"nonce", "uint64"},
  };
  const Members members = {
      {"type", "\"example\""},
      {"signatureChainId", "\"0x66eee\""},
      {"hyperliquidChain", "\"Mainnet\""},
      {"value", std::string(value)},
      {"nonce", "1700000000000"},
  };
  return signUser(members, s.primaryType, fields);
}

// An expected signature from the independent implementation described at the
// top of this section.
std::string referenceSig(std::string_view r, std::string_view s, int v)
{
  return std::string(r) + " " + std::string(s) + " " + std::to_string(v);
}

// "0x" and the 200 bytes 00 01 .. c7: longer than one Keccak block.
std::string longBytesValue()
{
  std::vector<uint8_t> raw(200);
  for (size_t i = 0; i < raw.size(); ++i)
  {
    raw[i] = static_cast<uint8_t>(i);
  }
  return "\"0x" + hexOf(raw) + "\"";
}

}  // namespace

// Reference: value 0 and value 4294967295 (2^32 - 1), each as a JSON number
// and as a decimal string.
TEST(HlSignUserSignedAction, Uint32MatchesTheReference)
{
  const std::string zero =
      referenceSig("0xef813021fd7bed92b22ce4e9b5b445566dc76fda276bcde32d78c2834029ce36",
                   "0x5a6b667dcf3238f7ba242788c5cc05ab5ffad8cbcb5a32e88be189c81cf511c", 28);
  const std::string max =
      referenceSig("0xbc90224588ceeaa53775416a424913160a269a7b4fceb670aadcec3abeaa9d59",
                   "0x198bd8db25e79845be23e9dfc0d292373e0dcfaacb66b2a1955d43b4e3e06cd3", 28);
  EXPECT_EQ(signExample(kUint32Example, "0"), zero);
  EXPECT_EQ(signExample(kUint32Example, "\"0\""), zero);
  EXPECT_EQ(signExample(kUint32Example, "4294967295"), max);
  EXPECT_EQ(signExample(kUint32Example, "\"4294967295\""), max);
}

TEST(HlSignUserSignedAction, Uint32OutOfRangeGivesNullopt)
{
  ASSERT_NE(signExample(kUint32Example, "4294967295"), "nullopt");
  for (const char* value : {"4294967296", "\"4294967296\"", "18446744073709551615", "-1", "\"-1\"",
                            "1.5", "\"\"", "\"0x10\"", "\"1e3\"", "\" 1\"", "true", "null", "[1]"})
  {
    EXPECT_EQ(signExample(kUint32Example, value), "nullopt") << value;
  }
}

// Reference: 2^256 - 1 as a decimal string, 2^64 as a decimal string (past
// what a JSON number carries here), 2^64 - 1 as a JSON number and as a
// string, and 0.
TEST(HlSignUserSignedAction, Uint256MatchesTheReference)
{
  EXPECT_EQ(
      signExample(
          kUint256Example,
          "\"115792089237316195423570985008687907853269984665640564039457584007913129639935\""),
      referenceSig("0x69baa43273c66af4eb977aebe13763f5c3beb531a4e913057f0fe01d56cb845",
                   "0x21ca1ceb681f5fac5c2315ab88afce8fc77088134fe72caaed6755cb740afd1e", 28));
  EXPECT_EQ(signExample(kUint256Example, "\"18446744073709551616\""),
            referenceSig("0xc1d109c3c409280436bac122d7692234c30f5929d892b27f9d8a2a3b5b89a8",
                         "0x5b14f161979b4370c85c597761d7ce6b3f74b259ac7b030f30ca2c15ef6351e3", 28));
  const std::string max64 =
      referenceSig("0x118e2c4fc30f52cc4411bedc556de26a809e45352e832aa599292b082f2ed7f7",
                   "0x264154dd8d5ec51b2e320c96058dd20b8d2a8df1f9e9a3262a5182046869b21b", 28);
  EXPECT_EQ(signExample(kUint256Example, "18446744073709551615"), max64);
  EXPECT_EQ(signExample(kUint256Example, "\"18446744073709551615\""), max64);
  EXPECT_EQ(signExample(kUint256Example, "0"),
            referenceSig("0x7a933d113c1a16348829a3be2f60fb716b9b32d03cc0a8203cf6ae06b570878c",
                         "0x36ed5d8cf6c6b3f1c0fc96a527f58a18da7659079f4215c62fc78a6a19d26c8b", 28));
}

TEST(HlSignUserSignedAction, Uint256OutOfRangeGivesNullopt)
{
  ASSERT_NE(signExample(kUint256Example, "0"), "nullopt");
  for (const char* value :
       {// 2^256
        "\"115792089237316195423570985008687907853269984665640564039457584007913129639936\"",
        // 10^78, one digit more than 2^256 - 1 has
        "\"1000000000000000000000000000000000000000000000000000000000000000000000000000000\"", "-1",
        "\"-1\"", "\"0x1\"", "\"1.0\"", "1.5", "\"\"", "\" 1\"", "true", "null", "[1]"})
  {
    EXPECT_EQ(signExample(kUint256Example, value), "nullopt") << value;
  }
}

// Reference: the 32 bytes 01 02 .. 20, and 32 zero bytes. The case of the
// digits is not data.
TEST(HlSignUserSignedAction, Bytes32MatchesTheReference)
{
  const std::string counting =
      referenceSig("0xae17c560540fbc51869b31349a1ea6b7ae5f2d86c895212b9489e95f968477f3",
                   "0x5671a5b8d53f3a74846fbb70ad80b9fdd2fa29a6613e1fd14a1d8d733babb95a", 27);
  EXPECT_EQ(signExample(kBytes32Example,
                        "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\""),
            counting);
  EXPECT_EQ(signExample(kBytes32Example,
                        "\"0x0102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F20\""),
            counting);
  EXPECT_EQ(signExample(kBytes32Example,
                        "\"0x0000000000000000000000000000000000000000000000000000000000000000\""),
            referenceSig("0xe320360fbeb1e62c3c12646f1fe27b7ea6e4560bf3646ab1d21aa8cec4415b83",
                         "0x3afaf75851fa7d93815af6c69125b8c3a6b6cbedcaf02e65cf39694639a3174", 28));
}

TEST(HlSignUserSignedAction, Bytes32OfAnotherLengthGivesNullopt)
{
  ASSERT_NE(signExample(kBytes32Example,
                        "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\""),
            "nullopt");
  for (const char* value : {
           "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f\"",      // 31
           "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f2021\"",  // 33
           "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f2\"",     // 63 digits
           "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f201\"",   // 65 digits
           "\"0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20\"",      // no 0x
           "\"0x0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f2g\"",    // not hex
           "\"0x\"",
           "\"\"",
           "0",
           "null",
       })
  {
    EXPECT_EQ(signExample(kBytes32Example, value), "nullopt") << value;
  }
}

// Reference: empty bytes ("0x"), de ad be ef, and the 200 bytes 00 01 .. c7.
// The case of the digits is not data.
TEST(HlSignUserSignedAction, BytesMatchesTheReference)
{
  EXPECT_EQ(signExample(kBytesExample, "\"0x\""),
            referenceSig("0x22d078448c5f7603200f7053972930fa2f1b5959f228be0145f174e710c862d7",
                         "0x2e009286d5fa8d5bb17ddbdd33701c7ead41eecb44da8f27b5290a10ffaec250", 27));
  const std::string deadbeef =
      referenceSig("0xfe1e3ad53b7292aca8db2a78c125ae1db2857e88d87f559f2b71794456be13c1",
                   "0x78d0ba152698b433c3b4df4d1da3c6ae247c6902ab9687de45f5fb056e343848", 27);
  EXPECT_EQ(signExample(kBytesExample, "\"0xdeadbeef\""), deadbeef);
  EXPECT_EQ(signExample(kBytesExample, "\"0xDEADBEEF\""), deadbeef);
  EXPECT_EQ(signExample(kBytesExample, longBytesValue()),
            referenceSig("0x9b7ecf2560af3d0ca6de2041e188d7f9a057036b593f9e87e23e3b895abe6e2b",
                         "0x65825f0b0bfb1972cc515be16ff2a26b05fa2e564e173b3f5f17c257714d7ae9", 27));
}

TEST(HlSignUserSignedAction, BytesOfAnOddLengthGivesNullopt)
{
  ASSERT_NE(signExample(kBytesExample, "\"0xdeadbeef\""), "nullopt");
  for (const char* value : {"\"0x0\"", "\"0xabc\"", "\"0xdeadbee\"", "\"deadbeef\"", "\"0xzz\"",
                            "\"\"", "0", "null", "true", "[]"})
  {
    EXPECT_EQ(signExample(kBytesExample, value), "nullopt") << value;
  }
}

// Reference: a base58 recipient with data under chain id 0xa4b1, and a hex
// recipient without data under 0x66eee.
TEST(HlSignUserSignedAction, SendToEvmWithDataMatchesTheReference)
{
  EXPECT_EQ(
      show(signUserSignedAction(
          kKey,
          R"({"type":"sendToEvmWithData","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet",)"
          R"("token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"3","sourceDex":"",)"
          R"("destinationRecipient":"7EcDhSYGxXyscszYEp35KHN8vvw3svAuLKTzXwCFLtV",)"
          R"("addressEncoding":"base58","destinationChainId":4294967295,"gasLimit":5000000000,)"
          R"("data":"0xdeadbeef","nonce":1700000000123})",
          kSendToEvmWithData, kSendToEvmWithDataFields)),
      referenceSig("0x71fc8db1069fdaa4a5beed601d156621ea623605d73b0079bf04f88426138ae3",
                   "0x682792ff7c3ddbe3a7dac3cef33170f642875542c52fac6a61fac487552a3713", 27));
  EXPECT_EQ(
      show(signUserSignedAction(
          kKey,
          R"({"type":"sendToEvmWithData","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet",)"
          R"("token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"0.01","sourceDex":"spot",)"
          R"("destinationRecipient":"0xabcdef0123456789abcdef0123456789abcdef01",)"
          R"("addressEncoding":"hex","destinationChainId":42161,"gasLimit":200000,"data":"0x",)"
          R"("nonce":1716531066415})",
          kSendToEvmWithData, kSendToEvmWithDataFields)),
      referenceSig("0x3f33b2eda86f123ffe147223f492fdc35c8469ec11eb0f02810fd3f1d5e0ad6e",
                   "0x3c301280dd9858df2161fcf90823e71770c64c40578b4276bd76fa2717d6cc9d", 28));
}

TEST(HlSigner, MakeLocalSignerRefusesAnUnusableKey)
{
  for (const std::string& key : unusableKeys())
  {
    EXPECT_EQ(makeLocalSigner(key), nullptr) << "'" << key << "'";
  }
}

TEST(HlSigner, LocalSignerAddressIsTheAddressOfItsKey)
{
  const auto signer = makeLocalSigner(kKey);
  ASSERT_NE(signer, nullptr);
  EXPECT_EQ(signer->address(), kAddress);
  const auto derived = addressOfPrivateKeyHex(kKey);
  ASSERT_TRUE(derived.has_value());
  EXPECT_EQ(signer->address(), *derived);

  const auto other = makeLocalSigner(kOtherKey);
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->address(), kOtherAddress);

  const auto bare = makeLocalSigner(std::string_view(kKey).substr(2));
  ASSERT_NE(bare, nullptr);
  EXPECT_EQ(bare->address(), kAddress);

  const auto upper =
      makeLocalSigner("0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140");
  ASSERT_NE(upper, nullptr);
  const auto lowerAddress =
      addressOfPrivateKeyHex("0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364140");
  ASSERT_TRUE(lowerAddress.has_value());
  EXPECT_EQ(upper->address(), *lowerAddress);
}

// The signer copies the key: the text it was made from may be gone by the
// time it signs.
TEST(HlSigner, LocalSignerDoesNotKeepAViewOfTheKeyText)
{
  std::shared_ptr<ISigner> signer;
  {
    std::string key = kKey;
    signer = makeLocalSigner(key);
    ASSERT_NE(signer, nullptr);
    std::fill(key.begin(), key.end(), 'x');
  }
  EXPECT_EQ(signer->address(), kAddress);
  EXPECT_EQ(show(signer->signL1(kDummyAction, 0, std::nullopt, std::nullopt, true)),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));
}

TEST(HlSigner, LocalSignerSignL1IsSignL1Action)
{
  const auto signer = makeLocalSigner(kKey);
  ASSERT_NE(signer, nullptr);

  EXPECT_EQ(show(signer->signL1(kDummyAction, 0, std::nullopt, std::nullopt, true)),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));
  EXPECT_EQ(show(signer->signL1(kDummyAction, 0, kVault, std::nullopt, false)),
            sdkSig("0xe281d2fb5c6e25ca01601f878e4d69c965bb598b88fac58e475dd1f5e56c362b",
                   "0x7ddad27e9a238d045c035bc606349d075d5c5cd00a6cd1da23ab5c39d4ef0f60", 27));

  const std::optional<std::string_view> vaults[] = {std::nullopt, kVault};
  const std::optional<uint64_t> expiries[] = {std::nullopt, 0, 1700000060000ULL};
  for (const char* action : {kDummyAction, kOrderAction, kScheduleCancelWithTimeAction})
  {
    for (const uint64_t nonce : {uint64_t{0}, uint64_t{1700000000123ULL}})
    {
      for (const auto& vault : vaults)
      {
        for (const auto& expiry : expiries)
        {
          for (const bool isMainnet : {true, false})
          {
            const auto direct = signL1Action(kKey, action, nonce, vault, expiry, isMainnet);
            ASSERT_TRUE(direct.has_value());
            EXPECT_EQ(show(signer->signL1(action, nonce, vault, expiry, isMainnet)), show(direct))
                << action << " nonce=" << nonce << " vault=" << vault.has_value()
                << " expiry=" << expiry.has_value() << " mainnet=" << isMainnet;
          }
        }
      }
    }
  }
}

TEST(HlSigner, LocalSignerSignUserSignedIsSignUserSignedAction)
{
  const auto signer = makeLocalSigner(kKey);
  ASSERT_NE(signer, nullptr);

  EXPECT_EQ(show(signer->signUserSigned(object(usdSendMembers()), kUsdSend, kUsdSendFields)),
            sdkSig("0x637b37dd731507cdd24f46532ca8ba6eec616952c56218baeff04144e4a77073",
                   "0x11a6a24900e6e314136d2592e2f8d502cd89b7c15b198e1bee043c9589f9fad7", 27));
  EXPECT_EQ(show(signer->signUserSigned(object(usdSendMembers()), kWithdraw, kUsdSendFields)),
            sdkSig("0x8363524c799e90ce9bc41022f7c39b4e9bdba786e5f9c72b20e43e1462c37cf9",
                   "0x58b1411a775938b83e29182e8ef74975f9054c8e97ebf5ec2dc8d51bfc893881", 28));

  for (const UserSignedCase& c : userSignedCases())
  {
    const std::string direct = signUser(c);
    ASSERT_NE(direct, "nullopt") << c.name;
    EXPECT_EQ(show(signer->signUserSigned(object(c.members), c.primaryType, c.fields)), direct)
        << c.name;
  }
}

TEST(HlSigner, LocalSignerReportsWhatItCannotSign)
{
  const auto signer = makeLocalSigner(kKey);
  ASSERT_NE(signer, nullptr);

  EXPECT_FALSE(signer->signL1("{\"type\":", 0, std::nullopt, std::nullopt, true).has_value());
  EXPECT_FALSE(signer->signL1(kDummyAction, 0, "0x1234", std::nullopt, true).has_value());
  EXPECT_FALSE(
      signer->signUserSigned(object(without(usdSendMembers(), "amount")), kUsdSend, kUsdSendFields)
          .has_value());
  EXPECT_FALSE(signer
                   ->signUserSigned(object(with(usdSendMembers(), "time", "\"soon\"")), kUsdSend,
                                    kUsdSendFields)
                   .has_value());
  EXPECT_FALSE(signer->signUserSigned("{", kUsdSend, kUsdSendFields).has_value());

  // A refusal leaves the signer usable.
  EXPECT_EQ(show(signer->signL1(kDummyAction, 0, std::nullopt, std::nullopt, true)),
            sdkSig("0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
                   "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27));
}

TEST(HlSigner, LocalSignersWithDifferentKeysAreIndependent)
{
  const auto a = makeLocalSigner(kKey);
  const auto b = makeLocalSigner(kOtherKey);
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_NE(a->address(), b->address());

  const std::string fromA = show(a->signL1(kDummyAction, 0, std::nullopt, std::nullopt, true));
  const std::string fromB = show(b->signL1(kDummyAction, 0, std::nullopt, std::nullopt, true));
  EXPECT_NE(fromA, fromB);
  EXPECT_EQ(fromB,
            show(signL1Action(kOtherKey, kDummyAction, 0, std::nullopt, std::nullopt, true)));
  EXPECT_EQ(show(a->signL1(kDummyAction, 0, std::nullopt, std::nullopt, true)), fromA);
}

// signL1 of the daemon signer needs a running hl_signerd and is not called.
TEST(HlSigner, DaemonSignerAddressIsDerivedFromTheKey)
{
  const auto signer = makeDaemonSigner(kKey);
  ASSERT_NE(signer, nullptr);
  EXPECT_EQ(signer->address(), kAddress);
  const auto derived = addressOfPrivateKeyHex(kKey);
  ASSERT_TRUE(derived.has_value());
  EXPECT_EQ(signer->address(), *derived);

  const auto other = makeDaemonSigner(kOtherKey);
  ASSERT_NE(other, nullptr);
  EXPECT_EQ(other->address(), kOtherAddress);
}

TEST(HlSigner, DaemonSignerDoesNotSignUserSignedActions)
{
  const auto signer = makeDaemonSigner(kKey);
  ASSERT_NE(signer, nullptr);
  for (const UserSignedCase& c : userSignedCases())
  {
    EXPECT_FALSE(signer->signUserSigned(object(c.members), c.primaryType, c.fields).has_value())
        << c.name;
  }
}

// Every field type of a user-signed struct, against an encoding written out
// by hand from EIP-712.

namespace
{

constexpr const char* kAllTypes = "Test:AllTypes";
constexpr TypedField kAllTypesFields[] = {
    {"hyperliquidChain", "string"},
    {"small", "uint32"},
    {"count", "uint64"},
    {"big", "uint256"},
    {"flag", "bool"},
    {"who", "address"},
    {"id", "bytes32"},
    {"blob", "bytes"},
};
constexpr const char* kId = "0x00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";

Members allTypesMembers()
{
  return {
      {"signatureChainId", "\"0x66eee\""},
      {"hyperliquidChain", "\"Mainnet\""},
      {"small", "4294967295"},
      {"count", "\"18446744073709551615\""},
      {"big", "\"1000000000000000000000000000000\""},
      {"flag", "true"},
      {"who", "\"0x7e5f4552091a69125d5dfcb7b8c2659029395bdf\""},
      {"id", std::string("\"") + kId + "\""},
      {"blob", "\"0x1234\""},
  };
}

std::string allTypesSignature()
{
  const std::vector<uint8_t> blob{0x12, 0x34};
  const Bytes32 structHash =
      Words()
          .text(
              "Test:AllTypes(string hyperliquidChain,uint32 small,uint64 count,uint256 big,"
              "bool flag,address who,bytes32 id,bytes blob)")
          .text("Mainnet")
          .number(4294967295ULL)
          .number(18446744073709551615ULL)
          .word(b32FromQuantity("0xc9f2c9cd04674edea40000000"))
          .boolean(true)
          .address("7e5f4552091a69125d5dfcb7b8c2659029395bdf")
          .word(b32FromQuantity(kId))
          .word(keccak256(blob))
          .hash();
  return show(signDigest(userSignedDigest(0x66eee, structHash), keyBytes(kKey)));
}

}  // namespace

// An integer is a JSON number or a string of decimal digits up to its width,
// bytes32 is 32 bytes, bytes is hashed, and an address is 20 bytes of hex.
TEST(HlSignUserSignedAction, EveryFieldTypeIsEncodedAsEip712Says)
{
  EXPECT_EQ(signUser(allTypesMembers(), kAllTypes, kAllTypesFields), allTypesSignature());
}

TEST(HlSignUserSignedAction, ValueBeyondItsTypesWidthOrFormGivesNullopt)
{
  const struct
  {
    const char* field;
    const char* value;
  } cases[] = {
      {"small", "4294967296"},
      {"small", "\"4294967296\""},
      {"count", "\"18446744073709551616\""},
      {"count", "\"\""},
      {"count", "\"0x10\""},
      {"big", "\"115792089237316195423570985008687907853269984665640564039457584007913129639936\""},
      {"who", "\"7e5f4552091a69125d5dfcb7b8c2659029395bdf\""},
      {"id", "\"0x00112233445566778899aabbccddeeff00112233445566778899aabbccddee\""},
      {"blob", "\"1234\""},
      {"blob", "\"0x123\""},
  };
  for (const auto& c : cases)
  {
    EXPECT_EQ(signUser(with(allTypesMembers(), c.field, c.value), kAllTypes, kAllTypesFields),
              "nullopt")
        << c.field << " = " << c.value;
  }
}

// TypedField names the types it takes; any other is not guessed at.
TEST(HlSignUserSignedAction, FieldOfAnUnknownTypeGivesNullopt)
{
  constexpr TypedField fields[] = {{"hyperliquidChain", "string"}, {"n", "int64"}};
  for (const char* value : {"1", "\"1\"", "\"0x01\"", "true"})
  {
    EXPECT_EQ(signUser({{"signatureChainId", "\"0x66eee\""},
                        {"hyperliquidChain", "\"Mainnet\""},
                        {"n", value}},
                       "Test:Unknown", fields),
              "nullopt")
        << value;
  }
}

// When a key repeats, the venue reads its last value.
TEST(HlSignUserSignedAction, RepeatedKeySignsItsLastValue)
{
  Members members = allTypesMembers();
  members.insert(members.begin() + 2, {"small", "1"});
  EXPECT_EQ(signUser(members, kAllTypes, kAllTypesFields), allTypesSignature());
}

// signatureChainId is hex: the "0x" may be left out, and a value past 256
// bits is refused.
TEST(HlSignUserSignedAction, SignatureChainIdIsHexWithOrWithoutItsPrefix)
{
  EXPECT_EQ(signUser(with(allTypesMembers(), "signatureChainId", "\"66eee\""), kAllTypes,
                     kAllTypesFields),
            allTypesSignature());
  EXPECT_EQ(signUser(with(allTypesMembers(), "signatureChainId", "\"0X66EEE\""), kAllTypes,
                     kAllTypesFields),
            allTypesSignature());
  EXPECT_EQ(
      signUser(with(allTypesMembers(), "signatureChainId", "\"0x1" + std::string(64, '0') + "\""),
               kAllTypes, kAllTypesFields),
      "nullopt");
}

#ifndef _WIN32

namespace
{

// A stand-in for hl_signerd on a private Unix socket: records every request
// and answers each with a fixed signature.
class FakeSignerDaemon
{
 public:
  FakeSignerDaemon()
  {
    _dir = std::filesystem::temp_directory_path() /
           ("lrvx_hl_signing_test_" + std::to_string(::getpid()));
    std::filesystem::create_directories(_dir);
    _path = (_dir / "sign.sock").string();
    ::unlink(_path.c_str());
    _fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, _path.c_str(), sizeof(addr.sun_path) - 1);
    _ok = _fd >= 0 && ::bind(_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
          ::chmod(_path.c_str(), 0600) == 0 && ::listen(_fd, 8) == 0;
    if (_ok)
    {
      _thread = std::thread(
          [this]
          {
            serve();
          });
    }
  }

  ~FakeSignerDaemon()
  {
    _stop.store(true);
    if (_thread.joinable())
    {
      _thread.join();
    }
    if (_fd >= 0)
    {
      ::close(_fd);
    }
    std::error_code ec;
    std::filesystem::remove_all(_dir, ec);
  }

  bool ok() const { return _ok; }
  const std::string& path() const { return _path; }

  std::vector<std::string> requests() const
  {
    std::lock_guard<std::mutex> lock(_mutex);
    return _requests;
  }

 private:
  void serve()
  {
    while (!_stop.load())
    {
      pollfd p{_fd, POLLIN, 0};
      if (::poll(&p, 1, 50) <= 0)
      {
        continue;
      }
      const int c = ::accept(_fd, nullptr, nullptr);
      if (c < 0)
      {
        continue;
      }
      uint32_t lenBe = 0;
      std::string body;
      if (readExactly(c, &lenBe, 4))
      {
        body.resize(ntohl(lenBe) < (1u << 20) ? ntohl(lenBe) : 0);
        if (!readExactly(c, body.data(), body.size()))
        {
          body.clear();
        }
      }
      {
        std::lock_guard<std::mutex> lock(_mutex);
        _requests.push_back(body);
      }
      const std::string reply = R"({"r":"0x11","s":"0x22","v":27})";
      const uint32_t replyLen = htonl(static_cast<uint32_t>(reply.size()));
      (void)::send(c, &replyLen, 4, 0);
      (void)::send(c, reply.data(), reply.size(), 0);
      ::close(c);
    }
  }

  static bool readExactly(int fd, void* dst, size_t n)
  {
    char* c = static_cast<char*>(dst);
    while (n)
    {
      const ssize_t r = ::recv(fd, c, n, 0);
      if (r <= 0)
      {
        return false;
      }
      c += r;
      n -= static_cast<size_t>(r);
    }
    return true;
  }

  std::filesystem::path _dir;
  std::string _path;
  int _fd{-1};
  bool _ok{false};
  std::atomic<bool> _stop{false};
  std::thread _thread;
  mutable std::mutex _mutex;
  std::vector<std::string> _requests;
};

}  // namespace

// What the daemon cannot represent, or what would be spliced into its request
// unchecked, is refused before a byte of the key goes out.
TEST(HlSigner, DaemonSignerRefusesBeforeSendingWhatItCannotCarry)
{
  FakeSignerDaemon daemon;
  ASSERT_TRUE(daemon.ok());
  ::setenv("LRVX_HL_SIGNER_SOCKET", daemon.path().c_str(), 1);
  const auto signer = makeDaemonSigner(kKey);

  const auto sig = signer->signL1(kDummyAction, 1700000000000ULL, kVault, std::nullopt, true);
  ASSERT_TRUE(sig.has_value()) << "the daemon is reachable";
  EXPECT_EQ(sig->r, "0x11");
  ASSERT_EQ(daemon.requests().size(), 1u);

  const uint64_t tooLarge = static_cast<uint64_t>(LLONG_MAX) + 1;
  EXPECT_FALSE(signer->signL1(kDummyAction, tooLarge, std::nullopt, std::nullopt, true));
  EXPECT_FALSE(
      signer->signL1(kDummyAction, 1700000000000ULL, std::nullopt, tooLarge, true).has_value());
  EXPECT_FALSE(signer
                   ->signL1(kDummyAction, 1700000000000ULL,
                            std::string_view{R"(0x1","privateKey":"0x2)"}, std::nullopt, true)
                   .has_value());
  EXPECT_FALSE(
      signer->signL1(kDummyAction, 1700000000000ULL, std::string_view{"0x1234"}, std::nullopt, true)
          .has_value());
  EXPECT_EQ(daemon.requests().size(), 1u) << "a refused request reached the daemon";

  ::unsetenv("LRVX_HL_SIGNER_SOCKET");
}

#endif  // !_WIN32
