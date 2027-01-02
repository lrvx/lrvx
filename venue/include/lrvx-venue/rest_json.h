/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * REST/JSON perimeter codec for the venue simulator (the low-friction client
 * path next to FIX/OUCH: curl and script agents speak JSON).
 *
 * Decode is STRICT. Tokenization is simdjson; on top of it the schema is
 * closed: unknown action, unknown or duplicate key, missing required field,
 * or a malformed value all yield std::nullopt -- never a guessed default.
 * Price/quantity fields parse from the raw JSON number token straight into
 * fixed-point (no double round-trip); out-of-range and excess precision are
 * rejected, not clamped. Encode emits fixed-point exactly via to_chars.
 */
#pragma once

#include "lrvx-venue/decimal_wire.h"
#include "lrvx-venue/messages.h"
#include "lrvx-venue/symbol_scales.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <simdjson.h>

namespace lrvx::venue
{

class RestJson
{
 public:
  // ---- inbound: JSON body -> InboundCommand ----
  // Schema: {"action":"new|cancel|modify", ...fields}. See decode(sv, err)
  // for the strict field rules; this overload discards the error reason.
  // Prices and quantities are read at the scale of the instrument in "symbol".
  static std::optional<InboundCommand> decode(const SymbolScales& scales, std::string_view json)
  {
    const char* err = nullptr;
    return decode(scales, json, err);
  }

  static std::optional<InboundCommand> decode(const SymbolScales& scales, std::string_view json,
                                              const char*& err)
  {
    err = nullptr;

    static thread_local simdjson::ondemand::parser parser;
    const simdjson::padded_string padded(json);

    Fields f{};
    {
      simdjson::ondemand::document doc;
      if (parser.iterate(padded).get(doc) != simdjson::SUCCESS)
      {
        err = "malformed json";
        return std::nullopt;
      }
      simdjson::ondemand::object obj;
      if (doc.get_object().get(obj) != simdjson::SUCCESS)
      {
        err = "body must be a json object";
        return std::nullopt;
      }
      for (auto field : obj)
      {
        std::string_view key;
        if (field.unescaped_key().get(key) != simdjson::SUCCESS)
        {
          err = "bad key";
          return std::nullopt;
        }
        simdjson::ondemand::value value;
        if (field.value().get(value) != simdjson::SUCCESS)
        {
          err = "bad value";
          return std::nullopt;
        }
        if (!readField(key, value, f, err))
        {
          if (err == nullptr)
          {
            err = "bad field";
          }
          return std::nullopt;
        }
      }
      if (!doc.at_end())
      {
        err = "trailing content after object";
        return std::nullopt;
      }
    }

    if (!readDecimals(scales, f))
    {
      err = "bad decimal";
      return std::nullopt;
    }
    return assemble(f, err);
  }

  // ---- outbound: OutboundEvent -> JSON ----
  static std::string encode(const SymbolScales& scales, const OutboundEvent& ev)
  {
    std::string out;
    out.reserve(160);
    encode(scales, ev, out);
    return out;
  }

