/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * The Hyperliquid exchange client against a signer and a transport that only
 * record. The venue recovers the signer from the body it receives, so a body
 * that differs from what was signed (action text, nonce, vault address or
 * expiry) recovers another address. Every test therefore compares the
 * arguments the signer saw with the body the transport saw.
 *
 * Offline: no network, no key, no signing.
 */

#include "lrvx-connectors/hyperliquid/hl_actions.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_client.h"
#include "lrvx-connectors/hyperliquid/hl_exchange_types.h"
#include "lrvx-connectors/hyperliquid/hl_signer.h"

#include <lrvx/net/abstract_transport.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
using namespace lrvx::hl;

namespace
{

constexpr uint64_t kNonce = 1716531066415ULL;
constexpr uint64_t kExpiresAfter = 1716531126415ULL;
constexpr const char* kApiUrl = "https://api.example.test";
constexpr const char* kVault = "0xabcdef0123456789abcdef0123456789abcdef01";
constexpr const char* kDestination = "0xfedcba9876543210fedcba9876543210fedcba98";

constexpr const char* kSigR = "0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e";
constexpr const char* kSigS = "0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e";
constexpr int kSigV = 28;

// The "signature" member of a body signed by FakeSigner, leading comma
// included.
const std::string kSignatureJson =
    R"(,"signature":{"r":"0xd65369825a9df5d80099e513cce430311d7d26ddf477f5b3a33d2806b100d78e","s":"0x2b54116ff64054968aa237c20ca9ff68000f977c93289157748a3162b6ea940e","v":28})";

using FieldList = std::vector<std::pair<std::string, std::string>>;

// Signs nothing: records what it was asked to sign and hands back the same
// signature every time, or none.
class FakeSigner final : public ISigner
{
 public:
  struct L1Call
  {
    std::string actionJson;
    uint64_t nonceMs{0};
    std::optional<std::string> vaultAddress;
    std::optional<uint64_t> expiresAfterMs;
    bool isMainnet{true};
  };

  struct UserSignedCall
  {
    std::string actionJson;
    std::string primaryType;
    FieldList fields;
  };

  std::string address() const override { return "0x00000000000000000000000000000000000000aa"; }

  std::optional<HlSig> signL1(std::string_view actionJson, uint64_t nonceMs,
                              std::optional<std::string_view> vaultAddress,
                              std::optional<uint64_t> expiresAfterMs, bool isMainnet) override
  {
    L1Call call;
    call.actionJson = std::string{actionJson};
    call.nonceMs = nonceMs;
    if (vaultAddress)
    {
      call.vaultAddress = std::string{*vaultAddress};
    }
    call.expiresAfterMs = expiresAfterMs;
    call.isMainnet = isMainnet;
    l1Calls.push_back(std::move(call));
    return result;
  }

  std::optional<HlSig> signUserSigned(std::string_view actionJson, std::string_view primaryType,
                                      std::span<const TypedField> fields) override
  {
    UserSignedCall call;
    call.actionJson = std::string{actionJson};
    call.primaryType = std::string{primaryType};
    for (const TypedField& f : fields)
    {
      call.fields.emplace_back(std::string{f.name}, std::string{f.type});
    }
    userSignedCalls.push_back(std::move(call));
    return result;
  }

  std::vector<L1Call> l1Calls;
  std::vector<UserSignedCall> userSignedCalls;
  std::optional<HlSig> result = HlSig{kSigR, kSigS, kSigV};
};

// Records every request and answers it at once, on the caller's thread, with
// a canned response or a canned error; or not at all.
class FakeTransport final : public ITransport
{
 public:
  enum class Mode
  {
    Answer,
    Fail,
    Silent,
  };

  struct Call
  {
    std::string url;
    std::string body;
    FieldList headers;
  };

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    Call call;
    call.url = std::string{url};
    call.body = std::string{body};
    for (const auto& [name, value] : headers)
    {
      call.headers.emplace_back(std::string{name}, std::string{value});
    }
    calls.push_back(std::move(call));

    switch (mode)
    {
      case Mode::Answer:
        onSuccess(response);
        break;
      case Mode::Fail:
        onError(error);
        break;
      case Mode::Silent:
        break;
    }
  }

  std::vector<Call> calls;
  Mode mode{Mode::Answer};
  std::string response = R"({"status":"ok","response":{"type":"default"}})";
  std::string error = "HTTP 502: bad gateway";
};

template <typename A>
FieldList fieldsOf()
{
  FieldList out;
  for (const TypedField& f : A::fields())
  {
    out.emplace_back(std::string{f.name}, std::string{f.type});
  }
  return out;
}

template <typename F, size_t... I>
void forEachActionImpl(F& f, std::index_sequence<I...>)
{
  (f(std::type_identity<std::tuple_element_t<I, AllActions>>{}), ...);
}

template <typename F>
void forEachAction(F f)
{
  forEachActionImpl(f, std::make_index_sequence<std::tuple_size_v<AllActions>>{});
}

SendOptions atNonce(uint64_t nonce = kNonce)
{
  SendOptions options;
  options.nonceMs = nonce;
  return options;
}

ActionContext mainnetContext(uint64_t nonce = kNonce)
{
  ActionContext ctx;
  ctx.isMainnet = true;
  ctx.nonceMs = nonce;
  return ctx;
}

