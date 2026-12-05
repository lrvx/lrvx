/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

/*
 * The typed feeds of the Hyperliquid websocket: the subscription object each
 * one sends, the routing key a subscription and a message agree on, and what
 * a message's data decodes into.
 *
 * The fixtures under fixtures/hyperliquid/ws are the "data" of real venue
 * messages cut down to a few elements (account addresses replaced by
 * 0x00...01, 0x00...02, ..., transaction hashes by a repeated digit); the
 * *_doc.json files cover feeds and variants no real message showed. The
 * compressed payloads below are raw DEFLATE (zlib with wbits -15) of the
 * fixture files' exact bytes, in base64.
 */

#include "lrvx-connectors/hyperliquid/hl_ws_client.h"
#include "lrvx-connectors/hyperliquid/hl_ws_subscriptions.h"
#include "lrvx-connectors/hyperliquid/hl_ws_types.h"

#include <lrvx/log/abstract_logger.h>
#include <lrvx/net/abstract_websocket_client.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

using namespace lrvx;
namespace sub = lrvx::hl::sub;

namespace
{

std::string fixture(const std::string& name)
{
  const std::string path = std::string(LRVX_CONNECTOR_FIXTURES) + "/hyperliquid/ws/" + name;
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.good()) << "missing fixture " << path;
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

template <typename T>
T load(const std::string& name)
{
  auto r = hl::parse<T>(fixture(name));
  EXPECT_TRUE(r.ok()) << name << ": " << r.error;
  return std::move(r.value);
}

// 0x followed by 40 hexadecimal digits spelling n: the placeholders the
// fixtures carry instead of real account addresses.
std::string addr(unsigned n)
{
  static constexpr char kHex[] = "0123456789abcdef";
  std::string s(42, '0');
  s[1] = 'x';
  for (size_t i = 41; n != 0; --i, n >>= 4)
  {
    s[i] = kHex[n & 0xf];
  }
  return s;
}

std::string hash(char digit) { return "0x" + std::string(64, digit); }

const std::string kUser = addr(1);
const std::string kZeroHash = hash('0');
const std::string kHlp = "0xdfc24b077bc1425ad1dea75bcb6f8158e10df303";

std::string txt(const std::optional<hl::Decimal>& d) { return d ? d->text() : "<none>"; }

std::string txt(const hl::NullableUpdate<hl::Decimal>& u)
{
  if (!u.sent)
  {
    return "<absent>";
  }
  return u.value ? u.value->text() : "<null>";
}

// The compressed feeds' fixture files, deflated and base64-encoded.
constexpr std::string_view kFastAssetCtxsPayload =
    "q+ZSUFBSNjSxsDBQslKoBvKA/NzEouyACiBfyUDP0NzSUkkHKp6ZgiRsYagEFK4FySk5GBoamGM3wMDAFF1/XmlODlxr"
    "Zr6Va3gkNr2GJmZ6Bhh2g0SNDE3BdnPVcgEA";
constexpr std::string_view kPacPayload =
    "lZJPT4QwEMXvfIqGM2namf71aLx4MZ68bDgQQbORxQ3LmkXjd3fKsi4QwNgEJuRNX6c/3iZibEMPY3GcdPX8xdhXX0l5"
    "OVb5tnqNb1gsuKAlQffdnf6+L6r7qinq4tCEJuWME9x67dCHNezd18XHXdY+nkKjBjTkONTzrH1oyqdyF3SJHoyXQjnk"
    "AFZ6bdHb0dF19lwWZzelQMqx2y6r364iTsRt/qsJy/VkjNvsUPRzgHPeKbo6CB3ur+O+8zv5i9Yap4k8QiM4WgNyEc3U"
    "esAhbNVqHsOM7QVDdSzLRQLhuMudu5rSO02u6Tm1n/8IEPFEi2tsJAqkYZ1Ui4goEAZW0mNQS0tZddwIo+jn6bHZkBkY"
    "K+1Sdki0YiE7pFEy1rKDWgOXxs3wi9LoBw==";
constexpr std::string_view kSacPayload =
    "hY5RC4IwFIXf/RWyXmPctd3N9RTRcwRB70MlpCliGon435vJxMjo8Z7v3MPXBWFIVhgBAiPbsHOnC8oqfRxMe3q6iADV"
    "WnNO1iNLTHus7cXmA2NAgQkpPMxNdfNfwIBznEiWeCB0JOVsbm/u6bSnKXgUZ1XcWFNnxfXclKVtxwa6hiv0Q4vsGAP1"
    "UxwWpWf5hy98yRaNtYue8M8yEkIqIUBxBRopcrbBt3XQBy8=";

static_assert(hl::Subscription<sub::Notification>);
static_assert(hl::Subscription<sub::WebData3>);
static_assert(hl::Subscription<sub::TwapStates>);
static_assert(hl::Subscription<sub::ClearinghouseState>);
static_assert(hl::Subscription<sub::OpenOrders>);
static_assert(hl::Subscription<sub::Candle>);
static_assert(hl::Subscription<sub::L2Book>);
static_assert(hl::Subscription<sub::Trades>);
static_assert(hl::Subscription<sub::OrderUpdates>);
static_assert(hl::Subscription<sub::UserEvents>);
static_assert(hl::Subscription<sub::UserFills>);
static_assert(hl::Subscription<sub::UserFundings>);
static_assert(hl::Subscription<sub::UserNonFundingLedgerUpdates>);
static_assert(hl::Subscription<sub::ActiveAssetCtx>);
static_assert(hl::Subscription<sub::ActiveSpotAssetCtx>);
static_assert(hl::Subscription<sub::ActiveAssetData>);
static_assert(hl::Subscription<sub::UserTwapSliceFills>);
static_assert(hl::Subscription<sub::UserTwapHistory>);
static_assert(hl::Subscription<sub::Bbo>);
static_assert(hl::Subscription<sub::SpotState>);
static_assert(hl::Subscription<sub::AllDexsClearinghouseState>);
static_assert(hl::Subscription<sub::OutcomeMetaUpdates>);
static_assert(hl::Subscription<sub::FastAssetCtxs>);
static_assert(hl::Subscription<sub::L2>);
static_assert(hl::Subscription<sub::Pac>);
static_assert(hl::Subscription<sub::Sac>);
static_assert(hl::Subscription<sub::AllMids>);
static_assert(hl::Subscription<sub::AllDexsAssetCtxs>);

template <typename Tuple>
struct EverySubscription;

template <typename... S>
struct EverySubscription<std::tuple<S...>> : std::bool_constant<(hl::Subscription<S> && ...)>
{
};

static_assert(EverySubscription<sub::AllSubscriptions>::value);
// 27 feeds, activeAssetCtx counted twice for its spot channel.
static_assert(std::tuple_size_v<sub::AllSubscriptions> == 28);

// WsClient decodes a channel as one type, so no two feeds may share one.
template <typename... S>
constexpr bool channelsDistinct(std::tuple<S...>*)
{
  constexpr std::array<std::string_view, sizeof...(S)> channels{S::channel...};
  for (size_t i = 0; i < channels.size(); ++i)
  {
    for (size_t j = i + 1; j < channels.size(); ++j)
    {
      if (channels[i] == channels[j])
      {
        return false;
      }
    }
  }
  return true;
}

static_assert(channelsDistinct(static_cast<sub::AllSubscriptions*>(nullptr)));

static_assert(sub::UserEvents::channel == "user");
static_assert(sub::ActiveAssetCtx::channel == "activeAssetCtx");
static_assert(sub::ActiveSpotAssetCtx::channel == "activeSpotAssetCtx");
static_assert(sub::L2::channel == "l2");
static_assert(sub::FastAssetCtxs::compressed && sub::Pac::compressed && sub::Sac::compressed);
// l2 mixes plain and compressed messages on one channel; WsL2 reads both.
static_assert(!sub::L2::compressed);
static_assert(!sub::Trades::compressed && !sub::AllMids::compressed &&
              !sub::AllDexsAssetCtxs::compressed);

// Where a feed sends what an info request answers, it decodes into the info type.
static_assert(std::is_same_v<sub::Trades::Data, std::vector<hl::Trade>>);
static_assert(std::is_same_v<sub::L2Book::Data, hl::L2Book>);
static_assert(std::is_same_v<sub::Candle::Data, hl::Candle>);
static_assert(std::is_same_v<sub::ActiveAssetData::Data, hl::ActiveAssetData>);
static_assert(std::is_same_v<decltype(hl::WsActiveAssetCtx::ctx), hl::PerpAssetCtx>);
static_assert(std::is_same_v<decltype(hl::WsActiveSpotAssetCtx::ctx), hl::SpotAssetCtx>);
static_assert(std::is_same_v<decltype(hl::WsUserFills::fills), std::vector<hl::UserFill>>);
static_assert(std::is_same_v<decltype(hl::WsUserNonFundingLedgerUpdates::nonFundingLedgerUpdates),
                             std::vector<hl::LedgerUpdate>>);
static_assert(std::is_same_v<decltype(hl::WsUserTwapSliceFills::twapSliceFills),
                             std::vector<hl::TwapSliceFill>>);
static_assert(
    std::is_same_v<decltype(hl::WsUserTwapHistory::history), std::vector<hl::TwapHistoryEntry>>);
static_assert(
    std::is_same_v<decltype(hl::WsClearinghouseState::clearinghouseState), hl::ClearinghouseState>);
static_assert(std::is_same_v<decltype(hl::WsOpenOrders::orders), std::vector<hl::FrontendOrder>>);
static_assert(std::is_same_v<decltype(hl::WsSpotState::spotState), hl::SpotClearinghouseState>);
static_assert(std::is_same_v<decltype(hl::WsOrderUpdate::order), hl::OpenOrder>);
static_assert(std::is_same_v<decltype(hl::WsAllMids::mids), hl::AllMids>);
static_assert(std::is_same_v<decltype(hl::WsBbo::bbo),
                             std::pair<std::optional<hl::L2Level>, std::optional<hl::L2Level>>>);
static_assert(std::is_same_v<sub::L2::Data, hl::WsL2>);
static_assert(std::is_same_v<sub::UserEvents::Data, hl::WsUserEvent>);
static_assert(std::is_same_v<sub::OrderUpdates::Data, std::vector<hl::WsOrderUpdate>>);

TEST(HlWsSubscriptionJson, MarketFeeds)
{
  EXPECT_EQ(sub::Trades{"BTC"}.json(), R"({"type":"trades","coin":"BTC"})");
  EXPECT_EQ(sub::Bbo{"xyz:NVDA"}.json(), R"({"type":"bbo","coin":"xyz:NVDA"})");
  EXPECT_EQ((sub::Candle{"BTC", "1m"}.json()), R"({"type":"candle","coin":"BTC","interval":"1m"})");
  EXPECT_EQ(sub::ActiveAssetCtx{"BTC"}.json(), R"({"type":"activeAssetCtx","coin":"BTC"})");
  // The spot form is the same subscription; only the channel of the answer differs.
  EXPECT_EQ(sub::ActiveSpotAssetCtx{"@107"}.json(), R"({"type":"activeAssetCtx","coin":"@107"})");
  EXPECT_EQ(sub::FastAssetCtxs{}.json(), R"({"type":"fastAssetCtxs"})");
  EXPECT_EQ(sub::Pac{}.json(), R"({"type":"pac"})");
  EXPECT_EQ(sub::Sac{}.json(), R"({"type":"sac"})");
  EXPECT_EQ(sub::AllDexsAssetCtxs{}.json(), R"({"type":"allDexsAssetCtxs"})");
  EXPECT_EQ(sub::OutcomeMetaUpdates{}.json(), R"({"type":"outcomeMetaUpdates"})");
}

TEST(HlWsSubscriptionJson, BookFeedsWithAndWithoutAggregation)
{
  EXPECT_EQ(sub::L2Book{"BTC"}.json(), R"({"type":"l2Book","coin":"BTC"})");
  EXPECT_EQ((sub::L2Book{"ETH", 5, 2}.json()),
            R"({"type":"l2Book","coin":"ETH","nSigFigs":5,"mantissa":2})");
  EXPECT_EQ((sub::L2Book{"ETH", 3, std::nullopt}.json()),
            R"({"type":"l2Book","coin":"ETH","nSigFigs":3})");
  EXPECT_EQ((sub::L2Book{"ETH", std::nullopt, 2}.json()),
            R"({"type":"l2Book","coin":"ETH","mantissa":2})");

  EXPECT_EQ(sub::L2{"BTC"}.json(), R"({"type":"l2","c":"BTC"})");
  EXPECT_EQ((sub::L2{"ETH", 5, 2}.json()), R"({"type":"l2","c":"ETH","s":5,"m":2})");
  EXPECT_EQ((sub::L2{"ETH", 4, std::nullopt}.json()), R"({"type":"l2","c":"ETH","s":4})");
}

TEST(HlWsSubscriptionJson, AllMidsWithAndWithoutDex)
{
  EXPECT_EQ(sub::AllMids{}.json(), R"({"type":"allMids"})");
  EXPECT_EQ(sub::AllMids{"xyz"}.json(), R"({"type":"allMids","dex":"xyz"})");
  EXPECT_EQ(sub::AllMids{""}.json(), R"({"type":"allMids","dex":""})");
}

TEST(HlWsSubscriptionJson, UserFeeds)
{
  const std::string u = kUser;
  EXPECT_EQ(sub::Notification{u}.json(), R"({"type":"notification","user":")" + u + R"("})");
  EXPECT_EQ(sub::WebData3{u}.json(), R"({"type":"webData3","user":")" + u + R"("})");
  EXPECT_EQ(sub::OrderUpdates{u}.json(), R"({"type":"orderUpdates","user":")" + u + R"("})");
  EXPECT_EQ(sub::UserEvents{u}.json(), R"({"type":"userEvents","user":")" + u + R"("})");
  EXPECT_EQ(sub::UserFundings{u}.json(), R"({"type":"userFundings","user":")" + u + R"("})");
  EXPECT_EQ(sub::UserNonFundingLedgerUpdates{u}.json(),
            R"({"type":"userNonFundingLedgerUpdates","user":")" + u + R"("})");
  EXPECT_EQ(sub::UserTwapSliceFills{u}.json(),
            R"({"type":"userTwapSliceFills","user":")" + u + R"("})");
  EXPECT_EQ(sub::UserTwapHistory{u}.json(), R"({"type":"userTwapHistory","user":")" + u + R"("})");
  EXPECT_EQ(sub::AllDexsClearinghouseState{u}.json(),
            R"({"type":"allDexsClearinghouseState","user":")" + u + R"("})");
  EXPECT_EQ((sub::ActiveAssetData{u, "BTC"}.json()),
            R"({"type":"activeAssetData","user":")" + u + R"(","coin":"BTC"})");
}

TEST(HlWsSubscriptionJson, UserFeedsWithOptionalParameters)
{
  const std::string u = kUser;
  EXPECT_EQ(sub::UserFills{u}.json(), R"({"type":"userFills","user":")" + u + R"("})");
  EXPECT_EQ((sub::UserFills{u, false}.json()),
            R"({"type":"userFills","user":")" + u + R"(","aggregateByTime":false})");
  EXPECT_EQ((sub::UserFills{u, true}.json()),
            R"({"type":"userFills","user":")" + u + R"(","aggregateByTime":true})");

  EXPECT_EQ(sub::SpotState{u}.json(), R"({"type":"spotState","user":")" + u + R"("})");
  EXPECT_EQ((sub::SpotState{u, true}.json()),
            R"({"type":"spotState","user":")" + u + R"(","isPortfolioMargin":true})");

  EXPECT_EQ(sub::TwapStates{u}.json(), R"({"type":"twapStates","user":")" + u + R"("})");
  EXPECT_EQ((sub::TwapStates{u, "xyz"}.json()),
            R"({"type":"twapStates","user":")" + u + R"(","dex":"xyz"})");
  EXPECT_EQ(sub::ClearinghouseState{u}.json(),
            R"({"type":"clearinghouseState","user":")" + u + R"("})");
  EXPECT_EQ((sub::ClearinghouseState{u, "xyz"}.json()),
            R"({"type":"clearinghouseState","user":")" + u + R"(","dex":"xyz"})");
  EXPECT_EQ(sub::OpenOrders{u}.json(), R"({"type":"openOrders","user":")" + u + R"("})");
  EXPECT_EQ((sub::OpenOrders{u, ""}.json()),
            R"({"type":"openOrders","user":")" + u + R"(","dex":""})");
}

TEST(HlWsSubscriptionJson, AddressIsLowercased)
{
  const std::string mixed = "0xAbCdEf0000000000000000000000000000000001";
  const std::string lower = "0xabcdef0000000000000000000000000000000001";
  EXPECT_EQ(sub::UserFills{mixed}.json(), R"({"type":"userFills","user":")" + lower + R"("})");
  EXPECT_EQ(sub::UserFills{mixed}.json(), sub::UserFills{lower}.json());
  EXPECT_EQ((sub::ActiveAssetData{mixed, "BTC"}.json()),
            R"({"type":"activeAssetData","user":")" + lower + R"(","coin":"BTC"})");
  // Only addresses: a coin keeps its case.
  EXPECT_EQ(sub::Trades{"kPEPE"}.json(), R"({"type":"trades","coin":"kPEPE"})");
}

TEST(HlWsSubscriptionJson, ValuesAreEscaped)
{
  EXPECT_EQ(sub::Trades{"a\"b"}.json(), R"({"type":"trades","coin":"a\"b"})");
}

