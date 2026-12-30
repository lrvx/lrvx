_, opens, highs, lows, closes, volumes = given_bars(1500)
closes_btc, closes_eth = closes, given_closes(1500, seed=2)
prices, stream, price = closes, closes[:20], closes[0]
spread = np.random.default_rng(1).normal(size=600)
log_returns = np.diff(np.log(closes))
excess_returns = np.random.default_rng(1).normal(0.0, 0.01, (5, 300))
fast, slow = lrvx.sma(closes, 10)[1:], lrvx.sma(closes, 30)[1:]
signal_long = (fast > slow).astype(np.int8)
signal_short = -(fast < slow).astype(np.int8)


def ends_with_numbers():
    series = result.values() if isinstance(result, dict) else [result]
    for values in series:
        assert len(values) == len(closes) and np.isfinite(values[-1]) and np.nanstd(values) > 0


def spread_is_stationary():
    assert result["p_value"] < 0.05


def best_of_the_candidates():
    assert result["best_index"] == excess_returns.mean(axis=1).argmax()
    assert 0 <= result["p_value"] <= 1


def the_signals_traded():
    assert len(returns) == len(log_returns) and np.count_nonzero(returns)


def trades_have_a_result():
    assert len(pnls) > 5 and 0 < pf < np.inf


def share_of_winners():
    assert wr == np.mean(pnls > 0)


def both_ways_agree():
    assert ema.value is not None and np.isfinite(out[-1])


AFTER = dict.fromkeys("""
result = lrvx.ema(closes, period=20)
result = lrvx.sma(closes, period=20)
result = lrvx.rma(closes, period=14)
result = lrvx.dema(closes, period=20)
result = lrvx.tema(closes, period=20)
result = lrvx.kama(closes, period=10)
result = lrvx.rsi(closes, period=14)
result = lrvx.macd(closes, fast=12, slow=26, signal=9)
result = lrvx.stochastic(highs, lows, closes, k_period=14, d_period=3)
result = lrvx.cci(highs, lows, closes, period=20)
result = lrvx.adx(highs, lows, closes, period=14)
result = lrvx.chop(highs, lows, closes, period=14)
result = lrvx.slope(closes, length=5)
result = lrvx.atr(highs, lows, closes, period=14)
result = lrvx.bollinger(closes, period=20, stddev=2.0)
result = lrvx.skewness(closes, period=20)
result = lrvx.kurtosis(closes, period=20)
result = lrvx.rolling_zscore(closes, period=20)
result = lrvx.shannon_entropy(closes, period=20, bins=10)
result = lrvx.parkinson_vol(highs, lows, period=20)
result = lrvx.rogers_satchell_vol(opens, highs, lows, closes, period=20)
result = lrvx.rolling_correlation(closes_btc, closes_eth, period=20)
result = lrvx.autocorrelation(closes, window=100, lag=1)
result = lrvx.rolling_hurst(closes, window=1080)
result = lrvx.vwap(closes, volumes, window=96)
result = lrvx.obv(closes, volumes)
result = lrvx.cvd(opens, highs, lows, closes, volumes)
""".strip().splitlines(), ends_with_numbers)
AFTER |= {
    "result = lrvx.adf(spread, max_lag=4)": spread_is_stationary,
    "result = lrvx.whites_reality_check(excess_returns)": best_of_the_candidates,
    "returns = lrvx.bar_returns(signal_long, signal_short, log_returns)": the_signals_traded,
    "pf = lrvx.profit_factor(returns)": trades_have_a_result,
    "wr = lrvx.win_rate(pnls)": share_of_winners,
    "ema = lrvx.EMA(10)": both_ways_agree,
}
