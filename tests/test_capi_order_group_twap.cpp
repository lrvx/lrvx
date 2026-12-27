/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/capi/lrvx_capi.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace
{
constexpr uint8_t kBuy = 0;
constexpr uint8_t kSell = 1;
constexpr uint8_t kAllOrNothing = 1;
constexpr uint8_t kCancelLeg = 0;
constexpr uint8_t kRevertLeg = 1;
constexpr uint8_t kGroupPartiallyFilled = 2;
constexpr uint8_t kLegPartiallyFilled = 2;
constexpr uint8_t kLegFilled = 3;
constexpr int64_t kOne = 100'000'000;
constexpr int64_t kUntouched = -7;

// kind, leg, order id or symbol, side, raw quantity
using Slots = std::array<int64_t, 5>;

std::vector<Slots> actions(LrvxOrderGroupHandle g, uint32_t room)
{
  std::vector<int64_t> buf((room + 1) * 5, kUntouched);
  const uint32_t n = lrvx_order_group_recommended_actions(g, buf.data(), room);
  std::vector<Slots> out;
  for (uint32_t i = 0; i < n && i < room; ++i)
  {
    out.push_back({buf[i * 5], buf[i * 5 + 1], buf[i * 5 + 2], buf[i * 5 + 3], buf[i * 5 + 4]});
  }
  for (size_t i = out.size() * 5; i < buf.size(); ++i)
  {
    EXPECT_EQ(buf[i], kUntouched) << "slot " << i << " behind the last action";
  }
  return out;
}

// Buy 1.0 of symbol 1 (order 100) and sell 1.0 of symbol 2 (order 101).
LrvxOrderGroupHandle pairGroup()
{
  auto g = lrvx_order_group_create(1, kAllOrNothing);
  lrvx_order_group_add_market_leg(g, 1, kBuy, kOne);
  lrvx_order_group_add_market_leg(g, 2, kSell, kOne);
  lrvx_order_group_record_submit(g, 0, 100);
  lrvx_order_group_record_submit(g, 1, 101);
  return g;
}
}  // namespace