  static void encode(const SymbolScales& scales, const OutboundEvent& ev, std::string& out)
  {
    Writer w{out};
    if (const auto* a = std::get_if<OrderAccepted>(&ev))
    {
      const SymbolScale scale = scales.of(a->symbol);
      w.str("type", "accepted");
      w.u64("id", a->id);
      // The submitter's own identifier, written only when there was one: a
      // reader reconciles against the name it chose, not the venue's.
      if (a->clientOrderId != 0)
      {
        w.u64("clOrdId", a->clientOrderId);
      }
      w.str("side", a->side == Side::SELL ? "sell" : "buy");
      w.fixed("price", a->price.raw(), scale.price);
      w.fixed("leaves", a->leavesQty.raw(), scale.qty);
      w.boolean("onBook", a->restingOnBook);
    }
    else if (const auto* t = std::get_if<Trade>(&ev))
    {
      const SymbolScale scale = scales.of(t->symbol);
      w.str("type", "trade");
      w.u64("tradeId", t->tradeId);
      w.fixed("price", t->price.raw(), scale.price);
      w.fixed("qty", t->quantity.raw(), scale.qty);
      w.u64("maker", t->makerId);
      w.u64("taker", t->takerId);
    }
    else if (const auto* x = std::get_if<OrderExecuted>(&ev))
    {
      const SymbolScale scale = scales.of(x->symbol);
      w.str("type", "executed");
      w.u64("id", x->id);
      if (x->clientOrderId != 0)
      {
        w.u64("clOrdId", x->clientOrderId);
      }
      w.fixed("lastQty", x->lastQty.raw(), scale.qty);
      w.fixed("leaves", x->leavesQty.raw(), scale.qty);
      w.boolean("complete", x->complete);
    }
    else if (const auto* c = std::get_if<OrderCanceled>(&ev))
    {
      w.str("type", "canceled");
      w.u64("id", c->id);
      if (c->clientOrderId != 0)
      {
        w.u64("clOrdId", c->clientOrderId);
      }
      w.str("reason", toString(c->reason));
    }
    else if (const auto* j = std::get_if<OrderRejected>(&ev))
    {
      w.str("type", "rejected");
      w.u64("id", j->id);
      if (j->clientOrderId != 0)
      {
        w.u64("clOrdId", j->clientOrderId);
      }
      w.str("reason", toString(j->reason));
    }
    else if (const auto* j = std::get_if<CancelRejected>(&ev))
    {
      w.str("type", j->wasReplace ? "replace_rejected" : "cancel_rejected");
      w.u64("id", j->id);
      w.str("reason", toString(j->reason));
    }
    else if (const auto* m = std::get_if<OrderModified>(&ev))
    {
      const SymbolScale scale = scales.of(m->symbol);
      w.str("type", "modified");
      w.u64("id", m->id);
      if (m->clientOrderId != 0)
      {
        w.u64("clOrdId", m->clientOrderId);
      }
      w.fixed("price", m->price.raw(), scale.price);
      w.fixed("leaves", m->leavesQty.raw(), scale.qty);
    }
    else if (const auto* g = std::get_if<OrderTriggered>(&ev))
    {
      const SymbolScale scale = scales.of(g->symbol);
      w.str("type", "triggered");
      w.u64("id", g->id);
      w.fixed("refPrice", g->refPrice.raw(), scale.price);
    }
    else if (const auto* fh = std::get_if<FillHeld>(&ev))
    {
      const SymbolScale scale = scales.of(fh->symbol);
      // Last look: heldId is the handle the maker answers with; the taker sees
      // which fill is in limbo, at what price and size.
      w.str("type", "fillHeld");
      w.u64("heldId", fh->heldId);
      w.u64("maker", fh->makerId);
      w.u64("taker", fh->takerId);
      w.fixed("price", fh->price.raw(), scale.price);
      w.fixed("qty", fh->qty.raw(), scale.qty);
    }
    else if (const auto* fr = std::get_if<FillRejected>(&ev))
    {
      const SymbolScale scale = scales.of(fr->symbol);
      w.str("type", "fillRejected");
      w.u64("heldId", fr->heldId);
      w.u64("maker", fr->makerId);
      w.u64("taker", fr->takerId);
      w.fixed("price", fr->price.raw(), scale.price);
      w.fixed("qty", fr->qty.raw(), scale.qty);
    }
    else if (const auto* bu = std::get_if<BalanceUpdate>(&ev))
    {
      const int64_t scale = scales.ofAsset(bu->asset);
      w.str("type", "balance");
      w.u64("account", bu->account);
      w.u64("asset", bu->asset);
      w.fixed("available", bu->availableRaw, scale);
      w.fixed("reserved", bu->reservedRaw, scale);
      w.str("reason", bu->reason == BalanceReason::Deposit    ? "deposit"
                      : bu->reason == BalanceReason::Withdraw ? "withdraw"
                                                              : "withdrawRejected");
    }
    else if (const auto* pa = std::get_if<PositionAdjusted>(&ev))
    {
      const SymbolScale scale = scales.of(pa->symbol);
      w.str("type", "positionAdjusted");
      w.u64("account", pa->account);
      w.u64("symbol", pa->symbol);
      w.fixed("qtyDelta", pa->qtyDeltaRaw, scale.qty);
      w.fixed("qtyAfter", pa->qtyAfterRaw, scale.qty);
      w.fixed("entryAfter", pa->entryAfterRaw, scale.price);
      w.str("reason", adjustReasonName(pa->reason));
      w.str("note", noteText(pa->note).c_str());
    }
    else if (const auto* lq = std::get_if<Liquidation>(&ev))
    {
      const SymbolScale scale = scales.of(lq->symbol);
      w.str("type", "liquidation");
      w.u64("account", lq->account);
      w.u64("symbol", lq->symbol);
      w.fixed("qty", lq->qty.raw(), scale.qty);
      w.fixed("price", lq->price.raw(), scale.price);
      w.boolean("bankrupt", lq->bankrupt);
      w.boolean("adl", lq->adl);
    }
    else if (const auto* fee = std::get_if<FeeCharged>(&ev))
    {
      w.str("type", "feeCharged");
      w.u64("id", fee->id);
      w.u64("account", fee->account);
      w.u64("symbol", fee->symbol);
      // Money, like a balance of the quote asset: one scale on every instrument.
      w.fixed("fee", fee->fee.raw(), kMoneyScale);
      w.boolean("maker", fee->maker);
    }
    else if (const auto* mt = std::get_if<MmpTriggered>(&ev))
    {
      w.str("type", "mmpTriggered");
      w.u64("account", mt->accountId);
      w.u64("symbol", mt->symbol);
    }
    else if (const auto* ts = std::get_if<TradingStatusChanged>(&ev))
    {
      w.str("type", "tradingStatus");
      w.u64("symbol", ts->symbol);
      w.str("status", tradingStatusName(ts->status));
      w.str("reason", statusReasonName(ts->reason));
      w.i64("until", ts->untilNs);
    }
    else if (const auto* du = std::get_if<DerivativesUpdated>(&ev))
    {
      const SymbolScale scale = scales.of(du->symbol);
      w.str("type", "derivatives");
      w.u64("symbol", du->symbol);
      w.fixed("mark", du->mark.raw(), scale.price);
      w.fixed("fundingRate", du->fundingRateRaw, kFundingRateScale);
      w.i64("nextFunding", du->nextFundingNs.raw());
      w.fixed("openInterest", du->openInterest.raw(), scale.qty);
    }
    // An alternative with no branch here emits an object with no "type" at
    // all: valid JSON that says nothing, which a reader cannot distinguish
    // from a bug on its own side.
    static_assert(std::variant_size_v<OutboundEvent> == 17,
                  "new OutboundEvent alternative: give it a branch above, or a JSON reader gets "
                  "an object with no type");
    w.finish();
  }

