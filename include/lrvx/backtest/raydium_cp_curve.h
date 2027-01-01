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
#include "lrvx/util/int/u256.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace lrvx
{

// Raydium constant-product pool (CPMM) on Solana, exact in native-lamport integer
// math, transcribed from the program (CurveCalculator::swap_base_input). The core
// is the same constant product as the EVM forks -- out = net * outVault /
// (inVault + net), floored -- but the fee handling is Raydium's.
//
// The two balances are the swappable reserves: each vault's token balance minus
// its accumulated (protocol + fund + creator) fees, which is what the program
// feeds the curve (vault_amount_without_fee). Most of the trade fee belongs to
// the liquidity providers and stays in the pool; only the protocol share, the
// fund share and the creator fee are set aside. So the input reserve grows by
// the input minus those three, and the output reserve falls by the full
// swapped amount.
//
// Fees are rates over a 1e6 denominator (2500 = 0.25%). The fee on the input is
// removed as a ceil-div, and the price of the swap is the constant product on
// the input net of that whole fee. The creator fee has two on-chain modes:
//   - creatorFeeOnInput: the trade and creator rates are summed and removed from
//     the input in one ceil-div, which is then split:
//     creatorFee = floor(fee * creatorRate / (tradeRate + creatorRate)), and the
//     rest is the trade fee. The user receives the full swapped output.
//   - creator fee on output: only the trade rate is removed from the input; after
//     the swap a ceil-div creator fee is removed from the output, so the user
//     receives less than the pool releases. The reserve still falls by the full
//     swapped amount; the creator fee is set aside.
// A pool with no creator fee (the common case) is identical in both modes.
//
// The protocol and fund shares are floor(tradeFee * rate / 1e6) with the
// pool's AmmConfig rates, 120000 (12%) and 40000 (4%) by default.
class RaydiumCpCurve : public INTokenCurve
{
 public:
  static constexpr uint64_t kDefaultProtocolFeeRate = 120000;
  static constexpr uint64_t kDefaultFundFeeRate = 40000;

  RaydiumCpCurve(u256 vault0, u256 vault1, uint64_t tradeFeeRate, uint64_t creatorFeeRate = 0,
                 bool creatorFeeOnInput = true, uint64_t protocolFeeRate = kDefaultProtocolFeeRate,
                 uint64_t fundFeeRate = kDefaultFundFeeRate)
      : _b{vault0, vault1},
        _tradeFeeRate(tradeFeeRate),
        _creatorFeeRate(creatorFeeRate),
        _creatorFeeOnInput(creatorFeeOnInput),
        _protocolFeeRate(protocolFeeRate),
        _fundFeeRate(fundFeeRate)
  {
  }

  uint64_t tradeFeeRate() const { return _tradeFeeRate; }
  uint64_t creatorFeeRate() const { return _creatorFeeRate; }
  bool creatorFeeOnInput() const { return _creatorFeeOnInput; }
  // Shares of the trade fee set aside for the protocol and the fund, over 1e6.
  uint64_t protocolFeeRate() const { return _protocolFeeRate; }
  uint64_t fundFeeRate() const { return _fundFeeRate; }

  std::size_t tokenCount() const override { return 2; }
  const std::vector<u256>& balances() const override { return _b; }

  // What the user receives.
  u256 amountOut(std::size_t i, std::size_t j, const u256& amountIn) const override
  {
    return swap(i, j, amountIn).userOut;
  }

  u256 applySwap(std::size_t i, std::size_t j, const u256& amountIn) override
  {
    const Swap s = swap(i, j, amountIn);
    if (!s.netIn.isZero())  // the input reserve keeps the LP share of the fee
    {
      _b[i] = _b[i] + (amountIn - setAside(amountIn - s.netIn));
    }
    _b[j] = _b[j] - s.poolOut;  // output reserve falls by the full swapped amount
    return s.userOut;
  }

  std::unique_ptr<INTokenCurve> clone() const override
  {
    return std::make_unique<RaydiumCpCurve>(*this);
  }

 private:
  struct Swap
  {
    u256 netIn;    // input net of the whole fee, what the price sees
    u256 poolOut;  // amount the output reserve releases
    u256 userOut;  // amount the user receives (poolOut minus any on-output creator fee)
  };

  Swap swap(std::size_t i, std::size_t j, const u256& amountIn) const
  {
    if (amountIn.isZero() || _b[i].isZero() || _b[j].isZero())
    {
      return {u256(0), u256(0), u256(0)};
    }

    const uint64_t inputRate = _creatorFeeOnInput ? _tradeFeeRate + _creatorFeeRate : _tradeFeeRate;
    const u256 inputFee = ceilFee(amountIn, inputRate);
    if (inputFee >= amountIn)
    {
      return {u256(0), u256(0), u256(0)};
    }
    const u256 netIn = amountIn - inputFee;

    // mulDiv carries the full 512-bit intermediate: netIn * _b[j] alone can
    // exceed 256 bits well before the vaults hit realistic sizes (u64
    // lamports), and a plain operator* would wrap mod 2^256 silently in a
    // release build (see u256.h) instead of producing the actual quotient.
    const u256 poolOut = mulDiv(netIn, _b[j], _b[i] + netIn);  // floor, the constant product

    u256 userOut = poolOut;
    if (!_creatorFeeOnInput)
    {
      userOut = poolOut - ceilFee(poolOut, _creatorFeeRate);  // creator fee taken on output
    }
    return {netIn, poolOut, userOut};
  }

  // The part of the input fee that leaves the input reserve. It is split as
  // the program does (fees.rs): with the creator fee on the input, the
  // creator's part first, the rest is the trade fee. The protocol and fund
  // shares of the trade fee leave the reserve; the rest of it stays with the
  // liquidity providers. Only applySwap needs this, so a quote does not pay
  // for it.
  u256 setAside(const u256& inputFee) const
  {
    u256 creatorFee(0);
    u256 tradeFee = inputFee;
    if (_creatorFeeOnInput && _creatorFeeRate != 0)
    {
      creatorFee = mulDiv(inputFee, u256(_creatorFeeRate), u256(_tradeFeeRate + _creatorFeeRate));
      tradeFee = inputFee - creatorFee;
    }
    const u256 denom = u256::pow10(6);
    return creatorFee + mulDiv(tradeFee, u256(_protocolFeeRate), denom) +
           mulDiv(tradeFee, u256(_fundFeeRate), denom);
  }

  // ceil(amount * rate / 1e6), the program's ceil_div.
  static u256 ceilFee(const u256& amount, uint64_t rate)
  {
    if (rate == 0)
    {
      return u256(0);
    }
    const u256 denom = u256::pow10(6);
    return (amount * u256(rate) + denom - u256(1)) / denom;
  }

  std::vector<u256> _b;
  uint64_t _tradeFeeRate;
  uint64_t _creatorFeeRate;
  bool _creatorFeeOnInput;
  uint64_t _protocolFeeRate;
  uint64_t _fundFeeRate;
};

}  // namespace lrvx