uint64_t wallClockMs()
{
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

uint64_t jsonUint(const std::string& json, std::string_view pointer)
{
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  uint64_t value = 0;
  if (parser.parse(json.data(), json.size()).get(root) != simdjson::SUCCESS ||
      root.at_pointer(pointer).get(value) != simdjson::SUCCESS)
  {
    ADD_FAILURE() << "no unsigned integer at " << pointer << " in " << json;
  }
  return value;
}

action::UpdateLeverage leverageAction()
{
  action::UpdateLeverage a;
  a.asset = 1;
  a.isCross = true;
  a.leverage = 20;
  return a;
}

const std::string kLeverageJson =
    R"({"type":"updateLeverage","asset":1,"isCross":true,"leverage":20})";

action::UsdSend usdSendAction()
{
  action::UsdSend a;
  a.destination = kDestination;
  a.amount = hl::Decimal{"1"};
  return a;
}

const std::string kUsdSendJson =
    R"({"destination":"0xfedcba9876543210fedcba9876543210fedcba98","amount":"1","time":1716531066415,"type":"usdSend","signatureChainId":"0x66eee","hyperliquidChain":"Mainnet"})";

constexpr const char* kCloid = "0x0000000000000000000000000000abcd";
constexpr const char* kToken = "PURR:0xc4bf3f870c0e9465323c0b6ed28096c2";

// An instance that validate() accepts, for the actions that have one, and a
// default-built one of the others: the tests of routing and signing are not
// about the checks.
template <typename A>
A sample()
{
  return A{};
}

template <>
action::Order sample<action::Order>()
{
  action::OrderWire w;
  w.asset = 1;
  w.isBuy = true;
  w.price = hl::Decimal{"1891.4"};
  w.size = hl::Decimal{"0.0147"};
  action::Order o;
  o.orders.push_back(w);
  return o;
}

template <>
action::Cancel sample<action::Cancel>()
{
  return action::Cancel{{{1, 77}}, false};
}

template <>
action::CancelByCloid sample<action::CancelByCloid>()
{
  return action::CancelByCloid{{{1, kCloid}}, false};
}

template <>
action::Modify sample<action::Modify>()
{
  action::Modify m;
  m.oid = uint64_t{77};
  m.order = sample<action::Order>().orders[0];
  return m;
}

template <>
action::BatchModify sample<action::BatchModify>()
{
  action::BatchModify b;
  b.modifies.push_back({uint64_t{77}, sample<action::Order>().orders[0]});
  return b;
}

template <>
action::TwapOrder sample<action::TwapOrder>()
{
  return action::TwapOrder{1, true, hl::Decimal{"0.5"}, false, 30, false};
}

template <>
action::TrailingStop sample<action::TrailingStop>()
{
  action::TrailingStop t;
  t.asset = 1;
  t.sz = hl::Decimal{"0.5"};
  t.retracement = action::RetracementPct{"1.5%"};
  return t;
}

template <>
action::UpdateIsolatedMargin sample<action::UpdateIsolatedMargin>()
{
  return action::UpdateIsolatedMargin{1, true, 1'000'000};
}

template <>
action::TopUpIsolatedOnlyMargin sample<action::TopUpIsolatedOnlyMargin>()
{
  return action::TopUpIsolatedOnlyMargin{1, hl::Decimal{"5"}};
}

template <>
action::SendAsset sample<action::SendAsset>()
{
  return action::SendAsset{kDestination, "", "spot", kToken, hl::Decimal{"1"}, ""};
}

template <>
action::AgentSendAsset sample<action::AgentSendAsset>()
{
  return action::AgentSendAsset{kDestination, "", "spot", kToken, hl::Decimal{"1"}, ""};
}

template <>
action::SendToEvmWithData sample<action::SendToEvmWithData>()
{
  action::SendToEvmWithData a;
  a.token = kToken;
  a.amount = hl::Decimal{"1"};
  a.destinationRecipient = kDestination;
  return a;
}

template <>
action::UsdSend sample<action::UsdSend>()
{
  return usdSendAction();
}

template <>
action::SpotSend sample<action::SpotSend>()
{
  return action::SpotSend{kDestination, kToken, hl::Decimal{"1"}};
}

template <>
action::Withdraw3 sample<action::Withdraw3>()
{
  return action::Withdraw3{kDestination, hl::Decimal{"1"}};
}

template <>
action::UsdClassTransfer sample<action::UsdClassTransfer>()
{
  return action::UsdClassTransfer{hl::Decimal{"1"}, true, std::nullopt};
}

template <>
action::VaultTransfer sample<action::VaultTransfer>()
{
  return action::VaultTransfer{kVault, true, 1'000'000};
}

template <>
action::Hip3LiquidatorTransfer sample<action::Hip3LiquidatorTransfer>()
{
  return action::Hip3LiquidatorTransfer{"xyz", 1'000'000'000, true};
}

template <>
action::SubAccountTransfer sample<action::SubAccountTransfer>()
{
  return action::SubAccountTransfer{kVault, true, 1'000'000};
}

template <>
action::SubAccountSpotTransfer sample<action::SubAccountSpotTransfer>()
{
  return action::SubAccountSpotTransfer{kVault, true, kToken, hl::Decimal{"1"}};
}

class HlExchangeClientTest : public ::testing::Test
{
 protected:
  std::shared_ptr<FakeTransport> transport = std::make_shared<FakeTransport>();
  std::shared_ptr<FakeSigner> signer = std::make_shared<FakeSigner>();
  ExchangeClient client{transport, kApiUrl, signer, true};
};

}  // namespace

TEST_F(HlExchangeClientTest, L1ActionIsSignedThroughSignL1WithTheActionItPosts)
{
  const Result<std::string> body = client.signedBody(leverageAction(), atNonce());
  ASSERT_TRUE(body.ok()) << body.error;

  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_TRUE(signer->userSignedCalls.empty());
  const FakeSigner::L1Call& call = signer->l1Calls[0];
  EXPECT_EQ(call.actionJson, kLeverageJson);
  EXPECT_EQ(call.nonceMs, kNonce);
  EXPECT_FALSE(call.vaultAddress.has_value());
  EXPECT_FALSE(call.expiresAfterMs.has_value());
  EXPECT_TRUE(call.isMainnet);

  EXPECT_EQ(body.value,
            R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" + kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, L1VaultAddressAndExpiryAreSignedAndPosted)
{
  SendOptions options = atNonce();
  options.vaultAddress = kVault;
  options.expiresAfterMs = kExpiresAfter;

  const Result<std::string> body = client.signedBody(leverageAction(), options);
  ASSERT_TRUE(body.ok()) << body.error;

  ASSERT_EQ(signer->l1Calls.size(), 1u);
  const FakeSigner::L1Call& call = signer->l1Calls[0];
  EXPECT_EQ(call.actionJson, kLeverageJson);
  EXPECT_EQ(call.nonceMs, kNonce);
  EXPECT_EQ(call.vaultAddress, std::optional<std::string>{kVault});
  EXPECT_EQ(call.expiresAfterMs, std::optional<uint64_t>{kExpiresAfter});

  EXPECT_EQ(
      body.value,
      R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" + kSignatureJson +
          R"(,"vaultAddress":"0xabcdef0123456789abcdef0123456789abcdef01","expiresAfter":1716531126415})");
}

TEST_F(HlExchangeClientTest, L1VaultAddressAlone)
{
  SendOptions options = atNonce();
  options.vaultAddress = kVault;

  const Result<std::string> body = client.signedBody(leverageAction(), options);
  ASSERT_TRUE(body.ok()) << body.error;
  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_EQ(signer->l1Calls[0].vaultAddress, std::optional<std::string>{kVault});
  EXPECT_FALSE(signer->l1Calls[0].expiresAfterMs.has_value());
  EXPECT_EQ(body.value, R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" +
                            kSignatureJson +
                            R"(,"vaultAddress":"0xabcdef0123456789abcdef0123456789abcdef01"})");
}

TEST_F(HlExchangeClientTest, L1ExpiryAlone)
{
  SendOptions options = atNonce();
  options.expiresAfterMs = kExpiresAfter;

  const Result<std::string> body = client.signedBody(leverageAction(), options);
  ASSERT_TRUE(body.ok()) << body.error;
  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_FALSE(signer->l1Calls[0].vaultAddress.has_value());
  EXPECT_EQ(signer->l1Calls[0].expiresAfterMs, std::optional<uint64_t>{kExpiresAfter});
  EXPECT_EQ(body.value, R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" +
                            kSignatureJson + R"(,"expiresAfter":1716531126415})");
}

// An empty vault address is "no vault", for the signature and the body alike:
// signing with one and posting without it would recover another signer.
TEST_F(HlExchangeClientTest, L1EmptyVaultAddressIsNoVault)
{
  SendOptions options = atNonce();
  options.vaultAddress = "";

  const Result<std::string> body = client.signedBody(leverageAction(), options);
  ASSERT_TRUE(body.ok()) << body.error;
  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_FALSE(signer->l1Calls[0].vaultAddress.has_value());
  EXPECT_EQ(body.value.find("vaultAddress"), std::string::npos) << body.value;
}

// The body stays JSON whatever text the vault address holds: the client
// does not check it is an address, so it must at least escape it.
TEST_F(HlExchangeClientTest, L1VaultAddressIsEscapedInTheBody)
{
  SendOptions options = atNonce();
  options.vaultAddress = "0x\"ab\\c";

  const Result<std::string> body = client.signedBody(leverageAction(), options);
  ASSERT_TRUE(body.ok()) << body.error;
  EXPECT_EQ(body.value, R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" +
                            kSignatureJson + R"(,"vaultAddress":"0x\"ab\\c"})");
}

TEST_F(HlExchangeClientTest, L1NetworkReachesTheSigner)
{
  ExchangeClient testnet{transport, kApiUrl, signer, false};
  EXPECT_FALSE(testnet.isMainnet());
  ASSERT_TRUE(testnet.signedBody(leverageAction(), atNonce()).ok());
  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_FALSE(signer->l1Calls[0].isMainnet);
  // The action itself does not change with the network.
  EXPECT_EQ(signer->l1Calls[0].actionJson, kLeverageJson);
}

// agentSendAsset is the L1 action that repeats the request nonce inside the
// action; the venue requires the two to be equal.
TEST_F(HlExchangeClientTest, L1ActionThatCarriesTheNonceGetsTheRequestNonce)
{
  action::AgentSendAsset a;
  a.destination = kDestination;
  a.sourceDex = "";
  a.destinationDex = "spot";
  a.token = "PURR:0xc4bf3f870c0e9465323c0b6ed28096c2";
  a.amount = hl::Decimal{"0.01"};

  const Result<std::string> body = client.signedBody(a, atNonce(1700000000123ULL));
  ASSERT_TRUE(body.ok()) << body.error;
  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_TRUE(signer->userSignedCalls.empty());
  EXPECT_EQ(signer->l1Calls[0].nonceMs, 1700000000123ULL);
  EXPECT_EQ(
      signer->l1Calls[0].actionJson,
      R"({"type":"agentSendAsset","destination":"0xfedcba9876543210fedcba9876543210fedcba98","sourceDex":"","destinationDex":"spot","token":"PURR:0xc4bf3f870c0e9465323c0b6ed28096c2","amount":"0.01","fromSubAccount":"","nonce":1700000000123})");
  EXPECT_EQ(jsonUint(body.value, "/nonce"), 1700000000123ULL);
  EXPECT_EQ(jsonUint(body.value, "/action/nonce"), 1700000000123ULL);
}

TEST_F(HlExchangeClientTest, EveryL1ActionGoesThroughSignL1AndNeverThroughSignUserSigned)
{
  SendOptions options = atNonce();
  options.vaultAddress = kVault;
  options.expiresAfterMs = kExpiresAfter;

  int l1Actions = 0;
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        if constexpr (!UserSignedAction<A>)
        {
          ++l1Actions;
          signer->l1Calls.clear();
          signer->userSignedCalls.clear();
          if constexpr (forbidsVault<A>())
          {
            return;
          }

          const std::string json = sample<A>().json(mainnetContext());
          const Result<std::string> body = client.signedBody(sample<A>(), options);
          ASSERT_TRUE(body.ok()) << A::type << ": " << body.error;

          EXPECT_TRUE(signer->userSignedCalls.empty()) << A::type;
          ASSERT_EQ(signer->l1Calls.size(), 1u) << A::type;
          EXPECT_EQ(signer->l1Calls[0].actionJson, json);
          EXPECT_EQ(signer->l1Calls[0].nonceMs, kNonce) << A::type;
          EXPECT_EQ(signer->l1Calls[0].vaultAddress, std::optional<std::string>{kVault}) << A::type;
          EXPECT_EQ(signer->l1Calls[0].expiresAfterMs, std::optional<uint64_t>{kExpiresAfter})
              << A::type;
          EXPECT_EQ(
              body.value,
              R"({"action":)" + json + R"(,"nonce":1716531066415)" + kSignatureJson +
                  R"(,"vaultAddress":"0xabcdef0123456789abcdef0123456789abcdef01","expiresAfter":1716531126415})");
        }
      });
  EXPECT_EQ(l1Actions, 33);
}

