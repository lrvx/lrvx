/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_types.h"
#include "lrvx-connectors/hyperliquid/hl_json.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"

#include <lrvx/common.h>

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

// The actions of the exchange endpoint, one struct per action. Each satisfies
// hl::ExchangeAction (see hl_exchange_client.h), so ExchangeClient::send and
// call take any of them.
//
// json() writes the action exactly as it is posted. For an L1 action the key
// order is part of the signature. A user-signed action is signed over the
// EIP-712 struct named by primaryType and fields(), so its key order is free.
//
// Rules of json():
//  - an address or client order id is written in lower case: the venue
//    lowercases what it parses as bytes, so any other case recovers another
//    signer.
//  - a Decimal is written as given. Trailing zeros make a signature the venue
//    cannot verify, so build one with wireDecimal() or take it from the
//    venue's own data.
//  - an unset optional is left out, unless the struct says it is written as
//    null.
//
// ExchangeClient::signedBody runs validate(), where an action has one, before
// signing. It refuses, naming the member: an empty or malformed Decimal; a
// price, size or amount that is not positive (except an order size of "0" in
// a positionTpsl action, which stands for the whole position); an address
// that is not "0x" and 40 hex digits; a client order id that is not "0x" and
// 32 hex digits; an empty list of orders, cancels or modifies; and what the
// struct's own comment says the venue refuses.
//
// An L1 action may be signed by an approved API wallet (agent) or by the
// account's own key. A user-signed action must be signed by the account's own
// key.

namespace lrvx::hl
{

// The exact decimal text of a fixed-point value at the default scale, as a
// signed action wants it: no exponent, no trailing zeros or dot, "0" for zero,
// "-" for a negative value. wireDecimal(Price::fromRaw(150000000)) is "1.5".
// With LRVX_SCALE_CHECKS on, a nonzero value recorded at another scale gives
// an empty Decimal, which every validate() refuses.
Decimal wireDecimal(Price value);
Decimal wireDecimal(Quantity value);

namespace action
{

// Behaviour of a limit order when it first reaches the book. Alo ("post
// only") is cancelled instead of matching; Ioc cancels what did not fill;
// Gtc rests.
enum class Tif
{
  Alo,
  Ioc,
  Gtc,
};

enum class Tpsl
{
  Tp,
  Sl,
};

struct LimitOrderType
{
  Tif tif{Tif::Gtc};
};

// A stop or take-profit: triggers at triggerPx, then executes as a market
// order (isMarket) or as a limit order at the order's own price.
struct TriggerOrderType
{
  bool isMarket{false};
  Decimal triggerPx;
  Tpsl tpsl{Tpsl::Sl};
};

using OrderType = std::variant<LimitOrderType, TriggerOrderType>;

// One order as the venue takes it:
// {"a":asset,"b":isBuy,"p":price,"s":size,"r":reduceOnly,"t":type[,"c":cloid]}.
struct OrderWire
{
  // Perp: index in meta.universe. Spot: 10000 + index in spotMeta.universe.
  int asset{0};
  bool isBuy{false};
  // At most 5 significant figures and 6 - szDecimals decimals for a perp
  // (8 - szDecimals for spot); an integer price is always accepted.
  Decimal price;
  // At most szDecimals decimals.
  Decimal size;
  bool reduceOnly{false};
  OrderType type{LimitOrderType{}};
  // Client order id: 128 bits as "0x" and 32 hex digits.
  std::optional<std::string> cloid;
};

// How the orders of one action relate. NormalTpsl: take-profit and stop
// orders of a fixed size. PositionTpsl: take-profit and stop orders tied to
// the position; a leg of size "0" covers the whole position and follows its
// size, a leg with a nonzero size stays fixed. Both kinds are cancelled when
// the position closes.
enum class Grouping
{
  Na,
  NormalTpsl,
  PositionTpsl,
};

// Order priority, sent in place of a grouping as {"p":rate}. The rate is the
// fraction p / 1e8 of the filled notional (Ioc) or the resting notional (Alo)
// charged from the undelegated staking balance. Accepted only when no order
// is on an outcome asset and either every order is Ioc or every order is a
// non-reduce-only Alo. At most 100000000 (100%); up to 80000 (8 bps) buys
// latency, above that only ordering among orders in the same range.
struct OrderPriority
{
  uint64_t p{0};
};

// A sub-builder: the address, which must be an existing user, and its share
// of the builder fee in units of 0.001% (50000 is half).
struct SubBuilder
{
  std::string address;
  int share{0};
};

// The builder an order pays an additional fee to. fee is in tenths of a basis
// point of the order's notional (10 is 1 bp); ApproveBuilderFee sets the most
// a builder may charge the account. The venue caps it at 100 (0.1%) on a perp
// and 1000 (1%) on a spot pair; validate() refuses a fee outside 0..1000 and
// leaves the per-asset cap to the caller. Up to 5 sub-builders, their shares
// positive and at most 100% in total; the builder keeps the rest.
struct Builder
{
  std::string address;
  int fee{0};
  std::vector<SubBuilder> subBuilders;
};

struct Order
{
  std::vector<OrderWire> orders;
  std::variant<Grouping, OrderPriority> grouping{Grouping::Na};
  std::optional<Builder> builder;

