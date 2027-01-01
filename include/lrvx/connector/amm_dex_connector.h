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
#include "lrvx/connector/abstract_exchange_connector.h"
#include "lrvx/connector/pool_quote_view.h"
#include "lrvx/util/c_locale_number.h"
#include "lrvx/util/int/u256.h"

#include <cstddef>
#include <memory_resource>
#include <string>
#include <vector>

namespace lrvx
{

// Reference connector that presents one token pair of an n-token AMM pool as an
// IExchangeConnector. It maps the curve's exact pricing into the same
// BookUpdateEvent and TradeEvent the rest of the engine consumes, so the DEX
// pieces compose into a working venue without the core knowing it is a pool.
//
// This is the single conversion boundary: the curve speaks native-wei u256, and
// the connector converts to the engine's Quantity / Price here, using the two
// tokens' decimals. The curve is borrowed and must outlive the connector.
//
// lrvx-side skeleton only. Sourcing curve state from a chain, signing swaps,
// mempool, gas, and MEV live in the downstream connector that wraps this.
class AmmDexConnector : public IExchangeConnector, public IPoolQuoteView
{
 public:
  // baseIdx / quoteIdx: the pair this connector presents (base priced in quote).
  // baseDecimals / quoteDecimals: the tokens' native decimals, for the wei ->
  // Quantity conversion. levels: synthetic book depth per side. levelSizeBaseWei:
  // base amount per bid level (native wei); the ask side steps quote by what
  // that amount of base sells for.
  AmmDexConnector(std::string name, SymbolId symbol, INTokenCurve& curve, std::size_t baseIdx,
                  std::size_t quoteIdx, unsigned baseDecimals, unsigned quoteDecimals, int levels,
                  u256 levelSizeBaseWei)
      : _name(std::move(name)),
        _symbol(symbol),
        _curve(&curve),
        _baseIdx(baseIdx),
        _quoteIdx(quoteIdx),
        _baseDec(baseDecimals),
        _quoteDec(quoteDecimals),
        _levels(levels),
        _levelSize(levelSizeBaseWei)
  {
  }

  std::string exchangeId() const override { return _name; }

  // Re-point at a new curve (same pair / decimals), for a driver that advances
  // pool state by swapping in a fresh curve per snapshot. The curve is borrowed
  // and must outlive its use.
  void setCurve(INTokenCurve& curve) { _curve = &curve; }

  // Publish a synthetic book from the curve's current state, stamped at tsNs.
  // Call after the caller mutates or re-points the curve.
  void republish(int64_t tsNs = 0) { publishBook(tsNs); }

  // Execute a swap against the curve, publish the trade, and republish the book.
  // baseForQuote=true sells base into the pool. amountIn is native wei of the
  // in-token.
  void onSwap(const u256& amountIn, bool baseForQuote, int64_t tsNs)
  {
    if (tsNs > 0)
    {
      _curve->setTime(static_cast<uint64_t>(tsNs / 1000000000));
    }
    const std::size_t i = baseForQuote ? _baseIdx : _quoteIdx;
    const std::size_t j = baseForQuote ? _quoteIdx : _baseIdx;
    const u256 out = _curve->applySwap(i, j, amountIn);

    const double base = baseForQuote ? toHuman(amountIn, _baseDec) : toHuman(out, _baseDec);
    const double quote = baseForQuote ? toHuman(out, _quoteDec) : toHuman(amountIn, _quoteDec);

    TradeEvent ev;
    ev.trade.symbol = _symbol;
    ev.trade.price = base > 0.0 ? Price::fromDouble(quote / base) : Price{};
    ev.trade.quantity = Quantity::fromDouble(base);
    ev.trade.isBuy = !baseForQuote;  // buying base = quote->base
    ev.trade.exchangeTsNs = static_cast<UnixNanos>(tsNs);
    emitTrade(ev);

    publishBook(tsNs);
  }