TEST_F(HlExchangeClientTest, AccountOnlyActionsRefuseAVaultAndAreNotSigned)
{
  const std::set<std::string_view> accountOnly{"vaultTransfer",      "createSubAccount",
                                               "subAccountTransfer", "subAccountSpotTransfer",
                                               "setReferrer",        "evmUserModify"};
  SendOptions withVault = atNonce();
  withVault.vaultAddress = kVault;
  SendOptions emptyVault = atNonce();
  emptyVault.vaultAddress = std::string{};

  std::set<std::string_view> refused;
  int vaultAccepted = 0;
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        if constexpr (!UserSignedAction<A>)
        {
          signer->l1Calls.clear();
          const Result<std::string> body = client.signedBody(sample<A>(), withVault);
          if (forbidsVault<A>())
          {
            refused.insert(A::type);
            EXPECT_FALSE(body.ok()) << A::type;
            EXPECT_EQ(body.error, "this action cannot be signed for a vault") << A::type;
            EXPECT_TRUE(signer->l1Calls.empty()) << A::type << " was signed";

            // An empty vault is no vault.
            const Result<std::string> plain = client.signedBody(sample<A>(), emptyVault);
            ASSERT_TRUE(plain.ok()) << A::type << ": " << plain.error;
            simdjson::dom::parser parser;
            simdjson::dom::element root;
            ASSERT_EQ(parser.parse(plain.value).get(root), simdjson::SUCCESS) << A::type;
            EXPECT_TRUE(root["vaultAddress"].error() == simdjson::NO_SUCH_FIELD)
                << A::type << ": the body names a vault";
            ASSERT_EQ(signer->l1Calls.size(), 1u) << A::type;
            EXPECT_FALSE(signer->l1Calls[0].vaultAddress.has_value()) << A::type;
          }
          else
          {
            ++vaultAccepted;
            EXPECT_TRUE(body.ok()) << A::type << ": " << body.error;
          }
        }
      });
  EXPECT_EQ(refused, accountOnly);
  EXPECT_EQ(vaultAccepted, 27);
}

TEST_F(HlExchangeClientTest, UserSignedActionIsSignedThroughSignUserSignedWithTheActionItPosts)
{
  const Result<std::string> body = client.signedBody(usdSendAction(), atNonce());
  ASSERT_TRUE(body.ok()) << body.error;

  EXPECT_TRUE(signer->l1Calls.empty());
  ASSERT_EQ(signer->userSignedCalls.size(), 1u);
  const FakeSigner::UserSignedCall& call = signer->userSignedCalls[0];
  EXPECT_EQ(call.actionJson, kUsdSendJson);
  EXPECT_EQ(call.primaryType, "HyperliquidTransaction:UsdSend");
  EXPECT_EQ(call.fields, (FieldList{{"hyperliquidChain", "string"},
                                    {"destination", "string"},
                                    {"amount", "string"},
                                    {"time", "uint64"}}));

  EXPECT_EQ(body.value,
            R"({"action":)" + kUsdSendJson + R"(,"nonce":1716531066415)" + kSignatureJson + "}");
}

