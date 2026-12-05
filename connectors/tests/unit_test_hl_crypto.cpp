/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The primitives a Hyperliquid signature is made of: Keccak-256, hex,
 * secp256k1 ECDSA with recovery, and the msgpack encoding of an action.
 *
 * The venue recovers the signer from a signature instead of verifying it
 * against a known key, so a primitive one bit off attributes the order to an
 * account that does not exist. Every expectation here is therefore an exact
 * value: a published vector, the msgpack format, or a vector from the
 * official SDK's tests.
 */

#include "lrvx-connectors/hyperliquid/hl_crypto.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace lrvx::hl;

namespace
{

// The tests keep their own hex codec so a defect in toHex or fromHex shows up
// in the tests of those functions and nowhere else.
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
  ADD_FAILURE() << "bad hex digit in a test constant: " << c;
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

Bytes32 b32(std::string_view hex)
{
  EXPECT_EQ(hex.size(), 64u) << hex;
  const std::vector<uint8_t> v = unhex(hex);
  Bytes32 out{};
  std::copy_n(v.begin(), std::min<size_t>(v.size(), out.size()), out.begin());
  return out;
}

// A quantity in its wire form ("0x" and no leading zeros) as 32 bytes.
Bytes32 b32FromQuantity(std::string_view quantity)
{
  EXPECT_EQ(quantity.substr(0, 2), "0x");
  std::string digits(quantity.substr(2));
  EXPECT_LE(digits.size(), 64u);
  digits.insert(0, 64 - std::min<size_t>(digits.size(), 64), '0');
  return b32(digits);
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

std::string repeat(std::string_view unit, size_t n)
{
  std::string out;
  out.reserve(unit.size() * n);
  for (size_t i = 0; i < n; ++i)
  {
    out += unit;
  }
  return out;
}

// secp256k1 group order n, and floor(n / 2): the largest s EIP-2 allows.
constexpr const char* kOrder = "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141";
constexpr const char* kOrderPlusOne =
    "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364142";
constexpr const char* kOrderMinusOne =
    "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364140";
constexpr const char* kHalfOrder =
    "7fffffffffffffffffffffffffffffff5d576e7357a4501ddfe92f46681b20a0";

// The key every vector from the official SDK's tests signs with.
constexpr const char* kSdkKey = "0123456789012345678901234567890123456789012345678901234567890123";
constexpr const char* kSdkAddress = "0x14791697260e4c9a71f18484c9f997b308e59325";

Bytes32 orderMinus(const Bytes32& s)
{
  const Bytes32 n = b32(kOrder);
  Bytes32 out{};
  int borrow = 0;
  for (int i = 31; i >= 0; --i)
  {
    int d = static_cast<int>(n[i]) - static_cast<int>(s[i]) - borrow;
    borrow = d < 0 ? 1 : 0;
    out[i] = static_cast<uint8_t>(d + borrow * 256);
  }
  return out;
}

Bytes32 keyFromSeed(int seed)
{
  Bytes32 key{};
  for (size_t i = 0; i < key.size(); ++i)
  {
    key[i] = static_cast<uint8_t>(seed * 31 + static_cast<int>(i) * 17 + 7);
  }
  key[0] &= 0x7f;  // keeps it below the group order
  return key;
}

Bytes32 digestFromSeed(int seed)
{
  Bytes32 digest{};
  for (size_t i = 0; i < digest.size(); ++i)
  {
    digest[i] = static_cast<uint8_t>(seed * 53 + static_cast<int>(i) * 29 + 11);
  }
  digest[0] &= 0x7f;
  return digest;
}

std::string pack(std::string_view json)
{
  const auto out = msgpackFromJson(json);
  return out ? hexOf(*out) : std::string("nullopt");
}

std::string jsonString(size_t length) { return "\"" + std::string(length, 'a') + "\""; }

std::string jsonArray(size_t length)
{
  std::string out = "[";
  for (size_t i = 0; i < length; ++i)
  {
    out += i == 0 ? "7" : ",7";
  }
  return out + "]";
}

// {"0":true,"1":true,...}: distinct keys, so the entry count is unambiguous.
std::string jsonMap(size_t length)
{
  std::string out = "{";
  for (size_t i = 0; i < length; ++i)
  {
    out += (i == 0 ? "\"" : ",\"") + std::to_string(i) + "\":true";
  }
  return out + "}";
}

std::string packedMapBody(size_t length)
{
  std::string out;
  for (size_t i = 0; i < length; ++i)
  {
    const std::string key = std::to_string(i);
    out += hexOf(std::vector<uint8_t>{static_cast<uint8_t>(0xa0 + key.size())});
    out += hexOf(std::vector<uint8_t>(key.begin(), key.end()));
    out += "c3";
  }
  return out;
}

}  // namespace

// The empty input is Ethereum's well-known empty-code hash.
TEST(HlKeccak, EmptyInput)
{
  EXPECT_EQ(hexOf(keccak256(std::string_view{})),
            "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
  EXPECT_EQ(hexOf(keccak256(std::span<const uint8_t>{})),
            "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
}

TEST(HlKeccak, Abc)
{
  EXPECT_EQ(hexOf(keccak256("abc")),
            "4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45");
}

TEST(HlKeccak, PublishedShortInputs)
{
  EXPECT_EQ(hexOf(keccak256("The quick brown fox jumps over the lazy dog")),
            "4d741b6f1eb29cb2a9b9911c82f56fa8d73b04959d3d9d222895df6c0b28aa15");
  // The topic of every ERC-20 Transfer event.
  EXPECT_EQ(hexOf(keccak256("Transfer(address,address,uint256)")),
            "ddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef");
  // The EIP712Domain type hash every typed-data signature starts from.
  EXPECT_EQ(
      hexOf(keccak256(
          "EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)")),
      "8b73c3c69bb8fe3d512ecc4cf759cc79239f7b179b0ffacaa9a75d522b39400f");
}

// SHA3-256 is the same permutation with a different padding byte, and it is
// what a general-purpose crypto library hands out under the nearest name. The
// two values are the published SHA3-256 digests of "" and "abc".
TEST(HlKeccak, IsNotSha3)
{
  EXPECT_NE(hexOf(keccak256(std::string_view{})),
            "a7ffc6f8bf1ed76651c14756a061d662f580ff4de43b49fa82d80a4b80f8434a");
  EXPECT_NE(hexOf(keccak256("abc")),
            "3a985da74fe225b2045c172d6bd390bd855f086e3e9d525b46bfe24511431532");
}

// The rate is 136 bytes. At 135 the two padding bits share one byte (0x81),
// at 136 the padding takes a whole extra block, and 137 starts a second one.
// No published vector has these lengths; the values are OpenSSL's KECCAK-256,
// and a second implementation gives the same.
TEST(HlKeccak, InputsAroundOneBlock)
{
  EXPECT_EQ(hexOf(keccak256(std::string(135, 'a'))),
            "34367dc248bbd832f4e3e69dfaac2f92638bd0bbd18f2912ba4ef454919cf446");
  EXPECT_EQ(hexOf(keccak256(std::string(136, 'a'))),
            "a6c4d403279fe3e0af03729caada8374b5ca54d8065329a3ebcaeb4b60aa386e");
  EXPECT_EQ(hexOf(keccak256(std::string(137, 'a'))),
            "d869f639c7046b4929fc92a4d988a8b22c55fbadb802c0c66ebcd484f1915f39");
}

// Two 160-byte inputs of the official SDK's test signatures: the "Exchange"
// domain separator under every L1 vector, and a UsdSend struct. Each 32-byte
// word is itself the Keccak of a string or a number left-padded to a word.
TEST(HlKeccak, InputsLongerThanOneBlockFromTheSdkVectors)
{
  const std::string typeHash = "8b73c3c69bb8fe3d512ecc4cf759cc79239f7b179b0ffacaa9a75d522b39400f";
  const std::string versionOne = "c89efdaa54c0f20c7adf612882df0950f5a951637e0307cdcb4c672f298b8bc6";
  EXPECT_EQ(hexOf(keccak256("1")), versionOne);
  EXPECT_EQ(hexOf(keccak256("Exchange")),
            "ddd112a261429abc594f5771eb08d7fa47bff456b2e5f1a47907b78573e33d96");

  const std::vector<uint8_t> domain =
      unhex(typeHash + "ddd112a261429abc594f5771eb08d7fa47bff456b2e5f1a47907b78573e33d96" +
            versionOne + std::string(60, '0') + "0539" + std::string(64, '0'));
  ASSERT_EQ(domain.size(), 160u);
  EXPECT_EQ(hexOf(keccak256(domain)),
            "d79297fcdf2ffcd4ae223d01edaa2ba214ff8f401d7c9300d995d17c82aa4040");

  EXPECT_EQ(hexOf(keccak256("HyperliquidTransaction:UsdSend(string hyperliquidChain,string "
                            "destination,string amount,uint64 time)")),
            "c7410964737e2180e258d649f23f74a49460432fecbd94688103ecc63fb66b4c");
  EXPECT_EQ(hexOf(keccak256("Testnet")),
            "8afeb2efbce9049d0c9bb8cb99898193148e2effc2394786b9a6521ed70d8b83");
  EXPECT_EQ(hexOf(keccak256("0x5e9ee1089755c3435139848e47e6635505d5a13a")),
            "8f107af32573cd3262c3485fe7c4e0f15bc72544752e54a340b5c6da3e130a6c");
  const std::vector<uint8_t> usdSend =
      unhex(std::string("c7410964737e2180e258d649f23f74a49460432fecbd94688103ecc63fb66b4c") +
            "8afeb2efbce9049d0c9bb8cb99898193148e2effc2394786b9a6521ed70d8b83" +
            "8f107af32573cd3262c3485fe7c4e0f15bc72544752e54a340b5c6da3e130a6c" + versionOne +
            std::string(52, '0') + "0188f9b187af");
  ASSERT_EQ(usdSend.size(), 160u);
  EXPECT_EQ(hexOf(keccak256(usdSend)),
            "e81f1691f350bb9a59d2b40b3d16c9526a8f93407dd72bcb9ea95e291a5de6da");
}

TEST(HlKeccak, TextAndByteOverloadsAgree)
{
  const std::string text = "The quick brown fox jumps over the lazy dog";
  const std::vector<uint8_t> bytes(text.begin(), text.end());
  EXPECT_EQ(keccak256(std::string_view(text)), keccak256(std::span<const uint8_t>(bytes)));

  // A zero byte is data, not a terminator.
  const std::vector<uint8_t> zero{0x00};
  EXPECT_EQ(keccak256(std::string_view("\0", 1)), keccak256(zero));
  EXPECT_NE(keccak256(zero), keccak256(std::string_view{}));
  EXPECT_NE(keccak256(std::string_view("abc\0", 4)), keccak256("abc"));
}

TEST(HlKeccak, CallsDoNotShareState)
{
  const Bytes32 first = keccak256("abc");
  (void)keccak256(std::string(500, 'x'));
  EXPECT_EQ(keccak256("abc"), first);
}

TEST(HlHex, ToHexIsLowercaseAndKeepsEveryByte)
{
  const std::vector<uint8_t> data{0x00, 0x0f, 0xab, 0xff, 0x00};
  EXPECT_EQ(toHex(data), "0x000fabff00");
  EXPECT_EQ(toHex(b32(kOrder)),
            "0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141");
  EXPECT_EQ(toHex(Bytes32{}), "0x" + std::string(64, '0'));
}

TEST(HlHex, ToHexOfNothingIsTheBarePrefix) { EXPECT_EQ(toHex(std::span<const uint8_t>{}), "0x"); }

TEST(HlHex, ToQuantityHexDropsLeadingZeros)
{
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x01}), "0x1");
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x10}), "0x10");
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x00, 0x01}), "0x1");
  // The zero nibble of the first non-zero byte goes too.
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x0a, 0xbc}), "0xabc");
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x00, 0x00, 0x0a, 0xbc}), "0xabc");
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0xff, 0xee}), "0xffee");
}

