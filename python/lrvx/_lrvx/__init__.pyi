"""
lrvx -- Python bindings
"""
from __future__ import annotations
import collections.abc
import numpy
import numpy.typing
import typing
from . import _heatmap as _heatmap
from . import targets
__all__: list[str] = ['_heatmap', 'ALL_OR_NOTHING', 'ATR', 'Account', 'AdlRanking', 'AggregatorEventFilter', 'AmmCurve', 'Aroon', 'AutoCorrelation', 'BEST_EFFORT', 'BacktestResult', 'BacktestRunner', 'BarData', 'BarDispatchRecorder', 'BinCountAggregator', 'Binance', 'BinaryLogRecorderHook', 'Bollinger', 'BookAnchored', 'BookOnly', 'BookSnapshotBinAggregator', 'Bybit', 'CANCELLED', 'CCI', 'CHOP', 'CMO', 'CompositeBookMatrix', 'ConstantLatency', 'Correlation', 'Cross', 'DEMA', 'DataReader', 'DataWriter', 'DeltaBookEncoder', 'DeltaBookReplayer', 'Donchian', 'EMA', 'EmpiricalLatency', 'Engine', 'EventTypeStatsAggregator', 'ExchangeCapabilities', 'ExecutionListener', 'Executor', 'ExponentialLatency', 'FAILED', 'FILLED', 'FIRE_ON_ANY', 'FeeSchedule', 'FeeTier', 'FeedClockPolicy', 'FillLiquidity', 'FootprintBar', 'FundingPayment', 'FundingSchedule', 'FundingTapeEntry', 'GaussianLatency', 'GridSearch', 'HMA', 'Highest', 'History', 'ISSUE_BLOCK_DECOMPRESSION_FAILED', 'ISSUE_BLOCK_MAGIC_INVALID', 'ISSUE_BLOCK_SIZE_MISMATCH', 'ISSUE_EVENT_COUNT_MISMATCH', 'ISSUE_FILE_NOT_FOUND', 'ISSUE_FILE_READ_ERROR', 'ISSUE_FILE_TRUNCATED', 'ISSUE_FRAME_CRC_MISMATCH', 'ISSUE_FRAME_SIZE_TOO_LARGE', 'ISSUE_FRAME_TRUNCATED', 'ISSUE_FRAME_TYPE_UNKNOWN', 'ISSUE_HEADER_CORRUPTED', 'ISSUE_INDEX_CRC_MISMATCH', 'ISSUE_INDEX_MAGIC_INVALID', 'ISSUE_INDEX_NOT_SORTED', 'ISSUE_INDEX_OUT_OF_BOUNDS', 'ISSUE_INVALID_FLAGS', 'ISSUE_INVALID_MAGIC', 'ISSUE_INVALID_VERSION', 'ISSUE_SEGMENT_RANGE_OVERLAP', 'ISSUE_TIMESTAMP_JUMP_TOO_LARGE', 'ISSUE_TIMESTAMP_OUT_OF_ORDER', 'Ichimoku', 'IndicatorGraph', 'Isolated', 'KAMA', 'Keltner', 'KillSwitch', 'Kurtosis', 'L3Book', 'LEADER_FOLLOWER', 'LatencyDistribution', 'LatencyModel', 'LatencySample', 'LegState', 'LiquidationEngine', 'LiveQueuePositionEstimator', 'Lowest', 'LrvxError', 'MACD', 'MarginMode', 'MarkImpactModel', 'MarketDataRecorderHook', 'MarketProfile', 'MergedTapeReader', 'MultiFeedClock', 'None_', 'OHLCBinAggregator', 'ONE_SIDED', 'ORDER_FLAG_IOC', 'ORDER_FLAG_POST_ONLY', 'ORDER_FLAG_REDUCE_ONLY', 'ORDER_TYPE_NAMES', 'OptionType', 'Order', 'OrderBook', 'OrderEventData', 'OrderEventKind', 'OrderGroup', 'OrderGroupPolicy', 'OrderGroupState', 'OrderJourneyTracer', 'OrderTracker', 'OrderValidator', 'PARTIALLY_FILLED', 'PENDING', 'PRICE_SCALE', 'ParkinsonVol', 'Partitioner', 'PeakAggregator', 'PnLTracker', 'PnlRatio', 'PoolReplay', 'PoolTape', 'PositionGroupTracker', 'PositionSize', 'PositionTracker', 'QUANTITY_SCALE', 'QUEUE_FULL', 'QUEUE_NONE', 'QUEUE_TOB', 'QuantileAggregator', 'REVERTING', 'RMA', 'ROC', 'RSI', 'RateLimitEndpointFamily', 'RateLimitPolicy', 'RecordedLatency', 'RiskManager', 'RogersSatchellVol', 'RollingZScore', 'Runner', 'SIGNAL_FLAG_ENTER', 'SIGNAL_FLAG_EXIT', 'SIGNAL_FLAG_REBALANCE', 'SLIPPAGE_FIXED_BPS', 'SLIPPAGE_FIXED_TICKS', 'SLIPPAGE_NONE', 'SLIPPAGE_VOLUME_IMPACT', 'SMA', 'SUBMITTED', 'ShannonEntropy', 'Signal', 'SignalBuilder', 'SimulatedClock', 'SimulatedExecutor', 'Skewness', 'Slope', 'Stats', 'Stochastic', 'StorageSink', 'Strategy', 'StreamingIndicatorGraph', 'Symbol', 'SymbolContext', 'SymbolRegistry', 'TEMA', 'TapeRef', 'TraceReader', 'TraceRecorder', 'TradeData', 'VOLUME_SCALE', 'VenueAvailability', 'VenueExecutor', 'VenueStack', 'VolSurface', 'VolumeBinAggregator', 'VolumeProfile', 'WAIT_FOR_ALL', 'WMA', 'WalkForwardRunner', 'adf', 'adx', 'aggregate_heikin_ashi_bars', 'aggregate_range_bars', 'aggregate_renko_bars', 'aggregate_tick_bars', 'aggregate_time_bars', 'aggregate_volume_bars', 'aroon', 'atr', 'autocorrelation', 'bar_returns', 'baw_price', 'binomial_price', 'bollinger', 'bootstrap_ci', 'bs_price', 'bs_price_discrete_dividends', 'bs_vega', 'build_surface_as_of', 'calibrate_svi', 'cci', 'chop', 'cmo', 'correlation', 'cost_of_carry', 'crossed_above', 'crossed_below', 'cvd', 'deflated_sharpe', 'dema', 'donchian', 'ema', 'export_data', 'extract_symbols', 'extract_time_range', 'forward_price', 'greeks', 'grid_neighborhood', 'highest', 'hma', 'hurst_dfa', 'i256_roundtrip', 'ichimoku', 'implied_percentile_in_cone', 'implied_vol', 'inspect', 'kama', 'keltner', 'kurtosis', 'last_error', 'list_indicators', 'lowest', 'macd', 'merge', 'merge_dir', 'obv', 'order_type_code', 'order_type_name', 'parkinson_vol', 'pbo_cscv', 'permutation_test', 'prices_to_double', 'profit_factor', 'quantities_to_double', 'realized_vol', 'recompress', 'rma', 'roc', 'rogers_satchell_vol', 'rolling_correlation', 'rolling_hurst', 'rolling_zscore', 'rsi', 'second_order_greeks', 'set_log_callback', 'shannon_entropy', 'skewness', 'slope', 'sma', 'split', 'stochastic', 'targets', 'tema', 'trade_pnl', 'u256_from_hex', 'u256_roundtrip', 'validate', 'validate_dataset', 'version', 'vol_cone', 'volumes_to_double', 'vwap', 'whites_reality_check', 'win_rate', 'wma']
class ATR:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Account:
    def __init__(self, account_id: typing.SupportsInt | typing.SupportsIndex = 0, equity: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        ...
    def account_id(self) -> int:
        ...
    def add_equity(self, delta: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def close_position(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def cross_headroom(self, tier_fraction: typing.SupportsFloat | typing.SupportsIndex) -> float:
        ...
    def equity(self) -> float:
        ...
    def has_stale_marks(self, now_ns: typing.SupportsInt | typing.SupportsIndex, budget_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
    def margin_mode(self) -> MarginMode:
        ...
    def margin_notional(self) -> float:
        ...
    def margin_unrealised_pnl(self) -> float:
        ...
    def mark_for(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        ...
    def mark_ts_for(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def open_position(self, symbol: typing.SupportsInt | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, entry_price: typing.SupportsFloat | typing.SupportsIndex, isolated_equity: typing.SupportsFloat | typing.SupportsIndex = 0.0, contract_multiplier: typing.SupportsFloat | typing.SupportsIndex = 1.0, is_long_option: bool = False) -> None:
        ...
    def position_count(self) -> int:
        ...
    def record_fill(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, notional: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def reset(self, equity: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Clear every open position and mark, reset the 30-day rolling notional window, and set equity to `equity`. Use this to reuse one Account across repeated backtest or RL-training episodes on the same tape -- without it, a position and its equity delta from one episode survive into the next.
        """
    def reset_rolling(self) -> None:
        ...
    def rolling_notional_30d(self) -> float:
        ...
    def rolling_notional_by_symbol_30d(self) -> list[tuple[int, float]]:
        ...
    def set_equity(self, equity: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def set_margin_mode(self, mode: typing.Any) -> None:
        """
        Accepts a MarginMode enum or a string name (cross, isolated).
        """
    def set_mark(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def total_notional(self) -> float:
        ...
    def total_unrealised_pnl(self) -> float:
        ...
class AdlRanking:
    """
    Members:
    
      PnlRatio
    
      Binance
    
      Bybit
    
      PositionSize
    """
    Binance: typing.ClassVar[AdlRanking]  # value = <AdlRanking.Binance: 1>
    Bybit: typing.ClassVar[AdlRanking]  # value = <AdlRanking.Bybit: 2>
    PnlRatio: typing.ClassVar[AdlRanking]  # value = <AdlRanking.PnlRatio: 0>
    PositionSize: typing.ClassVar[AdlRanking]  # value = <AdlRanking.PositionSize: 3>
    __members__: typing.ClassVar[dict[str, AdlRanking]]  # value = {'PnlRatio': <AdlRanking.PnlRatio: 0>, 'Binance': <AdlRanking.Binance: 1>, 'Bybit': <AdlRanking.Bybit: 2>, 'PositionSize': <AdlRanking.PositionSize: 3>}
    @typing.overload
    def __eq__(self, other: AdlRanking) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: AdlRanking) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class AggregatorEventFilter:
    """
    Which event kinds an aggregator counts. Trades = TradeRecord only, BooksOnly = book events only (snapshot / delta / top), Both = every event.
    
    Members:
    
      Trades
    
      BooksOnly
    
      Both
    """
    BooksOnly: typing.ClassVar[AggregatorEventFilter]  # value = <AggregatorEventFilter.BooksOnly: 2>
    Both: typing.ClassVar[AggregatorEventFilter]  # value = <AggregatorEventFilter.Both: 3>
    Trades: typing.ClassVar[AggregatorEventFilter]  # value = <AggregatorEventFilter.Trades: 1>
    __members__: typing.ClassVar[dict[str, AggregatorEventFilter]]  # value = {'Trades': <AggregatorEventFilter.Trades: 1>, 'BooksOnly': <AggregatorEventFilter.BooksOnly: 2>, 'Both': <AggregatorEventFilter.Both: 3>}
    @typing.overload
    def __eq__(self, other: AggregatorEventFilter) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: AggregatorEventFilter) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class AmmCurve:
    @staticmethod
    def constant_product(reserve0: int, reserve1: int, fee_num: typing.SupportsInt | typing.SupportsIndex = 997, fee_den: typing.SupportsInt | typing.SupportsIndex = 1000) -> AmmCurve:
        ...
    @staticmethod
    def raydium_cp(reserve0: int, reserve1: int, trade_fee_rate: typing.SupportsInt | typing.SupportsIndex, creator_fee_rate: typing.SupportsInt | typing.SupportsIndex = 0, creator_fee_on_input: bool = True, protocol_fee_rate: typing.SupportsInt | typing.SupportsIndex = 120000, fund_fee_rate: typing.SupportsInt | typing.SupportsIndex = 40000) -> AmmCurve:
        ...
    @staticmethod
    def uniswap_v3(sqrt_price_x96: int, liquidity: int, fee_pips: typing.SupportsInt | typing.SupportsIndex, ticks: list = []) -> AmmCurve:
        ...
    def amount_out(self, i: typing.SupportsInt | typing.SupportsIndex, j: typing.SupportsInt | typing.SupportsIndex, amount_in: int) -> int:
        ...
    def apply_swap(self, i: typing.SupportsInt | typing.SupportsIndex, j: typing.SupportsInt | typing.SupportsIndex, amount_in: int) -> int:
        ...
    def balances(self) -> list:
        ...
    def clone(self) -> AmmCurve:
        ...
    def liquidity(self) -> int | None:
        ...
    def sqrt_price(self) -> int | None:
        ...
    def token_count(self) -> int:
        ...
class Aroon:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def down(self) -> float | None:
        ...
    @property
    def oscillator(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def up(self) -> float | None:
        ...
    @property
    def value(self) -> float | None:
        ...
class AutoCorrelation:
    def __init__(self, window: typing.SupportsInt | typing.SupportsIndex, lag: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class BacktestResult:
    def __init__(self, initial_capital: typing.SupportsFloat | typing.SupportsIndex = 100000.0, fee_rate: typing.SupportsFloat | typing.SupportsIndex = 0.0001, use_percentage_fee: bool = True, fixed_fee_per_trade: typing.SupportsFloat | typing.SupportsIndex = 0.0, risk_free_rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, annualization_factor: typing.SupportsFloat | typing.SupportsIndex = 252.0, maker_fee_rate: typing.SupportsFloat | typing.SupportsIndex | None = None, taker_fee_rate: typing.SupportsFloat | typing.SupportsIndex | None = None) -> None:
        """
        maker_fee_rate / taker_fee_rate default to None, meaning unset: both
        sides are charged fee_rate. Set either to charge the real spread
        between posting and taking. A negative rate is a rebate the venue
        pays, not a missing value. Only used when use_percentage_fee.
        """
    def equity_curve(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Return equity curve as numpy structured array
        """
    def ingest_executor(self, executor: SimulatedExecutor) -> None:
        """
        Drain executor fills into this result in FIFO order
        """
    def mark_price(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        The price an open position in `symbol` is valued at in stats()
        (unrealized_pnl, final_equity) and open_positions(); the last call
        wins. A symbol never marked is valued at its last fill.
        """
    def open_positions(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Positions still open, as a numpy structured array (symbol, side
        0 long / 1 short, quantity, entry_price (average), mark_price,
        unrealized_pnl), ascending symbol id.
        """
    def record_fill(self, order_id: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, timestamp_ns: typing.SupportsInt | typing.SupportsIndex, is_maker: bool = False) -> None:
        ...
    def stats(self) -> dict:
        """
        Compute stats as a dict (includes new metrics: streaks, durations, TWR)
        """
    def trades(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Return trade records as numpy structured array
        """
    def write_equity_curve_csv(self, path: str) -> bool:
        """
        Write equity curve to CSV (timestamp_ns,equity,drawdown_pct header)
        """
class BacktestRunner:
    def __init__(self, registry: SymbolRegistry, fee_rate: typing.SupportsFloat | typing.SupportsIndex = 0.0004, initial_capital: typing.SupportsFloat | typing.SupportsIndex | None = None, *, slippage_model: str = 'none', slippage_ticks: typing.SupportsInt | typing.SupportsIndex = 0, slippage_tick_size: typing.SupportsFloat | typing.SupportsIndex = 0.0, slippage_bps: typing.SupportsFloat | typing.SupportsIndex = 0.0, slippage_impact_coeff: typing.SupportsFloat | typing.SupportsIndex = 0.0, submit_ack_latency_ns: typing.SupportsInt | typing.SupportsIndex = 0, submit_ack_jitter_ns: typing.SupportsInt | typing.SupportsIndex = 0, cancel_ack_latency_ns: typing.SupportsInt | typing.SupportsIndex = 0, cancel_ack_jitter_ns: typing.SupportsInt | typing.SupportsIndex = 0, cancel_ack_seed: typing.SupportsInt | typing.SupportsIndex = 42, replace_ack_latency_ns: typing.SupportsInt | typing.SupportsIndex = 0, replace_ack_jitter_ns: typing.SupportsInt | typing.SupportsIndex = 0, latency: typing.Any = None, strategy_time: str = 'exchange') -> None:
        """
        Backtest runner over the built-in SimulatedExecutor. initial_capital: 100000 when it is left out; a run that keeps the account of a venue stack starts with the account's equity and refuses another number. The keyword-only arguments are BacktestConfig's executor fields under their snake_case names. slippage_model: none | fixed_ticks (slippage_ticks x slippage_tick_size) | fixed_bps (slippage_bps) | volume_impact (slippage_impact_coeff x order/level size; needs book depth), each against the taker; a setting the chosen model does not read is refused. submit/cancel/replace_ack_latency_ns and *_jitter_ns: venue ack delay, drawn uniformly from [latency - jitter, latency + jitter] floored at 0, with cancel_ack_seed seeding the draw. latency: a lrvx.LatencyModel whose order_delay() is added to the delay of every submit, cancel and replace. On bar replay the clock reads the bar's end, so any positive submit deferral moves a fill to a later bar's open (docs/how-to/backtest-with-latency.md). strategy_time: 'exchange' shows the strategy a record, and tells it of a fill, at the moment of the exchange. 'receive' puts the strategy behind it: a record arrives feed_delay() after its exchange time, a request gets to the exchange order_delay() after it was sent, and the answer is back fill_delay() later. latency is then one model for every exchange or a dict with a model for each, {'binance': typing.Any, 'bybit': ...}, and RecordedLatency reads the delays from the tape. It is for run_tape and run_tapes, whose stats then have 'delays' for each exchange. The defaults reproduce the instant, slippage-free run.
        """
    def add_execution_listener(self, listener: ExecutionListener) -> None:
        ...
    def begin_session(self, on_signal: typing.Any = None) -> None:
        """
        Open a live session: market data is then pushed one event at a time with session_trade / session_book_snapshot instead of replayed, and goes exactly where a tick replay sends it -- clock, built-in simulator, strategy. Signals are routed and order events delivered (position tracker, listeners, on_fill / on_order_update) as in run_tape. on_signal, when given, receives each Signal after the runner has routed it. Needs set_strategy and a runner that has not run.
        """
    def end_session(self) -> typing.Any:
        """
        Close the session (strategy on_stop) and return its stats dict, with the numbers run_tape has for the same trades. An open position is valued at the last session_trade of its symbol; session_book_snapshot does not move that price.
        """
    def equity_curve(self) -> typing.Any:
        """
        Return the equity curve from the most recent run as a dict of numpy arrays (timestamp_ns, equity, drawdown_pct).
        """
    def funding_payments(self) -> typing.Any:
        """
        Funding the most recent run paid or received on the account of its venue stack, as a dict of numpy arrays aligned by row (timestamp_ns of the settlement, symbol, rate, mark_price, position_signed, amount: negative is paid). Their sum is the stats' total_funding. Empty without such an account.
        """
    def open_positions(self) -> typing.Any:
        """
        Positions the most recent run had not closed when it ended, as a
        dict of numpy arrays aligned by row (symbol, side 0 long / 1 short,
        quantity, entry_price (average), mark_price, unrealized_pnl),
        ascending symbol id. The mark is the last price the run replayed
        for the symbol: a bar's close on bar replay, the last trade on tick
        replay. Their sum is the stats' unrealized_pnl.
        """
    def run_bars(self, start_time_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], end_time_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], open: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], volume: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], symbol: str | typing.SupportsInt | typing.SupportsIndex = '', bar_type: typing.SupportsInt | typing.SupportsIndex = 0, bar_type_param: typing.SupportsInt | typing.SupportsIndex = 0) -> typing.Any:
        ...
    def run_csv(self, path: str, symbol: str | typing.SupportsInt | typing.SupportsIndex = '') -> typing.Any:
        ...
    def run_ohlcv(self, ts: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], symbol: str | typing.SupportsInt | typing.SupportsIndex = '') -> typing.Any:
        ...
    def run_tape(self, path: str) -> typing.Any:
        """
        Run a backtest off a `.lrvx` tape directory. The tape is the canonical recorded artifact (`lrvx tape record` writes it). Returns the same stats dict shape as run_csv / run_bars, plus skipped_option_quotes and skipped_pool_states: option-quote and pool-state records on the tape are read but reach no strategy callback and do not move the simulated executor, and these count them.
        """
    def run_tape_bars(self, path: str, *, interval_seconds: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex = '') -> typing.Any:
        """
        Replay a `.lrvx` tape as time bars of interval_seconds: the trades are aggregated while the tape streams (wall-clock aligned, the last still-open bar dropped, exactly as aggregate_time_bars does) and every closed bar goes to Strategy.on_bar with run_bars' fill rules -- an order sent from on_bar fills at the next bar's open. on_trade does not fire. symbol names the registry symbol to replay and is required when the tape holds more than one; its registry id must be the tape's symbol id. Same result as read_trades -> aggregate_time_bars -> run_bars for the same interval, without the trade array ever reaching Python.
        """
    def run_tape_bars_on_ticks(self, path: str, *, interval_seconds: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex = '') -> typing.Any:
        """
        Decide on bars, fill on ticks. Strategy.on_bar receives the same bars run_tape_bars builds from the tape, while the simulated executor is fed every trade and book record as run_tape feeds it. Bar n reaches on_bar when the first trade stamped at or after its end arrives, before that trade reaches the executor; an order sent from on_bar is submitted at the bar's end and can first match against that trade. With a submit latency L it is due at end + L: it meets the book that stands then, or on a tape without books the first trade from then on. Working stops and limits fill on the prints inside the next bars, a stop never better than its trigger. on_trade and on_book_update do not fire. One symbol per run, as run_tape_bars. Stats shape as run_tape, including skipped_option_quotes and skipped_pool_states.
        """
    def run_tapes(self, paths: collections.abc.Sequence[str]) -> typing.Any:
        """
        Run a backtest off N `.lrvx` tapes merged on read. Symbols are rekeyed by (metadata.exchange, name) so two captures of the same venue/symbol collapse, and two different venues stay distinct. `run_tapes([t])` is equivalent to `run_tape(t)`. Stats shape mirrors run_tape, including skipped_option_quotes and skipped_pool_states.
        """
    def session_book_snapshot(self, symbol: typing.Any, bid_levels: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], ask_levels: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        bid_levels / ask_levels: sequences of (price, qty), best first.
        """
    def session_fills(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        The built-in simulator's fills, as a numpy structured array. During a run with strategy_time="receive" it raises LrvxError E_RUN_005.
        """
    def session_fills_list(self) -> list:
        """
        The built-in simulator's fills, as a list of dicts. During a run with strategy_time="receive" it raises LrvxError E_RUN_005.
        """
    def session_trade(self, symbol: typing.Any, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    @typing.overload
    def set_executor(self, executor: Executor) -> None:
        ...
    @typing.overload
    def set_executor(self, executor: VenueExecutor) -> None:
        """
        Refused: pass the stack via set_venue_stack(stack) instead. The executor alone does not carry the clock the runner must advance.
        """
    def set_kill_switch(self, ks: KillSwitch) -> None:
        """
        Attach (or detach with None) a kill switch. Reduce-only orders bypass so tightening caps does not strand a position; a modify that can add risk does not.
        """
    def set_order_validator(self, ov: OrderValidator) -> None:
        """
        Attach (or detach with None) an order validator. Reduce-only orders bypass. A modify that can add risk is put to it as the order it would become.
        """
    def set_pnl_tracker(self, tracker: PnLTracker) -> None:
        """
        Attach (or detach with None) a PnL tracker. Fires `on_signal(signal)` for every fill the simulator dispatches.
        """
    def set_risk_manager(self, rm: RiskManager) -> None:
        """
        Attach (or detach with None) a pre-trade risk manager. Reduce-only orders bypass the gate by design. A modify that can add risk is put to it as the order it would become, under the order_id the gate was shown before.
        """
    def set_strategy(self, strategy: Strategy) -> None:
        ...
    def set_symbol_slippage(self, symbol: typing.Any, model: str, ticks: typing.SupportsInt | typing.SupportsIndex = 0, tick_size: typing.SupportsFloat | typing.SupportsIndex = 0.0, bps: typing.SupportsFloat | typing.SupportsIndex = 0.0, impact: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Per-symbol slippage on the built-in simulator; the constructor's slippage_model is the default for every other symbol. A model without its own parameter, or with one it does not read, raises LrvxError E_VAL_002, as in the constructor.
        """
    def set_venue_stack(self, stack: VenueStack, track_account: bool = True) -> None:
        """
        Run against a VenueStack: the runner feeds the stack executor market data and harvests its fills, so the run uses the venue's fill mechanics (queue model, iceberg latency, venue availability, rate limits) and its fee ladder -- each fill is billed at the tier the stack's 30-day notional resolves to instead of the flat fee_rate. The run also keeps the stack's account: it starts flat with the account's equity, books every fill and fee, pays funding from the stack's schedule and liquidates the account when it goes under water, all of it in the stats, the equity curve and trades(). Each run starts from what the stack was before the last one. track_account=False uses the fills and fees alone and leaves account, funding and liquidation to explicit calls. Pass None to revert to the built-in executor.
        """
    def trades(self) -> typing.Any:
        """
        Return closed trades from the most recent run as a dict of numpy arrays (symbol, side, entry_price, exit_price, quantity, pnl, fee, entry_time_ns, exit_time_ns).
        """
    @property
    def session_open(self) -> bool:
        ...
class BarData:
    symbol_name: str
    def __init__(self) -> None:
        ...
    @property
    def bar_type(self) -> int:
        ...
    @bar_type.setter
    def bar_type(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def bar_type_param(self) -> int:
        ...
    @bar_type_param.setter
    def bar_type_param(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def buy_volume(self) -> float:
        ...
    @buy_volume.setter
    def buy_volume(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def close(self) -> float:
        ...
    @close.setter
    def close(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def close_reason(self) -> int:
        ...
    @close_reason.setter
    def close_reason(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def end_time_ns(self) -> int:
        ...
    @end_time_ns.setter
    def end_time_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def high(self) -> float:
        ...
    @high.setter
    def high(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def low(self) -> float:
        ...
    @low.setter
    def low(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def open(self) -> float:
        ...
    @open.setter
    def open(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def start_time_ns(self) -> int:
        ...
    @start_time_ns.setter
    def start_time_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def symbol(self) -> int:
        ...
    @symbol.setter
    def symbol(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def volume(self) -> float:
        ...
    @volume.setter
    def volume(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
class BarDispatchRecorder:
    def __init__(self) -> None:
        ...
    def add_time_interval_seconds(self, seconds: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def count(self) -> int:
        ...
    def finalize(self) -> None:
        ...
    def on_trade(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def param_at(self, index: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def type_at(self, index: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
class BinCountAggregator(_AggregatorHandle):
    """
    Time-bucketed event count. Each event floors to its bucket (floor(exchange_ts_ns / bucket_ns) * bucket_ns) and increments the (bucket, optional symbol, optional side) cell. Result is a flat structured numpy array of (bucket, symbol_id, side, count) rows.
    """
    def __init__(self, bucket_ns: typing.SupportsInt | typing.SupportsIndex, by_side: bool = False, by_symbol: bool = False, event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Structured numpy: (bucket_ts_ns i8, symbol_id u4, side u1, count u8). side encoding: 0 = aggregate, 1 = BUY, 2 = SELL. symbol_id is 0 when by_symbol=False.
        """
class BinaryLogRecorderHook:
    def __init__(self, output_dir: str, max_segment_mb: typing.SupportsInt | typing.SupportsIndex = 256, exchange_id: typing.SupportsInt | typing.SupportsIndex = 0, compression: str = 'none', exchange_name: str = '', instrument_type: str = '') -> None:
        """
        Create a binary-log recorder hook. Trades and books are written via BinaryLogWriter on the engine thread — no Python callback per event. exchange_name + instrument_type are stamped into the recording's metadata.json so MergedTapeReader can key by (exchange, name) across multiple tapes.
        """
    def add_symbol(self, symbol_id: typing.SupportsInt | typing.SupportsIndex, name: str, base: str = '', quote: str = '', price_precision: typing.SupportsInt | typing.SupportsIndex = 8, qty_precision: typing.SupportsInt | typing.SupportsIndex = 8) -> None:
        """
        Register a symbol for recording metadata. Raises LrvxError E_INPUT_004 when the id is that of another symbol, in this recording or in the metadata.json of the segments that are in output_dir already.
        """
    def close(self) -> None:
        """
        Stop recording (idempotent; engine on_stop also calls this)
        """
    def current_segment_path(self) -> str:
        """
        Return the path of the segment currently being written
        """
    def flush(self) -> None:
        """
        Flush buffered data to disk
        """
    def stats(self) -> dict:
        """
        Return recorder statistics as a dict, over all runs. errors counts the events that were refused, and is at least 1 when anything else did not reach the disk; look at it after close(), which does not raise.
        """
class Bollinger:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex = 20, multiplier: typing.SupportsFloat | typing.SupportsIndex = 2.0) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def lower(self) -> float | None:
        ...
    @property
    def middle(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def upper(self) -> float | None:
        ...
    @property
    def value(self) -> float | None:
        ...
class BookSnapshotBinAggregator(_AggregatorHandle):
    """
    Time-bucketed order-book snapshots. Maintains the full ladder per symbol from book snapshot/delta events and at each bucket boundary emits the latest state observed inside the closed bucket as up to `levels` rows per side (row = bid+ask paired at the same depth, shorter side zero-padded). Buckets without book events produce no rows; the last observed state is emitted as the trailing bucket. Book reconstruction is order-dependent across the whole tape, so this aggregator REQUIRES DataReader.run(..., n_threads=1) — parallel runs raise.
    """
    def __init__(self, bucket_ns: typing.SupportsInt | typing.SupportsIndex, levels: typing.SupportsInt | typing.SupportsIndex = 20, event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Structured numpy: (bucket_ts_ns i8, symbol_id u4, level u2, flags u2, bid_price_raw i8, bid_qty_raw i8, ask_price_raw i8, ask_qty_raw i8). level 0 = top of book; zero price+qty on a side = no level at that depth. flags bit 0 = book crossed (best bid >= best ask) at this bucket. *_raw fields are fixed-point — divide by Price/Quantity SCALE. Sorted by (bucket_ts_ns, symbol_id, level).
        """
class CCI:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex = 20) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class CHOP:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex = 14) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class CMO:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class CompositeBookMatrix:
    """
    Cross-exchange composite order book. Tracks best bid/ask across up to 4 exchanges per symbol.
    """
    def __init__(self, staleness_threshold_ms: typing.SupportsInt | typing.SupportsIndex = 5000) -> None:
        """
        Create a CompositeBookMatrix with staleness threshold in milliseconds
        """
    def ask_for_exchange(self, symbol: typing.SupportsInt | typing.SupportsIndex, exchange: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Best ask on a specific exchange or None
        """
    def best_ask(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Best ask across all exchanges (dict with price, quantity, exchange) or None
        """
    def best_bid(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Best bid across all exchanges (dict with price, quantity, exchange) or None
        """
    def bid_for_exchange(self, symbol: typing.SupportsInt | typing.SupportsIndex, exchange: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Best bid on a specific exchange or None
        """
    def check_staleness(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Check all entries against staleness threshold using current timestamp
        """
    def has_arbitrage_opportunity(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Check if best bid on one exchange > best ask on another
        """
    def mark_exchange_stale(self, exchange: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Mark all symbols on an exchange as stale
        """
    def mark_stale(self, exchange: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Mark a specific exchange+symbol as stale
        """
    def spread(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Composite spread (best ask - best bid) or None
        """
    def update_book(self, exchange: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex, bid_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], bid_quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ask_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ask_quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], recv_ns: typing.SupportsInt | typing.SupportsIndex = 0, is_delta: bool = False) -> None:
        """
        Feed a book update from an exchange. is_delta=False (the default) replaces both sides of that exchange's book wholesale, as a real snapshot would. is_delta=True changes only the levels present in bid_prices/ask_prices: a level with quantity 0 ends, and when it was the best one, the next level becomes the best. A side not present in a delta call is left exactly as it was, not cleared.
        """
class ConstantLatency(LatencyModel):
    """
    Returns the same nanoseconds every call. Useful as a baseline.
    """
    def __init__(self, feed_ns: typing.SupportsInt | typing.SupportsIndex = 0, order_ns: typing.SupportsInt | typing.SupportsIndex = 0, fill_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def feed_delay(self) -> int:
        ...
    def fill_delay(self) -> int:
        ...
    def order_delay(self) -> int:
        ...
    def reset(self, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Re-seed the underlying RNG. No-op for deterministic models.
        """
class Correlation:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, x: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], y: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, x: typing.SupportsFloat | typing.SupportsIndex, y: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class DEMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class DataReader:
    def __init__(self, data_dir: str, from_ns: typing.Any = None, to_ns: typing.Any = None, symbols: typing.Any = None, reorder_window_ns: typing.Any = None, strict_ordering: bool = False, order_segments_by_time: bool = True, skip_segments_by_time: bool = True) -> None:
        """
        Create a DataReader for a binary log data directory. `reorder_window_ns` controls the bounded reorder buffer applied to segments without the Sorted flag (default 10s). An event that arrives past that window is dropped and counted in stats()['late_dropped'], with one warning logged per segment; set `strict_ordering=True` to raise LrvxError E_DATA_002 on the first such event instead. `to_ns` is inclusive for trade reads and exclusive for option-quote reads -- see read_option_quotes. Segments are read in time order of their first event, and Sorted segments whose ranges overlap are merged event by event; `order_segments_by_time=False` reads them in file-name order. With `from_ns` or `to_ns` set, segments whose proven time bounds lie outside the range are not decoded; `skip_segments_by_time=False` decodes every segment (the events delivered are the same).
        """
    def count(self) -> int:
        """
        Return the total number of events
        """
    def read_bbo(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Read best bid/ask from every book update as a numpy structured array (PyBBO dtype)
        """
    def read_bbo_from(self, start_ts_ns: typing.SupportsInt | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Read BBO starting from a given timestamp (nanoseconds)
        """
    def read_book_updates(self) -> tuple:
        """
        Read all book updates. Returns (headers, levels) tuple of numpy structured arrays. headers dtype: PyBookUpdateHeader; levels dtype: PyLevel. For event i: bids=levels[h['level_offset']:h['level_offset']+h['bid_count']], asks=levels[h['level_offset']+h['bid_count']:h['level_offset']+h['bid_count']+h['ask_count']]
        """
    def read_book_updates_from(self, start_ts_ns: typing.SupportsInt | typing.SupportsIndex) -> tuple:
        """
        Read book updates starting from a given timestamp (nanoseconds). Same return shape as read_book_updates().
        """
    def read_option_quotes_from(self, start_ts_ns: typing.SupportsInt | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Read option quotes (mark/iv/index/open-interest) from a given timestamp (nanoseconds) as a numpy structured array (PyOptionQuote dtype). Raw fixed-point: mark/index use PRICE_SCALE, iv uses 1e8, oi uses QUANTITY_SCALE. The reader's to_ns bound is EXCLUSIVE here, unlike read_trades: a quote stamped exactly to_ns belongs to the next window, so day-by-day slicing of a month returns each quote once.
        """
    def read_trades(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Read all trades as a numpy structured array (PyTrade dtype). The reader's to_ns bound is INCLUSIVE here: a trade stamped exactly to_ns is returned.
        """
    def read_trades_from(self, start_ts_ns: typing.SupportsInt | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Read trades starting from a given timestamp (nanoseconds). The reader's to_ns bound is inclusive.
        """
    def run(self, aggregators: list, n_threads: typing.SupportsInt | typing.SupportsIndex = 0, progress_callback: typing.Any = None, progress_interval_ms: typing.SupportsInt | typing.SupportsIndex = 1000) -> bool:
        """
        Run a panel of streaming aggregators over the tape in a single decompression pass. Each aggregator's onEvent fires once per event, then finalize() fires once at the end. An empty list is a no-op (no decompression). GIL released for the whole walk. n_threads=0 (default) is auto, resolved to min(blocks_per_segment/2, hardware_concurrency); n_threads=1 forces explicit single-thread; n_threads>1 partitions each segment at the compressed-block level via IAggregator::cloneEmpty()/merge() and is capped to the effective block count. Every thread count delivers in time order wherever n_threads=1 does: Sorted segments whose ranges overlap are merged event by event on one thread, and only the rest is partitioned. progress_callback, when set, fires inside the run loop at most once per progress_interval_ms with (pct: float in [0,1], cursor_ts_ns: int). Return False to cancel; raising stops the run and re-raises after finalize. Progress is reported only on the single-thread path (n_threads=1); multi-thread runs ignore the callback because per-event GIL re-acquisition would defeat the parallelism.
        """
    def segment_files(self) -> list:
        """
        Return list of segment file paths
        """
    def segments(self) -> list:
        """
        Return list of segment info dicts
        """
    def stats(self) -> dict:
        """
        Return reader statistics as a dict
        """
    def summary(self) -> dict:
        """
        Return a dict summarizing the dataset. first_event_ns and last_event_ns are the earliest and latest event of every Sorted segment (exact; a compressed one costs one block read); a segment without the Sorted flag contributes the first and last event it wrote, which need not be its extremes.
        """
    def symbols(self) -> set:
        """
        Return the set of available symbol IDs
        """
    def time_range(self) -> typing.Any:
        """
        Return (start_ns, end_ns) or None: the earliest and latest non-zero event timestamp, exact for Sorted segments; a segment without the Sorted flag contributes the first and last event it wrote. Same values as summary().
        """
class DataWriter:
    def __init__(self, output_dir: str, max_segment_mb: typing.SupportsInt | typing.SupportsIndex = 256, exchange_id: typing.SupportsInt | typing.SupportsIndex = 0, compression: str = 'none') -> None:
        """
        Create a DataWriter for binary log output
        """
    def close(self) -> None:
        """
        Close the writer and finalize all segments. Raises as flush() does
        """
    def current_segment_path(self) -> str:
        """
        Return the path of the current segment being written
        """
    def flush(self) -> None:
        """
        Flush buffered data to disk. Raises LrvxError E_IO_002 when some of the events did not reach it
        """
    def stats(self) -> dict:
        """
        Return writer statistics as a dict
        """
    def write_book(self, exchange_ts_ns: typing.SupportsInt | typing.SupportsIndex, recv_ts_ns: typing.SupportsInt | typing.SupportsIndex, seq: typing.SupportsInt | typing.SupportsIndex, symbol_id: typing.SupportsInt | typing.SupportsIndex, is_snapshot: bool = False, bids: typing.Any = None, asks: typing.Any = None, update_type: typing.SupportsInt | typing.SupportsIndex | None = None) -> bool:
        """
        Write a single book update. bids/asks are PyLevel structured arrays: price_raw and qty_raw are int64 at 1e8, side is ignored. An array with other fields raises TypeError and writes nothing. update_type is the record byte read_book_updates returns (0 snapshot, 1 delta, 2 top) and decides when given; is_snapshot is the older two-way form.
        """
    def write_books(self, headers: typing.Any, levels: typing.Any) -> int:
        """
        Batched book writer. Round-trip with DataReader.read_book_updates: event_type is its record byte (0 snapshot, 1 delta, 2 top). MergedTapeReader.read_books rows carry frame types (2, 3, 6) and need mapping first. ValueError, with nothing written, for any other event_type and for a row whose levels reach past the end of levels. An array with other fields raises TypeError and writes nothing.
        """
    def write_option_quotes(self, exchange_ts_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], recv_ts_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], mark_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], index_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ivs: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], open_interest: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], symbol_ids: typing.Annotated[numpy.typing.ArrayLike, numpy.uint32], bid_prices: typing.Any = None, ask_prices: typing.Any = None, underlying_prices: typing.Any = None, bid_sizes: typing.Any = None, ask_sizes: typing.Any = None, bid_ivs: typing.Any = None, ask_ivs: typing.Any = None) -> int:
        """
        Bulk-write option quotes. mark_prices/index_prices are doubles (PRICE_SCALE), ivs are doubles (e.g. 0.65), open_interest is a double (QUANTITY_SCALE). The rest are optional (None -> 0): bid_prices/ask_prices and bid_sizes/ask_sizes give the touch the fill model crosses; underlying_prices is the per-expiry forward (pricing/moneyness) vs index_prices (spot index); bid_ivs/ask_ivs are the vol at each touch. Returns the count written.
        """
    def write_trade(self, exchange_ts_ns: typing.SupportsInt | typing.SupportsIndex, recv_ts_ns: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, trade_id: typing.SupportsInt | typing.SupportsIndex, symbol_id: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Write a single trade record
        """
    def write_trades(self, exchange_ts_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], recv_ts_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], trade_ids: typing.Annotated[numpy.typing.ArrayLike, numpy.uint64], symbol_ids: typing.Annotated[numpy.typing.ArrayLike, numpy.uint32], sides: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> int:
        """
        Write trades from numpy arrays (vectorized). Returns number of trades written.
        """
class DeltaBookEncoder:
    """
    Encode a stream of L2 snapshots as anchor snapshots plus deltas. anchor_every=0 emits snapshots only; the existing tape format stores either type, so callers can safely persist the output.
    """
    def __init__(self, anchor_every: typing.SupportsInt | typing.SupportsIndex = 100) -> None:
        ...
    def encode(self, symbol_id: typing.SupportsInt | typing.SupportsIndex, bids: list, asks: list) -> dict:
        """
        Feed the encoder a full snapshot. Returns a dict with is_delta / bids / asks. The bids and asks lists carry BookLevel-shaped dicts with price_raw + qty_raw.
        """
    def reset(self, symbol_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def reset_all(self) -> None:
        ...
class DeltaBookReplayer:
    """
    Reverse of DeltaBookEncoder. Maintains current book state per symbol; given a stream of (type, bids, asks) tuples returns the reconstructed full snapshot at each step.
    """
    def __init__(self) -> None:
        ...
    def anchored(self, symbol_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Whether this symbol has seen a snapshot and is tracking a complete book.
        """
    def apply(self, type: typing.SupportsInt | typing.SupportsIndex, symbol_id: typing.SupportsInt | typing.SupportsIndex, bids: list, asks: list) -> dict:
        """
        Apply one event. type=0 snapshot, type=1 delta. Returns the reconstructed full snapshot for the symbol, with 'anchored' False when no snapshot has been seen yet -- in which case the delta is refused and the level lists come back empty, because merging it into nothing would produce a book missing everything before the entry point.
        """
    def reset(self, symbol_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def reset_all(self) -> None:
        ...
class Donchian:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex = 20) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def lower(self) -> float | None:
        ...
    @property
    def middle(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def upper(self) -> float | None:
        ...
    @property
    def value(self) -> float | None:
        ...
class EMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class EmpiricalLatency(LatencyModel):
    """
    Resample with replacement from observed values. Pass three lists of measured latencies (one per component).
    """
    def __init__(self, feed_samples: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = [], order_samples: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = [], fill_samples: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = [], seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def feed_delay(self) -> int:
        ...
    def fill_delay(self) -> int:
        ...
    def order_delay(self) -> int:
        ...
    def reset(self, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Re-seed the underlying RNG. No-op for deterministic models.
        """
class Engine:
    def __init__(self, initial_capital: typing.SupportsFloat | typing.SupportsIndex = 100000.0, fee_rate: typing.SupportsFloat | typing.SupportsIndex = 0.0001) -> None:
        ...
    def bar_count(self, symbol: str = '') -> int:
        ...
    def close(self, symbol: str = '') -> numpy.typing.NDArray[numpy.float64]:
        ...
    def high(self, symbol: str = '') -> numpy.typing.NDArray[numpy.float64]:
        ...
    def load_csv(self, path: str, symbol: str = '') -> None:
        ...
    def load_df(self, df: typing.Any, symbol: str = '') -> None:
        ...
    def load_ohlcv(self, data: dict, symbol: str = '') -> None:
        ...
    def low(self, symbol: str = '') -> numpy.typing.NDArray[numpy.float64]:
        ...
    def open(self, symbol: str = '') -> numpy.typing.NDArray[numpy.float64]:
        ...
    def resample(self, symbol: str, target: str, interval: str, label: str = 'start') -> None:
        ...
    def run(self, signals: SignalBuilder, default_symbol: typing.SupportsInt | typing.SupportsIndex = 0) -> Stats:
        ...
    def ts(self, symbol: str = '') -> numpy.typing.NDArray[numpy.int64]:
        ...
    def volume(self, symbol: str = '') -> numpy.typing.NDArray[numpy.float64]:
        ...
    @property
    def symbols(self) -> list:
        ...
class EventTypeStatsAggregator(_AggregatorHandle):
    """
    Per-symbol counters split by event kind (trade / book_snapshot / book_delta / book_top). Cheapest of the native aggregators; useful as the 'what's in this tape' overview.
    """
    def __init__(self, event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Structured numpy array with fields (symbol_id u4, trades u8, book_snapshots u8, book_deltas u8, book_tops u8). Sorted by symbol_id ascending. Empty until DataReader.run() has called finalize().
        """
class ExchangeCapabilities:
    batch_submit: bool
    close_position: bool
    fok: bool
    gtc: bool
    gtd: bool
    iceberg: bool
    ioc: bool
    oco: bool
    post_only: bool
    reduce_only: bool
    stop_limit: bool
    stop_market: bool
    take_profit_limit: bool
    take_profit_market: bool
    trailing_stop: bool
    def __init__(self) -> None:
        ...
class ExecutionListener:
    def __init__(self) -> None:
        ...
    def on_accepted(self, arg0: Order) -> None:
        ...
    def on_canceled(self, arg0: Order) -> None:
        ...
    def on_expired(self, arg0: Order) -> None:
        ...
    def on_filled(self, arg0: Order) -> None:
        ...
    def on_partially_filled(self, order: Order, fill_qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def on_pending_cancel(self, arg0: Order) -> None:
        ...
    def on_pending_trigger(self, arg0: Order) -> None:
        ...
    def on_rejected(self, order: Order, reason: str) -> None:
        ...
    def on_replaced(self, old_order: Order, new_order: Order) -> None:
        ...
    def on_submitted(self, arg0: Order) -> None:
        ...
    def on_trailing_stop_updated(self, order: Order, new_trigger: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def on_triggered(self, arg0: Order) -> None:
        ...
class Executor:
    def __init__(self) -> None:
        ...
    def cancel(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def cancel_all(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def capabilities(self) -> ExchangeCapabilities:
        ...
    def on_start(self) -> None:
        ...
    def on_stop(self) -> None:
        ...
    def replace(self, old_order_id: typing.SupportsInt | typing.SupportsIndex, new_order: Order) -> None:
        ...
    def submit(self, order: Order) -> None:
        ...
    def submit_oco(self, order1: Order, order2: Order) -> None:
        ...
class ExponentialLatency(LatencyModel):
    """
    Exponential per component, parameterised by mean. Heavy right tail by default.
    """
    def __init__(self, feed_mean_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, order_mean_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, fill_mean_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def feed_delay(self) -> int:
        ...
    def fill_delay(self) -> int:
        ...
    def order_delay(self) -> int:
        ...
    def reset(self, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Re-seed the underlying RNG. No-op for deterministic models.
        """
class FeeSchedule:
    @staticmethod
    def binance_um_futures() -> FeeSchedule:
        ...
    @staticmethod
    def bybit_linear() -> FeeSchedule:
        ...
    @staticmethod
    def deribit() -> FeeSchedule:
        ...
    @staticmethod
    def okx_swap() -> FeeSchedule:
        ...
    def __init__(self) -> None:
        ...
    def add_tier(self, min_notional_30d: typing.SupportsFloat | typing.SupportsIndex, maker_bps: typing.SupportsFloat | typing.SupportsIndex, taker_bps: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def bind_account(self, account: Account) -> None:
        """
        Bind an Account so 30d rolling notional reads from the account's aggregate counter instead of this schedule's internal one.
        """
    def clear_account_binding(self) -> None:
        ...
    def current_bps(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> tuple[float, float]:
        ...
    def current_tier_index(self, now_ns: typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        """
        The tier at now_ns; without it, at the latest time seen in record_fill or fee_for.
        """
    def fee_for(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, notional: typing.SupportsFloat | typing.SupportsIndex, is_maker: bool) -> float:
        ...
    def record_fill(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, notional: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def reset_rolling(self) -> None:
        ...
    def rolling_notional_30d(self) -> float:
        ...
    def tier_count(self) -> int:
        ...
    def tier_transition_ts_ns(self) -> list[int]:
        ...
    def tiers(self) -> list[FeeTier]:
        ...
class FeeTier:
    @property
    def maker_bps(self) -> float:
        ...
    @property
    def min_notional_30d(self) -> float:
        ...
    @property
    def taker_bps(self) -> float:
        ...
class FeedClockPolicy:
    """
    Members:
    
      WAIT_FOR_ALL
    
      FIRE_ON_ANY
    
      LEADER_FOLLOWER
    """
    FIRE_ON_ANY: typing.ClassVar[FeedClockPolicy]  # value = <FeedClockPolicy.FIRE_ON_ANY: 1>
    LEADER_FOLLOWER: typing.ClassVar[FeedClockPolicy]  # value = <FeedClockPolicy.LEADER_FOLLOWER: 2>
    WAIT_FOR_ALL: typing.ClassVar[FeedClockPolicy]  # value = <FeedClockPolicy.WAIT_FOR_ALL: 0>
    __members__: typing.ClassVar[dict[str, FeedClockPolicy]]  # value = {'WAIT_FOR_ALL': <FeedClockPolicy.WAIT_FOR_ALL: 0>, 'FIRE_ON_ANY': <FeedClockPolicy.FIRE_ON_ANY: 1>, 'LEADER_FOLLOWER': <FeedClockPolicy.LEADER_FOLLOWER: 2>}
    @typing.overload
    def __eq__(self, other: FeedClockPolicy) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: FeedClockPolicy) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class FillLiquidity:
    """
    Members:
    
      UNKNOWN
    
      MAKER
    
      TAKER
    """
    MAKER: typing.ClassVar[FillLiquidity]  # value = <FillLiquidity.MAKER: 1>
    TAKER: typing.ClassVar[FillLiquidity]  # value = <FillLiquidity.TAKER: 2>
    UNKNOWN: typing.ClassVar[FillLiquidity]  # value = <FillLiquidity.UNKNOWN: 0>
    __members__: typing.ClassVar[dict[str, FillLiquidity]]  # value = {'UNKNOWN': <FillLiquidity.UNKNOWN: 0>, 'MAKER': <FillLiquidity.MAKER: 1>, 'TAKER': <FillLiquidity.TAKER: 2>}
    @typing.overload
    def __eq__(self, other: FillLiquidity) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: FillLiquidity) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class FootprintBar:
    """
    Footprint bar for order flow analysis. Tracks bid/ask volume at each price level.
    """
    def __init__(self, tick_size: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def add_trade(self, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        ...
    def add_trades(self, prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8]) -> None:
        ...
    def clear(self) -> None:
        ...
    def highest_buying_pressure(self) -> float:
        ...
    def highest_selling_pressure(self) -> float:
        ...
    def levels(self) -> list:
        ...
    def num_levels(self) -> int:
        ...
    def strongest_imbalance(self, threshold: typing.SupportsFloat | typing.SupportsIndex = 0.7) -> typing.Any:
        ...
    def total_delta(self) -> float:
        ...
    def total_volume(self) -> float:
        ...
class FundingPayment:
    @property
    def amount(self) -> float:
        ...
    @property
    def mark_price(self) -> float:
        ...
    @property
    def position_signed(self) -> float:
        ...
    @property
    def rate(self) -> float:
        ...
    @property
    def symbol(self) -> int:
        ...
    @property
    def timestamp_ns(self) -> int:
        ...
class FundingSchedule:
    @staticmethod
    def binance_um_futures() -> FundingSchedule:
        ...
    @staticmethod
    def bitget_hourly() -> FundingSchedule:
        ...
    @staticmethod
    def bybit_linear() -> FundingSchedule:
        ...
    @staticmethod
    def constant(interval_ns: typing.SupportsInt | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex) -> FundingSchedule:
        ...
    @staticmethod
    def okx_swap() -> FundingSchedule:
        ...
    @staticmethod
    def tape(events: collections.abc.Sequence[tuple[typing.SupportsInt | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]]) -> FundingSchedule:
        ...
    @staticmethod
    def tape_by_symbol(entries: collections.abc.Sequence[FundingTapeEntry]) -> FundingSchedule:
        ...
    def __init__(self) -> None:
        ...
    def constant_rate(self) -> float:
        ...
    def interval_ns(self) -> int:
        ...
    def last_tick_ns(self) -> int:
        ...
    def load_tape(self, path: str) -> bool:
        """
        Read CSV with columns timestamp_ns, symbol, funding_rate. Returns True on success; after a False, lrvx.last_error() names the file that could not be opened.
        """
    def per_symbol_tape(self) -> list[FundingTapeEntry]:
        ...
    def reset(self) -> None:
        ...
    def set_constant_rate(self, rate: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def settlement_timestamps(self) -> list[int]:
        ...
    def tick(self, now_ns: typing.SupportsInt | typing.SupportsIndex, symbols: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex], positions: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], mark_prices: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex]) -> list[FundingPayment]:
        ...
class FundingTapeEntry:
    def __init__(self) -> None:
        ...
    @property
    def rate(self) -> float:
        ...
    @rate.setter
    def rate(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def symbol(self) -> int:
        ...
    @symbol.setter
    def symbol(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def timestamp_ns(self) -> int:
        ...
    @timestamp_ns.setter
    def timestamp_ns(self, arg1: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
class GaussianLatency(LatencyModel):
    """
    Independent normal samples per component, clamped to non-negative. Stddev <= 0 collapses the component to a deterministic mean.
    """
    def __init__(self, feed_mean_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, feed_stddev_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, order_mean_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, order_stddev_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, fill_mean_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, fill_stddev_ns: typing.SupportsFloat | typing.SupportsIndex = 0.0, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def feed_delay(self) -> int:
        ...
    def fill_delay(self) -> int:
        ...
    def order_delay(self) -> int:
        ...
    def reset(self, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Re-seed the underlying RNG. No-op for deterministic models.
        """
class GridSearch:
    def __init__(self) -> None:
        ...
    def add_axis(self, values: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex]) -> None:
        """
        Append an axis of parameter values. Total combinations is the product of axis lengths; the last axis varies fastest.
        """
    def params_for_index(self, index: typing.SupportsInt | typing.SupportsIndex) -> list[float]:
        ...
    def run(self) -> list:
        """
        Run the grid sequentially. Returns a list of dicts with keys 'index', 'params', 'stats'.
        """
    def set_factory(self, factory: typing.Any) -> None:
        """
        Callable[[List[float]], Dict[str, Any]] — receives one parameter point in axis order, returns a stats dict (the shape returned by BacktestRunner.run_csv).
        """
    def total(self) -> int:
        ...
class HMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Highest:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class History:
    """
    The last `capacity` values of a series, newest first: h[0] is the value pushed last, h[1] the one before. Once full, a push drops the oldest. NaN is stored as given.
    """
    def __getitem__(self, index: typing.SupportsInt | typing.SupportsIndex) -> float:
        ...
    def __init__(self, capacity: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Raises ValueError for a capacity below 1.
        """
    def __len__(self) -> int:
        ...
    def get(self, index: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        0 is the newest value. Raises IndexError outside 0 .. len - 1.
        """
    def push(self, value: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def capacity(self) -> int:
        ...
    @property
    def full(self) -> bool:
        ...
class Ichimoku:
    def __init__(self, tenkan_period: typing.SupportsInt | typing.SupportsIndex = 9, kijun_period: typing.SupportsInt | typing.SupportsIndex = 26, senkou_b_period: typing.SupportsInt | typing.SupportsIndex = 52) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def kijun(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def span_a(self) -> float | None:
        ...
    @property
    def span_b(self) -> float | None:
        ...
    @property
    def tenkan(self) -> float | None:
        ...
    @property
    def value(self) -> float | None:
        ...
class IndicatorGraph:
    def __init__(self) -> None:
        ...
    def add_node(self, name: str, deps: collections.abc.Sequence[str], fn: typing.Any) -> None:
        ...
    def bar_count(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def close(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def current(self, symbol: typing.SupportsInt | typing.SupportsIndex, name: str) -> float:
        ...
    def get(self, symbol: typing.SupportsInt | typing.SupportsIndex, name: str) -> typing.Any:
        ...
    def high(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def indicator(self, name: str, indicator: typing.Any, source: str = 'close') -> None:
        """
        Add a node that runs `indicator.compute(graph.<source>(sym))`. Sugar over add_node.
        """
    def invalidate(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def invalidate_all(self) -> None:
        ...
    def low(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def require(self, symbol: typing.SupportsInt | typing.SupportsIndex, name: str) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def reset_all(self) -> None:
        ...
    def set_bars(self, symbol: typing.SupportsInt | typing.SupportsIndex, close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64] | None = None, low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64] | None = None, volume: typing.Annotated[numpy.typing.ArrayLike, numpy.float64] | None = None) -> None:
        ...
    def step(self, symbol: typing.SupportsInt | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex, high: typing.SupportsFloat | typing.SupportsIndex | None = None, low: typing.SupportsFloat | typing.SupportsIndex | None = None, volume: typing.SupportsFloat | typing.SupportsIndex | None = None) -> None:
        ...
    def volume(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
        ...
class KAMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex, fast: typing.SupportsInt | typing.SupportsIndex = 2, slow: typing.SupportsInt | typing.SupportsIndex = 30) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Keltner:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex = 20, atr_period: typing.SupportsInt | typing.SupportsIndex = 10, multiplier: typing.SupportsFloat | typing.SupportsIndex = 2.0) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def lower(self) -> float | None:
        ...
    @property
    def middle(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def upper(self) -> float | None:
        ...
    @property
    def value(self) -> float | None:
        ...
class KillSwitch:
    def __init__(self) -> None:
        ...
    def check(self, signal: Signal) -> bool:
        ...
class Kurtosis:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class L3Book:
    def __init__(self) -> None:
        ...
    def add_order(self, order_id: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, side: str) -> str:
        ...
    def ask_at_price(self, price: typing.SupportsFloat | typing.SupportsIndex) -> float:
        ...
    def best_ask(self) -> typing.Any:
        ...
    def best_bid(self) -> typing.Any:
        ...
    def bid_at_price(self, price: typing.SupportsFloat | typing.SupportsIndex) -> float:
        ...
    def build_from_snapshot(self, orders: list) -> None:
        ...
    def export_snapshot(self) -> list:
        ...
    def modify_order(self, order_id: typing.SupportsInt | typing.SupportsIndex, new_quantity: typing.SupportsFloat | typing.SupportsIndex) -> str:
        ...
    def remove_order(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> str:
        ...
class LatencyDistribution:
    @staticmethod
    def constant(ns: typing.SupportsInt | typing.SupportsIndex) -> LatencyDistribution:
        ...
    @staticmethod
    def empirical(samples_ns: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex]) -> LatencyDistribution:
        ...
    @staticmethod
    def lognormal(median_ns: typing.SupportsInt | typing.SupportsIndex, sigma: typing.SupportsFloat | typing.SupportsIndex) -> LatencyDistribution:
        ...
    @staticmethod
    def uniform(lo_ns: typing.SupportsInt | typing.SupportsIndex, hi_ns: typing.SupportsInt | typing.SupportsIndex) -> LatencyDistribution:
        ...
    def __init__(self) -> None:
        ...
    def median_ns(self) -> int:
        ...
    def set_burst_correlation(self, rho: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def burst_correlation(self) -> float:
        ...
    @burst_correlation.setter
    def burst_correlation(self, arg1: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
class LatencyModel:
    """
    Abstract sampler. Subclasses implement feed_delay / order_delay / fill_delay returning non-negative nanoseconds.
    """
    def __init__(self) -> None:
        ...
    def feed_delay(self) -> int:
        ...
    def fill_delay(self) -> int:
        ...
    def order_delay(self) -> int:
        ...
    def reset(self, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Re-seed the underlying RNG. No-op for deterministic models.
        """
    def sample(self) -> LatencySample:
        """
        Composite draw. Returns a LatencySample.
        """
class LatencySample:
    """
    One draw from a LatencyModel covering feed, order, and fill in non-negative nanoseconds.
    """
    @typing.overload
    def __init__(self) -> None:
        ...
    @typing.overload
    def __init__(self, feed_ns: typing.SupportsInt | typing.SupportsIndex = 0, order_ns: typing.SupportsInt | typing.SupportsIndex = 0, fill_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def to_dict(self) -> dict:
        ...
    @property
    def feed_ns(self) -> int:
        ...
    @feed_ns.setter
    def feed_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def fill_ns(self) -> int:
        ...
    @fill_ns.setter
    def fill_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def order_ns(self) -> int:
        ...
    @order_ns.setter
    def order_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
class LegState:
    """
    Members:
    
      PENDING
    
      SUBMITTED
    
      PARTIALLY_FILLED
    
      FILLED
    
      CANCELLED
    
      FAILED
    """
    CANCELLED: typing.ClassVar[LegState]  # value = <LegState.CANCELLED: 4>
    FAILED: typing.ClassVar[LegState]  # value = <LegState.FAILED: 5>
    FILLED: typing.ClassVar[LegState]  # value = <LegState.FILLED: 3>
    PARTIALLY_FILLED: typing.ClassVar[LegState]  # value = <LegState.PARTIALLY_FILLED: 2>
    PENDING: typing.ClassVar[LegState]  # value = <LegState.PENDING: 0>
    SUBMITTED: typing.ClassVar[LegState]  # value = <LegState.SUBMITTED: 1>
    __members__: typing.ClassVar[dict[str, LegState]]  # value = {'PENDING': <LegState.PENDING: 0>, 'SUBMITTED': <LegState.SUBMITTED: 1>, 'PARTIALLY_FILLED': <LegState.PARTIALLY_FILLED: 2>, 'FILLED': <LegState.FILLED: 3>, 'CANCELLED': <LegState.CANCELLED: 4>, 'FAILED': <LegState.FAILED: 5>}
    @typing.overload
    def __eq__(self, other: LegState) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: LegState) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class LiquidationEngine:
    @staticmethod
    def binance_um_futures() -> LiquidationEngine:
        ...
    @staticmethod
    def bybit_linear() -> LiquidationEngine:
        ...
    @staticmethod
    def okx_swap() -> LiquidationEngine:
        ...
    def __init__(self) -> None:
        ...
    def account_count(self) -> int:
        ...
    def add_tier(self, min_notional: typing.SupportsFloat | typing.SupportsIndex, mm_fraction: typing.SupportsFloat | typing.SupportsIndex) -> LiquidationEngine:
        ...
    def adl_closeouts_count(self) -> int:
        ...
    def adl_enabled(self) -> bool:
        ...
    def adl_ranking(self) -> AdlRanking:
        ...
    def attach_account(self, account: Account) -> None:
        """
        Attach an Account so its positions participate in cross-margin MM checks. Multiple accounts may be attached.
        """
    def cascade_sizes_per_tick(self) -> list[int]:
        ...
    def close_position(self, account_id: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def deficits_paid_by_adl(self) -> list[float]:
        ...
    def deficits_paid_by_fund(self) -> list[float]:
        ...
    def detach_account(self, account_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def fund_balance_history(self) -> list[float]:
        ...
    def insurance_fund_balance(self) -> float:
        ...
    def insurance_payments_count(self) -> int:
        ...
    def liquidations_count(self) -> int:
        ...
    def mark_impact_model(self) -> MarkImpactModel:
        ...
    def mark_impact_weight(self) -> float:
        ...
    def max_cascade_depth(self) -> int:
        ...
    def on_mark(self, symbol: typing.SupportsInt | typing.SupportsIndex, mark_price: typing.SupportsFloat | typing.SupportsIndex) -> dict:
        ...
    def on_marks(self, marks: collections.abc.Sequence[tuple[typing.SupportsInt | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> dict:
        """
        Atomically update every attached account's mark for each (symbol, price) pair, then walk liquidations once per symbol. Returns aggregated outcome.
        """
    def open_position(self, account_id: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, entry_price: typing.SupportsFloat | typing.SupportsIndex, equity: typing.SupportsFloat | typing.SupportsIndex, contract_multiplier: typing.SupportsFloat | typing.SupportsIndex = 1.0, is_long_option: bool = False) -> None:
        ...
    def position_count(self) -> int:
        ...
    def reset_stats(self) -> None:
        ...
    def set_adl_enabled(self, enabled: bool) -> None:
        ...
    def set_adl_ranking(self, ranking: typing.Any) -> None:
        """
        Set the ADL queue ordering. Accepts an AdlRanking enum or a string name (pnl_ratio, binance, bybit, position_size).
        """
    def set_executor(self, executor: typing.Any) -> None:
        """
        Attach a SimulatedExecutor so liquidation orders route through it as market orders. A position has one at a time; what it traded is booked by the next on_mark of the symbol. Pass None to detach.
        """
    def set_insurance_fund_capital(self, capital: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        What the fund can pay. An infinite capital is a fund without a limit; a NaN raises ValueError and leaves the capital as it was.
        """
    def set_liquidation_slippage_bps(self, bps: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def set_mark_impact_model(self, model: typing.Any, weight: typing.SupportsFloat | typing.SupportsIndex = 0.3) -> None:
        """
        Configure mark-impact feedback after liquidations. Accepts a MarkImpactModel enum or a string name (none, book_anchored, book_only). `weight` is the blend factor used by book_anchored.
        """
    def set_max_cascade_depth(self, depth: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def ticks_to_first_adl(self) -> int:
        ...
class LiveQueuePositionEstimator:
    def __init__(self) -> None:
        ...
    def on_level_update(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, new_qty: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_order_cancelled(self, order_id: typing.SupportsInt | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_order_filled(self, order_id: typing.SupportsInt | typing.SupportsIndex, cumulative_fill: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_order_placed(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, order_id: typing.SupportsInt | typing.SupportsIndex, order_qty: typing.SupportsFloat | typing.SupportsIndex, level_qty_now: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_trade(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_trade_with_flag(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0, is_hidden: bool = False) -> None:
        ...
    def set_confidence_half_life_ns(self, half_life_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def set_hidden_order_policy(self, policy: str) -> None:
        ...
    def set_shrink_attribution_factor(self, factor: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def snapshot(self, order_id: typing.SupportsInt | typing.SupportsIndex, now_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> typing.Any:
        ...
    def tracked_order_count(self) -> int:
        ...
class Lowest:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class LrvxError(Exception):
    pass
class MACD:
    def __init__(self, fast: typing.SupportsInt | typing.SupportsIndex = 12, slow: typing.SupportsInt | typing.SupportsIndex = 26, signal: typing.SupportsInt | typing.SupportsIndex = 9) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def histogram(self) -> float | None:
        ...
    @property
    def line(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def signal(self) -> float | None:
        ...
    @property
    def value(self) -> float | None:
        ...
class MarginMode:
    """
    Members:
    
      Cross
    
      Isolated
    """
    Cross: typing.ClassVar[MarginMode]  # value = <MarginMode.Cross: 0>
    Isolated: typing.ClassVar[MarginMode]  # value = <MarginMode.Isolated: 1>
    __members__: typing.ClassVar[dict[str, MarginMode]]  # value = {'Cross': <MarginMode.Cross: 0>, 'Isolated': <MarginMode.Isolated: 1>}
    @typing.overload
    def __eq__(self, other: MarginMode) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: MarginMode) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class MarkImpactModel:
    """
    Members:
    
      None_
    
      BookAnchored
    
      BookOnly
    """
    BookAnchored: typing.ClassVar[MarkImpactModel]  # value = <MarkImpactModel.BookAnchored: 1>
    BookOnly: typing.ClassVar[MarkImpactModel]  # value = <MarkImpactModel.BookOnly: 2>
    None_: typing.ClassVar[MarkImpactModel]  # value = <MarkImpactModel.None_: 0>
    __members__: typing.ClassVar[dict[str, MarkImpactModel]]  # value = {'None_': <MarkImpactModel.None_: 0>, 'BookAnchored': <MarkImpactModel.BookAnchored: 1>, 'BookOnly': <MarkImpactModel.BookOnly: 2>}
    @typing.overload
    def __eq__(self, other: MarkImpactModel) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: MarkImpactModel) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class MarketDataRecorderHook:
    def __init__(self) -> None:
        ...
    def on_book_top(self, symbol: typing.SupportsInt | typing.SupportsIndex, bid: tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex] | None, ask: tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex] | None, ts_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        A top-of-book frame: bid / ask are (price, qty), or None for an empty side. Called only when a subclass defines it; snapshots and deltas keep going to on_book_update.
        """
    def on_book_update(self, symbol: typing.SupportsInt | typing.SupportsIndex, is_snapshot: bool, bids: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], asks: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], ts_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def on_start(self) -> None:
        ...
    def on_stop(self) -> None:
        ...
    def on_trade(self, arg0: TradeData) -> None:
        ...
class MarketProfile:
    """
    Market Profile (TPO) aggregator. Tracks price activity across time periods.
    """
    def __init__(self, tick_size: typing.SupportsFloat | typing.SupportsIndex, period_minutes: typing.SupportsInt | typing.SupportsIndex, session_start_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def add_trade(self, timestamp_ns: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        ...
    def add_trades(self, timestamps_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8]) -> None:
        ...
    def clear(self) -> None:
        ...
    def current_period(self) -> int:
        ...
    def initial_balance_high(self) -> float:
        ...
    def initial_balance_low(self) -> float:
        ...
    def is_poor_high(self) -> bool:
        ...
    def is_poor_low(self) -> bool:
        ...
    def levels(self) -> list:
        ...
    def num_levels(self) -> int:
        ...
    def poc(self) -> float:
        ...
    def single_prints(self) -> list:
        ...
    def value_area_high(self) -> float:
        ...
    def value_area_low(self) -> float:
        ...
class MergedTapeReader:
    def __init__(self, paths: collections.abc.Sequence[str], from_ns: typing.Any = None, to_ns: typing.Any = None, symbols: typing.Any = None, reorder_window_ns: typing.Any = None) -> None:
        """
        Open N `.lrvx` directories and expose a merged trade / book stream. Symbols are rekeyed into a global id space, keyed by (metadata.exchange, name). Ties on exchange_ts_ns are broken by tape order in `paths`. read_trades / read_books are eager — they materialise the merged arrays. `reorder_window_ns` (default 10s) is how late an event may stand, for stream_events and run, in a tape that has a segment without the Sorted flag; a later one raises LrvxError E_DATA_002.
        """
    def per_tape_stats(self) -> list:
        """
        Per-tape breakdown — useful for debugging an empty input.
        """
    def read_books(self) -> tuple:
        """
        (headers, levels) tuple. Headers carry global symbol_id; level_offset slices the levels array per event.
        """
    def read_trades(self) -> numpy.ndarray:
        """
        Merged trades as PyTrade structured numpy array, sorted by exchange_ts_ns; tie-break by tape order.
        """
    def run(self, aggregators: list) -> bool:
        """
        Run a panel of streaming aggregators over the merged tape stream in a single decompression pass. Same semantics as DataReader.run — events are seen with global-rewritten symbol ids; per-tape provenance is not surfaced to aggregators (reach for stream_events directly when needed).
        """
    def stream_events(self, on_trade: typing.Any = None, on_book: typing.Any = None, on_book_top: typing.Any = None) -> None:
        """
        Walk the merged stream via N-way heap merge, reading the tapes as it goes. Calls on_trade(exchange_ts_ns, recv_ts_ns, price_raw, qty_raw, symbol_id, tape_index, side) and on_book(exchange_ts_ns, recv_ts_ns, symbol_id, tape_index, is_snapshot, bids, asks) for snapshots and deltas. bids/asks are lists of (price_raw, qty_raw) tuples. A top-of-book frame goes to on_book_top(exchange_ts_ns, recv_ts_ns, symbol_id, tape_index, bid, ask) instead, bid/ask a (price_raw, qty_raw) tuple or None for an empty side, and is skipped when on_book_top is None. Returning False from any callback aborts the walk.
        """
    def summary(self) -> dict:
        """
        Aggregate stats: first_event_ns, last_event_ns, total_events, tape_count, symbol_count.
        """
    def symbol_table(self) -> list:
        """
        List of dicts: global_id, exchange, name, price_precision, qty_precision.
        """
    def time_range(self) -> tuple:
        """
        (min first_event_ns, max last_event_ns) across all tapes.
        """
class MultiFeedClock:
    def __init__(self, symbols: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex], policy: FeedClockPolicy = ..., timeout_ms: typing.SupportsInt | typing.SupportsIndex = 200, leader_symbol: typing.SupportsInt | typing.SupportsIndex = 0, staleness_budget_ms: typing.SupportsInt | typing.SupportsIndex = 200) -> None:
        ...
    def policy(self) -> FeedClockPolicy:
        ...
    def reset(self) -> None:
        ...
    def symbol_count(self) -> int:
        ...
    def tick(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, symbol_id: typing.SupportsInt | typing.SupportsIndex) -> dict:
        ...
class OHLCBinAggregator(_AggregatorHandle):
    """
    Time-bucketed price OHLC over trade events. For each cell, records open (earliest ts), close (latest ts), high (max), and low (min) of trade.price_raw. Empty buckets produce no row; forward-fill on the caller side if a dense series is needed. Books are ignored.
    """
    def __init__(self, bucket_ns: typing.SupportsInt | typing.SupportsIndex, by_symbol: bool = False, event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Structured numpy: (bucket_ts_ns i8, symbol_id u4, open_raw i8, high_raw i8, low_raw i8, close_raw i8). *_raw fields are fixed-point. Divide by Price::SCALE to get floats. symbol_id is 0 when by_symbol=False.
        """
class OptionType:
    """
    Members:
    
      CALL
    
      PUT
    """
    CALL: typing.ClassVar[OptionType]  # value = <OptionType.CALL: 0>
    PUT: typing.ClassVar[OptionType]  # value = <OptionType.PUT: 1>
    __members__: typing.ClassVar[dict[str, OptionType]]  # value = {'CALL': <OptionType.CALL: 0>, 'PUT': <OptionType.PUT: 1>}
    @typing.overload
    def __eq__(self, other: OptionType) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: OptionType) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class Order:
    close_position: bool
    order_type: str
    post_only: bool
    reduce_only: bool
    side: str
    time_in_force: str
    def __init__(self) -> None:
        ...
    @property
    def client_order_id(self) -> int:
        ...
    @client_order_id.setter
    def client_order_id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def created_at_ns(self) -> int:
        ...
    @created_at_ns.setter
    def created_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def exchange_ts_ns(self) -> int:
        ...
    @exchange_ts_ns.setter
    def exchange_ts_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def filled_quantity(self) -> float:
        ...
    @filled_quantity.setter
    def filled_quantity(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def id(self) -> int:
        ...
    @id.setter
    def id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def order_tag(self) -> int:
        ...
    @order_tag.setter
    def order_tag(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def price(self) -> float:
        ...
    @price.setter
    def price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def quantity(self) -> float:
        ...
    @quantity.setter
    def quantity(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def strategy_id(self) -> int:
        ...
    @strategy_id.setter
    def strategy_id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def symbol(self) -> int:
        ...
    @symbol.setter
    def symbol(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def trailing_bps(self) -> int:
        """
        Callback rate of a percent trailing stop (trailing_stop_percent), in basis points; 0 for a trailing stop with a fixed trailing_offset and for every other order.
        """
    @trailing_bps.setter
    def trailing_bps(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def trailing_offset(self) -> float:
        ...
    @trailing_offset.setter
    def trailing_offset(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def trigger_price(self) -> float:
        ...
    @trigger_price.setter
    def trigger_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
class OrderBook:
    def __init__(self, tick_size: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def apply_delta(self, bid_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], bid_quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ask_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ask_quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> None:
        """
        Apply an incremental book update
        """
    def apply_snapshot(self, bid_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], bid_quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ask_prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], ask_quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> None:
        """
        Apply a full book snapshot
        """
    def ask_at_price(self, price: typing.SupportsFloat | typing.SupportsIndex) -> float:
        ...
    def best_ask(self) -> typing.Any:
        """
        Best ask price or None
        """
    def best_bid(self) -> typing.Any:
        """
        Best bid price or None
        """
    def bid_at_price(self, price: typing.SupportsFloat | typing.SupportsIndex) -> float:
        ...
    def clear(self) -> None:
        ...
    def consume_asks(self, quantity: typing.SupportsFloat | typing.SupportsIndex) -> tuple:
        """
        Simulate market buy: returns (filled_qty, total_cost)
        """
    def consume_bids(self, quantity: typing.SupportsFloat | typing.SupportsIndex) -> tuple:
        """
        Simulate market sell: returns (filled_qty, total_cost)
        """
    def get_asks(self, max_levels: typing.SupportsInt | typing.SupportsIndex = 20) -> numpy.typing.NDArray[numpy.float64]:
        """
        Get ask levels as Nx2 array [price, qty]
        """
    def get_bids(self, max_levels: typing.SupportsInt | typing.SupportsIndex = 20) -> numpy.typing.NDArray[numpy.float64]:
        """
        Get bid levels as Nx2 array [price, qty]
        """
    def is_crossed(self) -> bool:
        ...
    def mid(self) -> typing.Any:
        """
        Mid price or None
        """
    def spread(self) -> typing.Any:
        """
        Bid-ask spread or None
        """
class OrderEventData:
    fill_role: str
    is_maker: bool
    market_position: str
    order_type: str
    reject_reason: str
    side: str
    status: str
    @property
    def accepted_at_ns(self) -> int:
        ...
    @accepted_at_ns.setter
    def accepted_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def canceled_at_ns(self) -> int:
        ...
    @canceled_at_ns.setter
    def canceled_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def distance_to_best_ticks(self) -> int:
        ...
    @distance_to_best_ticks.setter
    def distance_to_best_ticks(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def exchange_ts_ns(self) -> int:
        ...
    @exchange_ts_ns.setter
    def exchange_ts_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def expired_at_ns(self) -> int:
        ...
    @expired_at_ns.setter
    def expired_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def fill_price(self) -> float:
        ...
    @fill_price.setter
    def fill_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def fill_qty(self) -> float:
        ...
    @fill_qty.setter
    def fill_qty(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def first_fill_at_ns(self) -> int:
        ...
    @first_fill_at_ns.setter
    def first_fill_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def last_fill_at_ns(self) -> int:
        ...
    @last_fill_at_ns.setter
    def last_fill_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def order_id(self) -> int:
        ...
    @order_id.setter
    def order_id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def queue_ahead(self) -> float:
        ...
    @queue_ahead.setter
    def queue_ahead(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def queue_total(self) -> float:
        ...
    @queue_total.setter
    def queue_total(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def rejected_at_ns(self) -> int:
        ...
    @rejected_at_ns.setter
    def rejected_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def submitted_at_ns(self) -> int:
        ...
    @submitted_at_ns.setter
    def submitted_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def symbol_id(self) -> int:
        ...
    @symbol_id.setter
    def symbol_id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def triggered_at_ns(self) -> int:
        ...
    @triggered_at_ns.setter
    def triggered_at_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
class OrderEventKind:
    """
    Members:
    
      SUBMIT
    
      CANCEL
    
      MODIFY
    
      ACK
    
      REJECT
    
      EXPIRE
    """
    ACK: typing.ClassVar[OrderEventKind]  # value = <OrderEventKind.ACK: 4>
    CANCEL: typing.ClassVar[OrderEventKind]  # value = <OrderEventKind.CANCEL: 2>
    EXPIRE: typing.ClassVar[OrderEventKind]  # value = <OrderEventKind.EXPIRE: 6>
    MODIFY: typing.ClassVar[OrderEventKind]  # value = <OrderEventKind.MODIFY: 3>
    REJECT: typing.ClassVar[OrderEventKind]  # value = <OrderEventKind.REJECT: 5>
    SUBMIT: typing.ClassVar[OrderEventKind]  # value = <OrderEventKind.SUBMIT: 1>
    __members__: typing.ClassVar[dict[str, OrderEventKind]]  # value = {'SUBMIT': <OrderEventKind.SUBMIT: 1>, 'CANCEL': <OrderEventKind.CANCEL: 2>, 'MODIFY': <OrderEventKind.MODIFY: 3>, 'ACK': <OrderEventKind.ACK: 4>, 'REJECT': <OrderEventKind.REJECT: 5>, 'EXPIRE': <OrderEventKind.EXPIRE: 6>}
    @typing.overload
    def __eq__(self, other: OrderEventKind) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: OrderEventKind) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class OrderGroup:
    def __init__(self, parent_signal_id: typing.SupportsInt | typing.SupportsIndex = 0, policy: OrderGroupPolicy = ...) -> None:
        ...
    def add_limit_leg(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def add_market_leg(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def auto_dispatch(self, strategy: typing.Any) -> int:
        """
        Send every recommended action through the strategy's emit_cancel, emit_market_buy and emit_market_sell, each exactly once, until nothing is recommended; return the number sent. A call from inside an emit returns 0 and leaves the work to the outer call. If an emit raises, its action stays recommended.
        """
    def find_leg_by_order_id(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        ...
    def leg_count(self) -> int:
        ...
    def leg_filled(self, leg_index: typing.SupportsInt | typing.SupportsIndex) -> float:
        ...
    def leg_order_id(self, leg_index: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def leg_state(self, leg_index: typing.SupportsInt | typing.SupportsIndex) -> LegState:
        ...
    def mark_action_dispatched(self, leg_index: typing.SupportsInt | typing.SupportsIndex, kind: str) -> None:
        """
        Mark a leg's action ('cancel' or 'revert') as dispatched so it is not recommended again. Covers what the latest recommended_actions() offered for the leg; a fill recorded since then is offered next.
        """
    def pair_latency_decision(self, leader_submit_ts_ns: typing.SupportsInt | typing.SupportsIndex, leader_ack_ts_ns: typing.SupportsInt | typing.SupportsIndex, ack_received: bool = False) -> str:
        ...
    def parent_signal_id(self) -> int:
        ...
    def policy(self) -> OrderGroupPolicy:
        ...
    def precheck_submission(self, equity: typing.SupportsFloat | typing.SupportsIndex = 0.0, market_ref_prices: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex] = []) -> dict:
        ...
    def recommended_actions(self) -> list:
        """
        The actions to run next as dicts: first the cancels, then the reverts, each in leg order. A revert's qty is what filled on the leg and is not reverted yet.
        """
    def record_cancel(self, leg_index: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def record_failure(self, leg_index: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def record_fill(self, leg_index: typing.SupportsInt | typing.SupportsIndex, cumulative_qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def record_replace_accepted(self, leg_index: typing.SupportsInt | typing.SupportsIndex, new_order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def record_replace_rejected(self, leg_index: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def record_submit(self, leg_index: typing.SupportsInt | typing.SupportsIndex, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def set_pair_latency_budget_ns(self, budget_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def set_risk_limits(self, max_gross_notional: typing.SupportsFloat | typing.SupportsIndex = 0.0, max_concentration_pct: typing.SupportsFloat | typing.SupportsIndex = 0.0, max_leg_qty: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Limits that precheck_submission applies; zero is no limit. A NaN in any of them or a negative max_concentration_pct raises ValueError and leaves the limits as they were.
        """
    def state(self) -> OrderGroupState:
        ...
class OrderGroupPolicy:
    """
    Members:
    
      BEST_EFFORT
    
      ALL_OR_NOTHING
    
      ONE_SIDED
    """
    ALL_OR_NOTHING: typing.ClassVar[OrderGroupPolicy]  # value = <OrderGroupPolicy.ALL_OR_NOTHING: 1>
    BEST_EFFORT: typing.ClassVar[OrderGroupPolicy]  # value = <OrderGroupPolicy.BEST_EFFORT: 0>
    ONE_SIDED: typing.ClassVar[OrderGroupPolicy]  # value = <OrderGroupPolicy.ONE_SIDED: 2>
    __members__: typing.ClassVar[dict[str, OrderGroupPolicy]]  # value = {'BEST_EFFORT': <OrderGroupPolicy.BEST_EFFORT: 0>, 'ALL_OR_NOTHING': <OrderGroupPolicy.ALL_OR_NOTHING: 1>, 'ONE_SIDED': <OrderGroupPolicy.ONE_SIDED: 2>}
    @typing.overload
    def __eq__(self, other: OrderGroupPolicy) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: OrderGroupPolicy) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class OrderGroupState:
    """
    Members:
    
      PENDING
    
      SUBMITTED
    
      PARTIALLY_FILLED
    
      FILLED
    
      CANCELLED
    
      REVERTING
    
      FAILED
    """
    CANCELLED: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.CANCELLED: 4>
    FAILED: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.FAILED: 6>
    FILLED: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.FILLED: 3>
    PARTIALLY_FILLED: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.PARTIALLY_FILLED: 2>
    PENDING: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.PENDING: 0>
    REVERTING: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.REVERTING: 5>
    SUBMITTED: typing.ClassVar[OrderGroupState]  # value = <OrderGroupState.SUBMITTED: 1>
    __members__: typing.ClassVar[dict[str, OrderGroupState]]  # value = {'PENDING': <OrderGroupState.PENDING: 0>, 'SUBMITTED': <OrderGroupState.SUBMITTED: 1>, 'PARTIALLY_FILLED': <OrderGroupState.PARTIALLY_FILLED: 2>, 'FILLED': <OrderGroupState.FILLED: 3>, 'CANCELLED': <OrderGroupState.CANCELLED: 4>, 'REVERTING': <OrderGroupState.REVERTING: 5>, 'FAILED': <OrderGroupState.FAILED: 6>}
    @typing.overload
    def __eq__(self, other: OrderGroupState) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: OrderGroupState) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class OrderJourneyTracer:
    def __init__(self, max_orders: typing.SupportsInt | typing.SupportsIndex = 1000000, max_records_per_order: typing.SupportsInt | typing.SupportsIndex = 64, sample_rate: typing.SupportsFloat | typing.SupportsIndex = 1.0, sample_salt: typing.SupportsInt | typing.SupportsIndex = 11400714819323198485) -> None:
        ...
    def cancel_race_loss_rate(self) -> float:
        ...
    def clear(self) -> None:
        ...
    def journey(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Return the trace for one order as a numpy structured array.
        """
    def maker_fill_ratio(self) -> float:
        ...
    def median_ack_latency_ns(self) -> float:
        ...
    def median_time_to_first_fill_ns(self) -> float:
        ...
    def order_count(self) -> int:
        ...
    def record_count(self) -> int:
        ...
    def result(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Return the full trace as a numpy structured array, one row per event.
        """
class OrderTracker:
    def __init__(self) -> None:
        ...
    def active_count(self) -> int:
        """
        Number of active orders
        """
    def get(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Get order state dict or None
        """
    def is_active(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Check if order is active
        """
    def on_canceled(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Record order cancellation
        """
    def on_filled(self, order_id: typing.SupportsInt | typing.SupportsIndex, fill_quantity: typing.SupportsFloat | typing.SupportsIndex) -> bool:
        """
        Record order fill
        """
    def on_rejected(self, order_id: typing.SupportsInt | typing.SupportsIndex, reason: str) -> bool:
        """
        Record order rejection
        """
    def on_submitted(self, order_id: typing.SupportsInt | typing.SupportsIndex, exchange_order_id: str, client_order_id: str = '', *, quantity: typing.SupportsFloat | typing.SupportsIndex) -> bool:
        """
        Record order submission. The order is filled when its fills reach `quantity`.
        """
    def prune_terminal(self) -> None:
        """
        Remove terminal orders from memory
        """
    def total_count(self) -> int:
        """
        Total tracked orders
        """
class OrderValidator:
    def __init__(self) -> None:
        ...
    def validate(self, signal: Signal) -> bool:
        ...
class ParkinsonVol:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Partitioner:
    def __init__(self, data_dir: str) -> None:
        ...
    def partition_by_calendar(self, unit: str, warmup_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> list:
        ...
    def partition_by_duration(self, duration_ns: typing.SupportsInt | typing.SupportsIndex, warmup_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> list:
        ...
    def partition_by_event_count(self, num_partitions: typing.SupportsInt | typing.SupportsIndex) -> list:
        ...
    def partition_by_symbol(self, num_partitions: typing.SupportsInt | typing.SupportsIndex) -> list:
        ...
    def partition_by_time(self, num_partitions: typing.SupportsInt | typing.SupportsIndex, warmup_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> list:
        ...
    def partition_per_symbol(self) -> list:
        ...
class PeakAggregator(_AggregatorHandle):
    """
    Streaming top-N busiest fixed-width windows per scale. For each window_ns in the constructor list, finds the top_n time intervals that pack the most events into a window of that width. Peaks within 3*window_ns of a stronger one are deduped at finalize().
    """
    def __init__(self, window_ns_list: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex], top_n: typing.SupportsInt | typing.SupportsIndex = 10, oversample_factor: typing.SupportsInt | typing.SupportsIndex = 100, event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> dict:
        """
        dict[window_ns -> list[(count, start_ns)]] — peaks per scale, sorted by count descending after dedup.
        """
class PnLTracker:
    def __init__(self) -> None:
        ...
    def on_signal(self, signal: Signal) -> None:
        ...
class PoolReplay:
    def curve(self) -> AmmCurve:
        ...
    def drift_count(self) -> int:
        ...
    def skipped_count(self) -> int:
        ...
    def trade_count(self) -> int:
        ...
class PoolTape:
    def __init__(self) -> None:
        ...
    def checkpoint(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, reserve0: int, reserve1: int) -> None:
        ...
    def checkpoint_clmm(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, sqrt_price: int, liquidity: int, ticks: list = []) -> None:
        ...
    def descriptor_clmm(self, venue: typing.SupportsInt | typing.SupportsIndex, fee_pips: typing.SupportsInt | typing.SupportsIndex, base_dec: typing.SupportsInt | typing.SupportsIndex, quote_dec: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def descriptor_constant_product(self, fee_num: typing.SupportsInt | typing.SupportsIndex, fee_den: typing.SupportsInt | typing.SupportsIndex, base_dec: typing.SupportsInt | typing.SupportsIndex, quote_dec: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def descriptor_raydium_cp(self, trade_fee_rate: typing.SupportsInt | typing.SupportsIndex, creator_fee_rate: typing.SupportsInt | typing.SupportsIndex, creator_fee_on_input: bool, base_dec: typing.SupportsInt | typing.SupportsIndex, quote_dec: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def replay(self, base_idx: typing.SupportsInt | typing.SupportsIndex = 0, quote_idx: typing.SupportsInt | typing.SupportsIndex = 1, base_dec: typing.SupportsInt | typing.SupportsIndex = 18, quote_dec: typing.SupportsInt | typing.SupportsIndex = 18) -> PoolReplay:
        ...
    def swap(self, ts_ns: typing.SupportsInt | typing.SupportsIndex, base_for_quote: bool, amount_in: int) -> None:
        ...
class PositionGroupTracker:
    def __init__(self) -> None:
        ...
    def assign_to_group(self, position_id: typing.SupportsInt | typing.SupportsIndex, group_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Assign a position to a group
        """
    def close_position(self, position_id: typing.SupportsInt | typing.SupportsIndex, exit_price: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Close a position at exit price
        """
    def create_group(self, parent_id: typing.SupportsInt | typing.SupportsIndex = 0) -> int:
        """
        Create a position group, returns group id
        """
    def get_position(self, position_id: typing.SupportsInt | typing.SupportsIndex) -> typing.Any:
        """
        Get position dict or None
        """
    def group_net_position(self, group_id: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Net position for a group
        """
    def group_realized_pnl(self, group_id: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Realized PnL for a group
        """
    def group_unrealized_pnl(self, group_id: typing.SupportsInt | typing.SupportsIndex, current_price: typing.SupportsFloat | typing.SupportsIndex) -> float:
        """
        Unrealized PnL for a group at current price
        """
    def net_position(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Net position for symbol
        """
    def open_position(self, order_id: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        """
        Open a new individual position, returns position id
        """
    def open_position_count(self, symbol: typing.Any = None) -> int:
        """
        Count of open positions (optionally filtered by symbol)
        """
    def open_positions(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> list:
        """
        List of open position dicts for symbol
        """
    def partial_close(self, position_id: typing.SupportsInt | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, exit_price: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Partially close a position
        """
    def prune_closed(self) -> None:
        """
        Remove closed positions from memory
        """
    def realized_pnl(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Realized PnL for symbol
        """
    def total_realized_pnl(self) -> float:
        """
        Total realized PnL across all symbols
        """
class PositionTracker:
    def __init__(self, cost_basis: str = 'fifo') -> None:
        ...
    def avg_entry_price(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Average entry price for symbol
        """
    def on_fill(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Record a fill
        """
    def position(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Signed position for symbol
        """
    def realized_pnl(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        Realized PnL for symbol
        """
    def total_realized_pnl(self) -> float:
        """
        Total realized PnL across all symbols
        """
class QuantileAggregator(_AggregatorHandle):
    """
    Window-count distribution + quantile lookup. For each window_ns, observes the count of events inside a sliding window of that width at every event arrival, builds a histogram, and at finalize() resolves each requested quantile to the count threshold below which that fraction of observations lies.
    """
    def __init__(self, window_ns_list: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex], quantiles: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> dict:
        """
        dict[window_ns -> dict[quantile -> count]].
        """
class RMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class ROC:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class RSI:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class RateLimitEndpointFamily:
    """
    Members:
    
      Trading
    
      MarketData
    
      Account
    """
    Account: typing.ClassVar[RateLimitEndpointFamily]  # value = <RateLimitEndpointFamily.Account: 2>
    MarketData: typing.ClassVar[RateLimitEndpointFamily]  # value = <RateLimitEndpointFamily.MarketData: 1>
    Trading: typing.ClassVar[RateLimitEndpointFamily]  # value = <RateLimitEndpointFamily.Trading: 0>
    __members__: typing.ClassVar[dict[str, RateLimitEndpointFamily]]  # value = {'Trading': <RateLimitEndpointFamily.Trading: 0>, 'MarketData': <RateLimitEndpointFamily.MarketData: 1>, 'Account': <RateLimitEndpointFamily.Account: 2>}
    @typing.overload
    def __eq__(self, other: RateLimitEndpointFamily) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: RateLimitEndpointFamily) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class RateLimitPolicy:
    @staticmethod
    def binance_um_futures() -> RateLimitPolicy:
        ...
    @staticmethod
    def bybit_linear() -> RateLimitPolicy:
        ...
    @staticmethod
    def deribit() -> RateLimitPolicy:
        ...
    @staticmethod
    def okx_swap() -> RateLimitPolicy:
        ...
    def __init__(self) -> None:
        ...
    def add_bucket(self, name: str, window_ns: typing.SupportsInt | typing.SupportsIndex, capacity: typing.SupportsInt | typing.SupportsIndex, submit_weight: typing.SupportsInt | typing.SupportsIndex = 1, cancel_weight: typing.SupportsInt | typing.SupportsIndex = 1, replace_weight: typing.SupportsInt | typing.SupportsIndex = 2, family: RateLimitEndpointFamily = ..., query_weight: typing.SupportsInt | typing.SupportsIndex = 1) -> None:
        ...
    def add_family_bucket(self, family: RateLimitEndpointFamily, name: str, window_ns: typing.SupportsInt | typing.SupportsIndex, capacity: typing.SupportsInt | typing.SupportsIndex, query_weight: typing.SupportsInt | typing.SupportsIndex = 1) -> None:
        ...
    def ban_until_ns(self) -> int:
        ...
    def bucket_count(self) -> int:
        ...
    def bucket_states(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> list:
        ...
    def consecutive_rejects(self) -> int:
        ...
    def set_ban(self, after_consecutive_rejects: typing.SupportsInt | typing.SupportsIndex, ban_duration_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def try_consume(self, action: str, now_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
class RecordedLatency(LatencyModel):
    """
    The delays of a tape recorded live, for BacktestRunner(strategy_time='receive'). A record reaches the strategy at its own recv_ts_ns, and the answers of an exchange take as long as its last book did. Only the way of a request is not on the tape: that is order_ns. clock_offset_ns is added to the times of receipt, for a recorder whose clock was behind the exchange's. The delay is of each record, so feed_delay() and fill_delay() raise.
    """
    def __init__(self, order_ns: typing.SupportsInt | typing.SupportsIndex, clock_offset_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def feed_delay(self) -> int:
        ...
    def fill_delay(self) -> int:
        ...
    def order_delay(self) -> int:
        ...
    def reset(self, seed: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Re-seed the underlying RNG. No-op for deterministic models.
        """
    @property
    def clock_offset_ns(self) -> int:
        ...
class RiskManager:
    def __init__(self) -> None:
        ...
    def allow(self, signal: Signal) -> bool:
        ...
class RogersSatchellVol:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, open: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, open: typing.SupportsFloat | typing.SupportsIndex, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class RollingZScore:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Runner:
    def __init__(self, registry: SymbolRegistry, on_signal: typing.Any, threaded: bool = False) -> None:
        ...
    def add_strategy(self, strategy: Strategy) -> None:
        """
        Attach a strategy. Before start() or after stop(): LrvxError E_VAL_002 in between.
        """
    def attach_trace_recorder(self, recorder: typing.Any) -> None:
        ...
    def correct_position(self, strategy: Strategy, symbol: typing.Any, position: typing.SupportsFloat | typing.SupportsIndex, avg_entry_price: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Replace what `strategy` holds in `symbol` with the position of the account, after a time in which fills were not reported to this runner. `position` is signed (negative for a short) and `avg_entry_price` its average entry; with 0.0, a position of the same side keeps the entry it had. The realized PnL stays as it is and no callback runs. ValueError for a strategy that is not attached to this runner and for a position or an entry price that is not a finite number.
        """
    def drain(self) -> None:
        """
        Return once every strategy has been handed everything published so far (trades, books, bars, order events, the market data kept during a replace_strategy) and whatever those callbacks published in turn. A synchronous runner has nothing queued but what a replace_strategy kept, and returns at once otherwise, as does a runner that is not started. Stop the feed first: while it publishes faster than the callbacks run, there is always something left to wait for. Never call it from a strategy callback.
        """
    def on_bar(self, symbol: typing.Any, open: typing.SupportsFloat | typing.SupportsIndex, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex, volume: typing.SupportsFloat | typing.SupportsIndex = 0.0, buy_volume: typing.SupportsFloat | typing.SupportsIndex = 0.0, start_time_ns: typing.SupportsInt | typing.SupportsIndex = 0, end_time_ns: typing.SupportsInt | typing.SupportsIndex = 0, bar_type: typing.SupportsInt | typing.SupportsIndex = 0, bar_type_param: typing.SupportsInt | typing.SupportsIndex = 0, close_reason: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_book_snapshot(self, symbol: typing.Any, bid_prices: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], bid_qtys: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], ask_prices: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], ask_qtys: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def on_book_top(self, symbol: typing.Any, bid: tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex] | None, ask: tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex] | None, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Inject a touch-only frame. bid / ask are (price, qty) tuples; None means that side of the book is empty
        """
    def on_order_event(self, order_id: typing.SupportsInt | typing.SupportsIndex, symbol: typing.Any, side: str, status: str, order_type: str = 'limit', fill_qty: typing.SupportsFloat | typing.SupportsIndex = 0.0, fill_price: typing.SupportsFloat | typing.SupportsIndex = 0.0, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0, reject_reason: str = '', is_maker: bool = False, base_fee: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Report one order event a venue sent (a broker's order update or fill) to the strategy that issued the order, through the callbacks a backtest uses: PARTIALLY_FILLED and FILLED reach Strategy.on_fill(ctx, event) and only on_fill, every other status reaches Strategy.on_order_update(ctx, event). Each strategy has a position of its own, as in a backtest: the fill counts in the position of the strategy that issued the order, before on_fill runs, so ctx.position inside on_fill counts it. side is 'buy' or 'sell'; status and order_type are the names OrderEventData carries ('ACCEPTED', 'CANCELED', 'limit', ...); fill_qty and fill_price are this fill's own, not the order's running totals. base_fee is for a spot exchange that takes its fee out of the coins bought: how much of the coin it has kept of this fill, negative for a rebate. The position changes by fill_qty less base_fee, on_fill still says fill_qty, and the entry price and the realized PnL do not count the fee. Leave it 0 when the fee is paid in any other currency. What is left after a sale and is less than the symbol's lot_size counts as 0. A fee told of after its fill goes in as PARTIALLY_FILLED with fill_qty=0, and on_fill is not called. An order id no attached strategy issued goes to every strategy subscribed to the symbol and counts in no position. On a synchronous runner the callbacks run on the calling thread. On a threaded runner the event is queued and the callbacks run on the strategy's order-event consumer thread, after every trade, book and bar published before the report has been handed to that strategy; before start() and after stop() they run on the calling thread. ValueError for an unknown side, status or order type, and for a base_fee with a status that is not a fill.
        """
    def on_trade(self, symbol: typing.Any, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool, ts_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def order_closed(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Tell the runner an order has reached a terminal state (filled, cancelled by the venue, rejected, expired). While an executor or a pre-trade gate is attached the runner keeps every order that can rest and passed the gates: a modify is judged against that order and sent as it with its price and quantity changed. Call this from wherever the host learns the order is finished and the entry is dropped; a fill reported with on_order_event is counted on it and does not drop it. An id that is not on record is ignored; market, IOC and FOK orders are never kept. A modify that names an id not on record is not put to the gates nor sent to the executor, without an executor on_signal does not see it while a gate is attached, and lrvx.last_error() then says why, ending in [unknown_order].
        """
    def replace_strategy(self, index: typing.SupportsInt | typing.SupportsIndex, strategy: Strategy) -> None:
        """
        Swap the strategy at `index` while the runner goes on: on_stop of the old one, then on_start of the new one. Subscriptions, orders and positions stay. Market data that other threads bring in between is kept, and a thread of the runner hands it to the new strategy after its on_start; order events are delivered at once. Before start() and after stop() only the object changes and neither is called. LrvxError E_VAL_002 when the new strategy has other symbols than the old one, or while another thread is replacing the same strategy.
        """
    def replay_tape(self, path: str, simulator: SimulatedExecutor, *, tape_symbol_id: typing.Any = None, symbol: typing.Any = None, lock: typing.Any = None, after_event: typing.Any = None, on_start: typing.Any = None) -> dict:
        """
        Replay a `.lrvx` tape into this runner's strategies with `simulator` (a SimulatedExecutor) standing in for the venue, through the loop BacktestRunner.run_tape uses: every trade, book snapshot, book delta and top-of-book frame, in the tape's time order, moves the simulator's clock and reaches the simulator before the strategies, so an order resting in the simulator fills from the books as in a backtest of the same tape. The simulator is reset first, as at the start of a backtest run. With tape_symbol_id and symbol, only that tape symbol is replayed and its events are delivered under the registered `symbol`. `lock` (anything with acquire / release) is held while the simulator is shown an event and released before the strategies see it; `after_event()` is called after each event. `on_start()` is called once, after the simulator has been reset and before it is shown the first event: what is submitted to the simulator from then on is not wiped by the reset. On a threaded runner the replay waits, after each event, until the strategies have been handed it and again after `after_event()`, so an order meets the tape at the same event as on a synchronous runner. The strategies receive trades, book snapshots and tops; a live runner has no delta entry, so deltas reach the simulator only. Returns a dict: events, trades, books, book_deltas_not_delivered, skipped_option_quotes, skipped_pool_states.
        """
    def seed_position(self, strategy: Strategy, symbol: typing.Any, position: typing.SupportsFloat | typing.SupportsIndex, avg_entry_price: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Set what `strategy` holds in `symbol` before any fill is reported: the position an account already has when a host starts or restarts, which no on_order_event will tell of. `position` is signed (negative for a short) and `avg_entry_price` its average entry (0.0 when unknown). The strategy then reads it from self.position() and ctx.position, and the fills reported afterwards add to it. Positions are per strategy, so name the one the position belongs to. ValueError for a strategy that is not attached to this runner and for one that already holds a position in the symbol: a position is seeded once. 0 is accepted and changes nothing.
        """
    def set_executor(self, executor: Executor) -> None:
        """
        Attach an Executor, or detach it with None. TypeError when it does not define submit(order). A signal that needs a method it does not define is not sent, and lrvx.last_error() then ends in [unsupported_by_executor].
        """
    def set_kill_switch(self, ks: KillSwitch) -> None:
        ...
    @typing.overload
    def set_market_data_recorder(self, recorder: MarketDataRecorderHook) -> None:
        ...
    @typing.overload
    def set_market_data_recorder(self, recorder: BinaryLogRecorderHook) -> None:
        ...
    def set_order_validator(self, ov: OrderValidator) -> None:
        ...
    def set_pnl_tracker(self, tracker: PnLTracker) -> None:
        ...
    def set_risk_manager(self, rm: RiskManager) -> None:
        ...
    def set_storage_sink(self, sink: StorageSink) -> None:
        ...
    def set_trace_feed_ts_ns(self, feed_ts_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def start(self) -> None:
        """
        Start the runner. Does nothing while it runs. LrvxError E_VAL_002 from the moment stop() is called until it has returned, also in on_stop.
        """
    def stop(self) -> None:
        """
        Stop the runner: wait for the callbacks in progress, then call on_stop, each strategy's last callback unless another thread goes on reporting order events. A callback must not wait for on_stop. A threaded runner may drop the market data still queued; stop the feed and call drain() first to have it delivered. Returns at once while start() or another stop() is in progress; that start() stops the runner before it returns.
        """
    def trace_fill(self, order_id: typing.SupportsInt | typing.SupportsIndex, fill_id: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, fee: typing.SupportsFloat | typing.SupportsIndex, symbol_id: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex, liquidity: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def trace_order_event(self, order_id: typing.SupportsInt | typing.SupportsIndex, parent_signal_id: typing.SupportsInt | typing.SupportsIndex, symbol_id: typing.SupportsInt | typing.SupportsIndex, event_kind: typing.SupportsInt | typing.SupportsIndex, side: typing.SupportsInt | typing.SupportsIndex, order_type: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, flags: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
class SMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class ShannonEntropy:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex, bins: typing.SupportsInt | typing.SupportsIndex = 10) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Signal:
    order_type: str
    side: str
    def __init__(self) -> None:
        ...
    @property
    def liquidity(self) -> float:
        ...
    @liquidity.setter
    def liquidity(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def new_price(self) -> float:
        ...
    @new_price.setter
    def new_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def new_quantity(self) -> float:
        ...
    @new_quantity.setter
    def new_quantity(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def order_id(self) -> int:
        ...
    @order_id.setter
    def order_id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def post_only(self) -> bool:
        """
        The order may only rest, never take. True as well when time_in_force is "post_only".
        """
    @post_only.setter
    def post_only(self, arg0: bool) -> None:
        ...
    @property
    def price(self) -> float:
        ...
    @price.setter
    def price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def quantity(self) -> float:
        ...
    @quantity.setter
    def quantity(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def range_lower(self) -> float:
        ...
    @range_lower.setter
    def range_lower(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def range_upper(self) -> float:
        ...
    @range_upper.setter
    def range_upper(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def reduce_only(self) -> bool:
        """
        The order may only make the position smaller. close_position() sets it.
        """
    @reduce_only.setter
    def reduce_only(self, arg0: bool) -> None:
        ...
    @property
    def symbol(self) -> int:
        ...
    @symbol.setter
    def symbol(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def time_in_force(self) -> str:
        """
        "gtc", "ioc", "fok", "gtd" or "post_only". "gtc" on a signal that places no order.
        """
    @time_in_force.setter
    def time_in_force(self, arg0: str) -> None:
        ...
    @property
    def trailing_bps(self) -> int:
        ...
    @trailing_bps.setter
    def trailing_bps(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def trailing_offset(self) -> float:
        ...
    @trailing_offset.setter
    def trailing_offset(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def trigger_price(self) -> float:
        ...
    @trigger_price.setter
    def trigger_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
class SignalBuilder:
    def __init__(self) -> None:
        ...
    def __len__(self) -> int:
        ...
    def buy(self, ts: typing.SupportsInt | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str = '') -> None:
        ...
    def clear(self) -> None:
        ...
    def limit_buy(self, ts: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str = '') -> None:
        ...
    def limit_sell(self, ts: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str = '') -> None:
        ...
    def sell(self, ts: typing.SupportsInt | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str = '') -> None:
        ...
class SimulatedClock:
    """
    Simulated time source shared by a VenueStack. Monotonic: advance_to()
    with a timestamp at or before the current one is a no-op. Use reset()
    to move backwards.
    """
    def advance_to(self, ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Advance to `ns`. Ignored if `ns` is not ahead of the current time.
        """
    def now_ns(self) -> int:
        """
        Current simulated time in nanoseconds.
        """
    def reset(self, ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Set the clock to `ns`, backwards included.
        """
class SimulatedExecutor:
    def __init__(self) -> None:
        ...
    def advance_clock(self, timestamp_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Advance simulation clock to timestamp
        """
    def apply_latency_profile(self, name: str) -> None:
        """
        Apply a named latency profile: binance_um_futures, bybit_linear, okx_swap, deribit, idealized, adversarial.
        """
    def begin_bar_callback_window(self) -> None:
        """
        Open the bar-callback window: every order submitted while it is open is held instead of matched immediately, and released at the next bar's open; an order in the book that is modified meets no price before that open either. Call before invoking a strategy's bar callback by hand; always pair with end_bar_callback_window.
        """
    def bracket_state(self, bracket_id: typing.SupportsInt | typing.SupportsIndex) -> str:
        """
        Bracket state: pending_entry | entry_filled | tp_filled | stop_filled | canceled.
        """
    def cancel_all(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def cancel_bracket(self, bracket_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def cancel_order(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def clear_rate_limit_policy(self) -> None:
        ...
    def end_bar_callback_window(self) -> None:
        """
        Close the bar-callback window opened by begin_bar_callback_window.
        """
    def fills(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Get all fills as numpy structured array
        """
    def fills_list(self, first: typing.SupportsInt | typing.SupportsIndex = 0) -> list:
        """
        The fills as a list of dicts. `first` skips that many of the oldest: pass how many were read before to get only the new ones.
        """
    def fok_mode(self) -> str:
        ...
    def iceberg_hidden_remaining_raw(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> int:
        """
        Remaining hidden quantity (raw fixed-point) for an iceberg order.
        """
    def modify_order(self, order_id: typing.SupportsInt | typing.SupportsIndex, new_price: typing.SupportsFloat | typing.SupportsIndex, new_quantity: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex) -> str:
        """
        Replace a working order with its new price and quantity, as a Modify signal does in BacktestRunner: the trigger of a stop_market, tp_market or trailing_stop order moves to new_price, the limit of any other; new_quantity is what is left to work. An off-tick replacement, or an id that is no longer working, is refused and the order is left as it was. symbol is used only when the simulator does not hold the order. Returns what the simulator decided: 'accepted' when the replacement is working now; 'pending' when it waits on the replace ack latency or a venue outage, the original working meanwhile and the outcome arriving later as a REPLACED or REPLACE_REJECTED order event; 'refused' when it was rejected (off tick or lot, not working, rate limited) and the original is left as it was.
        """
    def on_bar(self, symbol: typing.SupportsInt | typing.SupportsIndex, close_price: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Feed a bar close price for order matching
        """
    def on_bar_ohlc(self, symbol: typing.SupportsInt | typing.SupportsIndex, open: typing.SupportsFloat | typing.SupportsIndex, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Feed a full OHLC bar: moves the market to the open (releasing any order held from the previous bar's callback there), then walks low -> high -> close so resting stops/targets match the intrabar extremes. Use this, not on_bar, when driving the executor by hand to reach the fills BacktestRunner.run_bars produces.
        """
    def on_best_levels(self, symbol: typing.SupportsInt | typing.SupportsIndex, bid_price: typing.SupportsFloat | typing.SupportsIndex, bid_qty: typing.SupportsFloat | typing.SupportsIndex, ask_price: typing.SupportsFloat | typing.SupportsIndex, ask_qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Feed both best levels in one call. Routed to the touch path: depth from the last on_book_snapshot survives instead of being replaced by a one-level book
        """
    def on_book_snapshot(self, symbol: typing.SupportsInt | typing.SupportsIndex, bid_levels: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], ask_levels: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]]) -> None:
        """
        Feed a full L2 snapshot. bid_levels and ask_levels are lists of (price, qty) tuples
        """
    def on_top_of_book(self, symbol: typing.SupportsInt | typing.SupportsIndex, bid: tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex] | None, ask: tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex] | None) -> None:
        """
        Feed a touch-only frame: moves the touch, keeps deeper depth from the last snapshot. bid / ask are (price, qty) tuples; None means that side of the book is empty
        """
    def on_trade(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        """
        Feed a trade for order matching
        """
    def on_trade_qty(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        """
        Feed a trade with quantity (enables queue-fill simulation)
        """
    def order_is_live(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        Whether the simulator still holds the order: resting, waiting on its trigger, or held for the next bar. False once it is filled, cancelled, rejected or expired, and for an id it never saw.
        """
    def reset(self) -> None:
        """
        Drop fills and run-scoped state while keeping installed configuration (slippage, queue model, latency, ...), so a second hand-driven run reports that run and not the sum of every run.
        """
    def set_bracket_child_arm_mode(self, mode: str) -> None:
        """
        Child-arm policy: 'on_full_fill' (default) arms TP+stop once on full entry fill; 'on_partial_fill' arms / resizes children incrementally on every partial.
        """
    def set_cancel_ack_latency(self, latency_ns: typing.SupportsInt | typing.SupportsIndex, jitter_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def set_cancel_ack_latency_distribution(self, dist: LatencyDistribution) -> None:
        ...
    def set_default_slippage(self, model: str, ticks: typing.SupportsInt | typing.SupportsIndex = 0, tick_size: typing.SupportsFloat | typing.SupportsIndex = 0.0, bps: typing.SupportsFloat | typing.SupportsIndex = 0.0, impact_coeff: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Configure default slippage. model: none|fixed_ticks|fixed_bps|volume_impact. tick_size is in price units (0.0 falls back to one raw price unit).
        """
    def set_fok_mode(self, mode: str) -> None:
        """
        FOK fill semantic: any_price (default) or single_price.
        """
    def set_iceberg_jitter_seed(self, seed: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Seed the size-jitter RNG for reproducible refresh sequences.
        """
    def set_iceberg_priority_mode(self, mode: str) -> None:
        """
        Queue priority on refresh: 'back' (default) or 'retain' (CME-style).
        """
    def set_iceberg_refresh_latency(self, latency_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Default refresh latency (ns) between a visible tranche filling and the next one being exposed. 0 = instant (most venues).
        """
    def set_iceberg_size_randomisation_pct(self, pct: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Per-refresh size jitter as a fraction (0.0 deterministic, 0.10 = ±10% uniform).
        """
    def set_lmm_bonus_multiplier(self, multiplier: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        TOP_PRO_LMM: LMM bonus multiplier on tail pro-rata distribution.
        """
    def set_lmm_orders(self, ids: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex]) -> None:
        """
        TOP_PRO_LMM: mark these order ids as Lead Market Makers.
        """
    def set_order_priority_multiplier(self, order_id: typing.SupportsInt | typing.SupportsIndex, multiplier: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        TOP_PRO_LMM / PRO_RATA_WITH_PRIORITY: per-order priority weight (default 1.0).
        """
    def set_queue_fifo_top_n(self, top_n: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        For pro_rata_with_fifo: first N orders at a level consume the trade FIFO; the rest is split pro-rata.
        """
    def set_queue_model(self, model: str, depth: typing.SupportsInt | typing.SupportsIndex = 1) -> None:
        """
        Configure queue simulation. model: none|tob|full|pro_rata|pro_rata_with_fifo|top_pro_lmm|pro_rata_with_priority
        """
    def set_queue_position_min_change_fraction(self, fraction: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Minimum fractional change in queue-ahead required to emit a queue-position event. 0.0 = every change, 1.0 = disable.
        """
    def set_rate_limit_policy(self, policy: RateLimitPolicy) -> None:
        """
        Attach a rate limit. The executor works with a copy of the policy: what is left of the limit is in `rate_limit_policy`.
        """
    def set_replace_ack_latency(self, latency_ns: typing.SupportsInt | typing.SupportsIndex, jitter_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def set_replace_ack_latency_distribution(self, dist: LatencyDistribution) -> None:
        ...
    def set_stp_group_membership(self, account_id: typing.SupportsInt | typing.SupportsIndex, group_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Opt an STP account into a group. group_id=0 removes the mapping.
        """
    def set_stp_mode(self, mode: str) -> None:
        """
        Self-trade prevention mode: none | cancel_newest | cancel_oldest | cancel_both | decrement.
        """
    def set_submit_ack_latency(self, latency_ns: typing.SupportsInt | typing.SupportsIndex, jitter_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    def set_submit_ack_latency_distribution(self, dist: LatencyDistribution) -> None:
        ...
    def set_symbol_registry(self, registry: typing.Any) -> None:
        """
        Read each symbol's tick and lot from this registry. An order priced off a known tick is rejected (reason price_off_tick, trigger_off_tick or trailing_offset_off_tick), one sized off a declared lot is rejected (quantity_off_lot), and slipped fills are snapped onto the tick against the order's owner. Pass None to stop checking.
        """
    def set_symbol_slippage(self, symbol: typing.SupportsInt | typing.SupportsIndex, model: str, ticks: typing.SupportsInt | typing.SupportsIndex = 0, tick_size: typing.SupportsFloat | typing.SupportsIndex = 0.0, bps: typing.SupportsFloat | typing.SupportsIndex = 0.0, impact_coeff: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Configure slippage for a specific symbol
        """
    def set_top_priority_share(self, share: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        TOP_PRO_LMM: fraction of each trade reserved for the queue-front order.
        """
    def set_venue_availability(self, availability: typing.Any) -> None:
        """
        Attach a VenueAvailability model. None to detach.
        """
    def stp_group_for(self, account_id: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def submit_bracket(self, bracket_id: typing.SupportsInt | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex, entry_side: str, entry_type: str, entry_price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, tp_side: str, tp_type: str, tp_price: typing.SupportsFloat | typing.SupportsIndex, stop_side: str, stop_type: str, stop_trigger_price: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Submit a native bracket order (entry + take-profit + stop). The simulator manages the state machine: what one exit trades comes off the other, and the one that closes the position cancels the other; cancelling cancels every live leg. Each leg has one price: the limit of a limit or iceberg leg, the trigger of a stop_market / tp_market leg, and both for a stop_limit / tp_limit leg. entry_type: any order type but trailing_stop. tp_type: limit|iceberg|tp_market|tp_limit. stop_type: stop_market|stop_limit. Anything else raises ValueError.
        """
    def submit_iceberg(self, order_id: typing.SupportsInt | typing.SupportsIndex, side: str, price: typing.SupportsFloat | typing.SupportsIndex, total_quantity: typing.SupportsFloat | typing.SupportsIndex, visible_quantity: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex = 1) -> None:
        """
        Submit a native iceberg order. Only visible_quantity is exposed; the hidden remainder refreshes automatically as the visible slice fills.
        """
    def submit_order(self, id: typing.SupportsInt | typing.SupportsIndex, side: str, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, type: str = 'market', symbol: typing.SupportsInt | typing.SupportsIndex = 1, tif: str = 'gtc', reduce_only: bool = False, expires_at_ns: typing.SupportsInt | typing.SupportsIndex = 0, account_id: typing.SupportsInt | typing.SupportsIndex = 0, trigger: typing.SupportsFloat | typing.SupportsIndex = 0.0, trailing_offset: typing.SupportsFloat | typing.SupportsIndex = 0.0, trailing_bps: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        """
        Submit an order to the simulated exchange. type: one of lrvx.ORDER_TYPE_NAMES (market|limit|stop_market|stop_limit|tp_market|tp_limit|trailing_stop|iceberg); anything else raises ValueError. tif: gtc|ioc|fok|gtd|post_only. reduce_only: only reduce existing position. expires_at_ns: GTD deadline. account_id: optional STP account identifier (default 0). trigger: trigger price for stop_market / stop_limit / tp_market / tp_limit (falls back to `price` when unset, which is unambiguous for the market-style conditionals). trailing_offset / trailing_bps: fixed-price or bps offset for trailing_stop (set exactly one).
        """
    @property
    def fill_count(self) -> int:
        ...
    @property
    def rate_limit_policy(self) -> RateLimitPolicy | None:
        """
        The policy the executor charges its orders to, `None` without a rate limit.
        """
class Skewness:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Slope:
    def __init__(self, length: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class Stats:
    def __getitem__(self, arg0: str) -> typing.Any:
        ...
    def __repr__(self) -> str:
        ...
    def to_dict(self) -> dict:
        ...
    @property
    def avg_loss(self) -> float:
        ...
    @property
    def avg_win(self) -> float:
        ...
    @property
    def calmar_ratio(self) -> float:
        ...
    @property
    def final_capital(self) -> float:
        ...
    @property
    def final_equity(self) -> float:
        ...
    @property
    def gross_loss(self) -> float:
        ...
    @property
    def gross_profit(self) -> float:
        ...
    @property
    def initial_capital(self) -> float:
        ...
    @property
    def losing_trades(self) -> int:
        ...
    @property
    def max_drawdown(self) -> float:
        ...
    @property
    def max_drawdown_pct(self) -> float:
        ...
    @property
    def net_pnl(self) -> float:
        ...
    @property
    def profit_factor(self) -> float:
        ...
    @property
    def return_pct(self) -> float:
        ...
    @property
    def sharpe_ratio(self) -> float:
        ...
    @property
    def sortino_ratio(self) -> float:
        ...
    @property
    def total_fees(self) -> float:
        ...
    @property
    def total_pnl(self) -> float:
        ...
    @property
    def total_trades(self) -> int:
        ...
    @property
    def unrealized_pnl(self) -> float:
        ...
    @property
    def win_rate(self) -> float:
        ...
    @property
    def winning_trades(self) -> int:
        ...
class Stochastic:
    def __init__(self, k_period: typing.SupportsInt | typing.SupportsIndex = 14, d_period: typing.SupportsInt | typing.SupportsIndex = 3) -> None:
        ...
    def compute(self, high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> dict:
        ...
    def reset(self) -> None:
        ...
    def update(self, high: typing.SupportsFloat | typing.SupportsIndex, low: typing.SupportsFloat | typing.SupportsIndex, close: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def d(self) -> float | None:
        ...
    @property
    def k(self) -> float | None:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class StorageSink:
    def __init__(self) -> None:
        ...
    def store(self, signal: Signal) -> None:
        ...
class Strategy:
    def __init__(self, symbols: list) -> None:
        ...
    def bar_ring_capacity(self) -> int:
        ...
    def bars_in_position(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        """
        Bar callbacks received while holding the symbol's current position, as ctx.bars_in_position reads it; 0 when flat.
        """
    def best_ask(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float | None:
        ...
    def best_bid(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float | None:
        ...
    def cancel_all_orders(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> None:
        ...
    def cancel_order(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def close_position(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def ctx(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> SymbolContext:
        ...
    def emit_cancel(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def emit_cancel_all(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def emit_close_position(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def emit_limit_buy(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_limit_buy_tif(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, tif: str = 'gtc') -> int:
        ...
    def emit_limit_sell(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_limit_sell_tif(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, tif: str = 'gtc') -> int:
        ...
    def emit_market_buy(self, symbol: typing.SupportsInt | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_market_sell(self, symbol: typing.SupportsInt | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_modify(self, order_id: typing.SupportsInt | typing.SupportsIndex, new_price: typing.SupportsFloat | typing.SupportsIndex, new_quantity: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def emit_provide_liquidity(self, pool: typing.SupportsInt | typing.SupportsIndex, price_lower: typing.SupportsFloat | typing.SupportsIndex, price_upper: typing.SupportsFloat | typing.SupportsIndex, liquidity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_stop_limit(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, limit_price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_stop_market(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_take_profit_limit(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, limit_price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_take_profit_market(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_trailing_stop(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, offset: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_trailing_stop_percent(self, symbol: typing.SupportsInt | typing.SupportsIndex, side: str, callback_bps: typing.SupportsInt | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def emit_withdraw_liquidity(self, pool: typing.SupportsInt | typing.SupportsIndex, liquidity: typing.SupportsFloat | typing.SupportsIndex) -> int:
        ...
    def entry_price(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float | None:
        """
        Quantity-weighted average entry of the symbol's open position, as ctx.entry_price reads it; None when flat.
        """
    def get_order_status(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def last_closed_bar(self, symbol_id: typing.SupportsInt | typing.SupportsIndex, bar_type: typing.SupportsInt | typing.SupportsIndex = 0, param: typing.SupportsInt | typing.SupportsIndex = 0) -> dict | None:
        """
        Return the last closed bar for (symbol, bar_type, param) or None if no bar of that timeframe has been emitted yet. bar_type: 0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi, 6=BpsRange. param: time bar interval in nanoseconds, the tick count, or for volume, Renko and range bars the threshold as a raw value (threshold * 10**8), as in the bar's bar_type_param. A bar_type outside 0..6 raises LrvxError E_VAL_002.
        """
    def last_n_closed_bars(self, symbol_id: typing.SupportsInt | typing.SupportsIndex, bar_type: typing.SupportsInt | typing.SupportsIndex, param: typing.SupportsInt | typing.SupportsIndex, n: typing.SupportsInt | typing.SupportsIndex) -> list:
        """
        Return the most recent up to n closed bars for the given (symbol, timeframe), oldest first. Returns an empty list until the aggregator has emitted at least one bar. A bar_type outside 0..6 raises LrvxError E_VAL_002.
        """
    def last_price(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float:
        ...
    def limit_buy(self, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None, tif: str = 'gtc') -> int:
        ...
    def limit_sell(self, price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None, tif: str = 'gtc') -> int:
        ...
    def market_buy(self, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def market_sell(self, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def mid_price(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float | None:
        ...
    def modify_order(self, order_id: typing.SupportsInt | typing.SupportsIndex, new_price: typing.SupportsFloat | typing.SupportsIndex, new_qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def on_bar(self, ctx: SymbolContext, bar: BarData) -> None:
        ...
    def on_book_update(self, ctx: SymbolContext) -> None:
        ...
    def on_fill(self, ctx: SymbolContext, event: OrderEventData) -> None:
        ...
    def on_market_position_change(self, ctx: SymbolContext, event: OrderEventData) -> None:
        ...
    def on_order_update(self, ctx: SymbolContext, event: OrderEventData) -> None:
        ...
    def on_queue_position_change(self, ctx: SymbolContext, event: OrderEventData) -> None:
        ...
    def on_start(self) -> None:
        ...
    def on_stop(self) -> None:
        ...
    def on_touch(self, ctx: SymbolContext) -> None:
        ...
    def on_trade(self, ctx: SymbolContext, trade: TradeData) -> None:
        ...
    def order_status(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> int:
        ...
    def pos(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float:
        ...
    def position(self, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> float:
        ...
    def set_bar_ring_capacity(self, n: typing.SupportsInt | typing.SupportsIndex) -> None:
        """
        Set how many closed bars each (symbol, timeframe) ring keeps; 0 is taken as 1. Lowering it trims every ring to its newest bars at once; raising it keeps the bars held. A capacity above 4294967295 raises LrvxError E_VAL_002 and leaves it unchanged.
        """
    def stop_limit(self, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, limit_price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def stop_market(self, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def take_profit_limit(self, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, limit_price: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def take_profit_market(self, side: str, trigger: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def trailing_stop(self, side: str, offset: typing.SupportsFloat | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    def trailing_stop_percent(self, side: str, callback_bps: typing.SupportsInt | typing.SupportsIndex, qty: typing.SupportsFloat | typing.SupportsIndex, symbol: str | typing.SupportsInt | typing.SupportsIndex | None = None) -> int:
        ...
    @property
    def primary_symbol_name(self) -> str:
        ...
    @property
    def symbol_names(self) -> list[str]:
        ...
    @property
    def symbols(self) -> list[int]:
        ...
class Symbol:
    @typing.overload
    def __eq__(self, arg0: object) -> bool:
        ...
    @typing.overload
    def __eq__(self, arg0: object) -> bool:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __int__(self) -> int:
        ...
    def __repr__(self) -> str:
        ...
    def __str__(self) -> str:
        ...
    @property
    def exchange(self) -> str:
        ...
    @property
    def expiry_ns(self) -> int | None:
        ...
    @property
    def id(self) -> int:
        ...
    @property
    def instrument_type(self) -> str:
        ...
    @property
    def lot_size(self) -> float | None:
        """
        The quantity step the symbol was registered with, or None.
        """
    @property
    def name(self) -> str:
        ...
    @property
    def option_type(self) -> str | None:
        ...
    @property
    def strike(self) -> float | None:
        ...
    @property
    def tick_size(self) -> float:
        ...
    @property
    def underlying(self) -> str | None:
        ...
class SymbolContext:
    symbol: str
    def __init__(self) -> None:
        ...
    def book_spread(self) -> float | None:
        ...
    def is_flat(self) -> bool:
        ...
    def is_long(self) -> bool:
        ...
    def is_short(self) -> bool:
        ...
    @property
    def bars_in_position(self) -> int:
        """
        Bar callbacks received while holding the current position, the bar on which it is first seen counting as 1; 0 when flat, 1 again after a flip.
        """
    @bars_in_position.setter
    def bars_in_position(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def best_ask(self) -> float | None:
        ...
    @best_ask.setter
    def best_ask(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def best_bid(self) -> float | None:
        ...
    @best_bid.setter
    def best_bid(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def entry_price(self) -> float | None:
        """
        Quantity-weighted average entry of the open position: an add moves it, a partial close leaves it, a flip sets it to the flipping fill's price. None when flat.
        """
    @entry_price.setter
    def entry_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def last_touch_ns(self) -> int:
        ...
    @last_touch_ns.setter
    def last_touch_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def last_trade_price(self) -> float:
        ...
    @last_trade_price.setter
    def last_trade_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def last_update_ns(self) -> int:
        ...
    @last_update_ns.setter
    def last_update_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def mid_price(self) -> float | None:
        ...
    @mid_price.setter
    def mid_price(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def position(self) -> float:
        ...
    @position.setter
    def position(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def symbol_id(self) -> int:
        ...
    @symbol_id.setter
    def symbol_id(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def unrealized_pnl(self) -> float:
        ...
    @unrealized_pnl.setter
    def unrealized_pnl(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
class SymbolRegistry:
    def __init__(self) -> None:
        ...
    def add_symbol(self, exchange: str, symbol: str, tick_size: typing.SupportsFloat | typing.SupportsIndex | None = None, lot_size: typing.SupportsFloat | typing.SupportsIndex | None = None, *, instrument_type: str = 'spot', underlying: str | None = None, strike: typing.SupportsFloat | typing.SupportsIndex | None = None, expiry_ns: typing.SupportsInt | typing.SupportsIndex | None = None, option_type: str | None = None) -> Symbol:
        """
        Register a symbol. A backtest rejects orders off a supplied tick_size or lot_size. An option requires strike, expiry_ns (Unix nanoseconds), and option_type.
        """
    def find_symbols(self, *, exchange: str | None = None, underlying: str | None = None, instrument_type: str | None = None, option_type: str | None = None, strike_min: typing.SupportsFloat | typing.SupportsIndex | None = None, strike_max: typing.SupportsFloat | typing.SupportsIndex | None = None, expiry_from_ns: typing.SupportsInt | typing.SupportsIndex | None = None, expiry_to_ns: typing.SupportsInt | typing.SupportsIndex | None = None) -> list[Symbol]:
        """
        Find symbols matching all supplied filters, with inclusive ranges and exact names. Sort by expiry, strike, option type (call before put), and id, with missing values first.
        """
    def lot_size(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float | None:
        """
        The quantity step the entry holds now (given to add_symbol or applied from the venue), or None when it declares none and quantities are not checked.
        """
    def symbol_count(self) -> int:
        ...
    def tick_size(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> float:
        """
        The price tick the entry holds now: the one given to add_symbol, one a connector read from the venue and applied since, or the 0.01 a symbol registered without a tick gets for its book. See tick_size_declared.
        """
    def tick_size_declared(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> bool:
        """
        True when order prices on the symbol are checked against tick_size: a tick was given at registration or applied from the venue.
        """
class TEMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class TapeRef:
    content_hash: str
    path: str
    @typing.overload
    def __init__(self) -> None:
        ...
    @typing.overload
    def __init__(self, path: str, content_hash: str = '', first_event_ns: typing.SupportsInt | typing.SupportsIndex = 0, last_event_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
    @property
    def first_event_ns(self) -> int:
        ...
    @first_event_ns.setter
    def first_event_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def last_event_ns(self) -> int:
        ...
    @last_event_ns.setter
    def last_event_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
class TraceReader:
    def __init__(self, path: str) -> None:
        ...
    def read_all_fills(self) -> list:
        ...
    def read_all_order_events(self) -> list:
        ...
    def read_all_signals(self) -> list:
        ...
    @property
    def run_ended_ns(self) -> int:
        ...
    @property
    def run_started_ns(self) -> int:
        ...
    @property
    def strategy_hash(self) -> str:
        ...
    @property
    def strategy_id(self) -> str:
        ...
    @property
    def tape_refs(self) -> list:
        ...
class TraceRecorder:
    def __init__(self, path: str, strategy_id: str = '', strategy_hash: str = '', run_started_ns: typing.SupportsInt | typing.SupportsIndex = 0, tape_refs: collections.abc.Sequence[TapeRef] = [], overwrite: bool = False, flush_every: typing.SupportsInt | typing.SupportsIndex = 1) -> None:
        ...
    def close(self) -> None:
        ...
    def set_run_ended_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def write_fill(self, run_ts_ns: typing.SupportsInt | typing.SupportsIndex, feed_ts_ns: typing.SupportsInt | typing.SupportsIndex = 0, order_id: typing.SupportsInt | typing.SupportsIndex = 0, fill_id: typing.SupportsInt | typing.SupportsIndex = 0, price_raw: typing.SupportsInt | typing.SupportsIndex = 0, qty_raw: typing.SupportsInt | typing.SupportsIndex = 0, fee_raw: typing.SupportsInt | typing.SupportsIndex = 0, symbol_id: typing.SupportsInt | typing.SupportsIndex = 0, side: typing.SupportsInt | typing.SupportsIndex = 0, liquidity: FillLiquidity = ...) -> None:
        ...
    def write_order_event(self, run_ts_ns: typing.SupportsInt | typing.SupportsIndex, feed_ts_ns: typing.SupportsInt | typing.SupportsIndex = 0, order_id: typing.SupportsInt | typing.SupportsIndex = 0, parent_signal_id: typing.SupportsInt | typing.SupportsIndex = 0, price_raw: typing.SupportsInt | typing.SupportsIndex = 0, qty_raw: typing.SupportsInt | typing.SupportsIndex = 0, symbol_id: typing.SupportsInt | typing.SupportsIndex = 0, event_kind: OrderEventKind = ..., side: typing.SupportsInt | typing.SupportsIndex = 0, order_type: typing.SupportsInt | typing.SupportsIndex = 0, flags: typing.SupportsInt | typing.SupportsIndex = 0, reason: str = '') -> None:
        ...
    def write_signal(self, run_ts_ns: typing.SupportsInt | typing.SupportsIndex, feed_ts_ns: typing.SupportsInt | typing.SupportsIndex = 0, signal_id: typing.SupportsInt | typing.SupportsIndex = 0, flags: typing.SupportsInt | typing.SupportsIndex = 0, strength_raw: typing.SupportsInt | typing.SupportsIndex = 0, name: str = '', symbol_ids: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = [], payload: bytes = b'') -> None:
        ...
class TradeData:
    is_buy: bool
    side: str
    symbol_name: str
    def __init__(self) -> None:
        ...
    @property
    def exchange_ts_ns(self) -> int:
        ...
    @exchange_ts_ns.setter
    def exchange_ts_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def price(self) -> float:
        ...
    @price.setter
    def price(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def quantity(self) -> float:
        ...
    @quantity.setter
    def quantity(self, arg0: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    @property
    def symbol(self) -> int:
        ...
    @symbol.setter
    def symbol(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def timestamp_ns(self) -> int:
        ...
    @timestamp_ns.setter
    def timestamp_ns(self, arg0: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
class VenueAvailability:
    def __init__(self) -> None:
        ...
    def auto_random_outages(self, per_day: typing.SupportsFloat | typing.SupportsIndex, mean_duration_ns: typing.SupportsInt | typing.SupportsIndex, on_open_orders: str = 'cancel_all', seed: typing.SupportsInt | typing.SupportsIndex = 12648430) -> VenueAvailability:
        ...
    def book_updates_allowed(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
    def cancels_allowed(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
    def consume_wrong_side_recovery_bps(self) -> float:
        ...
    def is_up(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
    def latency_multiplier(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> float:
        ...
    def schedule_outage(self, start_ns: typing.SupportsInt | typing.SupportsIndex, duration_ns: typing.SupportsInt | typing.SupportsIndex, on_open_orders: str = 'cancel_all', gtc_ttl_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> VenueAvailability:
        ...
    def schedule_outage_ex(self, start_ns: typing.SupportsInt | typing.SupportsIndex, duration_ns: typing.SupportsInt | typing.SupportsIndex, outage_type: str = 'total', on_open_orders: str = 'cancel_all', gtc_ttl_ns: typing.SupportsInt | typing.SupportsIndex = 0, degradation_latency_multiplier: typing.SupportsFloat | typing.SupportsIndex = 1.0, wrong_side_recovery_bps: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> VenueAvailability:
        ...
    def submits_allowed(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
    def trades_allowed(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> bool:
        ...
class VenueExecutor:
    """
    Executor handed out by VenueStack.executor(). Same simulated
    engine as standalone SimulatedExecutor, but the instance is
    owned by the venue stack and shares its account, fees, funding,
    liquidation, and rate-limit policy. Use this when you want to
    drive the venue-realistic stack from Python — RL envs, paper
    brokers, custom Strategy harnesses.
    """
    def cancel_all(self, symbol: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def cancel_order(self, order_id: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def clear_fills(self) -> None:
        """
        Discard every fill recorded so far. `fills_list()` and `fill_count` read the same accumulating buffer as the plain PySimulatedExecutor wrapper; nothing resets it between runs on its own, so a caller that reuses one executor across repeated episodes (an RL training loop, a walk-forward fold) must call this explicitly or fills keep growing forever.
        """
    def clear_rate_limit_policy(self) -> None:
        ...
    def fills_list(self, first: typing.SupportsInt | typing.SupportsIndex = 0) -> list:
        """
        The fills recorded on this executor as a list of dicts. `first` skips that many of the oldest: pass how many were read before to get only the new ones.
        """
    def on_bar(self, symbol: typing.SupportsInt | typing.SupportsIndex, close_price: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Feed a bar close for order matching.
        """
    def on_trade(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        """
        Feed a trade tick for order matching.
        """
    def on_trade_qty(self, symbol: typing.SupportsInt | typing.SupportsIndex, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        """
        Feed a trade tick with quantity (enables queue-fill simulation).
        """
    def record_order_events(self, action: collections.abc.Callable) -> list:
        """
        Call `action` and return the order events it caused, in order, as a list of dicts with `order_id`, `symbol`, `status` (`ACCEPTED`, `FILLED`, `CANCELED`, `REJECTED`, `REJECTED_RATE_LIMIT`, ...), `reason` (why the venue refused, may be empty) and `timestamp_ns`. Changes of the queue or market position of a resting order are left out.
        """
    def reset(self) -> None:
        """
        Drop orders, fills, the market state and everything else a run leaves behind. The configuration stays, and the rate limit starts again as it was installed. The clock is not touched: set it with VenueStack.clock().reset().
        """
    def set_rate_limit_policy(self, policy: RateLimitPolicy) -> None:
        """
        Attach a rate limit. The executor works with a copy of the policy: what is left of the limit is in `rate_limit_policy`.
        """
    def set_venue_availability(self, venue_availability: VenueAvailability) -> None:
        ...
    def submit_order(self, id: typing.SupportsInt | typing.SupportsIndex, side: str, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, type: str = 'market', symbol: typing.SupportsInt | typing.SupportsIndex = 1, tif: str = 'gtc', reduce_only: bool = False, expires_at_ns: typing.SupportsInt | typing.SupportsIndex = 0, account_id: typing.SupportsInt | typing.SupportsIndex = 0, trigger: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        """
        Submit an order. side: buy|sell. type: one of lrvx.ORDER_TYPE_NAMES (market|limit|stop_market|stop_limit|tp_market|tp_limit|trailing_stop|iceberg); anything else raises ValueError. tif: gtc|ioc|fok|gtd|post_only. trigger: arming price for the conditional types, defaulting to `price`.
        """
    @property
    def fill_count(self) -> int:
        ...
    @property
    def rate_limit_policy(self) -> RateLimitPolicy | None:
        """
        The policy the executor charges its orders to, `None` without a rate limit.
        """
class VenueStack:
    """
    Single-call venue-realistic backtest stack.
    
    Use one of the factory methods to obtain a fully-wired stack (executor + account + liquidation + fees + funding + rate limits + venue availability). The bare SimulatedExecutor() constructor remains for unit tests of the executor itself; for backtests of real strategies always go through a venue factory below.
    """
    @staticmethod
    def binance_um_futures(account_id: typing.SupportsInt | typing.SupportsIndex, equity: typing.SupportsFloat | typing.SupportsIndex) -> VenueStack:
        ...
    @staticmethod
    def bybit_linear(account_id: typing.SupportsInt | typing.SupportsIndex, equity: typing.SupportsFloat | typing.SupportsIndex) -> VenueStack:
        ...
    @staticmethod
    def deribit(account_id: typing.SupportsInt | typing.SupportsIndex, equity: typing.SupportsFloat | typing.SupportsIndex) -> VenueStack:
        ...
    @staticmethod
    def from_venue(name: str, account_id: typing.SupportsInt | typing.SupportsIndex, equity: typing.SupportsFloat | typing.SupportsIndex) -> VenueStack:
        """
        Dispatcher by venue name. Accepts binance_um_futures, bybit_linear, okx_swap, deribit (case-insensitive). Returns an empty stack on unknown name; check via venue_name().
        """
    @staticmethod
    def okx_swap(account_id: typing.SupportsInt | typing.SupportsIndex, equity: typing.SupportsFloat | typing.SupportsIndex) -> VenueStack:
        ...
    def account(self) -> Account:
        ...
    def clock(self) -> SimulatedClock:
        ...
    def executor(self) -> VenueExecutor:
        ...
    def fees(self) -> FeeSchedule:
        ...
    def funding(self) -> FundingSchedule:
        ...
    def liquidation(self) -> LiquidationEngine:
        ...
    def venue(self) -> VenueAvailability:
        ...
    def venue_name(self) -> str:
        ...
class VolSurface:
    """
    SVI implied-volatility surface: a term structure of calibrated slices that interpolates vol in total-variance space. Mark a backtest to this instead of a flat vol.
    """
    def __init__(self) -> None:
        ...
    def add_slice(self, t: typing.SupportsFloat | typing.SupportsIndex, a: typing.SupportsFloat | typing.SupportsIndex, b: typing.SupportsFloat | typing.SupportsIndex, rho: typing.SupportsFloat | typing.SupportsIndex, m: typing.SupportsFloat | typing.SupportsIndex, sigma: typing.SupportsFloat | typing.SupportsIndex) -> None:
        """
        Add a calibrated SVI slice at expiry t (years). ValueError unless t > 0, b >= 0, -1 < rho < 1, sigma > 0 and the total variance is non-negative at every strike.
        """
    def implied_vol(self, log_moneyness: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex) -> float:
        """
        Black-Scholes implied vol at (log-moneyness, expiry).
        """
    def is_calendar_free(self, k_lo: typing.SupportsFloat | typing.SupportsIndex = -1.5, k_hi: typing.SupportsFloat | typing.SupportsIndex = 1.5, samples: typing.SupportsInt | typing.SupportsIndex = 50) -> bool:
        """
        True when total variance is non-decreasing in time (no calendar arbitrage).
        """
    def slice_count(self) -> int:
        ...
    def total_variance(self, log_moneyness: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex) -> float:
        """
        Total implied variance at (log-moneyness, expiry).
        """
class VolumeBinAggregator(_AggregatorHandle):
    """
    Time-bucketed trade quantity sum. Same bucketing structure as BinCountAggregator but sums trade.qty_raw per cell instead of counting. Books are ignored (no scalar qty per book event).
    """
    def __init__(self, bucket_ns: typing.SupportsInt | typing.SupportsIndex, by_side: bool = False, by_symbol: bool = False, event_filter: AggregatorEventFilter = ..., symbol_filter: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex] = []) -> None:
        ...
    def result(self) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
        """
        Structured numpy: (bucket_ts_ns i8, symbol_id u4, side u1, qty_raw i8). qty_raw is fixed-point — divide by Quantity::SCALE to get floats.
        """
class VolumeProfile:
    """
    Volume Profile aggregator. Tracks volume distribution across price levels.
    """
    def __init__(self, tick_size: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def add_trade(self, price: typing.SupportsFloat | typing.SupportsIndex, quantity: typing.SupportsFloat | typing.SupportsIndex, is_buy: bool) -> None:
        ...
    def add_trades(self, prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8]) -> None:
        ...
    def clear(self) -> None:
        ...
    def levels(self) -> list:
        ...
    def num_levels(self) -> int:
        ...
    def poc(self) -> float:
        ...
    def total_delta(self) -> float:
        ...
    def total_volume(self) -> float:
        ...
    def value_area_high(self) -> float:
        ...
    def value_area_low(self) -> float:
        ...
    def volume_at(self, price: typing.SupportsFloat | typing.SupportsIndex) -> float:
        ...
class WMA:
    def __init__(self, period: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def compute(self, input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
        ...
    def reset(self) -> None:
        ...
    def update(self, value: typing.SupportsFloat | typing.SupportsIndex) -> float | None:
        ...
    @property
    def count(self) -> int:
        ...
    @property
    def ready(self) -> bool:
        ...
    @property
    def value(self) -> float | None:
        ...
class WalkForwardRunner:
    def __init__(self, registry: typing.Any, fee_rate: typing.SupportsFloat | typing.SupportsIndex = 0.0004, initial_capital: typing.SupportsFloat | typing.SupportsIndex = 10000.0, mode: str = 'anchored', train_size: typing.Any = None, test_size: typing.Any = None, step: typing.Any = None, min_train_size: typing.Any = 0) -> None:
        ...
    def run_bars(self, start_time_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], end_time_ns: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], open: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], volume: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], symbol: str | typing.SupportsInt | typing.SupportsIndex, bar_type: typing.SupportsInt | typing.SupportsIndex = 0, bar_type_param: typing.SupportsInt | typing.SupportsIndex = 0) -> list:
        """
        Walk-forward over a sequence of full OHLCV bars. Each fold dispatches BarEvents through Strategy.on_bar with open / high / low / close / volume preserved. Bars must be sorted by end_time_ns. bar_type: 0=Time, 1=Tick, 2=Volume, 3=Renko, 4=Range, 5=HeikinAshi.
        """
    def run_csv(self, path: str, symbol: str | typing.SupportsInt | typing.SupportsIndex) -> list:
        """
        Walk-forward over an OHLCV CSV. Bars are dispatched to the strategy as synthetic trade events at close price — useful for on_trade strategies. For on_bar strategies that need open/high/low/volume, use run_bars().
        """
    def set_strategy_factory(self, factory: typing.Any) -> None:
        """
        Callable[[int], Strategy] — receives fold_index, returns a fresh Strategy instance per fold (called twice per fold: train + test). Anything else raises TypeError.
        """
class _AggregatorHandle:
    pass
class _ExecOrderType:
    """
    Members:
    
      Market
    
      Limit
    """
    Limit: typing.ClassVar[_ExecOrderType]  # value = <_ExecOrderType.Limit: 1>
    Market: typing.ClassVar[_ExecOrderType]  # value = <_ExecOrderType.Market: 0>
    __members__: typing.ClassVar[dict[str, _ExecOrderType]]  # value = {'Market': <_ExecOrderType.Market: 0>, 'Limit': <_ExecOrderType.Limit: 1>}
    @typing.overload
    def __eq__(self, other: _ExecOrderType) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: _ExecOrderType) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class _ExecSide:
    """
    Members:
    
      Buy
    
      Sell
    """
    Buy: typing.ClassVar[_ExecSide]  # value = <_ExecSide.Buy: 0>
    Sell: typing.ClassVar[_ExecSide]  # value = <_ExecSide.Sell: 1>
    __members__: typing.ClassVar[dict[str, _ExecSide]]  # value = {'Buy': <_ExecSide.Buy: 0>, 'Sell': <_ExecSide.Sell: 1>}
    @typing.overload
    def __eq__(self, other: _ExecSide) -> bool:
        ...
    @typing.overload
    def __eq__(self, other: typing.Any) -> bool:
        ...
    def __getstate__(self) -> int:
        ...
    def __hash__(self) -> int:
        ...
    def __index__(self) -> int:
        ...
    def __init__(self, value: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __int__(self) -> int:
        ...
    @typing.overload
    def __ne__(self, other: _ExecSide) -> bool:
        ...
    @typing.overload
    def __ne__(self, other: typing.Any) -> bool:
        ...
    def __repr__(self) -> str:
        ...
    def __setstate__(self, state: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    def __str__(self) -> str:
        ...
    @property
    def name(self) -> str:
        ...
    @property
    def value(self) -> int:
        ...
class _ExecutionAlgoBase:
    def clear_pending(self) -> None:
        ...
    def is_done(self) -> bool:
        ...
    def observe_volume(self, qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def pending(self) -> list:
        """
        Return the pending child-order list as a Python list of dicts.
        """
    def report_fill(self, qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def report_late_fill(self, qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def report_unfilled(self, qty: typing.SupportsFloat | typing.SupportsIndex) -> None:
        ...
    def step(self, now_ns: typing.SupportsInt | typing.SupportsIndex) -> None:
        ...
    @property
    def filled_qty(self) -> float:
        ...
    @property
    def remaining_qty(self) -> float:
        ...
    @property
    def submitted_qty(self) -> float:
        ...
    @property
    def target_qty(self) -> float:
        ...
class _IcebergExecutorNative(_ExecutionAlgoBase):
    def __init__(self, target_qty: typing.SupportsFloat | typing.SupportsIndex, side: _ExecSide, visible_qty: typing.SupportsFloat | typing.SupportsIndex, first_order_id: typing.SupportsInt | typing.SupportsIndex, lot_size: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex = 0, type: _ExecOrderType = ..., limit_price: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        ...
class _POVExecutorNative(_ExecutionAlgoBase):
    def __init__(self, target_qty: typing.SupportsFloat | typing.SupportsIndex, side: _ExecSide, participation_rate: typing.SupportsFloat | typing.SupportsIndex, first_order_id: typing.SupportsInt | typing.SupportsIndex, lot_size: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex = 0, type: _ExecOrderType = ..., limit_price: typing.SupportsFloat | typing.SupportsIndex = 0.0, min_slice_qty: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        ...
class _PortfolioRiskAggregator:
    """
    C++-backed aggregator. Public Python users go through lrvx.portfolio_risk.PortfolioRiskAggregator which preserves the existing dataclass surface.
    """
    def __init__(self, rules: _PortfolioRiskRules = ..., initial_equity: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        ...
    def check_order(self, strategy: str, notional: typing.SupportsFloat | typing.SupportsIndex, side: str) -> typing.Any:
        ...
    def remove(self, name: str) -> None:
        ...
    def reset_kill_switch(self) -> None:
        ...
    def snapshot(self) -> dict:
        ...
    def update(self, name: str, realized_pnl: typing.SupportsFloat | typing.SupportsIndex = 0.0, unrealized_pnl: typing.SupportsFloat | typing.SupportsIndex = 0.0, fees: typing.SupportsFloat | typing.SupportsIndex = 0.0, gross_exposure: typing.SupportsFloat | typing.SupportsIndex = 0.0, net_exposure: typing.SupportsFloat | typing.SupportsIndex = 0.0, trade_count: typing.SupportsInt | typing.SupportsIndex = 0, field_mask: typing.SupportsInt | typing.SupportsIndex = 63) -> None:
        ...
class _PortfolioRiskRules:
    """
    Internal C++-backed risk rules struct.
    """
    def __init__(self) -> None:
        ...
    @property
    def max_concentration_pct(self) -> float | None:
        ...
    @max_concentration_pct.setter
    def max_concentration_pct(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def max_daily_loss(self) -> float | None:
        ...
    @max_daily_loss.setter
    def max_daily_loss(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def max_drawdown_pct(self) -> float | None:
        ...
    @max_drawdown_pct.setter
    def max_drawdown_pct(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
    @property
    def max_gross_exposure(self) -> float | None:
        ...
    @max_gross_exposure.setter
    def max_gross_exposure(self, arg0: typing.SupportsFloat | typing.SupportsIndex | None) -> None:
        ...
class _TWAPExecutorNative(_ExecutionAlgoBase):
    def __init__(self, target_qty: typing.SupportsFloat | typing.SupportsIndex, side: _ExecSide, first_order_id: typing.SupportsInt | typing.SupportsIndex, lot_size: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex = 0, type: _ExecOrderType = ..., limit_price: typing.SupportsFloat | typing.SupportsIndex = 0.0, duration_ns: typing.SupportsInt | typing.SupportsIndex = 0, slice_count: typing.SupportsInt | typing.SupportsIndex = 0, start_time_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> None:
        ...
class _VWAPExecutorNative(_ExecutionAlgoBase):
    def __init__(self, target_qty: typing.SupportsFloat | typing.SupportsIndex, side: _ExecSide, volume_curve: collections.abc.Sequence[tuple[typing.SupportsInt | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], first_order_id: typing.SupportsInt | typing.SupportsIndex, lot_size: typing.SupportsFloat | typing.SupportsIndex, symbol: typing.SupportsInt | typing.SupportsIndex = 0, type: _ExecOrderType = ..., limit_price: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> None:
        ...
def _inspect_tape_native(path: str) -> dict:
    ...
def _tape_diff_native(left: str, right: str, max_mismatches: typing.SupportsInt | typing.SupportsIndex = 16, field_tolerance_ns: typing.SupportsInt | typing.SupportsIndex = 0) -> typing.Any:
    """
    Internal C++-backed tape diff. Returns a dict the public wrapper in lrvx.tape converts to a TapeDiff dataclass.
    """
def adf(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], max_lag: typing.SupportsInt | typing.SupportsIndex = 4, regression: str = 'c') -> dict:
    ...
def adx(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 14) -> dict:
    ...
def aggregate_heikin_ashi_bars(timestamps: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8], interval_seconds: typing.SupportsFloat | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
    """
    Aggregate trades into Heikin-Ashi bars
    """
def aggregate_range_bars(timestamps: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8], range_size: typing.SupportsFloat | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
    """
    Aggregate trades into range bars
    """
def aggregate_renko_bars(timestamps: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8], brick_size: typing.SupportsFloat | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
    """
    Aggregate trades into renko bars
    """
def aggregate_tick_bars(timestamps: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8], tick_count: typing.SupportsInt | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
    """
    Aggregate trades into tick bars
    """
def aggregate_time_bars(timestamps: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8], interval_seconds: typing.SupportsFloat | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
    """
    Aggregate trades into time bars
    """
def aggregate_volume_bars(timestamps: typing.Annotated[numpy.typing.ArrayLike, numpy.int64], prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], quantities: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], is_buy: typing.Annotated[numpy.typing.ArrayLike, numpy.uint8], volume_threshold: typing.SupportsFloat | typing.SupportsIndex) -> numpy.ndarray[typing.Any, numpy.dtype[numpy.void]]:
    """
    Aggregate trades into volume bars
    """
def aroon(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> dict:
    ...
def atr(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def autocorrelation(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], window: typing.SupportsInt | typing.SupportsIndex, lag: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def bar_returns(signal_long: typing.Annotated[numpy.typing.ArrayLike, numpy.int8], signal_short: typing.Annotated[numpy.typing.ArrayLike, numpy.int8], log_returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
    ...
def baw_price(option_type: OptionType, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> float:
    """
    Barone-Adesi-Whaley American price: European value plus a closed-form early-exercise premium. Cheaper than a fine tree, so preferred for greeks via finite differences. Returns the European price for calls with carry >= rate and carry >= 0 and for puts with rate <= 0 and carry <= 0. Calls with carry == rate < 0 use the usual formula. Calls with rate < carry < 0 and puts with rate < 0 < carry can have two exercise boundaries. Here the result is only a lower bound, the larger of the European price and intrinsic value. Use binomial_price to model both boundaries.
    """
def binomial_price(option_type: OptionType, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0, steps: typing.SupportsInt | typing.SupportsIndex = 200, american: bool = True) -> float:
    """
    Cox-Ross-Rubinstein binomial price. american=True checks early exercise at every node (American premium); american=False is a European lattice that converges to bs_price as steps grows.
    """
def bollinger(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 20, stddev: typing.SupportsFloat | typing.SupportsIndex = 2.0) -> dict:
    ...
def bootstrap_ci(data: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], confidence: typing.SupportsFloat | typing.SupportsIndex = 0.95, num_samples: typing.SupportsInt | typing.SupportsIndex = 10000) -> tuple[float, float, float]:
    """
    Bootstrap confidence interval, returns (lower, median, upper)
    """
def bs_price(option_type: OptionType, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> float:
    """
    Generalized Black-Scholes-Merton price. t in years; rate=discount r; carry=cost-of-carry b (0 for crypto/Black-76). Returns discounted intrinsic for expired or zero-vol inputs.
    """
def bs_price_discrete_dividends(option_type: OptionType, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex, dividends: collections.abc.Sequence[tuple[typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]]) -> float:
    """
    European price on a stock paying discrete cash dividends (escrowed model). dividends is a list of (t_years, amount) paid before expiry; their present value is subtracted from spot. A dividend lowers a call and lifts a put.
    """
def bs_vega(spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> float:
    """
    Black-Scholes vega (call/put identical).
    """
def build_surface_as_of(quotes: collections.abc.Sequence[tuple[typing.SupportsInt | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex, typing.SupportsFloat | typing.SupportsIndex]], asof_ns: typing.SupportsInt | typing.SupportsIndex, *, window_ns: typing.SupportsInt | typing.SupportsIndex) -> VolSurface:
    """
    Build the VolSurface as it was at asof_ns from (ts_ns, t, log_moneyness, iv) quotes: no quote stamped later is used, and none stamped more than window_ns before the newest one that is. window_ns is the time one pass over the option chain takes, 0 when a snapshot has a single timestamp. t is years of 365 days from ts_ns; the slices count from asof_ns. Expiries with < 5 strikes are skipped.
    """
def calibrate_svi(log_moneyness: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], total_variance: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex]) -> dict:
    """
    Calibrate a raw-SVI slice to observed (log-moneyness, total-variance) points by least squares. Needs >= 5 points. Returns dict(a, b, rho, m, sigma). Total variance is iv**2 * t.
    """
def cci(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 20) -> numpy.typing.NDArray[numpy.float64]:
    ...
def chop(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 14) -> numpy.typing.NDArray[numpy.float64]:
    ...
def cmo(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def correlation(x: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], y: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> float:
    """
    Pearson correlation coefficient
    """
def cost_of_carry(rate: typing.SupportsFloat | typing.SupportsIndex, dividend_yield: typing.SupportsFloat | typing.SupportsIndex = 0.0, borrow_rate: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> float:
    """
    Cost-of-carry b = rate - dividend_yield - borrow_rate. Crypto/Black-76 pass all zero; equity nets the financing pieces; FX passes the foreign rate as dividend_yield.
    """
def crossed_above(a_prev: typing.SupportsFloat | typing.SupportsIndex | None, a: typing.SupportsFloat | typing.SupportsIndex | None, b_prev: typing.SupportsFloat | typing.SupportsIndex | None, b: typing.SupportsFloat | typing.SupportsIndex | None) -> bool:
    """
    True when a was at or below b on the previous step and is strictly above it now. For a level, pass it as both b_prev and b. None or NaN anywhere is no cross.
    """
def crossed_below(a_prev: typing.SupportsFloat | typing.SupportsIndex | None, a: typing.SupportsFloat | typing.SupportsIndex | None, b_prev: typing.SupportsFloat | typing.SupportsIndex | None, b: typing.SupportsFloat | typing.SupportsIndex | None) -> bool:
    """
    True when a was at or above b on the previous step and is strictly below it now. None or NaN anywhere is no cross.
    """
def cvd(open: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], volume: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
    ...
def deflated_sharpe(returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], trial_sharpes: typing.Annotated[numpy.typing.ArrayLike, numpy.float64] | None = None) -> dict:
    """
    Deflated Sharpe ratio. `returns` is the selected strategy's per-period return series; `trial_sharpes` holds the per-period Sharpe ratio of every trial the selection ran over (None or fewer than two means no selection, so the expected maximum is 0 and dsr is the probabilistic Sharpe ratio against zero). Returns sharpe, skewness, kurtosis (3 for normal returns), expected_max_sharpe and dsr, the probability that the true Sharpe ratio exceeds the expected maximum of that many unskilled trials. NaN with fewer than two periods or a zero return variance.
    """
def dema(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def donchian(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 20) -> dict:
    ...
def ema(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def export_data(input_path: str, output_path: str, format: str = 'csv', from_ns: typing.Any = None, to_ns: typing.Any = None, symbols: typing.Any = None) -> dict:
    ...
def extract_symbols(input_path: str, output_path: str, symbols: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex]) -> int:
    ...
def extract_time_range(input_path: str, output_path: str, from_ns: typing.SupportsInt | typing.SupportsIndex, to_ns: typing.SupportsInt | typing.SupportsIndex) -> int:
    ...
def forward_price(spot: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, carry: typing.SupportsFloat | typing.SupportsIndex) -> float:
    """
    Forward price spot * exp(carry * t).
    """
def greeks(option_type: OptionType, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> dict:
    """
    First-order greeks dict(delta, gamma, vega, theta, rho). theta is per year (divide by 365 for per-day); rho is the b-fixed partial dV/dr. carry=b (0 for crypto).
    """
def grid_neighborhood(values: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], radius: typing.SupportsInt | typing.SupportsIndex = 1) -> dict:
    """
    The neighbourhood of every point of a parameter grid. `values` is an n-dimensional array of one metric per grid point; a cell's neighbours are the cells whose index differs by at most `radius` on every axis, the cell itself excluded, NaN values skipped. Returns neighbor_mean (the mean of the neighbours' values, NaN when there are none) and neighbor_count, both shaped like `values`.
    """
def highest(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    """
    The highest of the last `period` inputs, the current one included. NaN until `period` inputs are in, and for every window a NaN input sits in.
    """
def hma(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def hurst_dfa(returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], scales: typing.Any = None) -> float:
    """
    Hurst exponent via Detrended Fluctuation Analysis on a series of returns (NOT prices). H ≈ 0.5 random, H > 0.5 persistent / trending, H < 0.5 anti-persistent / mean-reverting. If `scales` is None, uses a log-spaced default grid from 4 to N/4. Returns NaN if input is too short (< 32) or degenerate.
    """
def i256_roundtrip(value: int) -> int:
    ...
def ichimoku(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], tenkan_period: typing.SupportsInt | typing.SupportsIndex = 9, kijun_period: typing.SupportsInt | typing.SupportsIndex = 26, senkou_b_period: typing.SupportsInt | typing.SupportsIndex = 52) -> dict:
    ...
def implied_percentile_in_cone(realized_samples: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], implied_vol: typing.SupportsFloat | typing.SupportsIndex) -> float:
    """
    Fraction of realized-vol samples at or below implied_vol (0..1). High = options rich vs realized history; low = cheap. NaN on empty samples.
    """
def implied_vol(option_type: OptionType, price: typing.SupportsFloat | typing.SupportsIndex, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> dict:
    """
    Implied volatility from an option price via Newton-Raphson with bracketed bisection fallback. Returns dict(vol, converged, iterations); vol is NaN and converged False when the price violates no-arbitrage bounds, or when it does not depend on the volatility and many volatilities fit it.
    """
def inspect(data_dir: str) -> dict:
    """
    Inspect a data directory and return summary statistics
    """
def kama(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 10) -> numpy.typing.NDArray[numpy.float64]:
    ...
def keltner(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex = 20, atr_period: typing.SupportsInt | typing.SupportsIndex = 10, multiplier: typing.SupportsFloat | typing.SupportsIndex = 2.0) -> dict:
    ...
def kurtosis(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def last_error() -> str:
    """
    Why the last call that reports failure through its return value
    failed: FundingSchedule.load_tape returning False, recompress
    returning False, extract_symbols / extract_time_range returning 0.
    Each clears it on entry, so '' after one means it did not fail (an
    extract that matched nothing returns 0 with ''). The text opens with
    the name of the function. Strategy.modify_order clears it too, and
    a live Runner that refuses the modify (an id it has no order on record
    for) leaves the reason here, ending in [unknown_order]. Per thread.
    """
def list_indicators() -> list:
    """
    Return the list of indicator names registered in this build (both batch compute() and streaming update()/value on each).
    """
def lowest(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    """
    The lowest of the last `period` inputs, the current one included. NaN until `period` inputs are in, and for every window a NaN input sits in.
    """
def macd(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], fast: typing.SupportsInt | typing.SupportsIndex = 12, slow: typing.SupportsInt | typing.SupportsIndex = 26, signal: typing.SupportsInt | typing.SupportsIndex = 9) -> dict:
    ...
def merge(input_paths: collections.abc.Sequence[str], output_dir: str, output_name: str = 'merged', compression: str = 'none', sort: bool = True) -> dict:
    ...
def merge_dir(input_dir: str, output_dir: str) -> dict:
    ...
def obv(close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], volume: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
    ...
def order_type_code(name: str) -> int:
    """
    Wire code of a canonical order-type name (lrvx::OrderType space).
    Raises ValueError naming the accepted set for anything else.
    """
def order_type_name(code: typing.SupportsInt | typing.SupportsIndex) -> str:
    """
    Canonical name of an order-type wire code (lrvx::OrderType space).
    Raises ValueError for a code outside ORDER_TYPE_NAMES.
    """
def parkinson_vol(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def pbo_cscv(returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], num_blocks: typing.SupportsInt | typing.SupportsIndex = 16) -> dict:
    """
    Probability of backtest overfitting by combinatorially symmetric cross-validation. `returns` is a (trials, periods) array of per-period returns, one row per parameter combination; `num_blocks` is the even number of period blocks the C(S, S/2) splits are drawn from. Returns pbo (the fraction of splits whose in-sample best ranks below the out-of-sample median; NaN when the inputs cannot be split), splits, mean_oos_rank and mean_logit. Deterministic.
    """
def permutation_test(group1: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], group2: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], num_permutations: typing.SupportsInt | typing.SupportsIndex = 10000) -> float:
    """
    Two-sample permutation test, returns p-value
    """
def prices_to_double(raw: typing.Annotated[numpy.typing.ArrayLike, numpy.int64]) -> numpy.typing.NDArray[numpy.float64]:
    """
    Convert raw int64 price array to float64 array (divides by PRICE_SCALE).
    """
def profit_factor(returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> float:
    ...
def quantities_to_double(raw: typing.Annotated[numpy.typing.ArrayLike, numpy.int64]) -> numpy.typing.NDArray[numpy.float64]:
    """
    Convert raw int64 quantity array to float64 array (divides by QUANTITY_SCALE).
    """
def realized_vol(returns: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], periods_per_year: typing.SupportsFloat | typing.SupportsIndex) -> float:
    """
    Annualized realized vol from log returns: sample stdev * sqrt(periods_per_year).
    """
def recompress(input_path: str, output_path: str, compression: str = 'lz4') -> bool:
    ...
def rma(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def roc(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def rogers_satchell_vol(open: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def rolling_correlation(x: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], y: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def rolling_hurst(prices: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], window: typing.SupportsInt | typing.SupportsIndex = 1080) -> numpy.typing.NDArray[numpy.float64]:
    """
    Rolling DFA-Hurst on price levels. For each bar i, computes Hurst of log-returns over the previous `window` returns. Output[i] = NaN for i ≤ window (insufficient history). Output length matches input.
    """
def rolling_zscore(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def rsi(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def second_order_greeks(option_type: OptionType, spot: typing.SupportsFloat | typing.SupportsIndex, strike: typing.SupportsFloat | typing.SupportsIndex, t: typing.SupportsFloat | typing.SupportsIndex, vol: typing.SupportsFloat | typing.SupportsIndex, rate: typing.SupportsFloat | typing.SupportsIndex = 0.0, carry: typing.SupportsFloat | typing.SupportsIndex = 0.0) -> dict:
    """
    Second-order greeks dict(vanna, volga, charm) for vol traders. vanna = d(delta)/d(vol), volga = d(vega)/d(vol), charm = d(delta)/d(time) per year.
    """
def set_log_callback(callback: typing.Any) -> None:
    """
    Install a Python callable as the global log sink. Pass None to detach. Callable receives (level: int, msg: str); level: 0=info, 1=warn, 2=error. The binding detaches it automatically at interpreter shutdown.
    """
def shannon_entropy(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex, bins: typing.SupportsInt | typing.SupportsIndex = 10) -> numpy.typing.NDArray[numpy.float64]:
    ...
def skewness(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def slope(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], length: typing.SupportsInt | typing.SupportsIndex = 1) -> numpy.typing.NDArray[numpy.float64]:
    ...
def sma(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def split(input_path: str, output_dir: str, mode: str = 'time', time_interval_ns: typing.SupportsInt | typing.SupportsIndex = 3600000000000, events_per_file: typing.SupportsInt | typing.SupportsIndex = 1000000, bytes_per_file: typing.SupportsInt | typing.SupportsIndex = 268435456) -> dict:
    ...
def stochastic(high: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], low: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], k_period: typing.SupportsInt | typing.SupportsIndex = 14, d_period: typing.SupportsInt | typing.SupportsIndex = 3) -> dict:
    ...
def tema(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
def trade_pnl(signal_long: typing.Annotated[numpy.typing.ArrayLike, numpy.int8], signal_short: typing.Annotated[numpy.typing.ArrayLike, numpy.int8], log_returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> numpy.typing.NDArray[numpy.float64]:
    ...
def u256_from_hex(hex: str) -> int:
    ...
def u256_roundtrip(value: int) -> int:
    ...
def validate(segment_path: str, verify_crc: bool = True, verify_timestamps: bool = True) -> dict:
    ...
def validate_dataset(data_dir: str) -> dict:
    ...
def version() -> str:
    """
    The release the compiled library was built from, the same string
    as lrvx.__version__.
    """
def vol_cone(prices: collections.abc.Sequence[typing.SupportsFloat | typing.SupportsIndex], horizons: collections.abc.Sequence[typing.SupportsInt | typing.SupportsIndex], periods_per_year: typing.SupportsFloat | typing.SupportsIndex) -> list:
    """
    Realized-vol cone from a price series: for each horizon (in return periods) slide a window, annualize realized vol, and report a dict(horizon, min, p25, p50, p75, max, samples). periods_per_year is 252 (equity) or 365 (crypto).
    """
def volumes_to_double(raw: typing.Annotated[numpy.typing.ArrayLike, numpy.int64]) -> numpy.typing.NDArray[numpy.float64]:
    """
    Convert raw int64 volume array to float64 array (divides by VOLUME_SCALE).
    """
def vwap(close: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], volume: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], window: typing.SupportsInt | typing.SupportsIndex = 96) -> numpy.typing.NDArray[numpy.float64]:
    ...
def whites_reality_check(returns: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], num_bootstrap: typing.SupportsInt | typing.SupportsIndex = 10000, avg_block_size: typing.SupportsFloat | typing.SupportsIndex = 0.0, seed: typing.SupportsInt | typing.SupportsIndex = 42) -> dict:
    """
    White's reality check (Stationary Bootstrap). Tests whether the
    best-performing strategy among K candidates is significantly better
    than zero after multiple-comparison correction. The caller passes
    EXCESS returns (relative to a benchmark) shaped (K, T). Returns
    {p_value, best_stat, best_index}.
    """
def win_rate(trade_pnls: typing.Annotated[numpy.typing.ArrayLike, numpy.float64]) -> float:
    ...
def wma(input: typing.Annotated[numpy.typing.ArrayLike, numpy.float64], period: typing.SupportsInt | typing.SupportsIndex) -> numpy.typing.NDArray[numpy.float64]:
    ...
ALL_OR_NOTHING: OrderGroupPolicy  # value = <OrderGroupPolicy.ALL_OR_NOTHING: 1>
BEST_EFFORT: OrderGroupPolicy  # value = <OrderGroupPolicy.BEST_EFFORT: 0>
Binance: AdlRanking  # value = <AdlRanking.Binance: 1>
BookAnchored: MarkImpactModel  # value = <MarkImpactModel.BookAnchored: 1>
BookOnly: MarkImpactModel  # value = <MarkImpactModel.BookOnly: 2>
Bybit: AdlRanking  # value = <AdlRanking.Bybit: 2>
CANCELLED: OrderGroupState  # value = <OrderGroupState.CANCELLED: 4>
Cross: MarginMode  # value = <MarginMode.Cross: 0>
FAILED: OrderGroupState  # value = <OrderGroupState.FAILED: 6>
FILLED: OrderGroupState  # value = <OrderGroupState.FILLED: 3>
FIRE_ON_ANY: FeedClockPolicy  # value = <FeedClockPolicy.FIRE_ON_ANY: 1>
ISSUE_BLOCK_DECOMPRESSION_FAILED: int = 9
ISSUE_BLOCK_MAGIC_INVALID: int = 8
ISSUE_BLOCK_SIZE_MISMATCH: int = 10
ISSUE_EVENT_COUNT_MISMATCH: int = 17
ISSUE_FILE_NOT_FOUND: int = 19
ISSUE_FILE_READ_ERROR: int = 20
ISSUE_FILE_TRUNCATED: int = 18
ISSUE_FRAME_CRC_MISMATCH: int = 4
ISSUE_FRAME_SIZE_TOO_LARGE: int = 5
ISSUE_FRAME_TRUNCATED: int = 7
ISSUE_FRAME_TYPE_UNKNOWN: int = 6
ISSUE_HEADER_CORRUPTED: int = 3
ISSUE_INDEX_CRC_MISMATCH: int = 11
ISSUE_INDEX_MAGIC_INVALID: int = 12
ISSUE_INDEX_NOT_SORTED: int = 14
ISSUE_INDEX_OUT_OF_BOUNDS: int = 13
ISSUE_INVALID_FLAGS: int = 2
ISSUE_INVALID_MAGIC: int = 0
ISSUE_INVALID_VERSION: int = 1
ISSUE_SEGMENT_RANGE_OVERLAP: int = 21
ISSUE_TIMESTAMP_JUMP_TOO_LARGE: int = 16
ISSUE_TIMESTAMP_OUT_OF_ORDER: int = 15
Isolated: MarginMode  # value = <MarginMode.Isolated: 1>
LEADER_FOLLOWER: FeedClockPolicy  # value = <FeedClockPolicy.LEADER_FOLLOWER: 2>
None_: MarkImpactModel  # value = <MarkImpactModel.None_: 0>
ONE_SIDED: OrderGroupPolicy  # value = <OrderGroupPolicy.ONE_SIDED: 2>
ORDER_FLAG_IOC: int = 4
ORDER_FLAG_POST_ONLY: int = 1
ORDER_FLAG_REDUCE_ONLY: int = 2
ORDER_TYPE_NAMES: tuple = ('limit', 'market', 'stop_market', 'stop_limit', 'tp_market', 'tp_limit', 'trailing_stop', 'iceberg')
PARTIALLY_FILLED: OrderGroupState  # value = <OrderGroupState.PARTIALLY_FILLED: 2>
PENDING: OrderGroupState  # value = <OrderGroupState.PENDING: 0>
PRICE_SCALE: int = 100000000
PnlRatio: AdlRanking  # value = <AdlRanking.PnlRatio: 0>
PositionSize: AdlRanking  # value = <AdlRanking.PositionSize: 3>
QUANTITY_SCALE: int = 100000000
QUEUE_FULL: int = 2
QUEUE_NONE: int = 0
QUEUE_TOB: int = 1
REVERTING: OrderGroupState  # value = <OrderGroupState.REVERTING: 5>
SIGNAL_FLAG_ENTER: int = 1
SIGNAL_FLAG_EXIT: int = 2
SIGNAL_FLAG_REBALANCE: int = 4
SLIPPAGE_FIXED_BPS: int = 2
SLIPPAGE_FIXED_TICKS: int = 1
SLIPPAGE_NONE: int = 0
SLIPPAGE_VOLUME_IMPACT: int = 3
SUBMITTED: OrderGroupState  # value = <OrderGroupState.SUBMITTED: 1>
VOLUME_SCALE: int = 100000000
WAIT_FOR_ALL: FeedClockPolicy  # value = <FeedClockPolicy.WAIT_FOR_ALL: 0>
StreamingIndicatorGraph = IndicatorGraph
