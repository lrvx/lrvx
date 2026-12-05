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

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/rand.h>

#include <bit>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <unordered_map>
#include <utility>

namespace lrvx::hl
{

namespace
{

constexpr size_t kKeccakRate = 136;

constexpr uint64_t kRoundConstants[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
    0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

// Rotation of each lane, and where it lands, in the order the combined rho
// and pi steps visit them starting from lane 1.
constexpr int kRotations[24] = {1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
                                27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44};
constexpr int kPiLanes[24] = {10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
                              15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1};

void keccakF1600(uint64_t st[25]) noexcept
{
  uint64_t bc[5];
  for (const uint64_t rc : kRoundConstants)
  {
    for (int i = 0; i < 5; ++i)
    {
      bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
    }
    for (int i = 0; i < 5; ++i)
    {
      const uint64_t t = bc[(i + 4) % 5] ^ std::rotl(bc[(i + 1) % 5], 1);
      for (int j = 0; j < 25; j += 5)
      {
        st[j + i] ^= t;
      }
    }

    uint64_t t = st[1];
    for (int i = 0; i < 24; ++i)
    {
      const int j = kPiLanes[i];
      const uint64_t lane = st[j];
      st[j] = std::rotl(t, kRotations[i]);
      t = lane;
    }

    for (int j = 0; j < 25; j += 5)
    {
      for (int i = 0; i < 5; ++i)
      {
        bc[i] = st[j + i];
      }
      for (int i = 0; i < 5; ++i)
      {
        st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
      }
    }

    st[0] ^= rc;
  }
}

// Lanes are little-endian whatever the host's byte order.
void absorbByte(uint64_t st[25], size_t pos, uint8_t b) noexcept
{
  st[pos / 8] ^= static_cast<uint64_t>(b) << (8 * (pos % 8));
}

}  // namespace

Bytes32 keccak256(std::span<const uint8_t> data)
{
  uint64_t st[25] = {};
  size_t offset = 0;
  while (data.size() - offset >= kKeccakRate)
  {
    for (size_t i = 0; i < kKeccakRate; ++i)
    {
      absorbByte(st, i, data[offset + i]);
    }
    keccakF1600(st);
    offset += kKeccakRate;
  }
  const size_t tail = data.size() - offset;
  for (size_t i = 0; i < tail; ++i)
  {
    absorbByte(st, i, data[offset + i]);
  }
  // The original Keccak padding: 0x01, not SHA-3's 0x06.
  absorbByte(st, tail, 0x01);
  absorbByte(st, kKeccakRate - 1, 0x80);
  keccakF1600(st);

  Bytes32 out{};
  for (size_t i = 0; i < out.size(); ++i)
  {
    out[i] = static_cast<uint8_t>(st[i / 8] >> (8 * (i % 8)));
  }
  return out;
}

Bytes32 keccak256(std::string_view data)
{
  return keccak256(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
}

namespace
{

constexpr char kHexDigits[] = "0123456789abcdef";

int hexValue(char c) noexcept
{
  if (c >= '0' && c <= '9')
  {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f')
  {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F')
  {
    return c - 'A' + 10;
  }
  return -1;
}

std::string_view stripHexPrefix(std::string_view hex) noexcept
{
  if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X'))
  {
    hex.remove_prefix(2);
  }
  return hex;
}

}  // namespace

std::string toHex(std::span<const uint8_t> data)
{
  std::string out;
  out.reserve(2 + data.size() * 2);
  out += "0x";
  for (const uint8_t b : data)
  {
    out += kHexDigits[b >> 4];
    out += kHexDigits[b & 15];
  }
  return out;
}

std::string toQuantityHex(std::span<const uint8_t> data)
{
  std::string out = "0x";
  bool started = false;
  for (const uint8_t b : data)
  {
    for (const int nib : {b >> 4, b & 15})
    {
      if (nib != 0 || started)
      {
        out += kHexDigits[nib];
        started = true;
      }
    }
  }
  if (!started)
  {
    out += '0';
  }
  return out;
}

std::optional<std::vector<uint8_t>> fromHex(std::string_view hex)
{
  hex = stripHexPrefix(hex);
  if (hex.size() % 2 != 0)
  {
    return std::nullopt;
  }
  std::vector<uint8_t> out(hex.size() / 2);
  for (size_t i = 0; i < out.size(); ++i)
  {
    const int hi = hexValue(hex[2 * i]);
    const int lo = hexValue(hex[2 * i + 1]);
    if (hi < 0 || lo < 0)
    {
      return std::nullopt;
    }
    out[i] = static_cast<uint8_t>(hi * 16 + lo);
  }
  return out;
}

namespace detail
{

bool privateKeyFromHex(std::string_view hex, Bytes32& out) noexcept
{
  hex = stripHexPrefix(hex);
  if (hex.size() != 2 * out.size())
  {
    out.fill(0);
    return false;
  }
  for (size_t i = 0; i < out.size(); ++i)
  {
    const int hi = hexValue(hex[2 * i]);
    const int lo = hexValue(hex[2 * i + 1]);
    if (hi < 0 || lo < 0)
    {
      cleanse(out.data(), out.size());
      return false;
    }
    out[i] = static_cast<uint8_t>(hi * 16 + lo);
  }
  return true;
}

void cleanse(void* p, size_t n) noexcept { OPENSSL_cleanse(p, n); }

bool openSslErrorQueueEmpty() noexcept { return ERR_peek_error() == 0; }

void clearOpenSslErrorQueue() noexcept { ERR_clear_error(); }

}  // namespace detail

namespace
{

struct BnFree
{
  void operator()(BIGNUM* b) const noexcept { BN_clear_free(b); }
};
struct BnCtxFree
{
  void operator()(BN_CTX* c) const noexcept { BN_CTX_free(c); }
};
struct GroupFree
{
  void operator()(EC_GROUP* g) const noexcept { EC_GROUP_free(g); }
};
struct PointFree
{
  void operator()(EC_POINT* p) const noexcept { EC_POINT_clear_free(p); }
};
struct MdCtxFree
{
  void operator()(EVP_MD_CTX* c) const noexcept { EVP_MD_CTX_free(c); }
};

using Bn = std::unique_ptr<BIGNUM, BnFree>;
using BnCtx = std::unique_ptr<BN_CTX, BnCtxFree>;
using Group = std::unique_ptr<EC_GROUP, GroupFree>;
using Point = std::unique_ptr<EC_POINT, PointFree>;
using MdCtx = std::unique_ptr<EVP_MD_CTX, MdCtxFree>;

// A failed OpenSSL call leaves an entry on the thread's error queue, and a TLS
// stack on the same thread reads that queue to classify its own failures. Each
// public function takes back whatever it added, and nothing else.
class ErrorQueueMark
{
 public:
  ErrorQueueMark() noexcept { ERR_set_mark(); }
  ~ErrorQueueMark() { ERR_pop_to_mark(); }
  ErrorQueueMark(const ErrorQueueMark&) = delete;
  ErrorQueueMark& operator=(const ErrorQueueMark&) = delete;
};

// A BIGNUM that holds a key, a nonce or a value derived from them: allocated
// from the secure heap when the program set one up, kept off the
// variable-time code paths, and zeroed when freed.
Bn secretBn()
{
  Bn b(BN_secure_new());
  if (b)
  {
    BN_set_flags(b.get(), BN_FLG_CONSTTIME);
  }
  return b;
}

// Zeroes a fixed-size buffer when it leaves scope, whichever way it leaves.
template <size_t N>
struct Wiped
{
  std::array<uint8_t, N> bytes{};
  ~Wiped() { detail::cleanse(bytes.data(), bytes.size()); }
  uint8_t* data() noexcept { return bytes.data(); }
  const uint8_t* data() const noexcept { return bytes.data(); }
  static constexpr size_t size() noexcept { return N; }
};

// The curve and the scratch space every operation needs. A group is a few
// microseconds to build and holding none between calls leaves nothing to
// share between threads or to tear down at exit.
struct Curve
{
  Group group{EC_GROUP_new_by_curve_name(NID_secp256k1)};
  BnCtx ctx{BN_CTX_secure_new()};
  const BIGNUM* order{nullptr};

  Curve()
  {
    if (group)
    {
      order = EC_GROUP_get0_order(group.get());
    }
  }

  bool ok() const noexcept { return group && ctx && order; }
};

// 1 <= key < n, compared on the bytes so the key never meets a BIGNUM before
// it is known to be one.
bool isValidScalar(const Bytes32& key) noexcept
{
  static constexpr Bytes32 kOrder = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                     0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
                                     0xba, 0xae, 0xdc, 0xe6, 0xaf, 0x48, 0xa0, 0x3b,
                                     0xbf, 0xd2, 0x5e, 0x8c, 0xd0, 0x36, 0x41, 0x41};
  uint8_t any = 0;
  for (const uint8_t b : key)
  {
    any |= b;
  }
  return any != 0 && key < kOrder;
}

bool toBytes32(const BIGNUM* b, uint8_t* out) noexcept { return BN_bn2binpad(b, out, 32) == 32; }

bool sha256(std::initializer_list<std::span<const uint8_t>> parts, uint8_t out[32]) noexcept
{
  MdCtx md(EVP_MD_CTX_new());
  if (!md || EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) != 1)
  {
    return false;
  }
  for (const auto& part : parts)
  {
    if (!part.empty() && EVP_DigestUpdate(md.get(), part.data(), part.size()) != 1)
    {
      return false;
    }
  }
  unsigned int len = 0;
  return EVP_DigestFinal_ex(md.get(), out, &len) == 1 && len == 32;
}

// HMAC-SHA256 with a 32-byte key, written over the digest so it is the same
// code on every OpenSSL from 1.1.1 on: HMAC() is deprecated in 3.0 and
// EVP_MAC does not exist before it.
bool hmacSha256(const uint8_t key[32], std::initializer_list<std::span<const uint8_t>> parts,
                uint8_t out[32]) noexcept
{
  Wiped<64> ipad;
  Wiped<64> opad;
  for (size_t i = 0; i < 64; ++i)
  {
    const uint8_t k = i < 32 ? key[i] : uint8_t{0};
    ipad.bytes[i] = static_cast<uint8_t>(k ^ 0x36);
    opad.bytes[i] = static_cast<uint8_t>(k ^ 0x5c);
  }
  Wiped<32> inner;

  MdCtx md(EVP_MD_CTX_new());
  if (!md || EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) != 1 ||
      EVP_DigestUpdate(md.get(), ipad.data(), ipad.size()) != 1)
  {
    return false;
  }
  for (const auto& part : parts)
  {
    if (!part.empty() && EVP_DigestUpdate(md.get(), part.data(), part.size()) != 1)
    {
      return false;
    }
  }
  unsigned int len = 0;
  if (EVP_DigestFinal_ex(md.get(), inner.data(), &len) != 1 || len != 32)
  {
    return false;
  }
  return sha256({std::span<const uint8_t>(opad.data(), opad.size()),
                 std::span<const uint8_t>(inner.data(), inner.size())},
                out);
}

// The HMAC-DRBG of RFC 6979 section 3.2 for SHA-256 over a 256-bit order,
// where bits2int is the identity and bits2octets one conditional subtraction.
class Rfc6979
{
 public:
  Rfc6979(const Bytes32& key, const uint8_t h1modn[32]) noexcept
  {
    _v.bytes.fill(0x01);
    _k.bytes.fill(0x00);
    const std::span<const uint8_t> x(key.data(), key.size());
    const std::span<const uint8_t> h(h1modn, 32);
    for (const uint8_t sep : {uint8_t{0x00}, uint8_t{0x01}})
    {
      _ok = _ok &&
            hmacSha256(_k.data(), {view(_v), std::span<const uint8_t>(&sep, 1), x, h}, _k.data()) &&
            hmacSha256(_k.data(), {view(_v)}, _v.data());
    }
  }

  // The next candidate nonce, before the range check.
  bool next(uint8_t out[32]) noexcept
  {
    if (_started)
    {
      const uint8_t zero = 0x00;
      _ok = _ok &&
            hmacSha256(_k.data(), {view(_v), std::span<const uint8_t>(&zero, 1)}, _k.data()) &&
            hmacSha256(_k.data(), {view(_v)}, _v.data());
    }
    _started = true;
    _ok = _ok && hmacSha256(_k.data(), {view(_v)}, _v.data());
    if (_ok)
    {
      std::memcpy(out, _v.data(), 32);
    }
    return _ok;
  }

 private:
  static std::span<const uint8_t> view(const Wiped<32>& w) noexcept
  {
    return std::span<const uint8_t>(w.data(), w.size());
  }

  Wiped<32> _v;
  Wiped<32> _k;
  bool _ok{true};
  bool _started{false};
};

// "0x" and the last 20 bytes of the Keccak of the 64 coordinate bytes.
std::optional<std::string> addressOfPoint(const Curve& c, const EC_POINT* p)
{
  if (EC_POINT_is_at_infinity(c.group.get(), p) == 1)
  {
    return std::nullopt;
  }
  uint8_t raw[65];
  if (EC_POINT_point2oct(c.group.get(), p, POINT_CONVERSION_UNCOMPRESSED, raw, sizeof(raw),
                         c.ctx.get()) != sizeof(raw))
  {
    return std::nullopt;
  }
  const Bytes32 h = keccak256(std::span<const uint8_t>(raw + 1, 64));
  return toHex(std::span<const uint8_t>(h.data() + 12, 20));
}

// Upper bound on nonce candidates. Each one fails with probability about
// 2^-127; reaching the bound means the HMAC itself is broken.
constexpr int kMaxNonceTries = 64;

// A uniform scalar in [1, n-1] from the private DRBG, by rejection. false
// when the generator fails; there is no fallback.
bool randomScalar(BIGNUM* out)
{
  Wiped<32> raw;
  for (int attempt = 0; attempt < kMaxNonceTries; ++attempt)
  {
    if (RAND_priv_bytes(raw.data(), static_cast<int>(raw.size())) != 1)
    {
      return false;
    }
    Bytes32 candidate;
    std::memcpy(candidate.data(), raw.data(), raw.size());
    const bool inRange = isValidScalar(candidate);
    detail::cleanse(candidate.data(), candidate.size());
    if (inRange)
    {
      if (!BN_bin2bn(raw.data(), static_cast<int>(raw.size()), out))
      {
        return false;
      }
      BN_set_flags(out, BN_FLG_CONSTTIME);
      return true;
    }
  }
  return false;
}

}  // namespace

std::optional<RecoverableSignature> signDigest(const Bytes32& digest, const Bytes32& privateKey)
{
  if (!isValidScalar(privateKey))
  {
    return std::nullopt;
  }
  const ErrorQueueMark mark;
  Curve c;
  if (!c.ok())
  {
    return std::nullopt;
  }
  const EC_GROUP* g = c.group.get();
  BN_CTX* ctx = c.ctx.get();
  const BIGNUM* n = c.order;

  Bn d = secretBn();
  Bn z(BN_new());
  Bn halfN(BN_new());
  Bn nMinus2(BN_new());
  Bn k = secretBn();
  Bn blind = secretBn();
  Bn kb = secretBn();
  Bn kbInv = secretBn();
  Bn bd = secretBn();
  Bn brd = secretBn();
  Bn bz = secretBn();
  Bn sum = secretBn();
  Bn s = secretBn();
  Bn x(BN_new());
  Bn y(BN_new());
  Point big(EC_POINT_new(g));
  if (!d || !z || !halfN || !nMinus2 || !k || !blind || !kb || !kbInv || !bd || !brd || !bz ||
      !sum || !s || !x || !y || !big)
  {
    return std::nullopt;
  }

  // RFC 6979 bits2octets: the digest reduced modulo n.
  uint8_t h1[32];
  if (!BN_bin2bn(privateKey.data(), 32, d.get()))
  {
    return std::nullopt;
  }
  BN_set_flags(d.get(), BN_FLG_CONSTTIME);
  if (!BN_bin2bn(digest.data(), 32, z.get()) || !BN_nnmod(z.get(), z.get(), n, ctx) ||
      !toBytes32(z.get(), h1) || !BN_rshift1(halfN.get(), n) || !BN_copy(nMinus2.get(), n) ||
      !BN_sub_word(nMinus2.get(), 2))
  {
    return std::nullopt;
  }

  Rfc6979 drbg(privateKey, h1);
  Wiped<32> kBytes;
  for (int attempt = 0; attempt < kMaxNonceTries; ++attempt)
  {
    if (!drbg.next(kBytes.data()))
    {
      return std::nullopt;
    }
    Bytes32 candidate;
    std::memcpy(candidate.data(), kBytes.data(), 32);
    const bool inRange = isValidScalar(candidate);
    detail::cleanse(candidate.data(), candidate.size());
    if (!inRange)
    {
      continue;
    }
    if (!BN_bin2bn(kBytes.data(), 32, k.get()))
    {
      return std::nullopt;
    }
    BN_set_flags(k.get(), BN_FLG_CONSTTIME);

    // A scalar with no second point goes down OpenSSL's constant-time ladder.
    if (EC_POINT_mul(g, big.get(), k.get(), nullptr, nullptr, ctx) != 1 ||
        EC_POINT_get_affine_coordinates(g, big.get(), x.get(), y.get(), ctx) != 1)
    {
      return std::nullopt;
    }
    // r is x mod n. An x at or above n needs recovery ids 2 and 3, which an
    // Ethereum v cannot carry, so that nonce is skipped like an r of zero;
    // the chance of meeting one is about 2^-128.
    if (BN_cmp(x.get(), n) >= 0 || BN_is_zero(x.get()))
    {
      continue;
    }

    // s = k^-1 (z + r d) mod n, computed as (k b)^-1 (b z + b r d) for a
    // fresh random b: BN_mod_mul and BN_mod_add make no constant-time
    // promise, so every product they reduce, every sum and the value
    // inverted carry a factor the caller cannot know. The inverse is by
    // Fermat in constant time.
    if (!randomScalar(blind.get()) || BN_mod_mul(kb.get(), k.get(), blind.get(), n, ctx) != 1 ||
        BN_mod_exp_mont_consttime(kbInv.get(), kb.get(), nMinus2.get(), n, ctx, nullptr) != 1 ||
        BN_mod_mul(bd.get(), blind.get(), d.get(), n, ctx) != 1 ||
        BN_mod_mul(brd.get(), bd.get(), x.get(), n, ctx) != 1 ||
        BN_mod_mul(bz.get(), blind.get(), z.get(), n, ctx) != 1 ||
        BN_mod_add(sum.get(), bz.get(), brd.get(), n, ctx) != 1 ||
        BN_mod_mul(s.get(), kbInv.get(), sum.get(), n, ctx) != 1)
    {
      return std::nullopt;
    }
    BN_clear(blind.get());
    if (BN_is_zero(s.get()))
    {
      continue;
    }

    int recId = BN_is_odd(y.get()) ? 1 : 0;
    if (BN_cmp(s.get(), halfN.get()) > 0)
    {
      if (BN_sub(s.get(), n, s.get()) != 1)
      {
        return std::nullopt;
      }
      recId ^= 1;
    }

    RecoverableSignature sig;
    if (!toBytes32(x.get(), sig.r.data()) || !toBytes32(s.get(), sig.s.data()))
    {
      return std::nullopt;
    }
    sig.v = 27 + recId;
    return sig;
  }
  return std::nullopt;
}

std::optional<std::string> addressOf(const Bytes32& privateKey)
{
  if (!isValidScalar(privateKey))
  {
    return std::nullopt;
  }
  const ErrorQueueMark mark;
  Curve c;
  if (!c.ok())
  {
    return std::nullopt;
  }
  Bn d = secretBn();
  Point pub(EC_POINT_new(c.group.get()));
  if (!d || !pub || !BN_bin2bn(privateKey.data(), 32, d.get()))
  {
    return std::nullopt;
  }
  BN_set_flags(d.get(), BN_FLG_CONSTTIME);
  if (EC_POINT_mul(c.group.get(), pub.get(), d.get(), nullptr, nullptr, c.ctx.get()) != 1)
  {
    return std::nullopt;
  }
  return addressOfPoint(c, pub.get());
}

std::optional<std::string> addressOfPrivateKeyHex(std::string_view privateKeyHex)
{
  Bytes32 key;
  if (!detail::privateKeyFromHex(privateKeyHex, key))
  {
    return std::nullopt;
  }
  auto address = addressOf(key);
  detail::cleanse(key.data(), key.size());
  return address;
}

std::optional<std::string> recoverAddress(const Bytes32& digest, const RecoverableSignature& sig)
{
  if (sig.v != 27 && sig.v != 28)
  {
    return std::nullopt;
  }
  if (!isValidScalar(sig.r) || !isValidScalar(sig.s))
  {
    return std::nullopt;
  }
  const ErrorQueueMark mark;
  Curve c;
  if (!c.ok())
  {
    return std::nullopt;
  }
  const EC_GROUP* g = c.group.get();
  BN_CTX* ctx = c.ctx.get();
  const BIGNUM* n = c.order;

  Bn r(BN_bin2bn(sig.r.data(), 32, nullptr));
  Bn s(BN_bin2bn(sig.s.data(), 32, nullptr));
  Bn z(BN_bin2bn(digest.data(), 32, nullptr));
  Bn rInv(BN_new());
  Bn u1(BN_new());
  Bn u2(BN_new());
  Point big(EC_POINT_new(g));
  Point q(EC_POINT_new(g));
  if (!r || !s || !z || !rInv || !u1 || !u2 || !big || !q)
  {
    return std::nullopt;
  }

  // R is the point with abscissa r and the y parity v names; an r that is no
  // abscissa fails here.
  if (EC_POINT_set_compressed_coordinates(g, big.get(), r.get(), sig.v - 27, ctx) != 1)
  {
    return std::nullopt;
  }

  // Q = r^-1 (s R - z G) = (-z r^-1) G + (s r^-1) R.
  if (!BN_mod_inverse(rInv.get(), r.get(), n, ctx) || !BN_nnmod(z.get(), z.get(), n, ctx) ||
      BN_mod_mul(u1.get(), z.get(), rInv.get(), n, ctx) != 1 ||
      BN_mod_sub(u1.get(), n, u1.get(), n, ctx) != 1 ||
      BN_mod_mul(u2.get(), s.get(), rInv.get(), n, ctx) != 1 ||
      EC_POINT_mul(g, q.get(), u1.get(), big.get(), u2.get(), ctx) != 1)
  {
    return std::nullopt;
  }
  return addressOfPoint(c, q.get());
}

namespace
{

class Packer
{
 public:
  explicit Packer(std::vector<uint8_t>& out) : _out(out) {}