TEST(HlHex, ToQuantityHexKeepsInnerAndTrailingZeros)
{
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x00, 0x10, 0x00}), "0x1000");
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x01, 0x00, 0x00, 0x01}), "0x1000001");
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x00, 0x0a, 0x00, 0x0b}), "0xa000b");
}

TEST(HlHex, ToQuantityHexOfZeroIsOneDigit)
{
  EXPECT_EQ(toQuantityHex(std::vector<uint8_t>{0x00}), "0x0");
  EXPECT_EQ(toQuantityHex(Bytes32{}), "0x0");
  EXPECT_EQ(toQuantityHex(std::span<const uint8_t>{}), "0x0");
}

// r and s values from the official SDK's tests whose wire form has 63 or 62
// digits.
TEST(HlHex, ToQuantityHexOfA32ByteValueMatchesTheSdkForm)
{
  EXPECT_EQ(toQuantityHex(b32("053749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298")),
            "0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298");
  EXPECT_EQ(toQuantityHex(b32("003c548db75e479f8012acf3000ca3a6b05606bc2ec0c29c50c515066a326239")),
            "0x3c548db75e479f8012acf3000ca3a6b05606bc2ec0c29c50c515066a326239");
  EXPECT_EQ(toQuantityHex(b32("0b71f7d293af92d3772572afb8b102d167a7cef7473388286bc01f52a5c5b423")),
            "0xb71f7d293af92d3772572afb8b102d167a7cef7473388286bc01f52a5c5b423");
  EXPECT_EQ(toQuantityHex(b32("755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8")),
            "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8");
}