// The venue does not take a vault address or an expiry with a user-signed
// action, and neither is part of what is signed.
TEST_F(HlExchangeClientTest, UserSignedBodyHasNoVaultAddressAndNoExpiry)
{
  SendOptions options = atNonce();
  options.vaultAddress = kVault;
  options.expiresAfterMs = kExpiresAfter;

  const Result<std::string> body = client.signedBody(usdSendAction(), options);
  ASSERT_TRUE(body.ok()) << body.error;

  EXPECT_TRUE(signer->l1Calls.empty());
  ASSERT_EQ(signer->userSignedCalls.size(), 1u);
  EXPECT_EQ(signer->userSignedCalls[0].actionJson, kUsdSendJson);
  EXPECT_EQ(body.value.find("vaultAddress"), std::string::npos) << body.value;
  EXPECT_EQ(body.value.find("expiresAfter"), std::string::npos) << body.value;
  EXPECT_EQ(body.value,
            R"({"action":)" + kUsdSendJson + R"(,"nonce":1716531066415)" + kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, UserSignedActionCarriesTheClientsNetworkAndChainId)
{
  ExchangeClient testnet{transport, kApiUrl, signer, false};
  testnet.setSignatureChainId("0xa4b1");

  const Result<std::string> body = testnet.signedBody(usdSendAction(), atNonce(1700000000123ULL));
  ASSERT_TRUE(body.ok()) << body.error;

  const std::string expected =
      R"({"destination":"0xfedcba9876543210fedcba9876543210fedcba98","amount":"1","time":1700000000123,"type":"usdSend","signatureChainId":"0xa4b1","hyperliquidChain":"Testnet"})";
  ASSERT_EQ(signer->userSignedCalls.size(), 1u);
  EXPECT_EQ(signer->userSignedCalls[0].actionJson, expected);
  EXPECT_EQ(body.value,
            R"({"action":)" + expected + R"(,"nonce":1700000000123)" + kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, EveryUserSignedActionGoesThroughSignUserSignedAndNeverThroughSignL1)
{
  SendOptions options = atNonce();
  options.vaultAddress = kVault;
  options.expiresAfterMs = kExpiresAfter;

  int userSignedActions = 0;
  forEachAction(
      [&]<typename A>(std::type_identity<A>)
      {
        if constexpr (UserSignedAction<A>)
        {
          ++userSignedActions;
          signer->l1Calls.clear();
          signer->userSignedCalls.clear();

          const std::string json = sample<A>().json(mainnetContext());
          const Result<std::string> body = client.signedBody(sample<A>(), options);
          ASSERT_TRUE(body.ok()) << A::type << ": " << body.error;

          EXPECT_TRUE(signer->l1Calls.empty()) << A::type;
          ASSERT_EQ(signer->userSignedCalls.size(), 1u) << A::type;
          EXPECT_EQ(signer->userSignedCalls[0].actionJson, json);
          EXPECT_EQ(signer->userSignedCalls[0].primaryType, A::primaryType);
          EXPECT_EQ(signer->userSignedCalls[0].fields, fieldsOf<A>()) << A::type;
          EXPECT_EQ(body.value,
                    R"({"action":)" + json + R"(,"nonce":1716531066415)" + kSignatureJson + "}");
        }
      });
  EXPECT_EQ(userSignedActions, 13);
}

TEST_F(HlExchangeClientTest, GivenNonceIsUsedForTheSignatureAndTheBody)
{
  const Result<std::string> body = client.signedBody(action::Noop{}, atNonce(42));
  ASSERT_TRUE(body.ok()) << body.error;
  ASSERT_EQ(signer->l1Calls.size(), 1u);
  EXPECT_EQ(signer->l1Calls[0].nonceMs, 42u);
  EXPECT_EQ(body.value, R"({"action":{"type":"noop"},"nonce":42)" + kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, WithoutANonceEachRequestGetsAFreshIncreasingOne)
{
  const uint64_t before = wallClockMs();
  const Result<std::string> first = client.signedBody(action::Noop{});
  const Result<std::string> second = client.signedBody(action::Noop{});
  const Result<std::string> third = client.signedBody(action::Noop{});
  const uint64_t after = wallClockMs();
  ASSERT_TRUE(first.ok()) << first.error;
  ASSERT_TRUE(second.ok()) << second.error;
  ASSERT_TRUE(third.ok()) << third.error;

  ASSERT_EQ(signer->l1Calls.size(), 3u);
  const uint64_t n1 = signer->l1Calls[0].nonceMs;
  const uint64_t n2 = signer->l1Calls[1].nonceMs;
  const uint64_t n3 = signer->l1Calls[2].nonceMs;
  EXPECT_GE(n1, before);
  EXPECT_GT(n2, n1);
  EXPECT_GT(n3, n2);
  // A nonce is the clock, moved forward only as far as uniqueness needs.
  EXPECT_LE(n3, after + 1000);

  EXPECT_EQ(jsonUint(first.value, "/nonce"), n1);
  EXPECT_EQ(jsonUint(second.value, "/nonce"), n2);
  EXPECT_EQ(jsonUint(third.value, "/nonce"), n3);
}

TEST_F(HlExchangeClientTest, FreshNonceOfAUserSignedActionIsTheOneInsideTheAction)
{
  const uint64_t before = wallClockMs();
  const Result<std::string> body = client.signedBody(usdSendAction());
  ASSERT_TRUE(body.ok()) << body.error;

  const uint64_t nonce = jsonUint(body.value, "/nonce");
  EXPECT_GE(nonce, before);
  EXPECT_EQ(jsonUint(body.value, "/action/time"), nonce);
  ASSERT_EQ(signer->userSignedCalls.size(), 1u);
  EXPECT_EQ(jsonUint(signer->userSignedCalls[0].actionJson, "/time"), nonce);
}

TEST_F(HlExchangeClientTest, UrlIsTheApiUrlWithTheExchangePath)
{
  EXPECT_EQ(client.url(), "https://api.example.test/exchange");
  EXPECT_TRUE(client.isMainnet());
}

TEST_F(HlExchangeClientTest, SignedBodyPostsNothing)
{
  ASSERT_TRUE(client.signedBody(leverageAction(), atNonce()).ok());
  ASSERT_TRUE(client.signedBody(usdSendAction(), atNonce()).ok());
  EXPECT_TRUE(transport->calls.empty());
}

TEST_F(HlExchangeClientTest, CallPostsTheSignedBodyToTheExchangeUrlAsJson)
{
  const Result<DefaultResponse> r = client.call(leverageAction(), atNonce());
  ASSERT_TRUE(r.ok()) << r.error;

  ASSERT_EQ(transport->calls.size(), 1u);
  const FakeTransport::Call& call = transport->calls[0];
  EXPECT_EQ(call.url, "https://api.example.test/exchange");
  EXPECT_EQ(call.headers, (FieldList{{"Content-Type", "application/json"}}));
  EXPECT_EQ(call.body,
            R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" + kSignatureJson + "}");
  EXPECT_EQ(signer->l1Calls.size(), 1u);
}

TEST_F(HlExchangeClientTest, SendPostsTheSignedBodyToTheExchangeUrlAsJson)
{
  SendOptions options = atNonce();
  options.vaultAddress = kVault;
  options.expiresAfterMs = kExpiresAfter;

  int answers = 0;
  Result<DefaultResponse> answer;
  client.send(
      leverageAction(),
      [&](Result<DefaultResponse> r)
      {
        ++answers;
        answer = std::move(r);
      },
      options);

  EXPECT_EQ(answers, 1);
  EXPECT_TRUE(answer.ok()) << answer.error;
  ASSERT_EQ(transport->calls.size(), 1u);
  const FakeTransport::Call& call = transport->calls[0];
  EXPECT_EQ(call.url, "https://api.example.test/exchange");
  EXPECT_EQ(call.headers, (FieldList{{"Content-Type", "application/json"}}));
  EXPECT_EQ(
      call.body,
      R"({"action":)" + kLeverageJson + R"(,"nonce":1716531066415)" + kSignatureJson +
          R"(,"vaultAddress":"0xabcdef0123456789abcdef0123456789abcdef01","expiresAfter":1716531126415})");
}

TEST_F(HlExchangeClientTest, UserSignedActionIsPostedTheSameWay)
{
  const Result<DefaultResponse> r = client.call(usdSendAction(), atNonce());
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].url, "https://api.example.test/exchange");
  EXPECT_EQ(transport->calls[0].headers, (FieldList{{"Content-Type", "application/json"}}));
  EXPECT_EQ(transport->calls[0].body,
            R"({"action":)" + kUsdSendJson + R"(,"nonce":1716531066415)" + kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, PostSendsTheBodyItIsGivenAndHandsBackTheAnswerText)
{
  transport->response = R"({"status":"ok","response":{"type":"default"}})";
  int answers = 0;
  Result<std::string> answer;
  client.post(R"({"already":"signed"})",
              [&](Result<std::string> r)
              {
                ++answers;
                answer = std::move(r);
              });

  EXPECT_EQ(answers, 1);
  ASSERT_TRUE(answer.ok()) << answer.error;
  EXPECT_EQ(answer.value, R"({"status":"ok","response":{"type":"default"}})");
  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(transport->calls[0].url, "https://api.example.test/exchange");
  EXPECT_EQ(transport->calls[0].body, R"({"already":"signed"})");
  EXPECT_TRUE(signer->l1Calls.empty());
  EXPECT_TRUE(signer->userSignedCalls.empty());
}

TEST_F(HlExchangeClientTest, CallReturnsTheDecodedAnswer)
{
  transport->response =
      R"({"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":777}},{"error":"Order must have minimum value of $10."}]}}})";

  action::Order order;
  action::OrderWire wire;
  wire.asset = 1;
  wire.isBuy = true;
  wire.price = hl::Decimal{"100"};
  wire.size = hl::Decimal{"100"};
  order.orders.push_back(wire);
  order.orders.push_back(wire);

  const Result<OrderResponse> r = client.call(order, atNonce());
  ASSERT_TRUE(r.ok()) << r.error;
  ASSERT_EQ(r.value.statuses.size(), 2u);
  EXPECT_TRUE(r.value.statuses[0].isResting());
  EXPECT_EQ(r.value.statuses[0].oid(), std::optional<uint64_t>{777});
  EXPECT_TRUE(r.value.statuses[1].isError());
  EXPECT_EQ(r.value.statuses[1].error,
            std::optional<std::string>{"Order must have minimum value of $10."});

  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(
      transport->calls[0].body,
      R"({"action":{"type":"order","orders":[{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}},{"a":1,"b":true,"p":"100","s":"100","r":false,"t":{"limit":{"tif":"Gtc"}}}],"grouping":"na"},"nonce":1716531066415)" +
          kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, SendHandsTheDecodedAnswerToTheCallback)
{
  transport->response =
      R"({"status":"ok","response":{"type":"cancel","data":{"statuses":["success",{"error":"Order was never placed, already canceled, or filled."}]}}})";

  action::Cancel cancel;
  cancel.cancels.push_back({1, 777});
  cancel.cancels.push_back({1, 778});

  int answers = 0;
  Result<CancelResponse> answer;
  client.send(
      cancel,
      [&](Result<CancelResponse> r)
      {
        ++answers;
        answer = std::move(r);
      },
      atNonce());

  EXPECT_EQ(answers, 1);
  ASSERT_TRUE(answer.ok()) << answer.error;
  ASSERT_EQ(answer.value.statuses.size(), 2u);
  EXPECT_TRUE(answer.value.statuses[0].isSuccess());
  EXPECT_TRUE(answer.value.statuses[1].isError());
  EXPECT_EQ(answer.value.statuses[1].error, "Order was never placed, already canceled, or filled.");
  ASSERT_EQ(transport->calls.size(), 1u);
  EXPECT_EQ(
      transport->calls[0].body,
      R"({"action":{"type":"cancel","cancels":[{"a":1,"o":777},{"a":1,"o":778}]},"nonce":1716531066415)" +
          kSignatureJson + "}");
}

TEST_F(HlExchangeClientTest, AnswersOfTheOtherTypedActions)
{
  transport->response =
      R"({"status":"ok","response":{"type":"twapOrder","data":{"status":{"running":{"twapId":77738308}}}}})";
  const Result<TwapOrderResponse> twap = client.call(sample<action::TwapOrder>(), atNonce());
  ASSERT_TRUE(twap.ok()) << twap.error;
  EXPECT_EQ(twap.value.status.twapId(), std::optional<uint64_t>{77738308});

  transport->response =
      R"({"status":"ok","response":{"type":"twapCancel","data":{"status":"success"}}})";
  const Result<TwapCancelResponse> twapCancel = client.call(action::TwapCancel{}, atNonce());
  ASSERT_TRUE(twapCancel.ok()) << twapCancel.error;
  EXPECT_TRUE(twapCancel.value.status.isSuccess());

  transport->response =
      R"({"status":"ok","response":{"type":"trailingStop","data":{"oid":77738308}}})";
  const Result<TrailingStopResponse> trailing =
      client.call(sample<action::TrailingStop>(), atNonce());
  ASSERT_TRUE(trailing.ok()) << trailing.error;
  EXPECT_EQ(trailing.value.oid, 77738308u);

  transport->response =
      R"({"status":"ok","response":{"type":"createSubAccount","data":"0xabcdef0123456789abcdef0123456789abcdef01"}})";
  const Result<CreateSubAccountResponse> sub = client.call(action::CreateSubAccount{}, atNonce());
  ASSERT_TRUE(sub.ok()) << sub.error;
  EXPECT_EQ(sub.value.subAccountUser, "0xabcdef0123456789abcdef0123456789abcdef01");
}

// The venue's answer to a signature that recovers an unknown address.
TEST_F(HlExchangeClientTest, RefusalOfTheWholeActionIsTheErrorOfTheResult)
{
  transport->response =
      R"({"status":"err","response":"User or API Wallet 0x00000000000000000000000000000000000000aa does not exist."})";

  const Result<DefaultResponse> viaCall = client.call(leverageAction(), atNonce());
  EXPECT_FALSE(viaCall.ok());
  EXPECT_EQ(viaCall.error,
            "User or API Wallet 0x00000000000000000000000000000000000000aa does not exist.");

  const Result<OrderResponse> typed = client.call(sample<action::Order>(), atNonce());
  EXPECT_FALSE(typed.ok());
  EXPECT_EQ(typed.error,
            "User or API Wallet 0x00000000000000000000000000000000000000aa does not exist.");
  EXPECT_TRUE(typed.value.statuses.empty());

  Result<DefaultResponse> viaSend;
  client.send(
      leverageAction(),
      [&](Result<DefaultResponse> r)
      {
        viaSend = std::move(r);
      },
      atNonce());
  EXPECT_EQ(viaSend.error,
            "User or API Wallet 0x00000000000000000000000000000000000000aa does not exist.");
}

TEST_F(HlExchangeClientTest, AnswerThatIsNotJsonIsAnError)
{
  transport->response = "<html>502 Bad Gateway</html>";
  const Result<OrderResponse> r = client.call(sample<action::Order>(), atNonce());
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "not JSON: <html>502 Bad Gateway</html>");
}

TEST_F(HlExchangeClientTest, SignerThatRefusesAnL1ActionFailsTheRequestWithoutPosting)
{
  signer->result = std::nullopt;

  const Result<std::string> body = client.signedBody(leverageAction(), atNonce());
  EXPECT_FALSE(body.ok());
  EXPECT_EQ(body.error, "signing failed");
  EXPECT_TRUE(body.value.empty());

  const Result<DefaultResponse> viaCall = client.call(leverageAction(), atNonce());
  EXPECT_FALSE(viaCall.ok());
  EXPECT_EQ(viaCall.error, "signing failed");

  int answers = 0;
  Result<DefaultResponse> viaSend;
  client.send(
      leverageAction(),
      [&](Result<DefaultResponse> r)
      {
        ++answers;
        viaSend = std::move(r);
      },
      atNonce());
  EXPECT_EQ(answers, 1);
  EXPECT_FALSE(viaSend.ok());
  EXPECT_EQ(viaSend.error, "signing failed");

  const Result<OrderResponse> typed = client.call(sample<action::Order>(), atNonce());
  EXPECT_FALSE(typed.ok());
  EXPECT_EQ(typed.error, "signing failed");
  EXPECT_TRUE(typed.value.statuses.empty());

  EXPECT_TRUE(transport->calls.empty());
  EXPECT_EQ(signer->l1Calls.size(), 4u);
}

TEST_F(HlExchangeClientTest, SignerThatRefusesAUserSignedActionFailsTheRequestWithoutPosting)
{
  signer->result = std::nullopt;

  const Result<std::string> body = client.signedBody(usdSendAction(), atNonce());
  EXPECT_FALSE(body.ok());
  EXPECT_EQ(body.error, "signing failed");

  const Result<DefaultResponse> viaCall = client.call(usdSendAction(), atNonce());
  EXPECT_FALSE(viaCall.ok());
  EXPECT_EQ(viaCall.error, "signing failed");

  int answers = 0;
  Result<DefaultResponse> viaSend;
  client.send(
      usdSendAction(),
      [&](Result<DefaultResponse> r)
      {
        ++answers;
        viaSend = std::move(r);
      },
      atNonce());
  EXPECT_EQ(answers, 1);
  EXPECT_FALSE(viaSend.ok());
  EXPECT_EQ(viaSend.error, "signing failed");

  EXPECT_TRUE(transport->calls.empty());
  EXPECT_EQ(signer->userSignedCalls.size(), 3u);
  EXPECT_TRUE(signer->l1Calls.empty());
}

TEST_F(HlExchangeClientTest, ClientWithoutASignerFailsTheRequestWithoutPosting)
{
  ExchangeClient noSigner{transport, kApiUrl, nullptr, true};

  EXPECT_EQ(noSigner.signedBody(leverageAction(), atNonce()).error, "no signer");
  EXPECT_EQ(noSigner.signedBody(usdSendAction(), atNonce()).error, "no signer");
  EXPECT_EQ(noSigner.call(leverageAction(), atNonce()).error, "no signer");
  EXPECT_TRUE(transport->calls.empty());
}

TEST_F(HlExchangeClientTest, ClientWithoutATransportReportsIt)
{
  ExchangeClient noTransport{nullptr, kApiUrl, signer, true};

  const Result<DefaultResponse> r = noTransport.call(leverageAction(), atNonce());
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "no transport");
}

TEST_F(HlExchangeClientTest, TransportErrorIsPassedThrough)
{
  transport->mode = FakeTransport::Mode::Fail;
  transport->error = "HTTP 502: bad gateway";

  const Result<DefaultResponse> viaCall = client.call(leverageAction(), atNonce());
  EXPECT_FALSE(viaCall.ok());
  EXPECT_EQ(viaCall.error, "HTTP 502: bad gateway");

  const Result<OrderResponse> typed = client.call(sample<action::Order>(), atNonce());
  EXPECT_FALSE(typed.ok());
  EXPECT_EQ(typed.error, "HTTP 502: bad gateway");
  EXPECT_TRUE(typed.value.statuses.empty());

  int answers = 0;
  Result<DefaultResponse> viaSend;
  client.send(
      usdSendAction(),
      [&](Result<DefaultResponse> r)
      {
        ++answers;
        viaSend = std::move(r);
      },
      atNonce());
  EXPECT_EQ(answers, 1);
  EXPECT_FALSE(viaSend.ok());
  EXPECT_EQ(viaSend.error, "HTTP 502: bad gateway");

  EXPECT_EQ(transport->calls.size(), 3u);
}

// An error must never look like a success, so one that comes without a text
// gets one.
TEST_F(HlExchangeClientTest, TransportErrorWithoutATextIsStillAnError)
{
  transport->mode = FakeTransport::Mode::Fail;
  transport->error = "";

  const Result<DefaultResponse> r = client.call(leverageAction(), atNonce());
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "request failed");
}