TEST(CapiOrderGroup, FortyLegsGiveACancelAndARevertEach)
{
  constexpr uint32_t kLegs = 40;
  auto g = lrvx_order_group_create(1, kAllOrNothing);
  for (uint32_t i = 0; i < kLegs; ++i)
  {
    ASSERT_EQ(lrvx_order_group_add_market_leg(g, 1 + i, i % 2 ? kSell : kBuy, kOne), i);
    lrvx_order_group_record_submit(g, i, 100 + i);
    lrvx_order_group_record_fill(g, i, (i + 1) * 1000);
  }
  EXPECT_TRUE(actions(g, 80).empty());
  lrvx_order_group_record_failure(g, 0);

  std::vector<Slots> expected;
  for (uint32_t i = 1; i < kLegs; ++i)
  {
    expected.push_back({kCancelLeg, i, 100 + i, 0, 0});
  }
  for (uint32_t i = 0; i < kLegs; ++i)
  {
    expected.push_back({kRevertLeg, i, 1 + i, i % 2 ? kBuy : kSell, (i + 1) * 1000});
  }
  ASSERT_EQ(expected.size(), 79u);
  EXPECT_EQ(actions(g, 80), expected);

  for (const auto& a : expected)
  {
    lrvx_order_group_mark_action_dispatched(g, static_cast<uint32_t>(a[1]),
                                            static_cast<uint8_t>(a[0]));
  }
  EXPECT_TRUE(actions(g, 80).empty());

  // Only what filled after the revert is offered next.
  lrvx_order_group_record_fill(g, 39, kOne);
  EXPECT_EQ(actions(g, 80), (std::vector<Slots>{{kRevertLeg, 39, 40, kBuy, kOne - 40'000}}));
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, MarkDispatchedCoversTheGivenQuantity)
{
  auto g = pairGroup();
  lrvx_order_group_record_fill(g, 0, 60'000'001);
  lrvx_order_group_record_cancel(g, 0);
  lrvx_order_group_record_failure(g, 1);
  const auto sent = actions(g, 4);
  ASSERT_EQ(sent, (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 60'000'001}}));

  lrvx_order_group_record_fill(g, 0, 90'000'000);
  ASSERT_EQ(actions(g, 4), (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 90'000'000}}));
  lrvx_order_group_mark_dispatched(g, sent[0].data());
  EXPECT_EQ(actions(g, 4), (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 29'999'999}}));
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, QuantitiesAreMarkedAsRawIntegers)
{
  // The first does not survive a division by 1e8 and back, the second a double.
  for (const int64_t filled : {int64_t{29}, int64_t{9'007'199'254'740'993}})
  {
    SCOPED_TRACE(filled);
    auto g = lrvx_order_group_create(1, kAllOrNothing);
    lrvx_order_group_add_market_leg(g, 1, kBuy, filled + 1);
    lrvx_order_group_add_market_leg(g, 2, kSell, kOne);
    lrvx_order_group_record_submit(g, 0, 100);
    lrvx_order_group_record_fill(g, 0, filled);
    lrvx_order_group_record_cancel(g, 0);
    lrvx_order_group_record_failure(g, 1);
    const auto sent = actions(g, 4);
    ASSERT_EQ(sent, (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, filled}}));
    lrvx_order_group_mark_dispatched(g, sent[0].data());
    EXPECT_TRUE(actions(g, 4).empty());
    lrvx_order_group_destroy(g);
  }
}

TEST(CapiOrderGroup, SmallBufferGetsTheFirstActions)
{
  auto g = pairGroup();
  lrvx_order_group_record_fill(g, 0, 60'000'000);
  lrvx_order_group_record_failure(g, 1);
  const Slots cancel{kCancelLeg, 0, 100, 0, 0};
  const Slots revert{kRevertLeg, 0, 1, kSell, 60'000'000};

  Slots slots{};
  slots.fill(kUntouched);
  EXPECT_EQ(lrvx_order_group_recommended_actions(g, slots.data(), 0), 0u);
  EXPECT_EQ(lrvx_order_group_recommended_actions(g, nullptr, 2), 0u);
  EXPECT_EQ(slots[0], kUntouched);
  EXPECT_EQ(lrvx_order_group_recommended_actions(g, slots.data(), 1), 1u);
  EXPECT_EQ(slots, cancel);

  // One at a time, the way the bindings dispatch.
  EXPECT_EQ(actions(g, 1), std::vector<Slots>{cancel});
  lrvx_order_group_mark_dispatched(g, cancel.data());
  EXPECT_EQ(actions(g, 1), std::vector<Slots>{revert});
  lrvx_order_group_mark_dispatched(g, revert.data());
  EXPECT_TRUE(actions(g, 1).empty());
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, MarkByKindLeavesTheActionThatDidNotFit)
{
  auto g = pairGroup();
  lrvx_order_group_record_fill(g, 0, 60'000'000);
  lrvx_order_group_record_failure(g, 1);
  const Slots cancel{kCancelLeg, 0, 100, 0, 0};
  const Slots revert{kRevertLeg, 0, 1, kSell, 60'000'000};

  ASSERT_EQ(actions(g, 1), std::vector<Slots>{cancel});
  lrvx_order_group_mark_action_dispatched(g, 0, kRevertLeg);
  EXPECT_EQ(actions(g, 4), (std::vector<Slots>{cancel, revert}));

  ASSERT_EQ(actions(g, 1), std::vector<Slots>{cancel});
  lrvx_order_group_mark_action_dispatched(g, 0, kCancelLeg);
  EXPECT_EQ(actions(g, 1), std::vector<Slots>{revert});
  lrvx_order_group_mark_action_dispatched(g, 0, kRevertLeg);
  EXPECT_TRUE(actions(g, 1).empty());
  EXPECT_EQ(lrvx_last_error_code(), 0);
  lrvx_order_group_destroy(g);
}

// A call that can write nothing is not a new list: the mark still covers the
// quantity read before, and not the fill since.
TEST(CapiOrderGroup, CallWithoutRoomKeepsTheEarlierOffer)
{
  for (const bool null : {false, true})
  {
    SCOPED_TRACE(null ? "no buffer" : "no room");
    auto g = pairGroup();
    lrvx_order_group_record_fill(g, 0, 60'000'000);
    lrvx_order_group_record_cancel(g, 0);
    lrvx_order_group_record_failure(g, 1);
    ASSERT_EQ(actions(g, 4), (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 60'000'000}}));

    lrvx_order_group_record_fill(g, 0, 90'000'000);
    Slots slots{};
    EXPECT_EQ(lrvx_order_group_recommended_actions(g, null ? nullptr : slots.data(), null ? 4 : 0),
              0u);
    lrvx_order_group_mark_action_dispatched(g, 0, kRevertLeg);
    EXPECT_EQ(actions(g, 4), (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 30'000'000}}));
    lrvx_order_group_destroy(g);
  }
}

