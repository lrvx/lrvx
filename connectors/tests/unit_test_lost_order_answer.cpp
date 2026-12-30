/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2026 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * An order whose answer was lost may be working at the venue. The Bybit and
 * Bitget executors keep it open and ask the venue about it by its client order
 * id. Covered here, on every way to place an order: which answers leave the
 * outcome open, what is asked and when, what each answer to the question does,
 * and what ends the questions.
 */

#include "fake_venue.h"

#include <lrvx/util/crypto.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::test;

namespace
{

constexpr const char* kNoSuchOrder = "the venue has no such order";

// Splits the questions about an order into rounds, one per question.
template <typename Route>
std::vector<std::vector<Request>> roundsOf(const std::vector<Request>& lookups)
{
  std::vector<std::vector<Request>> out;
  for (const Request& r : lookups)
  {
    if (out.empty() || r.path == Route::lookupPaths().front())
    {
      out.emplace_back();
    }
    out.back().push_back(r);
  }
  return out;
}

std::string hex(const std::array<uint8_t, 32>& bytes)
{
  std::string out;
  char buf[3];
  for (const uint8_t b : bytes)
  {
    std::snprintf(buf, sizeof(buf), "%02x", b);
    out += buf;
  }
  return out;
}

std::array<uint8_t, 32> sign(const std::string& text)
{
  const std::string key = "secret";
  return crypto::hmacSha256(reinterpret_cast<const uint8_t*>(key.data()), key.size(),
                            reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

// Order 5 was sent, no answer came and it was reported as rejected. It is sent
// again here, and the venue answers the first request before the second one.
template <typename Route>
void expectEachAnswerToCountForItsOwnOrder(Rig<Route>& r, const Reply& first, bool takesSecond)
{
  ASSERT_EQ(r.tracker.getStatus(5), OrderEventStatus::REJECTED);
  const std::size_t published = r.eventsOf(5).size();
  const TimePoint rejected = now();
  ASSERT_TRUE(eventually(
      [&]
      {
        return now() > rejected;
      }));
  r.submit(5);
  ASSERT_EQ(r.venue.heldCount(), 2u);

  ASSERT_TRUE(r.venue.answerHeld(first));
  EXPECT_TRUE(r.tracker.isActive(5));
  EXPECT_EQ(r.exchangeId(5), "");
  EXPECT_FALSE(r.tracker.findLocalIdByExchangeOrderId("V-first").has_value());
  EXPECT_EQ(r.eventsOf(5).size(), published);

  ASSERT_TRUE(
      r.venue.answerHeld(answer(takesSecond ? Route::accepted("V-second") : Route::refused())));
  if (takesSecond)
  {
    EXPECT_TRUE(r.tracker.isActive(5));
    EXPECT_EQ(r.exchangeId(5), "V-second");
    EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId("V-second"), std::make_optional<OrderId>(5));
    EXPECT_EQ(r.eventsOf(5).size(), published);
  }
  else
  {
    EXPECT_EQ(r.tracker.getStatus(5), OrderEventStatus::REJECTED);
    const auto events = r.eventsOf(5);
    ASSERT_EQ(events.size(), published + 1);
    EXPECT_EQ(events.back().status, OrderEventStatus::REJECTED);
    EXPECT_NE(events.back().rejectReason.find(Route::kRefusalText), std::string::npos)
        << events.back().rejectReason;
  }
}

// What the venue can say about the first order when it is over already.
template <typename Route>
std::vector<Reply> lateAnswers()
{
  return {answer(Route::accepted("V-first")), answer(Route::refused()),
          error("HTTP 400: " + Route::refused())};
}

}  // namespace

template <typename Route>
class LostOrderAnswer : public ::testing::Test
{
};

using Routes = ::testing::Types<BybitRoute, BitgetRoute, BitgetPlanRoute, BitgetLeverageRoute,
                                BitgetTpslRoute>;
TYPED_TEST_SUITE(LostOrderAnswer, Routes);

// ----- Which answers leave the outcome open -----

TYPED_TEST(LostOrderAnswer, AnAnswerThatDoesNotSettleTheOrderLeavesItOpen)
{
  const std::string ok = TypeParam::accepted("EX-1");
  const std::string refused = TypeParam::refused();
  std::vector<Reply> replies = {
      later(error("Operation timed out after 10001 milliseconds")),
      later(error("Server returned nothing (no headers, no data)")),
      later(error("Recv failure: Connection reset by peer")),
      later(error("HTTP 408: Request Timeout")),
      later(error("HTTP 500: Internal Server Error")),
      later(error("HTTP 502: <html>Bad Gateway</html>")),
      later(error("HTTP 503: ")),
      later(error("HTTP 504: Gateway Timeout")),
      // The body does not count when the status says the venue failed.
      later(error("HTTP 408: " + refused)),
      later(error("HTTP 500: " + refused)),
      // The words are not at the start: the request may have left.
      later(error("proxy: request not sent: maybe")),
      later(answer("")),
      later(answer("<html>maintenance</html>")),
      later(answer("null")),
      later(answer("[]")),
      later(answer("{}")),
      later(answer(R"({"msg":"success","retMsg":"OK","data":{"orderId":"EX-1"}})")),
      later(answer(ok.substr(0, ok.size() / 2))),
      later(answer(refused.substr(0, refused.size() - 2))),
      answer("<html>maintenance</html>"),
      answer("{}"),
  };
  for (const std::string& code : TypeParam::unknownCodes())
  {
    replies.push_back(answer(TypeParam::code(code, "outcome not known")));
    replies.push_back(later(answer(TypeParam::code(code, "outcome not known"))));
    replies.push_back(later(error("HTTP 400: " + TypeParam::code(code, "outcome not known"))));
  }

  Rig<TypeParam> r;
  OrderId id = 0;
  for (const Reply& reply : replies)
  {
    SCOPED_TRACE((reply.isError ? "error " : "answer ") + reply.text);
    r.answerSubmit(++id, reply);
    r.submit(id);

    EXPECT_TRUE(r.askedTimes(id, 2)) << "the venue was not asked about the order";
    EXPECT_TRUE(r.tracker.isActive(id));
    EXPECT_TRUE(r.eventsOf(id).empty()) << r.eventsOf(id).front().rejectReason;

    r.answerLookup(
        id, answer(TypeParam::found({"V-" + std::to_string(id), std::to_string(id), unixMsNow()})));
    EXPECT_TRUE(r.gotExchangeId(id, "V-" + std::to_string(id)));
    EXPECT_TRUE(r.tracker.isActive(id));
    EXPECT_TRUE(r.eventsOf(id).empty());
  }
}

// ----- What is asked -----

TYPED_TEST(LostOrderAnswer, TheVenueIsAskedByTheClientIdAtEachPlaceInTurn)
{
  Rig<TypeParam> r;
  // Never final, so the questions go on.
  r.ex->setLostOrderTiming(quickTiming(std::chrono::minutes(10)));
  r.answerLookup(7, later(TypeParam::absents().front()));

  r.lose(7);
  ASSERT_TRUE(r.askedTimes(7, 3));

  const auto paths = TypeParam::lookupPaths();
  const auto rounds = roundsOf<TypeParam>(r.lookups(7));
  for (std::size_t i = 0; i + 1 < rounds.size(); ++i)
  {
    ASSERT_EQ(rounds[i].size(), paths.size());
    for (std::size_t p = 0; p < paths.size(); ++p)
    {
      EXPECT_EQ(rounds[i][p].path, paths[p]);
      expectQuery(rounds[i][p], TypeParam::lookupQuery(7));
    }
  }
}

TEST(LostOrderAnswerSignature, BybitSignsTheQuery)
{
  Rig<BybitRoute> r;
  r.lose(7);
  ASSERT_TRUE(r.askedTimes(7, 1));

  const Request asked = r.lookups(7).front();
  const auto header = [&](const char* name)
  {
    const auto it = asked.headers.find(name);
    return it == asked.headers.end() ? std::string("(none)") : it->second;
  };
  EXPECT_EQ(header("X-BAPI-API-KEY"), "key");
  EXPECT_EQ(header("X-BAPI-SIGN"), hex(sign(header("X-BAPI-TIMESTAMP") + "key" +
                                            header("X-BAPI-RECV-WINDOW") + asked.rawQuery)));
}

TEST(LostOrderAnswerSignature, BitgetSignsTheMethodThePathAndTheQuery)
{
  Rig<BitgetRoute> r;
  r.lose(7);
  ASSERT_TRUE(r.askedTimes(7, 1));

  const Request asked = r.lookups(7).front();
  const auto header = [&](const char* name)
  {
    const auto it = asked.headers.find(name);
    return it == asked.headers.end() ? std::string("(none)") : it->second;
  };
  const auto expected =
      sign(header("ACCESS-TIMESTAMP") + "GET" + asked.path + "?" + asked.rawQuery);
  EXPECT_EQ(header("ACCESS-KEY"), "key");
  EXPECT_EQ(header("ACCESS-PASSPHRASE"), "phrase");
  EXPECT_EQ(header("ACCESS-SIGN"), crypto::base64(expected.data(), expected.size()));
}

// ----- The venue has the order -----

TYPED_TEST(LostOrderAnswer, AFoundOrderGetsItsVenueIdAndIsNotAskedAboutAgain)
{
  Rig<TypeParam> r;
  r.answerLookup(7, later(answer(TypeParam::found({"V-7", "7", unixMsNow()}))));

  r.lose(7);

  ASSERT_TRUE(r.gotExchangeId(7, "V-7"));
  const std::size_t asked = r.lookups(7).size();
  r.passRounds();
  EXPECT_EQ(r.lookups(7).size(), asked);
  EXPECT_EQ(asked, 1u) << "it was at the first place asked";
  EXPECT_TRUE(r.eventsOf(7).empty());
  EXPECT_TRUE(r.tracker.isActive(7));
  EXPECT_EQ(r.tracker.get(7)->clientOrderId, "7");
  EXPECT_EQ(r.tracker.findLocalIdByExchangeOrderId("V-7"), std::make_optional<OrderId>(7));

  r.ex->cancelOrder(7);
  const auto cancels = r.cancels();
  ASSERT_EQ(cancels.size(), 1u);
  EXPECT_NE(cancels[0].body.find("\"V-7\""), std::string::npos) << cancels[0].body;
}

TYPED_TEST(LostOrderAnswer, AnOrderOnlyInTheHistoryIsFoundThere)
{
  if (TypeParam::lookupPaths().size() == 1)
  {
    GTEST_SKIP() << "one place to ask";
  }
  Rig<TypeParam> r;
  r.answerLookup(7,
                 [](const Request& request)
                 {
                   return later(request.path == TypeParam::lookupPaths().back()
                                    ? answer(TypeParam::found({"V-7", "7", unixMsNow()}))
                                    : TypeParam::absents().back());
                 });

  r.lose(7);

  EXPECT_TRUE(r.gotExchangeId(7, "V-7"));
  EXPECT_TRUE(r.tracker.isActive(7));
  EXPECT_TRUE(r.eventsOf(7).empty());
}

// ----- The venue has no such order -----

TYPED_TEST(LostOrderAnswer, NoSuchOrderIsARejectionWithWhatHappenedToTheAnswer)
{
  Rig<TypeParam> r;
  OrderId id = 0;
  for (const Reply& absent : TypeParam::absents())
  {
    for (const bool inside : {true, false})
    {
      SCOPED_TRACE(absent.text + (inside ? " inside get()" : " later"));
      r.answerLookup(++id, inside ? absent : later(absent));

      r.lose(id, "HTTP 502: Bad Gateway");

      ASSERT_TRUE(r.gotEvent(id));
      const std::size_t asked = r.lookups(id).size();
      r.passRounds();
      const auto events = r.eventsOf(id);
      expectOnly(events, OrderEventStatus::REJECTED, id, "Bad Gateway");
      EXPECT_TRUE(events[0].rejectReason.starts_with(kNoSuchOrder)) << events[0].rejectReason;
      EXPECT_EQ(r.tracker.getStatus(id), OrderEventStatus::REJECTED);
      EXPECT_EQ(r.lookups(id).size(), asked) << "a settled order is asked about";
      EXPECT_EQ(asked, TypeParam::lookupPaths().size()) << "every place was asked, once";
    }
  }
}

TYPED_TEST(LostOrderAnswer, NoSuchOrderIsNotFinalWhileTheVenueMayStillAcceptIt)
{
  Rig<TypeParam> r;
  const milliseconds window(150);
  r.ex->setLostOrderTiming(quickTiming(window));
  std::atomic<std::size_t> askedAtEvent{0};
  r.events.setHook(
      [&](const OrderEvent&)
      {
        askedAtEvent = r.lookups(7).size();
      });
  r.answerLookup(7, later(TypeParam::absents().front()));

  const auto before = Clock::now();
  r.lose(7);
  ASSERT_TRUE(r.gotEvent(7));

  expectOnly(r.eventsOf(7), OrderEventStatus::REJECTED, 7, "Operation timed out");
  const auto rounds = roundsOf<TypeParam>(r.lookups(7));
  EXPECT_EQ(rounds.back().size(), TypeParam::lookupPaths().size());
  EXPECT_GE(rounds.back().front().at, before + window)
      << "settled by a question the venue may have answered before the order reached it";
  EXPECT_EQ(askedAtEvent.load(), r.lookups(7).size());
}

// The question is asked inside the window and answered after it. The venue may
// have looked before the order came.
TYPED_TEST(LostOrderAnswer, TheWindowCountsFromTheQuestionNotFromItsAnswer)
{
  const milliseconds window(100);
  bool judged = false;
  for (int attempt = 0; attempt < 20 && !judged; ++attempt)
  {
    Rig<TypeParam> r;
    r.ex->setLostOrderTiming(quickTiming(window));
    std::atomic<bool> first{true};
    r.answerLookup(7,
                   [&](const Request&)
                   {
                     return first.exchange(false) ? held() : later(TypeParam::absents().front());
                   });

    const auto before = Clock::now();
    r.lose(7);
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.heldCount() == 1;
        }));
    // On a stalled machine the question itself can come after the window.
    judged = r.lookups(7).front().at < before + window;
    ASSERT_TRUE(eventually(
        [&]
        {
          return Clock::now() > before + 2 * window;
        }));
    ASSERT_TRUE(r.venue.answerHeld(TypeParam::absents().front()));
    ASSERT_TRUE(r.gotEvent(7));

    if (judged)
    {
      EXPECT_GE(r.rounds(7), 2u) << "settled by a question asked inside the window";
      EXPECT_GE(roundsOf<TypeParam>(r.lookups(7)).back().front().at, before + window);
      expectOnly(r.eventsOf(7), OrderEventStatus::REJECTED, 7, kNoSuchOrder);
    }
  }
  EXPECT_TRUE(judged) << "the first question never came inside the window";
}