TEST_F(HlExchangeClientTest, CallGivesUpWhenNoAnswerComes)
{
  transport->mode = FakeTransport::Mode::Silent;

  const Result<DefaultResponse> r =
      client.call(leverageAction(), atNonce(), std::chrono::milliseconds{20});
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error, "timed out after 20 ms");
  EXPECT_EQ(transport->calls.size(), 1u);
}

namespace
{

action::OrderWire validWire()
{
  action::OrderWire w;
  w.asset = 1;
  w.isBuy = true;
  w.price = hl::Decimal{"1891.4"};
  w.size = hl::Decimal{"0.0147"};
  w.cloid = kCloid;
  return w;
}

action::OrderWire triggerWire()
{
  action::OrderWire w = validWire();
  w.reduceOnly = true;
  w.type = action::TriggerOrderType{true, hl::Decimal{"1800"}, action::Tpsl::Sl};
  return w;
}

action::Order orderOf(action::OrderWire w)
{
  action::Order o;
  o.orders.push_back(std::move(w));
  return o;
}

}  // namespace

class HlExchangeClientValidation : public HlExchangeClientTest
{
 protected:
  template <typename A>
  ::testing::AssertionResult refused(const A& a, std::string_view member)
  {
    signer->l1Calls.clear();
    signer->userSignedCalls.clear();
    const Result<std::string> body = client.signedBody(a, atNonce());
    if (body.ok())
    {
      return ::testing::AssertionFailure() << A::type << " was signed: " << body.value;
    }
    if (!signer->l1Calls.empty() || !signer->userSignedCalls.empty())
    {
      return ::testing::AssertionFailure() << A::type << " reached the signer";
    }
    if (!body.error.starts_with(std::string{member} + " "))
    {
      return ::testing::AssertionFailure()
             << A::type << ": the error does not start with " << member << ": " << body.error;
    }
    return ::testing::AssertionSuccess() << body.error;
  }

