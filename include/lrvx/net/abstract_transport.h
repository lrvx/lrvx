/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include "lrvx/engine/abstract_subsystem.h"
#include "lrvx/util/base/move_only_function.h"

namespace lrvx
{

// An error that starts with this text proves the venue did not receive the
// request, and so does an error reported before post() has returned. After any
// other one the venue may have received the request and acted on it, and only
// the venue can say.
inline constexpr std::string_view kRequestNotSent{"request not sent: "};

inline bool requestNotSent(std::string_view error) { return error.starts_with(kRequestNotSent); }

class ITransport : public ISubsystem
{
 public:
  virtual ~ITransport() = default;

  virtual void post(std::string_view url,
                    std::string_view body,
                    const std::vector<std::pair<std::string_view, std::string_view>>& headers,
                    MoveOnlyFunction<void(std::string_view)> onSuccess,
                    MoveOnlyFunction<void(std::string_view)> onError) = 0;

  // An executor asks the venue about an order whose answer was lost with a GET.
  // Not pure, so a transport that only posts still compiles; without it such an
  // order stays open until the private stream reports it.
  virtual void get(std::string_view /*url*/,
                   const std::vector<std::pair<std::string_view, std::string_view>>& /*headers*/,
                   MoveOnlyFunction<void(std::string_view)> /*onSuccess*/,
                   MoveOnlyFunction<void(std::string_view)> onError)
  {
    if (onError)
    {
      onError("request not sent: this transport has no GET");
    }
  }
};

}  // namespace lrvx