  bool value(simdjson::dom::element e, std::string& err)
  {
    switch (e.type())
    {
      case simdjson::dom::element_type::NULL_VALUE:
        _out.push_back(0xc0);
        return true;
      case simdjson::dom::element_type::BOOL:
        _out.push_back(e.get_bool().value_unsafe() ? uint8_t{0xc3} : uint8_t{0xc2});
        return true;
      case simdjson::dom::element_type::INT64:
      {
        const int64_t v = e.get_int64().value_unsafe();
        if (v >= 0)
        {
          unsignedInt(static_cast<uint64_t>(v));
        }
        else
        {
          negativeInt(v);
        }
        return true;
      }
      case simdjson::dom::element_type::UINT64:
        unsignedInt(e.get_uint64().value_unsafe());
        return true;
      case simdjson::dom::element_type::DOUBLE:
        _out.push_back(0xcb);
        be(std::bit_cast<uint64_t>(e.get_double().value_unsafe()), 8);
        return true;
      case simdjson::dom::element_type::STRING:
        return string(e.get_string().value_unsafe(), err);
      case simdjson::dom::element_type::ARRAY:
        return array(e.get_array().value_unsafe(), err);
      case simdjson::dom::element_type::OBJECT:
        return object(e.get_object().value_unsafe(), err);
    }
    err = "unsupported JSON value";
    return false;
  }