// The subscription matching the message and one that must not.
template <typename S>
void expectRoutes(const S& matching, const S& other, const typename S::Data& data)
{
  EXPECT_FALSE(matching.key().empty());
  EXPECT_EQ(S::keyOf(data), matching.key());
  EXPECT_NE(S::keyOf(data), other.key());
}

template <typename S>
void expectKeyless(const S& s, const typename S::Data& data)
{
  EXPECT_EQ(s.key(), "");
  EXPECT_EQ(S::keyOf(data), "");
}

TEST(HlWsSubscriptionKey, KeyFormats)
{
  EXPECT_EQ(sub::Trades{"BTC"}.key(), "BTC");
  EXPECT_EQ(sub::Trades{"kPEPE"}.key(), "kPEPE");
  EXPECT_EQ((sub::L2Book{"ETH", 5, 2}.key()), "ETH");
  EXPECT_EQ((sub::L2{"ETH", 5, 2}.key()), "ETH");
  EXPECT_EQ(sub::Bbo{"xyz:NVDA"}.key(), "xyz:NVDA");
  EXPECT_EQ((sub::Candle{"BTC", "1m"}.key()), "BTC|1m");
  EXPECT_EQ(sub::ActiveAssetCtx{"BTC"}.key(), "BTC");
  EXPECT_EQ(sub::ActiveSpotAssetCtx{"@107"}.key(), "@107");
  EXPECT_EQ(sub::WebData3{kUser}.key(), kUser);
  EXPECT_EQ(sub::UserFills{kUser}.key(), kUser);
  EXPECT_EQ((sub::ActiveAssetData{kUser, "BTC"}.key()), kUser + "|BTC");
  EXPECT_EQ(sub::TwapStates{kUser}.key(), kUser + "|");
  EXPECT_EQ((sub::TwapStates{kUser, ""}.key()), kUser + "|");
  EXPECT_EQ((sub::ClearinghouseState{kUser, "xyz"}.key()), kUser + "|xyz");
  EXPECT_EQ((sub::OpenOrders{kUser, "xyz"}.key()), kUser + "|xyz");
}

TEST(HlWsSubscriptionKey, AddressPartIsLowercasedOnBothSides)
{
  const std::string mixed = "0xAbCdEf0000000000000000000000000000000001";
  const std::string lower = "0xabcdef0000000000000000000000000000000001";
  EXPECT_EQ(sub::UserFills{mixed}.key(), lower);
  EXPECT_EQ((sub::ActiveAssetData{mixed, "kPEPE"}.key()), lower + "|kPEPE");
  EXPECT_EQ((sub::OpenOrders{mixed, "xyz"}.key()), lower + "|xyz");

  hl::WsUserFills fills;
  fills.user = mixed;
  EXPECT_EQ(sub::UserFills::keyOf(fills), lower);
}

TEST(HlWsSubscriptionKey, CoinFeedsAgreeOnTheirFixtures)
{
  auto trades = load<sub::Trades::Data>("trades.json");
  expectRoutes(sub::Trades{"BTC"}, sub::Trades{"ETH"}, trades);
  trades[0].coin = "ETH";
  EXPECT_EQ(sub::Trades::keyOf(trades), sub::Trades{"ETH"}.key());
  EXPECT_EQ(sub::Trades::keyOf({}), "");

  expectRoutes(sub::L2Book{"BTC"}, sub::L2Book{"ETH"}, load<sub::L2Book::Data>("l2Book.json"));
  expectRoutes(sub::L2Book{"ETH", 5, 2}, sub::L2Book{"BTC", 5, 2},
               load<sub::L2Book::Data>("l2Book_aggregated.json"));
  expectRoutes(sub::Bbo{"BTC"}, sub::Bbo{"ETH"}, load<sub::Bbo::Data>("bbo.json"));
  expectRoutes(sub::ActiveAssetCtx{"BTC"}, sub::ActiveAssetCtx{"ETH"},
               load<sub::ActiveAssetCtx::Data>("activeAssetCtx.json"));
  expectRoutes(sub::ActiveSpotAssetCtx{"@107"}, sub::ActiveSpotAssetCtx{"@108"},
               load<sub::ActiveSpotAssetCtx::Data>("activeSpotAssetCtx.json"));
}

TEST(HlWsSubscriptionKey, CandleKeyTellsCoinAndIntervalApart)
{
  auto candle = load<sub::Candle::Data>("candle.json");
  expectRoutes(sub::Candle{"BTC", "1m"}, sub::Candle{"ETH", "1m"}, candle);
  EXPECT_NE(sub::Candle::keyOf(candle), (sub::Candle{"BTC", "5m"}.key()));
  candle.i = "5m";
  EXPECT_EQ(sub::Candle::keyOf(candle), (sub::Candle{"BTC", "5m"}.key()));
}

TEST(HlWsSubscriptionKey, L2KeyComesFromEveryForm)
{
  expectRoutes(sub::L2{"BTC"}, sub::L2{"ETH"}, load<sub::L2::Data>("l2.json"));
  expectRoutes(sub::L2{"ETH", 5, 2}, sub::L2{"BTC", 5, 2}, load<sub::L2::Data>("l2_diff.json"));
  // The compressed form was inflated while it was decoded.
  expectRoutes(sub::L2{"BTC"}, sub::L2{"ETH"}, load<sub::L2::Data>("l2_compressed.json"));

  hl::WsL2 broken;
  broken.kind = "c";
  broken.compressed = "not base64!";
  EXPECT_EQ(sub::L2::keyOf(broken), "");

  hl::WsL2 unknown;
  unknown.kind = "x";
  unknown.raw.text = R"({"x":1})";
  EXPECT_EQ(sub::L2::keyOf(unknown), "");
}

TEST(HlWsSubscriptionKey, UserFeedsAgreeOnTheirFixtures)
{
  const std::string other = addr(2);
  expectRoutes(sub::WebData3{kUser}, sub::WebData3{other},
               load<sub::WebData3::Data>("webData3.json"));
  expectRoutes(sub::UserFills{kUser}, sub::UserFills{other},
               load<sub::UserFills::Data>("userFills.json"));
  // aggregateByTime does not change the key: the message does not say.
  expectRoutes(sub::UserFills{kUser, false}, sub::UserFills{other, false},
               load<sub::UserFills::Data>("userFills.json"));
  expectRoutes(sub::UserFundings{kUser}, sub::UserFundings{other},
               load<sub::UserFundings::Data>("userFundings.json"));
  expectRoutes(sub::UserNonFundingLedgerUpdates{kUser}, sub::UserNonFundingLedgerUpdates{other},
               load<sub::UserNonFundingLedgerUpdates::Data>("userNonFundingLedgerUpdates.json"));
  expectRoutes(sub::UserTwapSliceFills{kUser}, sub::UserTwapSliceFills{other},
               load<sub::UserTwapSliceFills::Data>("userTwapSliceFills.json"));
  expectRoutes(sub::UserTwapHistory{kUser}, sub::UserTwapHistory{other},
               load<sub::UserTwapHistory::Data>("userTwapHistory.json"));
  expectRoutes(sub::SpotState{kUser, true}, sub::SpotState{other, true},
               load<sub::SpotState::Data>("spotState.json"));
  expectRoutes(sub::AllDexsClearinghouseState{kUser}, sub::AllDexsClearinghouseState{other},
               load<sub::AllDexsClearinghouseState::Data>("allDexsClearinghouseState.json"));
}

TEST(HlWsSubscriptionKey, ActiveAssetDataKeyTellsUserAndCoinApart)
{
  auto data = load<sub::ActiveAssetData::Data>("activeAssetData.json");
  expectRoutes(sub::ActiveAssetData{kUser, "BTC"}, sub::ActiveAssetData{kUser, "ETH"}, data);
  EXPECT_NE(sub::ActiveAssetData::keyOf(data), (sub::ActiveAssetData{addr(2), "BTC"}.key()));
  data.coin = "ETH";
  EXPECT_EQ(sub::ActiveAssetData::keyOf(data), (sub::ActiveAssetData{kUser, "ETH"}.key()));
}

