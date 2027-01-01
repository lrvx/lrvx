/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */
#pragma once

#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/symbol_scales.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lrvx::venue
{

// The scales are for the instruments listed by a command: the command carries
// its prices as raws and not what they are counted in.
class InstrumentRegistry
{
 public:
  explicit InstrumentRegistry(SymbolScales scales) : scales_(std::move(scales)) {}

  const SymbolScales& scales() const noexcept { return scales_; }

  // List a new tradable instrument. Returns false if the id already exists.
  // Throws std::invalid_argument, and lists nothing, when the scales of the
  // instrument are not the ones the table has for it: the codecs read orders
  // by the table, so it would trade at a wrong size.
  bool listInstrument(const SymbolConfig& cfg)
  {
    if (instruments_.count(cfg.id))
    {
      return false;
    }
    if (scales_.of(cfg.id) != SymbolScale{cfg.priceScale, cfg.qtyScale})
    {
      throw std::invalid_argument("InstrumentRegistry: instrument " + std::to_string(cfg.id) +
                                  " has other scales than SymbolScales has for it");
    }
    instruments_[cfg.id] = cfg;
    return true;
  }

  bool has(SymbolId id) const noexcept { return instruments_.count(id) != 0; }

  const SymbolConfig* get(SymbolId id) const
  {
    auto it = instruments_.find(id);
    return it == instruments_.end() ? nullptr : &it->second;
  }

  bool halt(SymbolId id, bool halted)
  {
    auto it = instruments_.find(id);
    if (it == instruments_.end())
    {
      return false;
    }
    it->second.halted = halted;
    return true;
  }

  bool setPriceBand(SymbolId id, Price minPrice, Price maxPrice)
  {
    auto it = instruments_.find(id);
    if (it == instruments_.end())
    {
      return false;
    }
    it->second.minPrice = minPrice;
    it->second.maxPrice = maxPrice;
    return true;
  }

  bool setTriggerRef(SymbolId id, TriggerRef ref)
  {
    auto it = instruments_.find(id);
    if (it == instruments_.end())
    {
      return false;
    }
    it->second.triggerRef = ref;
    return true;
  }

  // Rebuild registry state from the journaled command stream. Listing, band
  // changes, trigger-reference switches and halts are sequenced commands
  // (forwarded by ControlApi), so a restart replays the same journal into the
  // registry that the engines replay -- the WAL is the configuration source of
  // truth, not an external store.
  bool apply(const InboundCommand& cmd)
  {
    if (const auto* li = std::get_if<ListInstrument>(&cmd))
    {
      SymbolConfig c;
      const SymbolScale scale = scales_.of(li->symbol);
      c.id = li->symbol;
      c.priceScale = scale.price;
      c.qtyScale = scale.qty;
      c.tickSize = li->tickSize;
      c.lotSize = li->lotSize;
      c.minPrice = li->minPrice;
      c.maxPrice = li->maxPrice;
      return listInstrument(c);
    }
    if (const auto* sb = std::get_if<SetBands>(&cmd))
    {
      return setPriceBand(sb->symbol, sb->minPrice, sb->maxPrice);
    }
    if (const auto* st = std::get_if<SetTriggerRef>(&cmd))
    {
      return setTriggerRef(st->symbol, st->ref);
    }
    if (const auto* ad = std::get_if<AdminCmd>(&cmd))
    {
      switch (ad->action)
      {
        case AdminAction::Halt:
        case AdminAction::HaltAndCancelAll:
          return halt(ad->symbol, true);
        case AdminAction::Resume:
        case AdminAction::ResumeAuction:
          return halt(ad->symbol, false);
        default:
          // Auction phases and session boundaries carry no registry state: the
          // registry holds instrument CONFIGURATION, and neither an uncross nor
          // a closed session is configuration -- both are engine state the
          // shards own and the checkpoint carries.
          return true;
      }
    }
    if (std::get_if<SetStpGroup>(&cmd) != nullptr ||
        std::get_if<SetFundingSchedule>(&cmd) != nullptr ||
        std::get_if<SetAdmissionProfile>(&cmd) != nullptr ||
        std::get_if<SetRiskLimits>(&cmd) != nullptr ||
        // Routed by symbol and journaled exactly like the three above. It was
        // answered "not a configuration command" only because it was added
        // last, which made a replay of the WAL stop being a faithful replay
        // at the first per-account limit.
        std::get_if<SetAccountRiskLimits>(&cmd) != nullptr)
    {
      return true;  // engine-owned state: the shards consume it, no registry state
    }
    return false;  // not a configuration command
  }

  // Every registered instrument, in SymbolId order.
  //
  // Sorted, not merely collected. The registry is an unordered_map, and the
  // one caller (ControlApi's "list" method) renders this vector into the JSON
  // array it answers an operator with -- so an unsorted enumeration makes the
  // control plane's reply reorder itself between two venues built against
  // different standard libraries, and reorder itself again after a rehash on
  // the same one. An enumeration accessor that hands out a vector hands out an
  // order, whether or not it means to.
  std::vector<SymbolId> list() const
  {
    std::vector<SymbolId> out;
    out.reserve(instruments_.size());
    // order: sorted below, before the vector is handed out
    for (const auto& [id, _] : instruments_)
    {
      out.push_back(id);
    }
    std::sort(out.begin(), out.end());
    return out;
  }

  size_t size() const noexcept { return instruments_.size(); }

 private:
  SymbolScales scales_;
  std::unordered_map<SymbolId, SymbolConfig> instruments_;
};

}  // namespace lrvx::venue
