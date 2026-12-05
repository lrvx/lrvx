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

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

// The typed answers of the exchange endpoint: what "response.data" of a
// successful answer decodes into, per action. An action with no data uses
// hl::DefaultResponse. A refusal of the whole action never reaches these
// types; they carry the per-item outcome of an accepted action, which can
// still be an error for that item.

namespace lrvx::hl
{

// {"resting":{"oid":77738308}}: the order is on the book.
struct RestingOrder
{
  uint64_t oid{0};
  // Present when the order was sent with a client order id.
  std::optional<std::string> cloid;
};

template <>
struct Schema<RestingOrder>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(RestingOrder, oid), LRVX_HL_FIELD(RestingOrder, cloid)};
};

// {"filled":{"totalSz":"0.02","avgPx":"1891.4","oid":77747314}}: the order
// traded on arrival. totalSz is what filled, which for an IOC order can be
// less than what was sent.
struct FilledOrder
{
  Decimal totalSz;
  Decimal avgPx;
  uint64_t oid{0};
  std::optional<std::string> cloid;
};

template <>
struct Schema<FilledOrder>
{
  static constexpr auto fields =
      std::tuple{LRVX_HL_FIELD(FilledOrder, totalSz), LRVX_HL_FIELD(FilledOrder, avgPx),
                 LRVX_HL_FIELD(FilledOrder, oid), LRVX_HL_FIELD(FilledOrder, cloid)};
};

// The outcome of one order of an order or batchModify action. Exactly one
// member is set. state holds the bare string the venue answers for an order
// that is neither on the book nor refused, such as a child of a TP/SL group
// ("waitingForFill", "waitingForTrigger"); such an order has no oid yet.
struct OrderStatus
{
  static constexpr std::string_view kWaitingForFill = "waitingForFill";
  static constexpr std::string_view kWaitingForTrigger = "waitingForTrigger";

  std::optional<RestingOrder> resting;
  std::optional<FilledOrder> filled;
  std::optional<std::string> error;
  std::optional<std::string> state;

  bool isResting() const noexcept { return resting.has_value(); }
  bool isFilled() const noexcept { return filled.has_value(); }
  bool isError() const noexcept { return error.has_value(); }
  bool isWaitingForFill() const noexcept { return state && *state == kWaitingForFill; }
  bool isWaitingForTrigger() const noexcept { return state && *state == kWaitingForTrigger; }

  // The venue's order id: set for a resting or filled order only.
  std::optional<uint64_t> oid() const noexcept
  {
    if (resting)
    {
      return resting->oid;
    }
    if (filled)
    {
      return filled->oid;
    }
    return std::nullopt;
  }

  // The client order id the venue echoed back, if any.
  std::optional<std::string_view> cloid() const noexcept
  {
    if (resting && resting->cloid)
    {
      return std::string_view{*resting->cloid};
    }
    if (filled && filled->cloid)
    {
      return std::string_view{*filled->cloid};
    }
    return std::nullopt;
  }
};

// A string becomes state. An object is read by the first of "resting",
// "filled", "error" it carries, and a failure inside is reported under that
// key ("resting.oid: missing").
bool hlDecode(simdjson::dom::element e, OrderStatus& out, std::string& err);

// The answer to order and batchModify: one status per order, in the order
// they were sent.
struct OrderResponse
{
  std::vector<OrderStatus> statuses;
};

template <>
struct Schema<OrderResponse>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(OrderResponse, statuses)};
};

// The outcome of one cancel, and of a twapCancel: the bare string "success",
// or {"error":"<text>"}.
struct CancelStatus
{
  bool success{false};
  // The venue's reason; empty when the cancel succeeded.
  std::string error;

  bool isSuccess() const noexcept { return success; }
  bool isError() const noexcept { return !success; }
};

// The string "success" sets success; an object with a string "error" sets
// error. Anything else fails.
bool hlDecode(simdjson::dom::element e, CancelStatus& out, std::string& err);

// The answer to cancel and cancelByCloid: one status per cancel, in the order
// they were sent.
struct CancelResponse
{
  std::vector<CancelStatus> statuses;
};

template <>
struct Schema<CancelResponse>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(CancelResponse, statuses)};
};

// {"running":{"twapId":77738308}}
struct TwapRunning
{
  uint64_t twapId{0};
};

template <>
struct Schema<TwapRunning>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(TwapRunning, twapId)};
};

// The outcome of a twapOrder. Exactly one member is set.
struct TwapOrderStatus
{
  std::optional<TwapRunning> running;
  std::optional<std::string> error;

  bool isRunning() const noexcept { return running.has_value(); }
  bool isError() const noexcept { return error.has_value(); }

  std::optional<uint64_t> twapId() const noexcept
  {
    return running ? std::optional<uint64_t>{running->twapId} : std::nullopt;
  }
};

// An object is read by the first of "running", "error" it carries, and a
// failure inside is reported under that key ("running.twapId: missing").
bool hlDecode(simdjson::dom::element e, TwapOrderStatus& out, std::string& err);

struct TwapOrderResponse
{
  TwapOrderStatus status;
};

template <>
struct Schema<TwapOrderResponse>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(TwapOrderResponse, status)};
};

// {"status":"success"} or {"status":{"error":"<text>"}}.
struct TwapCancelResponse
{
  CancelStatus status;
};

template <>
struct Schema<TwapCancelResponse>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(TwapCancelResponse, status)};
};

// The answer to trailingStop: the id of the order it placed.
struct TrailingStopResponse
{
  uint64_t oid{0};
};

template <>
struct Schema<TrailingStopResponse>
{
  static constexpr auto fields = std::tuple{LRVX_HL_FIELD(TrailingStopResponse, oid)};
};

// Here "response.data" is not an object but the new subaccount's address as
// a bare string.
struct CreateSubAccountResponse
{
  std::string subAccountUser;
};

bool hlDecode(simdjson::dom::element e, CreateSubAccountResponse& out, std::string& err);

}  // namespace lrvx::hl