TEST(HlWsSubscriptionKey, DexScopedFeedsTreatAMissingDexAsTheFirstDex)
{
  // The venue echoes "dex":"" for a subscription that named no dex.
  const auto twap = load<sub::TwapStates::Data>("twapStates.json");
  expectRoutes(sub::TwapStates{kUser}, sub::TwapStates{kUser, "xyz"}, twap);
  expectRoutes(sub::TwapStates{kUser, ""}, sub::TwapStates{addr(2)}, twap);

  auto ch = load<sub::ClearinghouseState::Data>("clearinghouseState.json");
  expectRoutes(sub::ClearinghouseState{kUser}, sub::ClearinghouseState{kUser, "xyz"}, ch);
  ch.dex = "xyz";
  EXPECT_EQ(sub::ClearinghouseState::keyOf(ch), (sub::ClearinghouseState{kUser, "xyz"}.key()));

  const auto orders = load<sub::OpenOrders::Data>("openOrders.json");
  expectRoutes(sub::OpenOrders{kUser}, sub::OpenOrders{kUser, "xyz"}, orders);
  expectRoutes(sub::OpenOrders{kUser, ""}, sub::OpenOrders{addr(2), ""}, orders);
}

TEST(HlWsSubscriptionKey, FeedsWithoutAKeyGiveAnEmptyOne)
{
  expectKeyless(sub::Notification{kUser}, load<sub::Notification::Data>("notification_doc.json"));
  expectKeyless(sub::OrderUpdates{kUser}, load<sub::OrderUpdates::Data>("orderUpdates_doc.json"));
  expectKeyless(sub::UserEvents{kUser}, load<sub::UserEvents::Data>("userEvents_fills_doc.json"));
  expectKeyless(sub::AllMids{}, load<sub::AllMids::Data>("allMids.json"));
  expectKeyless(sub::AllMids{"xyz"}, load<sub::AllMids::Data>("allMids.json"));
  expectKeyless(sub::FastAssetCtxs{}, load<sub::FastAssetCtxs::Data>("fastAssetCtxs.json"));
  expectKeyless(sub::Pac{}, load<sub::Pac::Data>("pac.json"));
  expectKeyless(sub::Sac{}, load<sub::Sac::Data>("sac.json"));
  expectKeyless(sub::AllDexsAssetCtxs{},
                load<sub::AllDexsAssetCtxs::Data>("allDexsAssetCtxs.json"));
  expectKeyless(sub::OutcomeMetaUpdates{},
                load<sub::OutcomeMetaUpdates::Data>("outcomeMetaUpdates.json"));
}

TEST(HlWsDecode, Trades)
{
  const auto trades = load<sub::Trades::Data>("trades.json");
  ASSERT_EQ(trades.size(), 3u);
  const hl::Trade& t = trades[0];
  EXPECT_EQ(t.coin, "BTC");
  EXPECT_EQ(t.side, "B");
  EXPECT_EQ(t.px.text(), "44208.0");
  EXPECT_EQ(t.sz.text(), "0.47142");
  EXPECT_EQ(t.time, 1796440782254);
  EXPECT_EQ(t.hash, hash('1'));
  EXPECT_EQ(t.tid, 170782106865137u);
  EXPECT_EQ(t.users.first, addr(2));
  EXPECT_EQ(t.users.second, addr(3));
  // A TWAP slice's trade has no transaction hash.
  EXPECT_EQ(trades[2].hash, kZeroHash);
  EXPECT_EQ(trades[2].tid, 860645038970103u);
  EXPECT_EQ(trades[2].users.first, addr(5));
}

TEST(HlWsDecode, Bbo)
{
  const auto bbo = load<sub::Bbo::Data>("bbo.json");
  EXPECT_EQ(bbo.coin, "BTC");
  EXPECT_EQ(bbo.time, 1796440784481);
  ASSERT_TRUE(bbo.bbo.first);
  EXPECT_EQ(bbo.bbo.first->px.text(), "44186.0");
  EXPECT_EQ(bbo.bbo.first->sz.text(), "0.43955");
  EXPECT_EQ(bbo.bbo.first->n, 1);
  ASSERT_TRUE(bbo.bbo.second);
  EXPECT_EQ(bbo.bbo.second->px.text(), "44187.0");
  EXPECT_EQ(bbo.bbo.second->sz.text(), "9.58986");
  EXPECT_EQ(bbo.bbo.second->n, 33);
}

TEST(HlWsDecode, BboWithAnEmptySide)
{
  const auto bbo = load<sub::Bbo::Data>("bbo_doc.json");
  ASSERT_TRUE(bbo.bbo.first);
  EXPECT_EQ(bbo.bbo.first->px.text(), "44186.0");
  EXPECT_FALSE(bbo.bbo.second);
}

TEST(HlWsDecode, L2Book)
{
  const auto book = load<sub::L2Book::Data>("l2Book.json");
  EXPECT_EQ(book.coin, "BTC");
  EXPECT_EQ(book.time, 1796440783935);
  ASSERT_EQ(book.bids().size(), 3u);
  ASSERT_EQ(book.asks().size(), 3u);
  EXPECT_EQ(book.bids()[0].px.text(), "44186.0");
  EXPECT_EQ(book.bids()[0].sz.text(), "1.47596");
  EXPECT_EQ(book.bids()[0].n, 4);
  EXPECT_EQ(book.asks()[0].px.text(), "44187.0");
  EXPECT_EQ(book.asks()[0].sz.text(), "9.44738");
  EXPECT_EQ(book.asks()[0].n, 30);
  EXPECT_FALSE(book.spread);

  const auto aggregated = load<sub::L2Book::Data>("l2Book_aggregated.json");
  EXPECT_EQ(aggregated.coin, "ETH");
  EXPECT_EQ(aggregated.bids()[0].px.text(), "1387.2");
  EXPECT_EQ(aggregated.bids()[0].n, 14);
  EXPECT_EQ(txt(aggregated.spread), "0.1");
}

TEST(HlWsDecode, CandleIsOneObject)
{
  const auto c = load<sub::Candle::Data>("candle.json");
  EXPECT_EQ(c.t, 1796440740000);
  EXPECT_EQ(c.T, 1796440799999);
  EXPECT_EQ(c.s, "BTC");
  EXPECT_EQ(c.i, "1m");
  EXPECT_EQ(c.o.text(), "43960.0");
  EXPECT_EQ(c.c.text(), "44187.0");
  EXPECT_EQ(c.h.text(), "44239.0");
  EXPECT_EQ(c.l.text(), "43944.0");
  EXPECT_EQ(c.v.text(), "83.94466");
  EXPECT_EQ(c.n, 864);
}

TEST(HlWsDecode, AllMids)
{
  const auto mids = load<sub::AllMids::Data>("allMids.json");
  ASSERT_EQ(mids.mids.size(), 4u);
  EXPECT_EQ(mids.mids.at("BTC").text(), "44182.0");
  EXPECT_EQ(mids.mids.at("@107").text(), "58.8275");
  EXPECT_EQ(mids.mids.at("PURR/USDC").text(), "0.0602505");
  EXPECT_EQ(mids.mids.at("#114910").text(), "0.5");
  EXPECT_FALSE(mids.dex);

  const auto withDex =
      hl::parse<sub::AllMids::Data>(R"({"mids":{"xyz:NVDA":"145.2"},"dex":"xyz"})");
  ASSERT_TRUE(withDex.ok()) << withDex.error;
  EXPECT_EQ(withDex.value.dex, "xyz");
  EXPECT_EQ(withDex.value.mids.at("xyz:NVDA").text(), "145.2");
}

TEST(HlWsDecode, ActiveAssetCtxOfAPerp)
{
  const auto a = load<sub::ActiveAssetCtx::Data>("activeAssetCtx.json");
  EXPECT_EQ(a.coin, "BTC");
  EXPECT_EQ(a.ctx.funding.text(), "0.0000125");
  EXPECT_EQ(a.ctx.openInterest.text(), "48680.8549599999");
  EXPECT_EQ(a.ctx.prevDayPx.text(), "52360.0");
  EXPECT_EQ(a.ctx.dayNtlVlm.text(), "13926940019.7242965698");
  EXPECT_EQ(txt(a.ctx.premium), "-0.0005428513");
  EXPECT_EQ(a.ctx.oraclePx.text(), "44211.0");
  EXPECT_EQ(a.ctx.markPx.text(), "44213.0");
  EXPECT_EQ(txt(a.ctx.midPx), "44186.5");
  ASSERT_TRUE(a.ctx.impactPxs);
  EXPECT_EQ(a.ctx.impactPxs->first.text(), "44186.0");
  EXPECT_EQ(a.ctx.impactPxs->second.text(), "44187.0");
  EXPECT_EQ(txt(a.ctx.dayBaseVlm), "288984.6716600005");
}

TEST(HlWsDecode, ActiveAssetCtxOfASpotPair)
{
  const auto a = load<sub::ActiveSpotAssetCtx::Data>("activeSpotAssetCtx.json");
  EXPECT_EQ(a.coin, "@107");
  EXPECT_EQ(a.ctx.prevDayPx.text(), "64.038");
  EXPECT_EQ(a.ctx.dayNtlVlm.text(), "196153240.3736401796");
  EXPECT_EQ(a.ctx.markPx.text(), "58.846");
  EXPECT_EQ(txt(a.ctx.midPx), "58.8455");
  EXPECT_EQ(txt(a.ctx.circulatingSupply), "300749189.2737354636");
  EXPECT_EQ(a.ctx.coin, "@107");
  EXPECT_EQ(txt(a.ctx.totalSupply), "998610479.1001371145");
  EXPECT_EQ(txt(a.ctx.dayBaseVlm), "3193073.9800000046");

  // The perp shape is not the spot one: a spot message on the perp type fails.
  EXPECT_FALSE(hl::parse<sub::ActiveAssetCtx::Data>(fixture("activeSpotAssetCtx.json")).ok());
}

TEST(HlWsDecode, AllDexsAssetCtxs)
{
  const auto a = load<sub::AllDexsAssetCtxs::Data>("allDexsAssetCtxs.json");
  ASSERT_EQ(a.ctxs.size(), 2u);
  EXPECT_EQ(a.ctxs[0].first, "");
  ASSERT_EQ(a.ctxs[0].second.size(), 2u);
  const hl::PerpAssetCtx& btc = a.ctxs[0].second[0];
  EXPECT_EQ(btc.funding.text(), "0.0000125");
  EXPECT_EQ(btc.markPx.text(), "44213.0");
  EXPECT_EQ(txt(btc.premium), "-0.0005428513");
  ASSERT_TRUE(btc.impactPxs);
  EXPECT_EQ(btc.impactPxs->first.text(), "44186.0");
  // An asset nobody quotes.
  const hl::PerpAssetCtx& quiet = a.ctxs[0].second[1];
  EXPECT_EQ(quiet.markPx.text(), "0.37621");
  EXPECT_FALSE(quiet.premium);
  EXPECT_FALSE(quiet.midPx);
  EXPECT_FALSE(quiet.impactPxs);
  EXPECT_EQ(a.ctxs[1].first, "xyz");
  ASSERT_EQ(a.ctxs[1].second.size(), 1u);
  EXPECT_EQ(txt(a.ctxs[1].second[0].midPx), "26784.0");
}

TEST(HlWsDecode, OutcomeMetaUpdatesAsRecorded)
{
  const auto u = load<sub::OutcomeMetaUpdates::Data>("outcomeMetaUpdates.json");
  ASSERT_EQ(u.size(), 1u);
  EXPECT_EQ(u[0].kind, "outcomeSettled");
  EXPECT_EQ(u[0].outcomeSettled, 59252);
  EXPECT_FALSE(u[0].outcomeCreated);
  EXPECT_FALSE(u[0].questionUpdated);
  EXPECT_FALSE(u[0].questionSettled);
  EXPECT_TRUE(u[0].raw.text.empty());
}

TEST(HlWsDecode, OutcomeMetaUpdatesEveryVariant)
{
  const auto u = load<sub::OutcomeMetaUpdates::Data>("outcomeMetaUpdates_doc.json");
  ASSERT_EQ(u.size(), 4u);

  EXPECT_EQ(u[0].kind, "outcomeCreated");
  ASSERT_TRUE(u[0].outcomeCreated);
  EXPECT_EQ(u[0].outcomeCreated->outcome, 59260);
  EXPECT_EQ(u[0].outcomeCreated->name, "Recurring");
  EXPECT_EQ(u[0].outcomeCreated->description,
            "class:priceBinary|underlying:BTC|expiry:20261206-0600|targetPrice:44000|period:1d");
  ASSERT_EQ(u[0].outcomeCreated->sideSpecs.size(), 2u);
  EXPECT_EQ(u[0].outcomeCreated->sideSpecs[0].name, "Yes");
  EXPECT_EQ(u[0].outcomeCreated->sideSpecs[1].name, "No");
  EXPECT_FALSE(u[0].outcomeCreated->sideSpecs[0].token);
  EXPECT_TRUE(u[0].raw.text.empty());

  EXPECT_EQ(u[1].kind, "outcomeSettled");
  EXPECT_EQ(u[1].outcomeSettled, 59252);

  EXPECT_EQ(u[2].kind, "questionUpdated");
  ASSERT_TRUE(u[2].questionUpdated);
  EXPECT_EQ(u[2].questionUpdated->question, 778);
  EXPECT_EQ(u[2].questionUpdated->name, "BTC above?");
  EXPECT_EQ(u[2].questionUpdated->description, "underlying:BTC");
  EXPECT_EQ(u[2].questionUpdated->fallbackOutcome, 59261);
  EXPECT_EQ(u[2].questionUpdated->namedOutcomes, (std::vector<int64_t>{59260, 59262}));
  EXPECT_EQ(u[2].questionUpdated->settledNamedOutcomes, (std::vector<int64_t>{59262}));

  EXPECT_EQ(u[3].kind, "questionSettled");
  EXPECT_EQ(u[3].questionSettled, 777);
}