  static constexpr std::string_view type = "order";
  static constexpr Signing signing = Signing::L1;
  using Response = OrderResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

struct CancelWire
{
  int asset{0};
  uint64_t oid{0};
};

// Cancels orders by the venue's order id. fast is written as "f":true and
// left out when false: the venue rejects an action hashed with "f":false. A
// fast cancel is rejected if it names a trigger order.
struct Cancel
{
  std::vector<CancelWire> cancels;
  bool fast{false};

  static constexpr std::string_view type = "cancel";
  static constexpr Signing signing = Signing::L1;
  using Response = CancelResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

struct CancelByCloidWire
{
  int asset{0};
  std::string cloid;
};

// Cancels orders by client order id. fast as in Cancel.
struct CancelByCloid
{
  std::vector<CancelByCloidWire> cancels;
  bool fast{false};

  static constexpr std::string_view type = "cancelByCloid";
  static constexpr Signing signing = Signing::L1;
  using Response = CancelResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// The dead man's switch: at time (milliseconds) the venue cancels every open
// order of the account. time unset removes a scheduled cancel. time must be
// at least 5 seconds after the current time; validate() checks it against
// this machine's clock. At most 10 triggers a day, reset at 00:00 UTC. The
// venue refuses to set a time until the account has traded $1,000,000.
struct ScheduleCancel
{
  std::optional<uint64_t> time;

  static constexpr std::string_view type = "scheduleCancel";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// An order named by the venue's order id, or by its client order id.
using OidOrCloid = std::variant<uint64_t, std::string>;

// Replaces one order. The new order gets a new oid: the old oid then reads
// "canceled", and the cloid, when the order has one, names the new order.
// alwaysPlace is written as "a":true and left out when false: the venue
// rejects an action hashed with "a":false. With alwaysPlace
// the new order is placed whether or not the cancel succeeded. Without it the
// new order must not be a trigger order and must be Alo, or a Gtc that would
// not execute, which the venue then treats as Alo.
struct Modify
{
  OidOrCloid oid{uint64_t{0}};
  OrderWire order;
  bool alwaysPlace{false};

  static constexpr std::string_view type = "modify";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

struct ModifyWire
{
  OidOrCloid oid{uint64_t{0}};
  OrderWire order;
};

// alwaysPlace as in Modify, for all of them. The answer has one status per
// new order.
struct BatchModify
{
  std::vector<ModifyWire> modifies;
  bool alwaysPlace{false};

  static constexpr std::string_view type = "batchModify";
  static constexpr Signing signing = Signing::L1;
  using Response = OrderResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// A TWAP order: size executed over minutes, in slices at random moments when
// randomize is set. minutes is 5 to 1440. The venue refuses an order worth
// less than $100, which validate() cannot check: the action carries no price.
struct TwapOrder
{
  int asset{0};
  bool isBuy{false};
  Decimal size;
  bool reduceOnly{false};
  int minutes{0};
  bool randomize{false};

  static constexpr std::string_view type = "twapOrder";
  static constexpr Signing signing = Signing::L1;
  using Response = TwapOrderResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

struct TwapCancel
{
  int asset{0};
  uint64_t twapId{0};

