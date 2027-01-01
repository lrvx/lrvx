/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include "lrvx/backtest/ntoken_curve.h"
#include "lrvx/connector/amm_dex_connector.h"
#include "lrvx/util/int/u256.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace lrvx
{

// Drives a live pool through the same SwapDelta stream a recorded tape uses, but with
// the concerns a historical replay ignores: a chain can roll back (an EVM reorg, an
// unfinalised Solana slot), so a swap is optimistic until its block is finalised.
//
// The feed keeps a finalised curve (the last irreversible state) and a buffer of
// optimistic swaps applied on top. A reorg drops the optimistic swaps above the
// rolled-back height and rebuilds the working curve from the finalised one -- the
// curve state can never be corrupted by a block that did not stick. Finalising folds
// the now-irreversible swaps into the finalised curve, so they survive any later
// reorg. With no reorg, the working curve is exactly what the tape replay produces
// from the same deltas, so a strategy sees an identical book live and from a tape.
class ReorgSafePoolFeed
{
 public:
  // initial is the finalised state at the start (a checkpoint read from chain).
  ReorgSafePoolFeed(AmmDexConnector& connector, std::unique_ptr<INTokenCurve> initial)
      : _conn(connector), _finalized(std::move(initial)), _working(_finalized->clone())
  {
    _conn.setCurve(*_working);
  }

  // A swap observed at chain height (block number / slot). Applied to the working
  // curve immediately (the live book moves), and buffered until its height finalises.
  void onSwap(uint64_t height, bool baseForQuote, const u256& amountIn, int64_t tsNs = 0)
  {
    _pending.push_back({height, baseForQuote, amountIn, tsNs});
    _lastHeight = height;
    _lastTsNs = tsNs;
    _conn.onSwap(amountIn, baseForQuote, tsNs);
  }

  // Everything at or below height is irreversible: fold those swaps into the
  // finalised curve and drop them from the optimistic buffer. The working curve is
  // unchanged (it already has them).
  void finalize(uint64_t height)
  {
    std::vector<PendingSwap> stillPending;
    stillPending.reserve(_pending.size());
    for (const PendingSwap& s : _pending)
    {
      if (s.height <= height)
      {
        apply(*_finalized, s);
      }
      else
      {
        stillPending.push_back(s);
      }
    }
    _pending = std::move(stillPending);
    _finalizedHeight = height;
  }

  // Roll back to height: discard the optimistic swaps above it (the blocks that did
  // not stick) and rebuild the working curve from the finalised one. Finalised swaps
  // are not in the buffer, so they are never rolled back.
  //
  // The strategy gets one book from the rebuilt pool and no trades: it has already seen
  // the trades of the swaps that remain. The book has the time tsNs, or without it the
  // time of the last swap the feed has seen. A reorg that removes no swap publishes nothing.
  void reorg(uint64_t height, std::optional<int64_t> tsNs = std::nullopt)
  {
    std::vector<PendingSwap> survivors;
    survivors.reserve(_pending.size());
    for (const PendingSwap& s : _pending)
    {
      if (s.height <= height)
      {
        survivors.push_back(s);
      }
    }
    if (survivors.size() == _pending.size())
    {
      return;
    }
    _pending = std::move(survivors);
    rebuildWorking();
    _conn.republish(tsNs.value_or(_lastTsNs));
  }

  const INTokenCurve* curve() const { return _working.get(); }
  std::size_t pendingCount() const { return _pending.size(); }
  uint64_t finalizedHeight() const { return _finalizedHeight; }
  uint64_t lastHeight() const { return _lastHeight; }

 private:
  struct PendingSwap
  {
    uint64_t height;
    bool baseForQuote;
    u256 amountIn;
    int64_t tsNs{0};
  };

  void apply(INTokenCurve& curve, const PendingSwap& s) const
  {
    if (s.tsNs > 0)
    {
      curve.setTime(static_cast<uint64_t>(s.tsNs / 1000000000));
    }
    const std::size_t i = s.baseForQuote ? _conn.baseIndex() : _conn.quoteIndex();
    const std::size_t j = s.baseForQuote ? _conn.quoteIndex() : _conn.baseIndex();
    curve.applySwap(i, j, s.amountIn);
  }

  // Straight on the curve, not through the connector, which would publish every swap again.
  void rebuildWorking()
  {
    _working = _finalized->clone();
    for (const PendingSwap& s : _pending)
    {
      apply(*_working, s);
    }
    _conn.setCurve(*_working);
  }

  AmmDexConnector& _conn;
  std::unique_ptr<INTokenCurve> _finalized;
  std::unique_ptr<INTokenCurve> _working;
  std::vector<PendingSwap> _pending;
  uint64_t _finalizedHeight{0};
  uint64_t _lastHeight{0};
  int64_t _lastTsNs{0};
};

}  // namespace lrvx