TEST(CapiOrderGroup, OrderIdsAreExact)
{
  constexpr uint64_t kExact = uint64_t{1} << 53;
  for (const uint64_t id : {kExact, kExact + 1, UINT64_MAX})
  {
    SCOPED_TRACE(id);
    auto g = pairGroup();
    lrvx_order_group_record_submit(g, 1, id);
    EXPECT_EQ(lrvx_order_group_leg_order_id(g, 1), id);
    lrvx_order_group_record_replace_accepted(g, 0, id);
    EXPECT_EQ(lrvx_order_group_leg_order_id(g, 0), id);
    EXPECT_EQ(lrvx_order_group_find_leg_by_order_id(g, id), 0u);
    EXPECT_EQ(lrvx_order_group_find_leg_by_order_id(g, id - 1), UINT32_MAX);

    lrvx_order_group_record_failure(g, 1);
    const auto sent = actions(g, 4);
    ASSERT_EQ(sent, (std::vector<Slots>{{kCancelLeg, 0, static_cast<int64_t>(id), 0, 0}}));
    lrvx_order_group_mark_dispatched(g, sent[0].data());
    EXPECT_TRUE(actions(g, 4).empty());
    lrvx_order_group_destroy(g);
  }
}

TEST(CapiOrderGroup, ZeroIsNotTheIdOfAnyLeg)
{
  auto g = lrvx_order_group_create(1, kAllOrNothing);
  lrvx_order_group_add_market_leg(g, 1, kBuy, kOne);
  EXPECT_EQ(lrvx_order_group_find_leg_by_order_id(g, 0), UINT32_MAX);
  lrvx_order_group_record_submit(g, 0, 0);
  EXPECT_EQ(lrvx_order_group_find_leg_by_order_id(g, 0), UINT32_MAX);
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, IdAfterAFillKeepsTheLegFilled)
{
  auto g = lrvx_order_group_create(1, kAllOrNothing);
  lrvx_order_group_add_market_leg(g, 1, kBuy, kOne);
  lrvx_order_group_add_market_leg(g, 2, kSell, kOne);
  lrvx_order_group_record_fill(g, 0, kOne);
  lrvx_order_group_record_fill(g, 1, 40'000'000);
  lrvx_order_group_record_submit(g, 0, 100);
  lrvx_order_group_record_submit(g, 1, 101);
  EXPECT_EQ(lrvx_order_group_leg_state(g, 0), kLegFilled);
  EXPECT_EQ(lrvx_order_group_leg_state(g, 1), kLegPartiallyFilled);
  EXPECT_EQ(lrvx_order_group_leg_order_id(g, 0), 100u);
  EXPECT_EQ(lrvx_order_group_leg_order_id(g, 1), 101u);

  lrvx_order_group_record_submit(g, 0, 200);
  lrvx_order_group_record_submit(g, 1, 201);
  EXPECT_EQ(lrvx_order_group_leg_state(g, 0), kLegFilled);
  EXPECT_EQ(lrvx_order_group_leg_state(g, 1), kLegPartiallyFilled);
  EXPECT_EQ(lrvx_order_group_leg_order_id(g, 0), 200u);
  EXPECT_EQ(lrvx_order_group_leg_order_id(g, 1), 201u);
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, MarkDispatchedOfAFormerOrdersCancelLeavesTheNewOrder)
{
  // Above 2^53: the id does not survive a double.
  constexpr int64_t kNewId = 9'007'199'254'740'993;
  auto g = pairGroup();
  lrvx_order_group_record_failure(g, 0);
  const auto sent = actions(g, 4);
  ASSERT_EQ(sent, (std::vector<Slots>{{kCancelLeg, 1, 101, 0, 0}}));

  lrvx_order_group_record_replace_accepted(g, 1, kNewId);
  const std::vector<Slots> next{{kCancelLeg, 1, kNewId, 0, 0}};
  ASSERT_EQ(actions(g, 4), next);
  lrvx_order_group_mark_dispatched(g, sent[0].data());
  EXPECT_EQ(actions(g, 4), next);
  lrvx_order_group_mark_dispatched(g, next[0].data());
  EXPECT_TRUE(actions(g, 4).empty());
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, MarkDispatchedWithoutAnActionMarksNothing)
{
  auto g = pairGroup();
  lrvx_order_group_record_fill(g, 0, kOne);
  lrvx_order_group_record_failure(g, 1);
  const std::vector<Slots> offered{{kRevertLeg, 0, 1, kSell, kOne}};
  ASSERT_EQ(actions(g, 4), offered);

  lrvx_order_group_mark_dispatched(nullptr, offered[0].data());
  lrvx_order_group_mark_dispatched(g, nullptr);
  EXPECT_EQ(actions(g, 4), offered);

  const std::vector<Slots> refused{
      {2, 0, 1, kSell, kOne},            // no such kind
      {kRevertLeg, 0, 1, kSell, 0},      // nothing reverted
      {kRevertLeg, 0, 1, kSell, -kOne},  // a negative quantity
      {kRevertLeg, 2, 1, kSell, kOne},   // no such leg
  };
  for (const auto& a : refused)
  {
    SCOPED_TRACE("kind " + std::to_string(a[0]) + ", leg " + std::to_string(a[1]) +
                 ", quantity " + std::to_string(a[4]));
    lrvx_clear_last_error();
    lrvx_order_group_mark_dispatched(g, a.data());
    EXPECT_NE(lrvx_last_error_code(), 0);
    EXPECT_EQ(actions(g, 4), offered);
  }
  lrvx_clear_last_error();
  lrvx_order_group_destroy(g);
}

