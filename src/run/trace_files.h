/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/run/run_format_v1.h"

namespace lrvx::run::detail
{

inline constexpr RecordKind kSegmentKinds[] = {RecordKind::Signal, RecordKind::OrderEvent, RecordKind::Fill};

inline const char* segmentName(RecordKind kind)
{
  switch (kind)
  {
    case RecordKind::Signal:
      return "signals-000000.bin";
    case RecordKind::OrderEvent:
      return "orders-000000.bin";
    case RecordKind::Fill:
      return "fills-000000.bin";
    default:
      return "";
  }
}

}  // namespace lrvx::run::detail