 private:
  void be(uint64_t v, int bytes)
  {
    for (int shift = 8 * (bytes - 1); shift >= 0; shift -= 8)
    {
      _out.push_back(static_cast<uint8_t>(v >> shift));
    }
  }

  void unsignedInt(uint64_t v)
  {
    if (v <= 0x7f)
    {
      _out.push_back(static_cast<uint8_t>(v));
    }
    else if (v <= 0xff)
    {
      _out.push_back(0xcc);
      be(v, 1);
    }
    else if (v <= 0xffff)
    {
      _out.push_back(0xcd);
      be(v, 2);
    }
    else if (v <= 0xffffffffULL)
    {
      _out.push_back(0xce);
      be(v, 4);
    }
    else
    {
      _out.push_back(0xcf);
      be(v, 8);
    }
  }

  void negativeInt(int64_t v)
  {
    const auto bits = static_cast<uint64_t>(v);
    if (v >= -32)
    {
      _out.push_back(static_cast<uint8_t>(bits));
    }
    else if (v >= -128)
    {
      _out.push_back(0xd0);
      be(bits, 1);
    }
    else if (v >= -32768)
    {
      _out.push_back(0xd1);
      be(bits, 2);
    }
    else if (v >= -2147483648LL)
    {
      _out.push_back(0xd2);
      be(bits, 4);
    }
    else
    {
      _out.push_back(0xd3);
      be(bits, 8);
    }
  }