TEST(HlHex, FromHexTakesThePrefixOrNoneAndEitherCase)
{
  const std::vector<uint8_t> want{0x00, 0xab, 0xcd, 0xef, 0x10};
  for (const char* text :
       {"0x00abcdef10", "00abcdef10", "0x00ABCDEF10", "00ABCDEF10", "0x00aBcDeF10"})
  {
    const auto got = fromHex(text);
    ASSERT_TRUE(got.has_value()) << text;
    EXPECT_EQ(*got, want) << text;
  }
}

TEST(HlHex, FromHexOfNoDigitsIsNoBytes)
{
  for (const char* text : {"", "0x"})
  {
    const auto got = fromHex(text);
    ASSERT_TRUE(got.has_value()) << "'" << text << "'";
    EXPECT_TRUE(got->empty()) << "'" << text << "'";
  }
}

TEST(HlHex, FromHexRefusesAnOddNumberOfDigits)
{
  for (const char* text : {"0", "0x0", "abc", "0xabc", "0x00abcdef1"})
  {
    EXPECT_FALSE(fromHex(text).has_value()) << text;
  }
}

TEST(HlHex, FromHexRefusesWhatIsNotAHexDigit)
{
  for (const char* text : {"0xzz", "zz", "0x0g", "g0", "0x12 34", " 0x1234", "0x1234 ", "0x12\n",
                           "0x0x12", "0x-1", "-1", "0x+1", "1x", "x1", "0x1.", "\"12\""})
  {
    EXPECT_FALSE(fromHex(text).has_value()) << "'" << text << "'";
  }
  // Characters just outside the digit ranges of the ASCII table.
  for (const char c : {'/', ':', '@', 'G', '`', 'g'})
  {
    const std::string text = std::string("0x0") + c;
    EXPECT_FALSE(fromHex(text).has_value()) << text;
  }
}

TEST(HlHex, FromHexReadsOnlyTheViewItIsGiven)
{
  const std::string text = "0xabcdef";
  const auto got = fromHex(std::string_view(text).substr(0, 6));
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(*got, (std::vector<uint8_t>{0xab, 0xcd}));
  EXPECT_FALSE(fromHex(std::string_view(text).substr(0, 7)).has_value());

  const std::string key = "0x0000000000000000000000000000000000000000000000000000000000000001ff";
  const auto address = addressOfPrivateKeyHex(std::string_view(key).substr(0, 66));
  ASSERT_TRUE(address.has_value());
  EXPECT_EQ(*address, "0x7e5f4552091a69125d5dfcb7b8c2659029395bdf");
}

TEST(HlHex, EveryByteSurvivesToHexThenFromHex)
{
  std::vector<uint8_t> data(256);
  for (size_t i = 0; i < data.size(); ++i)
  {
    data[i] = static_cast<uint8_t>(i);
  }
  const std::string text = toHex(data);
  EXPECT_EQ(text, "0x" + hexOf(data));
  const auto back = fromHex(text);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(*back, data);

  std::string upper = hexOf(data);
  std::transform(upper.begin(), upper.end(), upper.begin(),
                 [](char c)
                 {
                   return c >= 'a' && c <= 'f' ? static_cast<char>(c - 'a' + 'A') : c;
                 });
  const auto fromUpper = fromHex(upper);
  ASSERT_TRUE(fromUpper.has_value());
  EXPECT_EQ(*fromUpper, data);
}

namespace
{

struct SignVector
{
  const char* name;
  const char* key;
  const char* digest;
  const char* r;
  const char* s;
  int v;
};

void expectSignature(const SignVector& vec)
{
  SCOPED_TRACE(vec.name);
  const auto sig = signDigest(b32(vec.digest), b32(vec.key));
  ASSERT_TRUE(sig.has_value());
  EXPECT_EQ(hexOf(sig->r), vec.r);
  EXPECT_EQ(hexOf(sig->s), vec.s);
  EXPECT_EQ(sig->v, vec.v);
}

}  // namespace

// The RFC 6979 vector every secp256k1 library carries: private key 1 over
// SHA-256("Satoshi Nakamoto"), r and s in their published low-s form. The
// nonce the RFC derives gives an s above half the order, so this one vector
// pins the nonce, the normalisation, and the flip of v that goes with it. The
// vector publishes no v: 28 is the one that recovers key 1.
TEST(HlEcdsa, SignDigestPublishedRfc6979Vector)
{
  expectSignature({"Satoshi Nakamoto",
                   "0000000000000000000000000000000000000000000000000000000000000001",
                   "a0dc65ffca799873cbea0ac274015b9526505daaaed385155425f7337704883e",
                   "934b1ea10a4b3c1757e2b0c017d0b6143ce3c9a7e6a4a49860d7a6ab210ee3d8",
                   "2442ce9d2b916064108014783e923ec36b49743e2ffa1c4496f01a512aafd9e5", 28});
}

