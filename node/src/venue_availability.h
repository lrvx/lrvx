// node/src/venue_availability.h — VenueAvailability wrap.
//
// Thin NAPI wrap over lrvx_venue_availability_* C ABI. Build a
// downtime schedule (manual outages + Poisson random outages) and
// attach to a SimulatedExecutor via executor.setVenueAvailability(va).

#pragma once

#include <napi.h>

#include "bindings_common.h"

#include <string>

#include "lrvx/capi/lrvx_capi.h"

namespace node_lrvx
{

inline uint8_t parseOnOutage(Napi::Env env, const char* what, const std::string& s)
{
  return static_cast<uint8_t>(argNameCode(
      env, what, s, {{"cancel_all", 0}, {"hold", 1}, {"expire_gtc_after", 2}}));
}

inline uint8_t parseOutageType(Napi::Env env, const char* what, const std::string& s)
{
  return static_cast<uint8_t>(argNameCode(
      env, what, s,
      {{"total", 0},
       {"submit_only_down", 1},
       {"submit_only", 1},
       {"cancel_only_down", 2},
       {"cancel_only", 2},
       {"slow_degradation", 3},
       {"stale_book", 4},
       {"wrong_side_recovery", 5}}));
}

class VenueAvailabilityWrap : public Napi::ObjectWrap<VenueAvailabilityWrap>
{
 public:
  static Napi::FunctionReference& Ctor(Napi::Env env) { return ctorOf<VenueAvailabilityWrap>(env); }

  static Napi::Function Init(Napi::Env env)
  {
    return keepCtor(Ctor(env), DefineClass(
                                   env, "VenueAvailability",
                                   {InstanceMethod("scheduleOutage", &VenueAvailabilityWrap::ScheduleOutage),
                                    InstanceMethod("scheduleOutageEx", &VenueAvailabilityWrap::ScheduleOutageEx),
                                    InstanceMethod("autoRandomOutages", &VenueAvailabilityWrap::AutoRandomOutages),
                                    InstanceMethod("isUp", &VenueAvailabilityWrap::IsUp),
                                    InstanceMethod("submitsAllowed", &VenueAvailabilityWrap::SubmitsAllowed),
                                    InstanceMethod("cancelsAllowed", &VenueAvailabilityWrap::CancelsAllowed),
                                    InstanceMethod("bookUpdatesAllowed",
                                                   &VenueAvailabilityWrap::BookUpdatesAllowed),
                                    InstanceMethod("tradesAllowed", &VenueAvailabilityWrap::TradesAllowed),
                                    InstanceMethod("latencyMultiplier",
                                                   &VenueAvailabilityWrap::LatencyMultiplier),
                                    InstanceMethod("consumeWrongSideRecoveryBps",
                                                   &VenueAvailabilityWrap::ConsumeWrongSideRecoveryBps)}));
  }

  VenueAvailabilityWrap(const Napi::CallbackInfo& info)
      : Napi::ObjectWrap<VenueAvailabilityWrap>(info),
        _h(lrvx_venue_availability_create())
  {
  }
  ~VenueAvailabilityWrap()
  {
    if (_h)
    {
      lrvx_venue_availability_destroy(_h);
    }
  }
  LrvxVenueAvailabilityHandle handle() const { return _h; }

