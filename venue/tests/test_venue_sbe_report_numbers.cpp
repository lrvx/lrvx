/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#include "lrvx-venue/messages.h"
#include "lrvx-venue/sbe_order_entry_codec.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <variant>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

constexpr uint64_t kNumber = 9;

// The number read back off the frame, or nothing when the event has no frame.
std::vector<uint64_t> numberOf(const OutboundEvent& event)
{
  std::vector<uint8_t> frame;
  SbeOrderEntryCodec::encode(event, frame, kNumber);
  if (frame.empty())
  {
    return {};
  }
  return {SbeOrderEntryCodec::seqOf(frame.data(), frame.size())};
}

// Every other field is zero, so a number read from the wrong place is not 9.
template <size_t... I>
size_t expectNumbers(std::index_sequence<I...>)
{
  size_t frames = 0;
  const auto one = [&frames](size_t index, const OutboundEvent& event)
  {
    for (const uint64_t number : numberOf(event))
    {
      ++frames;
      EXPECT_EQ(number, kNumber) << "alternative " << index << " of OutboundEvent";
    }
  };
  (one(I, OutboundEvent{std::in_place_index<I>}), ...);
  return frames;
}

// A client finds a gap by the numbers of its reports, so a report whose number
// is read from another field looks like a lost message.
TEST(SbeReportNumbers, EveryReportGivesBackItsNumber)
{
  const size_t frames =
      expectNumbers(std::make_index_sequence<std::variant_size_v<OutboundEvent>>{});
  EXPECT_EQ(frames, 12u);
}

TEST(SbeReportNumbers, TheNoteOfAnAdjustmentIsNotItsNumber)
{
  PositionAdjusted adjusted{};
  std::snprintf(adjusted.note, sizeof(adjusted.note), "LP fill 88213, broker mail 1");
  EXPECT_EQ(numberOf(OutboundEvent{adjusted}), std::vector<uint64_t>{kNumber});
}

}  // namespace