TEST(HlWsDecode, OutcomeMetaUpdateUnknownKindAndMalformed)
{
  const auto unknown = hl::parse<hl::WsOutcomeMetaUpdate>(R"({"outcomeRenamed":{"outcome":1}})");
  ASSERT_TRUE(unknown.ok()) << unknown.error;
  EXPECT_EQ(unknown.value.kind, "outcomeRenamed");
  EXPECT_EQ(unknown.value.raw.text, R"({"outcomeRenamed":{"outcome":1}})");
  EXPECT_FALSE(unknown.value.outcomeCreated);

  const auto twoKeys = hl::parse<hl::WsOutcomeMetaUpdate>(R"({"outcomeSettled":1,"x":2})");
  EXPECT_EQ(twoKeys.error, "expected one key, got 2");

  const auto settledObject =
      hl::parse<hl::WsOutcomeMetaUpdate>(R"({"outcomeSettled":{"outcome":1}})");
  EXPECT_EQ(settledObject.error, "outcomeSettled: expected integer, got object");

  const auto notObject = hl::parse<hl::WsOutcomeMetaUpdate>("[1]");
  EXPECT_EQ(notObject.error, "expected object, got array");
}

TEST(HlWsDecode, FastAssetCtxsSnapshot)
{
  const auto a = load<sub::FastAssetCtxs::Data>("fastAssetCtxs.json");
  ASSERT_EQ(a.size(), 3u);
  EXPECT_EQ(txt(a.at("#14880").markPx), "0.1799");
  EXPECT_EQ(txt(a.at("#14880").midPx), "0.17981");
  EXPECT_EQ(txt(a.at("io:EWY").markPx), "146.0");
  EXPECT_EQ(txt(a.at("io:EWY").midPx), "146.215");
  // A book without a mid.
  EXPECT_EQ(txt(a.at("@1107").markPx), "0.005");
  EXPECT_EQ(txt(a.at("@1107").midPx), "<null>");
}

TEST(HlWsDecode, FastAssetCtxsUpdateTellsAbsentFromNull)
{
  const auto a = load<sub::FastAssetCtxs::Data>("fastAssetCtxs_diff.json");
  ASSERT_EQ(a.size(), 4u);
  EXPECT_EQ(txt(a.at("xyz:SPCX").markPx), "<none>");
  EXPECT_EQ(txt(a.at("xyz:SPCX").midPx), "130.755");
  EXPECT_EQ(txt(a.at("#580450").markPx), "0.012665");
  EXPECT_EQ(txt(a.at("#580450").midPx), "0.011135");
  EXPECT_EQ(txt(a.at("io:NBIS").markPx), "99.99");
  EXPECT_EQ(txt(a.at("io:NBIS").midPx), "<absent>");
  EXPECT_EQ(txt(a.at("@1121").markPx), "0.063065");
  EXPECT_EQ(txt(a.at("@1121").midPx), "<null>");
}

TEST(HlWsDecode, FastAssetCtxMalformed)
{
  EXPECT_EQ(hl::parse<hl::WsFastAssetCtx>(R"({"midPx":1.5})").error,
            "midPx: expected decimal string, got number");
  EXPECT_EQ(hl::parse<hl::WsFastAssetCtx>("[]").error, "expected object, got array");
  const auto extra = hl::parse<hl::WsFastAssetCtx>(R"({"markPx":"1.0","newKey":3})");
  ASSERT_TRUE(extra.ok()) << extra.error;
  EXPECT_EQ(txt(extra.value.markPx), "1.0");
  EXPECT_EQ(txt(extra.value.midPx), "<absent>");
}

TEST(HlWsDecode, PacSnapshot)
{
  const auto pac = load<sub::Pac::Data>("pac.json");
  ASSERT_EQ(pac.size(), 2u);
  EXPECT_EQ(pac[0].first, "");
  ASSERT_EQ(pac[0].second.size(), 2u);
  const hl::WsPerpAssetCtxDiff& btc = pac[0].second[0];
  EXPECT_EQ(txt(btc.funding), "0.0000125");
  EXPECT_EQ(txt(btc.openInterest), "48680.7958399999");
  EXPECT_EQ(txt(btc.prevDayPx), "52360.0");
  EXPECT_EQ(txt(btc.dayNtlVlm), "13926910483.2271957397");
  EXPECT_EQ(txt(btc.oraclePx), "44211.0");
  EXPECT_EQ(txt(btc.markPx), "44213.0");
  EXPECT_EQ(txt(btc.midPx), "44207.5");
  EXPECT_EQ(txt(btc.dayBaseVlm), "288984.0020500005");
  // This feed sends neither, even in its snapshot.
  EXPECT_EQ(txt(btc.premium), "<absent>");
  EXPECT_FALSE(btc.impactPxs.sent);

  const hl::WsPerpAssetCtxDiff& quiet = pac[0].second[1];
  EXPECT_EQ(txt(quiet.markPx), "0.37621");
  EXPECT_EQ(txt(quiet.midPx), "<null>");

  EXPECT_EQ(pac[1].first, "xyz");
  ASSERT_EQ(pac[1].second.size(), 1u);
  EXPECT_EQ(txt(pac[1].second[0].markPx), "26770.0");
}

TEST(HlWsDecode, PacUpdate)
{
  const auto pac = load<sub::Pac::Data>("pac_diff.json");
  ASSERT_EQ(pac.size(), 2u);
  ASSERT_EQ(pac[0].second.size(), 3u);

  // {}: nothing changed.
  const hl::WsPerpAssetCtxDiff& same = pac[0].second[0];
  EXPECT_FALSE(same.funding);
  EXPECT_FALSE(same.markPx);
  EXPECT_FALSE(same.midPx.sent);
  EXPECT_FALSE(same.premium.sent);

  const hl::WsPerpAssetCtxDiff& most = pac[0].second[1];
  EXPECT_EQ(txt(most.funding), "0.0000125");
  EXPECT_EQ(txt(most.openInterest), "48683.9587799999");
  EXPECT_EQ(txt(most.prevDayPx), "<none>");
  EXPECT_EQ(txt(most.dayNtlVlm), "13927116898.6187973022");
  EXPECT_EQ(txt(most.oraclePx), "44172.8");
  EXPECT_EQ(txt(most.markPx), "44183.0");
  EXPECT_EQ(txt(most.midPx), "44173.5");
  EXPECT_EQ(txt(most.dayBaseVlm), "288988.6816100007");

  const hl::WsPerpAssetCtxDiff& two = pac[0].second[2];
  EXPECT_EQ(txt(two.funding), "-0.0000314524");
  EXPECT_EQ(txt(two.midPx), "0.9531");
  EXPECT_FALSE(two.markPx);

  EXPECT_EQ(pac[1].first, "xyz");
  ASSERT_EQ(pac[1].second.size(), 3u);
  EXPECT_EQ(txt(pac[1].second[2].funding), "0.0000892585");
  EXPECT_EQ(txt(pac[1].second[2].midPx), "176.305");
}

TEST(HlWsDecode, PerpAssetCtxDiffNullableMembers)
{
  const auto d = hl::parse<hl::WsPerpAssetCtxDiff>(
      R"({"premium":null,"impactPxs":["1.0","1.2"],"midPx":null,"markPx":null})");
  ASSERT_TRUE(d.ok()) << d.error;
  EXPECT_EQ(txt(d.value.premium), "<null>");
  EXPECT_TRUE(d.value.impactPxs.sent);
  ASSERT_TRUE(d.value.impactPxs.value);
  EXPECT_EQ(d.value.impactPxs.value->first.text(), "1.0");
  EXPECT_EQ(d.value.impactPxs.value->second.text(), "1.2");
  EXPECT_EQ(txt(d.value.midPx), "<null>");
  // A plain optional member takes null as absent.
  EXPECT_FALSE(d.value.markPx);

  const auto cleared = hl::parse<hl::WsPerpAssetCtxDiff>(R"({"impactPxs":null})");
  ASSERT_TRUE(cleared.ok()) << cleared.error;
  EXPECT_TRUE(cleared.value.impactPxs.sent);
  EXPECT_FALSE(cleared.value.impactPxs.value);

  EXPECT_EQ(hl::parse<hl::WsPerpAssetCtxDiff>(R"({"funding":0.1})").error,
            "funding: expected decimal string, got number");
}

TEST(HlWsDecode, SacSnapshot)
{
  const auto sac = load<sub::Sac::Data>("sac.json");
  ASSERT_EQ(sac.size(), 2u);
  const hl::WsSpotAssetCtxDiff& a = sac.at("#580501");
  EXPECT_EQ(txt(a.prevDayPx), "0.99933");
  EXPECT_EQ(txt(a.dayNtlVlm), "10.01464");
  EXPECT_EQ(txt(a.markPx), "0.010335");
  EXPECT_EQ(txt(a.midPx), "0.49866");
  EXPECT_EQ(txt(a.dayBaseVlm), "109.0");
  EXPECT_EQ(txt(a.circulatingSupply), "105.0");
  EXPECT_FALSE(a.totalSupply);
  const hl::WsSpotAssetCtxDiff& b = sac.at("@1107");
  EXPECT_EQ(txt(b.midPx), "<null>");
  EXPECT_EQ(txt(b.circulatingSupply), "184467440737095.53125");
}

TEST(HlWsDecode, SacUpdate)
{
  const auto sac = load<sub::Sac::Data>("sac_diff.json");
  ASSERT_EQ(sac.size(), 4u);
  EXPECT_EQ(txt(sac.at("#569560").midPx), "0.485115");
  EXPECT_FALSE(sac.at("#569560").markPx);
  EXPECT_EQ(txt(sac.at("#580450").markPx), "0.011555");
  EXPECT_EQ(txt(sac.at("#580450").midPx), "0.010025");
  EXPECT_EQ(txt(sac.at("#556571").dayNtlVlm), "42404.87899");
  EXPECT_EQ(txt(sac.at("#556571").dayBaseVlm), "80048.0");
  EXPECT_EQ(txt(sac.at("#556571").midPx), "0.530365");
  EXPECT_FALSE(sac.at("#556571").prevDayPx);
  EXPECT_EQ(txt(sac.at("@1121").markPx), "0.063033");
  EXPECT_EQ(txt(sac.at("@1121").midPx), "<null>");
}

// Inflated, then decoded as the feed's Data, as WsClient does.
template <typename S>
typename S::Data inflateAndDecode(std::string_view payload, const std::string& fixtureName)
{
  static_assert(S::compressed);
  const std::optional<std::string> text = hl::inflateBase64(payload);
  EXPECT_TRUE(text) << fixtureName;
  if (!text)
  {
    return {};
  }
  EXPECT_EQ(*text, fixture(fixtureName));
  auto r = hl::parse<typename S::Data>(*text);
  EXPECT_TRUE(r.ok()) << r.error;
  return std::move(r.value);
}

TEST(HlWsCompressed, FastAssetCtxsInflateAndDecode)
{
  const auto a = inflateAndDecode<sub::FastAssetCtxs>(kFastAssetCtxsPayload, "fastAssetCtxs.json");
  ASSERT_EQ(a.size(), 3u);
  EXPECT_EQ(txt(a.at("io:EWY").midPx), "146.215");
  EXPECT_EQ(txt(a.at("@1107").midPx), "<null>");
}

TEST(HlWsCompressed, PacInflateAndDecode)
{
  const auto pac = inflateAndDecode<sub::Pac>(kPacPayload, "pac.json");
  ASSERT_EQ(pac.size(), 2u);
  ASSERT_EQ(pac[0].second.size(), 2u);
  EXPECT_EQ(txt(pac[0].second[0].markPx), "44213.0");
  EXPECT_EQ(txt(pac[0].second[1].midPx), "<null>");
}

TEST(HlWsCompressed, SacInflateAndDecode)
{
  const auto sac = inflateAndDecode<sub::Sac>(kSacPayload, "sac.json");
  ASSERT_EQ(sac.size(), 2u);
  EXPECT_EQ(txt(sac.at("#580501").midPx), "0.49866");
  EXPECT_EQ(txt(sac.at("@1107").midPx), "<null>");
}