 private:
  void ScheduleOutage(const Napi::CallbackInfo& info)
  {
    int64_t start = toInt64Ns(info[0], "scheduleOutage: startNs");
    int64_t duration = argInteger(info[1], "scheduleOutage: durationNs");
    std::string policy = given(info[2])
                             ? argString(info[2], "scheduleOutage: onOpenOrders")
                             : "cancel_all";
    int64_t ttl = given(info[3]) ? argInteger(info[3], "scheduleOutage: gtcTtlNs") : 0;
    lrvx_venue_availability_schedule_outage(_h, start, duration, parseOnOutage(info.Env(), "scheduleOutage: onOpenOrders", policy),
                                            ttl);
  }
  void AutoRandomOutages(const Napi::CallbackInfo& info)
  {
    double perDay = argNumber(info[0], "autoRandomOutages: perDay");
    int64_t meanDur = argInteger(info[1], "autoRandomOutages: meanDurationNs");
    std::string policy = given(info[2])
                             ? argString(info[2], "autoRandomOutages: onOpenOrders")
                             : "cancel_all";
    uint64_t seed = given(info[3]) ? argInteger(info[3], "autoRandomOutages: seed") : 0xC0FFEEULL;
    lrvx_venue_availability_auto_random_outages(_h, perDay, meanDur,
                                                parseOnOutage(info.Env(), "autoRandomOutages: onOpenOrders", policy), seed);
  }
  Napi::Value IsUp(const Napi::CallbackInfo& info)
  {
    int64_t nowNs = toInt64Ns(info[0], "isUp: nowNs");
    return Napi::Boolean::New(info.Env(), lrvx_venue_availability_is_up(_h, nowNs) != 0);
  }
  void ScheduleOutageEx(const Napi::CallbackInfo& info)
  {
    int64_t start = toInt64Ns(info[0], "scheduleOutageEx: startNs");
    int64_t duration = argInteger(info[1], "scheduleOutageEx: durationNs");
    std::string outageType = given(info[2])
                                 ? argString(info[2], "scheduleOutageEx: outageType")
                                 : "total";
    std::string policy = given(info[3])
                             ? argString(info[3], "scheduleOutageEx: onOpenOrders")
                             : "cancel_all";
    int64_t ttl = given(info[4]) ? argInteger(info[4], "scheduleOutageEx: gtcTtlNs") : 0;
    double degr = given(info[5]) ? argNumber(info[5], "scheduleOutageEx: degradationLatencyMultiplier") : 1.0;
    double wsBps = given(info[6]) ? argNumber(info[6], "scheduleOutageEx: wrongSideRecoveryBps") : 0.0;
    lrvx_venue_availability_schedule_outage_ex(
        _h, start, duration, parseOutageType(info.Env(), "scheduleOutageEx: outageType", outageType),
        parseOnOutage(info.Env(), "scheduleOutageEx: onOpenOrders", policy),
        ttl, degr, wsBps);
  }
  Napi::Value SubmitsAllowed(const Napi::CallbackInfo& info)
  {
    int64_t nowNs = toInt64Ns(info[0], "submitsAllowed: nowNs");
    return Napi::Boolean::New(
        info.Env(), lrvx_venue_availability_submits_allowed(_h, nowNs) != 0);
  }
  Napi::Value CancelsAllowed(const Napi::CallbackInfo& info)
  {
    int64_t nowNs = toInt64Ns(info[0], "cancelsAllowed: nowNs");
    return Napi::Boolean::New(
        info.Env(), lrvx_venue_availability_cancels_allowed(_h, nowNs) != 0);
  }
  Napi::Value BookUpdatesAllowed(const Napi::CallbackInfo& info)
  {
    int64_t nowNs = toInt64Ns(info[0], "bookUpdatesAllowed: nowNs");
    return Napi::Boolean::New(
        info.Env(), lrvx_venue_availability_book_updates_allowed(_h, nowNs) != 0);
  }
  Napi::Value TradesAllowed(const Napi::CallbackInfo& info)
  {
    int64_t nowNs = toInt64Ns(info[0], "tradesAllowed: nowNs");
    return Napi::Boolean::New(
        info.Env(), lrvx_venue_availability_trades_allowed(_h, nowNs) != 0);
  }
  Napi::Value LatencyMultiplier(const Napi::CallbackInfo& info)
  {
    int64_t nowNs = toInt64Ns(info[0], "latencyMultiplier: nowNs");
    return Napi::Number::New(info.Env(),
                             lrvx_venue_availability_latency_multiplier(_h, nowNs));
  }
  Napi::Value ConsumeWrongSideRecoveryBps(const Napi::CallbackInfo& info)
  {
    return Napi::Number::New(
        info.Env(), lrvx_venue_availability_consume_wrong_side_recovery_bps(_h));
  }

  LrvxVenueAvailabilityHandle _h;
};

inline void registerVenueAvailability(Napi::Env env, Napi::Object exports)
{
  exports.Set("VenueAvailability", VenueAvailabilityWrap::Init(env));
}

}  // namespace node_lrvx