  static constexpr std::string_view type = "twapCancel";
  static constexpr Signing signing = Signing::L1;
  using Response = TwapCancelResponse;
  std::string json(const ActionContext&) const;
};

// How far the price may come back before a trailing stop fires: a percent
// string such as "1.234%", or a positive price.
struct RetracementPct
{
  std::string pct;
};

struct RetracementPx
{
  Decimal px;
};

// activationPx unset is written as null, not left out.
struct TrailingStop
{
  int asset{0};
  bool isBuy{false};
  Decimal sz;
  bool reduceOnly{false};
  std::variant<RetracementPct, RetracementPx> retracement{RetracementPct{}};
  std::optional<Decimal> activationPx;

  static constexpr std::string_view type = "trailingStop";
  static constexpr Signing signing = Signing::L1;
  using Response = TrailingStopResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// leverage is at least 1 and within the coin's leverage limits.
struct UpdateLeverage
{
  int asset{0};
  bool isCross{true};
  int leverage{1};

  static constexpr std::string_view type = "updateLeverage";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// Adds margin to an isolated position, or removes it with a negative ntli,
// which is never 0. ntli is USD with 6 decimals: 1000000 is 1 USD. The venue
// refuses to remove margin down to the position's initial margin. isBuy has
// no effect until the venue has hedge mode.
struct UpdateIsolatedMargin
{
  int asset{0};
  bool isBuy{true};
  int64_t ntli{0};

  static constexpr std::string_view type = "updateIsolatedMargin";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// Tops up the margin of an isolated position to reach a target leverage,
// instead of by a USD amount. leverage is written as a decimal string.
struct TopUpIsolatedOnlyMargin
{
  int asset{0};
  Decimal leverage;

  static constexpr std::string_view type = "topUpIsolatedOnlyMargin";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// Moves a token between perp DEXs, the spot balance, users and subaccounts.
// sourceDex and destinationDex name a perp DEX: "" is the default USDC perp
// DEX and "spot" is the spot balance. Only a DEX's collateral token can go to
// or from it. token is "name:tokenId", e.g.
// "PURR:0xc4bf3f870c0e9465323c0b6ed28096c2". fromSubAccount is "" for the
// account itself, otherwise a subaccount address. Carries the request nonce
// as "nonce".
struct SendAsset
{
  std::string destination;
  std::string sourceDex;
  std::string destinationDex;
  std::string token;
  Decimal amount;
  std::string fromSubAccount;

  static constexpr std::string_view type = "sendAsset";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:SendAsset";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
  static std::span<const TypedField> fields();
};

// SendAsset for an API wallet. destination must be the account the tokens
// come from, so it only moves between that account's own balances. Carries
// the request nonce as "nonce", and the venue requires the two to be equal.
struct AgentSendAsset
{
  std::string destination;
  std::string sourceDex;
  std::string destinationDex;
  std::string token;
  Decimal amount;
  std::string fromSubAccount;

  static constexpr std::string_view type = "agentSendAsset";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

enum class AddressEncoding
{
  Hex,
  Base58,
};

// A transfer from HyperCore to an EVM contract that carries a data payload:
// the token's linked contract gets coreReceiveWithData instead of a plain
// transfer. The caller is responsible for the token being linked and the
// linked contract implementing ICoreReceiveWithData. A Hex
// destinationRecipient is an address, written in lower case; a Base58 one is
// written as given, since its case carries information. data is "0x" and an
// even number of hex digits, "0x" alone for none. Carries the request nonce
// as "nonce".
struct SendToEvmWithData
{
  std::string token;
  Decimal amount;
  std::string sourceDex;
  std::string destinationRecipient;
  AddressEncoding addressEncoding{AddressEncoding::Hex};
  uint32_t destinationChainId{0};
  uint64_t gasLimit{0};
  std::string data{"0x"};

  static constexpr std::string_view type = "sendToEvmWithData";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:SendToEvmWithData";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
  static std::span<const TypedField> fields();
};

// Sends USDC to another address on HyperCore, without touching the EVM
// bridge. amount is USD, "1" for one dollar. Carries the request nonce as
// "time".
struct UsdSend
{
  std::string destination;
  Decimal amount;