  template <typename A>
  ::testing::AssertionResult accepted(const A& a)
  {
    const Result<std::string> body = client.signedBody(a, atNonce());
    if (!body.ok())
    {
      return ::testing::AssertionFailure() << A::type << " was refused: " << body.error;
    }
    return ::testing::AssertionSuccess();
  }
};

TEST_F(HlExchangeClientValidation, OrderWithAMalformedMemberIsRefusedBeforeSigning)
{
  EXPECT_TRUE(accepted(orderOf(validWire())));
  EXPECT_TRUE(accepted(orderOf(triggerWire())));

  EXPECT_TRUE(refused(action::Order{}, "orders"));

  auto w = validWire();
  w.price = hl::Decimal{};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].price"));
  w.price = hl::Decimal{"1e5"};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].price"));
  w.price = hl::Decimal{"0"};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].price"));

  w = validWire();
  w.size = hl::Decimal{};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].size"));
  w.size = hl::Decimal{"0"};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].size"));
  w.size = hl::Decimal{"-0.5"};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].size"));

  w = validWire();
  w.cloid = "0x1234";
  EXPECT_TRUE(refused(orderOf(w), "orders[0].cloid"));
  w.cloid = "0x0000000000000000000000000000abcg";
  EXPECT_TRUE(refused(orderOf(w), "orders[0].cloid"));
  w.cloid = "000000000000000000000000000000abcd";
  EXPECT_TRUE(refused(orderOf(w), "orders[0].cloid"));
  w.cloid = "0x0000000000000000000000000000ABCD";
  EXPECT_TRUE(accepted(orderOf(w)));

  w = triggerWire();
  std::get<action::TriggerOrderType>(w.type).triggerPx = hl::Decimal{"x"};
  EXPECT_TRUE(refused(orderOf(w), "orders[0].triggerPx"));

  // The second order of an action is checked too.
  auto two = orderOf(validWire());
  two.orders.push_back(validWire());
  two.orders[1].size = hl::Decimal{"abc"};
  EXPECT_TRUE(refused(two, "orders[1].size"));

  auto withBuilder = orderOf(validWire());
  withBuilder.builder = action::Builder{"0xfedcba9876543210fedcba9876543210fedcba9", 10, {}};
  EXPECT_TRUE(refused(withBuilder, "builder.address"));
  withBuilder.builder->address = kDestination;
  EXPECT_TRUE(accepted(withBuilder));
  withBuilder.builder->subBuilders.push_back({"0xnothex", 50000});
  EXPECT_TRUE(refused(withBuilder, "builder.subBuilders[0].address"));
}