  bool string(std::string_view s, std::string& err)
  {
    const size_t n = s.size();
    if (n <= 31)
    {
      _out.push_back(static_cast<uint8_t>(0xa0 | n));
    }
    else if (n <= 0xff)
    {
      _out.push_back(0xd9);
      be(n, 1);
    }
    else if (n <= 0xffff)
    {
      _out.push_back(0xda);
      be(n, 2);
    }
    else if (n <= 0xffffffffULL)
    {
      _out.push_back(0xdb);
      be(n, 4);
    }
    else
    {
      err = "string too long for msgpack";
      return false;
    }
    _out.insert(_out.end(), s.begin(), s.end());
    return true;
  }

  bool header(size_t n, uint8_t fix, uint8_t c16, uint8_t c32, std::string& err)
  {
    if (n <= 15)
    {
      _out.push_back(static_cast<uint8_t>(fix | n));
    }
    else if (n <= 0xffff)
    {
      _out.push_back(c16);
      be(n, 2);
    }
    else if (n <= 0xffffffffULL)
    {
      _out.push_back(c32);
      be(n, 4);
    }
    else
    {
      err = "container too large for msgpack";
      return false;
    }
    return true;
  }

  bool array(simdjson::dom::array arr, std::string& err)
  {
    if (!header(arr.size(), 0x90, 0xdc, 0xdd, err))
    {
      return false;
    }
    for (const simdjson::dom::element item : arr)
    {
      if (!value(item, err))
      {
        return false;
      }
    }
    return true;
  }