namespace
{

// Vectors from the official SDK's tests. digest is the EIP-712 hash the test
// signs: given the key and r, s, v, ECDSA verification holds for one digest
// only, and it holds for this one. For createSubAccount mainnet and withdraw,
// s is the low-s (EIP-2) form of the value in the SDK's test.
struct SdkSignature
{
  const char* sdkTest;
  const char* digest;
  const char* r;
  const char* s;
  int v;
};

constexpr SdkSignature kSdkSignatures[] = {
    {"test_l1_action_signing_matches mainnet",
     "e0aabfac88a47d3e7028b6ba6a94b30c8afcfffac26cbce788cf362b1312eafa",
     "0x53749d5b30552aeb2fca34b530185976545bb22d0b3ce6f62e31be961a59298",
     "0x755c40ba9bf05223521753995abb2f73ab3229be8ec921f350cb447e384d8ed8", 27},
    {"test_l1_action_signing_matches testnet",
     "c05ce2df9d9d18fab3570746cc27e1136a4020a28561171a24f60c2258989224",
     "0x542af61ef1f429707e3c76c5293c80d01f74ef853e34b76efffcb57e574f9510",
     "0x17b8b32f086e8cdede991f1e2c529f5dd5297cbe8128500e00cbaf766204a613", 28},
    {"test_l1_action_signing_matches_with_vault mainnet",
     "fc2d745b97fc2d89fbca951d3665f56f14e8b2fa19d21dbd137ab115fcd5b4f1",
     "0x3c548db75e479f8012acf3000ca3a6b05606bc2ec0c29c50c515066a326239",
     "0x4d402be7396ce74fbba3795769cda45aec00dc3125a984f2a9f23177b190da2c", 28},
    {"test_l1_action_signing_order_with_cloid_matches mainnet",
     "54a60f6e5107c3ebbd5600ce51c5c208b66c4acdaddf159d34f380f4985f4a3f",
     "0x41ae18e8239a56cacbc5dad94d45d0b747e5da11ad564077fcac71277a946e3",
     "0x3c61f667e747404fe7eea8f90ab0e76cc12ce60270438b2058324681a00116da", 27},
    {"test_create_sub_account_action mainnet",
     "4423e9ec1018e626f959974e00f3715aa1d91ad58815ae8f11f8c7283e70973c",
     "0x51096fe3239421d16b671e192f574ae24ae14329099b6db28e479b86cdd6caa7",
     "0xb71f7d293af92d3772572afb8b102d167a7cef7473388286bc01f52a5c5b423", 27},
    {"test_sign_usd_transfer_action",
     "cacf7585cc49ca60c6c5fb3001e226c0ca03c46252c893eea574c78907b7cebe",
     "0x637b37dd731507cdd24f46532ca8ba6eec616952c56218baeff04144e4a77073",
     "0x11a6a24900e6e314136d2592e2f8d502cd89b7c15b198e1bee043c9589f9fad7", 27},
    {"test_sign_withdraw_from_bridge_action",
     "8080d06f566813165cec60d85300445133b3439e9c92e10b93ed510372608899",
     "0x8363524c799e90ce9bc41022f7c39b4e9bdba786e5f9c72b20e43e1462c37cf9",
     "0x58b1411a775938b83e29182e8ef74975f9054c8e97ebf5ec2dc8d51bfc893881", 28},
};

}  // namespace

TEST(HlEcdsa, SignDigestReproducesTheSdkSignatures)
{
  for (const SdkSignature& vec : kSdkSignatures)
  {
    SCOPED_TRACE(vec.sdkTest);
    const auto sig = signDigest(b32(vec.digest), b32(kSdkKey));
    ASSERT_TRUE(sig.has_value());
    EXPECT_EQ(toQuantityHex(sig->r), vec.r);
    EXPECT_EQ(toQuantityHex(sig->s), vec.s);
    EXPECT_EQ(sig->v, vec.v);
  }
}

TEST(HlEcdsa, SignDigestIsDeterministic)
{
  const Bytes32 key = b32(kSdkKey);
  const Bytes32 digest = digestFromSeed(1);
  const auto first = signDigest(digest, key);
  ASSERT_TRUE(first.has_value());
  for (int i = 0; i < 5; ++i)
  {
    // Another signature in between must not disturb the nonce derivation.
    ASSERT_TRUE(signDigest(digestFromSeed(100 + i), keyFromSeed(i)).has_value());
    const auto again = signDigest(digest, key);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(again->r, first->r);
    EXPECT_EQ(again->s, first->s);
    EXPECT_EQ(again->v, first->v);
  }
}

TEST(HlEcdsa, SignDigestGivesLowSAndRecoversToTheSigner)
{
  const Bytes32 half = b32(kHalfOrder);
  std::set<int> seenV;
  for (int seed = 0; seed < 48; ++seed)
  {
    SCOPED_TRACE("seed " + std::to_string(seed));
    const Bytes32 key = keyFromSeed(seed);
    const Bytes32 digest = digestFromSeed(seed);
    const auto sig = signDigest(digest, key);
    ASSERT_TRUE(sig.has_value());

    EXPECT_NE(sig->r, Bytes32{});
    EXPECT_NE(sig->s, Bytes32{});
    // Big-endian arrays of equal length order the way the integers do.
    EXPECT_LE(sig->s, half) << "s is in the upper half of the order";
    EXPECT_TRUE(sig->v == 27 || sig->v == 28) << sig->v;
    seenV.insert(sig->v);

    const auto signer = addressOf(key);
    ASSERT_TRUE(signer.has_value());
    const auto recovered = recoverAddress(digest, *sig);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(*recovered, *signer);
  }
  EXPECT_EQ(seenV, (std::set<int>{27, 28}));
}

TEST(HlEcdsa, SignDigestDependsOnTheDigestAndOnTheKey)
{
  const auto base = signDigest(digestFromSeed(1), keyFromSeed(1));
  const auto otherDigest = signDigest(digestFromSeed(2), keyFromSeed(1));
  const auto otherKey = signDigest(digestFromSeed(1), keyFromSeed(2));
  ASSERT_TRUE(base && otherDigest && otherKey);
  EXPECT_NE(base->r, otherDigest->r);
  EXPECT_NE(base->r, otherKey->r);
  EXPECT_NE(base->s, otherDigest->s);
  EXPECT_NE(base->s, otherKey->s);

  // One flipped bit of the digest is a different message.
  Bytes32 digest = digestFromSeed(1);
  digest[31] ^= 0x01;
  const auto oneBit = signDigest(digest, keyFromSeed(1));
  ASSERT_TRUE(oneBit.has_value());
  EXPECT_NE(oneBit->r, base->r);
}

TEST(HlEcdsa, SignDigestRefusesTheZeroKey)
{
  EXPECT_FALSE(signDigest(digestFromSeed(1), Bytes32{}).has_value());
}