  static constexpr std::string_view type = "usdSend";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:UsdSend";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
  static std::span<const TypedField> fields();
};

// Sends a spot token to another address on HyperCore, without touching the
// EVM bridge. token is "name:tokenId". Carries the request nonce as "time".
struct SpotSend
{
  std::string destination;
  std::string token;
  Decimal amount;

  static constexpr std::string_view type = "spotSend";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:SpotSend";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
  static std::span<const TypedField> fields();
};

// Starts a withdrawal of USDC over the bridge: the validators sign it and
// send it to the bridge contract. The venue charges a 1 USD fee and the
// withdrawal takes about 5 minutes. Carries the request nonce as "time".
struct Withdraw3
{
  std::string destination;
  Decimal amount;

  static constexpr std::string_view type = "withdraw3";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:Withdraw";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
  static std::span<const TypedField> fields();
};

// Moves USDC between the account's spot and perp balances; toPerp is the
// direction spot to perp. subaccount, when set, is appended to the amount,
// which is how the venue takes it: "amount":"1 subaccount:0x...". Carries the
// request nonce as "nonce".
struct UsdClassTransfer
{
  Decimal amount;
  bool toPerp{false};
  std::optional<std::string> subaccount;

  static constexpr std::string_view type = "usdClassTransfer";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:UsdClassTransfer";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
  static std::span<const TypedField> fields();
};

// usd has 6 decimals: 1000000 is 1 USD. SendOptions::vaultAddress must stay
// unset; the vault is named inside the action.
struct VaultTransfer
{
  std::string vaultAddress;
  bool isDeposit{true};
  uint64_t usd{0};

  static constexpr std::string_view type = "vaultTransfer";
  static constexpr Signing signing = Signing::L1;
  static constexpr bool forbidsVault = true;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// Adds funds to the backstop liquidator of a HIP-3 DEX, or removes them. ntl
// is in units of 1e-6 quote tokens and must be a multiple of 1000 quote
// tokens (ntl % 1000000000 == 0). Only the principal can be withdrawn, not
// the profit.
struct Hip3LiquidatorTransfer
{
  std::string dex;
  uint64_t ntl{0};
  bool isDeposit{true};

  static constexpr std::string_view type = "hip3LiquidatorTransfer";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// The answer is the new subaccount's address. SendOptions::vaultAddress must
// stay unset. The venue refuses it until the account has traded $100,000.
struct CreateSubAccount
{
  std::string name;

  static constexpr std::string_view type = "createSubAccount";
  static constexpr Signing signing = Signing::L1;
  static constexpr bool forbidsVault = true;
  using Response = CreateSubAccountResponse;
  std::string json(const ActionContext&) const;
};

// Moves USDC between the master account's perp balance and a subaccount's.
// usd has 6 decimals: 1000000 is 1 USD. SendOptions::vaultAddress must stay
// unset.
struct SubAccountTransfer
{
  std::string subAccountUser;
  bool isDeposit{true};
  uint64_t usd{0};

  static constexpr std::string_view type = "subAccountTransfer";
  static constexpr Signing signing = Signing::L1;
  static constexpr bool forbidsVault = true;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// token is "name:tokenId". SendOptions::vaultAddress must stay unset.
struct SubAccountSpotTransfer
{
  std::string subAccountUser;
  bool isDeposit{true};
  std::string token;
  Decimal amount;

  static constexpr std::string_view type = "subAccountSpotTransfer";
  static constexpr Signing signing = Signing::L1;
  static constexpr bool forbidsVault = true;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  std::optional<std::string> validate() const;
};

// Moves the native token from the spot balance into staking, where it can be
// delegated. wei has 8 decimals. Carries the request nonce as "nonce".
struct CDeposit
{
  uint64_t wei{0};

  static constexpr std::string_view type = "cDeposit";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:CDeposit";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

// CDeposit for an API wallet: the same deposit as an L1 action.
struct CDeposit2
{
  uint64_t wei{0};

  static constexpr std::string_view type = "cDeposit2";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Moves the native token from staking back to the spot balance, through a 7
// day unstaking queue. Carries the request nonce as "nonce".
struct CWithdraw
{
  uint64_t wei{0};