TEST(HlWsL2, SnapshotForm)
{
  const auto m = load<sub::L2::Data>("l2.json");
  EXPECT_EQ(m.kind, "s");
  ASSERT_TRUE(m.snapshot);
  EXPECT_FALSE(m.diff);
  EXPECT_FALSE(m.compressed);
  EXPECT_TRUE(m.raw.text.empty());
  EXPECT_EQ(m.snapshot->coin, "BTC");
  EXPECT_EQ(m.snapshot->time, 1796440783935);
  ASSERT_EQ(m.snapshot->bids().size(), 3u);
  EXPECT_EQ(m.snapshot->bids()[0].px.text(), "44186.0");
  EXPECT_EQ(m.snapshot->bids()[0].sz.text(), "1.47596");
  EXPECT_EQ(m.snapshot->bids()[0].n, 4);
  EXPECT_EQ(m.snapshot->asks()[2].px.text(), "44190.0");
}

TEST(HlWsL2, DiffForm)
{
  const auto m = load<sub::L2::Data>("l2_diff.json");
  EXPECT_EQ(m.kind, "u");
  EXPECT_FALSE(m.snapshot);
  EXPECT_FALSE(m.compressed);
  ASSERT_TRUE(m.diff);
  const hl::WsL2Diff& d = *m.diff;
  EXPECT_EQ(d.c, "ETH");
  EXPECT_EQ(d.t, 1796440784481);
  ASSERT_EQ(d.l.first.size(), 3u);
  ASSERT_EQ(d.l.second.size(), 3u);
  EXPECT_EQ(d.l.first[0].p.text(), "1387.0");
  EXPECT_EQ(d.l.first[0].s.text(), "11.5925");
  EXPECT_EQ(d.l.second[0].p.text(), "1387.2");
  EXPECT_EQ(d.l.second[0].s.text(), "110.5921");
  EXPECT_EQ(d.r.first, (std::vector<int>{0}));
  EXPECT_EQ(d.r.second, (std::vector<int>{19}));
  EXPECT_EQ(txt(d.s), "0.1");
}

TEST(HlWsL2, CompressedFormIsInflatedIntoTheDiff)
{
  const auto m = load<sub::L2::Data>("l2_compressed.json");
  EXPECT_EQ(m.kind, "c");
  EXPECT_FALSE(m.snapshot);
  ASSERT_TRUE(m.compressed);
  EXPECT_EQ(m.compressed->substr(0, 12), "VZS7TsYwDEbf");
  ASSERT_TRUE(m.diff);
  EXPECT_EQ(m.diff->c, "BTC");
  EXPECT_EQ(m.diff->t, 1796440784481);
  ASSERT_EQ(m.diff->l.first.size(), 20u);
  EXPECT_EQ(m.diff->l.first[0].p.text(), "44186.0");
  EXPECT_EQ(m.diff->r.first, (std::vector<int>{10, 9, 8, 7, 6, 4, 3}));

  // A "c" that does not inflate, or inflates to something that is not a diff,
  // fails the message with the reason.
  std::string err;
  hl::WsL2 bad;
  simdjson::dom::parser parser;
  EXPECT_FALSE(
      hl::decode(parser.parse(std::string_view{R"({"c":"not base64!"})"}).value(), bad, err));
  EXPECT_EQ(err, "c: not base64 of a DEFLATE stream");

  // inflateL2Diff on the kept text gives the same diff.

  const hl::Result<hl::WsL2Diff> d = hl::inflateL2Diff(*m.compressed);
  ASSERT_TRUE(d.ok()) << d.error;
  EXPECT_EQ(d.value.c, "BTC");
  EXPECT_EQ(d.value.t, 1796440784481);
  ASSERT_EQ(d.value.l.first.size(), 20u);
  ASSERT_EQ(d.value.l.second.size(), 19u);
  EXPECT_EQ(d.value.l.first[0].p.text(), "44186.0");
  EXPECT_EQ(d.value.l.first[0].s.text(), "0.43955");
  EXPECT_EQ(d.value.l.second[0].p.text(), "44187.0");
  EXPECT_EQ(d.value.l.second[0].s.text(), "9.58986");
  EXPECT_EQ(d.value.r.first, (std::vector<int>{10, 9, 8, 7, 6, 4, 3}));
  EXPECT_EQ(d.value.r.second, (std::vector<int>{19}));
  EXPECT_FALSE(d.value.s);
}

TEST(HlWsL2, InflateL2DiffFailures)
{
  EXPECT_EQ(hl::inflateL2Diff("not base64!").error, "not base64 of a DEFLATE stream");
  // A fastAssetCtxs payload inflates, but is no diff.
  const auto notDiff = hl::inflateL2Diff(
      "q1ZyCnFWsqpWyk0syg6oULJSsjQ3NTDQM1Wq1VFyDfFAkTI2MzXQMwJLVVRWWfmFuTiiyBuamOoZ"
      "KdXWAgA=");
  EXPECT_FALSE(notDiff.ok());
  EXPECT_EQ(notDiff.error, "c: missing");
}

TEST(HlWsL2, UnknownAndMalformedForms)
{
  const auto unknown = hl::parse<hl::WsL2>(R"({"z":{"a":1}})");
  ASSERT_TRUE(unknown.ok()) << unknown.error;
  EXPECT_EQ(unknown.value.kind, "z");
  EXPECT_EQ(unknown.value.raw.text, R"({"z":{"a":1}})");
  EXPECT_FALSE(unknown.value.snapshot);
  EXPECT_FALSE(unknown.value.diff);
  EXPECT_FALSE(unknown.value.compressed);

  EXPECT_EQ(hl::parse<hl::WsL2>(R"({"s":{},"u":{}})").error, "expected one key, got 2");
  EXPECT_EQ(hl::parse<hl::WsL2>(R"({})").error, "expected one key, got 0");
  EXPECT_EQ(hl::parse<hl::WsL2>(R"({"c":5})").error, "c: expected string, got number");
  EXPECT_EQ(hl::parse<hl::WsL2>(R"({"u":{"c":"BTC","l":[[],[]],"r":[[],[]]}})").error,
            "u.t: missing");
  EXPECT_EQ(hl::parse<hl::WsL2>(R"("s")").error, "expected object, got string");
}

hl::L2Level level(std::string px, std::string sz, int64_t n)
{
  return hl::L2Level{hl::Decimal{std::move(px)}, hl::Decimal{std::move(sz)}, n};
}

hl::WsL2LevelUpdate update(std::string p, std::string s)
{
  return hl::WsL2LevelUpdate{hl::Decimal{std::move(p)}, hl::Decimal{std::move(s)}};
}

hl::L2Book book(std::vector<hl::L2Level> bids, std::vector<hl::L2Level> asks)
{
  hl::L2Book b;
  b.coin = "BTC";
  b.time = 1000;
  b.levels = {std::move(bids), std::move(asks)};
  return b;
}

hl::WsL2Diff diff(std::vector<hl::WsL2LevelUpdate> bids, std::vector<hl::WsL2LevelUpdate> asks,
                  std::vector<int> removedBids, std::vector<int> removedAsks)
{
  hl::WsL2Diff d;
  d.c = "BTC";
  d.t = 2000;
  d.l = {std::move(bids), std::move(asks)};
  d.r = {std::move(removedBids), std::move(removedAsks)};
  return d;
}

// "px sz n" per level, for comparing whole sides at once.
std::vector<std::string> side(const std::vector<hl::L2Level>& levels)
{
  std::vector<std::string> out;
  for (const auto& l : levels)
  {
    out.push_back(l.px.text() + " " + l.sz.text() + " " + std::to_string(l.n));
  }
  return out;
}

using Side = std::vector<std::string>;

hl::L2Book standardBook()
{
  return book({level("100", "1", 3), level("99", "2", 4), level("98", "3", 5), level("97", "4", 6)},
              {level("101", "1", 7), level("102", "2", 8), level("103", "3", 9)});
}

TEST(HlWsL2Apply, RemovesLevelsByIndexInThePreviousBook)
{
  hl::L2Book b = standardBook();
  std::string err;
  ASSERT_TRUE(hl::applyL2Diff(b, diff({}, {}, {3, 1}, {0}), err)) << err;
  EXPECT_EQ(side(b.bids()), (Side{"100 1 3", "98 3 5"}));
  EXPECT_EQ(side(b.asks()), (Side{"102 2 8", "103 3 9"}));
  EXPECT_EQ(b.time, 2000);
}

TEST(HlWsL2Apply, OrderOfTheRemovedIndexesDoesNotMatter)
{
  hl::L2Book ascending = standardBook();
  hl::L2Book descending = standardBook();
  std::string err;
  ASSERT_TRUE(hl::applyL2Diff(ascending, diff({}, {}, {0, 2}, {}), err)) << err;
  ASSERT_TRUE(hl::applyL2Diff(descending, diff({}, {}, {2, 0}, {}), err)) << err;
  EXPECT_EQ(side(ascending.bids()), (Side{"99 2 4", "97 4 6"}));
  EXPECT_EQ(side(descending.bids()), side(ascending.bids()));
}

TEST(HlWsL2Apply, ReplacesTheSizeOfALevelWithTheSamePrice)
{
  hl::L2Book b = standardBook();
  std::string err;
  ASSERT_TRUE(hl::applyL2Diff(b, diff({update("99", "7.5")}, {update("103", "0.25")}, {}, {}), err))
      << err;
  // A diff carries no order count: the replaced level's count is unknown.
  EXPECT_EQ(side(b.bids()), (Side{"100 1 3", "99 7.5 0", "98 3 5", "97 4 6"}));
  EXPECT_EQ(side(b.asks()), (Side{"101 1 7", "102 2 8", "103 0.25 0"}));
}

TEST(HlWsL2Apply, PricesAreComparedByValue)
{
  hl::L2Book b = book({level("99.50", "1", 2)}, {level("100.0", "1", 2)});
  std::string err;
  ASSERT_TRUE(hl::applyL2Diff(b, diff({update("99.5", "3")}, {update("100", "4")}, {}, {}), err))
      << err;
  EXPECT_EQ(side(b.bids()), (Side{"99.50 3 0"}));
  EXPECT_EQ(side(b.asks()), (Side{"100.0 4 0"}));
}

TEST(HlWsL2Apply, AddsNewLevelsInPriceOrder)
{
  hl::L2Book b = standardBook();
  std::string err;
  ASSERT_TRUE(hl::applyL2Diff(
      b, diff({update("100.5", "1"), update("98.5", "2")}, {update("102.5", "3")}, {}, {}), err))
      << err;
  EXPECT_EQ(side(b.bids()),
            (Side{"100.5 1 0", "100 1 3", "99 2 4", "98.5 2 0", "98 3 5", "97 4 6"}));
  EXPECT_EQ(side(b.asks()), (Side{"101 1 7", "102 2 8", "102.5 3 0", "103 3 9"}));
}

TEST(HlWsL2Apply, IndexesReferToTheBookBeforeTheAdditions)
{
  hl::L2Book b = standardBook();
  std::string err;
  // Index 1 is 99 in the previous book, although 100.5 is added in front of it.
  ASSERT_TRUE(hl::applyL2Diff(b, diff({update("100.5", "1")}, {}, {1}, {}), err)) << err;
  EXPECT_EQ(side(b.bids()), (Side{"100.5 1 0", "100 1 3", "98 3 5", "97 4 6"}));
}

TEST(HlWsL2Apply, ALevelThatMoves)
{
  hl::L2Book b = standardBook();
  std::string err;
  // The best bid goes, a level is removed and re-added at its own price with
  // a new size, and the best ask moves inward.
  ASSERT_TRUE(
      hl::applyL2Diff(b, diff({update("98", "9")}, {update("100.5", "6")}, {0, 2}, {2}), err))
      << err;
  EXPECT_EQ(side(b.bids()), (Side{"99 2 4", "98 9 0", "97 4 6"}));
  EXPECT_EQ(side(b.asks()), (Side{"100.5 6 0", "101 1 7", "102 2 8"}));
}

TEST(HlWsL2Apply, TimeAndSpreadFollowTheDiff)
{
  hl::L2Book b = standardBook();
  b.spread = hl::Decimal{"1"};
  std::string err;
  hl::WsL2Diff d = diff({}, {}, {}, {});
  ASSERT_TRUE(hl::applyL2Diff(b, d, err)) << err;
  EXPECT_EQ(b.time, 2000);
  EXPECT_EQ(txt(b.spread), "1");

  d.t = 3000;
  d.s = hl::Decimal{"0.5"};
  ASSERT_TRUE(hl::applyL2Diff(b, d, err)) << err;
  EXPECT_EQ(b.time, 3000);
  EXPECT_EQ(txt(b.spread), "0.5");
}

