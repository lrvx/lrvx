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

#include <cstdint>
#include <tuple>
#include <vector>

#include "lrvx/common.h"
#include "lrvx/pricing/american.h"
#include "lrvx/pricing/black_scholes.h"
#include "lrvx/pricing/carry.h"
#include "lrvx/pricing/greeks.h"
#include "lrvx/pricing/svi.h"
#include "lrvx/pricing/vol_cone.h"

namespace py = pybind11;

// Option pricing primitives (lrvx::pricing). Pure functions, exposed as
// top-level module functions like the batch indicators (adf, hurst_dfa).
//
// Cost-of-carry convention b: b=r (stock), b=r-q (dividend), b=0 (future/
// Black-76), b=r-rf (FX). Crypto (Deribit) options are European priced off the
// forward, so rate=carry=0 is the default.
inline void bindPricing(py::module_& m)
{
  if (!py::hasattr(m, "OptionType"))
  {
    py::enum_<lrvx::OptionType>(m, "OptionType")
        .value("CALL", lrvx::OptionType::CALL)
        .value("PUT", lrvx::OptionType::PUT);
  }

  m.def(
      "bs_price",
      [](lrvx::OptionType type, double spot, double strike, double t, double vol, double rate,
         double carry) -> double
      { return lrvx::pricing::bsPrice(type, spot, strike, t, rate, carry, vol); },
      py::arg("option_type"), py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"),
      py::arg("rate") = 0.0, py::arg("carry") = 0.0,
      "Generalized Black-Scholes-Merton price. t in years; rate=discount r; "
      "carry=cost-of-carry b (0 for crypto/Black-76). Returns discounted "
      "intrinsic for expired or zero-vol inputs.");

  m.def(
      "bs_vega",
      [](double spot, double strike, double t, double vol, double rate, double carry) -> double
      { return lrvx::pricing::bsVega(spot, strike, t, rate, carry, vol); },
      py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"), py::arg("rate") = 0.0,
      py::arg("carry") = 0.0, "Black-Scholes vega (call/put identical).");

  m.def(
      "implied_vol",
      [](lrvx::OptionType type, double price, double spot, double strike, double t, double rate,
         double carry) -> py::dict
      {
        const auto r = lrvx::pricing::impliedVol(type, price, spot, strike, t, rate, carry);
        py::dict d;
        d["vol"] = r.vol;
        d["converged"] = r.converged;
        d["iterations"] = r.iterations;
        return d;
      },
      py::arg("option_type"), py::arg("price"), py::arg("spot"), py::arg("strike"), py::arg("t"),
      py::arg("rate") = 0.0, py::arg("carry") = 0.0,
      "Implied volatility from an option price via Newton-Raphson with bracketed "
      "bisection fallback. Returns dict(vol, converged, iterations); vol is NaN "
      "and converged False when the price violates no-arbitrage bounds, or when it "
      "does not depend on the volatility and many volatilities fit it.");

  m.def(
      "forward_price",
      [](double spot, double t, double carry) -> double
      { return lrvx::pricing::forwardPrice(spot, t, carry); },
      py::arg("spot"), py::arg("t"), py::arg("carry"),
      "Forward price spot * exp(carry * t).");

  m.def(
      "binomial_price",
      [](lrvx::OptionType type, double spot, double strike, double t, double vol, double rate,
         double carry, int steps, bool american) -> double
      {
        return lrvx::pricing::binomialPrice(type, spot, strike, t, rate, carry, vol, steps,
                                            american);
      },
      py::arg("option_type"), py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"),
      py::arg("rate") = 0.0, py::arg("carry") = 0.0, py::arg("steps") = 200,
      py::arg("american") = true,
      "Cox-Ross-Rubinstein binomial price. american=True checks early exercise at "
      "every node (American premium); american=False is a European lattice that "
      "converges to bs_price as steps grows.");

  m.def(
      "baw_price",
      [](lrvx::OptionType type, double spot, double strike, double t, double vol, double rate,
         double carry) -> double
      { return lrvx::pricing::bawPrice(type, spot, strike, t, rate, carry, vol); },
      py::arg("option_type"), py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"),
      py::arg("rate") = 0.0, py::arg("carry") = 0.0,
      "Barone-Adesi-Whaley American price: European value plus a closed-form "
      "early-exercise premium. Cheaper than a fine tree, so preferred for greeks "
      "via finite differences. Returns the European price for calls with carry >= rate "
      "and carry >= 0 and for puts with rate <= 0 and carry <= 0. Calls with carry == "
      "rate < 0 use the usual formula. Calls with rate < carry < 0 and puts with "
      "rate < 0 < carry can have two exercise boundaries. Here the result is only "
      "a lower bound, the larger of the European price and intrinsic value. Use "
      "binomial_price to model both boundaries.");

  m.def(
      "greeks",
      [](lrvx::OptionType type, double spot, double strike, double t, double vol, double rate,
         double carry) -> py::dict
      {
        const auto g = lrvx::pricing::greeks(type, spot, strike, t, rate, carry, vol);
        py::dict d;
        d["delta"] = g.delta;
        d["gamma"] = g.gamma;
        d["vega"] = g.vega;
        d["theta"] = g.theta;  // per year
        d["rho"] = g.rho;      // b-fixed dV/dr
        return d;
      },
      py::arg("option_type"), py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"),
      py::arg("rate") = 0.0, py::arg("carry") = 0.0,
      "First-order greeks dict(delta, gamma, vega, theta, rho). theta is per year "
      "(divide by 365 for per-day); rho is the b-fixed partial dV/dr. carry=b "
      "(0 for crypto).");

  m.def(
      "second_order_greeks",
      [](lrvx::OptionType type, double spot, double strike, double t, double vol, double rate,
         double carry) -> py::dict
      {
        const auto s = lrvx::pricing::secondOrderGreeks(type, spot, strike, t, rate, carry, vol);
        py::dict d;
        d["vanna"] = s.vanna;  // d(delta)/d(vol)
        d["volga"] = s.volga;  // d(vega)/d(vol)
        d["charm"] = s.charm;  // d(delta)/d(time), per year
        return d;
      },
      py::arg("option_type"), py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"),
      py::arg("rate") = 0.0, py::arg("carry") = 0.0,
      "Second-order greeks dict(vanna, volga, charm) for vol traders. vanna = "
      "d(delta)/d(vol), volga = d(vega)/d(vol), charm = d(delta)/d(time) per year.");

  // ── Cost-of-carry generalization (crypto + TradFi) ──────────────────────
  m.def(
      "cost_of_carry",
      [](double rate, double dividend_yield, double borrow_rate) -> double
      { return lrvx::pricing::costOfCarry(rate, dividend_yield, borrow_rate); },
      py::arg("rate"), py::arg("dividend_yield") = 0.0, py::arg("borrow_rate") = 0.0,
      "Cost-of-carry b = rate - dividend_yield - borrow_rate. Crypto/Black-76 "
      "pass all zero; equity nets the financing pieces; FX passes the foreign "
      "rate as dividend_yield.");

  m.def(
      "bs_price_discrete_dividends",
      [](lrvx::OptionType type, double spot, double strike, double t, double vol, double rate,
         const std::vector<std::tuple<double, double>>& dividends) -> double
      {
        std::vector<lrvx::pricing::Dividend> divs;
        divs.reserve(dividends.size());
        for (const auto& d : dividends)
        {
          divs.push_back({std::get<0>(d), std::get<1>(d)});
        }
        return lrvx::pricing::bsPriceDiscreteDividends(type, spot, strike, t, rate, vol, divs);
      },
      py::arg("option_type"), py::arg("spot"), py::arg("strike"), py::arg("t"), py::arg("vol"),
      py::arg("rate"), py::arg("dividends"),
      "European price on a stock paying discrete cash dividends (escrowed model). "
      "dividends is a list of (t_years, amount) paid before expiry; their present "
      "value is subtracted from spot. A dividend lowers a call and lifts a put.");

  // ── SVI implied-volatility surface ──────────────────────────────────────
  m.def(
      "calibrate_svi",
      [](const std::vector<double>& k, const std::vector<double>& w) -> py::dict
      {
        const auto p = lrvx::pricing::calibrateSVI(k, w);
        py::dict d;
        d["a"] = p.a;
        d["b"] = p.b;
        d["rho"] = p.rho;
        d["m"] = p.m;
        d["sigma"] = p.sigma;
        return d;
      },
      py::arg("log_moneyness"), py::arg("total_variance"),
      "Calibrate a raw-SVI slice to observed (log-moneyness, total-variance) "
      "points by least squares. Needs >= 5 points. Returns dict(a, b, rho, m, "
      "sigma). Total variance is iv**2 * t.");

  if (!py::hasattr(m, "VolSurface"))
  {
    py::class_<lrvx::pricing::VolSurface>(m, "VolSurface",
                                          "SVI implied-volatility surface: a term structure of "
                                          "calibrated slices that interpolates vol in total-variance "
                                          "space. Mark a backtest to this instead of a flat vol.")
        .def(py::init<>())
        .def(
            "add_slice",
            [](lrvx::pricing::VolSurface& s, double t, double a, double b, double rho, double mm,
               double sigma)
            { s.addSlice(t, lrvx::pricing::SVIParams{a, b, rho, mm, sigma}); },
            py::arg("t"), py::arg("a"), py::arg("b"), py::arg("rho"), py::arg("m"), py::arg("sigma"),
            "Add a calibrated SVI slice at expiry t (years). ValueError unless t > 0, "
            "b >= 0, -1 < rho < 1, sigma > 0 and the total variance is non-negative at "
            "every strike.")
        .def("implied_vol", &lrvx::pricing::VolSurface::impliedVol, py::arg("log_moneyness"),
             py::arg("t"), "Black-Scholes implied vol at (log-moneyness, expiry).")
        .def("total_variance", &lrvx::pricing::VolSurface::totalVariance, py::arg("log_moneyness"),
             py::arg("t"), "Total implied variance at (log-moneyness, expiry).")
        .def("is_calendar_free", &lrvx::pricing::VolSurface::isCalendarFree,
             py::arg("k_lo") = -1.5, py::arg("k_hi") = 1.5, py::arg("samples") = 50,
             "True when total variance is non-decreasing in time (no calendar arbitrage).")
        .def("slice_count", &lrvx::pricing::VolSurface::sliceCount);
  }

  m.def(
      "build_surface_as_of",
      [](const std::vector<std::tuple<int64_t, double, double, double>>& quotes,
         int64_t asof_ns, int64_t window_ns) -> lrvx::pricing::VolSurface
      {
        std::vector<lrvx::pricing::DatedVolQuote> dq;
        dq.reserve(quotes.size());
        for (const auto& q : quotes)
        {
          dq.push_back({std::get<0>(q), std::get<1>(q), std::get<2>(q), std::get<3>(q)});
        }
        return lrvx::pricing::buildSurfaceAsOf(dq, asof_ns, window_ns);
      },
      py::arg("quotes"), py::arg("asof_ns"), py::kw_only(), py::arg("window_ns"),
      "Build the VolSurface as it was at asof_ns from (ts_ns, t, log_moneyness, iv) "
      "quotes: no quote stamped later is used, and none stamped more than window_ns "
      "before the newest one that is. window_ns is the time one pass over the option "
      "chain takes, 0 when a snapshot has a single timestamp. t is years of 365 days "
      "from ts_ns; the slices count from asof_ns. Expiries with < 5 strikes are "
      "skipped.");

  // ── Volatility cone (realized vs implied) ───────────────────────────────
  m.def(
      "realized_vol",
      [](const std::vector<double>& returns, double periods_per_year) -> double
      { return lrvx::pricing::realizedVol(returns, periods_per_year); },
      py::arg("returns"), py::arg("periods_per_year"),
      "Annualized realized vol from log returns: sample stdev * sqrt(periods_per_year).");

  m.def(
      "vol_cone",
      [](const std::vector<double>& prices, const std::vector<size_t>& horizons,
         double periods_per_year) -> py::list
      {
        const auto cone = lrvx::pricing::volCone(prices, horizons, periods_per_year);
        py::list out;
        for (const auto& c : cone)
        {
          py::dict d;
          d["horizon"] = c.horizon;
          d["min"] = c.min;
          d["p25"] = c.p25;
          d["p50"] = c.p50;
          d["p75"] = c.p75;
          d["max"] = c.max;
          d["samples"] = c.samples;
          out.append(d);
        }
        return out;
      },
      py::arg("prices"), py::arg("horizons"), py::arg("periods_per_year"),
      "Realized-vol cone from a price series: for each horizon (in return "
      "periods) slide a window, annualize realized vol, and report a dict(horizon, "
      "min, p25, p50, p75, max, samples). periods_per_year is 252 (equity) or 365 "
      "(crypto).");

  m.def(
      "implied_percentile_in_cone",
      [](const std::vector<double>& realized_samples, double implied_vol) -> double
      { return lrvx::pricing::impliedPercentileInCone(realized_samples, implied_vol); },
      py::arg("realized_samples"), py::arg("implied_vol"),
      "Fraction of realized-vol samples at or below implied_vol (0..1). High = "
      "options rich vs realized history; low = cheap. NaN on empty samples.");
}