 private:
  static const char* adjustReasonName(AdjustReason r) noexcept
  {
    switch (r)
    {
      case AdjustReason::Reconciliation:
        return "reconciliation";
      case AdjustReason::CounterpartyReport:
        return "counterpartyReport";
      case AdjustReason::SettlementCorrection:
        return "settlementCorrection";
      case AdjustReason::Migration:
        return "migration";
      case AdjustReason::Manual:
        return "manual";
    }
    return "unknown";
  }

  static const char* tradingStatusName(TradingStatus s) noexcept
  {
    switch (s)
    {
      case TradingStatus::Trading:
        return "trading";
      case TradingStatus::Halted:
        return "halted";
      case TradingStatus::LuldPause:
        return "luldPause";
      case TradingStatus::AuctionPreOpen:
        return "auctionPreOpen";
      case TradingStatus::AuctionUncross:
        return "auctionUncross";
      case TradingStatus::Closed:
        return "closed";
      case TradingStatus::Delisted:
        return "delisted";
    }
    return "unknown";
  }

  static const char* statusReasonName(TradingStatusReason r) noexcept
  {
    switch (r)
    {
      case TradingStatusReason::None:
        return "none";
      case TradingStatusReason::Administrative:
        return "administrative";
      case TradingStatusReason::LuldBreach:
        return "luldBreach";
      case TradingStatusReason::LuldPauseElapsed:
        return "luldPauseElapsed";
      case TradingStatusReason::Auction:
        return "auction";
      case TradingStatusReason::Session:
        return "session";
    }
    return "unknown";
  }

