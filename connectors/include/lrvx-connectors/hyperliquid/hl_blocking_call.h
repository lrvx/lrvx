/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_json.h"

#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace lrvx::hl
{

// Runs an asynchronous request and waits for its answer.
//
// start is handed the callback the request must complete with. The state the
// callback writes to is shared, not on this frame: after a timeout the caller
// is gone, and an answer that arrives late lands in state nobody reads instead
// of in a dead stack slot.
template <typename T, typename Start>
Result<T> blockingCall(Start&& start, std::chrono::milliseconds timeout)
{
  struct State
  {
    std::mutex mu;
    std::condition_variable cv;
    std::optional<Result<T>> result;
  };
  auto state = std::make_shared<State>();

  start(std::function<void(Result<T>)>{[state](Result<T> r)
                                       {
                                         {
                                           std::lock_guard<std::mutex> lk(state->mu);
                                           if (!state->result)
                                           {
                                             state->result = std::move(r);
                                           }
                                         }
                                         state->cv.notify_all();
                                       }});

  std::unique_lock<std::mutex> lk(state->mu);
  if (!state->cv.wait_for(lk, timeout,
                          [&]
                          {
                            return state->result.has_value();
                          }))
  {
    return Result<T>{{}, "timed out after " + std::to_string(timeout.count()) + " ms"};
  }
  return std::move(*state->result);
}

}  // namespace lrvx::hl
