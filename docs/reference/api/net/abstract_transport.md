# ITransport

`ITransport` defines an abstract interface for sending asynchronous HTTP requests, allowing components to perform remote communication with external services.

```cpp
class ITransport : public ISubsystem {
public:
  virtual ~ITransport() = default;

  virtual void post(
    std::string_view url,
    std::string_view body,
    const std::vector<std::pair<std::string_view, std::string_view>>& headers,
    MoveOnlyFunction<void(std::string_view)> onSuccess,
    MoveOnlyFunction<void(std::string_view)> onError) = 0;

  virtual void get(
    std::string_view url,
    const std::vector<std::pair<std::string_view, std::string_view>>& headers,
    MoveOnlyFunction<void(std::string_view)> onSuccess,
    MoveOnlyFunction<void(std::string_view)> onError);
};
```

`ITransport` derives from [`ISubsystem`](../engine/abstract_subsystem.md), so an implementation also
inherits `start()` and `stop()`. Both have empty default bodies — override them if the transport owns
a connection pool, an event loop, or a worker thread that must be brought up and torn down with the
engine.

## Purpose

* Provide a generic mechanism to send HTTP requests without coupling to a specific transport library or implementation.
* Enable integration with APIs, webhooks, or external risk/configuration services.

## Responsibilities

| Method   | Description                                                                                                                               |
| -------- | ----------------------------------------------------------------------------------------------------------------------------------------- |
| `post()` | Sends a POST request to the specified URL with custom headers and body. Invokes success or error callback based on result. |
| `get()` | Sends a GET request. The default calls `onError` with `request not sent: this transport has no GET`, so a transport that only posts still compiles. |
| `start()` | Inherited from `ISubsystem`. Default no-op. |
| `stop()` | Inherited from `ISubsystem`. Default no-op. |

## Telling a refused request from a lost answer

An order executor has to know whether a failed `post()` could have reached the venue. If it could not,
the order is rejected at once; if it could, the order may be working and the venue has to be asked
about it, which the Bybit and Bitget executors do with `get()`
([An order whose answer was lost](../../../explanation/connectors.md#an-order-whose-answer-was-lost)).

* An error that starts with `kRequestNotSent` (`"request not sent: "`) says that the venue did not receive
  the request. `requestNotSent(error)` tests for it.
* An error passed to `onError` before `post()` has returned is taken the same way.
* After any other error the request may have been received.

A custom transport that leaves the prefix out is safe, only slower to give up: a request that never left
is looked for at the venue before the order is rejected. A `post()` must not be repeated by the transport,
because the venue would take the second copy as another order.
