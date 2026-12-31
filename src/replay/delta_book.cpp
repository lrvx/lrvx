/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 */

#include "lrvx/replay/delta_book.h"

#include <algorithm>

namespace lrvx::replay
{

DeltaBookEncoder::DeltaBookEncoder(uint32_t anchor_every) : _anchor_every(anchor_every) {}

void DeltaBookEncoder::reset(uint32_t symbol_id) { _state.erase(symbol_id); }
void DeltaBookEncoder::resetAll() { _state.clear(); }

void DeltaBookEncoder::applySide(std::map<int64_t, int64_t>& state,
                                 const std::vector<BookLevel>& levels)
{
  state.clear();
  for (const auto& l : levels)
  {
    if (l.qty_raw > 0)
    {
      state[l.price_raw] = l.qty_raw;
    }
  }
}

std::vector<BookLevel> DeltaBookEncoder::diffSide(const std::map<int64_t, int64_t>& prev,
                                                  const std::vector<BookLevel>& current)
{
  std::map<int64_t, int64_t> cur_map;
  for (const auto& l : current)
  {
    if (l.qty_raw > 0)
    {
      cur_map[l.price_raw] = l.qty_raw;
    }
  }

  std::vector<BookLevel> out;
  // Removed prices: present in prev, absent in cur.
  for (const auto& [price, _] : prev)
  {
    if (cur_map.find(price) == cur_map.end())
    {
      BookLevel l{};
      l.price_raw = price;
      l.qty_raw = 0;
      out.push_back(l);
    }
  }
  // Added or changed prices.
  for (const auto& [price, qty] : cur_map)
  {
    auto it = prev.find(price);
    if (it == prev.end() || it->second != qty)
    {
      BookLevel l{};
      l.price_raw = price;
      l.qty_raw = qty;
      out.push_back(l);
    }
  }
  return out;
}

DeltaBookEncoder::Output DeltaBookEncoder::encode(uint32_t symbol_id,
                                                  const std::vector<BookLevel>& bids,
                                                  const std::vector<BookLevel>& asks)
{
  auto& state = _state[symbol_id];

  const bool first = state.bid_levels.empty() && state.ask_levels.empty();
  const bool due_anchor = (_anchor_every == 0) ||
                          (state.since_anchor + 1 >= _anchor_every);

  Output out;
  if (first || due_anchor)
  {
    out.is_delta = false;
    out.bids = bids;
    out.asks = asks;
    applySide(state.bid_levels, bids);
    applySide(state.ask_levels, asks);
    state.since_anchor = 0;
    return out;
  }

  out.is_delta = true;
  out.bids = diffSide(state.bid_levels, bids);
  out.asks = diffSide(state.ask_levels, asks);
  applySide(state.bid_levels, bids);
  applySide(state.ask_levels, asks);
  state.since_anchor += 1;
  return out;
}

// ── Replayer ─────────────────────────────────────────────────────

namespace
{

// Bids from the highest price, asks from the lowest.
bool comesBefore(bool bids, int64_t a, int64_t b) { return bids ? a > b : a < b; }

BookLevel levelAt(int64_t price, int64_t qty)
{
  BookLevel level{};
  level.price_raw = price;
  level.qty_raw = qty;
  return level;
}

void replaceSide(std::vector<BookLevel>& side, std::span<const BookLevel> levels, bool bids)
{
  if (side.size() < levels.size())
  {
    side.resize(levels.size());
  }
  size_t count = 0;
  bool inOrder = true;
  for (const BookLevel& level : levels)
  {
    if (level.qty_raw <= 0)
    {
      continue;
    }
    inOrder =
        inOrder && (count == 0 || comesBefore(bids, side[count - 1].price_raw, level.price_raw));
    side[count++] = levelAt(level.price_raw, level.qty_raw);
  }
  side.resize(count);
  if (inOrder)
  {
    return;
  }
  std::stable_sort(side.begin(), side.end(), [bids](const BookLevel& a, const BookLevel& b)
                   { return comesBefore(bids, a.price_raw, b.price_raw); });
  // A price that is listed twice has the quantity listed last.
  size_t kept = 0;
  for (const BookLevel& level : side)
  {
    if (kept > 0 && side[kept - 1].price_raw == level.price_raw)
    {
      side[kept - 1] = level;
    }
    else
    {
      side[kept++] = level;
    }
  }
  side.resize(kept);
}

void mergeSide(std::vector<BookLevel>& side, std::span<const BookLevel> changes, bool bids)
{
  for (const BookLevel& change : changes)
  {
    const auto at = std::lower_bound(side.begin(), side.end(), change.price_raw,
                                     [bids](const BookLevel& level, int64_t price)
                                     { return comesBefore(bids, level.price_raw, price); });
    const bool listed = at != side.end() && at->price_raw == change.price_raw;
    if (change.qty_raw <= 0)
    {
      if (listed)
      {
        side.erase(at);
      }
    }
    else if (listed)
    {
      at->qty_raw = change.qty_raw;
    }
    else
    {
      side.insert(at, levelAt(change.price_raw, change.qty_raw));
    }
  }
}

}  // namespace

const DeltaBookReplayer::Snapshot& DeltaBookReplayer::update(uint8_t type, uint32_t symbol_id,
                                                             std::span<const BookLevel> bids,
                                                             std::span<const BookLevel> asks)
{
  Snapshot& book = _books[symbol_id];
  if (type == 0)
  {
    book.anchored = true;
    replaceSide(book.bids, bids, /*bids=*/true);
    replaceSide(book.asks, asks, /*bids=*/false);
  }
  else if (book.anchored)
  {
    mergeSide(book.bids, bids, /*bids=*/true);
    mergeSide(book.asks, asks, /*bids=*/false);
  }
  // A delta with nothing to merge into leaves the book empty and unanchored.
  // Reporting its own levels as the book would hand the caller a fabricated
  // snapshot: every level that existed before the entry point is missing, and
  // nothing in the result says so.
  return book;
}

DeltaBookReplayer::Snapshot DeltaBookReplayer::apply(uint8_t type, uint32_t symbol_id,
                                                     const std::vector<BookLevel>& bids,
                                                     const std::vector<BookLevel>& asks)
{
  return update(type, symbol_id, bids, asks);
}

bool DeltaBookReplayer::anchored(uint32_t symbol_id) const
{
  auto it = _books.find(symbol_id);
  return it != _books.end() && it->second.anchored;
}

void DeltaBookReplayer::reset(uint32_t symbol_id) { _books.erase(symbol_id); }
void DeltaBookReplayer::resetAll() { _books.clear(); }

}  // namespace lrvx::replay