TEST(HlWsL2Apply, EmptySideFillsFromTheDiff)
{
  hl::L2Book b = book({}, {});
  std::string err;
  ASSERT_TRUE(hl::applyL2Diff(
      b, diff({update("99", "1"), update("100", "2")}, {update("101", "3")}, {}, {}), err))
      << err;
  EXPECT_EQ(side(b.bids()), (Side{"100 2 0", "99 1 0"}));
  EXPECT_EQ(side(b.asks()), (Side{"101 3 0"}));
}

TEST(HlWsL2Apply, FailuresLeaveTheBookUnchanged)
{
  const hl::L2Book before = standardBook();
  const auto expectRefused = [&](const hl::WsL2Diff& d, const std::string& error)
  {
    hl::L2Book b = before;
    std::string err;
    EXPECT_FALSE(hl::applyL2Diff(b, d, err));
    EXPECT_EQ(err, error);
    EXPECT_EQ(b.coin, before.coin);
    EXPECT_EQ(b.time, before.time);
    EXPECT_EQ(side(b.bids()), side(before.bids()));
    EXPECT_EQ(side(b.asks()), side(before.asks()));
  };

  hl::WsL2Diff otherCoin = diff({update("99", "1")}, {}, {}, {});
  otherCoin.c = "ETH";
  expectRefused(otherCoin, "diff for ETH on the book of BTC");
  // The bid side has four levels, the ask side three.
  expectRefused(diff({}, {}, {4}, {}), "removed index out of range");
  expectRefused(diff({}, {}, {}, {3}), "removed index out of range");
  expectRefused(diff({}, {}, {-1}, {}), "removed index out of range");
  // A valid removal on one side does not survive a refusal on the other.
  expectRefused(diff({update("99", "5")}, {}, {0}, {1, 1}), "removed index repeated");
  expectRefused(diff({update("abc", "1")}, {}, {}, {}), "invalid price");
}

TEST(HlWsDecode, Notification)
{
  const auto n = load<sub::Notification::Data>("notification_doc.json");
  EXPECT_EQ(n.notification, "Order filled: Bought 0.01 BTC at 44186.0");
}

TEST(HlWsDecode, WebData3AsRecorded)
{
  const auto w = load<sub::WebData3::Data>("webData3.json");
  const hl::WsWebData3UserState& s = w.userState;
  EXPECT_EQ(s.agentAddress, addr(7));
  EXPECT_EQ(s.agentValidUntil, 1797299503101);
  EXPECT_EQ(s.cumLedger.text(), "3183204.4300000002");
  EXPECT_EQ(s.serverTime, 1796440784279);
  EXPECT_FALSE(s.isVault);
  EXPECT_EQ(s.user, kUser);
  EXPECT_EQ(s.abstraction, "unifiedAccount");
  EXPECT_FALSE(s.dexAbstractionEnabled);
  EXPECT_FALSE(s.optOutOfSpotDusting);
  ASSERT_EQ(w.perpDexStates.size(), 3u);
  EXPECT_EQ(w.perpDexStates[0].totalVaultEquity.text(), "0.000011");
  EXPECT_EQ(w.perpDexStates[0].perpsAtOpenInterestCap,
            (std::vector<std::string>{"CANTO", "FTM", "JELLY"}));
  EXPECT_FALSE(w.perpDexStates[0].leadingVaults);
  EXPECT_EQ(w.perpDexStates[1].totalVaultEquity.text(), "0.0");
  EXPECT_FALSE(w.perpDexStates[1].perpsAtOpenInterestCap);
}

TEST(HlWsDecode, WebData3AsDocumented)
{
  const auto w = load<sub::WebData3::Data>("webData3_doc.json");
  const hl::WsWebData3UserState& s = w.userState;
  EXPECT_FALSE(s.agentAddress);
  EXPECT_FALSE(s.agentValidUntil);
  EXPECT_EQ(s.cumLedger.text(), "1250.5");
  EXPECT_EQ(s.optOutOfSpotDusting, true);
  EXPECT_EQ(s.dexAbstractionEnabled, false);
  EXPECT_FALSE(s.abstraction);
  ASSERT_EQ(w.perpDexStates.size(), 1u);
  EXPECT_EQ(w.perpDexStates[0].totalVaultEquity.text(), "412345.67");
  ASSERT_TRUE(w.perpDexStates[0].leadingVaults);
  ASSERT_EQ(w.perpDexStates[0].leadingVaults->size(), 1u);
  EXPECT_EQ((*w.perpDexStates[0].leadingVaults)[0].address, kHlp);
  EXPECT_EQ((*w.perpDexStates[0].leadingVaults)[0].name, "Hyperliquidity Provider (HLP)");
}

TEST(HlWsDecode, TwapStates)
{
  const auto empty = load<sub::TwapStates::Data>("twapStates.json");
  EXPECT_EQ(empty.dex, "");
  EXPECT_EQ(empty.user, kUser);
  EXPECT_TRUE(empty.states.empty());

  const auto t = load<sub::TwapStates::Data>("twapStates_doc.json");
  ASSERT_EQ(t.states.size(), 1u);
  EXPECT_EQ(t.states[0].first, 2203348u);
  const hl::TwapState& s = t.states[0].second;
  EXPECT_EQ(s.coin, "XPL");
  EXPECT_EQ(s.user, kUser);
  EXPECT_EQ(s.side, "B");
  EXPECT_EQ(s.sz.text(), "10000.0");
  EXPECT_EQ(s.executedSz.text(), "10000.0");
  EXPECT_EQ(s.executedNtl.text(), "9024.0177");
  EXPECT_EQ(s.minutes, 30);
  EXPECT_FALSE(s.reduceOnly);
  EXPECT_TRUE(s.randomize);
  EXPECT_EQ(s.timestamp, 1759883233928);
  EXPECT_FALSE(s.trigger);
  EXPECT_FALSE(s.stopPx);
}

TEST(HlWsDecode, ClearinghouseState)
{
  const auto c = load<sub::ClearinghouseState::Data>("clearinghouseState.json");
  EXPECT_EQ(c.dex, "");
  EXPECT_EQ(c.user, kUser);
  const hl::ClearinghouseState& s = c.clearinghouseState;
  EXPECT_EQ(s.marginSummary.accountValue.text(), "25043.961183");
  EXPECT_EQ(s.marginSummary.totalNtlPos.text(), "203622.52937");
  EXPECT_EQ(s.marginSummary.totalRawUsd.text(), "-178578.568187");
  EXPECT_EQ(s.marginSummary.totalMarginUsed.text(), "5090.563234");
  EXPECT_EQ(s.crossMarginSummary.accountValue.text(), "25043.961183");
  EXPECT_EQ(s.crossMaintenanceMarginUsed.text(), "2545.281617");
  EXPECT_EQ(s.withdrawable.text(), "0.0");
  EXPECT_EQ(s.time, 1796440784279);
  ASSERT_EQ(s.assetPositions.size(), 1u);
  EXPECT_EQ(s.assetPositions[0].type, "oneWay");
  const hl::PerpPosition& p = s.assetPositions[0].position;
  EXPECT_EQ(p.coin, "BTC");
  EXPECT_EQ(p.szi.text(), "4.60549");
  EXPECT_EQ(p.leverage.type, "cross");
  EXPECT_EQ(p.leverage.value, 40);
  EXPECT_FALSE(p.leverage.rawUsd);
  EXPECT_EQ(p.entryPx.text(), "44114.8");
  EXPECT_EQ(p.positionValue.text(), "203622.52937");
  EXPECT_EQ(p.unrealizedPnl.text(), "451.904486");
  EXPECT_EQ(p.returnOnEquity.text(), "0.0889704378");
  EXPECT_EQ(txt(p.liquidationPx), "39265.9752582024");
  EXPECT_EQ(p.marginUsed.text(), "5090.563234");
  EXPECT_EQ(p.maxLeverage, 40);
  EXPECT_EQ(p.cumFunding.allTime.text(), "57152.84886");
  EXPECT_EQ(p.cumFunding.sinceOpen.text(), "0.0");
  EXPECT_EQ(p.cumFunding.sinceChange.text(), "0.0");
}

TEST(HlWsDecode, OpenOrdersInTheFrontendShape)
{
  const auto o = load<sub::OpenOrders::Data>("openOrders.json");
  EXPECT_EQ(o.dex, "");
  EXPECT_EQ(o.user, kUser);
  ASSERT_EQ(o.orders.size(), 2u);
  const hl::FrontendOrder& a = o.orders[0];
  EXPECT_EQ(a.coin, "BTC");
  EXPECT_EQ(a.side, "A");
  EXPECT_EQ(a.limitPx.text(), "44250.0");
  EXPECT_EQ(a.sz.text(), "0.2");
  EXPECT_EQ(a.oid, 625731154720u);
  EXPECT_EQ(a.timestamp, 1796440345665);
  EXPECT_EQ(a.triggerCondition, "N/A");
  EXPECT_FALSE(a.isTrigger);
  EXPECT_EQ(a.triggerPx.text(), "0.0");
  EXPECT_TRUE(a.children.empty());
  EXPECT_FALSE(a.isPositionTpsl);
  EXPECT_FALSE(a.reduceOnly);
  EXPECT_EQ(a.orderType, "Limit");
  EXPECT_EQ(a.origSz.text(), "0.2");
  EXPECT_EQ(a.tif, "Gtc");
  EXPECT_FALSE(a.cloid);

  // A position's stop loss, not yet triggered: no time in force.
  const hl::FrontendOrder& b = o.orders[1];
  EXPECT_EQ(b.oid, 625725493587u);
  EXPECT_EQ(b.limitPx.text(), "39242.0");
  EXPECT_EQ(b.sz.text(), "0.0");
  EXPECT_EQ(b.triggerCondition, "Price below 43603");
  EXPECT_TRUE(b.isTrigger);
  EXPECT_EQ(b.triggerPx.text(), "43603.0");
  EXPECT_TRUE(b.isPositionTpsl);
  EXPECT_TRUE(b.reduceOnly);
  EXPECT_EQ(b.orderType, "Stop Market");
  EXPECT_FALSE(b.tif);
}

TEST(HlWsDecode, SpotState)
{
  const auto s = load<sub::SpotState::Data>("spotState.json");
  EXPECT_EQ(s.user, kUser);
  ASSERT_EQ(s.spotState.balances.size(), 2u);
  const hl::SpotBalance& usdc = s.spotState.balances[0];
  EXPECT_EQ(usdc.coin, "USDC");
  EXPECT_EQ(usdc.token, 0);
  EXPECT_EQ(usdc.total.text(), "25043.96118315");
  EXPECT_EQ(usdc.hold.text(), "25043.96118315");
  EXPECT_EQ(usdc.entryNtl.text(), "0.0");
  EXPECT_FALSE(usdc.spotHold);
  EXPECT_EQ(s.spotState.balances[1].coin, "HYPE");
  EXPECT_EQ(s.spotState.balances[1].token, 150);
  EXPECT_EQ(s.spotState.balances[1].entryNtl.text(), "0.0216175");
  ASSERT_TRUE(s.spotState.tokenToAvailableAfterMaintenance);
  ASSERT_EQ(s.spotState.tokenToAvailableAfterMaintenance->size(), 1u);
  EXPECT_EQ((*s.spotState.tokenToAvailableAfterMaintenance)[0].first, 0);
  EXPECT_EQ((*s.spotState.tokenToAvailableAfterMaintenance)[0].second.text(), "22498.67956615");
}

TEST(HlWsDecode, AllDexsClearinghouseState)
{
  const auto a = load<sub::AllDexsClearinghouseState::Data>("allDexsClearinghouseState.json");
  EXPECT_EQ(a.user, kUser);
  ASSERT_EQ(a.clearinghouseStates.size(), 3u);
  EXPECT_EQ(a.clearinghouseStates[0].first, "");
  EXPECT_EQ(a.clearinghouseStates[0].second.marginSummary.accountValue.text(), "25043.961183");
  ASSERT_EQ(a.clearinghouseStates[0].second.assetPositions.size(), 1u);
  EXPECT_EQ(a.clearinghouseStates[0].second.assetPositions[0].position.coin, "BTC");
  EXPECT_EQ(a.clearinghouseStates[0].second.time, 1796440784481);
  EXPECT_EQ(a.clearinghouseStates[1].first, "abcd");
  EXPECT_EQ(a.clearinghouseStates[1].second.marginSummary.accountValue.text(), "0.0");
  EXPECT_TRUE(a.clearinghouseStates[1].second.assetPositions.empty());
  EXPECT_EQ(a.clearinghouseStates[2].first, "cash");
}