TEST(HlEcdsa, SignDigestRefusesAKeyAtOrAboveTheOrder)
{
  for (const char* key :
       {kOrder, kOrderPlusOne, "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
        "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364200",
        "ffffffffffffffffffffffffffffffff00000000000000000000000000000000"})
  {
    EXPECT_FALSE(signDigest(digestFromSeed(1), b32(key)).has_value()) << key;
  }
}

TEST(HlEcdsa, SignDigestAcceptsTheLargestKey)
{
  const auto sig = signDigest(digestFromSeed(1), b32(kOrderMinusOne));
  ASSERT_TRUE(sig.has_value());
  const auto signer = addressOf(b32(kOrderMinusOne));
  ASSERT_TRUE(signer.has_value());
  const auto recovered = recoverAddress(digestFromSeed(1), *sig);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_EQ(*recovered, *signer);
  // n - 1 is -1: its public key is that of key 1 reflected, a different address.
  EXPECT_NE(*signer, "0x7e5f4552091a69125d5dfcb7b8c2659029395bdf");
}

// Keys 1, 2 and 3 have addresses anyone can look up. Every vector from the
// official SDK's tests recovers to the address of its key.
TEST(HlAddress, AddressOfKnownKeys)
{
  const struct
  {
    const char* key;
    const char* address;
  } cases[] = {
      {"0000000000000000000000000000000000000000000000000000000000000001",
       "0x7e5f4552091a69125d5dfcb7b8c2659029395bdf"},
      {"0000000000000000000000000000000000000000000000000000000000000002",
       "0x2b5ad5c4795c026514f8317c7a215e218dccd6cf"},
      {"0000000000000000000000000000000000000000000000000000000000000003",
       "0x6813eb9362372eef6200f3b1dbc3f819671cba69"},
      {kSdkKey, kSdkAddress},
  };
  for (const auto& c : cases)
  {
    const auto address = addressOf(b32(c.key));
    ASSERT_TRUE(address.has_value()) << c.key;
    EXPECT_EQ(*address, c.address) << c.key;
  }
}

TEST(HlAddress, AddressOfRefusesWhatSignDigestRefuses)
{
  EXPECT_FALSE(addressOf(Bytes32{}).has_value());
  EXPECT_FALSE(addressOf(b32(kOrder)).has_value());
  EXPECT_FALSE(addressOf(b32(kOrderPlusOne)).has_value());
  EXPECT_FALSE(addressOf(b32("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"))
                   .has_value());
}

TEST(HlAddress, AddressOfPrivateKeyHexTakesThePrefixOrNoneAndEitherCase)
{
  for (const char* key : {"0x0000000000000000000000000000000000000000000000000000000000000001",
                          "0000000000000000000000000000000000000000000000000000000000000001"})
  {
    const auto address = addressOfPrivateKeyHex(key);
    ASSERT_TRUE(address.has_value()) << key;
    EXPECT_EQ(*address, "0x7e5f4552091a69125d5dfcb7b8c2659029395bdf") << key;
  }
  const auto largest = addressOf(b32(kOrderMinusOne));
  ASSERT_TRUE(largest.has_value());
  for (const char* key : {"0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364140",
                          "fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364140",
                          "0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140",
                          "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364140",
                          "0xFffFFffFFffFFffFFffFFffFFffFFffEBaAEdCe6aF48A03bBfD25e8Cd0364140"})
  {
    const auto address = addressOfPrivateKeyHex(key);
    ASSERT_TRUE(address.has_value()) << key;
    EXPECT_EQ(*address, *largest) << key;
  }
  const auto sdk = addressOfPrivateKeyHex(std::string("0x") + kSdkKey);
  ASSERT_TRUE(sdk.has_value());
  EXPECT_EQ(*sdk, kSdkAddress);
}

TEST(HlAddress, AddressOfPrivateKeyHexRefusesTextThatIsNot32BytesOfHex)
{
  const std::string one = "0000000000000000000000000000000000000000000000000000000000000001";
  const std::string cases[] = {
      "",
      "0x",
      "0x01",
      "1",
      one.substr(2),         // 31 bytes
      "0x" + one.substr(2),  // 31 bytes
      one.substr(1),         // 63 digits
      one + "00",            // 33 bytes
      "0x" + one + "00",     // 33 bytes
      "0x" + one.substr(0, 63) + "g",
      "0x" + one.substr(0, 62) + " 1",
      " 0x" + one,
      "0x" + one + "\n",
      "0x0x" + one.substr(2),
  };
  for (const std::string& text : cases)
  {
    EXPECT_FALSE(addressOfPrivateKeyHex(text).has_value()) << "'" << text << "'";
  }
}

TEST(HlAddress, AddressOfPrivateKeyHexRefusesAKeySignDigestWouldRefuse)
{
  EXPECT_FALSE(addressOfPrivateKeyHex("0x" + std::string(64, '0')).has_value());
  EXPECT_FALSE(addressOfPrivateKeyHex(std::string("0x") + kOrder).has_value());
  EXPECT_FALSE(addressOfPrivateKeyHex(std::string("0x") + kOrderPlusOne).has_value());
  EXPECT_FALSE(addressOfPrivateKeyHex("0x" + std::string(64, 'f')).has_value());
}

// Recovery against signatures this code did not produce.
TEST(HlAddress, RecoverAddressOfTheSdkSignatures)
{
  for (const SdkSignature& vec : kSdkSignatures)
  {
    SCOPED_TRACE(vec.sdkTest);
    RecoverableSignature sig;
    sig.r = b32FromQuantity(vec.r);
    sig.s = b32FromQuantity(vec.s);
    sig.v = vec.v;
    const auto recovered = recoverAddress(b32(vec.digest), sig);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(*recovered, kSdkAddress);
  }
}

TEST(HlAddress, RecoverAddressWithTheOtherVIsNotTheSigner)
{
  for (const SdkSignature& vec : kSdkSignatures)
  {
    SCOPED_TRACE(vec.sdkTest);
    RecoverableSignature sig;
    sig.r = b32FromQuantity(vec.r);
    sig.s = b32FromQuantity(vec.s);
    sig.v = vec.v == 27 ? 28 : 27;
    const auto recovered = recoverAddress(b32(vec.digest), sig);
    if (recovered.has_value())
    {
      EXPECT_NE(*recovered, kSdkAddress);
    }
  }
}