  static constexpr std::string_view type = "cWithdraw";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:CWithdraw";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

// A delegation to a validator is locked for 1 day. Carries the request nonce
// as "nonce".
struct TokenDelegate
{
  std::string validator;
  uint64_t wei{0};
  bool isUndelegate{false};

  static constexpr std::string_view type = "tokenDelegate";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:TokenDelegate";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

struct ClaimRewards
{
  static constexpr std::string_view type = "claimRewards";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Approves an API wallet (agent) to sign L1 actions for the account. An
// account has 1 unnamed agent and up to 3 named ones, plus 2 named ones per
// subaccount; approving under a name in use, or the unnamed one, deregisters
// the agent it replaces. An empty agentName approves the unnamed agent and is
// still written, as "". An expiry is set by appending
// " valid_until <timestamp ms>" to the name, at most 180 days ahead. Do not
// reuse a deregistered agent address: its nonce history may be pruned and old
// actions replayed. Carries the request nonce as "nonce".
struct ApproveAgent
{
  std::string agentAddress;
  std::string agentName;

  static constexpr std::string_view type = "approveAgent";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:ApproveAgent";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

// Approves the highest fee rate a builder may charge on the account's orders.
// maxFeeRate is a percent string, e.g. "0.001%". Carries the request nonce as
// "nonce".
struct ApproveBuilderFee
{
  std::string maxFeeRate;
  std::string builder;

  static constexpr std::string_view type = "approveBuilderFee";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:ApproveBuilderFee";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

// Buys request weight for the address-based rate limit at 0.0005 USDC per
// request, paid from the perp balance, instead of earning it by trading.
// destination pays for another user, who must already exist; unset it is
// left out of the action.
struct ReserveRequestWeight
{
  uint64_t weight{0};
  std::optional<std::string> destination;

  static constexpr std::string_view type = "reserveRequestWeight";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Does nothing but mark the request's nonce as used. Sent with the nonce of
// an order still in flight (SendOptions::nonceMs) it invalidates that order,
// which can be quicker than a cancel.
struct Noop
{
  static constexpr std::string_view type = "noop";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Deprecated by the venue in favour of UserSetAbstraction. Turns HIP-3 DEX
// abstraction on or off for user, which may be a subaccount of the signer:
// when on, actions on HIP-3 perps move collateral automatically from the
// USDC perp balance (or from spot where the DEX's collateral is not USDC)
// and return it there when released. Carries the request nonce as "nonce".
struct UserDexAbstraction
{
  std::string user;
  bool enabled{false};

  static constexpr std::string_view type = "userDexAbstraction";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:UserDexAbstraction";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

// Deprecated by the venue in favour of AgentSetAbstraction. UserDexAbstraction
// for an API wallet; it can only turn the setting on, and only while it has
// never been set.
struct AgentEnableDexAbstraction
{
  static constexpr std::string_view type = "agentEnableDexAbstraction";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// The account abstraction modes. UserSetAbstraction writes the long name
// ("disabled", "unifiedAccount", "portfolioMargin"), AgentSetAbstraction the
// one-letter code ("i", "u", "p").
enum class Abstraction
{
  Disabled,
  UnifiedAccount,
  PortfolioMargin,
};

// user may be a subaccount of the signer. Carries the request nonce as
// "nonce".
struct UserSetAbstraction
{
  std::string user;
  Abstraction abstraction{Abstraction::Disabled};

  static constexpr std::string_view type = "userSetAbstraction";
  static constexpr Signing signing = Signing::UserSigned;
  static constexpr std::string_view primaryType = "HyperliquidTransaction:UserSetAbstraction";
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
  static std::span<const TypedField> fields();
};

// UserSetAbstraction for an API wallet, for the account it signs for.
struct AgentSetAbstraction
{
  Abstraction abstraction{Abstraction::Disabled};

  static constexpr std::string_view type = "agentSetAbstraction";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// The referral code the account was referred by. SendOptions::vaultAddress
// must stay unset.
struct SetReferrer
{
  std::string code;

