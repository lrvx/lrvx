/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace lrvx
{

/// Token bucket rate limiter.
/// Thread-safe and lock-free (a CAS loop, so lock-free but not wait-free: a
/// thread can retry under contention).
class RateLimiter
{
 public:
  using Clock = std::chrono::steady_clock;
  using Duration = std::chrono::nanoseconds;

  struct Config
  {
    uint32_t capacity;    ///< Maximum tokens in bucket
    uint32_t refillRate;  ///< Tokens added per second; 0 means "never refills"
  };

  /// A refillRate of 0 is a valid configuration, not an error: the bucket is a
  /// fixed burst budget of exactly `capacity` tokens that only reset() brings
  /// back. It used to be guarded by an assert alone, which NDEBUG removes from
  /// every shipped build and left refill() evaluating seconds(1) / 0.
  explicit RateLimiter(Config config)
      : _capacity(config.capacity), _refillRate(config.refillRate)
  {
  }

  /// Try to acquire tokens. Returns true if successful.
  [[nodiscard]] bool tryAcquire(uint32_t tokens = 1) noexcept
  {
    // Acquire: the time is read after it, so what others took is never ahead.
    int64_t fullAt = _fullAt.load(std::memory_order_acquire);
    for (;;)
    {
      const int64_t now = clock();
      _triedAt.store(now, std::memory_order_relaxed);
      const int64_t next = std::max(fullAt, now) + tokens * nsPerToken();
      if (next - now > _capacity * nsPerToken())
      {
        return false;
      }
      if (_fullAt.compare_exchange_weak(fullAt, next, std::memory_order_acq_rel))
      {
        return true;
      }
    }
  }

  /// Time until tokens become available. Duration::max() means "never": either
  /// the bucket does not refill at all, or the request is larger than the
  /// bucket can ever hold.
  [[nodiscard]] Duration timeUntilAvailable(uint32_t tokens = 1) const noexcept
  {
    if (available() >= tokens)
    {
      return Duration::zero();
    }

    if (_refillRate == 0 || tokens > _capacity)
    {
      return Duration::max();
    }

    return Duration(std::max<int64_t>(nsUntilFull() - (_capacity - tokens) * nsPerToken(), 0));
  }

  /// Tokens that were there at the last tryAcquire(), less those it took
  uint32_t available() const noexcept
  {
    const int64_t missing = (nsUntilFull() + nsPerToken() - 1) / nsPerToken();
    return _capacity - static_cast<uint32_t>(missing);
  }

  /// Reset to full capacity
  void reset() noexcept { _fullAt.store(0, std::memory_order_relaxed); }

  uint32_t capacity() const noexcept { return _capacity; }
  uint32_t refillRate() const noexcept { return _refillRate; }

 private:
  static constexpr int64_t kNanosPerSecond = 1'000'000'000;

  /// Nanoseconds per token, never zero. A rate above one token per nanosecond
  /// would round the period down to zero and make the division in available() a
  /// division by zero; the bucket cannot be drained faster than that anyway,
  /// so clamping the period costs nothing.
  int64_t nsPerToken() const noexcept
  {
    return _refillRate == 0 ? 1 : std::max<int64_t>(kNanosPerSecond / _refillRate, 1);
  }

  /// For a bucket that never refills the time stands still.
  int64_t clock() const noexcept
  {
    return _refillRate == 0 ? 0 : Duration(Clock::now().time_since_epoch()).count();
  }

  int64_t nsUntilFull() const noexcept
  {
    const int64_t left = _fullAt.load(std::memory_order_relaxed) - _triedAt.load(std::memory_order_relaxed);
    return std::clamp<int64_t>(left, 0, _capacity * nsPerToken());
  }

  uint32_t _capacity;
  uint32_t _refillRate;
  // When the bucket is full again. This alone says whether a token is there: with
  // the tokens and the time of the last refill apart, a thread could empty the
  // bucket between the two and have it filled once more.
  std::atomic<int64_t> _fullAt{0};
  // For available() and timeUntilAvailable() only.
  std::atomic<int64_t> _triedAt{0};
};

}  // namespace lrvx