TEST(HlWsDecode, ActiveAssetData)
{
  const auto a = load<sub::ActiveAssetData::Data>("activeAssetData.json");
  EXPECT_EQ(a.user, kUser);
  EXPECT_EQ(a.coin, "BTC");
  EXPECT_EQ(a.leverage.type, "cross");
  EXPECT_EQ(a.leverage.value, 40);
  EXPECT_EQ(a.maxTradeSzs.first.text(), "11.44179");
  EXPECT_EQ(a.maxTradeSzs.second.text(), "17.69788");
  EXPECT_EQ(a.availableToTrade.first.text(), "12646.896531");
  EXPECT_EQ(a.availableToTrade.second.text(), "19561.909211");
  EXPECT_EQ(a.markPx.text(), "44213.0");
}

TEST(HlWsDecode, OrderUpdates)
{
  const auto u = load<sub::OrderUpdates::Data>("orderUpdates_doc.json");
  ASSERT_EQ(u.size(), 3u);
  const hl::OpenOrder& o = u[0].order;
  EXPECT_EQ(o.coin, "BTC");
  EXPECT_EQ(o.side, "B");
  EXPECT_EQ(o.limitPx.text(), "44000.0");
  EXPECT_EQ(o.sz.text(), "0.01");
  EXPECT_EQ(o.oid, 625731154721u);
  EXPECT_EQ(o.timestamp, 1796440345665);
  EXPECT_EQ(o.origSz.text(), "0.01");
  EXPECT_EQ(o.cloid, "0x00000000000000000000000000000001");
  EXPECT_FALSE(o.reduceOnly);
  EXPECT_EQ(u[0].status, "open");
  EXPECT_EQ(u[0].statusTimestamp, 1796440345665);

  EXPECT_EQ(u[1].order.coin, "ETH");
  EXPECT_EQ(u[1].order.side, "A");
  EXPECT_EQ(u[1].order.sz.text(), "0.0");
  EXPECT_EQ(u[1].order.origSz.text(), "1.5");
  EXPECT_EQ(u[1].order.reduceOnly, true);
  EXPECT_FALSE(u[1].order.cloid);
  EXPECT_EQ(u[1].status, "filled");
  EXPECT_EQ(u[1].statusTimestamp, 1796440346000);

  EXPECT_EQ(u[2].order.coin, "@107");
  EXPECT_EQ(u[2].status, "reduceOnlyCanceled");
}

TEST(HlWsDecode, UserFillsSnapshot)
{
  const auto f = load<sub::UserFills::Data>("userFills.json");
  EXPECT_EQ(f.isSnapshot, true);
  EXPECT_EQ(f.user, kUser);
  ASSERT_EQ(f.fills.size(), 3u);
  const hl::UserFill& x = f.fills[0];
  EXPECT_EQ(x.coin, "BTC");
  EXPECT_EQ(x.px.text(), "44098.0");
  EXPECT_EQ(x.sz.text(), "0.11116");
  EXPECT_EQ(x.side, "B");
  EXPECT_EQ(x.time, 1796439695324);
  EXPECT_EQ(x.startPosition.text(), "3.05054");
  EXPECT_EQ(x.dir, "Open Long");
  EXPECT_EQ(x.closedPnl.text(), "0.0");
  EXPECT_EQ(x.hash, hash('2'));
  EXPECT_EQ(x.oid, 625720352986u);
  EXPECT_TRUE(x.crossed);
  EXPECT_EQ(x.fee.text(), "1.715676");
  EXPECT_EQ(x.tid, 1102881305701876u);
  EXPECT_EQ(x.feeToken, "USDC");
  EXPECT_FALSE(x.twapId);
  EXPECT_FALSE(x.builderFee);
  EXPECT_FALSE(x.cloid);
  EXPECT_FALSE(x.liquidation);
  EXPECT_EQ(f.fills[2].tid, 622107234606176u);

  const auto streamed =
      hl::parse<sub::UserFills::Data>(R"({"user":")" + kUser + R"(","fills":[]})");
  ASSERT_TRUE(streamed.ok()) << streamed.error;
  EXPECT_FALSE(streamed.value.isSnapshot);
}

TEST(HlWsDecode, UserFundings)
{
  const auto f = load<sub::UserFundings::Data>("userFundings.json");
  EXPECT_EQ(f.isSnapshot, true);
  EXPECT_EQ(f.user, kUser);
  ASSERT_EQ(f.fundings.size(), 3u);
  const hl::WsUserFunding& a = f.fundings[0];
  EXPECT_EQ(a.time, 1789516800000);
  EXPECT_EQ(a.coin, "BTC");
  EXPECT_EQ(a.usdc.text(), "-37.041346");
  EXPECT_EQ(a.szi.text(), "3.64056");
  EXPECT_EQ(a.fundingRate.text(), "0.0000122656");
  EXPECT_EQ(a.nSamples, 11);
  EXPECT_EQ(f.fundings[1].time, 1796090400017);
  EXPECT_EQ(f.fundings[1].usdc.text(), "-4.360227");
  EXPECT_FALSE(f.fundings[1].nSamples);
}

TEST(HlWsDecode, UserNonFundingLedgerUpdatesEveryRecordedKind)
{
  const auto l = load<sub::UserNonFundingLedgerUpdates::Data>("userNonFundingLedgerUpdates.json");
  EXPECT_EQ(l.isSnapshot, true);
  EXPECT_EQ(l.user, kUser);
  ASSERT_EQ(l.nonFundingLedgerUpdates.size(), 5u);
  for (const auto& u : l.nonFundingLedgerUpdates)
  {
    EXPECT_TRUE(u.delta.raw.text.empty()) << u.delta.type;
  }

  const hl::LedgerUpdate& send = l.nonFundingLedgerUpdates[0];
  EXPECT_EQ(send.time, 1776100911233);
  EXPECT_EQ(send.hash, hash('3'));
  EXPECT_EQ(send.delta.type, "send");
  ASSERT_TRUE(send.delta.send);
  EXPECT_EQ(send.delta.send->user, addr(8));
  EXPECT_EQ(send.delta.send->destination, kUser);
  EXPECT_EQ(send.delta.send->sourceDex, "spot");
  EXPECT_EQ(send.delta.send->destinationDex, "spot");
  EXPECT_EQ(send.delta.send->token, "USDC");
  EXPECT_EQ(send.delta.send->amount.text(), "69230.613989");
  EXPECT_EQ(send.delta.send->usdcValue.text(), "69230.613989");
  EXPECT_EQ(send.delta.send->fee.text(), "0.0");
  EXPECT_EQ(send.delta.send->nativeTokenFee.text(), "0.0");
  EXPECT_EQ(send.delta.send->nonce, 1776100905058);
  EXPECT_EQ(send.delta.send->feeToken, "");

  const hl::LedgerUpdate& deposit = l.nonFundingLedgerUpdates[1];
  EXPECT_EQ(deposit.delta.type, "deposit");
  ASSERT_TRUE(deposit.delta.deposit);
  EXPECT_EQ(deposit.delta.deposit->usdc.text(), "88352.32");

  const hl::LedgerUpdate& withdraw = l.nonFundingLedgerUpdates[2];
  EXPECT_EQ(withdraw.delta.type, "withdraw");
  ASSERT_TRUE(withdraw.delta.withdraw);
  EXPECT_EQ(withdraw.delta.withdraw->usdc.text(), "1251.658777");
  EXPECT_EQ(withdraw.delta.withdraw->nonce, 1776851354260000);
  EXPECT_EQ(withdraw.delta.withdraw->fee.text(), "1.0");

  const hl::LedgerUpdate& vaultDeposit = l.nonFundingLedgerUpdates[3];
  EXPECT_EQ(vaultDeposit.delta.type, "vaultDeposit");
  ASSERT_TRUE(vaultDeposit.delta.vaultDelta);
  EXPECT_EQ(vaultDeposit.delta.vaultDelta->vault, kHlp);
  EXPECT_EQ(vaultDeposit.delta.vaultDelta->usdc.text(), "81565.077031");

  const hl::LedgerUpdate& vaultWithdraw = l.nonFundingLedgerUpdates[4];
  EXPECT_EQ(vaultWithdraw.delta.type, "vaultWithdraw");
  ASSERT_TRUE(vaultWithdraw.delta.vaultWithdraw);
  EXPECT_EQ(vaultWithdraw.delta.vaultWithdraw->vault, kHlp);
  EXPECT_EQ(vaultWithdraw.delta.vaultWithdraw->user, kUser);
  EXPECT_EQ(vaultWithdraw.delta.vaultWithdraw->requestedUsd.text(), "81528.202916");
  EXPECT_EQ(vaultWithdraw.delta.vaultWithdraw->basis.text(), "81565.077031");
  EXPECT_EQ(vaultWithdraw.delta.vaultWithdraw->netWithdrawnUsd.text(), "81528.202916");
}

TEST(HlWsDecode, UserTwapSliceFills)
{
  const auto s = load<sub::UserTwapSliceFills::Data>("userTwapSliceFills.json");
  EXPECT_EQ(s.isSnapshot, true);
  EXPECT_EQ(s.user, kUser);
  ASSERT_EQ(s.twapSliceFills.size(), 3u);
  const hl::TwapSliceFill& f = s.twapSliceFills[0];
  EXPECT_EQ(f.twapId, 2203348u);
  EXPECT_EQ(f.fill.coin, "BTC");
  EXPECT_EQ(f.fill.px.text(), "77722.0");
  EXPECT_EQ(f.fill.sz.text(), "0.00025");
  EXPECT_EQ(f.fill.time, 1789042652014);
  EXPECT_EQ(f.fill.hash, kZeroHash);
  EXPECT_EQ(f.fill.oid, 541191825165u);
  EXPECT_EQ(f.fill.fee.text(), "0.008743");
  EXPECT_EQ(f.fill.tid, 694260668855648u);
  EXPECT_FALSE(f.fill.twapId);
}

TEST(HlWsDecode, UserTwapHistoryEveryStatus)
{
  const auto h = load<sub::UserTwapHistory::Data>("userTwapHistory.json");
  EXPECT_EQ(h.isSnapshot, true);
  EXPECT_EQ(h.user, kUser);
  ASSERT_EQ(h.history.size(), 5u);

  const hl::TwapHistoryEntry& first = h.history[0];
  EXPECT_EQ(first.time, 1759885035);
  EXPECT_EQ(first.state.coin, "XPL");
  EXPECT_EQ(first.state.user, kUser);
  EXPECT_EQ(first.state.sz.text(), "10000.0");
  EXPECT_EQ(first.state.executedNtl.text(), "9024.0177");
  EXPECT_EQ(first.state.minutes, 30);
  EXPECT_EQ(first.status.status, "finished");
  EXPECT_FALSE(first.status.description);
  EXPECT_FALSE(first.twapId);

  EXPECT_EQ(h.history[1].status.status, "error");
  EXPECT_EQ(h.history[1].status.description, "Insufficient margin to place order.");
  EXPECT_EQ(h.history[1].state.coin, "ZEC");

  EXPECT_EQ(h.history[2].status.status, "activated");
  EXPECT_EQ(h.history[2].twapId, 1649499u);
  EXPECT_TRUE(h.history[2].state.reduceOnly);
  EXPECT_EQ(h.history[3].status.status, "finished");
  EXPECT_EQ(h.history[3].twapId, 1649506u);
  EXPECT_EQ(h.history[4].status.status, "terminated");
  EXPECT_EQ(h.history[4].twapId, 1967569u);
  EXPECT_FALSE(h.history[4].state.randomize);
}

TEST(HlWsUserEvent, Fills)
{
  const auto e = load<sub::UserEvents::Data>("userEvents_fills_doc.json");
  EXPECT_EQ(e.kind, "fills");
  EXPECT_TRUE(e.raw.text.empty());
  EXPECT_FALSE(e.funding);
  EXPECT_FALSE(e.liquidation);
  EXPECT_FALSE(e.nonUserCancel);
  ASSERT_TRUE(e.fills);
  ASSERT_EQ(e.fills->size(), 2u);
  const hl::UserFill& f = (*e.fills)[0];
  EXPECT_EQ(f.coin, "BTC");
  EXPECT_EQ(f.px.text(), "44098.0");
  EXPECT_EQ(f.oid, 625720352986u);
  EXPECT_EQ(f.tid, 1102881305701876u);
  EXPECT_FALSE(f.liquidation);
  const hl::UserFill& liquidated = (*e.fills)[1];
  ASSERT_TRUE(liquidated.liquidation);
  EXPECT_EQ(liquidated.liquidation->liquidatedUser, addr(0x20));
  EXPECT_EQ(liquidated.liquidation->markPx.text(), "44100.0");
  EXPECT_EQ(liquidated.liquidation->method, "market");
}

TEST(HlWsUserEvent, Funding)
{
  const auto e = load<sub::UserEvents::Data>("userEvents_funding_doc.json");
  EXPECT_EQ(e.kind, "funding");
  EXPECT_FALSE(e.fills);
  ASSERT_TRUE(e.funding);
  EXPECT_EQ(e.funding->time, 1796443200000);
  EXPECT_EQ(e.funding->coin, "BTC");
  EXPECT_EQ(e.funding->usdc.text(), "-2.4389");
  EXPECT_EQ(e.funding->szi.text(), "4.60549");
  EXPECT_EQ(e.funding->fundingRate.text(), "0.0000125");
  EXPECT_FALSE(e.funding->nSamples);
}