TEST(HlAddress, RecoverAddressOverAnotherDigestIsNotTheSigner)
{
  const SdkSignature& vec = kSdkSignatures[0];
  RecoverableSignature sig;
  sig.r = b32FromQuantity(vec.r);
  sig.s = b32FromQuantity(vec.s);
  sig.v = vec.v;
  Bytes32 digest = b32(vec.digest);
  digest[0] ^= 0x80;
  const auto recovered = recoverAddress(digest, sig);
  if (recovered.has_value())
  {
    EXPECT_NE(*recovered, kSdkAddress);
  }
}

// (r, n - s) with the other v is the same signature in its high-s form. It
// is what a signer without EIP-2 emits, and it recovers to the same key.
TEST(HlAddress, RecoverAddressOfTheHighSFormIsTheSameSigner)
{
  for (const SdkSignature& vec : kSdkSignatures)
  {
    SCOPED_TRACE(vec.sdkTest);
    RecoverableSignature sig;
    sig.r = b32FromQuantity(vec.r);
    sig.s = orderMinus(b32FromQuantity(vec.s));
    sig.v = vec.v == 27 ? 28 : 27;
    const auto recovered = recoverAddress(b32(vec.digest), sig);
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(*recovered, kSdkAddress);
  }
}

// x = 5 is not the abscissa of any point: 5^3 + 7 is not a square modulo the
// field prime. Neither is r = 0 a valid signature component.
TEST(HlAddress, RecoverAddressRefusesAnRThatIsNotOnTheCurve)
{
  for (const char* r : {"0000000000000000000000000000000000000000000000000000000000000005",
                        "0000000000000000000000000000000000000000000000000000000000000000"})
  {
    for (const int v : {27, 28})
    {
      RecoverableSignature sig;
      sig.r = b32(r);
      sig.s = b32FromQuantity(kSdkSignatures[0].s);
      sig.v = v;
      EXPECT_FALSE(recoverAddress(digestFromSeed(3), sig).has_value()) << r << " v=" << v;
    }
  }
}

// Expected msgpack bytes use the shortest integer form, str (never bin) for
// text, and float64 for every float.

TEST(HlMsgpack, NullAndBooleans)
{
  EXPECT_EQ(pack("null"), "c0");
  EXPECT_EQ(pack("false"), "c2");
  EXPECT_EQ(pack("true"), "c3");
}

TEST(HlMsgpack, NonNegativeIntegersTakeTheShortestForm)
{
  const struct
  {
    const char* json;
    const char* packed;
  } cases[] = {
      {"0", "00"},
      {"1", "01"},
      {"127", "7f"},
      {"128", "cc80"},
      {"255", "ccff"},
      {"256", "cd0100"},
      {"65535", "cdffff"},
      {"65536", "ce00010000"},
      {"4294967295", "ceffffffff"},
      {"4294967296", "cf0000000100000000"},
      {"100000000000", "cf000000174876e800"},
      {"9223372036854775807", "cf7fffffffffffffff"},
      {"9223372036854775808", "cf8000000000000000"},
      {"18446744073709551615", "cfffffffffffffffff"},
  };
  for (const auto& c : cases)
  {
    EXPECT_EQ(pack(c.json), c.packed) << c.json;
  }
}

TEST(HlMsgpack, NegativeIntegersTakeTheShortestForm)
{
  const struct
  {
    const char* json;
    const char* packed;
  } cases[] = {
      {"-1", "ff"},
      {"-32", "e0"},
      {"-33", "d0df"},
      {"-128", "d080"},
      {"-129", "d1ff7f"},
      {"-32768", "d18000"},
      {"-32769", "d2ffff7fff"},
      {"-2147483648", "d280000000"},
      {"-2147483649", "d3ffffffff7fffffff"},
      {"-9223372036854775808", "d38000000000000000"},
  };
  for (const auto& c : cases)
  {
    EXPECT_EQ(pack(c.json), c.packed) << c.json;
  }
}

// The venue reads "-0" as the integer 0, not as a float.
TEST(HlMsgpack, MinusZeroWithoutAFractionIsTheIntegerZero) { EXPECT_EQ(pack("-0"), "00"); }

// msgpack has no integer wider than 64 bits. A float64 here would be a silent
// change of value.
TEST(HlMsgpack, IntegerOutsideSixtyFourBitsIsRefused)
{
  EXPECT_EQ(pack("18446744073709551616"), "nullopt");
  EXPECT_EQ(pack("-9223372036854775809"), "nullopt");
  EXPECT_EQ(pack("{\"n\":340282366920938463463374607431768211456}"), "nullopt");
}

TEST(HlMsgpack, NumberWithAFractionOrAnExponentIsAFloat64)
{
  const struct
  {
    const char* json;
    const char* packed;
  } cases[] = {
      {"0.0", "cb0000000000000000"},  {"-0.0", "cb8000000000000000"},
      {"1.0", "cb3ff0000000000000"},  {"0.1", "cb3fb999999999999a"},
      {"1.5", "cb3ff8000000000000"},  {"-1.25", "cbbff4000000000000"},
      {"1e2", "cb4059000000000000"},  {"1E2", "cb4059000000000000"},
      {"1E-2", "cb3f847ae147ae147b"}, {"100000000000.0", "cb42374876e8000000"},
  };
  for (const auto& c : cases)
  {
    EXPECT_EQ(pack(c.json), c.packed) << c.json;
  }
}

TEST(HlMsgpack, StringLengthBoundaries)
{
  EXPECT_EQ(pack("\"\""), "a0");
  EXPECT_EQ(pack("\"a\""), "a161");
  EXPECT_EQ(pack(jsonString(31)), "bf" + repeat("61", 31));
  EXPECT_EQ(pack(jsonString(32)), "d920" + repeat("61", 32));
  EXPECT_EQ(pack(jsonString(255)), "d9ff" + repeat("61", 255));
  EXPECT_EQ(pack(jsonString(256)), "da0100" + repeat("61", 256));
  EXPECT_EQ(pack(jsonString(65535)), "daffff" + repeat("61", 65535));
  EXPECT_EQ(pack(jsonString(65536)), "db00010000" + repeat("61", 65536));
}

