/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#pragma once

#include "lrvx/common.h"
#include "lrvx/position/abstract_position_manager.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace lrvx
{

// The position and entry price of every symbol as they were worked out last, for
// readers that do not take the lock of the tracker that owns them. Every market
// event asks for them, and between two fills the answer is the same.
//
// expire() and publish() are for the owner, under its lock. read() is for any
// thread: it gives the published answer, or nothing when there is none since the
// last expire(), and then the reader takes the lock and publishes it.
class PublishedPositions
{
 public:
  // Symbols from this one on are never published.
  static constexpr size_t kSymbols = 256;

  std::optional<PositionSnapshot> read(SymbolId symbol) const noexcept
  {
    if (symbol >= kSymbols)
    {
      return std::nullopt;
    }
    const Entry& entry = _entries[symbol];
    const uint64_t version = entry.version.load(std::memory_order_acquire);
    if (!isPublished(version))
    {
      return std::nullopt;
    }
    // A field of a later publish() is stored with release after its expire(), so
    // the load that sees one also makes the last load see another version.
    const int64_t position = entry.position.load(std::memory_order_acquire);
    const int64_t avgEntryPrice = entry.avgEntryPrice.load(std::memory_order_acquire);
    const bool hasEntryPrice = entry.hasEntryPrice.load(std::memory_order_acquire);
    if (entry.version.load(std::memory_order_relaxed) != version)
    {
      return std::nullopt;
    }
    PositionSnapshot snap;
    snap.position = Quantity::fromRaw(position);
    if (hasEntryPrice)
    {
      snap.avgEntryPrice = Price::fromRaw(avgEntryPrice);
    }
    return snap;
  }

  // Before the position changes.
  void expire(SymbolId symbol) noexcept
  {
    if (symbol < kSymbols)
    {
      expire(_entries[symbol]);
    }
  }

  void expireAll() noexcept
  {
    for (Entry& entry : _entries)
    {
      expire(entry);
    }
  }

  void publish(SymbolId symbol, const PositionSnapshot& snap) noexcept
  {
    if (symbol >= kSymbols)
    {
      return;
    }
    Entry& entry = _entries[symbol];
    const uint64_t version = entry.version.load(std::memory_order_relaxed);
    if (isPublished(version))
    {
      return;
    }
    entry.position.store(snap.position.raw(), std::memory_order_release);
    entry.avgEntryPrice.store(snap.avgEntryPrice.value_or(Price{}).raw(), std::memory_order_release);
    entry.hasEntryPrice.store(snap.avgEntryPrice.has_value(), std::memory_order_release);
    entry.version.store(version + 1, std::memory_order_release);
  }

 private:
  struct alignas(32) Entry
  {
    std::atomic<uint64_t> version{0};  // odd: published
    std::atomic<int64_t> position{0};
    std::atomic<int64_t> avgEntryPrice{0};
    std::atomic<bool> hasEntryPrice{false};
  };

  static bool isPublished(uint64_t version) noexcept { return (version & 1) != 0; }

  static void expire(Entry& entry) noexcept
  {
    const uint64_t version = entry.version.load(std::memory_order_relaxed);
    if (isPublished(version))
    {
      entry.version.store(version + 1, std::memory_order_relaxed);
    }
  }

  std::array<Entry, kSymbols> _entries{};
};

}  // namespace lrvx