  // A repeated key is kept once, at its first position, with its last value,
  // which is how the venue reads such an object.
  bool object(simdjson::dom::object obj, std::string& err)
  {
    std::vector<std::pair<std::string_view, simdjson::dom::element>> members;
    std::unordered_map<std::string_view, size_t> index;
    members.reserve(obj.size());
    index.reserve(obj.size());
    for (const simdjson::dom::key_value_pair kv : obj)
    {
      const auto [it, inserted] = index.try_emplace(kv.key, members.size());
      if (inserted)
      {
        members.emplace_back(kv.key, kv.value);
      }
      else
      {
        members[it->second].second = kv.value;
      }
    }
    if (!header(members.size(), 0x80, 0xde, 0xdf, err))
    {
      return false;
    }
    for (const auto& [key, val] : members)
    {
      if (!string(key, err) || !value(val, err))
      {
        return false;
      }
    }
    return true;
  }

  std::vector<uint8_t>& _out;
};

}  // namespace

std::optional<std::vector<uint8_t>> msgpackFromJson(std::string_view json, std::string* err)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (const auto code = parser.parse(json.data(), json.size()).get(root); code != simdjson::SUCCESS)
  {
    if (err)
    {
      *err = detail::parseFailure(json, code);
    }
    return std::nullopt;
  }
  std::vector<uint8_t> out;
  out.reserve(json.size());
  std::string reason;
  if (!Packer(out).value(root, reason))
  {
    if (err)
    {
      *err = std::move(reason);
    }
    return std::nullopt;
  }
  return out;
}

}  // namespace lrvx::hl
