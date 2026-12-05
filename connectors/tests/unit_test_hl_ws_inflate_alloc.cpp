/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

// Replaces the global allocation functions to see the largest request, so it
// is an executable of its own.

#include "lrvx-connectors/hyperliquid/hl_ws_client.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <optional>
#include <string>
#include <string_view>

#include <zlib.h>

// Under a sanitizer the runtime owns the allocator, so nothing is replaced.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define LRVX_TEST_SANITIZED_ALLOCATOR 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || \
    __has_feature(memory_sanitizer)
#define LRVX_TEST_SANITIZED_ALLOCATOR 1
#endif
#endif

namespace
{
std::atomic<bool> gWatchAllocations{false};
std::atomic<size_t> gLargestAllocation{0};
}  // namespace

#ifndef LRVX_TEST_SANITIZED_ALLOCATOR

// Every unaligned form is replaced so each block is freed by the matching
// allocator. The std::align_val_t forms stay with the runtime as a set.
namespace
{

void* allocate(std::size_t n) noexcept
{
  if (gWatchAllocations.load(std::memory_order_relaxed))
  {
    size_t seen = gLargestAllocation.load(std::memory_order_relaxed);
    while (n > seen && !gLargestAllocation.compare_exchange_weak(seen, n))
    {
    }
  }
  return std::malloc(n == 0 ? 1 : n);
}

void* allocateOrThrow(std::size_t n)
{
  if (void* p = allocate(n))
  {
    return p;
  }
  throw std::bad_alloc{};
}

}  // namespace

void* operator new(std::size_t n) { return allocateOrThrow(n); }
void* operator new[](std::size_t n) { return allocateOrThrow(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return allocate(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return allocate(n); }

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

#endif

namespace
{

using lrvx::hl::inflateBase64;

std::string toBase64(std::string_view bytes)
{
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 3 <= bytes.size(); i += 3)
  {
    const uint32_t v = (static_cast<uint8_t>(bytes[i]) << 16) |
                       (static_cast<uint8_t>(bytes[i + 1]) << 8) |
                       static_cast<uint8_t>(bytes[i + 2]);
    out += kAlphabet[(v >> 18) & 63];
    out += kAlphabet[(v >> 12) & 63];
    out += kAlphabet[(v >> 6) & 63];
    out += kAlphabet[v & 63];
  }
  if (i + 1 == bytes.size())
  {
    const uint32_t v = static_cast<uint8_t>(bytes[i]) << 16;
    out += kAlphabet[(v >> 18) & 63];
    out += kAlphabet[(v >> 12) & 63];
    out += "==";
  }
  else if (i + 2 == bytes.size())
  {
    const uint32_t v =
        (static_cast<uint8_t>(bytes[i]) << 16) | (static_cast<uint8_t>(bytes[i + 1]) << 8);
    out += kAlphabet[(v >> 18) & 63];
    out += kAlphabet[(v >> 12) & 63];
    out += kAlphabet[(v >> 6) & 63];
    out += '=';
  }
  return out;
}

// Raw DEFLATE of n zero bytes.
std::string deflatedZeros(size_t n)
{
  const std::string zeros(n, '\0');
  z_stream zs{};
  if (deflateInit2(&zs, Z_BEST_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
  {
    return {};
  }
  std::string out(deflateBound(&zs, static_cast<uLong>(n)), '\0');
  zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zeros.data()));
  zs.avail_in = static_cast<uInt>(n);
  zs.next_out = reinterpret_cast<Bytef*>(out.data());
  zs.avail_out = static_cast<uInt>(out.size());
  const int ret = deflate(&zs, Z_FINISH);
  out.resize(zs.total_out);
  deflateEnd(&zs);
  return ret == Z_STREAM_END ? out : std::string{};
}

// The output limit must stop the inflating, not only reject the result.
TEST(HlWsInflate, OutputLimitBoundsTheAllocationToo)
{
#ifdef LRVX_TEST_SANITIZED_ALLOCATOR
  GTEST_SKIP() << "the sanitizer runtime owns the allocator";
#endif
  const std::string bomb = toBase64(deflatedZeros(16u << 20));
  ASSERT_FALSE(bomb.empty());
  ASSERT_LT(bomb.size(), 100'000u);

  // Shows the measure sees a large block, so the small figure below is real.
  gLargestAllocation.store(0);
  gWatchAllocations.store(true);
  const std::optional<std::string> whole = inflateBase64(bomb, 16u << 20);
  gWatchAllocations.store(false);
  ASSERT_TRUE(whole.has_value());
  ASSERT_EQ(whole->size(), 16u << 20);
  ASSERT_GE(gLargestAllocation.load(), size_t{16} << 20);

  gLargestAllocation.store(0);
  gWatchAllocations.store(true);
  const std::optional<std::string> refused = inflateBase64(bomb, 4096);
  gWatchAllocations.store(false);
  EXPECT_FALSE(refused.has_value());
  EXPECT_LT(gLargestAllocation.load(), size_t{1} << 20);
}

}  // namespace