// The list after an exact mark offers only the rest, so a mark by leg and kind
// next does not cover the same quantity again.
TEST(CapiOrderGroup, MarkDispatchedTakesTheRevertOutOfTheOffer)
{
  auto g = pairGroup();
  lrvx_order_group_record_fill(g, 0, 60'000'000);
  lrvx_order_group_record_cancel(g, 0);
  lrvx_order_group_record_fill(g, 1, 40'000'000);
  lrvx_order_group_record_failure(g, 1);
  const auto older = actions(g, 4);
  ASSERT_EQ(older, (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 60'000'000},
                                       {kRevertLeg, 1, 2, kBuy, 40'000'000}}));

  // The same quantity, a fill after the list, then the mark by kind.
  lrvx_order_group_record_fill(g, 0, 70'000'000);
  lrvx_order_group_mark_dispatched(g, older[0].data());
  lrvx_order_group_mark_action_dispatched(g, 0, kRevertLeg);
  EXPECT_EQ(actions(g, 4), (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 10'000'000},
                                               {kRevertLeg, 1, 2, kBuy, 40'000'000}}));

  // A smaller quantity from an older list: the rest of the offer is 10'000'000.
  auto smaller = older[0];
  smaller[4] = 4'000'000;
  lrvx_order_group_record_fill(g, 0, 90'000'000);
  lrvx_order_group_mark_dispatched(g, smaller.data());
  lrvx_order_group_mark_action_dispatched(g, 0, kRevertLeg);
  lrvx_order_group_mark_action_dispatched(g, 0, kRevertLeg);
  EXPECT_EQ(actions(g, 4), (std::vector<Slots>{{kRevertLeg, 0, 1, kSell, 20'000'000},
                                               {kRevertLeg, 1, 2, kBuy, 40'000'000}}));
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, MarkDispatchedTakesTheCancelOutOfTheOffer)
{
  // The same order: a new one with the same id keeps its own cancel.
  auto g = pairGroup();
  lrvx_order_group_record_failure(g, 0);
  const auto sent = actions(g, 4);
  const std::vector<Slots> cancel{{kCancelLeg, 1, 101, 0, 0}};
  ASSERT_EQ(sent, cancel);
  lrvx_order_group_mark_dispatched(g, sent[0].data());
  lrvx_order_group_record_cancel(g, 1);
  lrvx_order_group_record_submit(g, 1, 101);
  lrvx_order_group_mark_action_dispatched(g, 1, kCancelLeg);
  EXPECT_EQ(actions(g, 4), cancel);
  lrvx_order_group_destroy(g);

  // A former order: the cancel of the new one is still offered, and a mark by
  // leg and kind covers it.
  g = pairGroup();
  lrvx_order_group_record_failure(g, 0);
  const auto former = actions(g, 4);
  lrvx_order_group_record_replace_accepted(g, 1, 202);
  ASSERT_EQ(actions(g, 4), (std::vector<Slots>{{kCancelLeg, 1, 202, 0, 0}}));
  lrvx_order_group_mark_dispatched(g, former.at(0).data());
  lrvx_order_group_mark_action_dispatched(g, 1, kCancelLeg);
  EXPECT_TRUE(actions(g, 4).empty());
  lrvx_order_group_destroy(g);
}