  // IPoolQuoteView: the exact curve at the current timeline point, for a DEX-native
  // strategy that wants the curve, not the synthesized book.
  u256 quoteOut(const u256& amountIn, bool baseForQuote) const override
  {
    const std::size_t i = baseForQuote ? _baseIdx : _quoteIdx;
    const std::size_t j = baseForQuote ? _quoteIdx : _baseIdx;
    return _curve->amountOut(i, j, amountIn);
  }
  const std::vector<u256>& reserves() const override { return _curve->balances(); }
  std::size_t baseIndex() const override { return _baseIdx; }
  std::size_t quoteIndex() const override { return _quoteIdx; }
  const INTokenCurve& curve() const override { return *_curve; }

 private:
  static double toHuman(const u256& wei, unsigned decimals)
  {
    return lrvx::util::stodC(wei.toDecimalString(decimals));
  }

  // Add a level to a side, joining it with an existing level of the same price.
  static void addLevel(std::pmr::vector<BookLevel>& side, Price price, Quantity qty)
  {
    for (BookLevel& level : side)
    {
      if (level.price.raw() == price.raw())
      {
        level.quantity += qty;
        return;
      }
    }
    side.emplace_back(price, qty);
  }

  // Synthesize a snapshot book from the curve. Bid level k is the quote that
  // selling levelSizeBaseWei of base on top of (k - 1) levels adds. Ask level k
  // is the base that buying one more equal quote step adds; the quote step is
  // what one levelSizeBaseWei of base sells for. Each level is priced on its
  // own, so the sum over any prefix is the curve's amountOut for that total.
  // A side ends when the curve has nothing more to give. Levels with the same
  // price are joined, so a side can have fewer levels than asked for.
  void publishBook(int64_t tsNs = 0)
  {
    if (_levels <= 0)
    {
      return;
    }
    const double levelQty = toHuman(_levelSize, _baseDec);

    BookUpdateEvent ev(std::pmr::new_delete_resource());
    ev.update.symbol = _symbol;
    ev.update.type = BookUpdateType::SNAPSHOT;
    ev.update.exchangeTsNs = static_cast<UnixNanos>(tsNs);
    ev.update.bids.reserve(static_cast<std::size_t>(_levels));
    ev.update.asks.reserve(static_cast<std::size_t>(_levels));

    u256 depth(0);
    u256 prevQuoteOut(0);
    for (int k = 0; k < _levels; ++k)
    {
      depth = depth + _levelSize;
      const u256 quoteOut = _curve->amountOut(_baseIdx, _quoteIdx, depth);
      if (!(prevQuoteOut < quoteOut))
      {
        break;
      }
      const double levelQuote = toHuman(quoteOut - prevQuoteOut, _quoteDec);
      prevQuoteOut = quoteOut;
      const Price price = Price::fromDouble(levelQty > 0.0 ? levelQuote / levelQty : 0.0);
      const Quantity qty = Quantity::fromDouble(levelQty);
      if (price.raw() <= 0 || qty.raw() <= 0)
      {
        break;
      }
      addLevel(ev.update.bids, price, qty);
    }

    const u256 quoteStep = _curve->amountOut(_baseIdx, _quoteIdx, _levelSize);
    const double stepQuote = toHuman(quoteStep, _quoteDec);
    u256 spent(0);
    u256 prevBaseOut(0);
    for (int k = 0; k < _levels && !quoteStep.isZero(); ++k)
    {
      spent = spent + quoteStep;
      const u256 baseOut = _curve->amountOut(_quoteIdx, _baseIdx, spent);
      if (!(prevBaseOut < baseOut))
      {
        break;
      }
      const double levelBase = toHuman(baseOut - prevBaseOut, _baseDec);
      prevBaseOut = baseOut;
      const Price price = Price::fromDouble(levelBase > 0.0 ? stepQuote / levelBase : 0.0);
      const Quantity qty = Quantity::fromDouble(levelBase);
      if (price.raw() <= 0 || qty.raw() <= 0)
      {
        break;
      }
      addLevel(ev.update.asks, price, qty);
    }

    if (ev.update.bids.empty() && ev.update.asks.empty())
    {
      return;
    }
    emitBookUpdate(ev);
  }

  std::string _name;
  SymbolId _symbol;
  INTokenCurve* _curve;
  std::size_t _baseIdx;
  std::size_t _quoteIdx;
  unsigned _baseDec;
  unsigned _quoteDec;
  int _levels;
  u256 _levelSize;
};

}  // namespace lrvx