TEST(LostOrderAnswerTiming, TheDefaultsAreTheDocumentedOnes)
{
  using namespace std::chrono_literals;
  const LostOrderTiming timing;
  EXPECT_EQ(timing.delays, (std::vector<milliseconds>{1s, 2s, 4s, 8s, 16s}));
  EXPECT_EQ(timing.repeat, milliseconds(60s));
  EXPECT_EQ(timing.acceptWindow, milliseconds(31s));
}

// Every place has to say so: an order missing from the open ones may be in the
// history, and an error there says nothing.
TYPED_TEST(LostOrderAnswer, NoSuchOrderAtOnePlaceSettlesNothing)
{
  if (TypeParam::lookupPaths().size() == 1)
  {
    GTEST_SKIP() << "one place to ask";
  }
  Rig<TypeParam> r;
  OrderId id = 0;
  for (const bool historyFails : {true, false})
  {
    SCOPED_TRACE(historyFails ? "the history fails" : "the open orders fail");
    r.answerLookup(++id,
                   [historyFails](const Request& request)
                   {
                     const bool history = request.path == TypeParam::lookupPaths().back();
                     return later(history == historyFails ? error("HTTP 500: Internal Server Error")
                                                          : TypeParam::absents().back());
                   });

    r.lose(id);

    EXPECT_TRUE(r.askedTimes(id, 6));
    EXPECT_TRUE(r.eventsOf(id).empty());
    EXPECT_TRUE(r.tracker.isActive(id));
  }
}