  // The note is NUL-padded rather than NUL-terminated: a full 32 bytes has no
  // terminator, and strlen would read past it.
  static std::string noteText(const char* note)
  {
    size_t n = 0;
    while (n < kAdjustNoteLen && note[n] != '\0')
    {
      ++n;
    }
    return std::string(note, n);
  }

  // ---- decode internals ----

  enum FieldBit : uint32_t
  {
    kAction = 1u << 0,
    kId = 1u << 1,
    kSymbol = 1u << 2,
    kSide = 1u << 3,
    kQty = 1u << 4,
    kPrice = 1u << 5,
    kOrdType = 1u << 6,
    kTif = 1u << 7,
    kPostOnly = 1u << 8,
    kReduceOnly = 1u << 9,
    kStp = 1u << 10,
    kTrigger = 1u << 11,
    kTrailingOffset = 1u << 12,
    kVisible = 1u << 13,
    kAccount = 1u << 14,
    kClientOrderId = 1u << 15,
  };

  // Longest legal token is "cancelNewest" (12); anything longer is not ours.
  struct Tok
  {
    char buf[16]{};
    uint8_t len{0};

    std::string_view view() const { return {buf, len}; }

    bool set(std::string_view sv)
    {
      if (sv.size() > sizeof(buf))
      {
        return false;
      }
      for (size_t i = 0; i < sv.size(); ++i)
      {
        buf[i] = sv[i];
      }
      len = static_cast<uint8_t>(sv.size());
      return true;
    }
  };

  struct Fields
  {
    uint32_t seen{0};
    Tok action, side, ordType, tif, stp;
    uint64_t id{0}, clientOrderId{0}, account{0};
    uint64_t symbol{0};
    // A decimal says nothing until the instrument is known, and a JSON object
    // may name it last. These point into the body decode() holds.
    std::string_view qty, price, trigger, trail, visible;
    int64_t qtyRaw{0}, priceRaw{0}, triggerRaw{0}, trailRaw{0}, visibleRaw{0};
    bool postOnly{false}, reduceOnly{false};
  };

  static bool mark(Fields& f, uint32_t bit, const char*& err)
  {
    if (f.seen & bit)
    {
      err = "duplicate key";
      return false;
    }
    f.seen |= bit;
    return true;
  }

  static bool readTok(simdjson::ondemand::value& v, Tok& t, const char*& err)
  {
    std::string_view sv;
    if (v.get_string().get(sv) != simdjson::SUCCESS)
    {
      err = "expected string";
      return false;
    }
    if (!t.set(sv))
    {
      err = "string too long";
      return false;
    }
    return true;
  }

  static bool readU64(simdjson::ondemand::value& v, uint64_t& out, const char*& err)
  {
    if (v.get_uint64().get(out) != simdjson::SUCCESS)
    {
      err = "expected unsigned integer";
      return false;
    }
    return true;
  }

  static bool readBool(simdjson::ondemand::value& v, bool& out, const char*& err)
  {
    if (v.get_bool().get(out) != simdjson::SUCCESS)
    {
      err = "expected true/false";
      return false;
    }
    return true;
  }