// f is in tenths of a basis point; no asset class allows more than 1% (1000).
TEST_F(HlExchangeClientValidation, BuilderFeeAboveOnePercentIsRefused)
{
  auto o = orderOf(validWire());
  o.builder = action::Builder{kDestination, 1000, {}};
  EXPECT_TRUE(accepted(o));
  o.builder->fee = 0;
  EXPECT_TRUE(accepted(o));
  o.builder->fee = 1001;
  EXPECT_TRUE(refused(o, "builder.fee"));
  o.builder->fee = -1;
  EXPECT_TRUE(refused(o, "builder.fee"));
}

// A positionTpsl leg of size "0" is a whole-position TP/SL; anywhere else a
// size must be positive.
TEST_F(HlExchangeClientValidation, OnlyAPositionTpslOrderMayHaveSizeZero)
{
  auto tpsl = orderOf(triggerWire());
  tpsl.orders[0].size = hl::Decimal{"0"};
  EXPECT_TRUE(refused(tpsl, "orders[0].size"));
  tpsl.grouping = action::Grouping::NormalTpsl;
  EXPECT_TRUE(refused(tpsl, "orders[0].size"));
  tpsl.grouping = action::Grouping::PositionTpsl;
  EXPECT_TRUE(accepted(tpsl));
  tpsl.orders[0].size = hl::Decimal{"-1"};
  EXPECT_TRUE(refused(tpsl, "orders[0].size"));
  tpsl.orders[0].size = hl::Decimal{};
  EXPECT_TRUE(refused(tpsl, "orders[0].size"));
}

TEST_F(HlExchangeClientValidation, CancelsAndModifiesWithAMalformedMemberAreRefused)
{
  EXPECT_TRUE(accepted(action::Cancel{{{1, 77}}, false}));
  EXPECT_TRUE(refused(action::Cancel{}, "cancels"));

  EXPECT_TRUE(accepted(action::CancelByCloid{{{1, kCloid}}, false}));
  EXPECT_TRUE(refused(action::CancelByCloid{}, "cancels"));
  EXPECT_TRUE(
      refused(action::CancelByCloid{{{1, kCloid}, {1, "0xabc"}}, false}, "cancels[1].cloid"));

  action::Modify modify;
  modify.oid = uint64_t{77};
  modify.order = validWire();
  EXPECT_TRUE(accepted(modify));
  modify.oid = std::string{kCloid};
  EXPECT_TRUE(accepted(modify));
  modify.oid = std::string{"0xabc"};
  EXPECT_TRUE(refused(modify, "oid"));
  modify.oid = uint64_t{77};
  modify.order.size = hl::Decimal{"0"};
  EXPECT_TRUE(refused(modify, "order.size"));

  action::BatchModify batch;
  EXPECT_TRUE(refused(batch, "modifies"));
  batch.modifies.push_back({uint64_t{77}, validWire()});
  batch.modifies.push_back({std::string{kCloid}, validWire()});
  EXPECT_TRUE(accepted(batch));
  batch.modifies[1].order.price = hl::Decimal{""};
  EXPECT_TRUE(refused(batch, "modifies[1].order.price"));
}