// ----- An answer that says neither -----

TYPED_TEST(LostOrderAnswer, AnUnclearAnswerKeepsTheQuestionsGoing)
{
  const std::vector<Reply> unclear = {
      error("Operation timed out"),
      error("request not sent: Transport stopped"),
      error("HTTP 401: Unauthorized"),
      error("HTTP 408: Request Timeout"),
      error("HTTP 429: Too Many Requests"),
      error("HTTP 500: Internal Server Error"),
      error("HTTP 500: " + TypeParam::absents().front().text),
      error("HTTP 400: " + TypeParam::refused()),
      answer(TypeParam::refused()),
      answer(TypeParam::code(TypeParam::unknownCodes().front(), "try again")),
      answer(""),
      answer("<html></html>"),
      answer("{}"),
      answer("null"),
      answer(TypeParam::found({"V-other", "424242", unixMsNow()})),
  };

  Rig<TypeParam> r;
  OrderId id = 0;
  for (const Reply& reply : unclear)
  {
    for (const bool inside : {true, false})
    {
      SCOPED_TRACE((reply.isError ? "error " : "answer ") + reply.text +
                   (inside ? " inside get()" : " later"));
      r.answerLookup(++id, inside ? reply : later(reply));

      r.lose(id);

      EXPECT_TRUE(r.askedTimes(id, 4)) << "the questions stopped";
      EXPECT_TRUE(r.eventsOf(id).empty()) << r.eventsOf(id).front().rejectReason;
      EXPECT_TRUE(r.tracker.isActive(id));
      EXPECT_EQ(r.exchangeId(id), "");

      // It is still there to be found.
      r.answerLookup(id, later(answer(TypeParam::found(
                             {"V-" + std::to_string(id), std::to_string(id), unixMsNow()}))));
      EXPECT_TRUE(r.gotExchangeId(id, "V-" + std::to_string(id)));
    }
  }
}