  static constexpr std::string_view type = "setReferrer";
  static constexpr Signing signing = Signing::L1;
  static constexpr bool forbidsVault = true;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Chooses whether the account's HyperEVM transactions go to the big blocks.
// SendOptions::vaultAddress must stay unset.
struct EvmUserModify
{
  bool usingBigBlocks{false};

  static constexpr std::string_view type = "evmUserModify";
  static constexpr Signing signing = Signing::L1;
  static constexpr bool forbidsVault = true;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// The four outcome market actions share the wire type "userOutcome" and differ
// by the key that carries their parameters.

// Splits amount quote tokens into amount Yes and amount No shares of an
// outcome.
struct SplitOutcome
{
  uint64_t outcome{0};
  Decimal amount;

  static constexpr std::string_view type = "userOutcome";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Merges amount Yes and amount No shares of an outcome back into amount quote
// tokens. amount unset merges as much as the account holds, and is written
// as null.
struct MergeOutcome
{
  uint64_t outcome{0};
  std::optional<Decimal> amount;

  static constexpr std::string_view type = "userOutcome";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Merges amount Yes shares of every outcome of a question into amount quote
// tokens. amount unset merges as much as the account holds, and is written
// as null.
struct MergeQuestion
{
  uint64_t question{0};
  std::optional<Decimal> amount;

  static constexpr std::string_view type = "userOutcome";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// Converts amount No shares of one outcome of a question into amount Yes
// shares of every other outcome of that question.
struct NegateOutcome
{
  uint64_t question{0};
  uint64_t outcome{0};
  Decimal amount;

  static constexpr std::string_view type = "userOutcome";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// A validator's vote on the risk-free rate of the aligned quote asset, as a
// fraction: "0.04" is 4%. Signed by a validator.
struct ValidatorL1Stream
{
  Decimal riskFreeRate;

  static constexpr std::string_view type = "validatorL1Stream";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

enum class Aqav2Role
{
  Technical,
  Treasury,
};

// Authorizes the signer for a role of an aligned quote asset. token is the
// token index, 0 for USDC.
struct AuthorizeAqav2Role
{
  uint64_t token{0};
  Aqav2Role role{Aqav2Role::Technical};

  static constexpr std::string_view type = "authorizeAqav2Role";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

// A bid in one of the 3 gossip priority auctions, which order the peers a
// node sends data to; slotId picks the auction, a lower slot being served
// first. ip is the address that gets the priority; any account may bid for
// any ip. maxGas is the most the bid pays, in 1e-8 HYPE, taken from the spot
// balance and burned.
struct GossipPriorityBid
{
  int slotId{0};
  std::string ip;
  uint64_t maxGas{0};

  static constexpr std::string_view type = "gossipPriorityBid";
  static constexpr Signing signing = Signing::L1;
  using Response = DefaultResponse;
  std::string json(const ActionContext&) const;
};

}  // namespace action

// Every action above, for code that has to treat them uniformly.
using AllActions = std::tuple<
    action::Order, action::Cancel, action::CancelByCloid, action::ScheduleCancel, action::Modify,
    action::BatchModify, action::TwapOrder, action::TwapCancel, action::TrailingStop,
    action::UpdateLeverage, action::UpdateIsolatedMargin, action::TopUpIsolatedOnlyMargin,
    action::SendAsset, action::AgentSendAsset, action::SendToEvmWithData, action::UsdSend,
    action::SpotSend, action::Withdraw3, action::UsdClassTransfer, action::VaultTransfer,
    action::Hip3LiquidatorTransfer, action::CreateSubAccount, action::SubAccountTransfer,
    action::SubAccountSpotTransfer, action::CDeposit, action::CDeposit2, action::CWithdraw,
    action::TokenDelegate, action::ClaimRewards, action::ApproveAgent, action::ApproveBuilderFee,
    action::ReserveRequestWeight, action::Noop, action::UserDexAbstraction,
    action::AgentEnableDexAbstraction, action::UserSetAbstraction, action::AgentSetAbstraction,
    action::SetReferrer, action::EvmUserModify, action::SplitOutcome, action::MergeOutcome,
    action::MergeQuestion, action::NegateOutcome, action::ValidatorL1Stream,
    action::AuthorizeAqav2Role, action::GossipPriorityBid>;

}  // namespace lrvx::hl
