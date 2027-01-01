/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for
 * full license information.
 */

#pragma once

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include "dex_amount_bindings.h"

#include "lrvx/backtest/concentrated_liquidity_curve.h"
#include "lrvx/backtest/constant_product_curve.h"
#include "lrvx/backtest/ntoken_curve.h"
#include "lrvx/backtest/raydium_cp_curve.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lrvx
{

namespace py = pybind11;

// AmmCurve -- the exact AMM pool curve (INTokenCurve) for Python. Amounts are plain
// `int` (the u256 boundary, lossless to 2^256 - 1). Construct per venue with the
// pool's parameters, then price a swap exactly:
//
//   pool = AmmCurve.constant_product(r0, r1, 997, 1000)
//   out  = pool.amount_out(0, 1, 10**18)   # token0 in -> token1 out, to the wei
//
// amount_out does not move the pool; apply_swap moves it and returns the output.
// Both raise IndexError for a token number the pool does not have and ValueError for
// a token into itself. A fee no pool can charge is refused with a ValueError.
class PyAmmCurve
{
 public:
  explicit PyAmmCurve(std::unique_ptr<lrvx::INTokenCurve> c) : _c(std::move(c)) {}

  static PyAmmCurve constantProduct(const py::int_& reserve0, const py::int_& reserve1,
                                    uint64_t feeNum, uint64_t feeDen)
  {
    if (feeNum == 0 || feeNum > feeDen)
    {
      throw py::value_error("constant_product: fee_num is " + std::to_string(feeNum) +
                            " and fee_den is " + std::to_string(feeDen) +
                            "; the part of the input the pool prices needs 0 < fee_num <= fee_den");
    }
    return PyAmmCurve(std::make_unique<lrvx::ConstantProductCurve>(
        toU256(reserve0), toU256(reserve1), feeNum, feeDen));
  }

  static PyAmmCurve raydiumCp(const py::int_& reserve0, const py::int_& reserve1,
                              uint64_t tradeFeeRate, uint64_t creatorFeeRate, bool creatorFeeOnInput,
                              uint64_t protocolFeeRate, uint64_t fundFeeRate)
  {
    // Shares of the trade fee, over 1e6: together at most all of it.
    if (protocolFeeRate > 1000000 || fundFeeRate > 1000000 ||
        protocolFeeRate + fundFeeRate > 1000000)
    {
      throw py::value_error("raydium_cp: protocol_fee_rate is " + std::to_string(protocolFeeRate) +
                            " and fund_fee_rate is " + std::to_string(fundFeeRate) +
                            "; they are millionths of the trade fee and together at most 1000000");
    }
    requireBelowOne("raydium_cp", "trade_fee_rate", tradeFeeRate);
    requireBelowOne("raydium_cp", "creator_fee_rate", creatorFeeRate);
    if (creatorFeeOnInput)
    {
      requireBelowOne("raydium_cp", "trade_fee_rate + creator_fee_rate",
                      tradeFeeRate + creatorFeeRate);
    }
    return PyAmmCurve(std::make_unique<lrvx::RaydiumCpCurve>(
        toU256(reserve0), toU256(reserve1), tradeFeeRate, creatorFeeRate, creatorFeeOnInput,
        protocolFeeRate, fundFeeRate));
  }

  // ticks: a list of (sqrt_ratio: int, liquidity_net: int) for the initialized ticks,
  // empty for an in-range swap that crosses none.
  static PyAmmCurve uniswapV3(const py::int_& sqrtPriceX96, const py::int_& liquidity,
                              uint32_t feePips, const py::list& ticks)
  {
    requireBelowOne("uniswap_v3", "fee_pips", feePips);
    const lrvx::u256 sqrtPrice = toU256(sqrtPriceX96);
    if (sqrtPrice.isZero())
    {
      throw py::value_error("uniswap_v3: sqrt_price_x96 is 0; a pool with a price has it above 0");
    }
    std::vector<lrvx::ClTick> ts;
    ts.reserve(ticks.size());
    for (const py::handle& t : ticks)
    {
      auto pair = t.cast<std::pair<py::int_, py::int_>>();
      ts.push_back({toU256(pair.first), toI256(pair.second)});
    }
    return PyAmmCurve(std::make_unique<lrvx::ConcentratedLiquidityCurve>(
        sqrtPrice, toU256(liquidity), feePips, std::move(ts)));
  }

  std::size_t tokenCount() const { return _c->tokenCount(); }

  py::int_ amountOut(std::size_t i, std::size_t j, const py::int_& amountIn) const
  {
    requirePair("amount_out", i, j);
    return fromU256(_c->amountOut(i, j, toU256(amountIn)));
  }

  py::int_ applySwap(std::size_t i, std::size_t j, const py::int_& amountIn)
  {
    requirePair("apply_swap", i, j);
    return fromU256(_c->applySwap(i, j, toU256(amountIn)));
  }

  py::list balances() const
  {
    py::list out;
    for (const lrvx::u256& b : _c->balances())
    {
      out.append(fromU256(b));
    }
    return out;
  }

  PyAmmCurve clone() const { return PyAmmCurve(_c->clone()); }

  // Concentrated-liquidity state, or None for a non-CLMM pool (constant-product,
  // Raydium CP). The comfort layer derives price / tick from these.
  std::optional<py::int_> sqrtPrice() const
  {
    const auto* cl = dynamic_cast<const lrvx::ConcentratedLiquidityCurve*>(_c.get());
    if (cl == nullptr)
    {
      return std::nullopt;
    }
    return fromU256(cl->sqrtPrice());
  }
  std::optional<py::int_> liquidity() const
  {
    const auto* cl = dynamic_cast<const lrvx::ConcentratedLiquidityCurve*>(_c.get());
    if (cl == nullptr)
    {
      return std::nullopt;
    }
    return fromU256(cl->liquidity());
  }

 private:
  // The curves index their balances with these and check nothing, since they run in
  // hot loops: INTokenCurve leaves it to the caller.
  void requirePair(const char* function, std::size_t i, std::size_t j) const
  {
    const std::size_t n = _c->tokenCount();
    for (const std::size_t token : {i, j})
    {
      if (token >= n)
      {
        throw py::index_error(std::string(function) + ": token number " + std::to_string(token) +
                              " is out of range; the pool has " + std::to_string(n) + " tokens");
      }
    }
    if (i == j)
    {
      throw py::value_error(std::string(function) + ": i and j are both " + std::to_string(i) +
                            "; a swap needs two different tokens of the " + std::to_string(n) +
                            " in the pool");
    }
  }

  // A fee rate over a denominator of 1e6, below 100%.
  static void requireBelowOne(const char* function, const char* name, uint64_t rate)
  {
    if (rate >= 1000000)
    {
      throw py::value_error(std::string(function) + ": " + name + " is " + std::to_string(rate) +
                            "; it takes millionths of the amount and has to be below 1000000");
    }
  }

  static lrvx::u256 toU256(const py::int_& v) { return lrvx::u256::fromDec(decimalFromInt(v)); }
  static lrvx::i256 toI256(const py::int_& v) { return lrvx::i256::fromDec(decimalFromInt(v)); }
  static py::int_ fromU256(const lrvx::u256& v) { return intFromDecimal(v.toDec()); }

  std::unique_ptr<lrvx::INTokenCurve> _c;
};

inline void bindAmmCurve(py::module_& m)
{
  py::class_<PyAmmCurve>(m, "AmmCurve")
      .def_static("constant_product", &PyAmmCurve::constantProduct, py::arg("reserve0"),
                  py::arg("reserve1"), py::arg("fee_num") = 997, py::arg("fee_den") = 1000)
      .def_static("raydium_cp", &PyAmmCurve::raydiumCp, py::arg("reserve0"), py::arg("reserve1"),
                  py::arg("trade_fee_rate"), py::arg("creator_fee_rate") = 0,
                  py::arg("creator_fee_on_input") = true,
                  py::arg("protocol_fee_rate") = lrvx::RaydiumCpCurve::kDefaultProtocolFeeRate,
                  py::arg("fund_fee_rate") = lrvx::RaydiumCpCurve::kDefaultFundFeeRate)
      .def_static("uniswap_v3", &PyAmmCurve::uniswapV3, py::arg("sqrt_price_x96"),
                  py::arg("liquidity"), py::arg("fee_pips"), py::arg("ticks") = py::list())
      .def("token_count", &PyAmmCurve::tokenCount)
      .def("amount_out", &PyAmmCurve::amountOut, py::arg("i"), py::arg("j"), py::arg("amount_in"))
      .def("apply_swap", &PyAmmCurve::applySwap, py::arg("i"), py::arg("j"), py::arg("amount_in"))
      .def("balances", &PyAmmCurve::balances)
      .def("sqrt_price", &PyAmmCurve::sqrtPrice)
      .def("liquidity", &PyAmmCurve::liquidity)
      .def("clone", &PyAmmCurve::clone);
}

}  // namespace lrvx