TEST(HlWsUserEvent, Liquidation)
{
  const auto e = load<sub::UserEvents::Data>("userEvents_liquidation_doc.json");
  EXPECT_EQ(e.kind, "liquidation");
  ASSERT_TRUE(e.liquidation);
  EXPECT_EQ(e.liquidation->lid, 1234567u);
  EXPECT_EQ(e.liquidation->liquidator, addr(0x21));
  EXPECT_EQ(e.liquidation->liquidated_user, kUser);
  EXPECT_EQ(e.liquidation->liquidated_ntl_pos.text(), "203622.52937");
  EXPECT_EQ(e.liquidation->liquidated_account_value.text(), "4800.25");
}

TEST(HlWsUserEvent, NonUserCancel)
{
  const auto e = load<sub::UserEvents::Data>("userEvents_nonUserCancel_doc.json");
  EXPECT_EQ(e.kind, "nonUserCancel");
  ASSERT_TRUE(e.nonUserCancel);
  ASSERT_EQ(e.nonUserCancel->size(), 2u);
  EXPECT_EQ((*e.nonUserCancel)[0].coin, "BTC");
  EXPECT_EQ((*e.nonUserCancel)[0].oid, 625731154720u);
  EXPECT_EQ((*e.nonUserCancel)[1].coin, "ETH");
  EXPECT_EQ((*e.nonUserCancel)[1].oid, 625731154724u);
}

TEST(HlWsUserEvent, TwapVariantsTheSdkNames)
{
  const auto history = load<sub::UserEvents::Data>("userEvents_twapHistory_doc.json");
  EXPECT_EQ(history.kind, "twapHistory");
  ASSERT_TRUE(history.twapHistory);
  ASSERT_EQ(history.twapHistory->size(), 1u);
  EXPECT_EQ((*history.twapHistory)[0].state.coin, "XPL");
  EXPECT_EQ((*history.twapHistory)[0].status.status, "finished");

  const auto slices = load<sub::UserEvents::Data>("userEvents_twapSliceFills_doc.json");
  EXPECT_EQ(slices.kind, "twapSliceFills");
  ASSERT_TRUE(slices.twapSliceFills);
  ASSERT_EQ(slices.twapSliceFills->size(), 1u);
  EXPECT_EQ((*slices.twapSliceFills)[0].twapId, 2203348u);
  EXPECT_EQ((*slices.twapSliceFills)[0].fill.px.text(), "77722.0");
}

TEST(HlWsUserEvent, UnknownKindAndMalformed)
{
  const auto unknown = hl::parse<hl::WsUserEvent>(R"({"borrow":{"token":0}})");
  ASSERT_TRUE(unknown.ok()) << unknown.error;
  EXPECT_EQ(unknown.value.kind, "borrow");
  EXPECT_EQ(unknown.value.raw.text, R"({"borrow":{"token":0}})");
  EXPECT_FALSE(unknown.value.fills);
  EXPECT_FALSE(unknown.value.funding);

  EXPECT_EQ(hl::parse<hl::WsUserEvent>(R"({"fills":[],"funding":{}})").error,
            "expected one key, got 2");
  EXPECT_EQ(hl::parse<hl::WsUserEvent>(R"({"funding":{"time":1,"coin":"BTC"}})").error,
            "funding.usdc: missing");
  EXPECT_EQ(hl::parse<hl::WsUserEvent>(R"({"nonUserCancel":[{"coin":"BTC"}]})").error,
            "nonUserCancel[0].oid: missing");
  EXPECT_EQ(hl::parse<hl::WsUserEvent>("null").error, "expected object, got null");
}

struct SocketState
{
  std::mutex mutex;
  std::vector<std::string> sent;
  MoveOnlyFunction<void()> onOpen;
  MoveOnlyFunction<void(std::string_view)> onMessage;
  MoveOnlyFunction<void(int, std::string_view)> onClose;

  std::vector<std::string> frames()
  {
    std::lock_guard<std::mutex> lock(mutex);
    return sent;
  }
};

class FakeSocket : public IWebSocketClient
{
 public:
  explicit FakeSocket(std::shared_ptr<SocketState> state) : _state(std::move(state)) {}

  void onOpen(MoveOnlyFunction<void()> cb) override { _state->onOpen = std::move(cb); }
  void onMessage(MoveOnlyFunction<void(std::string_view)> cb) override
  {
    _state->onMessage = std::move(cb);
  }
  void onClose(MoveOnlyFunction<void(int, std::string_view)> cb) override
  {
    _state->onClose = std::move(cb);
  }
  bool send(const std::string& data) override
  {
    std::lock_guard<std::mutex> lock(_state->mutex);
    _state->sent.push_back(data);
    return true;
  }

 private:
  std::shared_ptr<SocketState> _state;
};

struct QuietLogger : ILogger
{
  void info(std::string_view) override {}
  void warn(std::string_view) override {}
  void error(std::string_view) override {}
};

template <typename D>
struct Inbox
{
  std::vector<D> data;
  std::vector<std::string> errors;

  std::function<void(const D&)> onData()
  {
    return [this](const D& d)
    {
      data.push_back(d);
    };
  }

  hl::WsClient::ErrorHandler onError()
  {
    return [this](std::string_view error, std::string_view)
    {
      errors.emplace_back(error);
    };
  }
};

std::string message(std::string_view channel, std::string_view data)
{
  return std::string{R"({"channel":")"} + std::string{channel} + R"(","data":)" +
         std::string{data} + "}";
}

std::string subscribeFrame(const std::string& subscription)
{
  return R"({"method":"subscribe","subscription":)" + subscription + "}";
}

class HlWsSubscriptionsEndToEnd : public ::testing::Test
{
 protected:
  hl::WsClient& client()
  {
    if (!_client)
    {
      _client = std::make_unique<hl::WsClient>(std::make_unique<FakeSocket>(_socket),
                                               std::make_shared<QuietLogger>());
    }
    return *_client;
  }

  void open()
  {
    client().start();
    ASSERT_TRUE(_socket->onOpen);
    _socket->onOpen();
  }

  void feed(const std::string& frame)
  {
    ASSERT_TRUE(_socket->onMessage);
    _socket->onMessage(frame);
  }

  std::shared_ptr<SocketState> _socket{std::make_shared<SocketState>()};
  std::unique_ptr<hl::WsClient> _client;
};

TEST_F(HlWsSubscriptionsEndToEnd, TwoCoinsOnTheTradesChannel)
{
  Inbox<sub::Trades::Data> btc;
  Inbox<sub::Trades::Data> eth;
  EXPECT_NE(client().subscribe(sub::Trades{"BTC"}, btc.onData(), btc.onError()), 0u);
  EXPECT_NE(client().subscribe(sub::Trades{"ETH"}, eth.onData(), eth.onError()), 0u);
  open();

  const auto sent = _socket->frames();
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[0], subscribeFrame(R"({"type":"trades","coin":"BTC"})"));
  EXPECT_EQ(sent[1], subscribeFrame(R"({"type":"trades","coin":"ETH"})"));

  feed(
      R"({"channel":"subscriptionResponse","data":{"method":"subscribe","subscription":{"type":"trades","coin":"BTC"}}})");
  feed(message("trades", fixture("trades.json")));
  feed(message("trades",
               R"([{"coin":"ETH","side":"A","px":"1387.1","sz":"2.5","time":1796440770596,)"
               R"("hash":"0x1111111111111111111111111111111111111111111111111111111111111111",)"
               R"("tid":916451159113499,"users":[")" +
                   addr(2) + R"(",")" + addr(3) + R"("]}])"));

  ASSERT_EQ(btc.data.size(), 1u);
  ASSERT_EQ(btc.data[0].size(), 3u);
  EXPECT_EQ(btc.data[0][0].px.text(), "44208.0");
  EXPECT_EQ(btc.data[0][0].tid, 170782106865137u);
  ASSERT_EQ(eth.data.size(), 1u);
  ASSERT_EQ(eth.data[0].size(), 1u);
  EXPECT_EQ(eth.data[0][0].coin, "ETH");
  EXPECT_EQ(eth.data[0][0].px.text(), "1387.1");
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(eth.errors.empty());
}

TEST_F(HlWsSubscriptionsEndToEnd, PerpAndSpotActiveAssetCtxArriveOnTheirOwnChannels)
{
  Inbox<sub::ActiveAssetCtx::Data> perp;
  Inbox<sub::ActiveSpotAssetCtx::Data> spot;
  EXPECT_NE(client().subscribe(sub::ActiveAssetCtx{"BTC"}, perp.onData(), perp.onError()), 0u);
  EXPECT_NE(client().subscribe(sub::ActiveSpotAssetCtx{"@107"}, spot.onData(), spot.onError()), 0u);
  open();

  const auto sent = _socket->frames();
  ASSERT_EQ(sent.size(), 2u);
  EXPECT_EQ(sent[0], subscribeFrame(R"({"type":"activeAssetCtx","coin":"BTC"})"));
  EXPECT_EQ(sent[1], subscribeFrame(R"({"type":"activeAssetCtx","coin":"@107"})"));

  feed(message("activeSpotAssetCtx", fixture("activeSpotAssetCtx.json")));
  feed(message("activeAssetCtx", fixture("activeAssetCtx.json")));

  ASSERT_EQ(perp.data.size(), 1u);
  EXPECT_EQ(perp.data[0].coin, "BTC");
  EXPECT_EQ(perp.data[0].ctx.funding.text(), "0.0000125");
  ASSERT_EQ(spot.data.size(), 1u);
  EXPECT_EQ(spot.data[0].coin, "@107");
  EXPECT_EQ(txt(spot.data[0].ctx.circulatingSupply), "300749189.2737354636");
  EXPECT_TRUE(perp.errors.empty());
  EXPECT_TRUE(spot.errors.empty());
}

TEST_F(HlWsSubscriptionsEndToEnd, CompressedFeedIsInflatedBeforeDecoding)
{
  Inbox<sub::FastAssetCtxs::Data> ctxs;
  EXPECT_NE(client().subscribe(sub::FastAssetCtxs{}, ctxs.onData(), ctxs.onError()), 0u);
  open();
  ASSERT_EQ(_socket->frames().size(), 1u);
  EXPECT_EQ(_socket->frames()[0], subscribeFrame(R"({"type":"fastAssetCtxs"})"));

  feed(message("fastAssetCtxs", "\"" + std::string{kFastAssetCtxsPayload} + "\""));

  ASSERT_EQ(ctxs.data.size(), 1u);
  ASSERT_EQ(ctxs.data[0].size(), 3u);
  EXPECT_EQ(txt(ctxs.data[0].at("#14880").markPx), "0.1799");
  EXPECT_EQ(txt(ctxs.data[0].at("@1107").midPx), "<null>");
  EXPECT_TRUE(ctxs.errors.empty());
}

TEST_F(HlWsSubscriptionsEndToEnd, L2RoutesEveryFormByCoin)
{
  Inbox<sub::L2::Data> btc;
  Inbox<sub::L2::Data> eth;
  EXPECT_NE(client().subscribe(sub::L2{"BTC"}, btc.onData(), btc.onError()), 0u);
  EXPECT_NE(client().subscribe(sub::L2{"ETH", 5, 2}, eth.onData(), eth.onError()), 0u);
  open();

  feed(message("l2", fixture("l2.json")));
  feed(message("l2", fixture("l2_diff.json")));
  feed(message("l2", fixture("l2_compressed.json")));

  ASSERT_EQ(btc.data.size(), 2u);
  EXPECT_EQ(btc.data[0].kind, "s");
  EXPECT_EQ(btc.data[1].kind, "c");
  ASSERT_EQ(eth.data.size(), 1u);
  EXPECT_EQ(eth.data[0].kind, "u");
  EXPECT_TRUE(btc.errors.empty());
  EXPECT_TRUE(eth.errors.empty());
}

TEST_F(HlWsSubscriptionsEndToEnd, UserEventsArriveOnChannelUser)
{
  Inbox<sub::UserEvents::Data> events;
  EXPECT_NE(client().subscribe(sub::UserEvents{kUser}, events.onData(), events.onError()), 0u);
  open();
  EXPECT_EQ(_socket->frames()[0],
            subscribeFrame(R"({"type":"userEvents","user":")" + kUser + R"("})"));

  feed(message("userEvents", fixture("userEvents_funding_doc.json")));
  feed(message("user", fixture("userEvents_funding_doc.json")));

  ASSERT_EQ(events.data.size(), 1u);
  EXPECT_EQ(events.data[0].kind, "funding");
}

}  // namespace