// ----- Whose order it is -----

TYPED_TEST(LostOrderAnswer, AnOrderFromLongBeforeTheSubmitIsNotOurs)
{
  Rig<TypeParam> r;
  r.answerLookup(1, later(answer(TypeParam::found({"V-old", "1", unixMsNow() - 120'000}))));
  r.lose(1);
  ASSERT_TRUE(r.gotEvent(1));
  expectOnly(r.eventsOf(1), OrderEventStatus::REJECTED, 1, kNoSuchOrder);
  EXPECT_EQ(r.exchangeId(1), "");

  // The clocks of the venue and of this machine may differ a little.
  r.answerLookup(2, later(answer(TypeParam::found({"V-2", "2", unixMsNow() - 30'000}))));
  r.lose(2);
  EXPECT_TRUE(r.gotExchangeId(2, "V-2"));

  // The venue did not say when.
  r.answerLookup(3, later(answer(TypeParam::found({"V-3", "3", 0}))));
  r.lose(3);
  EXPECT_TRUE(r.gotExchangeId(3, "V-3"));
  EXPECT_TRUE(r.eventsOf(2).empty());
  EXPECT_TRUE(r.eventsOf(3).empty());
}

// An old order of the same id does not settle it before the window either.
TYPED_TEST(LostOrderAnswer, AnOldOrderOfTheSameIdIsNotFinalInsideTheWindow)
{
  Rig<TypeParam> r;
  const milliseconds window(100);
  r.ex->setLostOrderTiming(quickTiming(window));
  r.answerLookup(1, later(answer(TypeParam::found({"V-old", "1", unixMsNow() - 120'000}))));

  const auto before = Clock::now();
  r.lose(1);
  ASSERT_TRUE(r.gotEvent(1));

  EXPECT_GE(roundsOf<TypeParam>(r.lookups(1)).back().front().at, before + window);
}

template <typename Route>
class LostOrderInAList : public ::testing::Test
{
};

using ListRoutes = ::testing::Types<BybitRoute, BitgetPlanRoute, BitgetTpslRoute>;
TYPED_TEST_SUITE(LostOrderInAList, ListRoutes);

TYPED_TEST(LostOrderInAList, TheNewestOrderOfOurIdIsTaken)
{
  Rig<TypeParam> r;
  const int64_t now = unixMsNow();
  const ListedOrder older{"V-older", "1", now - 20'000};
  const ListedOrder newest{"V-newest", "1", now};
  const ListedOrder foreign{"V-foreign", "99", now + 5'000};

  r.answerLookup(1, later(answer(TypeParam::listed({older, foreign, newest}))));
  r.lose(1);
  EXPECT_TRUE(r.gotExchangeId(1, "V-newest"));

  const ListedOrder older2{"V-older2", "2", now - 20'000};
  const ListedOrder newest2{"V-newest2", "2", now};
  r.answerLookup(2, later(answer(TypeParam::listed({newest2, older2, foreign}))));
  r.lose(2);
  EXPECT_TRUE(r.gotExchangeId(2, "V-newest2"));
  EXPECT_TRUE(r.eventsOf(1).empty());
  EXPECT_TRUE(r.eventsOf(2).empty());
}

TYPED_TEST(LostOrderInAList, AnOldOrderAtTheFirstPlaceDoesNotHideOursInTheHistory)
{
  Rig<TypeParam> r;
  r.answerLookup(1,
                 [](const Request& request)
                 {
                   const bool history = request.path == TypeParam::lookupPaths().back();
                   return later(answer(TypeParam::found(
                       history ? ListedOrder{"V-1", "1", unixMsNow()}
                               : ListedOrder{"V-old", "1", unixMsNow() - 120'000})));
                 });

  r.lose(1);

  EXPECT_TRUE(r.gotExchangeId(1, "V-1"));
  EXPECT_TRUE(r.eventsOf(1).empty());
}

// ----- The schedule -----

TYPED_TEST(LostOrderAnswer, TheDelaysComeFirstThenTheRepeat)
{
  Rig<TypeParam> r;
  LostOrderTiming timing;
  timing.delays = {milliseconds(20), milliseconds(5), milliseconds(5)};
  timing.repeat = milliseconds(40);
  timing.acceptWindow = milliseconds(0);
  r.ex->setLostOrderTiming(timing);

  const auto before = Clock::now();
  r.lose(1);
  ASSERT_TRUE(r.askedTimes(1, 6));

  const auto rounds = roundsOf<TypeParam>(r.lookups(1));
  const int atLeast[] = {20, 25, 30, 70, 110, 150};
  for (std::size_t i = 0; i < std::size(atLeast); ++i)
  {
    EXPECT_GE(rounds[i].front().at - before, milliseconds(atLeast[i])) << "question " << i + 1;
  }
}

TYPED_TEST(LostOrderAnswer, WithoutDelaysTheRepeatIsTheSchedule)
{
  Rig<TypeParam> r;
  LostOrderTiming timing;
  timing.delays.clear();
  timing.repeat = milliseconds(15);
  timing.acceptWindow = milliseconds(0);
  r.ex->setLostOrderTiming(timing);

  const auto before = Clock::now();
  r.lose(1);
  ASSERT_TRUE(r.askedTimes(1, 3));

  EXPECT_GE(roundsOf<TypeParam>(r.lookups(1))[2].front().at - before, milliseconds(45));
}

// ----- What ends the questions -----

TYPED_TEST(LostOrderAnswer, ACancelledOrderIsNotAskedAboutAgain)
{
  Rig<TypeParam> r;
  r.lose(1);
  ASSERT_TRUE(r.askedTimes(1, 2));

  r.ex->cancelOrder(1);

  EXPECT_FALSE(r.tracker.isActive(1));
  // A question that was on its way when the cancel was taken is answered here.
  r.passRounds(2);
  const std::size_t asked = r.lookups(1).size();
  r.passRounds();
  EXPECT_EQ(r.lookups(1).size(), asked);
  for (const OrderEvent& ev : r.eventsOf(1))
  {
    EXPECT_NE(ev.status, OrderEventStatus::REJECTED) << ev.rejectReason;
  }
}

TYPED_TEST(LostOrderAnswer, ARefusedCancelDoesNotEndTheQuestions)
{
  Rig<TypeParam> r;
  r.answerCancel(answer(TypeParam::refused()));
  r.lose(1);
  ASSERT_TRUE(r.askedTimes(1, 1));

  r.ex->cancelOrder(1);
  ASSERT_TRUE(r.tracker.isActive(1));

  EXPECT_TRUE(r.askedTimes(1, r.rounds(1) + 3));
}

// Each way an order can be settled while the venue's "no such order" is on its
// way. Nothing may be published after it.
TYPED_TEST(LostOrderAnswer, ALateNoSuchOrderChangesNothingOnceTheOrderIsSettled)
{
  using R = Rig<TypeParam>;
  const std::vector<std::pair<const char*, std::function<void(R&)>>> settlers = {
      {"cancelled",
       [](R& r)
       {
         r.ex->cancelOrder(1);
       }},
      {"its venue id is known",
       [](R& r)
       {
         r.tracker.onExchangeOrderId(1, "V-1");
       }},
      {"filled",
       [](R& r)
       {
         r.tracker.onExchangeOrderId(1, "V-1");
         r.tracker.onFilled(1, r.tracker.get(1)->localOrder.quantity);
       }},
      {"partly filled",
       [](R& r)
       {
         r.tracker.onExchangeOrderId(1, "V-1");
         r.tracker.onFilled(1, Quantity::fromDouble(0.001));
       }},
      {"rejected",
       [](R& r)
       {
         r.tracker.onRejected(1, "by the stream");
       }},
      {"expired",
       [](R& r)
       {
         r.tracker.onExpired(1);
       }},
  };

  for (const auto& [name, settle] : settlers)
  {
    SCOPED_TRACE(name);
    R r;
    r.answerLookup(1, held());
    r.lose(1);
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.heldCount() == 1;
        }));

    settle(r);
    const auto settled = r.tracker.get(1);
    const auto published = r.drain().size();
    // Answers every question that comes, for as long as any does.
    r.answerLookup(1, later(TypeParam::absents().front()));
    ASSERT_TRUE(r.venue.answerHeld(TypeParam::absents().front()));
    r.passRounds();

    EXPECT_EQ(r.drain().size(), published);
    EXPECT_EQ(r.tracker.getStatus(1), settled->status);
    EXPECT_EQ(r.exchangeId(1), settled->exchangeOrderId);
    EXPECT_LE(r.lookups(1).size(), TypeParam::lookupPaths().size()) << "asked again";
  }
}

// The stream ended the order as rejected and the strategy used the id again. The
// late answers about the first order say nothing about the second.
TYPED_TEST(LostOrderAnswer, ALateAnswerDoesNotTouchTheNextOrderOfTheSameId)
{
  for (const bool found : {false, true})
  {
    SCOPED_TRACE(found ? "found" : "no such order");
    Rig<TypeParam> r;
    r.answerLookup(1, held());
    r.lose(1);
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.heldCount() == 1;
        }));
    ASSERT_TRUE(r.tracker.onRejected(1, "by the stream"));
    r.answerSubmit(1, held());
    r.submit(1);
    ASSERT_TRUE(r.tracker.isActive(1));

    // The oldest held request is the question about the first order.
    ASSERT_TRUE(r.venue.answerHeld(found ? answer(TypeParam::found({"V-first", "1", unixMsNow()}))
                                         : TypeParam::absents().front()));
    r.passRounds();
    EXPECT_TRUE(r.eventsOf(1).empty());
    EXPECT_TRUE(r.tracker.isActive(1));
    EXPECT_EQ(r.exchangeId(1), "");

    while (r.exchangeId(1).empty() && r.venue.heldCount() > 0)
    {
      r.venue.answerHeld(answer(TypeParam::accepted("V-second")));
    }
    EXPECT_EQ(r.exchangeId(1), "V-second");
  }
}

TYPED_TEST(LostOrderAnswer, ALateAnswerToTheSubmitDoesNotTouchTheNextOrderOfTheSameId)
{
  for (const Reply& first : lateAnswers<TypeParam>())
  {
    for (const bool takesSecond : {true, false})
    {
      SCOPED_TRACE(first.text +
                   (takesSecond ? ", the second is taken" : ", the second is refused"));
      Rig<TypeParam> r;
      r.answerSubmit(5, held());
      r.submit(5);
      ASSERT_TRUE(r.tracker.onRejected(5, "by the stream"));

      expectEachAnswerToCountForItsOwnOrder(r, first, takesSecond);
    }
  }
}

TYPED_TEST(LostOrderAnswer, AnIdRejectedAfterTheQuestionsCanBeUsedAgain)
{
  Rig<TypeParam> r;
  r.answerLookup(1, later(TypeParam::absents().front()));
  r.lose(1);
  ASSERT_TRUE(r.gotEvent(1));
  const std::size_t asked = r.lookups(1).size();

  r.answerSubmit(1, answer(TypeParam::accepted("V-second")));
  r.submit(1);

  EXPECT_EQ(r.exchangeId(1), "V-second");
  r.passRounds();
  EXPECT_TRUE(r.tracker.isActive(1));
  EXPECT_EQ(r.lookups(1).size(), asked);
  EXPECT_EQ(r.eventsOf(1).size(), 1u);
}

template <typename Route>
class LostOrderReplaced : public ::testing::Test
{
};

using ReplaceRoutes = ::testing::Types<BybitRoute, BitgetRoute>;
TYPED_TEST_SUITE(LostOrderReplaced, ReplaceRoutes);

// A replace the venue took proves that it had the order.
TYPED_TEST(LostOrderReplaced, AReplacedOrderIsNotAskedAboutAndNotRejected)
{
  Rig<TypeParam> r;
  r.answerLookup(1, held());
  r.lose(1);
  ASSERT_TRUE(eventually(
      [&]
      {
        return r.venue.heldCount() == 1;
      }));

  r.ex->replaceOrder(1, r.order(2));
  ASSERT_TRUE(r.tracker.isActive(2));
  r.answerLookup(1, later(TypeParam::absents().front()));
  ASSERT_TRUE(r.venue.answerHeld(TypeParam::absents().front()));
  r.passRounds();

  EXPECT_EQ(r.tracker.getStatus(1), OrderEventStatus::REPLACED);
  EXPECT_TRUE(r.tracker.isActive(2));
  EXPECT_LE(r.lookups(1).size(), TypeParam::lookupPaths().size());
  for (const OrderEvent& ev : r.drain())
  {
    EXPECT_NE(ev.status, OrderEventStatus::REJECTED) << ev.rejectReason;
  }
}

// ----- The private stream -----

template <typename Stream>
class LostOrderOnTheStream : public ::testing::Test
{
};

using Streams = ::testing::Types<BybitStream, BitgetStream>;
TYPED_TEST_SUITE(LostOrderOnTheStream, Streams);

TYPED_TEST(LostOrderOnTheStream, AReportOfTheOrderEndsTheQuestions)
{
  using Route = typename TypeParam::Route;
  std::vector<std::pair<std::string, std::string>> frames = {
      {"open", TypeParam::openFrame("V-1", "1")},
      {"partly filled", TypeParam::fillFrame("V-1", "1", 1, 1, 3)},
      {"filled", TypeParam::fillFrame("V-1", "1", 3, 3, 3)},
  };
  for (const OrderEventStatus end : TypeParam::ends())
  {
    frames.emplace_back("end " + std::to_string(static_cast<int>(end)),
                        TypeParam::endFrame("V-1", "1", end));
  }

  for (const auto& [name, frame] : frames)
  {
    SCOPED_TRACE(name);
    Rig<Route> r;
    PrivateStream<TypeParam> stream(r.registry, r.bus, &r.tracker);
    r.answerLookup(1, held());
    r.lose(1);
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.heldCount() == 1;
        }));

    stream.send(frame);

    const std::size_t published = r.drain().size();
    EXPECT_EQ(published, 1u);
    EXPECT_EQ(r.exchangeId(1), "V-1");
    r.answerLookup(1, later(Route::absents().front()));
    ASSERT_TRUE(r.venue.answerHeld(Route::absents().front()));
    r.passRounds();
    EXPECT_EQ(r.drain().size(), published);
    EXPECT_LE(r.lookups(1).size(), Route::lookupPaths().size());
  }
}

// Bitget has no frame for a refused order.
TEST(LostOrderOnTheBybitStream, ALateAnswerDoesNotTouchTheOrderSentAfterTheRejection)
{
  for (const Reply& first : lateAnswers<BybitRoute>())
  {
    SCOPED_TRACE(first.text);
    Rig<BybitRoute> r;
    PrivateStream<BybitStream> stream(r.registry, r.bus, &r.tracker);
    r.answerSubmit(5, held());
    r.submit(5);
    stream.send(BybitStream::endFrame("V-first", "5", OrderEventStatus::REJECTED));
    ASSERT_EQ(r.eventsOf(5).size(), 1u);

    expectEachAnswerToCountForItsOwnOrder(r, first, true);
  }
}

// ----- The rate limit -----

TYPED_TEST(LostOrderAnswer, TheQuestionsCountAgainstTheLimit)
{
  for (const RateLimitPolicy policy : {RateLimitPolicy::REJECT, RateLimitPolicy::WAIT})
  {
    SCOPED_TRACE(policy == RateLimitPolicy::WAIT ? "WAIT" : "REJECT");
    // A submit with leverage takes two.
    Rig<TypeParam, WithRateLimit> r(limitOf(2, 50, policy));

    const auto start = Clock::now();
    r.lose(1);
    ASSERT_TRUE(eventually(
        [&]
        {
          return r.venue.count() >= 8;
        }));

    // Two at once, one more may have been earned before the start, and the other
    // five take 20 ms each.
    EXPECT_GE(r.venue.requests()[7].at - start, milliseconds(100));
    EXPECT_TRUE(r.eventsOf(1).empty());
    EXPECT_TRUE(r.tracker.isActive(1));
  }
}

// One token is left for the questions: the second place cannot be asked, and
// that is not the venue saying "no such order".
TEST(LostOrderAnswerLimit, AQuestionTheLimitHoldsBackSettlesNothing)
{
  Rig<BybitRoute, WithRateLimit> r(limitOf(2, 1, RateLimitPolicy::REJECT));
  std::atomic<bool> historyAsked{false};
  r.events.setHook(
      [&](const OrderEvent&)
      {
        EXPECT_TRUE(historyAsked.load()) << "rejected before the history was asked";
      });
  r.answerLookup(1,
                 [&](const Request& request)
                 {
                   if (request.path == BybitRoute::lookupPaths().back())
                   {
                     historyAsked = true;
                   }
                   return later(answer(BybitRoute::listed({})));
                 });

  const auto start = Clock::now();
  r.lose(1);
  ASSERT_TRUE(r.askedTimes(1, 1));
  // Dozens of questions are due in this time and the limit lets none out.
  ASSERT_TRUE(eventually(
      [&]
      {
        return Clock::now() > start + milliseconds(200);
      }));

  r.drain();
  if (!historyAsked)
  {
    EXPECT_TRUE(r.drain().empty());
    EXPECT_TRUE(r.tracker.isActive(1));
  }
}

// With WAIT a question that has to wait for its turn is still asked.
TEST(LostOrderAnswerLimit, AQuestionThatWaitsForItsTurnIsAsked)
{
  Rig<BybitRoute, WithRateLimit> r(limitOf(1, 50, RateLimitPolicy::WAIT));
  r.answerLookup(1, later(answer(BybitRoute::listed({}))));

  r.lose(1);

  ASSERT_TRUE(r.gotEvent(1));
  expectOnly(r.drain(), OrderEventStatus::REJECTED, 1, kNoSuchOrder);
  EXPECT_EQ(roundsOf<BybitRoute>(r.lookups(1)).back().size(), 2u);
}

// ----- A transport that only posts -----

namespace
{

class PostOnly final : public ITransport
{
 public:
  explicit PostOnly(FakeVenue& venue) : _venue(venue) {}

  void post(std::string_view url, std::string_view body,
            const std::vector<std::pair<std::string_view, std::string_view>>& headers,
            MoveOnlyFunction<void(std::string_view)> onSuccess,
            MoveOnlyFunction<void(std::string_view)> onError) override
  {
    _venue.post(url, body, headers, std::move(onSuccess), std::move(onError));
  }

 private:
  FakeVenue& _venue;
};

}  // namespace

TYPED_TEST(LostOrderAnswer, WithoutGetTheOrderStaysOpen)
{
  Rig<TypeParam> r;
  PostOnly transport(r.venue);
  r.ex = TypeParam::template make<NoPolicies>(transport, r.registry, r.tracker);
  r.ex->setOrderBus(&r.bus);
  r.ex->setLostOrderTiming(quickTiming());

  r.lose(1);
  const auto start = Clock::now();
  ASSERT_TRUE(eventually(
      [&]
      {
        return Clock::now() > start + milliseconds(50);
      }));

  EXPECT_TRUE(r.tracker.isActive(1));
  EXPECT_TRUE(r.drain().empty());
  r.ex->cancelOrder(1);
  EXPECT_FALSE(r.tracker.isActive(1));
  r.ex.reset();
}
