#pragma once

#include "lrvx/common.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

// Generalized Black-Scholes-Merton (cost-of-carry form). One model covers
// every vanilla European case by varying the carry rate b:
//   b = r           plain Black-Scholes (non-dividend stock)
//   b = r - q       continuous dividend yield q
//   b = 0           Black-76 option on a future / forward
//   b = r - rf      Garman-Kohlhagen FX option
// Crypto (Deribit) options are European and typically priced off the forward,
// so r = b = 0 is the common crypto case.

namespace lrvx::pricing
{

// Standard normal CDF via erfc (no external dependency).
inline double normCdf(double x) noexcept
{
  return 0.5 * std::erfc(-x / std::numbers::sqrt2);
}

// Standard normal PDF.
inline double normPdf(double x) noexcept
{
  static const double inv_sqrt_2pi = 1.0 / std::sqrt(2.0 * std::numbers::pi);
  return inv_sqrt_2pi * std::exp(-0.5 * x * x);
}

// Intrinsic value (undiscounted) for an expired or zero-vol option.
inline double intrinsic(OptionType type, double spot, double strike) noexcept
{
  return type == OptionType::CALL ? std::max(spot - strike, 0.0)
                                  : std::max(strike - spot, 0.0);
}

// d1 of the generalized BSM. Caller must guarantee vol > 0 and t > 0.
inline double bsD1(double spot, double strike, double t, double carry, double vol) noexcept
{
  return (std::log(spot / strike) + (carry + 0.5 * vol * vol) * t) / (vol * std::sqrt(t));
}

// Generalized Black-Scholes-Merton price.
//   spot   underlying price S
//   strike strike K
//   t      time to expiry in years
//   rate   risk-free discount rate r
//   carry  cost-of-carry b (see header note)
//   vol    annualized volatility sigma
// Degenerate inputs (t<=0 or vol<=0) collapse to discounted intrinsic so the
// function never returns NaN on a well-formed contract.
inline double bsPrice(OptionType type, double spot, double strike, double t, double rate,
                      double carry, double vol) noexcept
{
  if (spot <= 0.0 || strike <= 0.0)
  {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (t <= 0.0 || vol <= 0.0)
  {
    // Forward intrinsic discounted to present value.
    const double fwd = spot * std::exp(carry * t);
    const double disc = std::exp(-rate * t);
    return disc * intrinsic(type, fwd, strike);
  }

  const double d1 = bsD1(spot, strike, t, carry, vol);
  const double d2 = d1 - vol * std::sqrt(t);
  const double carryDisc = std::exp((carry - rate) * t);
  const double rateDisc = std::exp(-rate * t);

  if (type == OptionType::CALL)
  {
    return spot * carryDisc * normCdf(d1) - strike * rateDisc * normCdf(d2);
  }
  return strike * rateDisc * normCdf(-d2) - spot * carryDisc * normCdf(-d1);
}

// Vega (per 1.0 = 100 vol points) of the generalized BSM. Shared with the IV
// solver and the greeks module. Returns 0 for degenerate inputs.
inline double bsVega(double spot, double strike, double t, double rate, double carry,
                     double vol) noexcept
{
  if (spot <= 0.0 || strike <= 0.0 || t <= 0.0 || vol <= 0.0)
  {
    return 0.0;
  }
  const double d1 = bsD1(spot, strike, t, carry, vol);
  const double carryDisc = std::exp((carry - rate) * t);
  return spot * carryDisc * normPdf(d1) * std::sqrt(t);
}

struct ImpliedVolResult
{
  double vol = std::numeric_limits<double>::quiet_NaN();
  bool converged = false;
  int iterations = 0;
};

// Implied volatility from an observed option price. Newton-Raphson seeded by a
// Brenner-Subrahmanyam ATM guess, with bracketed bisection fallback when vega
// collapses (deep ITM/OTM) or Newton steps leave the [lo, hi] bracket.
//
// vol is NaN and converged is false when
//   - the price violates the no-arbitrage bounds: below the discounted intrinsic
//     value of the forward, or at the discounted asset (call) or strike (put) and
//     above;
//   - the price does not depend on the volatility there, so that many
//     volatilities fit it, as deep in the money;
//   - the caller passes volLo or volHi and the answer is outside them.
// By default the search has no upper end: an hour before expiry a real quote can
// need a volatility above 1000%.
inline ImpliedVolResult impliedVol(OptionType type, double price, double spot, double strike,
                                   double t, double rate, double carry, double volLo = 0.0,
                                   double volHi = std::numeric_limits<double>::infinity(),
                                   double tol = 1e-8, int maxIter = 100) noexcept
{
  ImpliedVolResult res;
  if (!(spot > 0.0) || !(strike > 0.0) || !(t > 0.0) || !(price > 0.0))
  {
    return res;
  }

  const double asset = spot * std::exp((carry - rate) * t);
  const double cash = strike * std::exp(-rate * t);
  const bool call = type == OptionType::CALL;
  const double lower = call ? asset - cash : cash - asset;
  const double upper = call ? asset : cash;
  if (price < lower || !(price < upper))
  {
    return res;
  }

  const auto model = [&](double vol)
  { return bsPrice(type, spot, strike, t, rate, carry, vol); };

  // Brenner-Subrahmanyam ATM seed: sigma ~ price/S * sqrt(2pi/T).
  double vol = (price / spot) * std::sqrt(2.0 * std::numbers::pi / t);

  double lo = volLo;
  double hi = volHi;
  if (std::isinf(hi))
  {
    // The model price goes up to `upper`, which is above the price.
    hi = std::max({1.0, 2.0 * lo, 2.0 * vol});
    while (model(hi) < price && std::isfinite(hi))
    {
      hi *= 2.0;
    }
  }
  if (price < model(lo) - 1e-12 || price > model(hi) + 1e-12)
  {
    return res;  // outside the range that the caller gave
  }
  if (!(vol > lo) || !(vol < hi))
  {
    vol = 0.5 * (lo + hi);
  }

  // Convergence is measured in vol space, not price space: for deep ITM/OTM
  // options the price is near-flat in vol (tiny vega), so a loose price
  // tolerance would "converge" at the wrong vol. Bracket bisection guarantees
  // we narrow the actual root to volTol regardless of vega.
  for (int i = 0; i < maxIter; ++i)
  {
    res.iterations = i + 1;
    const double diff = model(vol) - price;
    // Maintain the bracket: price is monotone increasing in vol.
    if (diff > 0.0)
    {
      hi = vol;
    }
    else
    {
      lo = vol;
    }

    const double vega = bsVega(spot, strike, t, rate, carry, vol);
    double next;
    if (vega > 1e-10)
    {
      next = vol - diff / vega;  // Newton step
    }
    else
    {
      next = 0.5 * (lo + hi);  // vega collapsed → bisect
    }
    // Reject steps that escape the bracket → bisect instead.
    if (!(next > lo) || !(next < hi))
    {
      next = 0.5 * (lo + hi);
    }
    if (std::fabs(next - vol) < tol)
    {
      // An answer only if the price moves with the volatility here, by a bit
      // more than the rounding of a double.
      constexpr double kVolMove = 1e-4;
      const double move = model(next + kVolMove) - model(std::max(next - kVolMove, 0.0));
      if (move > 1e-14 * std::max(asset, cash))
      {
        res.vol = next;
        res.converged = true;
      }
      return res;
    }
    vol = next;
  }

  res.vol = vol;
  res.converged = false;
  return res;
}

// Forward price under cost-of-carry b (handy for crypto where options are
// quoted off the forward / index).
inline double forwardPrice(double spot, double t, double carry) noexcept
{
  return spot * std::exp(carry * t);
}

}  // namespace lrvx::pricing