  static bool readNumber(simdjson::ondemand::value& v, std::string_view& out, const char*& err)
  {
    simdjson::ondemand::json_type t;
    if (v.type().get(t) != simdjson::SUCCESS || t != simdjson::ondemand::json_type::number)
    {
      err = "expected number";
      return false;
    }
    std::string_view tok = v.raw_json_token();
    while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t' || tok.back() == '\n' ||
                            tok.back() == '\r'))
    {
      tok.remove_suffix(1);
    }
    out = tok;
    return true;
  }

  // Raw JSON number tokens -> fixed-point raws. Strict: unsigned decimal, no
  // more digits than the instrument carries, no exponent, no leading '+'/'-',
  // overflow rejected.
  static bool readDecimals(const SymbolScales& scales, Fields& f)
  {
    // A symbol too large to be one is refused by assemble().
    const SymbolScale scale = f.symbol <= std::numeric_limits<SymbolId>::max()
                                  ? scales.of(static_cast<SymbolId>(f.symbol))
                                  : SymbolScale{};
    const auto read = [&](uint32_t bit, std::string_view tok, int64_t& out, int64_t at)
    { return (f.seen & bit) == 0 || decwire::parse(tok, out, at); };
    return read(kQty, f.qty, f.qtyRaw, scale.qty) &&
           read(kPrice, f.price, f.priceRaw, scale.price) &&
           read(kTrigger, f.trigger, f.triggerRaw, scale.price) &&
           read(kTrailingOffset, f.trail, f.trailRaw, scale.price) &&
           read(kVisible, f.visible, f.visibleRaw, scale.qty);
  }

  static bool readField(std::string_view key, simdjson::ondemand::value value, Fields& f,
                        const char*& err)
  {
    if (key == "action")
    {
      return mark(f, kAction, err) && readTok(value, f.action, err);
    }
    if (key == "id")
    {
      return mark(f, kId, err) && readU64(value, f.id, err);
    }
    if (key == "symbol")
    {
      return mark(f, kSymbol, err) && readU64(value, f.symbol, err);
    }
    if (key == "side")
    {
      return mark(f, kSide, err) && readTok(value, f.side, err);
    }
    if (key == "qty")
    {
      return mark(f, kQty, err) && readNumber(value, f.qty, err);
    }
    if (key == "price")
    {
      return mark(f, kPrice, err) && readNumber(value, f.price, err);
    }
    if (key == "ordType")
    {
      return mark(f, kOrdType, err) && readTok(value, f.ordType, err);
    }
    if (key == "tif")
    {
      return mark(f, kTif, err) && readTok(value, f.tif, err);
    }
    if (key == "postOnly")
    {
      return mark(f, kPostOnly, err) && readBool(value, f.postOnly, err);
    }
    if (key == "reduceOnly")
    {
      return mark(f, kReduceOnly, err) && readBool(value, f.reduceOnly, err);
    }
    if (key == "stp")
    {
      return mark(f, kStp, err) && readTok(value, f.stp, err);
    }
    if (key == "trigger")
    {
      return mark(f, kTrigger, err) && readNumber(value, f.trigger, err);
    }
    if (key == "trailingOffset")
    {
      return mark(f, kTrailingOffset, err) && readNumber(value, f.trail, err);
    }
    if (key == "visible")
    {
      return mark(f, kVisible, err) && readNumber(value, f.visible, err);
    }
    if (key == "account")
    {
      return mark(f, kAccount, err) && readU64(value, f.account, err);
    }
    if (key == "clientOrderId")
    {
      return mark(f, kClientOrderId, err) && readU64(value, f.clientOrderId, err);
    }
    err = "unknown key";
    return false;
  }

  static bool require(const Fields& f, uint32_t bits, const char*& err)
  {
    if ((f.seen & bits) != bits)
    {
      err = "missing required field";
      return false;
    }
    return true;
  }

  static std::optional<InboundCommand> assemble(const Fields& f, const char*& err)
  {
    if (!(f.seen & kAction))
    {
      err = "missing action";
      return std::nullopt;
    }
    const std::string_view action = f.action.view();

    if (f.symbol > std::numeric_limits<SymbolId>::max())
    {
      err = "symbol out of range";
      return std::nullopt;
    }
    const SymbolId symbol = static_cast<SymbolId>(f.symbol);

    if (action == "new")
    {
      if (!require(f, kId | kSymbol | kSide | kQty, err))
      {
        return std::nullopt;
      }
      NewOrder o;
      o.id = f.id;
      o.clientOrderId = (f.seen & kClientOrderId) ? f.clientOrderId : f.id;
      o.symbol = symbol;
      o.accountId = f.account;
      const std::string_view side = f.side.view();
      if (side == "buy")
      {
        o.side = Side::BUY;
      }
      else if (side == "sell")
      {
        o.side = Side::SELL;
      }
      else
      {
        err = "side must be buy or sell";
        return std::nullopt;
      }
      o.quantity = Quantity::fromRaw(f.qtyRaw);
      const std::string_view t = (f.seen & kOrdType) ? f.ordType.view() : "limit";
      if (t == "limit")
      {
        o.type = OrderType::LIMIT;
      }
      else if (t == "market")
      {
        o.type = OrderType::MARKET;
      }
      else if (t == "stop")
      {
        o.type = OrderType::STOP_MARKET;
      }
      else if (t == "stop_limit")
      {
        o.type = OrderType::STOP_LIMIT;
      }
      else if (t == "take_profit")
      {
        o.type = OrderType::TAKE_PROFIT_MARKET;
      }
      else if (t == "trailing")
      {
        o.type = OrderType::TRAILING_STOP;
      }
      else
      {
        err = "unknown ordType";
        return std::nullopt;
      }
      if (f.seen & kPrice)
      {
        o.price = Price::fromRaw(f.priceRaw);
      }
      if (f.seen & kTrigger)
      {
        o.triggerPrice = Price::fromRaw(f.triggerRaw);
      }
      if (f.seen & kTrailingOffset)
      {
        o.trailingOffset = Price::fromRaw(f.trailRaw);
      }
      if (f.seen & kVisible)
      {
        o.visibleQuantity = Quantity::fromRaw(f.visibleRaw);
      }
      const std::string_view tif = (f.seen & kTif) ? f.tif.view() : "gtc";
      if (tif == "gtc")
      {
        o.tif = TimeInForce::GTC;
      }
      else if (tif == "ioc")
      {
        o.tif = TimeInForce::IOC;
      }
      else if (tif == "fok")
      {
        o.tif = TimeInForce::FOK;
      }
      else
      {
        err = "unknown tif";
        return std::nullopt;
      }
      o.postOnly = f.postOnly;
      o.reduceOnly = f.reduceOnly;
      const std::string_view stp = (f.seen & kStp) ? f.stp.view() : "none";
      if (stp == "none")
      {
        o.stp = STPMode::None;
      }
      else if (stp == "cancelNewest")
      {
        o.stp = STPMode::CancelNewest;
      }
      else if (stp == "cancelOldest")
      {
        o.stp = STPMode::CancelOldest;
      }
      else if (stp == "cancelBoth")
      {
        o.stp = STPMode::CancelBoth;
      }
      else if (stp == "decrement")
      {
        o.stp = STPMode::Decrement;
      }
      else
      {
        err = "unknown stp";
        return std::nullopt;
      }
      return InboundCommand{o};
    }

    if (action == "cancel")
    {
      static constexpr uint32_t kAllowed = kAction | kId | kSymbol | kAccount;
      if (f.seen & ~kAllowed)
      {
        err = "unexpected field for cancel";
        return std::nullopt;
      }
      if (!require(f, kId | kSymbol, err))
      {
        return std::nullopt;
      }
      return InboundCommand{CancelOrder{f.id, symbol, {}, f.account}};
    }

    if (action == "modify")
    {
      static constexpr uint32_t kAllowed = kAction | kId | kSymbol | kPrice | kQty | kAccount;
      if (f.seen & ~kAllowed)
      {
        err = "unexpected field for modify";
        return std::nullopt;
      }
      if (!require(f, kId | kSymbol | kQty, err))
      {
        return std::nullopt;
      }
      ModifyOrder m;
      m.id = f.id;
      m.symbol = symbol;
      if (f.seen & kPrice)
      {
        m.newPrice = Price::fromRaw(f.priceRaw);
      }
      m.newQty = Quantity::fromRaw(f.qtyRaw);
      m.accountId = f.account;
      return InboundCommand{m};
    }

    err = "unknown action";
    return std::nullopt;
  }

  // ---- encode internals ----

  struct Writer
  {
    std::string& o;
    bool first{true};

    explicit Writer(std::string& out) : o(out) { o.push_back('{'); }

    void key(const char* k)
    {
      if (!first)
      {
        o.push_back(',');
      }
      first = false;
      o.push_back('"');
      o.append(k);
      o.append("\":", 2);
    }

    void str(const char* k, const char* v)
    {
      key(k);
      o.push_back('"');
      o.append(v);
      o.push_back('"');
    }

    void u64(const char* k, uint64_t v)
    {
      key(k);
      decwire::appendU64(o, v);
    }

    void i64(const char* k, int64_t v) { fixed(k, v, 1); }

    void boolean(const char* k, bool v)
    {
      key(k);
      o.append(v ? "true" : "false");
    }

    void fixed(const char* k, int64_t raw, int64_t scale)
    {
      key(k);
      decwire::append(o, raw, scale);
    }

    void finish() { o.push_back('}'); }
  };
};

}  // namespace lrvx::venue
