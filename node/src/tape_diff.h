// node/src/tape_diff.h -- tape diff wrapper for Node.js.
//
// Exposes a single function `lrvx.tapeDiff(leftPath, rightPath, opts?)`
// that returns a JS object matching the shape of the Python
// TapeDiff dataclass. The walk runs entirely in the C++ engine
// through the C ABI; this is purely marshalling.

#pragma once

#include <napi.h>

#include "bindings_common.h"
#include "error_translator.h"
#include "lrvx/capi/lrvx_capi.h"

#include <cstdint>
#include <memory>
#include <string>

namespace node_lrvx
{

namespace detail_diff
{

inline Napi::Object eventCountsToJs(Napi::Env env, LrvxTapeDiffHandle handle, uint8_t side)
{
  Napi::Object out = Napi::Object::New(env);
  for (uint8_t kind = 1; kind <= 6; ++kind)
  {
    out.Set(lrvx_tape_diff_kind_name(kind),
            Napi::Number::New(env, static_cast<double>(lrvx_tape_diff_event_count(handle, side, kind))));
  }
  return out;
}

inline Napi::Object diffSideToJs(Napi::Env env, const LrvxTapeDiffTrade& t, uint8_t kind)
{
  Napi::Object o = Napi::Object::New(env);
  o.Set("kind", Napi::String::New(env, lrvx_tape_diff_kind_name(kind)));
  o.Set("exchangeTsNs", Napi::BigInt::New(env, t.exchange_ts_ns));
  o.Set("symbolId", Napi::Number::New(env, t.symbol_id));
  o.Set("priceRaw", Napi::Number::New(env, static_cast<double>(t.price_raw)));
  o.Set("qtyRaw", Napi::Number::New(env, static_cast<double>(t.qty_raw)));
  o.Set("side", Napi::Number::New(env, t.side));
  return o;
}

}  // namespace detail_diff

inline Napi::Value tapeDiff(const Napi::CallbackInfo& info)
{
  return tryLrvx(info.Env(), [&]() -> Napi::Value
                 {
    auto env = info.Env();
    if (info.Length() < 2 || !info[0].IsString() || !info[1].IsString())
    {
      throw lrvx::LrvxError("E_VAL_002",
          "tapeDiff: first two arguments must be tape directory paths.");
    }
    std::string left = argString(info[0], "tapeDiff: leftPath");
    std::string right = argString(info[1], "tapeDiff: rightPath");
    uint32_t max_mismatches = 16;
    int64_t tolerance_ns = 0;
    if (given(info[2]))
    {
      auto opts = argObject(info[2], "tapeDiff: opts");
      if (given(opts.Get("maxMismatches")))
      {
        max_mismatches = argUint32(opts.Get("maxMismatches"), "tapeDiff: maxMismatches");
      }
      if (given(opts.Get("fieldToleranceNs")))
      {
        tolerance_ns = argInteger(opts.Get("fieldToleranceNs"), "tapeDiff: fieldToleranceNs");
      }
    }

    std::unique_ptr<void, decltype(&lrvx_tape_diff_destroy)> owned(
        lrvx_tape_diff_create(left.c_str(), right.c_str(), max_mismatches, tolerance_ns),
        lrvx_tape_diff_destroy);
    const auto h = owned.get();
    if (!h)
    {
      throw lrvx::LrvxError("E_IO_001", "tapeDiff: " + capiReason());
    }

    Napi::Object out = Napi::Object::New(env);
    out.Set("leftPath", Napi::String::New(env, left));
    out.Set("rightPath", Napi::String::New(env, right));
    out.Set("leftCount", Napi::Number::New(env,
        static_cast<double>(lrvx_tape_diff_left_count(h))));
    out.Set("rightCount", Napi::Number::New(env,
        static_cast<double>(lrvx_tape_diff_right_count(h))));
    out.Set("leftEvents", detail_diff::eventCountsToJs(env, h, 0));
    out.Set("rightEvents", detail_diff::eventCountsToJs(env, h, 1));

    uint64_t div_idx = 0;
    if (lrvx_tape_diff_first_divergence(h, &div_idx))
    {
      out.Set("firstDivergenceIndex", Napi::Number::New(env, static_cast<double>(div_idx)));
    }
    else
    {
      out.Set("firstDivergenceIndex", env.Null());
    }
    out.Set("equal", Napi::Boolean::New(env, lrvx_tape_diff_equal(h) != 0));

    const uint64_t mcount = lrvx_tape_diff_mismatch_count(h);
    Napi::Array mlist = Napi::Array::New(env, static_cast<size_t>(mcount));
    if (mcount > 0)
    {
      std::vector<LrvxTapeDiffMismatch> buf(mcount);
      lrvx_tape_diff_copy_mismatches(h, buf.data(), mcount);
      for (uint64_t i = 0; i < mcount; ++i)
      {
        Napi::Object entry = Napi::Object::New(env);
        entry.Set("index", Napi::Number::New(env, static_cast<double>(buf[i].index)));
        entry.Set("left", detail_diff::diffSideToJs(env, buf[i].left, lrvx_tape_diff_mismatch_kind(h, i, 0)));
        entry.Set("right", detail_diff::diffSideToJs(env, buf[i].right, lrvx_tape_diff_mismatch_kind(h, i, 1)));
        mlist.Set(static_cast<uint32_t>(i), entry);
      }
    }
    out.Set("mismatches", mlist);

    return out; });
}

inline void registerTapeDiff(Napi::Env env, Napi::Object exports)
{
  exports.Set("tapeDiff",
              Napi::Function::New(env, &tapeDiff, "tapeDiff"));
}

}  // namespace node_lrvx