// U+00E9 is one character and two bytes. Sixteen of them are 32 bytes, past
// the fixstr limit that sixteen characters would still be under.
TEST(HlMsgpack, StringLengthIsCountedInUtf8Bytes)
{
  const std::string eAcute = "\xc3\xa9";
  EXPECT_EQ(pack("\"" + eAcute + "\""), "a2c3a9");
  EXPECT_EQ(pack("\"" + repeat(eAcute, 15) + "a\""), "bf" + repeat("c3a9", 15) + "61");
  EXPECT_EQ(pack("\"" + repeat(eAcute, 16) + "\""), "d920" + repeat("c3a9", 16));
  EXPECT_EQ(pack("\"" + repeat(eAcute, 128) + "\""), "da0100" + repeat("c3a9", 128));
}

TEST(HlMsgpack, StringEscapesAreDecodedBeforePacking)
{
  EXPECT_EQ(pack(R"("a\nb")"), "a3610a62");
  EXPECT_EQ(pack(R"("\"\\\/")"), "a3225c2f");
  EXPECT_EQ(pack(R"("\b\f\r\t")"), "a4080c0d09");
  EXPECT_EQ(pack(R"("\u0041")"), "a141");
  EXPECT_EQ(pack(R"("\u00e9")"), "a2c3a9");
  EXPECT_EQ(pack(R"("\u00E9")"), "a2c3a9");
  EXPECT_EQ(pack(R"("\u20ac")"), "a3e282ac");
  // A surrogate pair is one code point, four bytes of UTF-8.
  EXPECT_EQ(pack(R"("\ud800\udf48")"), "a4f0908d88");
}

TEST(HlMsgpack, ArrayLengthBoundaries)
{
  EXPECT_EQ(pack("[]"), "90");
  EXPECT_EQ(pack("[7]"), "9107");
  EXPECT_EQ(pack(jsonArray(15)), "9f" + repeat("07", 15));
  EXPECT_EQ(pack(jsonArray(16)), "dc0010" + repeat("07", 16));
  EXPECT_EQ(pack(jsonArray(65535)), "dcffff" + repeat("07", 65535));
  EXPECT_EQ(pack(jsonArray(65536)), "dd00010000" + repeat("07", 65536));
}

TEST(HlMsgpack, MapLengthBoundaries)
{
  EXPECT_EQ(pack("{}"), "80");
  EXPECT_EQ(pack("{\"a\":1}"), "81a16101");
  EXPECT_EQ(pack(jsonMap(15)), "8f" + packedMapBody(15));
  EXPECT_EQ(pack(jsonMap(16)), "de0010" + packedMapBody(16));
  EXPECT_EQ(pack(jsonMap(65535)), "deffff" + packedMapBody(65535));
  EXPECT_EQ(pack(jsonMap(65536)), "df00010000" + packedMapBody(65536));
}

// The venue hashes the bytes it receives. A map written in sorted or hashed
// key order is a different message, signed by a different apparent account.
TEST(HlMsgpack, ObjectKeysStayInDocumentOrder)
{
  EXPECT_EQ(pack(R"({"b":1,"a":2})"), "82a16201a16102");
  EXPECT_EQ(pack(R"({"a":2,"b":1})"), "82a16102a16201");
  EXPECT_EQ(pack(R"({"10":1,"9":2,"1":3})"), "83a2313001a13902a13103");
  EXPECT_EQ(pack(R"({"z":{"y":1,"x":2},"a":{"c":3,"b":4}})"),
            "82a17a82a17901a17802a16182a16303a16204");
  EXPECT_EQ(pack(R"({"type":"t","zeta":1,"alpha":2,"Mid":3,"a":4})"),
            "85a474797065a174a47a65746101a5616c70686102a34d696403a16104");
}

TEST(HlMsgpack, NestedArraysAndMaps)
{
  EXPECT_EQ(pack(R"({"a":[1,{"b":[true,null]}],"c":{}})"), "82a161920181a16292c3c0a16380");
  EXPECT_EQ(pack("[[],[[]],[1,[2,[3]]]]"), "93909190920192029103");
  EXPECT_EQ(pack(R"([1,"a",1.5,true,null,-1,{"k":[]}])"),
            "9701a161cb3ff8000000000000c3c0ff81a16b90");
}

TEST(HlMsgpack, WhitespaceBetweenTokensIsNotData)
{
  EXPECT_EQ(pack(" \t\n{ \"a\" : [ 1 , 2 ] ,\r\n \"b\" : \"x y\" }\n "),
            "82a161920102a162a3782079");
  EXPECT_EQ(pack(R"({"a":[1,2],"b":"x y"})"), "82a161920102a162a3782079");
}

// A vector from the official SDK's tests: Keccak of these bytes followed by
// the nonce and a zero byte is the connectionId that test expects.
TEST(HlMsgpack, OrderActionPacksToTheBytesTheSdkHashes)
{
  const char* action =
      R"({"type":"order","orders":[{"a":4,"b":true,"p":"1670.1","s":"0.0147","r":false,)"
      R"("t":{"limit":{"tif":"Ioc"}}}],"grouping":"na"})";
  const std::string packed =
      "83a474797065a56f72646572a66f72646572739186a16104a162c3a170a6313637302e31a173a6302e30313437"
      "a172c2a17481a56c696d697481a3746966a3496f63a867726f7570696e67a26e61";
  EXPECT_EQ(pack(action), packed);

  std::vector<uint8_t> preimage = unhex(packed);
  const uint64_t nonce = 1677777606040ULL;
  for (int shift = 56; shift >= 0; shift -= 8)
  {
    preimage.push_back(static_cast<uint8_t>(nonce >> shift));
  }
  preimage.push_back(0x00);
  EXPECT_EQ(hexOf(keccak256(preimage)),
            "0fcbeda5ae3c4950a548021552a4fea2226858c4453571bf3f24ba017eac2908");
}

TEST(HlMsgpack, DummyActionPacksItsAmountAsUint64)
{
  EXPECT_EQ(pack(R"({"type":"dummy","num":100000000000})"),
            "82a474797065a564756d6d79a36e756dcf000000174876e800");
}

TEST(HlMsgpack, TextThatIsNotJsonIsRefusedWithAReason)
{
  const char* cases[] = {
      "",
      " ",
      "{",
      "}",
      "[",
      "]",
      "[1,]",
      "[1 2]",
      "[,1]",
      "{\"a\":}",
      "{\"a\" 1}",
      "{\"a\":1,}",
      "{\"a\":1 \"b\":2}",
      "{a:1}",
      "{'a':1}",
      "{1:2}",
      "nul",
      "tru",
      "True",
      "\"abc",
      "abc",
      "\"\\x41\"",
      "\"\\u12\"",
      "\"a\nb\"",
      "01",
      "1.",
      ".5",
      "+1",
      "- 1",
      "--1",
      "1e",
      "0x10",
      "{} x",
      "{}{}",
      "[1] 2",
      "1 2",
      "{\"a\":1}}",
  };
  for (const char* text : cases)
  {
    std::string err;
    EXPECT_FALSE(msgpackFromJson(text, &err).has_value()) << "'" << text << "'";
    EXPECT_FALSE(err.empty()) << "no reason given for '" << text << "'";
  }
}

TEST(HlMsgpack, TheReasonIsOptional)
{
  EXPECT_FALSE(msgpackFromJson("{\"a\":").has_value());
  EXPECT_FALSE(msgpackFromJson("{\"a\":", nullptr).has_value());

  std::string err;
  const auto ok = msgpackFromJson("{\"a\":1}", &err);
  ASSERT_TRUE(ok.has_value());
  EXPECT_EQ(hexOf(*ok), "81a16101");
}

// A string_view is a range, not a C string: what follows it in memory is not
// part of the input, whether or not it would parse.
TEST(HlMsgpack, ReadsOnlyTheViewItIsGiven)
{
  const std::string withTail = R"({"a":1},"b":2}])";
  EXPECT_EQ(pack(std::string_view(withTail).substr(0, 7)), "81a16101");

  const std::string digits = "[12345]";
  EXPECT_EQ(pack(std::string_view(digits).substr(1, 2)), "0c");
  EXPECT_EQ(pack(std::string_view(digits).substr(0, 6)), "nullopt");
}

TEST(HlMsgpack, CallsDoNotShareState)
{
  const std::string first = pack(R"({"a":[1,2,3]})");
  EXPECT_EQ(pack("{\"a\":"), "nullopt");
  EXPECT_EQ(pack(R"({"b":"x"})"), "81a162a178");
  EXPECT_EQ(pack(R"({"a":[1,2,3]})"), first);
  EXPECT_EQ(first, "81a16193010203");
}

TEST(HlHex, FromHexTakesAnUppercasePrefix)
{
  const auto got = fromHex("0X00ABcd");
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(*got, (std::vector<uint8_t>{0x00, 0xab, 0xcd}));
}

// Nothing of a rejected key stays behind, whether the text was the wrong
// length or held a bad digit late in it.
TEST(HlHex, PrivateKeyFromHexZeroesItsOutputWhenItFails)
{
  const std::string good(64, 'a');
  for (const std::string& bad :
       {good.substr(0, 62), good + "aa", good.substr(0, 63) + "g", "0x" + good.substr(0, 63) + "z"})
  {
    SCOPED_TRACE(bad);
    Bytes32 out;
    out.fill(0x5a);
    EXPECT_FALSE(detail::privateKeyFromHex(bad, out));
    EXPECT_EQ(out, Bytes32{});
  }
  Bytes32 out{};
  EXPECT_TRUE(detail::privateKeyFromHex("0x" + good, out));
  EXPECT_EQ(out[0], 0xaa);
  EXPECT_EQ(out[31], 0xaa);
}

// A digest is reduced modulo the order before RFC 6979 derives the nonce
// from it. Digests at or above the order are rare, so this vector (computed
// independently from the RFC's steps) is the one place that is visible.
TEST(HlEcdsa, SignDigestReducesADigestAboveTheOrder)
{
  expectSignature({"digest 2^256 - 1, key 1",
                   "0000000000000000000000000000000000000000000000000000000000000001",
                   "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
                   "7cb38cc5712e9e11a767615f6080dbc111c9cdd613eb98999fd92a86bafd4540",
                   "7923ca1f4d03471d2866f776ef8a6d3cac099b427331aeb245aa9dafeddcf115", 27});
}

// v is 27 or 28, and r and s are in [1, n): anything else is not a
// signature, even where the arithmetic would still yield a point.
TEST(HlAddress, RecoverAddressRefusesComponentsOutOfRange)
{
  const SdkSignature& vec = kSdkSignatures[0];
  RecoverableSignature good;
  good.r = b32FromQuantity(vec.r);
  good.s = b32FromQuantity(vec.s);
  good.v = vec.v;
  ASSERT_TRUE(recoverAddress(b32(vec.digest), good).has_value());

  for (const int v : {0, 1, 26, 29, 31})
  {
    RecoverableSignature sig = good;
    sig.v = v;
    EXPECT_FALSE(recoverAddress(b32(vec.digest), sig).has_value()) << "v=" << v;
  }
  for (const char* s : {"0000000000000000000000000000000000000000000000000000000000000000", kOrder})
  {
    RecoverableSignature sig = good;
    sig.s = b32(s);
    EXPECT_FALSE(recoverAddress(b32(vec.digest), sig).has_value()) << "s=" << s;
  }
  // n + 2 is the abscissa of a curve point, but no r of a signature.
  RecoverableSignature sig = good;
  sig.r = b32("fffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364143");
  EXPECT_FALSE(recoverAddress(b32(vec.digest), sig).has_value());
}

// A failure inside OpenSSL leaves nothing on the thread's error queue, where
// a TLS stack on the same thread would read it as its own.
TEST(HlAddress, FailedRecoveryLeavesTheOpenSslErrorQueueEmpty)
{
  detail::clearOpenSslErrorQueue();
  ASSERT_TRUE(detail::openSslErrorQueueEmpty());
  RecoverableSignature sig;
  sig.r = b32("0000000000000000000000000000000000000000000000000000000000000005");
  sig.s = b32FromQuantity(kSdkSignatures[0].s);
  sig.v = 27;
  EXPECT_FALSE(recoverAddress(digestFromSeed(3), sig).has_value());
  EXPECT_TRUE(detail::openSslErrorQueueEmpty());
}

TEST(HlMsgpack, RepeatedKeyKeepsItsFirstPlaceAndLastValue)
{
  EXPECT_EQ(pack(R"({"a":1,"b":2,"a":3})"), "82a16103a16202");
  EXPECT_EQ(pack(R"({"a":1,"a":2,"a":3})"), "81a16103");
}