TEST_F(HlExchangeClientValidation, TwapTrailingStopLeverageMarginAndScheduledCancel)
{
  action::TwapOrder twap{1, true, hl::Decimal{"0.5"}, false, 30, false};
  EXPECT_TRUE(accepted(twap));
  twap.size = hl::Decimal{"0"};
  EXPECT_TRUE(refused(twap, "size"));
  twap.size = hl::Decimal{"0.5"};
  twap.minutes = 4;
  EXPECT_TRUE(refused(twap, "minutes"));
  twap.minutes = 1441;
  EXPECT_TRUE(refused(twap, "minutes"));

  action::TrailingStop trailing;
  trailing.asset = 1;
  trailing.sz = hl::Decimal{"0.5"};
  trailing.retracement = action::RetracementPct{"1.5%"};
  EXPECT_TRUE(accepted(trailing));
  trailing.sz = hl::Decimal{};
  EXPECT_TRUE(refused(trailing, "sz"));
  trailing.sz = hl::Decimal{"0.5"};
  trailing.retracement = action::RetracementPct{"1.5"};
  EXPECT_TRUE(refused(trailing, "retracement"));
  trailing.retracement = action::RetracementPct{"0%"};
  EXPECT_TRUE(refused(trailing, "retracement"));
  trailing.retracement = action::RetracementPx{hl::Decimal{"25"}};
  EXPECT_TRUE(accepted(trailing));
  trailing.retracement = action::RetracementPx{hl::Decimal{"-25"}};
  EXPECT_TRUE(refused(trailing, "retracement"));
  trailing.retracement = action::RetracementPx{hl::Decimal{"25"}};
  trailing.activationPx = hl::Decimal{"n/a"};
  EXPECT_TRUE(refused(trailing, "activationPx"));

  EXPECT_TRUE(refused(action::UpdateLeverage{1, true, 0}, "leverage"));
  EXPECT_TRUE(accepted(action::UpdateLeverage{1, true, 1}));
  EXPECT_TRUE(refused(action::UpdateIsolatedMargin{1, true, 0}, "ntli"));
  EXPECT_TRUE(accepted(action::UpdateIsolatedMargin{1, true, -2250000}));
  EXPECT_TRUE(refused(action::TopUpIsolatedOnlyMargin{1, hl::Decimal{"0"}}, "leverage"));
  EXPECT_TRUE(accepted(action::TopUpIsolatedOnlyMargin{1, hl::Decimal{"5"}}));

  EXPECT_TRUE(accepted(action::ScheduleCancel{}));
  EXPECT_TRUE(accepted(action::ScheduleCancel{wallClockMs() + 60'000}));
  EXPECT_TRUE(refused(action::ScheduleCancel{wallClockMs() - 1'000}, "time"));
  // A time in seconds is long past as milliseconds.
  EXPECT_TRUE(refused(action::ScheduleCancel{wallClockMs() / 1000 + 60}, "time"));
}

TEST_F(HlExchangeClientValidation, TransfersWithAMalformedMemberAreRefused)
{
  EXPECT_TRUE(accepted(usdSendAction()));
  auto usd = usdSendAction();
  usd.destination = "0xfedcba9876543210fedcba9876543210fedcba9";
  EXPECT_TRUE(refused(usd, "destination"));
  usd = usdSendAction();
  usd.amount = hl::Decimal{};
  EXPECT_TRUE(refused(usd, "amount"));
  usd.amount = hl::Decimal{"0"};
  EXPECT_TRUE(refused(usd, "amount"));

  action::SpotSend spot{kDestination, kToken, hl::Decimal{"2.5"}};
  EXPECT_TRUE(accepted(spot));
  spot.token.clear();
  EXPECT_TRUE(refused(spot, "token"));

  EXPECT_TRUE(accepted(action::Withdraw3{kDestination, hl::Decimal{"10"}}));
  EXPECT_TRUE(refused(action::Withdraw3{"", hl::Decimal{"10"}}, "destination"));
  EXPECT_TRUE(refused(action::Withdraw3{kDestination, hl::Decimal{"1,5"}}, "amount"));

  action::SendAsset send{kDestination, "", "spot", kToken, hl::Decimal{"1"}, ""};
  EXPECT_TRUE(accepted(send));
  send.fromSubAccount = kVault;
  EXPECT_TRUE(accepted(send));
  send.fromSubAccount = "0x1";
  EXPECT_TRUE(refused(send, "fromSubAccount"));

  action::AgentSendAsset agentSend{kDestination, "", "spot", kToken, hl::Decimal{"1"}, ""};
  EXPECT_TRUE(accepted(agentSend));
  agentSend.amount = hl::Decimal{"-1"};
  EXPECT_TRUE(refused(agentSend, "amount"));

  action::SendToEvmWithData evm;
  evm.token = kToken;
  evm.amount = hl::Decimal{"1"};
  evm.destinationRecipient = kDestination;
  evm.data = "0xabcd";
  EXPECT_TRUE(accepted(evm));
  evm.data = "0xabc";
  EXPECT_TRUE(refused(evm, "data"));
  evm.data = "0x";
  evm.destinationRecipient = "0x12";
  EXPECT_TRUE(refused(evm, "destinationRecipient"));
  // Base58 carries no hex address.
  evm.addressEncoding = action::AddressEncoding::Base58;
  evm.destinationRecipient = "7EcDhSYGxXyscszYEp35KHN8vvw3svAuLKTzXwCFLtV";
  EXPECT_TRUE(accepted(evm));

  action::UsdClassTransfer classTransfer{hl::Decimal{"1"}, true, std::nullopt};
  EXPECT_TRUE(accepted(classTransfer));
  classTransfer.subaccount = "sub";
  EXPECT_TRUE(refused(classTransfer, "subaccount"));

  EXPECT_TRUE(accepted(action::VaultTransfer{kVault, true, 1'000'000}));
  EXPECT_TRUE(refused(action::VaultTransfer{kVault, true, 0}, "usd"));
  EXPECT_TRUE(refused(action::VaultTransfer{"vault", true, 1'000'000}, "vaultAddress"));

  EXPECT_TRUE(accepted(action::SubAccountTransfer{kVault, true, 1'000'000}));
  EXPECT_TRUE(refused(action::SubAccountTransfer{kVault, true, 0}, "usd"));
  EXPECT_TRUE(refused(action::SubAccountTransfer{"", true, 1}, "subAccountUser"));

  EXPECT_TRUE(accepted(action::SubAccountSpotTransfer{kVault, true, kToken, hl::Decimal{"1"}}));
  EXPECT_TRUE(
      refused(action::SubAccountSpotTransfer{kVault, true, kToken, hl::Decimal{"0"}}, "amount"));

  EXPECT_TRUE(accepted(action::Hip3LiquidatorTransfer{"xyz", 2'000'000'000, true}));
  EXPECT_TRUE(refused(action::Hip3LiquidatorTransfer{"xyz", 1'500'000'000, true}, "ntl"));
  EXPECT_TRUE(refused(action::Hip3LiquidatorTransfer{"xyz", 0, true}, "ntl"));
}

TEST_F(HlExchangeClientValidation, SendAndCallReportTheRefusalWithoutPosting)
{
  auto bad = orderOf(validWire());
  bad.orders[0].size = hl::Decimal{};

  std::optional<Result<OrderResponse>> sent;
  client.send(bad,
              [&](Result<OrderResponse> r)
              {
                sent = std::move(r);
              });
  ASSERT_TRUE(sent.has_value());
  EXPECT_FALSE(sent->ok());
  EXPECT_TRUE(sent->error.starts_with("orders[0].size ")) << sent->error;

  const Result<OrderResponse> called = client.call(bad, atNonce());
  EXPECT_FALSE(called.ok());
  EXPECT_TRUE(called.error.starts_with("orders[0].size ")) << called.error;

  EXPECT_TRUE(transport->calls.empty());
  EXPECT_TRUE(signer->l1Calls.empty());
}

// wireDecimal gives an empty Decimal for a value held at another runtime
// scale, and an empty Decimal is refused: such a value never reaches a
// signature. The scale is recorded only with LRVX_SCALE_CHECKS.
TEST_F(HlExchangeClientValidation, PriceAtAnotherRuntimeScaleIsNeverSigned)
{
  auto w = validWire();
  w.price = wireDecimal(Price::fromRaw(189'140'000'000));
  EXPECT_TRUE(accepted(orderOf(w)));
#if LRVX_SCALE_CHECKS
  w.price = wireDecimal(Price::withScale(1'891'400'000, 1'000'000));
  EXPECT_TRUE(refused(orderOf(w), "orders[0].price"));
#endif
}
