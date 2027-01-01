# RateLimiter

Thread-safe token bucket rate limiter for controlling request/operation frequency.

## Quick Start

```cpp
#include "lrvx/util/rate_limiter.h"

// 10 requests per second
RateLimiter limiter({.capacity = 10, .refillRate = 10});

if (limiter.tryAcquire()) {
  sendRequest();
} else {
  // Rate limit exceeded
}
```

## Use Cases

- **API rate limiting** — prevent exchange bans
- **Log throttling** — avoid log spam
- **Alert throttling** — limit notification frequency
- **Order frequency** — cap orders per second

## API

### Constructor

```cpp
RateLimiter(Config config);

struct Config {
  uint32_t capacity;    // Maximum tokens in bucket
  uint32_t refillRate;  // Tokens added per second; 0 means "never refills"
};
```

`capacity` is the most that passes at once, however long the limiter was idle
before. Over `t` seconds at most `capacity + refillRate * t` tokens pass, with
any number of threads. The time of one token is rounded down to a nanosecond.

A `refillRate` of 0 is a valid configuration, not an error: the bucket becomes
a fixed burst budget of exactly `capacity` tokens, and only `reset()` brings
them back. `timeUntilAvailable()` then answers `Duration::max()` — "never" —
rather than a finite time nobody will ever reach.

```cpp
// 5 calls, ever, until the caller decides to reset
RateLimiter budget({.capacity = 5, .refillRate = 0});
```

The order executors of the connectors refuse such a budget: nobody could reset
it there, so a `RateLimitConfig` with a `refillRate` of 0 throws
`std::invalid_argument`.

### Methods

| Method | Description |
|--------|-------------|
| `tryAcquire(n)` | Try to consume n tokens. Returns true if successful. |
| `timeUntilAvailable(n)` | Duration until n tokens will be available, from the last `tryAcquire()` on. `Duration::max()` means never: the bucket does not refill, or `n` exceeds `capacity`. |
| `available()` | Tokens that were there at the last `tryAcquire()`, less those it took. It does not read the clock. |
| `reset()` | Reset to full capacity. |
| `capacity()` | Maximum tokens. |
| `refillRate()` | Tokens per second. |

## Examples

### Exchange Connector

```cpp
class BybitOrderExecutor : public IOrderExecutor {
public:
  BybitOrderExecutor()
    : _orderLimiter({.capacity = 10, .refillRate = 10})  // 10 orders/sec
  {}

  void submitOrder(const Order& order) override {
    if (!_orderLimiter.tryAcquire()) {
      reject(order, "rate limit exceeded");
      return;
    }
    sendToExchange(order);
  }

private:
  RateLimiter _orderLimiter;
};
```

### Wait for Availability

```cpp
if (!limiter.tryAcquire()) {
  auto wait = limiter.timeUntilAvailable();
  std::this_thread::sleep_for(wait);
  limiter.tryAcquire();  // Should succeed now
}
```

### Multiple Token Operations

```cpp
// Batch request costs 5 tokens
if (limiter.tryAcquire(5)) {
  sendBatchRequest();
}
```

### Log Throttling

```cpp
class ThrottledLogger {
public:
  ThrottledLogger() : _limiter({.capacity = 10, .refillRate = 1}) {}  // 1/sec burst 10

  void warn(const std::string& msg) {
    if (_limiter.tryAcquire()) {
      std::cerr << "[WARN] " << msg << "\n";
    }
  }

private:
  RateLimiter _limiter;
};
```

## Algorithm

Token bucket with continuous refill:

1. Tokens accumulate at `refillRate` per second
2. Bucket holds maximum `capacity` tokens
3. `tryAcquire(n)` consumes n tokens if available
4. The limiter keeps one number, the time at which the bucket is full again,
   and changes it with a compare-and-swap

## Thread Safety

All methods are thread-safe and lock-free. Safe for concurrent use from multiple threads.

## See Also

- [IKillSwitch](../killswitch/abstract_killswitch.md) — emergency shutdown