TEST(CapiOrderGroup, MarkActionDispatchedRefusesAnUnknownKind)
{
  for (const uint8_t kind : {uint8_t{2}, uint8_t{255}})
  {
    SCOPED_TRACE("kind " + std::to_string(kind));
    auto g = pairGroup();
    lrvx_order_group_record_fill(g, 1, 40'000'000);
    lrvx_order_group_record_cancel(g, 0);
    const std::vector<Slots> offered{{kCancelLeg, 1, 101, 0, 0},
                                     {kRevertLeg, 1, 2, kBuy, 40'000'000}};
    ASSERT_EQ(actions(g, 4), offered);

    lrvx_clear_last_error();
    lrvx_order_group_mark_action_dispatched(g, 1, kind);
    EXPECT_NE(lrvx_last_error_code(), 0);
    EXPECT_NE(std::string(lrvx_last_error_message()).find("got " + std::to_string(kind)),
              std::string::npos)
        << lrvx_last_error_message();
    lrvx_clear_last_error();

    // The offer is the one read before: the next mark covers it and no more.
    lrvx_order_group_record_fill(g, 1, 70'000'000);
    lrvx_order_group_mark_action_dispatched(g, 1, kRevertLeg);
    EXPECT_EQ(lrvx_last_error_code(), 0);
    EXPECT_EQ(actions(g, 4), (std::vector<Slots>{{kCancelLeg, 1, 101, 0, 0},
                                                 {kRevertLeg, 1, 2, kBuy, 30'000'000}}));
    lrvx_order_group_destroy(g);

    // Nor has the unwind begun: the dead leg fills completely, the group is whole.
    g = pairGroup();
    lrvx_order_group_record_cancel(g, 0);
    ASSERT_EQ(actions(g, 4), (std::vector<Slots>{{kCancelLeg, 1, 101, 0, 0}}));
    lrvx_order_group_mark_action_dispatched(g, 1, kind);
    lrvx_order_group_record_fill(g, 0, kOne);
    EXPECT_TRUE(actions(g, 4).empty());
    EXPECT_EQ(lrvx_order_group_state(g), kGroupPartiallyFilled);
    lrvx_clear_last_error();
    lrvx_order_group_destroy(g);
  }
}

TEST(CapiTwap, StartTimeZeroBeginsAtTheFirstStep)
{
  constexpr int64_t kInterval = 300'000'000'000;
  constexpr int64_t kNow = 1'700'000'000'000'000'000;
  auto h = lrvx_exec_twap_create(10.0, kBuy, 1, 0, 0.0, 12 * kInterval, 12, 0);
  ASSERT_NE(h, nullptr);

  lrvx_exec_step(h, kNow);
  ASSERT_EQ(lrvx_exec_pending_count(h), 1u);
  LrvxExecChildOrder child{};
  ASSERT_NE(lrvx_exec_pending_at(h, 0, &child), 0);
  EXPECT_DOUBLE_EQ(child.qty, 10.0 / 12.0);
  EXPECT_EQ(child.timestamp_ns, kNow);
  EXPECT_DOUBLE_EQ(lrvx_exec_submitted_qty(h), 10.0 / 12.0);
  EXPECT_EQ(lrvx_exec_is_done(h), 0);

  lrvx_exec_clear_pending(h);
  lrvx_exec_step(h, kNow + kInterval - 1);
  EXPECT_EQ(lrvx_exec_pending_count(h), 0u);
  lrvx_exec_step(h, kNow + kInterval);
  EXPECT_EQ(lrvx_exec_pending_count(h), 1u);
  lrvx_exec_step(h, kNow + 11 * kInterval);
  EXPECT_EQ(lrvx_exec_pending_count(h), 11u);
  EXPECT_EQ(lrvx_exec_is_done(h), 1);
  lrvx_exec_destroy(h);
}

TEST(CapiTwap, StartTimeIsKept)
{
  constexpr int64_t kInterval = 300'000'000'000;
  constexpr int64_t kNow = 1'700'000'000'000'000'000;
  auto h = lrvx_exec_twap_create(10.0, kBuy, 1, 0, 0.0, 12 * kInterval, 12, kNow);
  ASSERT_NE(h, nullptr);
  lrvx_exec_step(h, kNow - 1);
  EXPECT_EQ(lrvx_exec_pending_count(h), 0u);
  lrvx_exec_step(h, kNow + 2 * kInterval);
  EXPECT_EQ(lrvx_exec_pending_count(h), 3u);
  lrvx_exec_destroy(h);
}
