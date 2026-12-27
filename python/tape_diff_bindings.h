/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <optional>
#include <string>

#include "lrvx/replay/tape_diff.h"

namespace py = pybind11;

namespace lrvx
{

inline py::dict diffSideToDict(const lrvx::replay::TapeDiffTrade& t, uint8_t kind)
{
  py::dict d;
  d["kind"] = lrvx::replay::tapeEventKindName(kind);
  d["exchange_ts_ns"] = t.exchange_ts_ns;
  d["symbol_id"] = t.symbol_id;
  d["price_raw"] = t.price_raw;
  d["qty_raw"] = t.qty_raw;
  d["side"] = t.side;
  return d;
}

inline py::dict tapeCountsToDict(const lrvx::replay::TapeEventCounts& counts)
{
  py::dict out;
  for (uint8_t kind = 1; kind < counts.size(); ++kind)
  {
    out[lrvx::replay::tapeEventKindName(kind)] = counts[kind];
  }
  return out;
}

inline py::dict inspect_tape_native(const std::string& path)
{
  const auto summary = lrvx::replay::inspectTape(path);
  py::dict out;
  out["path"] = path;
  out["trade_count"] = summary.events[static_cast<uint8_t>(lrvx::replay::EventType::Trade)];
  out["first_ts_ns"] = summary.first_ts_ns;
  out["last_ts_ns"] = summary.last_ts_ns;
  out["symbol_ids"] = summary.trade_symbol_ids;
  out["events"] = tapeCountsToDict(summary.events);
  return out;
}

inline py::object diff_tapes_native(const std::string& left,
                                    const std::string& right,
                                    uint32_t max_mismatches,
                                    int64_t field_tolerance_ns)
{
  lrvx::replay::TapeDiffOptions opts;
  opts.max_mismatches = max_mismatches;
  opts.field_tolerance_ns = field_tolerance_ns;
  lrvx::replay::TapeDiffResult r = lrvx::replay::diffTapes(left, right, opts);

  py::dict out;
  out["left_path"] = r.left_path;
  out["right_path"] = r.right_path;
  out["left_count"] = r.left_count;
  out["right_count"] = r.right_count;
  out["left_events"] = tapeCountsToDict(r.left_events);
  out["right_events"] = tapeCountsToDict(r.right_events);
  if (r.first_divergence_index.has_value())
  {
    out["first_divergence_index"] = *r.first_divergence_index;
  }
  else
  {
    out["first_divergence_index"] = py::none();
  }
  out["equal"] = r.equal;

  py::list mismatches;
  for (const auto& m : r.mismatches)
  {
    py::dict entry;
    entry["index"] = m.index;
    entry["left"] = diffSideToDict(m.left, m.left_kind);
    entry["right"] = diffSideToDict(m.right, m.right_kind);
    mismatches.append(entry);
  }
  out["mismatches"] = mismatches;
  return out;
}

inline void bindTapeDiff(py::module_& m)
{
  m.def("_inspect_tape_native", &inspect_tape_native, py::arg("path"));
  m.def("_tape_diff_native", &diff_tapes_native,
        py::arg("left"),
        py::arg("right"),
        py::arg("max_mismatches") = 16,
        py::arg("field_tolerance_ns") = 0,
        "Internal C++-backed tape diff. Returns a dict the public "
        "wrapper in lrvx.tape converts to a TapeDiff dataclass.");
}

}  // namespace lrvx
